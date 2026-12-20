#define _GNU_SOURCE
#include "shm_bus.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_term = 0;
static void on_term(int sig) {
    (void)sig;
    g_term = 1;
}

int main(int argc, char** argv) {
    const char* shm_name = IPC_SHM_NAME_DEFAULT;
    const char* mode = "normal";
    uint64_t seed_seq = 100;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) shm_name = argv[++i];
        else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) mode = argv[++i];
        else if (strcmp(argv[i], "--seed-seq") == 0 && i + 1 < argc) seed_seq = (uint64_t)strtoull(argv[++i], NULL, 10);
    }

    if (strcmp(mode, "crash-exit") == 0) {
        return 1;
    }

    ShmBusHandle shm;
    if (shm_bus_open_create(&shm, shm_name) != 0) {
        return 2;
    }

    if (strcmp(mode, "seed") == 0) {
        IpcTelemetryPayload p;
        memset(&p, 0, sizeof(p));
        p.seq = seed_seq;
        p.timestamp_mono_ns = shm_mono_ns();
        p.heartbeat_mono_ns = p.timestamp_mono_ns;
        p.producer_pid = (uint32_t)getpid();
        p.width = 1920; p.height = 1080; p.fps = 25.0f;
        p.bitrate_kbps = 2400; p.target_bitrate_kbps = 2400;
        p.gop_len = 25;
        p.roi_count = 2;
        p.fsm_state = IPC_FSM_ACTIVE;
        shm_write_telemetry(&shm, &p, 500);
        shm_log_append(&shm, IPC_LOG_INFO, "seed telemetry committed");
        shm_bus_close(&shm);
        return 0;
    }

    if (strcmp(mode, "half-write-sleep") == 0) {
        /* Acquire robust mutex, write HALF a slot (DIRTY magic + corrupted payload),
         * then wait to be killed with SIGKILL while holding the lock. */
        int lrc = shm_lock_robust_timed(&shm.region->telemetry_mutex, 500, shm.region, 0);
        if (lrc != SHM_LOCK_OK && lrc != SHM_LOCK_RECOVERED) {
            shm_bus_close(&shm);
            return 3;
        }
        uint32_t cur = ipc_atomic_load_acq_u32(&shm.region->active_telemetry_idx) & 1U;
        uint32_t nxt = cur ^ 1U;
        IpcTelemetrySlot* slot = &shm.region->telemetry_slots[nxt];
        ipc_atomic_store_rel_u32(&slot->commit_magic, IPC_COMMIT_MAGIC_DIRTY);
        slot->payload.seq = 999999; /* intentionally partial / uncommitted */
        slot->crc32 = 0xBAD0BAD0U;
        shm_log_append(&shm, IPC_LOG_WARN, "half-write in progress; ready for SIGKILL");
        printf("READY_DIRTY\n");
        fflush(stdout);
        for (;;) sleep(10);
    }

    if (strcmp(mode, "lock-hang") == 0) {
        shm_log_append(&shm, IPC_LOG_WARN, "worker entering lock-hang loop");
        /* Write fake TS bytes into SHM prerecord ring so Blackbox captures video too */
        IpcPrerecordRing* ring = &shm.region->prerecord_ring;
        ring->capacity = IPC_PRERECORD_CAPACITY;
        for (uint32_t i = 0; i < 376; ++i) {
            ring->data[i] = (i % 188 == 0) ? 0x47 : 0x5A;
        }
        ipc_atomic_store_rel_u64(&ring->write_seq, 376ULL);
        ipc_atomic_store_rel_u32(&ring->valid_bytes, 376U);

        int lrc = shm_lock_robust_timed(&shm.region->telemetry_mutex, 500, shm.region, 0);
        if (lrc == SHM_LOCK_OK || lrc == SHM_LOCK_RECOVERED) {
            printf("LOCK_HELD\n");
            fflush(stdout);
            for (;;) {
                /* Infinite loop holding telemetry_mutex */
            }
        }
        shm_bus_close(&shm);
        return 4;
    }

    if (strcmp(mode, "recover") == 0) {
        int lrc = shm_lock_robust_timed(&shm.region->telemetry_mutex, 500, shm.region, 0);
        if (lrc == SHM_LOCK_OK || lrc == SHM_LOCK_RECOVERED) {
            shm_unlock_robust(&shm.region->telemetry_mutex);
            printf("LOCK_RESULT=%d ROLLBACKS=%lu\n",
                   lrc, (unsigned long)ipc_atomic_load_acq_u64(&shm.region->dirty_rollback_count));
            shm_bus_close(&shm);
            return 0;
        }
        shm_bus_close(&shm);
        return 5;
    }

    if (strcmp(mode, "sigterm-graceful") == 0) {
        signal(SIGTERM, on_term);
        shm_log_append(&shm, IPC_LOG_INFO, "sigterm-graceful worker running");
        while (!g_term) {
            usleep(50000);
        }
        shm_log_append(&shm, IPC_LOG_INFO, "sigterm-graceful worker closed V4L2/MPP & flushed recorder");
        fprintf(stderr, "[fault_worker] GRACEFUL_EXIT_OK\n");
        shm_bus_close(&shm);
        return 0;
    }

    if (strcmp(mode, "ignore-sigterm") == 0) {
        signal(SIGTERM, SIG_IGN);
        shm_log_append(&shm, IPC_LOG_WARN, "ignore-sigterm worker ignoring SIGTERM");
        for (;;) sleep(10);
    }

    /* normal mode */
    for (int i = 0; i < 50; ++i) {
        IpcTelemetryPayload p;
        memset(&p, 0, sizeof(p));
        p.seq = (uint64_t)(i + 1);
        p.timestamp_mono_ns = shm_mono_ns();
        p.heartbeat_mono_ns = p.timestamp_mono_ns;
        p.producer_pid = (uint32_t)getpid();
        p.width = 1920; p.height = 1080; p.fps = 25.0f;
        p.bitrate_kbps = 3200; p.target_bitrate_kbps = 3200;
        shm_write_telemetry(&shm, &p, 500);
        usleep(100000);
    }
    shm_bus_close(&shm);
    return 0;
}
