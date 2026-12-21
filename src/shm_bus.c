#define _GNU_SOURCE
#include "shm_bus.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Verify all slot payloads start at byte 8 (crc32 + _pad0 + payload) and have
 * 8-byte multiple body lengths for relaxed 64-bit atomic word copy. */
IPC_STATIC_ASSERT(offsetof(IpcTelemetrySlot, crc32) == 8U, "telemetry crc32 offset");
IPC_STATIC_ASSERT((sizeof(IpcTelemetrySlot) - 8U) % 8U == 0U, "telemetry body 8B align");
IPC_STATIC_ASSERT(offsetof(IpcControlSlot, crc32) == 8U, "control crc32 offset");
IPC_STATIC_ASSERT((sizeof(IpcControlSlot) - 8U) % 8U == 0U, "control body 8B align");
IPC_STATIC_ASSERT(offsetof(IpcAlarmSlot, crc32) == 8U, "alarm crc32 offset");
IPC_STATIC_ASSERT((sizeof(IpcAlarmSlot) - 8U) % 8U == 0U, "alarm body 8B align");
IPC_STATIC_ASSERT(offsetof(IpcLogEntry, crc32) == 8U, "log crc32 offset");
IPC_STATIC_ASSERT((sizeof(IpcLogEntry) - 8U) % 8U == 0U, "log body 8B align");

uint64_t shm_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Relaxed 64-bit atomic word copy helpers:
 * Prevents C11/TSan data-race reports on seqlock payload copies while remaining
 * strictly ordered by the surrounding odd+fence_rel / fence_acq+even barriers. */
static inline void shm_atomic_words_store_rlx(void* shm_dst, const void* local_src, size_t nbytes) {
    uint64_t* dst = (uint64_t*)shm_dst;
    const uint8_t* src = (const uint8_t*)local_src;
    size_t nwords = nbytes / sizeof(uint64_t);
    for (size_t i = 0; i < nwords; ++i) {
        uint64_t w;
        memcpy(&w, src + i * sizeof(uint64_t), sizeof(uint64_t));
        __atomic_store_n(&dst[i], w, __ATOMIC_RELAXED);
    }
}

static inline void shm_atomic_words_load_rlx(void* local_dst, const void* shm_src, size_t nbytes) {
    const uint64_t* src = (const uint64_t*)shm_src;
    uint8_t* dst = (uint8_t*)local_dst;
    size_t nwords = nbytes / sizeof(uint64_t);
    for (size_t i = 0; i < nwords; ++i) {
        uint64_t w = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
        memcpy(dst + i * sizeof(uint64_t), &w, sizeof(uint64_t));
    }
}

static inline void shm_inc_stat_rw(const ShmBusHandle* h, ipc_atomic_u64_t* counter) {
    if (h && !h->read_only) {
        ipc_atomic_fetch_add_u64(counter, 1ULL);
    }
}

int shm_bus_open_create(ShmBusHandle* h, const char* name) {
    if (!h || !name) return -EINVAL;
    memset(h, 0, sizeof(*h));
    h->fd = -1;
    h->event_fd = -1;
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
        return -errno;
    }

    if (created) {
        if (ftruncate(fd, (off_t)sizeof(IpcShmRegion)) != 0) {
            int err = errno;
            fprintf(stderr, "[shm_bus] ERROR: ftruncate failed: %s\n", strerror(err));
            close(fd);
            shm_unlink(name);
            return -err;
        }
    } else {
        struct stat st;
        if (fstat(fd, &st) != 0 || (size_t)st.st_size != sizeof(IpcShmRegion)) {
            fprintf(stderr,
                    "[shm_bus] FATAL: SHM size mismatch (got=%lld expected=%zu); refusing to map\n",
                    (long long)st.st_size, sizeof(IpcShmRegion));
            close(fd);
            return -EINVAL;
        }
    }

    void* addr = mmap(NULL, sizeof(IpcShmRegion), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        int err = errno;
        fprintf(stderr, "[shm_bus] ERROR: mmap failed: %s\n", strerror(err));
        close(fd);
        return -err;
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
        ipc_atomic_thread_fence_rel();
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
            return -EPROTO;
        }
        /* Existing valid SHM: preserve all ring write_seq counters so reconnecting
         * writers continue monotonically from write_seq + 1. */
    }

    return 0;
}

int shm_bus_open_attach(ShmBusHandle* h, const char* name, int read_only) {
    if (!h || !name) return -EINVAL;
    memset(h, 0, sizeof(*h));
    h->fd = -1;
    h->event_fd = -1;
    strncpy(h->name, name, sizeof(h->name) - 1);

    int oflags = read_only ? O_RDONLY : O_RDWR;
    int fd = shm_open(name, oflags, 0666);
    if (fd < 0) {
        int err = errno;
        fprintf(stderr, "[shm_bus] ERROR: shm_open(%s) attach failed: %s\n", name, strerror(err));
        return -err;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size != sizeof(IpcShmRegion)) {
        fprintf(stderr,
                "[shm_bus] FATAL: SHM size mismatch (got=%lld expected=%zu); exiting\n",
                (long long)st.st_size, sizeof(IpcShmRegion));
        close(fd);
        return -EINVAL;
    }

    int prot = read_only ? PROT_READ : (PROT_READ | PROT_WRITE);
    void* addr = mmap(NULL, sizeof(IpcShmRegion), prot, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        int err = errno;
        fprintf(stderr, "[shm_bus] ERROR: mmap failed: %s\n", strerror(err));
        close(fd);
        return -err;
    }

    h->fd = fd;
    h->read_only = read_only ? 1 : 0;
    h->region = (IpcShmRegion*)addr;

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
        return -EPROTO;
    }

    return 0;
}

void shm_bus_close(ShmBusHandle* h) {
    if (!h) return;
    if (h->owns_event_fd && h->event_fd >= 0) {
        close(h->event_fd);
    }
    h->event_fd = -1;
    h->owns_event_fd = 0;
    if (h->region) {
        munmap(h->region, sizeof(IpcShmRegion));
        h->region = NULL;
    }
    if (h->fd >= 0) {
        close(h->fd);
        h->fd = -1;
    }
}

int shm_bus_attach_eventfd(ShmBusHandle* h, int efd, int take_ownership) {
    if (!h || efd < 0) return -EINVAL;
    if (h->owns_event_fd && h->event_fd >= 0) {
        close(h->event_fd);
    }
    h->event_fd = efd;
    h->owns_event_fd = take_ownership ? 1 : 0;
    return 0;
}

int shm_bus_notify(const ShmBusHandle* h) {
    if (!h || h->event_fd < 0) return 0;
    uint64_t val = 1ULL;
    ssize_t n;
    do {
        n = write(h->event_fd, &val, sizeof(val));
    } while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EAGAIN) return 0; /* already signaled */
    return (n == (ssize_t)sizeof(val)) ? 0 : -errno;
}

uint64_t shm_bus_drain_eventfd(const ShmBusHandle* h) {
    if (!h || h->event_fd < 0) return 0ULL;
    uint64_t val = 0ULL;
    ssize_t n;
    do {
        n = read(h->event_fd, &val, sizeof(val));
    } while (n < 0 && errno == EINTR);
    return (n == (ssize_t)sizeof(val)) ? val : 0ULL;
}

int shm_bus_send_fd(int uds_fd, int fd_to_send) {
    if (uds_fd < 0 || fd_to_send < 0) return -EINVAL;
    char tag = 'E';
    struct iovec iov;
    iov.iov_base = &tag;
    iov.iov_len = sizeof(tag);

    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));

    ssize_t n;
    do {
        n = sendmsg(uds_fd, &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    return (n == (ssize_t)sizeof(tag)) ? 0 : -errno;
}

int shm_bus_recv_fd(int uds_fd) {
    if (uds_fd < 0) return -EINVAL;
    char tag = 0;
    struct iovec iov;
    iov.iov_base = &tag;
    iov.iov_len = sizeof(tag);

    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);

    ssize_t n;
    do {
        n = recvmsg(uds_fd, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof(tag)) {
        return (n < 0) ? -errno : -EPIPE;
    }

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
        cmsg->cmsg_len != CMSG_LEN(sizeof(int))) {
        return -EPROTO;
    }
    int received_fd = -1;
    memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(int));
    return received_fd;
}

/* =========================================================================
 * Generic Seqlock Writer/Reader Helpers (ARM64 fence + TSan-clean word copy)
 * ========================================================================= */

#define DEFINE_SHM_WRITE_FUNC(func_name, ring_field, slot_field, cap_const, slot_type, payload_type, crc_fn) \
static int func_name(ShmBusHandle* h, const payload_type* p) {                                                \
    if (!h || !h->region || h->read_only || !p) return -EINVAL;                                               \
    uint64_t next_seq = ipc_atomic_load_rlx_u64(&h->region->ring_field.write_seq) + 1ULL;                     \
    uint32_t idx = (uint32_t)((next_seq - 1ULL) & (uint64_t)(cap_const - 1U));                                \
    slot_type* slot = &h->region->ring_field.slot_field[idx];                                                 \
                                                                                                              \
    /* Build deterministic zero-padded body locally before marking slot odd. */                               \
    uint8_t local_body[sizeof(slot_type) - 8U];                                                               \
    memset(local_body, 0, sizeof(local_body));                                                                \
    uint32_t crc = crc_fn(p);                                                                                 \
    memcpy(local_body, &crc, sizeof(crc));                                                                    \
    memcpy(local_body + 8U, p, sizeof(*p));                                                                   \
                                                                                                              \
    /* Seqlock write protocol (ARM64 safe): odd -> fence_rel -> body -> even(rel) -> write_seq(rel). */       \
    ipc_atomic_store_rlx_u64(&slot->slot_seq, (next_seq << 1) - 1ULL);                                        \
    ipc_atomic_thread_fence_rel();                                                                            \
    shm_atomic_words_store_rlx(&slot->crc32, local_body, sizeof(local_body));                                 \
    ipc_atomic_store_rel_u64(&slot->slot_seq, next_seq << 1);                                                 \
    ipc_atomic_store_rel_u64(&h->region->ring_field.write_seq, next_seq);                                     \
    if (h->event_fd >= 0) {                                                                                   \
        (void)shm_bus_notify(h);                                                                              \
    }                                                                                                         \
    return 0;                                                                                                 \
}

#define DEFINE_SHM_READ_AT_FUNC(func_name, ring_field, slot_field, cap_const, slot_type, payload_type, crc_fn) \
static int func_name(const ShmBusHandle* h, uint64_t seq_1based, payload_type* out) {                          \
    if (!h || !h->region || !out) return -EINVAL;                                                              \
    if (seq_1based == 0ULL) return -ENOENT;                                                                    \
    uint32_t idx = (uint32_t)((seq_1based - 1ULL) & (uint64_t)(cap_const - 1U));                               \
    const slot_type* slot = &h->region->ring_field.slot_field[idx];                                            \
    uint8_t local_body[sizeof(slot_type) - 8U];                                                                \
    payload_type local_payload;                                                                                \
                                                                                                               \
    for (uint32_t attempt = 0; attempt < SHM_BUS_MAX_RETRIES; ++attempt) {                                     \
        uint64_t s1 = ipc_atomic_load_acq_u64(&slot->slot_seq);                                                \
        if (s1 == 0ULL || (s1 & 1ULL) != 0ULL) {                                                               \
            continue;                                                                                          \
        }                                                                                                      \
        shm_atomic_words_load_rlx(local_body, &slot->crc32, sizeof(local_body));                               \
        ipc_atomic_thread_fence_acq();                                                                         \
        uint64_t s2 = ipc_atomic_load_rlx_u64(&slot->slot_seq);                                                \
        if (s2 != s1) {                                                                                        \
            continue;                                                                                          \
        }                                                                                                      \
        uint32_t stored_crc = 0U;                                                                              \
        memcpy(&stored_crc, local_body, sizeof(stored_crc));                                                   \
        memcpy(&local_payload, local_body + 8U, sizeof(local_payload));                                        \
        if (stored_crc != crc_fn(&local_payload)) {                                                            \
            shm_inc_stat_rw(h, &h->region->crc_mismatch_count);                                                \
            continue;                                                                                          \
        }                                                                                                      \
        *out = local_payload;                                                                                  \
        return 0;                                                                                              \
    }                                                                                                          \
    shm_inc_stat_rw(h, &h->region->dirty_read_drop_count);                                                     \
    return -EAGAIN;                                                                                            \
}

#define DEFINE_SHM_READ_LATEST_FUNC(func_name, read_at_fn, ring_field) \
static int func_name(const ShmBusHandle* h, payload_placeholder_t* out)

DEFINE_SHM_WRITE_FUNC(write_telemetry_impl, telemetry_ring, slots, IPC_TELEMETRY_RING_CAPACITY,
                      IpcTelemetrySlot, IpcTelemetryPayload, ipc_telemetry_crc)
DEFINE_SHM_READ_AT_FUNC(read_telemetry_at_impl, telemetry_ring, slots, IPC_TELEMETRY_RING_CAPACITY,
                        IpcTelemetrySlot, IpcTelemetryPayload, ipc_telemetry_crc)

DEFINE_SHM_WRITE_FUNC(write_control_impl, control_ring, slots, IPC_CONTROL_RING_CAPACITY,
                      IpcControlSlot, IpcControlPayload, ipc_control_crc)
DEFINE_SHM_READ_AT_FUNC(read_control_at_impl, control_ring, slots, IPC_CONTROL_RING_CAPACITY,
                        IpcControlSlot, IpcControlPayload, ipc_control_crc)

DEFINE_SHM_WRITE_FUNC(write_alarm_impl, alarm_ring, slots, IPC_ALARM_RING_CAPACITY,
                      IpcAlarmSlot, IpcAlarmEvent, ipc_alarm_crc)
DEFINE_SHM_READ_AT_FUNC(read_alarm_at_impl, alarm_ring, slots, IPC_ALARM_RING_CAPACITY,
                        IpcAlarmSlot, IpcAlarmEvent, ipc_alarm_crc)

DEFINE_SHM_WRITE_FUNC(write_log_impl, log_ring, entries, IPC_LOG_RING_CAPACITY,
                      IpcLogEntry, IpcLogPayload, ipc_log_payload_crc)
DEFINE_SHM_READ_AT_FUNC(read_log_at_impl, log_ring, entries, IPC_LOG_RING_CAPACITY,
                        IpcLogEntry, IpcLogPayload, ipc_log_payload_crc)

#undef DEFINE_SHM_READ_LATEST_FUNC

int shm_write_telemetry(ShmBusHandle* h, const IpcTelemetryPayload* p) {
    return write_telemetry_impl(h, p);
}

int shm_read_telemetry_ro(const ShmBusHandle* h, IpcTelemetryPayload* out) {
    if (!h || !h->region || !out) return -EINVAL;
    uint64_t wseq = ipc_atomic_load_acq_u64(&h->region->telemetry_ring.write_seq);
    if (wseq == 0ULL) return -ENOENT;
    return read_telemetry_at_impl(h, wseq, out);
}

int shm_write_control(ShmBusHandle* h, const IpcControlPayload* p) {
    return write_control_impl(h, p);
}

int shm_read_control_ro(const ShmBusHandle* h, IpcControlPayload* out) {
    if (!h || !h->region || !out) return -EINVAL;
    uint64_t wseq = ipc_atomic_load_acq_u64(&h->region->control_ring.write_seq);
    if (wseq == 0ULL) return -ENOENT;
    return read_control_at_impl(h, wseq, out);
}

int shm_write_alarm(ShmBusHandle* h, const IpcAlarmEvent* ev) {
    return write_alarm_impl(h, ev);
}

int shm_read_alarm_at(const ShmBusHandle* h, uint64_t seq_1based, IpcAlarmEvent* out) {
    return read_alarm_at_impl(h, seq_1based, out);
}

int shm_read_alarm_latest(const ShmBusHandle* h, IpcAlarmEvent* out) {
    if (!h || !h->region || !out) return -EINVAL;
    uint64_t wseq = ipc_atomic_load_acq_u64(&h->region->alarm_ring.write_seq);
    if (wseq == 0ULL) return -ENOENT;
    return read_alarm_at_impl(h, wseq, out);
}

int shm_log_append(ShmBusHandle* h, uint32_t level, const char* msg) {
    if (!h || !h->region || h->read_only || !msg) return -EINVAL;
    uint64_t next_seq = ipc_atomic_load_rlx_u64(&h->region->log_ring.write_seq) + 1ULL;
    IpcLogPayload payload;
    memset(&payload, 0, sizeof(payload));
    payload.timestamp_mono_ns = shm_mono_ns();
    payload.level = level;
    payload.seq = (uint32_t)next_seq;
    strncpy(payload.msg, msg, IPC_LOG_MSG_MAX - 1);
    payload.msg[IPC_LOG_MSG_MAX - 1] = '\0';
    return write_log_impl(h, &payload);
}

int shm_read_log_at(const ShmBusHandle* h, uint64_t seq_1based, IpcLogPayload* out) {
    if (!h || !h->region || !out) return -EINVAL;
    if (seq_1based == 0ULL) return -ENOENT;
    return read_log_at_impl(h, seq_1based, out);
}

size_t shm_read_logs_recent(const ShmBusHandle* h, IpcLogPayload* out_entries, size_t max_entries) {
    if (!h || !h->region || !out_entries || max_entries == 0U) return 0U;

    uint64_t wseq = ipc_atomic_load_acq_u64(&h->region->log_ring.write_seq);
    if (wseq == 0ULL) return 0U;

    uint64_t available = (wseq > IPC_LOG_RING_CAPACITY) ? (uint64_t)IPC_LOG_RING_CAPACITY : wseq;
    uint64_t want = ((uint64_t)max_entries < available) ? (uint64_t)max_entries : available;
    uint64_t start = wseq - want + 1ULL;

    size_t count = 0U;
    for (uint64_t s = start; s <= wseq; ++s) {
        IpcLogPayload entry;
        if (read_log_at_impl(h, s, &entry) != 0) continue;
        if (entry.seq != (uint32_t)s) continue;
        entry.msg[IPC_LOG_MSG_MAX - 1] = '\0';
        out_entries[count++] = entry;
    }
    return count;
}

size_t shm_log_dump_last_ns(const ShmBusHandle* h, uint64_t window_ns, const char* out_path) {
    if (!h || !h->region || !out_path) return 0;
    FILE* fp = fopen(out_path, "w");
    if (!fp) return 0;

    uint64_t now = shm_mono_ns();
    uint64_t wseq = ipc_atomic_load_acq_u64(&h->region->log_ring.write_seq);
    uint64_t start = (wseq > IPC_LOG_RING_CAPACITY) ? (wseq - IPC_LOG_RING_CAPACITY + 1ULL) : 1ULL;
    size_t count = 0;

    for (uint64_t s = start; wseq > 0ULL && s <= wseq; ++s) {
        IpcLogPayload entry;
        if (read_log_at_impl(h, s, &entry) != 0) continue;
        if (window_ns > 0ULL && now >= entry.timestamp_mono_ns &&
            (now - entry.timestamp_mono_ns) > window_ns) {
            continue;
        }
        fprintf(fp, "[%lu] lvl=%u seq=%u %s\n",
                (unsigned long)entry.timestamp_mono_ns, entry.level, entry.seq, entry.msg);
        ++count;
    }

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return count;
}

size_t shm_alarm_dump_recent(const ShmBusHandle* h, const char* out_path) {
    if (!h || !h->region || !out_path) return 0;
    FILE* fp = fopen(out_path, "w");
    if (!fp) return 0;

    uint64_t wseq = ipc_atomic_load_acq_u64(&h->region->alarm_ring.write_seq);
    uint64_t start = (wseq > IPC_ALARM_RING_CAPACITY) ? (wseq - IPC_ALARM_RING_CAPACITY + 1ULL) : 1ULL;
    size_t count = 0;

    for (uint64_t s = start; wseq > 0ULL && s <= wseq; ++s) {
        IpcAlarmEvent ev;
        if (read_alarm_at_impl(h, s, &ev) != 0) continue;
        fprintf(fp,
                "[%lu] id=%lu type=%u rec_state=%u track=%u cls=%u roi=[%d,%d,%d,%d] conf=%.2f file=%s\n",
                (unsigned long)ev.trigger_mono_ns, (unsigned long)ev.event_id,
                ev.event_type, ev.record_state, ev.track_id, ev.class_id,
                ev.roi_box[0], ev.roi_box[1], ev.roi_box[2], ev.roi_box[3],
                ev.confidence, ev.prerecord_file);
        ++count;
    }

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return count;
}
