#ifndef RK3576_IPC_SCHEMA_H_
#define RK3576_IPC_SCHEMA_H_

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>

#ifdef __cplusplus
#include <atomic>
typedef std::atomic<uint32_t> ipc_atomic_u32_t;
typedef std::atomic<uint64_t> ipc_atomic_u64_t;
static_assert(sizeof(ipc_atomic_u32_t) == sizeof(uint32_t), "atomic u32 size mismatch");
static_assert(alignof(ipc_atomic_u32_t) == alignof(uint32_t), "atomic u32 align mismatch");
static_assert(sizeof(ipc_atomic_u64_t) == sizeof(uint64_t), "atomic u64 size mismatch");
static_assert(alignof(ipc_atomic_u64_t) == alignof(uint64_t), "atomic u64 align mismatch");

static inline uint32_t ipc_atomic_load_acq_u32(const ipc_atomic_u32_t* p) {
    return p->load(std::memory_order_acquire);
}
static inline void ipc_atomic_store_rel_u32(ipc_atomic_u32_t* p, uint32_t v) {
    p->store(v, std::memory_order_release);
}
static inline uint64_t ipc_atomic_load_acq_u64(const ipc_atomic_u64_t* p) {
    return p->load(std::memory_order_acquire);
}
static inline void ipc_atomic_store_rel_u64(ipc_atomic_u64_t* p, uint64_t v) {
    p->store(v, std::memory_order_release);
}
static inline uint64_t ipc_atomic_fetch_add_u64(ipc_atomic_u64_t* p, uint64_t v) {
    return p->fetch_add(v, std::memory_order_acq_rel);
}
#else
#include <stdatomic.h>
typedef _Atomic uint32_t ipc_atomic_u32_t;
typedef _Atomic uint64_t ipc_atomic_u64_t;
_Static_assert(sizeof(ipc_atomic_u32_t) == sizeof(uint32_t), "atomic u32 size mismatch");
_Static_assert(_Alignof(ipc_atomic_u32_t) == _Alignof(uint32_t), "atomic u32 align mismatch");
_Static_assert(sizeof(ipc_atomic_u64_t) == sizeof(uint64_t), "atomic u64 size mismatch");
_Static_assert(_Alignof(ipc_atomic_u64_t) == _Alignof(uint64_t), "atomic u64 align mismatch");

static inline uint32_t ipc_atomic_load_acq_u32(const ipc_atomic_u32_t* p) {
    return atomic_load_explicit((ipc_atomic_u32_t*)p, memory_order_acquire);
}
static inline void ipc_atomic_store_rel_u32(ipc_atomic_u32_t* p, uint32_t v) {
    atomic_store_explicit(p, v, memory_order_release);
}
static inline uint64_t ipc_atomic_load_acq_u64(const ipc_atomic_u64_t* p) {
    return atomic_load_explicit((ipc_atomic_u64_t*)p, memory_order_acquire);
}
static inline void ipc_atomic_store_rel_u64(ipc_atomic_u64_t* p, uint64_t v) {
    atomic_store_explicit(p, v, memory_order_release);
}
static inline uint64_t ipc_atomic_fetch_add_u64(ipc_atomic_u64_t* p, uint64_t v) {
    return atomic_fetch_add_explicit(p, v, memory_order_acq_rel);
}
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define IPC_SHM_NAME_DEFAULT      "/rk3576_edge_ipc_v1"
#define IPC_SHM_MAGIC             0x524B3335U /* "RK35" */
#define IPC_SHM_ABI_VERSION       0x00010001U /* v1.1 */

#define IPC_COMMIT_MAGIC_EMPTY    0x00000000U
#define IPC_COMMIT_MAGIC_DIRTY    0xDEADBEEFU
#define IPC_COMMIT_MAGIC_VALID    0xC0AA17EDU

#define IPC_LOG_RING_CAPACITY     512U
#define IPC_LOG_MSG_MAX           120U
#define IPC_PRERECORD_CAPACITY    (256U * 1024U) /* 256 KB recent MPEG-TS ring */

#define IPC_OTA_VERSION_MAX       32U

enum IpcFsmState {
    IPC_FSM_IDLE     = 0,
    IPC_FSM_ACTIVE   = 1,
    IPC_FSM_COOLDOWN = 2
};

enum IpcAudioMode {
    IPC_AUDIO_OFF                 = 0,
    IPC_AUDIO_ACTIVE              = 1,
    IPC_AUDIO_DEGRADED_VIDEO_ONLY = 2
};

enum IpcOtaSlot {
    IPC_OTA_SLOT_A = 0,
    IPC_OTA_SLOT_B = 1
};

enum IpcOtaState {
    IPC_OTA_COMMITTED = 0,
    IPC_OTA_TRIAL     = 1,
    IPC_OTA_ROLLBACK  = 2
};

enum IpcCommandCode {
    IPC_CMD_NONE            = 0,
    IPC_CMD_SELF_TEST_START = 1,
    IPC_CMD_SELF_TEST_STOP  = 2,
    IPC_CMD_FORCE_IDR       = 3,
    IPC_CMD_RELOAD_CFG      = 4,
    IPC_CMD_SHUTDOWN        = 5
};

enum IpcLogLevel {
    IPC_LOG_DEBUG = 0,
    IPC_LOG_INFO  = 1,
    IPC_LOG_WARN  = 2,
    IPC_LOG_ERROR = 3,
    IPC_LOG_FATAL = 4
};

/* Self-contained IEEE 802.3 CRC32 (polynomial 0xEDB88320). */
static inline uint32_t ipc_crc32(const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)p[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = -(crc & 1U);
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

/* Header with strict magic/abi_version/struct_size/CRC32 validation. */
typedef struct IpcShmHeader {
    uint32_t magic;
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t header_crc32;
    uint64_t created_mono_ns;
    ipc_atomic_u32_t initialized;
    uint32_t reserved[9];
} IpcShmHeader;

static inline uint32_t ipc_header_compute_crc(const IpcShmHeader* hdr) {
    /* CRC over first 12 bytes (magic, abi_version, struct_size) + created_mono_ns */
    uint8_t buf[20];
    memcpy(buf + 0,  &hdr->magic, 4);
    memcpy(buf + 4,  &hdr->abi_version, 4);
    memcpy(buf + 8,  &hdr->struct_size, 4);
    memcpy(buf + 12, &hdr->created_mono_ns, 8);
    return ipc_crc32(buf, sizeof(buf));
}

static inline int ipc_header_validate(const IpcShmHeader* hdr, size_t expected_size) {
    if (!hdr) return -1;
    if (hdr->magic != IPC_SHM_MAGIC) return -2;
    if (hdr->abi_version != IPC_SHM_ABI_VERSION) return -3;
    if (hdr->struct_size != (uint32_t)expected_size) return -4;
    if (hdr->header_crc32 != ipc_header_compute_crc(hdr)) return -5;
    return 0;
}

typedef struct IpcNodeLatency {
    uint32_t last_us;
    uint32_t p50_us;
    uint32_t p95_us;
    uint32_t p99_us;
} IpcNodeLatency;

typedef struct IpcTelemetryPayload {
    uint64_t seq;
    uint64_t timestamp_mono_ns;
    uint64_t heartbeat_mono_ns;
    uint32_t producer_pid;
    uint32_t width;
    uint32_t height;
    float    fps;
    uint32_t bitrate_kbps;
    uint32_t target_bitrate_kbps;
    uint32_t gop_len;
    uint64_t idr_count;

    /* Five-node CLOCK_MONOTONIC pipeline latencies */
    IpcNodeLatency lat_capture;
    IpcNodeLatency lat_preprocess;
    IpcNodeLatency lat_encode;
    IpcNodeLatency lat_npu;
    IpcNodeLatency lat_stream;
    uint32_t e2e_p50_us;
    uint32_t e2e_p95_us;
    uint32_t e2e_p99_us;

    /* NPU / ROI / FSM */
    uint32_t npu_enabled;
    uint64_t npu_dropped_frames;
    uint64_t npu_infer_ok_count;
    uint64_t npu_infer_err_count;
    uint32_t roi_count;
    uint32_t fsm_state;      /* enum IpcFsmState */
    uint32_t track_count;
    uint32_t codec_type;     /* 0=H.264, 1=H.265 */

    /* Weak-network RTCP / AIMD */
    float    rtcp_loss_pct;
    float    rtcp_jitter_ms;
    float    rtcp_rtt_ms;

    /* Async recorder */
    uint32_t rec_queue_depth;
    uint64_t rec_dropped_frames;
    uint32_t rec_active_segment;

    /* Audio */
    uint32_t audio_mode;     /* enum IpcAudioMode */
    uint64_t audio_xrun_count;

    /* System health */
    float    soc_temp_c;
    uint32_t vm_rss_kb;
    uint32_t open_fds;
    uint32_t self_test_active;
    uint32_t self_test_passed;
    uint32_t reserved[4];
} IpcTelemetryPayload;

typedef struct IpcTelemetrySlot {
    ipc_atomic_u32_t commit_magic;
    uint32_t crc32;
    IpcTelemetryPayload payload;
} IpcTelemetrySlot;

typedef struct IpcControlPayload {
    uint64_t command_seq;
    uint32_t command_code;           /* enum IpcCommandCode */
    uint32_t ota_active_slot;        /* enum IpcOtaSlot */
    uint32_t ota_state;              /* enum IpcOtaState */
    uint32_t ota_trial_failures;
    uint32_t ota_trial_remaining_sec;
    uint32_t watchdog_enabled;
    uint32_t daemon_pid;
    uint64_t daemon_heartbeat_mono_ns;
    uint64_t restart_count;
    uint64_t blackbox_count;
    char     ota_version[IPC_OTA_VERSION_MAX];
    char     ota_blacklisted_version[IPC_OTA_VERSION_MAX];
} IpcControlPayload;

typedef struct IpcControlSlot {
    ipc_atomic_u32_t commit_magic;
    uint32_t crc32;
    IpcControlPayload payload;
} IpcControlSlot;

typedef struct IpcLogEntry {
    ipc_atomic_u32_t commit_magic;
    uint32_t crc32;
    uint64_t timestamp_mono_ns;
    uint32_t level;
    uint32_t seq;
    char     msg[IPC_LOG_MSG_MAX];
} IpcLogEntry;

typedef struct IpcLogRing {
    ipc_atomic_u64_t write_seq;
    IpcLogEntry entries[IPC_LOG_RING_CAPACITY];
} IpcLogRing;

typedef struct IpcPrerecordRing {
    ipc_atomic_u64_t write_seq;
    ipc_atomic_u32_t valid_bytes;
    uint32_t capacity;
    uint8_t  data[IPC_PRERECORD_CAPACITY];
} IpcPrerecordRing;

typedef struct IpcShmRegion {
    IpcShmHeader header;

    pthread_mutex_t  telemetry_mutex;
    ipc_atomic_u32_t active_telemetry_idx;
    IpcTelemetrySlot telemetry_slots[2];

    pthread_mutex_t  control_mutex;
    ipc_atomic_u32_t active_control_idx;
    IpcControlSlot   control_slots[2];

    ipc_atomic_u64_t dirty_rollback_count;
    ipc_atomic_u64_t mutex_timeout_count;

    IpcLogRing       log_ring;
    IpcPrerecordRing prerecord_ring;
} IpcShmRegion;

static inline uint32_t ipc_telemetry_crc(const IpcTelemetryPayload* p) {
    return ipc_crc32(p, sizeof(*p));
}

static inline uint32_t ipc_control_crc(const IpcControlPayload* p) {
    return ipc_crc32(p, sizeof(*p));
}

static inline uint32_t ipc_log_entry_crc(const IpcLogEntry* e) {
    /* CRC over timestamp_mono_ns, level, seq, msg */
    uint8_t buf[sizeof(uint64_t) + sizeof(uint32_t) * 2 + IPC_LOG_MSG_MAX];
    size_t off = 0;
    memcpy(buf + off, &e->timestamp_mono_ns, sizeof(e->timestamp_mono_ns));
    off += sizeof(e->timestamp_mono_ns);
    memcpy(buf + off, &e->level, sizeof(e->level));
    off += sizeof(e->level);
    memcpy(buf + off, &e->seq, sizeof(e->seq));
    off += sizeof(e->seq);
    memcpy(buf + off, e->msg, IPC_LOG_MSG_MAX);
    return ipc_crc32(buf, sizeof(buf));
}

#ifdef __cplusplus
}
#endif

#endif /* RK3576_IPC_SCHEMA_H_ */
