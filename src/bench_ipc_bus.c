#define _GNU_SOURCE
#include "ipc_schema.h"
#include "shm_bus.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BENCH_CACHELINE      64U
#define BENCH_WARMUP_DEFAULT 100U
#define BENCH_MAX_RETRIES    64U
#define BENCH_SIG_MAGIC      0xBEEF5349474B494CULL

static inline void cpu_relax(void) {
#if defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int pin_to_cpu(int cpu) {
    if (cpu < 0) return 0;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        fprintf(stderr, "[bench_ipc] WARN: sched_setaffinity(cpu=%d) failed: %s\n",
                cpu, strerror(errno));
        return -errno;
    }
    return 0;
}

static int write_all(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) return -EPIPE;
        off += (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void* buf, size_t len) {
    uint8_t* p = (uint8_t*)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) return -EPIPE;
        off += (size_t)n;
    }
    return 0;
}

static int efd_signal(int efd) {
    uint64_t v = 1ULL;
    ssize_t n;
    do {
        n = write(efd, &v, sizeof(v));
    } while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EAGAIN) return 0;
    return (n == (ssize_t)sizeof(v)) ? 0 : -errno;
}

static uint64_t efd_wait(int efd) {
    uint64_t v = 0ULL;
    ssize_t n;
    do {
        n = read(efd, &v, sizeof(v));
    } while (n < 0 && errno == EINTR);
    return (n == (ssize_t)sizeof(v)) ? v : 0ULL;
}

static int cmp_double(const void* a, const void* b) {
    double da = *(const double*)a;
    double db = *(const double*)b;
    return (da > db) - (da < db);
}

typedef struct Stats {
    double min_us;
    double p50_us;
    double p95_us;
    double p99_us;
    double max_us;
    double mean_us;
} Stats;

static double percentile_sorted(const double* arr, size_t n, double p) {
    if (n == 0) return 0.0;
    double idx = (p / 100.0) * (double)(n - 1);
    size_t lo = (size_t)idx;
    size_t hi = (lo + 1 < n) ? (lo + 1) : lo;
    double frac = idx - (double)lo;
    return arr[lo] * (1.0 - frac) + arr[hi] * frac;
}

static Stats compute_stats(double* samples, size_t n) {
    Stats s;
    memset(&s, 0, sizeof(s));
    if (n == 0) return s;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) sum += samples[i];
    qsort(samples, n, sizeof(double), cmp_double);
    s.min_us = samples[0];
    s.p50_us = percentile_sorted(samples, n, 50.0);
    s.p95_us = percentile_sorted(samples, n, 95.0);
    s.p99_us = percentile_sorted(samples, n, 99.0);
    s.max_us = samples[n - 1];
    s.mean_us = sum / (double)n;
    return s;
}

typedef struct BenchRow {
    char     transport[32];
    char     impl_scope[32];
    size_t   msg_bytes;
    uint32_t ring_cap;
    uint32_t rtt_iters;
    uint32_t tput_iters;
    int      prod_cpu;
    int      cons_cpu;
    Stats    one_way_us;
    double   rtt_p99_us;
    double   tput_gbps;
    double   tput_msg_per_s;
    double   tput_elapsed_ms;
    uint64_t dirty_drops;
    uint64_t crc_errors;
    uint64_t seq_errors;
    int      pipe_buf_bytes;
    int      uds_sndbuf_bytes;
    int      uds_rcvbuf_bytes;
} BenchRow;

/* =========================================================================
 * Generic Cacheline-Aligned Seqlock SPSC Ring (same protocol as libipc_bus)
 * ========================================================================= */

typedef struct GenSlotHeader {
    _Atomic uint64_t slot_seq;   /* 0=empty, odd=writing, even=2*seq */
    uint32_t         crc32;
    uint32_t         len;
    uint64_t         msg_seq;
    uint64_t         pad[5];     /* pad header to 64 B */
} GenSlotHeader;

typedef struct GenRingMeta {
    _Alignas(BENCH_CACHELINE) _Atomic uint64_t write_seq;
    _Alignas(BENCH_CACHELINE) _Atomic uint64_t read_seq;
    _Alignas(BENCH_CACHELINE) _Atomic uint64_t ack_seq;
    _Alignas(BENCH_CACHELINE) _Atomic uint64_t dirty_drops;
    _Alignas(BENCH_CACHELINE) _Atomic uint64_t crc_errors;
    uint32_t cap;
    uint32_t msg_bytes;
    uint32_t slot_stride;
    uint32_t pad;
} GenRingMeta;

typedef struct GenRing {
    void*        base;
    size_t       total_bytes;
    GenRingMeta* meta;
    uint8_t*     slots;
    int          fd;
    char         name[128];
} GenRing;

static size_t align_up(size_t v, size_t a) {
    return (v + a - 1U) & ~(a - 1U);
}

static int gen_ring_create(GenRing* r, const char* name, uint32_t cap, uint32_t msg_bytes) {
    memset(r, 0, sizeof(*r));
    r->fd = -1;
    strncpy(r->name, name, sizeof(r->name) - 1);

    size_t meta_bytes = align_up(sizeof(GenRingMeta), BENCH_CACHELINE);
    size_t slot_stride = align_up(sizeof(GenSlotHeader) + msg_bytes, BENCH_CACHELINE);
    size_t total = meta_bytes + (size_t)cap * slot_stride;

    shm_unlink(name);
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -errno;
    if (ftruncate(fd, (off_t)total) != 0) {
        int e = errno;
        close(fd);
        shm_unlink(name);
        return -e;
    }
    void* base = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        int e = errno;
        close(fd);
        shm_unlink(name);
        return -e;
    }
    memset(base, 0, total);
    r->base = base;
    r->total_bytes = total;
    r->meta = (GenRingMeta*)base;
    r->slots = (uint8_t*)base + meta_bytes;
    r->fd = fd;
    r->meta->cap = cap;
    r->meta->msg_bytes = msg_bytes;
    r->meta->slot_stride = (uint32_t)slot_stride;
    return 0;
}

static void gen_ring_destroy(GenRing* r) {
    if (r->base) munmap(r->base, r->total_bytes);
    if (r->fd >= 0) close(r->fd);
    if (r->name[0]) shm_unlink(r->name);
    memset(r, 0, sizeof(*r));
    r->fd = -1;
}

static inline GenSlotHeader* gen_slot(const GenRing* r, uint64_t seq_1based) {
    uint32_t idx = (uint32_t)((seq_1based - 1ULL) & (uint64_t)(r->meta->cap - 1U));
    return (GenSlotHeader*)(r->slots + (size_t)idx * r->meta->slot_stride);
}

static inline uint8_t* gen_slot_payload(GenSlotHeader* sh) {
    return (uint8_t*)sh + sizeof(GenSlotHeader);
}

static int gen_write_slot(GenRing* r, uint64_t seq, const void* payload, uint32_t len, int use_crc) {
    GenSlotHeader* sh = gen_slot(r, seq);
    uint32_t crc = use_crc ? ipc_crc32(payload, len) : 0U;

    atomic_store_explicit(&sh->slot_seq, (seq << 1) - 1ULL, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    sh->crc32 = crc;
    sh->len = len;
    sh->msg_seq = seq;
    memcpy(gen_slot_payload(sh), payload, len);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&sh->slot_seq, seq << 1, memory_order_release);
    atomic_store_explicit(&r->meta->write_seq, seq, memory_order_release);
    return 0;
}

static int gen_read_slot(GenRing* r, uint64_t seq, void* out_buf, uint32_t len, int use_crc, uint64_t* out_msg_seq) {
    GenSlotHeader* sh = gen_slot(r, seq);
    for (uint32_t attempt = 0; attempt < BENCH_MAX_RETRIES; ++attempt) {
        uint64_t s1 = atomic_load_explicit(&sh->slot_seq, memory_order_acquire);
        if (s1 == 0ULL || (s1 & 1ULL) != 0ULL) {
            cpu_relax();
            continue;
        }
        uint32_t stored_crc = sh->crc32;
        uint32_t stored_len = sh->len;
        uint64_t msg_seq = sh->msg_seq;
        if (stored_len == len) {
            memcpy(out_buf, gen_slot_payload(sh), len);
        }
        atomic_thread_fence(memory_order_acquire);
        uint64_t s2 = atomic_load_explicit(&sh->slot_seq, memory_order_relaxed);
        if (s2 != s1 || stored_len != len) {
            cpu_relax();
            continue;
        }
        if (use_crc && stored_crc != ipc_crc32(out_buf, len)) {
            atomic_fetch_add_explicit(&r->meta->crc_errors, 1ULL, memory_order_relaxed);
            continue;
        }
        *out_msg_seq = msg_seq;
        return 0;
    }
    atomic_fetch_add_explicit(&r->meta->dirty_drops, 1ULL, memory_order_relaxed);
    return -EAGAIN;
}

static void fill_pattern(uint8_t* buf, size_t len, uint64_t seq) {
    uint8_t tag = (uint8_t)(seq & 0xFFU);
    if (len >= 8U) memcpy(buf, &seq, 8U);
    if (len > 8U) buf[len - 1U] = tag;
}

static int check_pattern(const uint8_t* buf, size_t len, uint64_t expected_seq) {
    if (len >= 8U) {
        uint64_t got = 0ULL;
        memcpy(&got, buf, 8U);
        if (got != expected_seq) return -1;
    }
    if (len > 8U && buf[len - 1U] != (uint8_t)(expected_seq & 0xFFU)) return -1;
    return 0;
}

static int wait_child_ok(pid_t pid) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -errno;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return -EIO;
    return 0;
}

static void write_raw_samples(FILE* raw_fp, const char* transport, size_t msg_bytes,
                              const double* samples, size_t n) {
    if (!raw_fp) return;
    for (size_t i = 0; i < n; ++i) {
        fprintf(raw_fp, "%s,%zu,%zu,%.3f\n", transport, msg_bytes, i + 1U, samples[i]);
    }
}

/* =========================================================================
 * Benchmark 1: Native libipc_bus.so ABI v2.0 (IpcTelemetryPayload = 296 B)
 * ========================================================================= */

static int run_native_libipc_bus(int use_efd, uint32_t warmup, uint32_t rtt_iters,
                                 uint32_t tput_iters, int prod_cpu, int cons_cpu,
                                 FILE* raw_fp, BenchRow* row) {
    memset(row, 0, sizeof(*row));
    snprintf(row->transport, sizeof(row->transport), "%s",
             use_efd ? "libipc_bus_efd" : "libipc_bus_poll");
    snprintf(row->impl_scope, sizeof(row->impl_scope), "abi_v2_native_296B");
    row->msg_bytes = sizeof(IpcTelemetryPayload);
    row->ring_cap = IPC_TELEMETRY_RING_CAPACITY;
    row->rtt_iters = rtt_iters;
    row->tput_iters = tput_iters;
    row->prod_cpu = prod_cpu;
    row->cons_cpu = cons_cpu;

    char shm_name[96];
    snprintf(shm_name, sizeof(shm_name), "/rk3576_bench_native_%d_%lu",
             (int)getpid(), (unsigned long)(mono_ns() & 0xFFFFF));
    shm_unlink(shm_name);

    ShmBusHandle hp;
    if (shm_bus_open_create(&hp, shm_name) != 0) return -1;

    /* Separate flow-control page only for lossless streaming throughput. */
    _Atomic uint64_t* ext_read_seq = (_Atomic uint64_t*)mmap(
        NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (ext_read_seq == MAP_FAILED) {
        shm_bus_close(&hp);
        shm_unlink(shm_name);
        return -1;
    }
    atomic_store_explicit(ext_read_seq, 0ULL, memory_order_relaxed);

    int fwd_efd = -1, rev_efd = -1;
    int hs_sv[2] = {-1, -1};
    if (use_efd) {
        fwd_efd = eventfd(0, EFD_CLOEXEC);
        rev_efd = eventfd(0, EFD_CLOEXEC);
        if (fwd_efd < 0 || rev_efd < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, hs_sv) != 0) {
            if (fwd_efd >= 0) close(fwd_efd);
            if (rev_efd >= 0) close(rev_efd);
            if (hs_sv[0] >= 0) { close(hs_sv[0]); close(hs_sv[1]); }
            munmap((void*)ext_read_seq, 4096);
            shm_bus_close(&hp);
            shm_unlink(shm_name);
            return -1;
        }
    }

    int ready_p[2], go_p[2];
    if (pipe(ready_p) != 0 || pipe(go_p) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;

    if (pid == 0) {
        /* Consumer child */
        pin_to_cpu(cons_cpu);
        close(ready_p[0]);
        close(go_p[1]);
        shm_bus_close(&hp);

        ShmBusHandle hc;
        if (shm_bus_open_attach(&hc, shm_name, 0) != 0) _exit(2);

        int c_fwd = -1, c_rev = -1;
        if (use_efd) {
            close(hs_sv[0]);
            /* Pass eventfds once via UDS SCM_RIGHTS handshake (same as production). */
            c_fwd = shm_bus_recv_fd(hs_sv[1]);
            c_rev = shm_bus_recv_fd(hs_sv[1]);
            close(hs_sv[1]);
            close(fwd_efd);
            close(rev_efd);
            if (c_fwd < 0 || c_rev < 0) _exit(3);
            shm_bus_attach_eventfd(&hc, c_rev, 0);
        }

        uint8_t b = 1;
        if (write_all(ready_p[1], &b, 1) != 0) _exit(4);
        if (read_all(go_p[0], &b, 1) != 0) _exit(5);

        /* Phase 1: Ping-pong RTT */
        uint32_t total_rtt = warmup + rtt_iters;
        IpcTelemetryPayload tel;
        IpcControlPayload ack;
        memset(&ack, 0, sizeof(ack));
        for (uint32_t i = 1; i <= total_rtt; ++i) {
            if (use_efd) {
                (void)efd_wait(c_fwd);
            } else {
                while (ipc_atomic_load_acq_u64(&hc.region->telemetry_ring.write_seq) < (uint64_t)i) {
                    cpu_relax();
                }
            }
            if (shm_read_telemetry_ro(&hc, &tel) != 0 || tel.seq != (uint64_t)i) _exit(6);
            ack.command_seq = tel.seq;
            ack.daemon_heartbeat_mono_ns = tel.timestamp_mono_ns;
            if (shm_write_control(&hc, &ack) != 0) _exit(7);
        }

        /* Capture base_seq BEFORE signaling ready so producer cannot race ahead. */
        uint64_t base_seq = ipc_atomic_load_acq_u64(&hc.region->telemetry_ring.write_seq);

        /* Sync before Phase 2 */
        if (write_all(ready_p[1], &b, 1) != 0) _exit(8);
        if (read_all(go_p[0], &b, 1) != 0) _exit(9);

        /* Phase 2: Lossless streaming throughput (16-slot ring + external read_seq) */
        for (uint32_t i = 1; i <= tput_iters; ++i) {
            uint64_t target = base_seq + (uint64_t)i;
            while (ipc_atomic_load_acq_u64(&hc.region->telemetry_ring.write_seq) < target) {
                if (use_efd) (void)efd_wait(c_fwd);
                else cpu_relax();
            }
            /* Read exact slot via write_seq snapshot; ring is flow-controlled to <=16 in flight. */
            if (shm_read_telemetry_ro(&hc, &tel) != 0) {
                /* Wait briefly only if write_seq raced ahead by >=16 (should not happen). */
                _exit(10);
            }
            if (tel.seq < (uint64_t)i) _exit(11);
            atomic_store_explicit(ext_read_seq, (uint64_t)i, memory_order_release);
        }
        ack.command_seq = (uint64_t)tput_iters;
        if (shm_write_control(&hc, &ack) != 0) _exit(12);

        if (use_efd) { close(c_fwd); close(c_rev); }
        shm_bus_close(&hc);
        close(ready_p[1]);
        close(go_p[0]);
        _exit(0);
    }

    /* Producer parent */
    pin_to_cpu(prod_cpu);
    close(ready_p[1]);
    close(go_p[0]);

    if (use_efd) {
        close(hs_sv[1]);
        if (shm_bus_send_fd(hs_sv[0], fwd_efd) != 0 ||
            shm_bus_send_fd(hs_sv[0], rev_efd) != 0) {
            return -1;
        }
        close(hs_sv[0]);
        shm_bus_attach_eventfd(&hp, fwd_efd, 0);
    }

    uint8_t b = 1;
    if (read_all(ready_p[0], &b, 1) != 0) return -1;
    if (write_all(go_p[1], &b, 1) != 0) return -1;

    double* samples = (double*)calloc(rtt_iters, sizeof(double));
    if (!samples) return -1;

    IpcTelemetryPayload tel;
    IpcControlPayload ack;
    memset(&tel, 0, sizeof(tel));
    tel.width = 1920;
    tel.height = 1080;
    tel.fps = 30.0f;

    uint32_t total_rtt = warmup + rtt_iters;
    for (uint32_t i = 1; i <= total_rtt; ++i) {
        tel.seq = (uint64_t)i;
        tel.timestamp_mono_ns = mono_ns();
        uint64_t t0 = tel.timestamp_mono_ns;
        if (shm_write_telemetry(&hp, &tel) != 0) { free(samples); return -1; }
        if (use_efd) {
            (void)efd_wait(rev_efd);
        } else {
            while (ipc_atomic_load_acq_u64(&hp.region->control_ring.write_seq) < (uint64_t)i) {
                cpu_relax();
            }
        }
        if (shm_read_control_ro(&hp, &ack) != 0 || ack.command_seq != (uint64_t)i) {
            free(samples);
            return -1;
        }
        uint64_t t1 = mono_ns();
        if (i > warmup) {
            samples[i - warmup - 1U] = (double)(t1 - t0) / 2000.0; /* RTT/2 -> one-way us */
        }
    }

    write_raw_samples(raw_fp, row->transport, row->msg_bytes, samples, rtt_iters);
    row->one_way_us = compute_stats(samples, rtt_iters);
    row->rtt_p99_us = row->one_way_us.p99_us * 2.0;
    free(samples);

    /* Phase 2 */
    if (read_all(ready_p[0], &b, 1) != 0) return -1;
    uint64_t ack_base = ipc_atomic_load_acq_u64(&hp.region->control_ring.write_seq);
    if (write_all(go_p[1], &b, 1) != 0) return -1;

    /* For strict sequential reading in streaming test, keep <= 1 in flight only?
     * Wait: IPC_TELEMETRY_RING_CAPACITY is 16, shm_read_telemetry_ro always reads latest wseq,
     * so we pace by ext_read_seq (1 slot -> exact seq) to avoid skip/overwrite. */
    uint64_t t_start = mono_ns();
    for (uint32_t i = 1; i <= tput_iters; ++i) {
        while (((uint64_t)i - atomic_load_explicit(ext_read_seq, memory_order_acquire)) > 1ULL) {
            cpu_relax();
        }
        tel.seq = (uint64_t)i;
        tel.timestamp_mono_ns = t_start + i;
        if (shm_write_telemetry(&hp, &tel) != 0) return -1;
    }
    while (ipc_atomic_load_acq_u64(&hp.region->control_ring.write_seq) <= ack_base) {
        if (use_efd) (void)efd_wait(rev_efd);
        else cpu_relax();
    }
    uint64_t t_end = mono_ns();
    double elapsed_s = (double)(t_end - t_start) / 1e9;
    row->tput_elapsed_ms = elapsed_s * 1e3;
    row->tput_msg_per_s = (double)tput_iters / elapsed_s;
    row->tput_gbps = ((double)tput_iters * (double)sizeof(IpcTelemetryPayload)) / (elapsed_s * 1e9);

    int crc = wait_child_ok(pid);
    row->dirty_drops = ipc_atomic_load_acq_u64(&hp.region->dirty_read_drop_count);
    row->crc_errors = ipc_atomic_load_acq_u64(&hp.region->crc_mismatch_count);

    if (use_efd) { close(fwd_efd); close(rev_efd); }
    munmap((void*)ext_read_seq, 4096);
    shm_bus_close(&hp);
    shm_unlink(shm_name);
    close(ready_p[0]);
    close(go_p[1]);
    return crc;
}

/* =========================================================================
 * Benchmark 2: Generic Seqlock SPSC SHM Ring (1 KB / 64 KB / 1 MB)
 * ========================================================================= */

static int run_gen_shm(const char* name, size_t msg_bytes, uint32_t cap, int use_efd,
                       int use_crc, uint32_t warmup, uint32_t rtt_iters, uint32_t tput_iters,
                       int prod_cpu, int cons_cpu, FILE* raw_fp, BenchRow* row) {
    memset(row, 0, sizeof(*row));
    snprintf(row->transport, sizeof(row->transport), "%s", name);
    snprintf(row->impl_scope, sizeof(row->impl_scope), "%s",
             use_crc ? "seqlock_crc32_ring" : "seqlock_raw_ring");
    row->msg_bytes = msg_bytes;
    row->ring_cap = cap;
    row->rtt_iters = rtt_iters;
    row->tput_iters = tput_iters;
    row->prod_cpu = prod_cpu;
    row->cons_cpu = cons_cpu;

    char shm_name[96];
    snprintf(shm_name, sizeof(shm_name), "/rk3576_bench_gen_%d_%lu",
             (int)getpid(), (unsigned long)(mono_ns() & 0xFFFFF));
    GenRing ring;
    if (gen_ring_create(&ring, shm_name, cap, (uint32_t)msg_bytes) != 0) return -1;

    int fwd_efd = -1, rev_efd = -1;
    if (use_efd) {
        fwd_efd = eventfd(0, EFD_CLOEXEC);
        rev_efd = eventfd(0, EFD_CLOEXEC);
        if (fwd_efd < 0 || rev_efd < 0) {
            if (fwd_efd >= 0) close(fwd_efd);
            if (rev_efd >= 0) close(rev_efd);
            gen_ring_destroy(&ring);
            return -1;
        }
    }

    int ready_p[2], go_p[2];
    if (pipe(ready_p) != 0 || pipe(go_p) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;

    if (pid == 0) {
        pin_to_cpu(cons_cpu);
        close(ready_p[0]);
        close(go_p[1]);

        uint8_t* buf = (uint8_t*)malloc(msg_bytes);
        if (!buf) _exit(2);
        uint8_t b = 1;
        if (write_all(ready_p[1], &b, 1) != 0) _exit(3);
        if (read_all(go_p[0], &b, 1) != 0) _exit(4);

        /* Phase 1: Ping-pong */
        uint32_t total_rtt = warmup + rtt_iters;
        for (uint32_t i = 1; i <= total_rtt; ++i) {
            while (atomic_load_explicit(&ring.meta->write_seq, memory_order_acquire) < (uint64_t)i) {
                if (use_efd) (void)efd_wait(fwd_efd);
                else cpu_relax();
            }
            uint64_t got_seq = 0;
            if (gen_read_slot(&ring, (uint64_t)i, buf, (uint32_t)msg_bytes, use_crc, &got_seq) != 0) _exit(5);
            if (got_seq != (uint64_t)i || check_pattern(buf, msg_bytes, (uint64_t)i) != 0) _exit(6);
            atomic_store_explicit(&ring.meta->ack_seq, (uint64_t)i, memory_order_release);
            if (use_efd) (void)efd_signal(rev_efd);
        }

        if (write_all(ready_p[1], &b, 1) != 0) _exit(7);
        if (read_all(go_p[0], &b, 1) != 0) _exit(8);

        /* Phase 2: Lossless pipelined streaming */
        uint64_t base_seq = (uint64_t)total_rtt;
        for (uint32_t i = 1; i <= tput_iters; ++i) {
            uint64_t seq = base_seq + (uint64_t)i;
            while (atomic_load_explicit(&ring.meta->write_seq, memory_order_acquire) < seq) {
                if (use_efd) (void)efd_wait(fwd_efd);
                else cpu_relax();
            }
            uint64_t got_seq = 0;
            if (gen_read_slot(&ring, seq, buf, (uint32_t)msg_bytes, use_crc, &got_seq) != 0) _exit(9);
            if (got_seq != seq || check_pattern(buf, msg_bytes, seq) != 0) _exit(10);
            atomic_store_explicit(&ring.meta->read_seq, (uint64_t)i, memory_order_release);
        }
        atomic_store_explicit(&ring.meta->ack_seq, base_seq + (uint64_t)tput_iters, memory_order_release);
        if (use_efd) (void)efd_signal(rev_efd);

        free(buf);
        if (use_efd) { close(fwd_efd); close(rev_efd); }
        close(ready_p[1]);
        close(go_p[0]);
        _exit(0);
    }

    pin_to_cpu(prod_cpu);
    close(ready_p[1]);
    close(go_p[0]);

    uint8_t* buf = (uint8_t*)calloc(1, msg_bytes);
    double* samples = (double*)calloc(rtt_iters, sizeof(double));
    if (!buf || !samples) return -1;

    uint8_t b = 1;
    if (read_all(ready_p[0], &b, 1) != 0) return -1;
    if (write_all(go_p[1], &b, 1) != 0) return -1;

    uint32_t total_rtt = warmup + rtt_iters;
    for (uint32_t i = 1; i <= total_rtt; ++i) {
        fill_pattern(buf, msg_bytes, (uint64_t)i);
        uint64_t t0 = mono_ns();
        gen_write_slot(&ring, (uint64_t)i, buf, (uint32_t)msg_bytes, use_crc);
        if (use_efd) (void)efd_signal(fwd_efd);
        while (atomic_load_explicit(&ring.meta->ack_seq, memory_order_acquire) < (uint64_t)i) {
            if (use_efd) (void)efd_wait(rev_efd);
            else cpu_relax();
        }
        uint64_t t1 = mono_ns();
        if (i > warmup) {
            samples[i - warmup - 1U] = (double)(t1 - t0) / 2000.0;
        }
    }
    write_raw_samples(raw_fp, row->transport, row->msg_bytes, samples, rtt_iters);
    row->one_way_us = compute_stats(samples, rtt_iters);
    row->rtt_p99_us = row->one_way_us.p99_us * 2.0;
    free(samples);

    if (read_all(ready_p[0], &b, 1) != 0) return -1;
    uint64_t base_seq = (uint64_t)total_rtt;
    if (write_all(go_p[1], &b, 1) != 0) return -1;

    uint64_t t_start = mono_ns();
    for (uint32_t i = 1; i <= tput_iters; ++i) {
        while (((uint64_t)i - atomic_load_explicit(&ring.meta->read_seq, memory_order_acquire)) > (uint64_t)cap) {
            cpu_relax();
        }
        uint64_t seq = base_seq + (uint64_t)i;
        fill_pattern(buf, msg_bytes, seq);
        gen_write_slot(&ring, seq, buf, (uint32_t)msg_bytes, use_crc);
        if (use_efd && ((i & 3U) == 0U || i == tput_iters)) {
            (void)efd_signal(fwd_efd);
        }
    }
    while (atomic_load_explicit(&ring.meta->ack_seq, memory_order_acquire) < base_seq + (uint64_t)tput_iters) {
        if (use_efd) (void)efd_wait(rev_efd);
        else cpu_relax();
    }
    uint64_t t_end = mono_ns();
    double elapsed_s = (double)(t_end - t_start) / 1e9;
    row->tput_elapsed_ms = elapsed_s * 1e3;
    row->tput_msg_per_s = (double)tput_iters / elapsed_s;
    row->tput_gbps = ((double)tput_iters * (double)msg_bytes) / (elapsed_s * 1e9);

    int crc = wait_child_ok(pid);
    row->dirty_drops = atomic_load_explicit(&ring.meta->dirty_drops, memory_order_acquire);
    row->crc_errors = atomic_load_explicit(&ring.meta->crc_errors, memory_order_acquire);

    free(buf);
    if (use_efd) { close(fwd_efd); close(rev_efd); }
    gen_ring_destroy(&ring);
    close(ready_p[0]);
    close(go_p[1]);
    return crc;
}

/* =========================================================================
 * Benchmark 3: POSIX Pipe & Unix Domain Socket (SOCK_STREAM)
 * ========================================================================= */

static int run_fd_ipc(int is_uds, size_t msg_bytes, uint32_t warmup, uint32_t rtt_iters,
                      uint32_t tput_iters, int prod_cpu, int cons_cpu,
                      FILE* raw_fp, BenchRow* row) {
    memset(row, 0, sizeof(*row));
    snprintf(row->transport, sizeof(row->transport), "%s", is_uds ? "uds_stream" : "pipe");
    snprintf(row->impl_scope, sizeof(row->impl_scope), "kernel_default_buf");
    row->msg_bytes = msg_bytes;
    row->rtt_iters = rtt_iters;
    row->tput_iters = tput_iters;
    row->prod_cpu = prod_cpu;
    row->cons_cpu = cons_cpu;

    int p_tx = -1, p_rx = -1, c_rx = -1, c_tx = -1;
    int sv[2] = {-1, -1};
    int fwd[2] = {-1, -1};
    int rev[2] = {-1, -1};

    if (is_uds) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
        p_tx = p_rx = sv[0];
        c_rx = c_tx = sv[1];
        socklen_t sl = sizeof(int);
        getsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &row->uds_sndbuf_bytes, &sl);
        sl = sizeof(int);
        getsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &row->uds_rcvbuf_bytes, &sl);
    } else {
        if (pipe(fwd) != 0 || pipe(rev) != 0) return -1;
        p_tx = fwd[1];
        c_rx = fwd[0];
        c_tx = rev[1];
        p_rx = rev[0];
#ifdef F_GETPIPE_SZ
        row->pipe_buf_bytes = fcntl(fwd[0], F_GETPIPE_SZ);
#endif
    }

    int ready_p[2], go_p[2];
    if (pipe(ready_p) != 0 || pipe(go_p) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;

    if (pid == 0) {
        pin_to_cpu(cons_cpu);
        close(ready_p[0]);
        close(go_p[1]);
        if (is_uds) { close(sv[0]); }
        else { close(fwd[1]); close(rev[0]); }

        uint8_t* buf = (uint8_t*)malloc(msg_bytes);
        if (!buf) _exit(2);
        uint8_t b = 1;
        if (write_all(ready_p[1], &b, 1) != 0) _exit(3);
        if (read_all(go_p[0], &b, 1) != 0) _exit(4);

        uint32_t total_rtt = warmup + rtt_iters;
        for (uint32_t i = 1; i <= total_rtt; ++i) {
            if (read_all(c_rx, buf, msg_bytes) != 0) _exit(5);
            if (check_pattern(buf, msg_bytes, (uint64_t)i) != 0) _exit(6);
            uint64_t ack = (uint64_t)i;
            if (write_all(c_tx, &ack, sizeof(ack)) != 0) _exit(7);
        }

        if (write_all(ready_p[1], &b, 1) != 0) _exit(8);
        if (read_all(go_p[0], &b, 1) != 0) _exit(9);

        for (uint32_t i = 1; i <= tput_iters; ++i) {
            if (read_all(c_rx, buf, msg_bytes) != 0) _exit(10);
            if (check_pattern(buf, msg_bytes, (uint64_t)i) != 0) _exit(11);
        }
        uint64_t done = (uint64_t)tput_iters;
        if (write_all(c_tx, &done, sizeof(done)) != 0) _exit(12);

        free(buf);
        if (is_uds) { close(sv[1]); }
        else { close(fwd[0]); close(rev[1]); }
        close(ready_p[1]);
        close(go_p[0]);
        _exit(0);
    }

    pin_to_cpu(prod_cpu);
    close(ready_p[1]);
    close(go_p[0]);
    if (is_uds) { close(sv[1]); }
    else { close(fwd[0]); close(rev[1]); }

    uint8_t* buf = (uint8_t*)calloc(1, msg_bytes);
    double* samples = (double*)calloc(rtt_iters, sizeof(double));
    if (!buf || !samples) return -1;

    uint8_t b = 1;
    if (read_all(ready_p[0], &b, 1) != 0) return -1;
    if (write_all(go_p[1], &b, 1) != 0) return -1;

    uint32_t total_rtt = warmup + rtt_iters;
    for (uint32_t i = 1; i <= total_rtt; ++i) {
        fill_pattern(buf, msg_bytes, (uint64_t)i);
        uint64_t ack = 0;
        uint64_t t0 = mono_ns();
        if (write_all(p_tx, buf, msg_bytes) != 0) return -1;
        if (read_all(p_rx, &ack, sizeof(ack)) != 0 || ack != (uint64_t)i) return -1;
        uint64_t t1 = mono_ns();
        if (i > warmup) {
            samples[i - warmup - 1U] = (double)(t1 - t0) / 2000.0;
        }
    }
    write_raw_samples(raw_fp, row->transport, row->msg_bytes, samples, rtt_iters);
    row->one_way_us = compute_stats(samples, rtt_iters);
    row->rtt_p99_us = row->one_way_us.p99_us * 2.0;
    free(samples);

    if (read_all(ready_p[0], &b, 1) != 0) return -1;
    if (write_all(go_p[1], &b, 1) != 0) return -1;

    uint64_t t_start = mono_ns();
    for (uint32_t i = 1; i <= tput_iters; ++i) {
        fill_pattern(buf, msg_bytes, (uint64_t)i);
        if (write_all(p_tx, buf, msg_bytes) != 0) return -1;
    }
    uint64_t done = 0;
    if (read_all(p_rx, &done, sizeof(done)) != 0 || done != (uint64_t)tput_iters) return -1;
    uint64_t t_end = mono_ns();
    double elapsed_s = (double)(t_end - t_start) / 1e9;
    row->tput_elapsed_ms = elapsed_s * 1e3;
    row->tput_msg_per_s = (double)tput_iters / elapsed_s;
    row->tput_gbps = ((double)tput_iters * (double)msg_bytes) / (elapsed_s * 1e9);

    int crc = wait_child_ok(pid);
    free(buf);
    if (is_uds) { close(sv[0]); }
    else { close(fwd[1]); close(rev[0]); }
    close(ready_p[0]);
    close(go_p[1]);
    return crc;
}

static void print_and_log(FILE* csv_fp, const BenchRow* r) {
    printf("%-22s %7zuB cap=%2u | 1-way P50=%7.2f P95=%7.2f P99=%7.2f max=%8.2f us | tput=%6.3f GB/s (%9.0f msg/s, %.1fms) | drop=%lu crc=%lu\n",
           r->transport, r->msg_bytes, r->ring_cap,
           r->one_way_us.p50_us, r->one_way_us.p95_us, r->one_way_us.p99_us, r->one_way_us.max_us,
           r->tput_gbps, r->tput_msg_per_s, r->tput_elapsed_ms,
           (unsigned long)r->dirty_drops, (unsigned long)r->crc_errors);
    if (csv_fp) {
        fprintf(csv_fp,
                "%s,%s,%zu,%u,%u,%u,%d,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.6f,%.2f,%.3f,%lu,%lu,%lu,%d,%d,%d\n",
                r->transport, r->impl_scope, r->msg_bytes, r->ring_cap,
                r->rtt_iters, r->tput_iters, r->prod_cpu, r->cons_cpu,
                r->one_way_us.min_us, r->one_way_us.p50_us, r->one_way_us.p95_us,
                r->one_way_us.p99_us, r->one_way_us.max_us, r->one_way_us.mean_us,
                r->rtt_p99_us, r->tput_gbps, r->tput_msg_per_s, r->tput_elapsed_ms,
                (unsigned long)r->dirty_drops, (unsigned long)r->crc_errors,
                (unsigned long)r->seq_errors,
                r->pipe_buf_bytes, r->uds_sndbuf_bytes, r->uds_rcvbuf_bytes);
    }
}

/* =========================================================================
 * SIGKILL Mid-Write Deadlock-Free Verification
 * ========================================================================= */

static int run_sigkill_midwrite_check(void) {
    char shm_name[96];
    snprintf(shm_name, sizeof(shm_name), "/rk3576_bench_kill_%d", (int)getpid());
    shm_unlink(shm_name);

    ShmBusHandle h;
    if (shm_bus_open_create(&h, shm_name) != 0) return -1;

    IpcTelemetryPayload tel;
    memset(&tel, 0, sizeof(tel));
    tel.seq = 1;
    tel.fps = 30.0f;
    if (shm_write_telemetry(&h, &tel) != 0) return -1;

    int sig_p[2];
    if (pipe(sig_p) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(sig_p[0]);
        /* Simulate a writer dying mid-write on slot 1 (next_seq=2 -> odd slot_seq=3). */
        uint64_t next_seq = 2ULL;
        uint32_t idx = (uint32_t)((next_seq - 1ULL) & (IPC_TELEMETRY_RING_CAPACITY - 1U));
        IpcTelemetrySlot* slot = &h.region->telemetry_ring.slots[idx];
        ipc_atomic_store_rlx_u64(&slot->slot_seq, (next_seq << 1) - 1ULL);
        ipc_atomic_thread_fence_rel();
        slot->crc32 = 0xDEADBEEFU;
        ipc_atomic_store_rel_u64(&h.region->telemetry_ring.write_seq, next_seq);
        uint64_t marker = BENCH_SIG_MAGIC;
        (void)write_all(sig_p[1], &marker, sizeof(marker));
        close(sig_p[1]);
        for (;;) pause();
    }

    close(sig_p[1]);
    uint64_t marker = 0;
    if (read_all(sig_p[0], &marker, sizeof(marker)) != 0 || marker != BENCH_SIG_MAGIC) return -1;
    close(sig_p[0]);

    kill(pid, SIGKILL);
    int st = 0;
    waitpid(pid, &st, 0);

    IpcTelemetryPayload out;
    uint64_t t0 = mono_ns();
    int rc = shm_read_telemetry_ro(&h, &out);
    uint64_t dt_us = (mono_ns() - t0) / 1000ULL;
    uint64_t drops = ipc_atomic_load_acq_u64(&h.region->dirty_read_drop_count);

    /* Must fail fast with -EAGAIN (no deadlock) and increment dirty_read_drop_count. */
    int pass = (rc == -EAGAIN && drops == 1ULL && dt_us < 10000ULL);
    /* Previous valid slot (seq=1) must remain readable! */
    IpcTelemetryPayload prev;
    memset(&prev, 0, sizeof(prev));
    int rc_prev = (ipc_atomic_load_acq_u64(&h.region->telemetry_ring.slots[0].slot_seq) == 2ULL);
    /* Reconnecting writer must continue seamlessly at seq=3 and recover readability. */
    tel.seq = 3;
    int rc_rec = shm_write_telemetry(&h, &tel);
    int rc_read_rec = shm_read_telemetry_ro(&h, &prev);

    printf("[sigkill-check] mid-write read_rc=%d (expect -11/-EAGAIN) drops=%lu read_time=%luus prev_slot_ok=%d recover_rc=%d recover_seq=%lu -> %s\n",
           rc, (unsigned long)drops, (unsigned long)dt_us, rc_prev, rc_rec | rc_read_rec,
           (unsigned long)prev.seq,
           (pass && rc_prev && rc_rec == 0 && rc_read_rec == 0 && prev.seq == 3ULL) ? "PASS" : "FAIL");

    shm_bus_close(&h);
    shm_unlink(shm_name);
    return (pass && rc_prev && rc_rec == 0 && rc_read_rec == 0 && prev.seq == 3ULL) ? 0 : -1;
}

int main(int argc, char** argv) {
    const char* csv_path = NULL;
    const char* raw_path = NULL;
    int prod_cpu = -1;
    int cons_cpu = -1;
    int quick = 0;
    int do_sigkill = 1;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--csv") == 0 && i + 1 < argc) csv_path = argv[++i];
        else if (strcmp(argv[i], "--raw-csv") == 0 && i + 1 < argc) raw_path = argv[++i];
        else if (strcmp(argv[i], "--pin-cpus") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d", &prod_cpu, &cons_cpu) != 2) {
                fprintf(stderr, "Invalid --pin-cpus format (expected P,C)\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--quick") == 0) {
            quick = 1;
        } else if (strcmp(argv[i], "--no-sigkill") == 0) {
            do_sigkill = 0;
        }
    }

    FILE* csv_fp = NULL;
    if (csv_path) {
        csv_fp = fopen(csv_path, "w");
        if (!csv_fp) {
            fprintf(stderr, "Failed to open --csv %s: %s\n", csv_path, strerror(errno));
            return 2;
        }
        fprintf(csv_fp,
                "transport,impl_scope,msg_bytes,ring_cap,rtt_iters,tput_iters,prod_cpu,cons_cpu,"
                "one_way_min_us,one_way_p50_us,one_way_p95_us,one_way_p99_us,one_way_max_us,one_way_mean_us,"
                "rtt_p99_us,tput_gbps,tput_msg_per_s,tput_elapsed_ms,dirty_drops,crc_errors,seq_errors,"
                "pipe_buf_bytes,uds_sndbuf_bytes,uds_rcvbuf_bytes\n");
    }

    FILE* raw_fp = NULL;
    if (raw_path) {
        raw_fp = fopen(raw_path, "w");
        if (!raw_fp) {
            fprintf(stderr, "Failed to open --raw-csv %s: %s\n", raw_path, strerror(errno));
            if (csv_fp) fclose(csv_fp);
            return 2;
        }
        fprintf(raw_fp, "transport,msg_bytes,sample_idx,one_way_est_us\n");
    }

    printf("[bench_ipc_bus] prod_cpu=%d cons_cpu=%d quick=%d\n", prod_cpu, cons_cpu, quick);
    printf("[bench_ipc_bus] NOTE: 296B calls libipc_bus.so ABI v2.0 directly; 1KB/64KB/1MB uses identical Seqlock+CRC32 ring protocol (ABI v2.0 fixed at 91456B).\n");

    BenchRow r;
    int rc = 0;
    uint32_t warmup = quick ? 20U : BENCH_WARMUP_DEFAULT;

    /* 1. Native ABI v2.0 (296 B) */
    uint32_t rtt_296 = quick ? 200U : 4000U;
    uint32_t tput_296 = quick ? 500U : 40000U;
    if (run_native_libipc_bus(0, warmup, rtt_296, tput_296, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
    else { fprintf(stderr, "FAIL: libipc_bus_poll\n"); rc = 1; }
    if (run_native_libipc_bus(1, warmup, rtt_296, tput_296, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
    else { fprintf(stderr, "FAIL: libipc_bus_efd\n"); rc = 1; }
    if (run_fd_ipc(0, sizeof(IpcTelemetryPayload), warmup, rtt_296, tput_296, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
    else { fprintf(stderr, "FAIL: pipe 296B\n"); rc = 1; }
    if (run_fd_ipc(1, sizeof(IpcTelemetryPayload), warmup, rtt_296, tput_296, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
    else { fprintf(stderr, "FAIL: uds_stream 296B\n"); rc = 1; }

    /* 2. 1 KB / 64 KB / 1 MB Matrix */
    struct SizeSpec {
        size_t   bytes;
        uint32_t cap;
        uint32_t rtt_iters;
        uint32_t tput_iters;
        uint32_t crc_rtt_iters;
        uint32_t crc_tput_iters;
    };
    const struct SizeSpec specs[] = {
        {1024U,    16U, quick ? 200U : 4000U, quick ? 500U : 40000U, quick ? 100U : 1000U, quick ? 200U : 10000U},
        {65536U,   16U, quick ? 100U : 1500U, quick ? 200U : 8000U,  quick ? 20U  : 200U,  quick ? 40U  : 500U},
        {1048576U, 8U,  quick ? 30U  : 300U,  quick ? 40U  : 500U,   quick ? 10U  : 40U,   quick ? 10U  : 60U},
    };
    for (size_t s = 0; s < sizeof(specs) / sizeof(specs[0]); ++s) {
        const struct SizeSpec* sp = &specs[s];
        if (run_gen_shm("shm_seqlock_poll", sp->bytes, sp->cap, 0, 0, warmup, sp->rtt_iters, sp->tput_iters, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
        else { fprintf(stderr, "FAIL: shm_seqlock_poll %zu\n", sp->bytes); rc = 1; }
        if (run_gen_shm("shm_seqlock_efd", sp->bytes, sp->cap, 1, 0, warmup, sp->rtt_iters, sp->tput_iters, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
        else { fprintf(stderr, "FAIL: shm_seqlock_efd %zu\n", sp->bytes); rc = 1; }
        if (run_gen_shm("shm_seqlock_crc32_efd", sp->bytes, sp->cap, 1, 1, quick ? 5U : 20U, sp->crc_rtt_iters, sp->crc_tput_iters, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
        else { fprintf(stderr, "FAIL: shm_seqlock_crc32_efd %zu\n", sp->bytes); rc = 1; }
        if (run_fd_ipc(0, sp->bytes, warmup, sp->rtt_iters, sp->tput_iters, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
        else { fprintf(stderr, "FAIL: pipe %zu\n", sp->bytes); rc = 1; }
        if (run_fd_ipc(1, sp->bytes, warmup, sp->rtt_iters, sp->tput_iters, prod_cpu, cons_cpu, raw_fp, &r) == 0) print_and_log(csv_fp, &r);
        else { fprintf(stderr, "FAIL: uds_stream %zu\n", sp->bytes); rc = 1; }
    }

    if (do_sigkill) {
        if (run_sigkill_midwrite_check() != 0) {
            fprintf(stderr, "FAIL: sigkill mid-write check\n");
            rc = 1;
        }
    }

    if (csv_fp) fclose(csv_fp);
    if (raw_fp) fclose(raw_fp);
    return rc;
}
