#define _GNU_SOURCE
#include "blackbox.h"
#include "ota_manager.h"
#include "shm_bus.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/watchdog.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static void read_proc_health(pid_t pid, uint32_t* rss_kb, uint32_t* open_fds, float* temp_c) {
    *rss_kb = 0;
    *open_fds = 0;
    *temp_c = 0.0f;

    if (pid > 0) {
        char path[128];
        snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
        FILE* fp = fopen(path, "r");
        if (fp) {
            char line[256];
            while (fgets(line, sizeof(line), fp)) {
                if (strncmp(line, "VmRSS:", 6) == 0) {
                    unsigned long kb = 0;
                    if (sscanf(line + 6, "%lu", &kb) == 1) *rss_kb = (uint32_t)kb;
                    break;
                }
            }
            fclose(fp);
        }

        snprintf(path, sizeof(path), "/proc/%ld/fd", (long)pid);
        DIR* d = opendir(path);
        if (d) {
            uint32_t cnt = 0;
            while (readdir(d) != NULL) ++cnt;
            closedir(d);
            *open_fds = (cnt >= 2) ? (cnt - 2) : cnt;
        }
    }

    FILE* tf = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (tf) {
        int mc = 0;
        if (fscanf(tf, "%d", &mc) == 1) *temp_c = (float)mc / 1000.0f;
        fclose(tf);
    }
}

static pid_t spawn_worker(const char* bin_path, char* const worker_argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        execv(bin_path, worker_argv);
        fprintf(stderr, "[daemon] ERROR: execv(%s) failed: %s\n", bin_path, strerror(errno));
        _exit(127);
    }
    return pid;
}

/* Strict graceful stop sequence to prevent EBUSY on V4L2/MPP hardware handles:
 * SIGTERM -> poll waitpid up to grace_ms (while feeding WDT) -> SIGKILL -> waitpid. */
static void stop_worker_gracefully(pid_t* child_pid, int wdt_fd, uint32_t grace_ms) {
    if (!child_pid || *child_pid <= 0) return;
    pid_t pid = *child_pid;
    fprintf(stderr, "[daemon] graceful stop pid=%ld: sending SIGTERM (grace=%ums)\n",
            (long)pid, grace_ms);
    kill(pid, SIGTERM);

    uint64_t deadline_ns = shm_mono_ns() + (uint64_t)grace_ms * 1000000ULL;
    int st = 0;
    while (shm_mono_ns() < deadline_ns) {
        if (wdt_fd >= 0) ioctl(wdt_fd, WDIOC_KEEPALIVE, 0);
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            fprintf(stderr, "[daemon] pid=%ld exited gracefully after SIGTERM\n", (long)pid);
            *child_pid = -1;
            return;
        }
        usleep(50000); /* 50ms */
    }

    fprintf(stderr, "[daemon] pid=%ld ignored SIGTERM after %ums; escalating to SIGKILL\n",
            (long)pid, grace_ms);
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    fprintf(stderr, "[daemon] pid=%ld reaped after SIGKILL\n", (long)pid);
    *child_pid = -1;
}

static size_t collect_kpi_history(const OtaKpiSample ring[OTA_KPI_RING_CAPACITY],
                                  size_t total_samples, OtaKpiSample out[OTA_KPI_RING_CAPACITY]) {
    size_t count = (total_samples < OTA_KPI_RING_CAPACITY) ? total_samples : OTA_KPI_RING_CAPACITY;
    size_t start = (total_samples >= OTA_KPI_RING_CAPACITY)
                       ? (total_samples % OTA_KPI_RING_CAPACITY)
                       : 0;
    for (size_t i = 0; i < count; ++i) {
        out[i] = ring[(start + i) % OTA_KPI_RING_CAPACITY];
    }
    return count;
}

static void publish_daemon_control(ShmBusHandle* shm, const OtaStateRecord* ota,
                                   uint64_t cmd_seq, uint32_t cmd_code,
                                   uint32_t wdt_enabled, uint64_t restarts,
                                   uint64_t blackboxes, uint32_t trial_rem_sec,
                                   uint32_t timeout_ms) {
    IpcControlPayload ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.command_seq = cmd_seq;
    ctrl.command_code = cmd_code;
    ctrl.ota_active_slot = ota->active_slot;
    ctrl.ota_state = ota->state;
    ctrl.ota_trial_failures = ota->trial_failures;
    ctrl.ota_trial_remaining_sec = trial_rem_sec;
    ctrl.watchdog_enabled = wdt_enabled;
    ctrl.daemon_pid = (uint32_t)getpid();
    ctrl.daemon_heartbeat_mono_ns = shm_mono_ns();
    ctrl.restart_count = restarts;
    ctrl.blackbox_count = blackboxes;
    strncpy(ctrl.ota_version, ota->slot_version[ota->active_slot], IPC_OTA_VERSION_MAX - 1);
    if (ota->blacklist_count > 0) {
        uint32_t last = (ota->blacklist_count - 1U) % OTA_MAX_BLACKLIST;
        strncpy(ctrl.ota_blacklisted_version, ota->blacklisted[last], IPC_OTA_VERSION_MAX - 1);
    }
    shm_write_control(shm, &ctrl, timeout_ms);
}

int main(int argc, char** argv) {
    const char* shm_name = IPC_SHM_NAME_DEFAULT;
    const char* ota_root = "./ota_slots";
    const char* state_dir = "./ota_state";
    const char* blackbox_dir = "./blackbox";
    const char* incidents_dir = OTA_DEFAULT_INCIDENTS_DIR;
    const char* worker_bin = NULL;
    const char* worker_arg_str = NULL;
    const char* wdt_dev = "/dev/watchdog";
    uint32_t lock_timeout_ms = 500;
    uint32_t trial_window_sec = 60;
    uint32_t grace_ms = 3000;
    int max_runtime_sec = 0;
    int max_crashes = 0;
    int no_wdt = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) shm_name = argv[++i];
        else if (strcmp(argv[i], "--ota-root") == 0 && i + 1 < argc) ota_root = argv[++i];
        else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) state_dir = argv[++i];
        else if (strcmp(argv[i], "--blackbox-dir") == 0 && i + 1 < argc) blackbox_dir = argv[++i];
        else if (strcmp(argv[i], "--incidents-dir") == 0 && i + 1 < argc) incidents_dir = argv[++i];
        else if (strcmp(argv[i], "--worker-bin") == 0 && i + 1 < argc) worker_bin = argv[++i];
        else if (strcmp(argv[i], "--worker-args") == 0 && i + 1 < argc) worker_arg_str = argv[++i];
        else if (strcmp(argv[i], "--wdt-dev") == 0 && i + 1 < argc) wdt_dev = argv[++i];
        else if (strcmp(argv[i], "--lock-timeout-ms") == 0 && i + 1 < argc) lock_timeout_ms = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--trial-window-sec") == 0 && i + 1 < argc) trial_window_sec = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--grace-ms") == 0 && i + 1 < argc) grace_ms = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--max-runtime-sec") == 0 && i + 1 < argc) max_runtime_sec = atoi(argv[++i]);
        else if (strcmp(argv[i], "--max-crashes") == 0 && i + 1 < argc) max_crashes = atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-wdt") == 0) no_wdt = 1;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    ShmBusHandle shm;
    if (shm_bus_open_create(&shm, shm_name) != 0) {
        fprintf(stderr, "[daemon] FATAL: failed to open/validate SHM %s\n", shm_name);
        return 2;
    }

    OtaStateRecord ota;
    if (ota_state_load(state_dir, &ota) != 0) {
        ota_state_init(ota_root, state_dir, "1.0.0", "0.0.0");
        if (ota_state_load(state_dir, &ota) != 0) {
            fprintf(stderr, "[daemon] FATAL: cannot initialize OTA state in %s\n", state_dir);
            shm_bus_close(&shm);
            return 3;
        }
    }
    ota.trial_window_sec = trial_window_sec;

    int wdt_fd = -1;
    if (!no_wdt) {
        wdt_fd = open(wdt_dev, O_WRONLY);
        if (wdt_fd < 0) {
            fprintf(stderr, "[daemon] WARN: cannot open %s (%s); continuing without hardware WDT\n",
                    wdt_dev, strerror(errno));
        }
    }

    char resolved_worker[512];
    if (worker_bin && worker_bin[0]) {
        strncpy(resolved_worker, worker_bin, sizeof(resolved_worker) - 1);
        resolved_worker[sizeof(resolved_worker) - 1] = '\0';
    } else {
        snprintf(resolved_worker, sizeof(resolved_worker), "%s/current/app", ota_root);
    }

    char arg_buf[512];
    char* worker_argv[32];
    int wi = 0;
    worker_argv[wi++] = resolved_worker;
    if (worker_arg_str && worker_arg_str[0]) {
        strncpy(arg_buf, worker_arg_str, sizeof(arg_buf) - 1);
        arg_buf[sizeof(arg_buf) - 1] = '\0';
        char* tok = strtok(arg_buf, " ");
        while (tok && wi < 30) {
            worker_argv[wi++] = tok;
            tok = strtok(NULL, " ");
        }
    }
    worker_argv[wi] = NULL;

    OtaKpiSample kpi_ring[OTA_KPI_RING_CAPACITY];
    memset(kpi_ring, 0, sizeof(kpi_ring));
    size_t kpi_total = 0;

    uint64_t cmd_seq = 1;
    uint64_t restarts = 0;
    uint64_t blackboxes = 0;
    uint64_t start_ns = shm_mono_ns();
    uint64_t trial_start_ns = start_ns;
    int trial_healthy_ticks = 0;

    pid_t child_pid = spawn_worker(resolved_worker, worker_argv);
    shm_log_append(&shm, IPC_LOG_INFO, "edge_daemon started worker");
    publish_daemon_control(&shm, &ota, cmd_seq++,
                           ota.state == IPC_OTA_TRIAL ? IPC_CMD_SELF_TEST_START : IPC_CMD_NONE,
                           wdt_fd >= 0 ? 1U : 0U, restarts, blackboxes,
                           ota.state == IPC_OTA_TRIAL ? trial_window_sec : 0U,
                           lock_timeout_ms);

    while (!g_stop) {
        uint64_t now_ns = shm_mono_ns();
        if (max_runtime_sec > 0 &&
            (now_ns - start_ns) >= (uint64_t)max_runtime_sec * 1000000000ULL) {
            break;
        }

        /* 1. Feed hardware watchdog every tick (never blocked by SHM lock!) */
        if (wdt_fd >= 0) {
            ioctl(wdt_fd, WDIOC_KEEPALIVE, 0);
        }

        uint32_t rss_kb = 0, open_fds = 0;
        float temp_c = 0.0f;
        read_proc_health(child_pid, &rss_kb, &open_fds, &temp_c);

        /* Record rolling 10s KPI sample (50 * 200ms) for rollback incident snapshots */
        OtaKpiSample sample;
        memset(&sample, 0, sizeof(sample));
        sample.timestamp_mono_ns = now_ns;
        sample.vm_rss_kb = rss_kb;
        sample.open_fds = open_fds;
        sample.soc_temp_c = temp_c;
        sample.mutex_timeout_count = ipc_atomic_load_acq_u64(&shm.region->mutex_timeout_count);
        sample.dirty_rollback_count = ipc_atomic_load_acq_u64(&shm.region->dirty_rollback_count);
        IpcTelemetryPayload tel_snap;
        if (shm_read_telemetry_ro(&shm, &tel_snap) == 0) {
            sample.seq = tel_snap.seq;
            sample.fps = tel_snap.fps;
            sample.bitrate_kbps = tel_snap.bitrate_kbps;
            sample.e2e_p99_us = tel_snap.e2e_p99_us;
            sample.npu_infer_err_count = tel_snap.npu_infer_err_count;
            sample.rtcp_loss_pct = tel_snap.rtcp_loss_pct;
            sample.fsm_state = tel_snap.fsm_state;
        }
        kpi_ring[kpi_total % OTA_KPI_RING_CAPACITY] = sample;
        kpi_total++;

        /* 2. Check for staged OTA switch:
         * SIGTERM (3s) -> SIGKILL -> waitpid -> atomic rename() -> spawn new slot */
        OtaStagedRecord staged;
        if (ota_load_staged(state_dir, &staged) == 0) {
            fprintf(stderr, "[daemon] staged OTA detected -> version=%s slot_%c\n",
                    staged.new_version, staged.target_slot == IPC_OTA_SLOT_A ? 'a' : 'b');
            shm_log_append(&shm, IPC_LOG_INFO, "OTA switch: graceful stop -> rename -> respawn");
            stop_worker_gracefully(&child_pid, wdt_fd, grace_ms);
            if (ota_commit_staged(ota_root, state_dir, &staged, &ota) == 0) {
                if (!worker_bin) {
                    snprintf(resolved_worker, sizeof(resolved_worker), "%s/current/app", ota_root);
                    worker_argv[0] = resolved_worker;
                }
                ++restarts;
                child_pid = spawn_worker(resolved_worker, worker_argv);
                trial_start_ns = shm_mono_ns();
                trial_healthy_ticks = 0;
                publish_daemon_control(&shm, &ota, cmd_seq++, IPC_CMD_SELF_TEST_START,
                                       wdt_fd >= 0 ? 1U : 0U, restarts, blackboxes,
                                       trial_window_sec, lock_timeout_ms);
                usleep(200000);
                continue;
            }
        }

        /* 3. Check worker exit / SIGKILL / OOM via waitpid(WNOHANG) */
        if (child_pid > 0) {
            int status = 0;
            pid_t r = waitpid(child_pid, &status, WNOHANG);
            if (r == child_pid) {
                int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
                int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                fprintf(stderr, "[daemon] worker pid=%ld exited (sig=%d code=%d)\n",
                        (long)child_pid, sig, code);

                int lrc = shm_lock_robust_timed(&shm.region->telemetry_mutex, lock_timeout_ms,
                                                shm.region, 0);
                if (lrc == SHM_LOCK_OK || lrc == SHM_LOCK_RECOVERED) {
                    shm_unlock_robust(&shm.region->telemetry_mutex);
                }

                BlackboxEventInfo ev;
                memset(&ev, 0, sizeof(ev));
                ev.crash_seq = ++blackboxes;
                ev.child_pid = child_pid;
                ev.signal_num = sig;
                ev.exit_code = code;
                ev.killed_for_hang = 0;
                ev.ota_active_slot = ota.active_slot;
                strncpy(ev.ota_version, ota.slot_version[ota.active_slot], IPC_OTA_VERSION_MAX - 1);
                ev.vm_rss_kb = rss_kb;
                ev.open_fds = open_fds;
                ev.soc_temp_c = temp_c;
                blackbox_capture(blackbox_dir, &shm, &ev);

                if (ota.state == IPC_OTA_TRIAL &&
                    (ota.trial_failures + 1U) >= ota.max_trial_failures) {
                    OtaKpiSample ordered[OTA_KPI_RING_CAPACITY];
                    size_t sc = collect_kpi_history(kpi_ring, kpi_total, ordered);
                    ota_save_rollback_incident(incidents_dir, &ota, "worker_crash_exit", ordered, sc);
                }

                int rolled = ota_on_trial_failure(ota_root, state_dir, &ota);
                if (rolled == 1) {
                    trial_start_ns = now_ns;
                    trial_healthy_ticks = 0;
                    if (!worker_bin) {
                        snprintf(resolved_worker, sizeof(resolved_worker), "%s/current/app", ota_root);
                        worker_argv[0] = resolved_worker;
                    }
                }

                if (max_crashes > 0 && (int)blackboxes >= max_crashes) {
                    child_pid = -1;
                    break;
                }

                ++restarts;
                child_pid = spawn_worker(resolved_worker, worker_argv);
                trial_start_ns = shm_mono_ns();
                trial_healthy_ticks = 0;
            }
        }

        /* 4. CLOCK_MONOTONIC robust mutex health probe — detects lock-held hang */
        int lrc = shm_lock_robust_timed(&shm.region->telemetry_mutex, lock_timeout_ms,
                                        shm.region, 0);
        if (lrc == SHM_LOCK_OK || lrc == SHM_LOCK_RECOVERED) {
            shm_unlock_robust(&shm.region->telemetry_mutex);
            if (lrc == SHM_LOCK_RECOVERED) {
                shm_log_append(&shm, IPC_LOG_WARN, "daemon recovered EOWNERDEAD telemetry mutex");
            }
            if (ota.state == IPC_OTA_TRIAL) {
                trial_healthy_ticks++;
                uint64_t elapsed_sec = (now_ns - trial_start_ns) / 1000000000ULL;
                if (elapsed_sec >= trial_window_sec && trial_healthy_ticks >= 2) {
                    ota_on_trial_pass(state_dir, &ota);
                    publish_daemon_control(&shm, &ota, cmd_seq++, IPC_CMD_SELF_TEST_STOP,
                                           wdt_fd >= 0 ? 1U : 0U, restarts, blackboxes, 0,
                                           lock_timeout_ms);
                }
            }
        } else if (lrc == SHM_LOCK_TIMEOUT) {
            fprintf(stderr,
                    "[daemon] HANG DETECTED: telemetry_mutex clocklock timed out (%ums); force-killing pid=%ld\n",
                    lock_timeout_ms, (long)child_pid);
            shm_log_append(&shm, IPC_LOG_ERROR, "telemetry_mutex clocklock timeout; killing hung worker");

            if (child_pid > 0) {
                kill(child_pid, SIGKILL);
                int status = 0;
                waitpid(child_pid, &status, 0);

                int rrc = shm_lock_robust_timed(&shm.region->telemetry_mutex, lock_timeout_ms,
                                                shm.region, 0);
                if (rrc == SHM_LOCK_OK || rrc == SHM_LOCK_RECOVERED) {
                    shm_unlock_robust(&shm.region->telemetry_mutex);
                }

                BlackboxEventInfo ev;
                memset(&ev, 0, sizeof(ev));
                ev.crash_seq = ++blackboxes;
                ev.child_pid = child_pid;
                ev.signal_num = SIGKILL;
                ev.exit_code = -1;
                ev.killed_for_hang = 1;
                ev.ota_active_slot = ota.active_slot;
                strncpy(ev.ota_version, ota.slot_version[ota.active_slot], IPC_OTA_VERSION_MAX - 1);
                ev.vm_rss_kb = rss_kb;
                ev.open_fds = open_fds;
                ev.soc_temp_c = temp_c;
                blackbox_capture(blackbox_dir, &shm, &ev);

                if (ota.state == IPC_OTA_TRIAL &&
                    (ota.trial_failures + 1U) >= ota.max_trial_failures) {
                    OtaKpiSample ordered[OTA_KPI_RING_CAPACITY];
                    size_t sc = collect_kpi_history(kpi_ring, kpi_total, ordered);
                    ota_save_rollback_incident(incidents_dir, &ota, "mutex_clocklock_timeout", ordered, sc);
                }

                int rolled = ota_on_trial_failure(ota_root, state_dir, &ota);
                if (rolled == 1 && !worker_bin) {
                    snprintf(resolved_worker, sizeof(resolved_worker), "%s/current/app", ota_root);
                    worker_argv[0] = resolved_worker;
                }

                if (max_crashes > 0 && (int)blackboxes >= max_crashes) {
                    child_pid = -1;
                    break;
                }

                ++restarts;
                child_pid = spawn_worker(resolved_worker, worker_argv);
                trial_start_ns = shm_mono_ns();
                trial_healthy_ticks = 0;
            }
        }

        uint32_t rem = 0;
        if (ota.state == IPC_OTA_TRIAL) {
            uint64_t el = (now_ns - trial_start_ns) / 1000000000ULL;
            rem = (el < trial_window_sec) ? (uint32_t)(trial_window_sec - el) : 0U;
        }
        publish_daemon_control(&shm, &ota, cmd_seq, IPC_CMD_NONE,
                               wdt_fd >= 0 ? 1U : 0U, restarts, blackboxes, rem,
                               lock_timeout_ms);

        usleep(200000); /* 200ms watchdog tick */
    }

    stop_worker_gracefully(&child_pid, wdt_fd, grace_ms);

    if (wdt_fd >= 0) {
        const char v = 'V';
        if (write(wdt_fd, &v, 1) < 0) {}
        close(wdt_fd);
    }
    shm_bus_close(&shm);
    return 0;
}
