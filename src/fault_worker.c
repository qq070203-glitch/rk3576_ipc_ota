#define _GNU_SOURCE
#include "shm_bus.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Simulated single-writer worker for standalone rk3576_ipc_ota testing. */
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

    uint64_t start_ns = shm_mono_ns();

    if (strcmp(mode, "seed") == 0) {
        IpcTelemetryPayload p;
        memset(&p, 0, sizeof(p));
        p.seq = seed_seq;
        p.timestamp_mono_ns = start_ns;
        p.heartbeat_mono_ns = start_ns;
        p.process_start_mono_ns = start_ns;
        p.producer_pid = (uint32_t)getpid();
        p.pipeline_ready = 1U;
        p.width = 1920; p.height = 1080;
        p.fps = 25.0f; p.stream_fps = 25.0f;
        p.bitrate_kbps = 2400; p.target_bitrate_kbps = 2400;
        p.gop_len = 25;
        p.roi_count = 2;
        p.fsm_state = IPC_FSM_ACTIVE;
        shm_write_telemetry(&shm, &p);

        IpcAlarmEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.event_id = seed_seq;
        ev.trigger_mono_ns = start_ns;
        ev.event_type = IPC_ALARM_ROI_INTRUSION;
        ev.record_state = IPC_ALARM_REC_COMMITTED;
        ev.track_id = 7;
        ev.roi_box[0] = 100; ev.roi_box[1] = 120; ev.roi_box[2] = 200; ev.roi_box[3] = 240;
        ev.confidence = 0.92f;
        snprintf(ev.prerecord_file, sizeof(ev.prerecord_file), "alarm_%lu.ts", (unsigned long)seed_seq);
        shm_write_alarm(&shm, &ev);

        shm_log_append(&shm, IPC_LOG_INFO, "seed telemetry & alarm committed");
        shm_bus_close(&shm);
        return 0;
    }

    if (strcmp(mode, "half-write-sleep") == 0) {
        /* Write an uncommitted ODD slot_seq + partial payload + bad CRC into the NEXT slot
         * WITHOUT advancing write_seq, then wait to be killed with SIGKILL. */
        uint64_t next_seq = ipc_atomic_load_rlx_u64(&shm.region->telemetry_ring.write_seq) + 1ULL;
        uint32_t idx = (uint32_t)((next_seq - 1ULL) & (uint64_t)(IPC_TELEMETRY_RING_CAPACITY - 1U));
        IpcTelemetrySlot* slot = &shm.region->telemetry_ring.slots[idx];
        ipc_atomic_store_rlx_u64(&slot->slot_seq, (next_seq << 1) - 1ULL);
        ipc_atomic_thread_fence_rel();
        slot->payload.seq = 999999ULL; /* intentionally partial / uncommitted */
        slot->crc32 = 0xBAD0BAD0U;
        shm_log_append(&shm, IPC_LOG_WARN, "half-write in progress; ready for SIGKILL");
        printf("READY_DIRTY\n");
        fflush(stdout);
        for (;;) sleep(10);
    }

    if (strcmp(mode, "hang-fps-zero") == 0) {
        /* Simulate business hang: pipeline_ready=1 but FPS stays 0.0. */
        signal(SIGTERM, on_term);
        shm_log_append(&shm, IPC_LOG_WARN, "worker entering FPS==0 business hang");
        uint64_t seq = 1;
        while (!g_term) {
            uint64_t now = shm_mono_ns();
            IpcTelemetryPayload p;
            memset(&p, 0, sizeof(p));
            p.seq = seq++;
            p.timestamp_mono_ns = now;
            p.heartbeat_mono_ns = now;
            p.process_start_mono_ns = start_ns;
            p.producer_pid = (uint32_t)getpid();
            p.pipeline_ready = 1U;
            p.fps = 0.0f;
            p.stream_fps = 0.0f;
            shm_write_telemetry(&shm, &p);
            usleep(200000);
        }
        shm_bus_close(&shm);
        return 0;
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
        uint64_t now = shm_mono_ns();
        IpcTelemetryPayload p;
        memset(&p, 0, sizeof(p));
        p.seq = (uint64_t)(i + 1);
        p.timestamp_mono_ns = now;
        p.heartbeat_mono_ns = now;
        p.process_start_mono_ns = start_ns;
        p.producer_pid = (uint32_t)getpid();
        p.pipeline_ready = 1U;
        p.width = 1920; p.height = 1080;
        p.fps = 25.0f; p.stream_fps = 25.0f;
        p.bitrate_kbps = 3200; p.target_bitrate_kbps = 3200;
        shm_write_telemetry(&shm, &p);
        usleep(100000);
    }
    shm_bus_close(&shm);
    return 0;
}
