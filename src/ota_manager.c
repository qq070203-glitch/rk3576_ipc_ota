#define _GNU_SOURCE
#include "ota_manager.h"
#include "sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint32_t ota_record_crc(const OtaStateRecord* r) {
    return ipc_crc32(r, offsetof(OtaStateRecord, crc32));
}

static int ota_record_valid(const OtaStateRecord* r) {
    if (!r || r->magic != OTA_STATE_MAGIC) return 0;
    if (r->active_slot > IPC_OTA_SLOT_B || r->prev_slot > IPC_OTA_SLOT_B) return 0;
    return r->crc32 == ota_record_crc(r);
}

int ota_mkdir_p(const char* path) {
    if (!path || !path[0]) return -1;
    char tmp[512];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    size_t len = strlen(tmp);
    for (size_t i = 1; i <= len; ++i) {
        if (tmp[i] == '/' || tmp[i] == '\0') {
            char saved = tmp[i];
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            tmp[i] = saved;
        }
    }
    return 0;
}

int ota_fsync_dir(const char* dir_path) {
    int fd = open(dir_path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

int ota_switch_symlink_atomic(const char* ota_root, const char* target_slot_name) {
    if (!ota_root || !target_slot_name) return -1;
    char tmp_link[512];
    char dst_link[512];
    snprintf(tmp_link, sizeof(tmp_link), "%s/current.tmp.%ld", ota_root, (long)getpid());
    snprintf(dst_link, sizeof(dst_link), "%s/current", ota_root);

    unlink(tmp_link);
    if (symlink(target_slot_name, tmp_link) != 0) {
        fprintf(stderr, "[ota] ERROR: symlink(%s -> %s) failed: %s\n",
                tmp_link, target_slot_name, strerror(errno));
        return -1;
    }
    /* POSIX atomic rename over existing symlink */
    if (rename(tmp_link, dst_link) != 0) {
        fprintf(stderr, "[ota] ERROR: rename(%s -> %s) failed: %s\n",
                tmp_link, dst_link, strerror(errno));
        unlink(tmp_link);
        return -1;
    }
    if (ota_fsync_dir(ota_root) != 0) {
        fprintf(stderr, "[ota] WARN: fsync dir %s failed: %s\n", ota_root, strerror(errno));
    }
    return 0;
}

static int write_single_copy(const char* state_dir, const char* filename, const OtaStateRecord* r) {
    char tmp_path[512];
    char dst_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s/%s.tmp.%ld", state_dir, filename, (long)getpid());
    snprintf(dst_path, sizeof(dst_path), "%s/%s", state_dir, filename);

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;

    const uint8_t* p = (const uint8_t*)r;
    size_t left = sizeof(*r);
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp_path);
            return -1;
        }
        p += (size_t)n;
        left -= (size_t)n;
    }

    fsync(fd);
    close(fd);
    if (rename(tmp_path, dst_path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    ota_fsync_dir(state_dir);
    return 0;
}

static int read_single_copy(const char* state_dir, const char* filename, OtaStateRecord* out) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", state_dir, filename);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t* p = (uint8_t*)out;
    size_t left = sizeof(*out);
    while (left > 0) {
        ssize_t n = read(fd, p, left);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            return -1;
        }
        p += (size_t)n;
        left -= (size_t)n;
    }
    close(fd);
    return ota_record_valid(out) ? 0 : -2;
}

int ota_state_save(const char* state_dir, OtaStateRecord* rec) {
    if (!state_dir || !rec) return -1;
    if (ota_mkdir_p(state_dir) != 0) return -1;
    rec->magic = OTA_STATE_MAGIC;
    rec->version = 1U;
    rec->generation += 1ULL;
    rec->crc32 = ota_record_crc(rec);

    int r_a = write_single_copy(state_dir, "ota_state.a.bin", rec);
    int r_b = write_single_copy(state_dir, "ota_state.b.bin", rec);
    return (r_a == 0 && r_b == 0) ? 0 : -1;
}

int ota_state_load(const char* state_dir, OtaStateRecord* out) {
    if (!state_dir || !out) return -1;
    OtaStateRecord a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    int va = (read_single_copy(state_dir, "ota_state.a.bin", &a) == 0);
    int vb = (read_single_copy(state_dir, "ota_state.b.bin", &b) == 0);

    if (va && vb) {
        *out = (a.generation >= b.generation) ? a : b;
        return 0;
    }
    if (va && !vb) {
        fprintf(stderr, "[ota] WARN: ota_state.b.bin invalid/corrupt; auto-repairing from copy A\n");
        *out = a;
        write_single_copy(state_dir, "ota_state.b.bin", &a);
        return 0;
    }
    if (!va && vb) {
        fprintf(stderr, "[ota] WARN: ota_state.a.bin invalid/corrupt; auto-repairing from copy B\n");
        *out = b;
        write_single_copy(state_dir, "ota_state.a.bin", &b);
        return 0;
    }
    return -1;
}

int ota_state_init(const char* ota_root, const char* state_dir,
                   const char* slot_a_ver, const char* slot_b_ver) {
    char dir_a[512], dir_b[512];
    snprintf(dir_a, sizeof(dir_a), "%s/slot_a", ota_root);
    snprintf(dir_b, sizeof(dir_b), "%s/slot_b", ota_root);
    if (ota_mkdir_p(dir_a) != 0 || ota_mkdir_p(dir_b) != 0 || ota_mkdir_p(state_dir) != 0) {
        return -1;
    }

    OtaStateRecord rec;
    memset(&rec, 0, sizeof(rec));
    rec.active_slot = IPC_OTA_SLOT_A;
    rec.prev_slot = IPC_OTA_SLOT_B;
    rec.state = IPC_OTA_COMMITTED;
    rec.trial_failures = 0;
    rec.max_trial_failures = OTA_DEFAULT_MAX_FAILS;
    rec.trial_window_sec = OTA_DEFAULT_TRIAL_SEC;
    strncpy(rec.slot_version[0], slot_a_ver ? slot_a_ver : "1.0.0", IPC_OTA_VERSION_MAX - 1);
    strncpy(rec.slot_version[1], slot_b_ver ? slot_b_ver : "0.0.0", IPC_OTA_VERSION_MAX - 1);

    if (ota_switch_symlink_atomic(ota_root, "slot_a") != 0) return -1;
    return ota_state_save(state_dir, &rec);
}

int ota_is_blacklisted(const OtaStateRecord* rec, const char* version) {
    if (!rec || !version) return 0;
    for (uint32_t i = 0; i < rec->blacklist_count && i < OTA_MAX_BLACKLIST; ++i) {
        if (strcmp(rec->blacklisted[i], version) == 0) return 1;
    }
    return 0;
}

static int copy_file_fsync(const char* src, const char* dst) {
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0) return -1;
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out_fd < 0) {
        close(in_fd);
        return -1;
    }
    uint8_t buf[4096];
    ssize_t n;
    while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                close(in_fd);
                close(out_fd);
                return -1;
            }
            off += w;
        }
    }
    close(in_fd);
    fsync(out_fd);
    close(out_fd);
    return 0;
}

int ota_apply_update(const char* ota_root, const char* state_dir,
                     const char* new_version, const char* src_artifact,
                     const char* expected_sha256_hex) {
    OtaStateRecord rec;
    if (ota_state_load(state_dir, &rec) != 0) {
        fprintf(stderr, "[ota] ERROR: failed to load OTA state from %s\n", state_dir);
        return -1;
    }

    if (ota_is_blacklisted(&rec, new_version)) {
        fprintf(stderr, "[ota] REJECTED: version '%s' is BLACKLISTED\n", new_version);
        return -2;
    }

    if (expected_sha256_hex && expected_sha256_hex[0]) {
        char actual[65];
        if (sha256_file_hex(src_artifact, actual) != 0 ||
            strcmp(actual, expected_sha256_hex) != 0) {
            fprintf(stderr, "[ota] REJECTED: SHA-256 mismatch for %s\n", src_artifact);
            return -3;
        }
    }

    uint32_t target_slot = rec.active_slot ^ 1U;
    const char* target_name = (target_slot == IPC_OTA_SLOT_A) ? "slot_a" : "slot_b";
    char target_dir[512];
    char target_bin[560];
    snprintf(target_dir, sizeof(target_dir), "%s/%s", ota_root, target_name);
    snprintf(target_bin, sizeof(target_bin), "%s/app", target_dir);
    ota_mkdir_p(target_dir);

    if (src_artifact && src_artifact[0]) {
        if (copy_file_fsync(src_artifact, target_bin) != 0) {
            fprintf(stderr, "[ota] ERROR: failed to copy artifact %s -> %s\n", src_artifact, target_bin);
            return -4;
        }
        ota_fsync_dir(target_dir);
    }

    rec.prev_slot = rec.active_slot;
    rec.active_slot = target_slot;
    rec.state = IPC_OTA_TRIAL;
    rec.trial_failures = 0;
    strncpy(rec.slot_version[target_slot], new_version, IPC_OTA_VERSION_MAX - 1);
    rec.slot_version[target_slot][IPC_OTA_VERSION_MAX - 1] = '\0';

    if (ota_state_save(state_dir, &rec) != 0) return -5;
    if (ota_switch_symlink_atomic(ota_root, target_name) != 0) return -6;

    printf("[ota] switched atomically to %s (version=%s state=TRIAL)\n", target_name, new_version);
    return 0;
}

int ota_on_trial_failure(const char* ota_root, const char* state_dir, OtaStateRecord* rec) {
    if (!ota_root || !state_dir || !rec) return -1;
    if (rec->state != IPC_OTA_TRIAL) return 0;

    rec->trial_failures += 1U;
    fprintf(stderr, "[ota] TRIAL failure %u/%u on slot_%c (version=%s)\n",
            rec->trial_failures, rec->max_trial_failures,
            rec->active_slot == IPC_OTA_SLOT_A ? 'a' : 'b',
            rec->slot_version[rec->active_slot]);

    if (rec->trial_failures >= rec->max_trial_failures) {
        char failed_ver[IPC_OTA_VERSION_MAX];
        strncpy(failed_ver, rec->slot_version[rec->active_slot], IPC_OTA_VERSION_MAX - 1);
        failed_ver[IPC_OTA_VERSION_MAX - 1] = '\0';

        if (!ota_is_blacklisted(rec, failed_ver)) {
            uint32_t idx = rec->blacklist_count % OTA_MAX_BLACKLIST;
            snprintf(rec->blacklisted[idx], IPC_OTA_VERSION_MAX, "%s", failed_ver);
            if (rec->blacklist_count < OTA_MAX_BLACKLIST) rec->blacklist_count += 1U;
        }

        uint32_t rollback_to = rec->prev_slot;
        rec->prev_slot = rec->active_slot;
        rec->active_slot = rollback_to;
        rec->state = IPC_OTA_COMMITTED;
        rec->trial_failures = 0;

        const char* slot_name = (rollback_to == IPC_OTA_SLOT_A) ? "slot_a" : "slot_b";
        if (ota_switch_symlink_atomic(ota_root, slot_name) != 0) return -1;
        if (ota_state_save(state_dir, rec) != 0) return -1;

        fprintf(stderr, "[ota] AUTO-ROLLBACK completed -> %s (version=%s), blacklisted='%s'\n",
                slot_name, rec->slot_version[rollback_to], failed_ver);
        return 1;
    }

    ota_state_save(state_dir, rec);
    return 0;
}

int ota_on_trial_pass(const char* state_dir, OtaStateRecord* rec) {
    if (!state_dir || !rec) return -1;
    if (rec->state != IPC_OTA_TRIAL) return 0;
    rec->state = IPC_OTA_COMMITTED;
    rec->trial_failures = 0;
    printf("[ota] TRIAL PASSED -> COMMITTED slot_%c (version=%s)\n",
           rec->active_slot == IPC_OTA_SLOT_A ? 'a' : 'b',
           rec->slot_version[rec->active_slot]);
    return ota_state_save(state_dir, rec);
}
