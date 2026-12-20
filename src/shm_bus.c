#define _GNU_SOURCE
#include "shm_bus.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

uint64_t shm_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int init_robust_mutex(pthread_mutex_t* mtx) {
    pthread_mutexattr_t attr;
    int rc = pthread_mutexattr_init(&attr);
    if (rc != 0) return rc;
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    rc = pthread_mutex_init(mtx, &attr);
    pthread_mutexattr_destroy(&attr);
    return rc;
}

int shm_bus_open_create(ShmBusHandle* h, const char* name) {
    if (!h || !name) return -1;
    memset(h, 0, sizeof(*h));
    h->fd = -1;
    strncpy(h->name, name, sizeof(h->name) - 1);

    int created = 0;
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0666);
    if (fd >= 0) {
        created = 1;
    } else if (errno == EEXIST) {
        fd = shm_open(name, O_RDWR, 0666);
    }
    if (fd < 0) {
        fprintf(stderr, "[shm_bus] ERROR: shm_open(%s) failed: %s\n", name, strerror(errno));
        return -1;
    }

    if (created) {
        if (ftruncate(fd, (off_t)sizeof(IpcShmRegion)) != 0) {
            fprintf(stderr, "[shm_bus] ERROR: ftruncate failed: %s\n", strerror(errno));
            close(fd);
            shm_unlink(name);
            return -1;
        }
    } else {
        struct stat st;
        if (fstat(fd, &st) != 0 || (size_t)st.st_size != sizeof(IpcShmRegion)) {
            fprintf(stderr,
                    "[shm_bus] FATAL: SHM size mismatch (got=%lld expected=%zu); refusing to map\n",
                    (long long)st.st_size, sizeof(IpcShmRegion));
            close(fd);
            return -2;
        }
    }

    void* addr = mmap(NULL, sizeof(IpcShmRegion), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        fprintf(stderr, "[shm_bus] ERROR: mmap failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    h->fd = fd;
    h->read_only = 0;
    h->region = (IpcShmRegion*)addr;

    if (created) {
        memset(h->region, 0, sizeof(IpcShmRegion));
        h->region->header.magic = IPC_SHM_MAGIC;
        h->region->header.abi_version = IPC_SHM_ABI_VERSION;
        h->region->header.struct_size = (uint32_t)sizeof(IpcShmRegion);
        h->region->header.created_mono_ns = shm_mono_ns();
        h->region->header.header_crc32 = ipc_header_compute_crc(&h->region->header);
        h->region->prerecord_ring.capacity = IPC_PRERECORD_CAPACITY;
        init_robust_mutex(&h->region->telemetry_mutex);
        init_robust_mutex(&h->region->control_mutex);
        ipc_atomic_store_rel_u32(&h->region->active_telemetry_idx, 0U);
        ipc_atomic_store_rel_u32(&h->region->active_control_idx, 0U);
        ipc_atomic_store_rel_u32(&h->region->header.initialized, 1U);
    } else {
        for (int i = 0; i < 50 && ipc_atomic_load_acq_u32(&h->region->header.initialized) == 0U; ++i) {
            usleep(1000);
        }
        int vrc = ipc_header_validate(&h->region->header, sizeof(IpcShmRegion));
        if (vrc != 0) {
            fprintf(stderr,
                    "[shm_bus] FATAL: SHM ABI validation failed (rc=%d magic=0x%x abi=0x%x size=%u expected=%zu)\n",
                    vrc, h->region->header.magic, h->region->header.abi_version,
                    h->region->header.struct_size, sizeof(IpcShmRegion));
            shm_bus_close(h);
            return -3;
        }
    }

    return 0;
}

int shm_bus_open_attach(ShmBusHandle* h, const char* name, int read_only) {
    if (!h || !name) return -1;
    memset(h, 0, sizeof(*h));
    h->fd = -1;
    strncpy(h->name, name, sizeof(h->name) - 1);

    int oflags = read_only ? O_RDONLY : O_RDWR;
    int fd = shm_open(name, oflags, 0666);
    if (fd < 0) {
        fprintf(stderr, "[shm_bus] ERROR: shm_open(%s) attach failed: %s\n", name, strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size != sizeof(IpcShmRegion)) {
        fprintf(stderr,
                "[shm_bus] FATAL: SHM size mismatch (got=%lld expected=%zu); exiting\n",
                (long long)st.st_size, sizeof(IpcShmRegion));
        close(fd);
        return -2;
    }

    int prot = read_only ? PROT_READ : (PROT_READ | PROT_WRITE);
    void* addr = mmap(NULL, sizeof(IpcShmRegion), prot, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        fprintf(stderr, "[shm_bus] ERROR: mmap failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    h->fd = fd;
    h->read_only = read_only;
    h->region = (IpcShmRegion*)addr;

    int vrc = ipc_header_validate(&h->region->header, sizeof(IpcShmRegion));
    if (vrc != 0) {
        fprintf(stderr,
                "[shm_bus] FATAL: SHM ABI validation failed (rc=%d magic=0x%x abi=0x%x size=%u expected=%zu)\n",
                vrc, h->region->header.magic, h->region->header.abi_version,
                h->region->header.struct_size, sizeof(IpcShmRegion));
        shm_bus_close(h);
        return -3;
    }

    return 0;
}

void shm_bus_close(ShmBusHandle* h) {
    if (!h) return;
    if (h->region) {
        munmap(h->region, sizeof(IpcShmRegion));
        h->region = NULL;
    }
    if (h->fd >= 0) {
        close(h->fd);
        h->fd = -1;
    }
}

static int telemetry_slot_valid(const IpcTelemetrySlot* s) {
    if (ipc_atomic_load_acq_u32(&s->commit_magic) != IPC_COMMIT_MAGIC_VALID) {
        return 0;
    }
    return s->crc32 == ipc_telemetry_crc(&s->payload);
}

static int control_slot_valid(const IpcControlSlot* s) {
    if (ipc_atomic_load_acq_u32(&s->commit_magic) != IPC_COMMIT_MAGIC_VALID) {
        return 0;
    }
    return s->crc32 == ipc_control_crc(&s->payload);
}

static void rollback_dirty_slots(IpcShmRegion* region, int is_control) {
    if (!is_control) {
        int v0 = telemetry_slot_valid(&region->telemetry_slots[0]);
        int v1 = telemetry_slot_valid(&region->telemetry_slots[1]);
        if (!v0 && v1) {
            fprintf(stderr, "[shm_bus] EOWNERDEAD: rolling back dirty telemetry slot[0] from valid slot[1] (seq=%lu)\n",
                    (unsigned long)region->telemetry_slots[1].payload.seq);
            region->telemetry_slots[0].payload = region->telemetry_slots[1].payload;
            region->telemetry_slots[0].crc32 = region->telemetry_slots[1].crc32;
            ipc_atomic_store_rel_u32(&region->telemetry_slots[0].commit_magic, IPC_COMMIT_MAGIC_VALID);
            ipc_atomic_store_rel_u32(&region->active_telemetry_idx, 1U);
            ipc_atomic_fetch_add_u64(&region->dirty_rollback_count, 1ULL);
        } else if (v0 && !v1) {
            fprintf(stderr, "[shm_bus] EOWNERDEAD: rolling back dirty telemetry slot[1] from valid slot[0] (seq=%lu)\n",
                    (unsigned long)region->telemetry_slots[0].payload.seq);
            region->telemetry_slots[1].payload = region->telemetry_slots[0].payload;
            region->telemetry_slots[1].crc32 = region->telemetry_slots[0].crc32;
            ipc_atomic_store_rel_u32(&region->telemetry_slots[1].commit_magic, IPC_COMMIT_MAGIC_VALID);
            ipc_atomic_store_rel_u32(&region->active_telemetry_idx, 0U);
            ipc_atomic_fetch_add_u64(&region->dirty_rollback_count, 1ULL);
        } else if (!v0 && !v1) {
            fprintf(stderr, "[shm_bus] EOWNERDEAD: both telemetry slots dirty/empty; zeroing slots\n");
            memset(&region->telemetry_slots[0].payload, 0, sizeof(IpcTelemetryPayload));
            memset(&region->telemetry_slots[1].payload, 0, sizeof(IpcTelemetryPayload));
            ipc_atomic_store_rel_u32(&region->telemetry_slots[0].commit_magic, IPC_COMMIT_MAGIC_EMPTY);
            ipc_atomic_store_rel_u32(&region->telemetry_slots[1].commit_magic, IPC_COMMIT_MAGIC_EMPTY);
            ipc_atomic_fetch_add_u64(&region->dirty_rollback_count, 1ULL);
        }
    } else {
        int v0 = control_slot_valid(&region->control_slots[0]);
        int v1 = control_slot_valid(&region->control_slots[1]);
        if (!v0 && v1) {
            fprintf(stderr, "[shm_bus] EOWNERDEAD: rolling back dirty control slot[0] from valid slot[1]\n");
            region->control_slots[0].payload = region->control_slots[1].payload;
            region->control_slots[0].crc32 = region->control_slots[1].crc32;
            ipc_atomic_store_rel_u32(&region->control_slots[0].commit_magic, IPC_COMMIT_MAGIC_VALID);
            ipc_atomic_store_rel_u32(&region->active_control_idx, 1U);
            ipc_atomic_fetch_add_u64(&region->dirty_rollback_count, 1ULL);
        } else if (v0 && !v1) {
            fprintf(stderr, "[shm_bus] EOWNERDEAD: rolling back dirty control slot[1] from valid slot[0]\n");
            region->control_slots[1].payload = region->control_slots[0].payload;
            region->control_slots[1].crc32 = region->control_slots[0].crc32;
            ipc_atomic_store_rel_u32(&region->control_slots[1].commit_magic, IPC_COMMIT_MAGIC_VALID);
            ipc_atomic_store_rel_u32(&region->active_control_idx, 0U);
            ipc_atomic_fetch_add_u64(&region->dirty_rollback_count, 1ULL);
        } else if (!v0 && !v1) {
            memset(&region->control_slots[0].payload, 0, sizeof(IpcControlPayload));
            memset(&region->control_slots[1].payload, 0, sizeof(IpcControlPayload));
            ipc_atomic_store_rel_u32(&region->control_slots[0].commit_magic, IPC_COMMIT_MAGIC_EMPTY);
            ipc_atomic_store_rel_u32(&region->control_slots[1].commit_magic, IPC_COMMIT_MAGIC_EMPTY);
            ipc_atomic_fetch_add_u64(&region->dirty_rollback_count, 1ULL);
        }
    }
}

int shm_lock_robust_timed(pthread_mutex_t* mtx, uint32_t timeout_ms,
                          IpcShmRegion* region, int is_control) {
    if (!mtx || !region) return SHM_LOCK_ERROR;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += (time_t)(timeout_ms / 1000U);
    ts.tv_nsec += (long)((timeout_ms % 1000U) * 1000000UL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }

    int rc = pthread_mutex_clocklock(mtx, CLOCK_MONOTONIC, &ts);
    if (rc == 0) {
        return SHM_LOCK_OK;
    }
    if (rc == EOWNERDEAD) {
        /* CRITICAL: ALWAYS validate commit_magic + CRC32 and rollback dirty slot
         * BEFORE calling pthread_mutex_consistent(). */
        rollback_dirty_slots(region, is_control);
        int crc = pthread_mutex_consistent(mtx);
        if (crc != 0) {
            fprintf(stderr, "[shm_bus] ERROR: pthread_mutex_consistent failed: %s\n", strerror(crc));
            pthread_mutex_unlock(mtx);
            return SHM_LOCK_ERROR;
        }
        return SHM_LOCK_RECOVERED;
    }
    if (rc == ETIMEDOUT) {
        ipc_atomic_fetch_add_u64(&region->mutex_timeout_count, 1ULL);
        return SHM_LOCK_TIMEOUT;
    }
    fprintf(stderr, "[shm_bus] ERROR: pthread_mutex_clocklock(CLOCK_MONOTONIC) failed: %s\n", strerror(rc));
    return SHM_LOCK_ERROR;
}

int shm_unlock_robust(pthread_mutex_t* mtx) {
    return mtx ? pthread_mutex_unlock(mtx) : -1;
}

int shm_write_telemetry(ShmBusHandle* h, const IpcTelemetryPayload* p, uint32_t timeout_ms) {
    if (!h || !h->region || h->read_only || !p) return -1;
    int lrc = shm_lock_robust_timed(&h->region->telemetry_mutex, timeout_ms, h->region, 0);
    if (lrc != SHM_LOCK_OK && lrc != SHM_LOCK_RECOVERED) return lrc;

    uint32_t cur = ipc_atomic_load_acq_u32(&h->region->active_telemetry_idx) & 1U;
    uint32_t nxt = cur ^ 1U;
    IpcTelemetrySlot* slot = &h->region->telemetry_slots[nxt];

    ipc_atomic_store_rel_u32(&slot->commit_magic, IPC_COMMIT_MAGIC_DIRTY);
    slot->payload = *p;
    slot->crc32 = ipc_telemetry_crc(&slot->payload);
    ipc_atomic_store_rel_u32(&slot->commit_magic, IPC_COMMIT_MAGIC_VALID);
    ipc_atomic_store_rel_u32(&h->region->active_telemetry_idx, nxt);

    shm_unlock_robust(&h->region->telemetry_mutex);
    return 0;
}

int shm_read_telemetry_ro(const ShmBusHandle* h, IpcTelemetryPayload* out) {
    if (!h || !h->region || !out) return -1;
    uint32_t idx = ipc_atomic_load_acq_u32(&h->region->active_telemetry_idx) & 1U;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const IpcTelemetrySlot* s = &h->region->telemetry_slots[(idx ^ (uint32_t)attempt) & 1U];
        if (ipc_atomic_load_acq_u32(&s->commit_magic) != IPC_COMMIT_MAGIC_VALID) continue;
        IpcTelemetryPayload tmp = s->payload;
        if (ipc_atomic_load_acq_u32(&s->commit_magic) == IPC_COMMIT_MAGIC_VALID &&
            s->crc32 == ipc_telemetry_crc(&tmp)) {
            *out = tmp;
            return 0;
        }
    }
    return -1;
}

int shm_write_control(ShmBusHandle* h, const IpcControlPayload* p, uint32_t timeout_ms) {
    if (!h || !h->region || h->read_only || !p) return -1;
    int lrc = shm_lock_robust_timed(&h->region->control_mutex, timeout_ms, h->region, 1);
    if (lrc != SHM_LOCK_OK && lrc != SHM_LOCK_RECOVERED) return lrc;

    uint32_t cur = ipc_atomic_load_acq_u32(&h->region->active_control_idx) & 1U;
    uint32_t nxt = cur ^ 1U;
    IpcControlSlot* slot = &h->region->control_slots[nxt];

    ipc_atomic_store_rel_u32(&slot->commit_magic, IPC_COMMIT_MAGIC_DIRTY);
    slot->payload = *p;
    slot->crc32 = ipc_control_crc(&slot->payload);
    ipc_atomic_store_rel_u32(&slot->commit_magic, IPC_COMMIT_MAGIC_VALID);
    ipc_atomic_store_rel_u32(&h->region->active_control_idx, nxt);

    shm_unlock_robust(&h->region->control_mutex);
    return 0;
}

int shm_read_control_ro(const ShmBusHandle* h, IpcControlPayload* out) {
    if (!h || !h->region || !out) return -1;
    uint32_t idx = ipc_atomic_load_acq_u32(&h->region->active_control_idx) & 1U;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const IpcControlSlot* s = &h->region->control_slots[(idx ^ (uint32_t)attempt) & 1U];
        if (ipc_atomic_load_acq_u32(&s->commit_magic) != IPC_COMMIT_MAGIC_VALID) continue;
        IpcControlPayload tmp = s->payload;
        if (ipc_atomic_load_acq_u32(&s->commit_magic) == IPC_COMMIT_MAGIC_VALID &&
            s->crc32 == ipc_control_crc(&tmp)) {
            *out = tmp;
            return 0;
        }
    }
    return -1;
}

void shm_log_append(ShmBusHandle* h, uint32_t level, const char* msg) {
    if (!h || !h->region || h->read_only || !msg) return;
    uint64_t seq = ipc_atomic_fetch_add_u64(&h->region->log_ring.write_seq, 1ULL);
    IpcLogEntry* e = &h->region->log_ring.entries[seq % IPC_LOG_RING_CAPACITY];
    ipc_atomic_store_rel_u32(&e->commit_magic, IPC_COMMIT_MAGIC_DIRTY);
    e->timestamp_mono_ns = shm_mono_ns();
    e->level = level;
    e->seq = (uint32_t)seq;
    memset(e->msg, 0, IPC_LOG_MSG_MAX);
    strncpy(e->msg, msg, IPC_LOG_MSG_MAX - 1);
    e->crc32 = ipc_log_entry_crc(e);
    ipc_atomic_store_rel_u32(&e->commit_magic, IPC_COMMIT_MAGIC_VALID);
}

size_t shm_log_dump_last_ns(const ShmBusHandle* h, uint64_t window_ns, const char* out_path) {
    if (!h || !h->region || !out_path) return 0;
    FILE* fp = fopen(out_path, "w");
    if (!fp) return 0;

    uint64_t now = shm_mono_ns();
    uint64_t wseq = ipc_atomic_load_acq_u64(&h->region->log_ring.write_seq);
    uint64_t start = (wseq > IPC_LOG_RING_CAPACITY) ? (wseq - IPC_LOG_RING_CAPACITY) : 0ULL;
    size_t count = 0;

    for (uint64_t s = start; s < wseq; ++s) {
        const IpcLogEntry* e = &h->region->log_ring.entries[s % IPC_LOG_RING_CAPACITY];
        if (ipc_atomic_load_acq_u32(&e->commit_magic) != IPC_COMMIT_MAGIC_VALID) continue;
        if (e->crc32 != ipc_log_entry_crc(e)) continue;
        if (window_ns > 0 && now >= e->timestamp_mono_ns && (now - e->timestamp_mono_ns) > window_ns) {
            continue;
        }
        fprintf(fp, "[%lu] lvl=%u seq=%u %s\n",
                (unsigned long)e->timestamp_mono_ns, e->level, e->seq, e->msg);
        ++count;
    }

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return count;
}

size_t shm_prerecord_dump(const ShmBusHandle* h, const char* out_path) {
    if (!h || !h->region || !out_path) return 0;
    FILE* fp = fopen(out_path, "wb");
    if (!fp) return 0;

    const IpcPrerecordRing* ring = &h->region->prerecord_ring;
    uint32_t cap = ring->capacity;
    uint32_t valid = ipc_atomic_load_acq_u32(&ring->valid_bytes);
    uint64_t wseq = ipc_atomic_load_acq_u64(&ring->write_seq);
    size_t written = 0;

    if (cap > 0 && cap <= IPC_PRERECORD_CAPACITY && valid > 0) {
        if (valid > cap) valid = cap;
        uint64_t start = (wseq >= valid) ? (wseq - valid) : 0ULL;
        for (uint32_t i = 0; i < valid; ++i) {
            uint8_t b = ring->data[(start + i) % cap];
            if (fwrite(&b, 1, 1, fp) == 1) ++written;
        }
    }

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return written;
}
