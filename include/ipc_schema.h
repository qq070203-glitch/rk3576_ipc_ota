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
    static const uint32_t k_table[256] = {
        0x00000000U, 0x77073096U, 0xEE0E612CU, 0x990951BAU, 0x076DC419U, 0x706AF48FU, 0xE963A535U, 0x9E6495A3U,
        0x0EDB8832U, 0x79DCB8A4U, 0xE0D5E91EU, 0x97D2D988U, 0x09B64C2BU, 0x7EB17CBDU, 0xE7B82D07U, 0x90BF1D91U,
        0x1DB71064U, 0x6AB020F2U, 0xF3B97148U, 0x84BE41DEU, 0x1ADAD47DU, 0x6DDDE4EBU, 0xF4D4B551U, 0x83D385C7U,
        0x136C9856U, 0x646BA8C0U, 0xFD62F97AU, 0x8A65C9ECU, 0x14015C4FU, 0x63066CD9U, 0xFA0F3D63U, 0x8D080DF5U,
        0x3B6E20C8U, 0x4C69105EU, 0xD56041E4U, 0xA2677172U, 0x3C03E4D1U, 0x4B04D447U, 0xD20D85FDU, 0xA50AB56BU,
        0x35B5A8FAU, 0x42B2986CU, 0xDBBBC9D6U, 0xACBCF940U, 0x32D86CE3U, 0x45DF5C75U, 0xDCD60DCFU, 0xABD13D59U,
        0x26D930ACU, 0x51DE003AU, 0xC8D75180U, 0xBFD06116U, 0x21B4F4B5U, 0x56B3C423U, 0xCFBA9599U, 0xB8BDA50FU,
        0x2802B89EU, 0x5F058808U, 0xC60CD9B2U, 0xB10BE924U, 0x2F6F7C87U, 0x58684C11U, 0xC1611DABU, 0xB6662D3DU,
        0x76DC4190U, 0x01DB7106U, 0x98D220BCU, 0xEFD5102AU, 0x71B18589U, 0x06B6B51FU, 0x9FBFE4A5U, 0xE8B8D433U,
        0x7807C9A2U, 0x0F00F934U, 0x9609A88EU, 0xE10E9818U, 0x7F6A0DBBU, 0x086D3D2DU, 0x91646C97U, 0xE6635C01U,
        0x6B6B51F4U, 0x1C6C6162U, 0x856530D8U, 0xF262004EU, 0x6C0695EDU, 0x1B01A57BU, 0x8208F4C1U, 0xF50FC457U,
        0x65B0D9C6U, 0x12B7E950U, 0x8BBEB8EAU, 0xFCB9887CU, 0x62DD1DDFU, 0x15DA2D49U, 0x8CD37CF3U, 0xFBD44C65U,
        0x4DB26158U, 0x3AB551CEU, 0xA3BC0074U, 0xD4BB30E2U, 0x4ADFA541U, 0x3DD895D7U, 0xA4D1C46DU, 0xD3D6F4FBU,
        0x4369E96AU, 0x346ED9FCU, 0xAD678846U, 0xDA60B8D0U, 0x44042D73U, 0x33031DE5U, 0xAA0A4C5FU, 0xDD0D7CC9U,
        0x5005713CU, 0x270241AAU, 0xBE0B1010U, 0xC90C2086U, 0x5768B525U, 0x206F85B3U, 0xB966D409U, 0xCE61E49FU,
        0x5EDEF90EU, 0x29D9C998U, 0xB0D09822U, 0xC7D7A8B4U, 0x59B33D17U, 0x2EB40D81U, 0xB7BD5C3BU, 0xC0BA6CADU,
        0xEDB88320U, 0x9ABFB3B6U, 0x03B6E20CU, 0x74B1D29AU, 0xEAD54739U, 0x9DD277AFU, 0x04DB2615U, 0x73DC1683U,
        0xE3630B12U, 0x94643B84U, 0x0D6D6A3EU, 0x7A6A5AA8U, 0xE40ECF0BU, 0x9309FF9DU, 0x0A00AE27U, 0x7D079EB1U,
        0xF00F9344U, 0x8708A3D2U, 0x1E01F268U, 0x6906C2FEU, 0xF762575DU, 0x806567CBU, 0x196C3671U, 0x6E6B06E7U,
        0xFED41B76U, 0x89D32BE0U, 0x10DA7A5AU, 0x67DD4ACCU, 0xF9B9DF6FU, 0x8EBEEFF9U, 0x17B7BE43U, 0x60B08ED5U,
        0xD6D6A3E8U, 0xA1D1937EU, 0x38D8C2C4U, 0x4FDFF252U, 0xD1BB67F1U, 0xA6BC5767U, 0x3FB506DDU, 0x48B2364BU,
        0xD80D2BDAU, 0xAF0A1B4CU, 0x36034AF6U, 0x41047A60U, 0xDF60EFC3U, 0xA867DF55U, 0x316E8EEFU, 0x4669BE79U,
        0xCB61B38CU, 0xBC66831AU, 0x256FD2A0U, 0x5268E236U, 0xCC0C7795U, 0xBB0B4703U, 0x220216B9U, 0x5505262FU,
        0xC5BA3BBEU, 0xB2BD0B28U, 0x2BB45A92U, 0x5CB36A04U, 0xC2D7FFA7U, 0xB5D0CF31U, 0x2CD99E8BU, 0x5BDEAE1DU,
        0x9B64C2B0U, 0xEC63F226U, 0x756AA39CU, 0x026D930AU, 0x9C0906A9U, 0xEB0E363FU, 0x72076785U, 0x05005713U,
        0x95BF4A82U, 0xE2B87A14U, 0x7BB12BAEU, 0x0CB61B38U, 0x92D28E9BU, 0xE5D5BE0DU, 0x7CDCEFB7U, 0x0BDBDF21U,
        0x86D3D2D4U, 0xF1D4E242U, 0x68DDB3F8U, 0x1FDA836EU, 0x81BE16CDU, 0xF6B9265BU, 0x6FB077E1U, 0x18B74777U,
        0x88085AE6U, 0xFF0F6A70U, 0x66063BCAU, 0x11010B5CU, 0x8F659EFFU, 0xF862AE69U, 0x616BFFD3U, 0x166CCF45U,
        0xA00AE278U, 0xD70DD2EEU, 0x4E048354U, 0x3903B3C2U, 0xA7672661U, 0xD06016F7U, 0x4969474DU, 0x3E6E77DBU,
        0xAED16A4AU, 0xD9D65ADCU, 0x40DF0B66U, 0x37D83BF0U, 0xA9BCAE53U, 0xDEBB9EC5U, 0x47B2CF7FU, 0x30B5FFE9U,
        0xBDBDF21CU, 0xCABAC28AU, 0x53B39330U, 0x24B4A3A6U, 0xBAD03605U, 0xCDD70693U, 0x54DE5729U, 0x23D967BFU,
        0xB3667A2EU, 0xC4614AB8U, 0x5D681B02U, 0x2A6F2B94U, 0xB40BBE37U, 0xC30C8EA1U, 0x5A05DF1BU, 0x2D02EF8DU,
    };
    const uint8_t* p = (const uint8_t*)data;
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc = k_table[(crc ^ (uint32_t)p[i]) & 0xFFU] ^ (crc >> 8);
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
