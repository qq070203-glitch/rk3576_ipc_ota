#ifndef RK3576_IPC_SCHEMA_H_
#define RK3576_IPC_SCHEMA_H_

/*
 * Single Source of Truth: rk3576_ipc_ota/include/ipc_schema.h
 *
 * Shared-memory ABI v2.0 (0x00020000U) for rk3576_edge_vision <-> rk3576_ipc_ota.
 *
 * Lock-Free & Layout Rules:
 *   1. ZERO pthread mutexes, ZERO raw pointers, ZERO C++ STL containers.
 *   2. Natural alignment ONLY + explicit `_pad*` fields (NO __attribute__((packed))).
 *      Every payload/slot/ring/region size & critical offset is locked by compile-time
 *      static assertions.
 *   3. Writers MUST zero-initialize every payload struct (`memset(p, 0, sizeof(*p))`
 *      or `{0}` / value-initialization) before populating fields and computing CRC32,
 *      so `_pad*`/`reserved` bytes are deterministic across processes.
 *   4. Every ring channel is strictly SINGLE-WRITER (SPSC or SPMC): concurrent
 *      multi-writer access to the same ring is FORBIDDEN.
 *   5. Anti-tearing SPMC Read Protocol (per slot, bounded retries):
 *        (a) Read `s1 = ipc_atomic_load_acq_u64(&slot->slot_seq)`.
 *            If `s1 == 0` (empty) or `(s1 & 1U) != 0U` (writer in progress / killed
 *            mid-write), reject and retry (max SHM_BUS_MAX_RETRIES, never spin forever).
 *        (b) Copy `crc32` and `payload` into local stack buffer (using relaxed 64-bit
 *            atomic word loads for C11/TSan data-race freedom).
 *        (c) Issue `ipc_atomic_thread_fence_acq()`.
 *        (d) Re-read `s2 = ipc_atomic_load_rlx_u64(&slot->slot_seq)`.
 *            Require `s2 == s1` (no wrap-around overwrite during copy).
 *        (e) Verify `crc32 == ipc_*_crc(&local_payload)` (IEEE 802.3 CRC32).
 *   6. Writer Commit Protocol (single writer only):
 *        (a) Compute `next_seq = ipc_atomic_load_rlx_u64(&ring->write_seq) + 1`,
 *            `idx = (next_seq - 1) & (CAP - 1)` (reconnecting writers continue from
 *            existing `write_seq + 1` rather than resetting to 0).
 *        (b) Store odd `slot_seq = (next_seq << 1) - 1` (relaxed or release), then
 *            issue `ipc_atomic_thread_fence_rel()` so ARM64 (RK3576) cannot reorder
 *            payload writes ahead of the odd sequence marker.
 *        (c) Write zero-initialized `payload` and `crc32 = ipc_*_crc(&payload)`
 *            (using relaxed 64-bit atomic word stores for C11/TSan data-race freedom).
 *        (d) Store even `slot_seq = (next_seq << 1)` with release order.
 *        (e) Store `write_seq = next_seq` with release order, then optionally wake
 *            peer via `eventfd` (inherited via `fork` or passed once at connect
 *            handshake via `UDS SCM_RIGHTS`).
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define IPC_CACHELINE_SIZE 64U

#ifdef __cplusplus
#include <atomic>
#define IPC_ALIGNAS(n)                alignas(n)
#define IPC_STATIC_ASSERT(cond, msg)  static_assert((cond), msg)

typedef std::atomic<uint32_t> ipc_atomic_u32_t;
typedef std::atomic<uint64_t> ipc_atomic_u64_t;

IPC_STATIC_ASSERT(sizeof(ipc_atomic_u32_t) == sizeof(uint32_t), "atomic u32 size mismatch");
IPC_STATIC_ASSERT(alignof(ipc_atomic_u32_t) == alignof(uint32_t), "atomic u32 align mismatch");
IPC_STATIC_ASSERT(sizeof(ipc_atomic_u64_t) == sizeof(uint64_t), "atomic u64 size mismatch");
IPC_STATIC_ASSERT(alignof(ipc_atomic_u64_t) == alignof(uint64_t), "atomic u64 align mismatch");

#if __cplusplus >= 201703L
IPC_STATIC_ASSERT(std::atomic<uint32_t>::is_always_lock_free,
                  "std::atomic<uint32_t> must be always lock-free for cross-process SHM");
IPC_STATIC_ASSERT(std::atomic<uint64_t>::is_always_lock_free,
                  "std::atomic<uint64_t> must be always lock-free for cross-process SHM");
#elif defined(__GCC_ATOMIC_INT_LOCK_FREE) && defined(__GCC_ATOMIC_LLONG_LOCK_FREE)
IPC_STATIC_ASSERT(__GCC_ATOMIC_INT_LOCK_FREE == 2,
                  "32-bit atomic must be always lock-free for cross-process SHM");
IPC_STATIC_ASSERT(__GCC_ATOMIC_LLONG_LOCK_FREE == 2,
                  "64-bit atomic must be always lock-free for cross-process SHM");
#endif

static inline uint32_t ipc_atomic_load_acq_u32(const ipc_atomic_u32_t* p) {
    return p->load(std::memory_order_acquire);
}
static inline void ipc_atomic_store_rel_u32(ipc_atomic_u32_t* p, uint32_t v) {
    p->store(v, std::memory_order_release);
}
static inline uint64_t ipc_atomic_load_rlx_u64(const ipc_atomic_u64_t* p) {
    return p->load(std::memory_order_relaxed);
}
static inline uint64_t ipc_atomic_load_acq_u64(const ipc_atomic_u64_t* p) {
    return p->load(std::memory_order_acquire);
}
static inline void ipc_atomic_store_rlx_u64(ipc_atomic_u64_t* p, uint64_t v) {
    p->store(v, std::memory_order_relaxed);
}
static inline void ipc_atomic_store_rel_u64(ipc_atomic_u64_t* p, uint64_t v) {
    p->store(v, std::memory_order_release);
}
static inline uint64_t ipc_atomic_fetch_add_u64(ipc_atomic_u64_t* p, uint64_t v) {
    return p->fetch_add(v, std::memory_order_acq_rel);
}
static inline void ipc_atomic_thread_fence_acq(void) {
    std::atomic_thread_fence(std::memory_order_acquire);
}
static inline void ipc_atomic_thread_fence_rel(void) {
    std::atomic_thread_fence(std::memory_order_release);
}
#else
#include <stdalign.h>
#include <stdatomic.h>
#define IPC_ALIGNAS(n)                _Alignas(n)
#define IPC_STATIC_ASSERT(cond, msg)  _Static_assert((cond), msg)

typedef _Atomic uint32_t ipc_atomic_u32_t;
typedef _Atomic uint64_t ipc_atomic_u64_t;

IPC_STATIC_ASSERT(sizeof(ipc_atomic_u32_t) == sizeof(uint32_t), "atomic u32 size mismatch");
IPC_STATIC_ASSERT(_Alignof(ipc_atomic_u32_t) == _Alignof(uint32_t), "atomic u32 align mismatch");
IPC_STATIC_ASSERT(sizeof(ipc_atomic_u64_t) == sizeof(uint64_t), "atomic u64 size mismatch");
IPC_STATIC_ASSERT(_Alignof(ipc_atomic_u64_t) == _Alignof(uint64_t), "atomic u64 align mismatch");
IPC_STATIC_ASSERT(ATOMIC_INT_LOCK_FREE == 2,
                  "C11 32-bit atomic must be always lock-free for cross-process SHM");
IPC_STATIC_ASSERT(ATOMIC_LLONG_LOCK_FREE == 2,
                  "C11 64-bit atomic must be always lock-free for cross-process SHM");

static inline uint32_t ipc_atomic_load_acq_u32(const ipc_atomic_u32_t* p) {
    return atomic_load_explicit((ipc_atomic_u32_t*)p, memory_order_acquire);
}
static inline void ipc_atomic_store_rel_u32(ipc_atomic_u32_t* p, uint32_t v) {
    atomic_store_explicit(p, v, memory_order_release);
}
static inline uint64_t ipc_atomic_load_rlx_u64(const ipc_atomic_u64_t* p) {
    return atomic_load_explicit((ipc_atomic_u64_t*)p, memory_order_relaxed);
}
static inline uint64_t ipc_atomic_load_acq_u64(const ipc_atomic_u64_t* p) {
    return atomic_load_explicit((ipc_atomic_u64_t*)p, memory_order_acquire);
}
static inline void ipc_atomic_store_rlx_u64(ipc_atomic_u64_t* p, uint64_t v) {
    atomic_store_explicit(p, v, memory_order_relaxed);
}
static inline void ipc_atomic_store_rel_u64(ipc_atomic_u64_t* p, uint64_t v) {
    atomic_store_explicit(p, v, memory_order_release);
}
static inline uint64_t ipc_atomic_fetch_add_u64(ipc_atomic_u64_t* p, uint64_t v) {
    return atomic_fetch_add_explicit(p, v, memory_order_acq_rel);
}
static inline void ipc_atomic_thread_fence_acq(void) {
    atomic_thread_fence(memory_order_acquire);
}
static inline void ipc_atomic_thread_fence_rel(void) {
    atomic_thread_fence(memory_order_release);
}
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Protocol Constants
 * ========================================================================= */

#define IPC_SHM_NAME_DEFAULT        "/rk3576_edge_ipc_v1"
#define IPC_SHM_MAGIC               0x524B3335U /* "RK35" */
#define IPC_SHM_ABI_VERSION         0x00020000U /* v2.0: pure lock-free SPSC/SPMC */

/* Ring capacities MUST be powers of 2 and >= 8 for bitmask indexing: (seq - 1) & (CAP - 1). */
#define IPC_TELEMETRY_RING_CAPACITY 16U
#define IPC_CONTROL_RING_CAPACITY   8U
#define IPC_ALARM_RING_CAPACITY     32U
#define IPC_LOG_RING_CAPACITY       512U

#define IPC_LOG_MSG_MAX             120U
#define IPC_ALARM_FILE_MAX          128U /* NUL-terminated relative filename only */
#define IPC_OTA_VERSION_MAX         32U

#define IPC_OTA_TRIAL_WINDOW_SEC    30U  /* OTA health trial window (seconds) */
#define IPC_WATCHDOG_HANG_SEC       5U   /* Consecutive FPS==0 hang threshold after warmup */

IPC_STATIC_ASSERT((IPC_TELEMETRY_RING_CAPACITY >= 8U) &&
                  ((IPC_TELEMETRY_RING_CAPACITY & (IPC_TELEMETRY_RING_CAPACITY - 1U)) == 0U),
                  "IPC_TELEMETRY_RING_CAPACITY must be power of 2 and >= 8");
IPC_STATIC_ASSERT((IPC_CONTROL_RING_CAPACITY >= 8U) &&
                  ((IPC_CONTROL_RING_CAPACITY & (IPC_CONTROL_RING_CAPACITY - 1U)) == 0U),
                  "IPC_CONTROL_RING_CAPACITY must be power of 2 and >= 8");
IPC_STATIC_ASSERT((IPC_ALARM_RING_CAPACITY >= 8U) &&
                  ((IPC_ALARM_RING_CAPACITY & (IPC_ALARM_RING_CAPACITY - 1U)) == 0U),
                  "IPC_ALARM_RING_CAPACITY must be power of 2 and >= 8");
IPC_STATIC_ASSERT((IPC_LOG_RING_CAPACITY >= 8U) &&
                  ((IPC_LOG_RING_CAPACITY & (IPC_LOG_RING_CAPACITY - 1U)) == 0U),
                  "IPC_LOG_RING_CAPACITY must be power of 2 and >= 8");

/* =========================================================================
 * Protocol Enumerations
 * ========================================================================= */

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
    IPC_CMD_RELOAD_CFG      = 3,
    IPC_CMD_SHUTDOWN        = 4
};

enum IpcAlarmType {
    IPC_ALARM_NONE          = 0,
    IPC_ALARM_ROI_INTRUSION = 1,
    IPC_ALARM_LOITERING     = 2,
    IPC_ALARM_LINE_CROSSING = 3,
    IPC_ALARM_AUDIO_FAULT   = 4
};

enum IpcAlarmRecordState {
    IPC_ALARM_REC_PENDING   = 0,
    IPC_ALARM_REC_WRITING   = 1,
    IPC_ALARM_REC_COMMITTED = 2,
    IPC_ALARM_REC_DROPPED   = 3
};

enum IpcLogLevel {
    IPC_LOG_DEBUG = 0,
    IPC_LOG_INFO  = 1,
    IPC_LOG_WARN  = 2,
    IPC_LOG_ERROR = 3,
    IPC_LOG_FATAL = 4
};

/* =========================================================================
 * IEEE 802.3 CRC32 (polynomial 0xEDB88320)
 * ========================================================================= */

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

/* =========================================================================
 * Shared-Memory Header (64-byte aligned, 64 bytes)
 * ========================================================================= */

typedef struct IpcShmHeader {
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) uint32_t magic; /* 0  (4) */
    uint32_t         abi_version;                   /* 4  (4) */
    uint32_t         struct_size;                   /* 8  (4) */
    uint32_t         header_crc32;                  /* 12 (4) */
    uint64_t         created_mono_ns;               /* 16 (8) */
    ipc_atomic_u32_t initialized;                   /* 24 (4) 0=init, 1=ready */
    uint32_t         _pad0;                         /* 28 (4) */
    uint32_t         reserved[8];                   /* 32 (32) */
} IpcShmHeader;

static inline uint32_t ipc_header_compute_crc(const IpcShmHeader* hdr) {
    /* CRC over magic, abi_version, struct_size, and created_mono_ns. */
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

/* =========================================================================
 * Channel 1: Telemetry / Business Heartbeat Ring (SPMC)
 * ========================================================================= */

typedef struct IpcNodeLatency {
    uint32_t last_us; /* 0  (4) */
    uint32_t p50_us;  /* 4  (4) */
    uint32_t p95_us;  /* 8  (4) */
    uint32_t p99_us;  /* 12 (4) */
} IpcNodeLatency;

/* Writer MUST zero-initialize (`memset(p, 0, sizeof(*p))`) before filling & CRC32. */
typedef struct IpcTelemetryPayload {
    /* Timestamps & sequence (0..31) */
    uint64_t seq;                    /* 0   (8) */
    uint64_t timestamp_mono_ns;      /* 8   (8) */
    uint64_t heartbeat_mono_ns;      /* 16  (8) */
    uint64_t process_start_mono_ns;  /* 24  (8) CLOCK_MONOTONIC at worker startup (warmup bound) */

    /* Video & stream metrics (32..79) */
    uint64_t idr_count;              /* 32  (8) */
    uint32_t producer_pid;           /* 40  (4) */
    uint32_t pipeline_ready;         /* 44  (4) 0=startup warmup, 1=ready (hang check active) */
    uint32_t width;                  /* 48  (4) */
    uint32_t height;                 /* 52  (4) */
    float    fps;                    /* 56  (4) Capture/pipeline FPS */
    float    stream_fps;             /* 60  (4) ZLMediaKit push/output FPS */
    uint32_t bitrate_kbps;           /* 64  (4) */
    uint32_t target_bitrate_kbps;    /* 68  (4) */
    uint32_t gop_len;                /* 72  (4) */
    uint32_t codec_type;             /* 76  (4) 0=H.264, 1=H.265 */

    /* Five-node CLOCK_MONOTONIC pipeline latencies (80..175) */
    IpcNodeLatency lat_capture;      /* 80  (16) */
    IpcNodeLatency lat_preprocess;   /* 96  (16) */
    IpcNodeLatency lat_encode;       /* 112 (16) */
    IpcNodeLatency lat_npu;          /* 128 (16) includes inference P99 latency */
    IpcNodeLatency lat_stream;       /* 144 (16) */
    uint32_t e2e_p50_us;             /* 160 (4) */
    uint32_t e2e_p95_us;             /* 164 (4) */
    uint32_t e2e_p99_us;             /* 168 (4) */
    uint32_t _pad0;                  /* 172 (4) explicit alignment pad */

    /* NPU / Dynamic ROI / ByteTrack FSM (176..215) */
    uint64_t npu_dropped_frames;     /* 176 (8) */
    uint64_t npu_infer_ok_count;     /* 184 (8) */
    uint64_t npu_infer_err_count;    /* 192 (8) */
    uint32_t npu_enabled;            /* 200 (4) */
    uint32_t roi_count;              /* 204 (4) */
    uint32_t fsm_state;              /* 208 (4) enum IpcFsmState */
    uint32_t track_count;            /* 212 (4) */

    /* Async recorder backlog (216..231) */
    uint64_t rec_dropped_frames;     /* 216 (8) */
    uint32_t rec_queue_depth;        /* 224 (4) */
    uint32_t rec_active_segment;     /* 228 (4) */

    /* Audio: ALSA XRUN, Clock Drift A/V sync, standalone UDP Jitter Buffer (232..255) */
    uint64_t audio_xrun_count;       /* 232 (8) */
    uint32_t audio_mode;             /* 240 (4) enum IpcAudioMode */
    float    av_sync_offset_ms;      /* 244 (4) Signed A/V sync offset (target |offset| < 40 ms) */
    float    audio_udp_jitter_ms;    /* 248 (4) Standalone audio UDP Jitter Buffer jitter */
    float    audio_udp_loss_pct;     /* 252 (4) Standalone audio UDP Jitter Buffer packet loss % */

    /* System health & reserved (256..295) */
    float    soc_temp_c;             /* 256 (4) */
    uint32_t vm_rss_kb;              /* 260 (4) */
    uint32_t open_fds;               /* 264 (4) */
    uint32_t self_test_active;       /* 268 (4) */
    uint32_t self_test_passed;       /* 272 (4) */
    uint32_t reserved[5];            /* 276 (20) */
} IpcTelemetryPayload;

typedef struct IpcTelemetrySlot {
    ipc_atomic_u64_t    slot_seq;    /* 0  (8) 0=empty, odd=writing, even=committed (2*seq) */
    uint32_t            crc32;       /* 8  (4) IEEE 802.3 CRC32 over payload */
    uint32_t            _pad0;       /* 12 (4) explicit alignment pad */
    IpcTelemetryPayload payload;     /* 16 (296) */
} IpcTelemetrySlot;

/*
 * Single-Writer Constraint (SPMC):
 *   ONLY rk3576_edge_vision (single telemetry-publishing thread) may write to
 *   IpcTelemetryRing. Watchdog daemon (`edge_daemon`) and CLI tools are strictly
 *   read-only consumers using the anti-tearing seq + acquire + CRC32 read protocol.
 */
typedef struct IpcTelemetryRing {
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) ipc_atomic_u64_t write_seq; /* last committed 1-based seq */
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) IpcTelemetrySlot slots[IPC_TELEMETRY_RING_CAPACITY];
} IpcTelemetryRing;

/* =========================================================================
 * Channel 2: Control & OTA Status Ring (SPMC)
 * ========================================================================= */

/* Writer MUST zero-initialize (`memset(p, 0, sizeof(*p))`) before filling & CRC32. */
typedef struct IpcControlPayload {
    uint64_t command_seq;              /* 0   (8) */
    uint64_t daemon_heartbeat_mono_ns; /* 8   (8) */
    /*
     * CLOCK_MONOTONIC timestamp when the current 30-second OTA health trial started.
     * NOTE: CLOCK_MONOTONIC is ONLY valid for in-boot 30s countdown calculation;
     * across power-loss/reboot, OTA trial & rollback state MUST be persisted on disk
     * (dual-copy CRC32 state file + fsync) so rollback survives arbitrary power cuts.
     */
    uint64_t ota_trial_start_mono_ns;  /* 16  (8) */
    uint64_t restart_count;            /* 24  (8) */
    uint64_t blackbox_count;           /* 32  (8) */
    uint32_t command_code;             /* 40  (4) enum IpcCommandCode */
    uint32_t ota_active_slot;          /* 44  (4) enum IpcOtaSlot */
    uint32_t ota_state;                /* 48  (4) enum IpcOtaState */
    uint32_t ota_trial_failures;       /* 52  (4) */
    uint32_t ota_trial_window_sec;     /* 56  (4) default IPC_OTA_TRIAL_WINDOW_SEC (30) */
    uint32_t ota_trial_remaining_sec;  /* 60  (4) */
    uint32_t watchdog_enabled;         /* 64  (4) */
    uint32_t daemon_pid;               /* 68  (4) */
    char     ota_version[IPC_OTA_VERSION_MAX];             /* 72  (32) NUL-terminated */
    char     ota_blacklisted_version[IPC_OTA_VERSION_MAX]; /* 104 (32) NUL-terminated */
    uint32_t reserved[4];              /* 136 (16) */
} IpcControlPayload;

typedef struct IpcControlSlot {
    ipc_atomic_u64_t  slot_seq;        /* 0  (8) 0=empty, odd=writing, even=committed (2*seq) */
    uint32_t          crc32;           /* 8  (4) IEEE 802.3 CRC32 over payload */
    uint32_t          _pad0;           /* 12 (4) explicit alignment pad */
    IpcControlPayload payload;         /* 16 (152) */
} IpcControlSlot;

/*
 * Single-Writer Constraint (SPMC):
 *   ONLY edge_daemon (single-threaded epoll+signalfd event loop) may write to
 *   IpcControlRing. rk3576_edge_vision and CLI tools are strictly read-only
 *   consumers using the anti-tearing seq + acquire + CRC32 read protocol.
 */
typedef struct IpcControlRing {
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) ipc_atomic_u64_t write_seq; /* last committed 1-based seq */
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) IpcControlSlot   slots[IPC_CONTROL_RING_CAPACITY];
} IpcControlRing;

/* =========================================================================
 * Channel 3: Structured Alarm Event Ring (SPMC)
 * ========================================================================= */

/* Writer MUST zero-initialize (`memset(p, 0, sizeof(*p))`) before filling & CRC32. */
typedef struct IpcAlarmEvent {
    uint64_t event_id;                           /* 0   (8) monotonic alarm ID */
    uint64_t trigger_mono_ns;                    /* 8   (8) CLOCK_MONOTONIC trigger time */
    uint32_t event_type;                         /* 16  (4) enum IpcAlarmType */
    uint32_t record_state;                       /* 20  (4) enum IpcAlarmRecordState */
    uint32_t track_id;                           /* 24  (4) ByteTrack target ID */
    uint32_t class_id;                           /* 28  (4) detector class ID */
    int32_t  roi_box[4];                         /* 32  (16) [x, y, w, h] in frame pixels */
    float    confidence;                         /* 48  (4) detection score [0.0, 1.0] */
    uint32_t _pad0;                              /* 52  (4) explicit alignment pad */
    /* Fixed-size NUL-terminated RELATIVE filename only (no directory prefix). */
    char     prerecord_file[IPC_ALARM_FILE_MAX]; /* 56  (128) */
    uint32_t reserved[4];                        /* 184 (16) */
} IpcAlarmEvent;

typedef struct IpcAlarmSlot {
    ipc_atomic_u64_t slot_seq;                   /* 0  (8) 0=empty, odd=writing, even=committed */
    uint32_t         crc32;                      /* 8  (4) IEEE 802.3 CRC32 over payload */
    uint32_t         _pad0;                      /* 12 (4) explicit alignment pad */
    IpcAlarmEvent    payload;                    /* 16 (200) */
} IpcAlarmSlot;

/*
 * Single-Writer Constraint (SPMC):
 *   ONLY rk3576_edge_vision (single alarm/ROI publisher thread) may write to
 *   IpcAlarmRing. Watchdog daemon, blackbox dumper, and CLI tools are strictly
 *   read-only consumers using the anti-tearing seq + acquire + CRC32 read protocol.
 */
typedef struct IpcAlarmRing {
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) ipc_atomic_u64_t write_seq; /* last committed 1-based seq */
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) IpcAlarmSlot     slots[IPC_ALARM_RING_CAPACITY];
} IpcAlarmRing;

/* =========================================================================
 * Channel 4: Pre-Crash Flight-Recorder Log Ring (SPMC)
 * ========================================================================= */

/* Writer MUST zero-initialize (`memset(p, 0, sizeof(*p))`) before filling & CRC32. */
typedef struct IpcLogPayload {
    uint64_t timestamp_mono_ns;          /* 0   (8) */
    uint32_t level;                      /* 8   (4) enum IpcLogLevel */
    uint32_t seq;                        /* 12  (4) producer log sequence */
    char     msg[IPC_LOG_MSG_MAX];       /* 16  (120) NUL-terminated message */
} IpcLogPayload;

typedef struct IpcLogEntry {
    ipc_atomic_u64_t slot_seq;           /* 0  (8) 0=empty, odd=writing, even=committed (2*seq) */
    uint32_t         crc32;              /* 8  (4) IEEE 802.3 CRC32 over payload */
    uint32_t         _pad0;              /* 12 (4) explicit alignment pad */
    IpcLogPayload    payload;            /* 16 (136) */
} IpcLogEntry;

/*
 * Single-Writer Constraint (SPMC):
 *   ONLY the supervised worker process (rk3576_edge_vision, serialized through a
 *   single log-publishing thread or process-local mutex) may write to IpcLogRing
 *   so pre-crash logs survive worker crashes for lightweight blackbox capture.
 *   edge_daemon is strictly a READ-ONLY consumer (blackbox dump); edge_daemon
 *   MUST log its own operational events via spdlog/journald, NEVER via IpcLogRing.
 */
typedef struct IpcLogRing {
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) ipc_atomic_u64_t write_seq; /* last committed 1-based seq */
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) IpcLogEntry      entries[IPC_LOG_RING_CAPACITY];
} IpcLogRing;

/* =========================================================================
 * Top-Level Shared-Memory Region
 * ========================================================================= */

typedef struct IpcShmRegion {
    IpcShmHeader header; /* 0..63 (64) */

    /* Diagnostic atomic counters isolated on a dedicated 64-byte cache line. */
    IPC_ALIGNAS(IPC_CACHELINE_SIZE) ipc_atomic_u64_t dirty_read_drop_count; /* 64  (8) */
    ipc_atomic_u64_t crc_mismatch_count;                                    /* 72  (8) */
    uint64_t         _diag_pad[6];                                          /* 80  (48) */

    /* Four single-writer lock-free SPSC/SPMC ring channels (no pthread_mutex_t). */
    IpcTelemetryRing telemetry_ring; /* Writer: rk3576_edge_vision */
    IpcControlRing   control_ring;   /* Writer: edge_daemon */
    IpcAlarmRing     alarm_ring;     /* Writer: rk3576_edge_vision */
    IpcLogRing       log_ring;       /* Writer: rk3576_edge_vision */
} IpcShmRegion;

/* =========================================================================
 * Compile-Time ABI Layout Assertions (Natural Alignment, Zero Implicit Pad)
 * ========================================================================= */

IPC_STATIC_ASSERT(sizeof(IpcShmHeader)        == 64U,    "IpcShmHeader size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcNodeLatency)      == 16U,    "IpcNodeLatency size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcTelemetryPayload) == 296U,   "IpcTelemetryPayload size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcTelemetrySlot)    == 312U,   "IpcTelemetrySlot size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcTelemetryRing)    == 5056U,  "IpcTelemetryRing size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcControlPayload)   == 152U,   "IpcControlPayload size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcControlSlot)      == 168U,   "IpcControlSlot size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcControlRing)      == 1408U,  "IpcControlRing size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcAlarmEvent)       == 200U,   "IpcAlarmEvent size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcAlarmSlot)        == 216U,   "IpcAlarmSlot size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcAlarmRing)        == 6976U,  "IpcAlarmRing size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcLogPayload)       == 136U,   "IpcLogPayload size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcLogEntry)         == 152U,   "IpcLogEntry size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcLogRing)          == 77888U, "IpcLogRing size mismatch");
IPC_STATIC_ASSERT(sizeof(IpcShmRegion)        == 91456U, "IpcShmRegion size mismatch");

IPC_STATIC_ASSERT(offsetof(IpcTelemetryPayload, lat_capture)      == 80U,  "lat_capture offset");
IPC_STATIC_ASSERT(offsetof(IpcTelemetryPayload, audio_xrun_count) == 232U, "audio_xrun_count offset");
IPC_STATIC_ASSERT(offsetof(IpcControlPayload, ota_trial_start_mono_ns) == 16U, "ota_trial_start offset");
IPC_STATIC_ASSERT(offsetof(IpcAlarmEvent, prerecord_file)         == 56U,  "prerecord_file offset");

IPC_STATIC_ASSERT(offsetof(IpcTelemetrySlot, payload) == 16U, "IpcTelemetrySlot payload offset");
IPC_STATIC_ASSERT(offsetof(IpcControlSlot, payload)   == 16U, "IpcControlSlot payload offset");
IPC_STATIC_ASSERT(offsetof(IpcAlarmSlot, payload)     == 16U, "IpcAlarmSlot payload offset");
IPC_STATIC_ASSERT(offsetof(IpcLogEntry, payload)      == 16U, "IpcLogEntry payload offset");

IPC_STATIC_ASSERT(offsetof(IpcTelemetryRing, slots) == IPC_CACHELINE_SIZE, "telemetry slots cacheline");
IPC_STATIC_ASSERT(offsetof(IpcControlRing, slots)   == IPC_CACHELINE_SIZE, "control slots cacheline");
IPC_STATIC_ASSERT(offsetof(IpcAlarmRing, slots)     == IPC_CACHELINE_SIZE, "alarm slots cacheline");
IPC_STATIC_ASSERT(offsetof(IpcLogRing, entries)     == IPC_CACHELINE_SIZE, "log entries cacheline");

IPC_STATIC_ASSERT(offsetof(IpcShmRegion, dirty_read_drop_count) == 64U,    "diag cacheline offset");
IPC_STATIC_ASSERT(offsetof(IpcShmRegion, telemetry_ring)        == 128U,   "telemetry_ring offset");
IPC_STATIC_ASSERT(offsetof(IpcShmRegion, control_ring)          == 5184U,  "control_ring offset");
IPC_STATIC_ASSERT(offsetof(IpcShmRegion, alarm_ring)            == 6592U,  "alarm_ring offset");
IPC_STATIC_ASSERT(offsetof(IpcShmRegion, log_ring)              == 13568U, "log_ring offset");

/* =========================================================================
 * Payload CRC32 Helpers
 * ========================================================================= */

static inline uint32_t ipc_telemetry_crc(const IpcTelemetryPayload* p) {
    return ipc_crc32(p, sizeof(*p));
}

static inline uint32_t ipc_control_crc(const IpcControlPayload* p) {
    return ipc_crc32(p, sizeof(*p));
}

static inline uint32_t ipc_alarm_crc(const IpcAlarmEvent* p) {
    return ipc_crc32(p, sizeof(*p));
}

static inline uint32_t ipc_log_payload_crc(const IpcLogPayload* p) {
    return ipc_crc32(p, sizeof(*p));
}

#ifdef __cplusplus
}
#endif

#endif /* RK3576_IPC_SCHEMA_H_ */
