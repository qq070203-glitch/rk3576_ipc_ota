#define _GNU_SOURCE
#include "blackbox.h"
#include "ota_manager.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int remove_dir_recursive(const char* dir_path) {
    DIR* d = opendir(dir_path);
    if (!d) return -1;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[512];
        snprintf(child, sizeof(child), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_dir_recursive(child);
        } else {
            unlink(child);
        }
    }
    closedir(d);
    return rmdir(dir_path);
}

static int cmp_str_asc(const void* a, const void* b) {
    const char* sa = *(const char* const*)a;
    const char* sb = *(const char* const*)b;
    return strcmp(sa, sb);
}

static void enforce_retention(const char* blackbox_dir, size_t max_keep) {
    DIR* d = opendir(blackbox_dir);
    if (!d) return;

    char** names = NULL;
    size_t count = 0;
    size_t cap = 0;
    struct dirent* ent;

    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "crash_", 6) != 0) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 16;
            char** tmp = realloc(names, cap * sizeof(char*));
            if (!tmp) break;
            names = tmp;
        }
        names[count++] = strdup(ent->d_name);
    }
    closedir(d);

    if (count > max_keep) {
        qsort(names, count, sizeof(char*), cmp_str_asc);
        size_t to_remove = count - max_keep;
        for (size_t i = 0; i < to_remove; ++i) {
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", blackbox_dir, names[i]);
            remove_dir_recursive(full);
            fprintf(stderr, "[blackbox] rotated out old bundle: %s\n", names[i]);
        }
    }

    for (size_t i = 0; i < count; ++i) free(names[i]);
    free(names);
}

static void capture_dmesg_tail(const char* out_path) {
    FILE* out = fopen(out_path, "w");
    if (!out) return;

    FILE* p = popen("dmesg 2>/dev/null | tail -n 80", "r");
    size_t bytes = 0;
    if (p) {
        char buf[512];
        while (fgets(buf, sizeof(buf), p) != NULL) {
            bytes += fwrite(buf, 1, strlen(buf), out);
        }
        pclose(p);
    }

    if (bytes == 0) {
        fprintf(out, "[blackbox] dmesg unavailable (container/permission restricted on host)\n");
    }
    fflush(out);
    fsync(fileno(out));
    fclose(out);
}

static void copy_optional_core(const char* core_src, const char* dst_path) {
    if (!core_src || !core_src[0]) return;
    int in_fd = open(core_src, O_RDONLY);
    if (in_fd < 0) return;

    int out_fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        close(in_fd);
        return;
    }

    uint8_t buf[4096];
    size_t total = 0;
    ssize_t n;
    while (total < BLACKBOX_CORE_MAX_BYTES &&
           (n = read(in_fd, buf, sizeof(buf))) > 0) {
        size_t allow = BLACKBOX_CORE_MAX_BYTES - total;
        size_t chunk = ((size_t)n < allow) ? (size_t)n : allow;
        ssize_t w = write(out_fd, buf, chunk);
        if (w <= 0) break;
        total += (size_t)w;
    }
    close(in_fd);
    fsync(out_fd);
    close(out_fd);
}

int blackbox_capture(const char* blackbox_dir, const ShmBusHandle* shm,
                     const BlackboxEventInfo* info) {
    if (!blackbox_dir || !info) return -1;
    if (ota_mkdir_p(blackbox_dir) != 0) return -1;

    uint64_t ts_ms = shm_mono_ns() / 1000000ULL;
    char bundle_dir[512];
    snprintf(bundle_dir, sizeof(bundle_dir), "%s/crash_%06lu_%lu",
             blackbox_dir, (unsigned long)info->crash_seq, (unsigned long)ts_ms);
    if (ota_mkdir_p(bundle_dir) != 0) return -1;

    /* 1. Metadata summary */
    char meta_path[600];
    snprintf(meta_path, sizeof(meta_path), "%s/meta.txt", bundle_dir);
    FILE* mf = fopen(meta_path, "w");
    if (mf) {
        fprintf(mf, "crash_seq=%lu\n", (unsigned long)info->crash_seq);
        fprintf(mf, "timestamp_mono_ms=%lu\n", (unsigned long)ts_ms);
        fprintf(mf, "child_pid=%ld\n", (long)info->child_pid);
        fprintf(mf, "signal=%d\n", info->signal_num);
        fprintf(mf, "exit_code=%d\n", info->exit_code);
        fprintf(mf, "killed_for_hang=%d\n", info->killed_for_hang);
        fprintf(mf, "core_present=%d\n", (info->core_path && info->core_path[0]) ? 1 : 0);
        fprintf(mf, "ota_slot=slot_%c\n", info->ota_active_slot == IPC_OTA_SLOT_A ? 'a' : 'b');
        fprintf(mf, "ota_version=%s\n", info->ota_version);
        fprintf(mf, "vm_rss_kb=%u\n", info->vm_rss_kb);
        fprintf(mf, "open_fds=%u\n", info->open_fds);
        fprintf(mf, "soc_temp_c=%.1f\n", info->soc_temp_c);
        if (shm && shm->region) {
            fprintf(mf, "dirty_rollback_count=%lu\n",
                    (unsigned long)ipc_atomic_load_acq_u64(&shm->region->dirty_rollback_count));
            fprintf(mf, "mutex_timeout_count=%lu\n",
                    (unsigned long)ipc_atomic_load_acq_u64(&shm->region->mutex_timeout_count));
        }
        fflush(mf);
        fsync(fileno(mf));
        fclose(mf);
    }

    /* 2. SHM last 5 seconds high-frequency log ring */
    char logs_path[600];
    snprintf(logs_path, sizeof(logs_path), "%s/shm_logs_last5s.txt", bundle_dir);
    size_t log_lines = shm ? shm_log_dump_last_ns(shm, 5000000000ULL, logs_path) : 0;

    /* 3. SHM last 5 seconds pre-record video ring */
    char video_path[600];
    snprintf(video_path, sizeof(video_path), "%s/prerecord_last5s.ts", bundle_dir);
    size_t video_bytes = shm ? shm_prerecord_dump(shm, video_path) : 0;

    /* 4. Kernel dmesg tail (crucial for SIGKILL / OOM without core file) */
    char dmesg_path[600];
    snprintf(dmesg_path, sizeof(dmesg_path), "%s/dmesg_tail.txt", bundle_dir);
    capture_dmesg_tail(dmesg_path);

    /* 5. Optional bounded core dump (<= 10 MB) */
    if (info->core_path && info->core_path[0]) {
        char core_dst[600];
        snprintf(core_dst, sizeof(core_dst), "%s/core.dump", bundle_dir);
        copy_optional_core(info->core_path, core_dst);
    }

    ota_fsync_dir(bundle_dir);
    enforce_retention(blackbox_dir, BLACKBOX_MAX_KEEP);
    ota_fsync_dir(blackbox_dir);

    fprintf(stderr,
            "[blackbox] captured %s (sig=%d hang=%d logs=%zu video_bytes=%zu)\n",
            bundle_dir, info->signal_num, info->killed_for_hang, log_lines, video_bytes);
    return 0;
}
