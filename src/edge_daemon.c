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
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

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

static pid_t spawn_worker(const char* bin_path, char* const worker_argv[], const sigset_t* orig_mask) {
    pid_t pid = fork();
    if (pid == 0) {
        /* Restore default signal mask in child before execv. */
        sigprocmask(SIG_SETMASK, orig_mask, NULL);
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
                                   uint64_t blackboxes, uint32_t trial_window_sec,
                                   uint64_t trial_start_mono_ns, uint32_t trial_rem_sec) {
    IpcControlPayload ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.command_seq = cmd_seq;
    ctrl.daemon_heartbeat_mono_ns = shm_mono_ns();
    ctrl.ota_trial_start_mono_ns = (ota->state == IPC_OTA_TRIAL) ? trial_start_mono_ns : 0ULL;
    ctrl.restart_count = restarts;
    ctrl.blackbox_count = blackboxes;
    ctrl.command_code = cmd_code;
    ctrl.ota_active_slot = ota->active_slot;
    ctrl.ota_state = ota->state;
    ctrl.ota_trial_failures = ota->trial_failures;
    ctrl.ota_trial_window_sec = trial_window_sec;
    ctrl.ota_trial_remaining_sec = trial_rem_sec;
    ctrl.watchdog_enabled = wdt_enabled;
    ctrl.daemon_pid = (uint32_t)getpid();
    strncpy(ctrl.ota_version, ota->slot_version[ota->active_slot], IPC_OTA_VERSION_MAX - 1);
    if (ota->blacklist_count > 0) {
        uint32_t last = (ota->blacklist_count - 1U) % OTA_MAX_BLACKLIST;
        strncpy(ctrl.ota_blacklisted_version, ota->blacklisted[last], IPC_OTA_VERSION_MAX - 1);
    }
    (void)shm_write_control(shm, &ctrl);
}

static void refresh_worker_path(const char* worker_bin, const char* ota_root,
                                char resolved_worker[512], char* worker_argv[]) {
    if (!worker_bin) {
        snprintf(resolved_worker, 512, "%s/current/app", ota_root);
        worker_argv[0] = resolved_worker;
    }
}

static uint32_t next_backoff_ms(uint32_t current_ms) {
    if (current_ms == 0U) return 100U;
    uint32_t next = current_ms * 2U;
    return (next > 3200U) ? 3200U : next;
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
    uint32_t trial_window_sec = OTA_DEFAULT_TRIAL_SEC; /* 30s */
    uint32_t warmup_sec = 10U;
    uint32_t hang_sec = IPC_WATCHDOG_HANG_SEC;         /* 5s */
    uint32_t grace_ms = 3000U;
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
        else if (strcmp(argv[i], "--trial-window-sec") == 0 && i + 1 < argc) trial_window_sec = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--warmup-sec") == 0 && i + 1 < argc) warmup_sec = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--hang-sec") == 0 && i + 1 < argc) hang_sec = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--grace-ms") == 0 && i + 1 < argc) grace_ms = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--max-runtime-sec") == 0 && i + 1 < argc) max_runtime_sec = atoi(argv[++i]);
        else if (strcmp(argv[i], "--max-crashes") == 0 && i + 1 < argc) max_crashes = atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-wdt") == 0) no_wdt = 1;
    }

    if (trial_window_sec == 0U) trial_window_sec = OTA_DEFAULT_TRIAL_SEC;
    if (hang_sec == 0U) hang_sec = IPC_WATCHDOG_HANG_SEC;

    /* Block SIGINT/SIGTERM/SIGCHLD and handle them deterministically via epoll + signalfd. */
    sigset_t orig_mask, sig_mask;
    sigemptyset(&sig_mask);
    sigaddset(&sig_mask, SIGINT);
    sigaddset(&sig_mask, SIGTERM);
    sigaddset(&sig_mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &sig_mask, &orig_mask) != 0) {
        fprintf(stderr, "[daemon] FATAL: sigprocmask failed: %s\n", strerror(errno));
        return 1;
    }

    int sig_fd = signalfd(-1, &sig_mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sig_fd < 0) {
        fprintf(stderr, "[daemon] FATAL: signalfd failed: %s\n", strerror(errno));
        return 1;
    }

    int ep_fd = epoll_create1(EPOLL_CLOEXEC);
    if (ep_fd < 0) {
        fprintf(stderr, "[daemon] FATAL: epoll_create1 failed: %s\n", strerror(errno));
        close(sig_fd);
        return 1;
    }
    struct epoll_event ev_sig;
    memset(&ev_sig, 0, sizeof(ev_sig));
    ev_sig.events = EPOLLIN;
    ev_sig.data.fd = sig_fd;
    if (epoll_ctl(ep_fd, EPOLL_CTL_ADD, sig_fd, &ev_sig) != 0) {
        fprintf(stderr, "[daemon] FATAL: epoll_ctl failed: %s\n", strerror(errno));
        close(ep_fd);
        close(sig_fd);
        return 1;
    }

    ShmBusHandle shm;
    if (shm_bus_open_create(&shm, shm_name) != 0) {
        fprintf(stderr, "[daemon] FATAL: failed to open/validate SHM %s\n", shm_name);
        close(ep_fd);
        close(sig_fd);
        return 2;
    }

    OtaStateRecord ota;
    if (ota_state_load(state_dir, &ota) != 0) {
        ota_state_init(ota_root, state_dir, "1.0.0", "0.0.0");
        if (ota_state_load(state_dir, &ota) != 0) {
            fprintf(stderr, "[daemon] FATAL: cannot initialize OTA state in %s\n", state_dir);
            shm_bus_close(&shm);
            close(ep_fd);
            close(sig_fd);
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
    uint64_t worker_spawn_ns = start_ns;
    uint64_t zero_fps_since_ns = 0ULL;
    uint64_t pending_respawn_ns = 0ULL;
    uint32_t backoff_ms = 0U;
    uint32_t last_rss_kb = 0U;
    uint32_t last_open_fds = 0U;
    int trial_healthy_ticks = 0;
    int stop = 0;

    pid_t child_pid = spawn_worker(resolved_worker, worker_argv, &orig_mask);
    fprintf(stderr, "[daemon] started worker pid=%ld bin=%s (trial=%us warmup=%us hang=%us)\n",
            (long)child_pid, resolved_worker, trial_window_sec, warmup_sec, hang_sec);
    publish_daemon_control(&shm, &ota, cmd_seq++,
                           ota.state == IPC_OTA_TRIAL ? IPC_CMD_SELF_TEST_START : IPC_CMD_NONE,
                           wdt_fd >= 0 ? 1U : 0U, restarts, blackboxes,
                           trial_window_sec, trial_start_ns,
                           ota.state == IPC_OTA_TRIAL ? trial_window_sec : 0U);

    while (!stop) {
        struct epoll_event events[4];
        int nfds = epoll_wait(ep_fd, events, 4, 200); /* 200ms watchdog tick */
        uint64_t now_ns = shm_mono_ns();
        int got_sigchld = 0;

        if (nfds > 0) {
            for (int i = 0; i < nfds; ++i) {
                if (events[i].data.fd == sig_fd) {
                    struct signalfd_siginfo si;
                    while (read(sig_fd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
                        if (si.ssi_signo == SIGINT || si.ssi_signo == SIGTERM) {
                            fprintf(stderr, "[daemon] received signal %u; shutting down\n", si.ssi_signo);
                            stop = 1;
                        } else if (si.ssi_signo == SIGCHLD) {
                            got_sigchld = 1;
                        }
                    }
                }
            }
        }
        if (stop) break;

        if (max_runtime_sec > 0 &&
            (now_ns - start_ns) >= (uint64_t)max_runtime_sec * 1000000000ULL) {
            break;
        }

        /* 1. Feed hardware watchdog every tick (lock-free, never blocked by worker). */
        if (wdt_fd >= 0) {
            ioctl(wdt_fd, WDIOC_KEEPALIVE, 0);
        }

        /* Handle delayed exponential-backoff respawn if scheduled. */
        if (child_pid <= 0 && pending_respawn_ns > 0ULL && now_ns >= pending_respawn_ns) {
            pending_respawn_ns = 0ULL;
            ++restarts;
            worker_spawn_ns = now_ns;
            trial_start_ns = now_ns;
            zero_fps_since_ns = 0ULL;
            trial_healthy_ticks = 0;
            last_rss_kb = 0U;
            last_open_fds = 0U;
            child_pid = spawn_worker(resolved_worker, worker_argv, &orig_mask);
            fprintf(stderr, "[daemon] respawned worker pid=%ld (restart=%lu backoff=%ums)\n",
                    (long)child_pid, (unsigned long)restarts, backoff_ms);
        }

        uint32_t rss_kb = 0, open_fds = 0;
        float temp_c = 0.0f;
        read_proc_health(child_pid, &rss_kb, &open_fds, &temp_c);

        /* Record rolling 10s KPI sample (50 * 200ms) for rollback incident snapshots. */
        OtaKpiSample sample;
        memset(&sample, 0, sizeof(sample));
        sample.timestamp_mono_ns = now_ns;
        sample.vm_rss_kb = rss_kb;
        sample.open_fds = open_fds;
        sample.soc_temp_c = temp_c;
        sample.dirty_read_drop_count = ipc_atomic_load_acq_u64(&shm.region->dirty_read_drop_count);
        sample.crc_mismatch_count = ipc_atomic_load_acq_u64(&shm.region->crc_mismatch_count);

        IpcTelemetryPayload tel_snap;
        memset(&tel_snap, 0, sizeof(tel_snap));
        int has_tel = (shm_read_telemetry_ro(&shm, &tel_snap) == 0);
        if (has_tel) {
            sample.seq = tel_snap.seq;
            sample.fps = tel_snap.fps;
            sample.stream_fps = tel_snap.stream_fps;
            sample.bitrate_kbps = tel_snap.bitrate_kbps;
            sample.e2e_p99_us = tel_snap.e2e_p99_us;
            sample.npu_infer_err_count = tel_snap.npu_infer_err_count;
            sample.audio_xrun_count = tel_snap.audio_xrun_count;
            sample.av_sync_offset_ms = tel_snap.av_sync_offset_ms;
            sample.fsm_state = tel_snap.fsm_state;
        }
        if (rss_kb > 0U) last_rss_kb = rss_kb;
        if (open_fds > 0U) last_open_fds = open_fds;
        if (child_pid > 0 && has_tel && tel_snap.producer_pid == (uint32_t)child_pid) {
            if (last_rss_kb == 0U && tel_snap.vm_rss_kb > 0U) last_rss_kb = tel_snap.vm_rss_kb;
            if (last_open_fds == 0U && tel_snap.open_fds > 0U) last_open_fds = tel_snap.open_fds;
        }
        kpi_ring[kpi_total % OTA_KPI_RING_CAPACITY] = sample;
        kpi_total++;

        /* 2. Check for staged OTA switch:
         * SIGTERM (grace_ms) -> SIGKILL -> waitpid -> atomic rename() -> spawn new slot. */
        OtaStagedRecord staged;
        if (ota_load_staged(state_dir, &staged) == 0) {
            fprintf(stderr, "[daemon] staged OTA detected -> version=%s slot_%c\n",
                    staged.new_version, staged.target_slot == IPC_OTA_SLOT_A ? 'a' : 'b');
            stop_worker_gracefully(&child_pid, wdt_fd, grace_ms);
            if (ota_commit_staged(ota_root, state_dir, &staged, &ota) == 0) {
                refresh_worker_path(worker_bin, ota_root, resolved_worker, worker_argv);
                ++restarts;
                backoff_ms = 0U;
                pending_respawn_ns = 0ULL;
                zero_fps_since_ns = 0ULL;
                trial_healthy_ticks = 0;
                worker_spawn_ns = shm_mono_ns();
                trial_start_ns = worker_spawn_ns;
                last_rss_kb = 0U;
                last_open_fds = 0U;
                child_pid = spawn_worker(resolved_worker, worker_argv, &orig_mask);
                fprintf(stderr, "[daemon] OTA trial started pid=%ld version=%s window=%us\n",
                        (long)child_pid, ota.slot_version[ota.active_slot], trial_window_sec);
                publish_daemon_control(&shm, &ota, cmd_seq++, IPC_CMD_SELF_TEST_START,
                                       wdt_fd >= 0 ? 1U : 0U, restarts, blackboxes,
                                       trial_window_sec, trial_start_ns, trial_window_sec);
                continue;
            }
        }

        /* 3. Reap exited worker (triggered via signalfd SIGCHLD or periodic check). */
        if (child_pid > 0) {
            int status = 0;
            pid_t r = waitpid(child_pid, &status, WNOHANG);
            if (r == child_pid || (got_sigchld && r < 0 && errno == ECHILD)) {
                int sig = (r == child_pid && WIFSIGNALED(status)) ? WTERMSIG(status) : 0;
                int code = (r == child_pid && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
                fprintf(stderr, "[daemon] worker pid=%ld exited (sig=%d code=%d)\n",
                        (long)child_pid, sig, code);

                BlackboxEventInfo ev;
                memset(&ev, 0, sizeof(ev));
                ev.crash_seq = ++blackboxes;
                ev.child_pid = child_pid;
                ev.signal_num = sig;
                ev.exit_code = code;
                ev.killed_for_hang = 0;
                ev.ota_active_slot = ota.active_slot;
                strncpy(ev.ota_version, ota.slot_version[ota.active_slot], IPC_OTA_VERSION_MAX - 1);
                int use_tel_proc = (has_tel && tel_snap.producer_pid == (uint32_t)child_pid);
                ev.vm_rss_kb = (use_tel_proc && tel_snap.vm_rss_kb > 0U)
                                   ? tel_snap.vm_rss_kb
                                   : ((rss_kb > 0U) ? rss_kb : last_rss_kb);
                ev.open_fds = (use_tel_proc && tel_snap.open_fds > 0U)
                                  ? tel_snap.open_fds
                                  : ((open_fds > 0U) ? open_fds : last_open_fds);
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
                    refresh_worker_path(worker_bin, ota_root, resolved_worker, worker_argv);
                }

                child_pid = -1;
                zero_fps_since_ns = 0ULL;
                trial_healthy_ticks = 0;

                if (max_crashes > 0 && (int)blackboxes >= max_crashes) {
                    break;
                }

                backoff_ms = next_backoff_ms(backoff_ms);
                pending_respawn_ns = now_ns + (uint64_t)backoff_ms * 1000000ULL;
            }
        }

        /* 4. Lock-free business liveness & hang detection (excludes startup warmup). */
        if (child_pid > 0) {
            uint64_t since_spawn_ns = (now_ns >= worker_spawn_ns) ? (now_ns - worker_spawn_ns) : 0ULL;
            int tel_is_current_run = has_tel &&
                                     (tel_snap.producer_pid == (uint32_t)child_pid ||
                                      tel_snap.process_start_mono_ns >= worker_spawn_ns);
            int past_warmup = (since_spawn_ns >= (uint64_t)warmup_sec * 1000000000ULL);
            int pipeline_ready = tel_is_current_run && (tel_snap.pipeline_ready != 0U);
            int monitor_active = pipeline_ready || past_warmup;

            uint64_t hang_limit_ns = (uint64_t)hang_sec * 1000000000ULL;
            uint64_t hb_age_ns = (tel_is_current_run && now_ns >= tel_snap.heartbeat_mono_ns)
                                     ? (now_ns - tel_snap.heartbeat_mono_ns)
                                     : 0ULL;
            int hb_stale = tel_is_current_run && (hb_age_ns >= hang_limit_ns);
            int healthy = tel_is_current_run && !hb_stale && (tel_snap.fps > 0.0f);

            if (healthy) {
                zero_fps_since_ns = 0ULL;
                if (since_spawn_ns >= 10000000000ULL) {
                    backoff_ms = 0U; /* sustained healthy run resets backoff */
                }
                if (ota.state == IPC_OTA_TRIAL) {
                    trial_healthy_ticks++;
                    uint64_t elapsed_sec = (now_ns - trial_start_ns) / 1000000000ULL;
                    if (elapsed_sec >= trial_window_sec && trial_healthy_ticks >= 2) {
                        ota_on_trial_pass(state_dir, &ota);
                        publish_daemon_control(&shm, &ota, cmd_seq++, IPC_CMD_SELF_TEST_STOP,
                                               wdt_fd >= 0 ? 1U : 0U, restarts, blackboxes,
                                               trial_window_sec, 0ULL, 0U);
                    }
                }
            } else if (monitor_active) {
                if (zero_fps_since_ns == 0ULL) {
                    zero_fps_since_ns = now_ns;
                }
                uint64_t hung_ns = now_ns - zero_fps_since_ns;
                if (hb_stale && hb_age_ns > hung_ns) {
                    hung_ns = hb_age_ns;
                }
                if (hung_ns >= hang_limit_ns) {
                    fprintf(stderr,
                            "[daemon] HANG DETECTED: pid=%ld FPS==0 or stale heartbeat for %lus (post-warmup); force-killing\n",
                            (long)child_pid, (unsigned long)(hung_ns / 1000000000ULL));

                    kill(child_pid, SIGKILL);
                    int status = 0;
                    waitpid(child_pid, &status, 0);

                    BlackboxEventInfo ev;
                    memset(&ev, 0, sizeof(ev));
                    ev.crash_seq = ++blackboxes;
                    ev.child_pid = child_pid;
                    ev.signal_num = SIGKILL;
                    ev.exit_code = -1;
                    ev.killed_for_hang = 1;
                    ev.ota_active_slot = ota.active_slot;
                    strncpy(ev.ota_version, ota.slot_version[ota.active_slot], IPC_OTA_VERSION_MAX - 1);
                    ev.vm_rss_kb = (rss_kb > 0U) ? rss_kb : last_rss_kb;
                    ev.open_fds = (open_fds > 0U) ? open_fds : last_open_fds;
                    ev.soc_temp_c = temp_c;
                    blackbox_capture(blackbox_dir, &shm, &ev);

                    if (ota.state == IPC_OTA_TRIAL &&
                        (ota.trial_failures + 1U) >= ota.max_trial_failures) {
                        OtaKpiSample ordered[OTA_KPI_RING_CAPACITY];
                        size_t sc = collect_kpi_history(kpi_ring, kpi_total, ordered);
                        ota_save_rollback_incident(incidents_dir, &ota, "business_hang_fps_zero", ordered, sc);
                    }

                    int rolled = ota_on_trial_failure(ota_root, state_dir, &ota);
                    if (rolled == 1) {
                        refresh_worker_path(worker_bin, ota_root, resolved_worker, worker_argv);
                    }

                    child_pid = -1;
                    zero_fps_since_ns = 0ULL;
                    trial_healthy_ticks = 0;

                    if (max_crashes > 0 && (int)blackboxes >= max_crashes) {
                        break;
                    }

                    backoff_ms = next_backoff_ms(backoff_ms);
                    pending_respawn_ns = now_ns + (uint64_t)backoff_ms * 1000000ULL;
                }
            }
        }

        uint32_t rem = 0;
        if (ota.state == IPC_OTA_TRIAL) {
            uint64_t el = (now_ns >= trial_start_ns) ? ((now_ns - trial_start_ns) / 1000000000ULL) : 0ULL;
            rem = (el < trial_window_sec) ? (uint32_t)(trial_window_sec - el) : 0U;
        }
        publish_daemon_control(&shm, &ota, cmd_seq, IPC_CMD_NONE,
                               wdt_fd >= 0 ? 1U : 0U, restarts, blackboxes,
                               trial_window_sec, trial_start_ns, rem);
    }

    stop_worker_gracefully(&child_pid, wdt_fd, grace_ms);

    if (wdt_fd >= 0) {
        const char v = 'V';
        if (write(wdt_fd, &v, 1) < 0) {}
        close(wdt_fd);
    }
    shm_bus_close(&shm);
    close(ep_fd);
    close(sig_fd);
    return 0;
}
