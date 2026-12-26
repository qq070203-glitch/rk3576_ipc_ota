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

static size_t dir_size_bytes(const char* dir_path) {
    DIR* d = opendir(dir_path);
    if (!d) return 0;
    size_t total = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[512];
        snprintf(child, sizeof(child), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(child, &st) == 0) {
            if (S_ISDIR(st.st_mode)) total += dir_size_bytes(child);
            else if (st.st_size > 0) total += (size_t)st.st_size;
        }
    }
    closedir(d);
    return total;
}

static int cmp_str_asc(const void* a, const void* b) {
    const char* sa = *(const char* const*)a;
    const char* sb = *(const char* const*)b;
    return strcmp(sa, sb);
}

static void enforce_retention(const char* blackbox_dir, size_t max_keep, size_t max_bytes) {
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

    if (count > 0) {
        qsort(names, count, sizeof(char*), cmp_str_asc);
        size_t total_bytes = dir_size_bytes(blackbox_dir);
        size_t idx = 0;
        while (idx < count && ((count - idx) > max_keep || total_bytes > max_bytes)) {
            char full[512];
            snprintf(full, sizeof(full), "%s/%s", blackbox_dir, names[idx]);
            size_t bsz = dir_size_bytes(full);
            remove_dir_recursive(full);
            total_bytes = (total_bytes >= bsz) ? (total_bytes - bsz) : 0;
            fprintf(stderr, "[blackbox] rotated out old bundle: %s\n", names[idx]);
            ++idx;
        }
    }

    for (size_t i = 0; i < count; ++i) free(names[i]);
    free(names);
}

static void capture_dmesg_tail(const char* out_path) {
    enum { KMSG_KEEP_LINES = 80, KMSG_LINE_MAX = 512, KMSG_MAX_RECORDS = 16384 };
    FILE* out = fopen(out_path, "w");
    if (!out) return;

    int kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int open_err = (kfd < 0) ? errno : 0;
    size_t written = 0;

    if (kfd >= 0) {
        char (*ring)[KMSG_LINE_MAX] = calloc(KMSG_KEEP_LINES, KMSG_LINE_MAX);
        if (ring) {
            size_t head = 0;
            size_t count = 0;
            char rec[1024];

            for (int iter = 0; iter < KMSG_MAX_RECORDS; ++iter) {
                ssize_t n = read(kfd, rec, sizeof(rec) - 1);
                if (n < 0) {
                    if (errno == EINTR || errno == EPIPE) continue;
                    break; /* EAGAIN or permission/read error */
                }
                if (n == 0) break;
                rec[n] = '\0';

                /* Trim trailing newline(s) and keep bounded single line */
                while (n > 0 && (rec[n - 1] == '\n' || rec[n - 1] == '\r')) {
                    rec[--n] = '\0';
                }
                size_t copy_len = (size_t)n < (KMSG_LINE_MAX - 1) ? (size_t)n : (KMSG_LINE_MAX - 1);
                memcpy(ring[head], rec, copy_len);
                ring[head][copy_len] = '\0';
                head = (head + 1) % KMSG_KEEP_LINES;
                if (count < KMSG_KEEP_LINES) ++count;
            }

            size_t start = (count == KMSG_KEEP_LINES) ? head : 0;
            for (size_t i = 0; i < count; ++i) {
                size_t idx = (start + i) % KMSG_KEEP_LINES;
                written += (size_t)fprintf(out, "%s\n", ring[idx]);
            }
            free(ring);
        }
        close(kfd);
    }

    if (written == 0) {
        if (open_err != 0) {
            fprintf(out, "[blackbox] /dev/kmsg unavailable (%s)\n", strerror(open_err));
        } else {
            fprintf(out, "[blackbox] /dev/kmsg returned no readable records\n");
        }
    }
    fflush(out);
    fsync(fileno(out));
    fclose(out);
}

static size_t dump_recent_logs_fallback(const ShmBusHandle* shm, const char* out_path,
                                        size_t max_entries) {
    if (!shm || !shm->region || !out_path || max_entries == 0U) return 0U;
    IpcLogPayload* entries = (IpcLogPayload*)calloc(max_entries, sizeof(IpcLogPayload));
    if (!entries) return 0U;

    size_t n = shm_read_logs_recent(shm, entries, max_entries);
    if (n == 0U) {
        free(entries);
        return 0U;
    }

    FILE* fp = fopen(out_path, "w");
    if (!fp) {
        free(entries);
        return 0U;
    }

    fprintf(fp, "# fallback: no logs within last 5s (e.g. hang/freeze); dumped last %zu entries from log_ring\n", n);
    for (size_t i = 0; i < n; ++i) {
        fprintf(fp, "[%lu] lvl=%u seq=%u %s\n",
                (unsigned long)entries[i].timestamp_mono_ns,
                entries[i].level, entries[i].seq, entries[i].msg);
    }
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    free(entries);
    return n;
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

    /* 1. Metadata summary + /proc snapshot + lock-free bus health counters */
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
        fprintf(mf, "ota_slot=slot_%c\n", info->ota_active_slot == IPC_OTA_SLOT_A ? 'a' : 'b');
        fprintf(mf, "ota_version=%s\n", info->ota_version);
        fprintf(mf, "vm_rss_kb=%u\n", info->vm_rss_kb);
        fprintf(mf, "open_fds=%u\n", info->open_fds);
        fprintf(mf, "soc_temp_c=%.1f (valid=%d)\n", info->soc_temp_c, info->soc_temp_valid);
        fprintf(mf, "npu_temp_c=%.1f (valid=%d)\n", info->npu_temp_c, info->npu_temp_valid);
        fprintf(mf, "last_fps=%.2f\n", info->last_fps);
        fprintf(mf, "npu_p99_us=%u\n", info->npu_p99_us);
        fprintf(mf, "rec_queue_depth=%u\n", info->rec_queue_depth);
        fprintf(mf, "wdt_mode=%s\n", info->wdt_mode[0] ? info->wdt_mode : "UNKNOWN");
        fprintf(mf, "wdt_feed_count=%lu\n", (unsigned long)info->wdt_feed_count);
        fprintf(mf, "wdt_paused=%d\n", info->wdt_paused);
        if (shm && shm->region) {
            fprintf(mf, "dirty_read_drop_count=%lu\n",
                    (unsigned long)ipc_atomic_load_acq_u64(&shm->region->dirty_read_drop_count));
            fprintf(mf, "crc_mismatch_count=%lu\n",
                    (unsigned long)ipc_atomic_load_acq_u64(&shm->region->crc_mismatch_count));
        }
        fflush(mf);
        fsync(fileno(mf));
        fclose(mf);
    }

    /* 2. SHM last 5 seconds flight-recorder log ring (fallback to recent tail if frozen >5s) */
    char logs_path[600];
    snprintf(logs_path, sizeof(logs_path), "%s/shm_logs_last5s.txt", bundle_dir);
    size_t log_lines = shm ? shm_log_dump_last_ns(shm, 5000000000ULL, logs_path) : 0;
    if (log_lines == 0 && shm) {
        log_lines = dump_recent_logs_fallback(shm, logs_path, 64U);
    }

    /* 3. SHM recent structured alarm events */
    char alarms_path[600];
    snprintf(alarms_path, sizeof(alarms_path), "%s/shm_alarms_recent.txt", bundle_dir);
    size_t alarm_lines = shm ? shm_alarm_dump_recent(shm, alarms_path) : 0;

    /* 4. Kernel dmesg tail (crucial for SIGKILL / OOM) */
    char dmesg_path[600];
    snprintf(dmesg_path, sizeof(dmesg_path), "%s/dmesg_tail.txt", bundle_dir);
    capture_dmesg_tail(dmesg_path);

    ota_fsync_dir(bundle_dir);
    enforce_retention(blackbox_dir, BLACKBOX_MAX_KEEP, BLACKBOX_MAX_TOTAL_BYTES);
    ota_fsync_dir(blackbox_dir);

    fprintf(stderr,
            "[blackbox] captured %s (sig=%d hang=%d logs=%zu alarms=%zu)\n",
            bundle_dir, info->signal_num, info->killed_for_hang, log_lines, alarm_lines);
    return 0;
}
