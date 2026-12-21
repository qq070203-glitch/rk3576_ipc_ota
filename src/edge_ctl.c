#define _GNU_SOURCE
#include "ota_manager.h"
#include "shm_bus.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char* fsm_name(uint32_t s) {
    switch (s) {
        case IPC_FSM_IDLE: return "IDLE";
        case IPC_FSM_ACTIVE: return "ACTIVE";
        case IPC_FSM_COOLDOWN: return "COOLDOWN";
        default: return "UNKNOWN";
    }
}

static const char* ota_state_name(uint32_t s) {
    switch (s) {
        case IPC_OTA_COMMITTED: return "COMMITTED";
        case IPC_OTA_TRIAL: return "TRIAL";
        case IPC_OTA_ROLLBACK: return "ROLLBACK";
        default: return "UNKNOWN";
    }
}

static const char* audio_mode_name(uint32_t m) {
    switch (m) {
        case IPC_AUDIO_OFF: return "OFF";
        case IPC_AUDIO_ACTIVE: return "ACTIVE";
        case IPC_AUDIO_DEGRADED_VIDEO_ONLY: return "DEGRADED_VIDEO_ONLY";
        default: return "UNKNOWN";
    }
}

static const char* log_level_name(uint32_t lvl) {
    switch (lvl) {
        case IPC_LOG_DEBUG: return "DEBUG";
        case IPC_LOG_INFO:  return "INFO";
        case IPC_LOG_WARN:  return "WARN";
        case IPC_LOG_ERROR: return "ERROR";
        case IPC_LOG_FATAL: return "FATAL";
        default:            return "UNKNOWN";
    }
}

static int cmd_status(const char* shm_name, int once, int interval_ms) {
    ShmBusHandle shm;
    /* STRICTLY read-only attach (O_RDONLY + PROT_READ), ABI v2.0 validated on map */
    if (shm_bus_open_attach(&shm, shm_name, 1) != 0) {
        fprintf(stderr, "[edge_ctl] ERROR: cannot attach read-only to SHM '%s'\n", shm_name);
        return 1;
    }

    for (;;) {
        IpcTelemetryPayload tel;
        IpcControlPayload ctrl;
        IpcAlarmEvent alarm;
        memset(&tel, 0, sizeof(tel));
        memset(&ctrl, 0, sizeof(ctrl));
        memset(&alarm, 0, sizeof(alarm));
        int has_tel = (shm_read_telemetry_ro(&shm, &tel) == 0);
        int has_ctrl = (shm_read_control_ro(&shm, &ctrl) == 0);
        int has_alarm = (shm_read_alarm_latest(&shm, &alarm) == 0);
        uint64_t now = shm_mono_ns();

        if (!once) {
            printf("\033[2J\033[H");
        }
        printf("==================================================================\n");
        printf("  RK3576 Edge Vision & OTA Monitor (edge_ctl status · READ-ONLY)\n");
        printf("  SHM: %s | ABI: 0x%08x | DirtyDrops: %lu | CrcMismatch: %lu\n",
               shm_name, shm.region->header.abi_version,
               (unsigned long)ipc_atomic_load_acq_u64(&shm.region->dirty_read_drop_count),
               (unsigned long)ipc_atomic_load_acq_u64(&shm.region->crc_mismatch_count));
        printf("==================================================================\n");

        if (has_tel) {
            uint64_t hb_age_ms = (now >= tel.heartbeat_mono_ns)
                                     ? (now - tel.heartbeat_mono_ns) / 1000000ULL
                                     : 0ULL;
            printf("Video      : %ux%u %s @ %.1f/%.1f FPS (cap/str) | Ready=%u | Bitrate: %u/%u kbps | GOP: %u | IDR: %lu\n",
                   tel.width, tel.height, tel.codec_type ? "H.265" : "H.264",
                   tel.fps, tel.stream_fps, tel.pipeline_ready,
                   tel.bitrate_kbps, tel.target_bitrate_kbps,
                   tel.gop_len, (unsigned long)tel.idr_count);
            printf("Seq/HB     : seq=%lu | pid=%u | heartbeat_age=%lu ms | Temp: %.1f C\n",
                   (unsigned long)tel.seq, tel.producer_pid,
                   (unsigned long)hb_age_ms, tel.soc_temp_c);
            printf("5-Node Lat : Cap=%uus Pre=%uus Enc=%uus NPU=%uus(P99=%u) Str=%uus | E2E P50/P95/P99=%u/%u/%u us\n",
                   tel.lat_capture.last_us, tel.lat_preprocess.last_us,
                   tel.lat_encode.last_us, tel.lat_npu.last_us, tel.lat_npu.p99_us,
                   tel.lat_stream.last_us,
                   tel.e2e_p50_us, tel.e2e_p95_us, tel.e2e_p99_us);
            printf("AI / ROI   : NPU=%s (ok=%lu err=%lu drop=%lu) | Tracks=%u | ROI=%u | FSM=%s\n",
                   tel.npu_enabled ? "ON" : "OFF",
                   (unsigned long)tel.npu_infer_ok_count,
                   (unsigned long)tel.npu_infer_err_count,
                   (unsigned long)tel.npu_dropped_frames,
                   tel.track_count, tel.roi_count, fsm_name(tel.fsm_state));
            printf("Rec/Audio  : RecQ=%u drop=%lu seg=%u | Audio=%s xrun=%lu av_sync=%.1fms | UDP JB jit=%.1fms loss=%.1f%%\n",
                   tel.rec_queue_depth, (unsigned long)tel.rec_dropped_frames,
                   tel.rec_active_segment, audio_mode_name(tel.audio_mode),
                   (unsigned long)tel.audio_xrun_count, tel.av_sync_offset_ms,
                   tel.audio_udp_jitter_ms, tel.audio_udp_loss_pct);
            printf("Resources  : VmRSS=%u KB | OpenFDs=%u | SelfTest=%s(%s)\n",
                   tel.vm_rss_kb, tel.open_fds,
                   tel.self_test_active ? "ON" : "OFF",
                   tel.self_test_passed ? "PASS" : "WAIT");
        } else {
            printf("Telemetry  : [NO VALID SLOT YET]\n");
        }

        if (has_alarm) {
            printf("Last Alarm : id=%lu type=%u rec=%u track=%u cls=%u roi=[%d,%d,%d,%d] file=%s\n",
                   (unsigned long)alarm.event_id, alarm.event_type, alarm.record_state,
                   alarm.track_id, alarm.class_id,
                   alarm.roi_box[0], alarm.roi_box[1], alarm.roi_box[2], alarm.roi_box[3],
                   alarm.prerecord_file[0] ? alarm.prerecord_file : "-");
        }

        if (has_ctrl) {
            printf("OTA Slot   : slot_%c | State=%s | Ver=%s | TrialFails=%u | Win=%us Rem=%us | Blacklist=%s\n",
                   ctrl.ota_active_slot == IPC_OTA_SLOT_A ? 'a' : 'b',
                   ota_state_name(ctrl.ota_state),
                   ctrl.ota_version[0] ? ctrl.ota_version : "-",
                   ctrl.ota_trial_failures, ctrl.ota_trial_window_sec,
                   ctrl.ota_trial_remaining_sec,
                   ctrl.ota_blacklisted_version[0] ? ctrl.ota_blacklisted_version : "none");
            printf("Daemon     : pid=%u | WDT=%s | Restarts=%lu | Blackbox=%lu\n",
                   ctrl.daemon_pid, ctrl.watchdog_enabled ? "ON" : "OFF",
                   (unsigned long)ctrl.restart_count, (unsigned long)ctrl.blackbox_count);
        } else {
            printf("OTA Slot   : [NO CONTROL SLOT YET]\n");
        }
        printf("==================================================================\n");
        fflush(stdout);

        if (once) break;
        usleep((useconds_t)(interval_ms * 1000));
    }

    shm_bus_close(&shm);
    return 0;
}

static int cmd_logs(const char* shm_name, int limit) {
    if (limit <= 0) {
        fprintf(stderr, "[edge_ctl] ERROR: --limit must be a positive integer (got %d)\n", limit);
        return 1;
    }

    ShmBusHandle shm;
    /* STRICTLY read-only attach (O_RDONLY + PROT_READ), ABI v2.0 validated on map */
    if (shm_bus_open_attach(&shm, shm_name, 1) != 0) {
        fprintf(stderr, "[edge_ctl] ERROR: cannot attach read-only to SHM '%s'\n", shm_name);
        return 1;
    }

    size_t fetch = ((size_t)limit > IPC_LOG_RING_CAPACITY) ? (size_t)IPC_LOG_RING_CAPACITY : (size_t)limit;
    IpcLogPayload* entries = (IpcLogPayload*)calloc(fetch, sizeof(IpcLogPayload));
    if (!entries) {
        fprintf(stderr, "[edge_ctl] ERROR: out of memory allocating log buffer (%zu entries)\n", fetch);
        shm_bus_close(&shm);
        return 1;
    }

    uint64_t wseq = ipc_atomic_load_acq_u64(&shm.region->log_ring.write_seq);
    size_t n = shm_read_logs_recent(&shm, entries, fetch);

    printf("==================================================================\n");
    printf("  RK3576 Edge Vision Log Ring (edge_ctl logs · READ-ONLY)\n");
    printf("  SHM: %s | ABI: 0x%08x | WriteSeq: %lu | Showing: %zu (limit=%d cap=%u) | DirtyDrops: %lu | CrcMismatch: %lu\n",
           shm_name, shm.region->header.abi_version,
           (unsigned long)wseq, n, limit, IPC_LOG_RING_CAPACITY,
           (unsigned long)ipc_atomic_load_acq_u64(&shm.region->dirty_read_drop_count),
           (unsigned long)ipc_atomic_load_acq_u64(&shm.region->crc_mismatch_count));
    printf("==================================================================\n");

    if (n == 0U) {
        printf("  [NO LOG ENTRIES YET]\n");
    } else {
        for (size_t i = 0; i < n; ++i) {
            printf("[#%u] [%-5s] ts=%lu ns | %s\n",
                   entries[i].seq,
                   log_level_name(entries[i].level),
                   (unsigned long)entries[i].timestamp_mono_ns,
                   entries[i].msg);
        }
    }
    printf("==================================================================\n");
    fflush(stdout);

    free(entries);
    shm_bus_close(&shm);
    return 0;
}

static int cmd_ota_status(const char* state_dir) {
    OtaStateRecord rec;
    if (ota_state_load(state_dir, &rec) != 0) {
        fprintf(stderr, "[edge_ctl] ERROR: cannot load OTA state from %s\n", state_dir);
        return 1;
    }
    printf("OTA Active Slot : slot_%c\n", rec.active_slot == IPC_OTA_SLOT_A ? 'a' : 'b');
    printf("OTA State       : %s\n", ota_state_name(rec.state));
    printf("Generation      : %lu\n", (unsigned long)rec.generation);
    printf("Slot A Version  : %s\n", rec.slot_version[0]);
    printf("Slot B Version  : %s\n", rec.slot_version[1]);
    printf("Trial Window    : %u s\n", rec.trial_window_sec);
    printf("Trial Failures  : %u / %u\n", rec.trial_failures, rec.max_trial_failures);
    printf("Blacklist (%u)  :", rec.blacklist_count);
    for (uint32_t i = 0; i < rec.blacklist_count && i < OTA_MAX_BLACKLIST; ++i) {
        printf(" %s", rec.blacklisted[i]);
    }
    printf("\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("Usage:\n");
        printf("  %s status [--shm name] [--once] [--interval-ms ms]\n", argv[0]);
        printf("  %s logs [--shm name] [--limit N | -n N]\n", argv[0]);
        printf("  %s ota-status --state-dir dir\n", argv[0]);
        return 0;
    }

    if (strcmp(argv[1], "status") == 0) {
        const char* shm_name = IPC_SHM_NAME_DEFAULT;
        int once = 0;
        int interval_ms = 1000;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) shm_name = argv[++i];
            else if (strcmp(argv[i], "--once") == 0) once = 1;
            else if (strcmp(argv[i], "--interval-ms") == 0 && i + 1 < argc) interval_ms = atoi(argv[++i]);
        }
        return cmd_status(shm_name, once, interval_ms);
    }

    if (strcmp(argv[1], "logs") == 0) {
        const char* shm_name = IPC_SHM_NAME_DEFAULT;
        int limit = 20;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) {
                shm_name = argv[++i];
            } else if (strcmp(argv[i], "--limit") == 0 || strcmp(argv[i], "-n") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "[edge_ctl] ERROR: %s requires a positive integer argument\n", argv[i]);
                    return 1;
                }
                char* endp = NULL;
                long v = strtol(argv[++i], &endp, 10);
                if (!endp || *endp != '\0' || v <= 0 || v > 1000000L) {
                    fprintf(stderr, "[edge_ctl] ERROR: invalid limit '%s'\n", argv[i]);
                    return 1;
                }
                limit = (int)v;
            }
        }
        return cmd_logs(shm_name, limit);
    }

    if (strcmp(argv[1], "ota-status") == 0) {
        const char* state_dir = "./ota_state";
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) state_dir = argv[++i];
        }
        return cmd_ota_status(state_dir);
    }

    fprintf(stderr, "Unknown subcommand: %s\n", argv[1]);
    return 1;
}
