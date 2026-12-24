#define _GNU_SOURCE
#include "blackbox.h"
#include "ota_crypto_net.h"
#include "ota_manager.h"
#include "sha256.h"
#include "shm_bus.h"
#include "sys_health.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void make_shm_name(char* buf, size_t len, const char* tag) {
    snprintf(buf, len, "/rk3576_ut_%ld_%s", (long)getpid(), tag);
}

static void assert_file_exists(const char* path) {
    struct stat st;
    assert(stat(path, &st) == 0);
}

static void assert_file_absent(const char* path) {
    struct stat st;
    assert(stat(path, &st) != 0 && errno == ENOENT);
}

static int count_crash_bundles(const char* dir_path) {
    DIR* d = opendir(dir_path);
    if (!d) return 0;
    int count = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "crash_", 6) == 0) ++count;
    }
    closedir(d);
    return count;
}

/* Test 1: ABI v2.0 round-trip across all 4 lock-free SPMC rings + dumps. */
static void test_four_rings_roundtrip(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t1");
    shm_unlink(name);

    ShmBusHandle rw, ro;
    assert(shm_bus_open_create(&rw, name) == 0);
    assert(shm_bus_open_attach(&ro, name, 1) == 0);
    assert(ro.region->header.abi_version == IPC_SHM_ABI_VERSION);
    assert(ro.region->header.struct_size == sizeof(IpcShmRegion));

    IpcTelemetryPayload tel_in, tel_out;
    memset(&tel_in, 0, sizeof(tel_in));
    tel_in.seq = 123;
    tel_in.timestamp_mono_ns = shm_mono_ns();
    tel_in.heartbeat_mono_ns = tel_in.timestamp_mono_ns;
    tel_in.process_start_mono_ns = tel_in.timestamp_mono_ns;
    tel_in.producer_pid = 4242;
    tel_in.pipeline_ready = 1U;
    tel_in.fps = 30.0f;
    tel_in.stream_fps = 29.5f;
    tel_in.lat_npu.p99_us = 18500;
    tel_in.audio_xrun_count = 2;
    tel_in.av_sync_offset_ms = 12.5f;
    tel_in.audio_udp_jitter_ms = 4.2f;
    tel_in.audio_udp_loss_pct = 0.5f;
    tel_in.rec_queue_depth = 3;
    assert(shm_write_telemetry(&rw, &tel_in) == 0);
    assert(shm_read_telemetry_ro(&ro, &tel_out) == 0);
    assert(tel_out.seq == 123 && tel_out.pipeline_ready == 1U);
    assert(tel_out.lat_npu.p99_us == 18500 && tel_out.audio_xrun_count == 2);
    assert(tel_out.stream_fps == 29.5f && tel_out.av_sync_offset_ms == 12.5f);

    IpcControlPayload ctrl_in, ctrl_out;
    memset(&ctrl_in, 0, sizeof(ctrl_in));
    ctrl_in.command_seq = 7;
    ctrl_in.ota_active_slot = IPC_OTA_SLOT_B;
    ctrl_in.ota_state = IPC_OTA_TRIAL;
    ctrl_in.ota_trial_window_sec = IPC_OTA_TRIAL_WINDOW_SEC;
    ctrl_in.ota_trial_start_mono_ns = shm_mono_ns();
    ctrl_in.ota_trial_remaining_sec = 25;
    strncpy(ctrl_in.ota_version, "2.0.0", IPC_OTA_VERSION_MAX - 1);
    assert(shm_write_control(&rw, &ctrl_in) == 0);
    assert(shm_read_control_ro(&ro, &ctrl_out) == 0);
    assert(ctrl_out.ota_trial_window_sec == 30U && strcmp(ctrl_out.ota_version, "2.0.0") == 0);

    IpcAlarmEvent al_in, al_out;
    memset(&al_in, 0, sizeof(al_in));
    al_in.event_id = 99;
    al_in.trigger_mono_ns = shm_mono_ns();
    al_in.event_type = IPC_ALARM_LOITERING;
    al_in.record_state = IPC_ALARM_REC_COMMITTED;
    al_in.track_id = 5;
    al_in.confidence = 0.88f;
    strncpy(al_in.prerecord_file, "clip_0099.ts", IPC_ALARM_FILE_MAX - 1);
    assert(shm_write_alarm(&rw, &al_in) == 0);
    assert(shm_read_alarm_latest(&ro, &al_out) == 0);
    assert(al_out.event_id == 99 && strcmp(al_out.prerecord_file, "clip_0099.ts") == 0);

    assert(shm_log_append(&rw, IPC_LOG_INFO, "hello lock-free log") == 0);
    char td[] = "/tmp/rk3576_t1_XXXXXX";
    assert(mkdtemp(td) != NULL);
    char log_path[128], al_path[128];
    snprintf(log_path, sizeof(log_path), "%s/logs.txt", td);
    snprintf(al_path, sizeof(al_path), "%s/alarms.txt", td);
    assert(shm_log_dump_last_ns(&ro, 5000000000ULL, log_path) == 1);
    assert(shm_alarm_dump_recent(&ro, al_path) == 1);
    unlink(log_path);
    unlink(al_path);
    rmdir(td);

    shm_bus_close(&ro);
    shm_bus_close(&rw);
    shm_unlink(name);
    printf("[PASS] test_four_rings_roundtrip\n");
}

/* Test 2: Reconnect continues write_seq monotonically without resetting. */
static void test_reconnect_seq_continuation(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t2");
    shm_unlink(name);

    ShmBusHandle h;
    assert(shm_bus_open_create(&h, name) == 0);
    IpcTelemetryPayload p;
    memset(&p, 0, sizeof(p));
    for (uint64_t i = 1; i <= 5; ++i) {
        p.seq = i;
        assert(shm_write_telemetry(&h, &p) == 0);
    }
    assert(ipc_atomic_load_acq_u64(&h.region->telemetry_ring.write_seq) == 5ULL);
    shm_bus_close(&h);

    /* Re-open existing SHM; write_seq must NOT reset to 0. */
    assert(shm_bus_open_create(&h, name) == 0);
    assert(ipc_atomic_load_acq_u64(&h.region->telemetry_ring.write_seq) == 5ULL);
    p.seq = 6;
    assert(shm_write_telemetry(&h, &p) == 0);
    assert(ipc_atomic_load_acq_u64(&h.region->telemetry_ring.write_seq) == 6ULL);
    IpcTelemetryPayload out;
    assert(shm_read_telemetry_ro(&h, &out) == 0 && out.seq == 6ULL);

    shm_bus_close(&h);
    shm_unlink(name);
    printf("[PASS] test_reconnect_seq_continuation\n");
}

/* Test 3: Bounded retries (-EAGAIN), stats counters on RW, no SIGSEGV on RO. */
static void test_bounded_retries_and_ro_safety(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t3");
    shm_unlink(name);

    ShmBusHandle rw, ro;
    assert(shm_bus_open_create(&rw, name) == 0);
    assert(shm_bus_open_attach(&ro, name, 1) == 0);

    IpcTelemetryPayload p, out;
    memset(&p, 0, sizeof(p));
    p.seq = 1;
    assert(shm_write_telemetry(&rw, &p) == 0);

    /* Force slot[0] to odd slot_seq (simulate torn writer). */
    IpcTelemetrySlot* s0 = &rw.region->telemetry_ring.slots[0];
    ipc_atomic_store_rel_u64(&s0->slot_seq, 1ULL);
    assert(shm_read_telemetry_ro(&rw, &out) == -EAGAIN);
    assert(ipc_atomic_load_acq_u64(&rw.region->dirty_read_drop_count) == 1ULL);
    /* RO handle must return -EAGAIN cleanly without attempting to write stats (no SIGSEGV). */
    assert(shm_read_telemetry_ro(&ro, &out) == -EAGAIN);

    /* Force even slot_seq with corrupted CRC32. */
    ipc_atomic_store_rel_u64(&s0->slot_seq, 2ULL);
    s0->crc32 ^= 0x12345678U;
    assert(shm_read_telemetry_ro(&rw, &out) == -EAGAIN);
    assert(ipc_atomic_load_acq_u64(&rw.region->crc_mismatch_count) == SHM_BUS_MAX_RETRIES);
    assert(ipc_atomic_load_acq_u64(&rw.region->dirty_read_drop_count) == 2ULL);
    assert(shm_read_telemetry_ro(&ro, &out) == -EAGAIN);

    shm_bus_close(&ro);
    shm_bus_close(&rw);
    shm_unlink(name);
    printf("[PASS] test_bounded_retries_and_ro_safety\n");
}

/* Test 4: Uncommitted odd next-slot leaves last committed frame intact. */
static void test_half_write_isolation(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t4");
    shm_unlink(name);

    ShmBusHandle rw, ro;
    assert(shm_bus_open_create(&rw, name) == 0);
    assert(shm_bus_open_attach(&ro, name, 1) == 0);

    IpcTelemetryPayload p, out;
    memset(&p, 0, sizeof(p));
    p.seq = 777;
    p.fps = 25.0f;
    assert(shm_write_telemetry(&rw, &p) == 0);

    /* Simulate producer killed mid-write on next slot (write_seq NOT bumped). */
    uint64_t next_seq = ipc_atomic_load_rlx_u64(&rw.region->telemetry_ring.write_seq) + 1ULL;
    uint32_t idx = (uint32_t)((next_seq - 1ULL) & (IPC_TELEMETRY_RING_CAPACITY - 1U));
    IpcTelemetrySlot* nxt = &rw.region->telemetry_ring.slots[idx];
    ipc_atomic_store_rlx_u64(&nxt->slot_seq, (next_seq << 1) - 1ULL);
    ipc_atomic_thread_fence_rel();
    nxt->payload.seq = 999999ULL;
    nxt->crc32 = 0xBAD0BAD0U;

    assert(shm_read_telemetry_ro(&ro, &out) == 0);
    assert(out.seq == 777 && out.fps == 25.0f);

    shm_bus_close(&ro);
    shm_bus_close(&rw);
    shm_unlink(name);
    printf("[PASS] test_half_write_isolation\n");
}

/* Test 5: eventfd passed once via UDS SCM_RIGHTS + notify/drain. */
static void test_eventfd_scm_rights(void) {
    int sp[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);

    int efd_tx = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(efd_tx >= 0);
    assert(shm_bus_send_fd(sp[0], efd_tx) == 0);
    int efd_rx = shm_bus_recv_fd(sp[1]);
    assert(efd_rx >= 0 && efd_rx != efd_tx);

    char name[64];
    make_shm_name(name, sizeof(name), "t5");
    shm_unlink(name);

    ShmBusHandle tx, rx;
    assert(shm_bus_open_create(&tx, name) == 0);
    assert(shm_bus_open_attach(&rx, name, 1) == 0);
    assert(shm_bus_attach_eventfd(&tx, efd_tx, 1) == 0);
    assert(shm_bus_attach_eventfd(&rx, efd_rx, 1) == 0);

    IpcTelemetryPayload p;
    memset(&p, 0, sizeof(p));
    p.seq = 1;
    assert(shm_write_telemetry(&tx, &p) == 0);
    assert(shm_write_telemetry(&tx, &p) == 0);
    assert(shm_bus_drain_eventfd(&rx) == 2ULL);

    shm_bus_close(&rx);
    shm_bus_close(&tx);
    close(sp[0]);
    close(sp[1]);
    shm_unlink(name);
    printf("[PASS] test_eventfd_scm_rights\n");
}

/* Test 6: High-concurrency SPMC seqlock stress (1 writer x 20k frames, 3 readers). */
typedef struct StressCtx {
    ShmBusHandle* rw;
    _Atomic int   done;
    _Atomic uint64_t ok_reads;
    _Atomic uint64_t eagain_reads;
} StressCtx;

static void* stress_reader(void* arg) {
    StressCtx* ctx = (StressCtx*)arg;
    ShmBusHandle ro;
    assert(shm_bus_open_attach(&ro, ctx->rw->name, 1) == 0);
    IpcTelemetryPayload out;
    uint64_t ok = 0, eagain = 0;
    while (!atomic_load_explicit(&ctx->done, memory_order_acquire)) {
        int rc = shm_read_telemetry_ro(&ro, &out);
        if (rc == 0) {
            /* Invariant written by producer: idr_count == seq*3, audio_xrun_count == seq+7 */
            assert(out.idr_count == out.seq * 3ULL);
            assert(out.audio_xrun_count == out.seq + 7ULL);
            assert(out.width == 1920U && out.height == 1080U);
            ++ok;
        } else if (rc == -EAGAIN) {
            ++eagain;
        } else {
            assert(rc == -ENOENT);
        }
    }
    atomic_fetch_add_explicit(&ctx->ok_reads, ok, memory_order_relaxed);
    atomic_fetch_add_explicit(&ctx->eagain_reads, eagain, memory_order_relaxed);
    shm_bus_close(&ro);
    return NULL;
}

static void test_spmc_stress_tsan(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t6");
    shm_unlink(name);

    ShmBusHandle rw;
    assert(shm_bus_open_create(&rw, name) == 0);

    StressCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rw = &rw;
    atomic_store(&ctx.done, 0);

    pthread_t readers[3];
    for (int i = 0; i < 3; ++i) {
        assert(pthread_create(&readers[i], NULL, stress_reader, &ctx) == 0);
    }

    const uint64_t total_frames = 20000ULL;
    IpcTelemetryPayload p;
    for (uint64_t s = 1; s <= total_frames; ++s) {
        memset(&p, 0, sizeof(p));
        p.seq = s;
        p.idr_count = s * 3ULL;
        p.audio_xrun_count = s + 7ULL;
        p.width = 1920U;
        p.height = 1080U;
        p.fps = 25.0f;
        p.pipeline_ready = 1U;
        assert(shm_write_telemetry(&rw, &p) == 0);
    }

    atomic_store_explicit(&ctx.done, 1, memory_order_release);
    for (int i = 0; i < 3; ++i) {
        pthread_join(readers[i], NULL);
    }

    uint64_t ok = atomic_load(&ctx.ok_reads);
    uint64_t ea = atomic_load(&ctx.eagain_reads);
    assert(ok > 0ULL);
    shm_bus_close(&rw);
    shm_unlink(name);
    printf("[PASS] test_spmc_stress_tsan (writer=%lu ok_reads=%lu eagain=%lu)\n",
           (unsigned long)total_frames, (unsigned long)ok, (unsigned long)ea);
}

/* Test 7: OTA 30s default window, dual-copy repair, staged switch & auto-rollback. */
static void test_ota_state_and_rollback(void) {
    assert(OTA_DEFAULT_TRIAL_SEC == 30U);
    char td[] = "/tmp/rk3576_ota_XXXXXX";
    assert(mkdtemp(td) != NULL);

    char slots[128], state[128], inc[128], art[128], state_a[160], cur_link[160], link_target[64];
    snprintf(slots, sizeof(slots), "%s/slots", td);
    snprintf(state, sizeof(state), "%s/state", td);
    snprintf(inc, sizeof(inc), "%s/incidents", td);
    snprintf(art, sizeof(art), "%s/app_v2.bin", td);
    snprintf(state_a, sizeof(state_a), "%s/ota_state.a.bin", state);
    snprintf(cur_link, sizeof(cur_link), "%s/current", slots);

    FILE* fp = fopen(art, "wb");
    assert(fp != NULL);
    fprintf(fp, "fake-rk3576-app-v2");
    fclose(fp);
    char sha[65];
    assert(sha256_file_hex(art, sha) == 0);

    assert(ota_state_init(slots, state, "1.0.0", "0.0.0") == 0);

    /* Corrupt copy A and ensure auto-repair from copy B. */
    FILE* bad = fopen(state_a, "wb");
    assert(bad != NULL);
    fprintf(bad, "corrupt");
    fclose(bad);
    OtaStateRecord rec;
    assert(ota_state_load(state, &rec) == 0);
    assert(rec.trial_window_sec == 30U && rec.active_slot == IPC_OTA_SLOT_A);

    /* Stage + commit atomic symlink switch to slot_b. */
    assert(ota_stage_update(slots, state, "2.0.0-bad", art, sha) == 0);
    OtaStagedRecord staged;
    assert(ota_load_staged(state, &staged) == 0);
    assert(ota_commit_staged(slots, state, &staged, &rec) == 0);
    ssize_t ln = readlink(cur_link, link_target, sizeof(link_target) - 1);
    assert(ln > 0);
    link_target[ln] = '\0';
    assert(strcmp(link_target, "slot_b") == 0);

    /* 3 failures trigger rollback to slot_a + blacklist + incident JSON. */
    OtaKpiSample sample;
    memset(&sample, 0, sizeof(sample));
    sample.seq = 10;
    sample.fps = 0.0f;
    sample.stream_fps = 0.0f;
    sample.av_sync_offset_ms = 5.0f;
    assert(ota_on_trial_failure(slots, state, &rec) == 0);
    assert(ota_on_trial_failure(slots, state, &rec) == 0);
    assert(ota_save_rollback_incident(inc, &rec, "business_hang_fps_zero", &sample, 1) == 0);
    assert(ota_on_trial_failure(slots, state, &rec) == 1);
    assert(rec.active_slot == IPC_OTA_SLOT_A);
    assert(ota_is_blacklisted(&rec, "2.0.0-bad") == 1);
    assert(ota_stage_update(slots, state, "2.0.0-bad", art, sha) == -2);

    ln = readlink(cur_link, link_target, sizeof(link_target) - 1);
    assert(ln > 0);
    link_target[ln] = '\0';
    assert(strcmp(link_target, "slot_a") == 0);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", td);
    assert(system(cmd) == 0);
    printf("[PASS] test_ota_state_and_rollback\n");
}

/* Test 8: Lightweight blackbox captures meta/logs/alarms/dmesg, no prerecord, caps at 5. */
static void test_blackbox_quota_and_contents(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t8");
    shm_unlink(name);
    ShmBusHandle rw;
    assert(shm_bus_open_create(&rw, name) == 0);
    assert(shm_log_append(&rw, IPC_LOG_ERROR, "last error before crash") == 0);

    IpcAlarmEvent al;
    memset(&al, 0, sizeof(al));
    al.event_id = 1;
    al.event_type = IPC_ALARM_ROI_INTRUSION;
    strncpy(al.prerecord_file, "a1.ts", IPC_ALARM_FILE_MAX - 1);
    assert(shm_write_alarm(&rw, &al) == 0);

    char td[] = "/tmp/rk3576_bb_XXXXXX";
    assert(mkdtemp(td) != NULL);

    for (uint64_t i = 1; i <= 7; ++i) {
        BlackboxEventInfo info;
        memset(&info, 0, sizeof(info));
        info.crash_seq = i;
        info.child_pid = 1000 + (pid_t)i;
        info.signal_num = SIGKILL;
        info.killed_for_hang = 1;
        info.ota_active_slot = IPC_OTA_SLOT_A;
        strncpy(info.ota_version, "1.0.0", IPC_OTA_VERSION_MAX - 1);
        assert(blackbox_capture(td, &rw, &info) == 0);
    }
    assert(count_crash_bundles(td) == (int)BLACKBOX_MAX_KEEP);

    /* Inspect latest bundle files. */
    DIR* d = opendir(td);
    assert(d != NULL);
    struct dirent* ent;
    int checked = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "crash_", 6) != 0) continue;
        char p[512];
        snprintf(p, sizeof(p), "%s/%s/meta.txt", td, ent->d_name);
        assert_file_exists(p);
        snprintf(p, sizeof(p), "%s/%s/shm_logs_last5s.txt", td, ent->d_name);
        assert_file_exists(p);
        snprintf(p, sizeof(p), "%s/%s/shm_alarms_recent.txt", td, ent->d_name);
        assert_file_exists(p);
        snprintf(p, sizeof(p), "%s/%s/dmesg_tail.txt", td, ent->d_name);
        assert_file_exists(p);
        snprintf(p, sizeof(p), "%s/%s/prerecord_last5s.ts", td, ent->d_name);
        assert_file_absent(p);
        ++checked;
    }
    closedir(d);
    assert(checked == (int)BLACKBOX_MAX_KEEP);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", td);
    assert(system(cmd) == 0);
    shm_bus_close(&rw);
    shm_unlink(name);
    printf("[PASS] test_blackbox_quota_and_contents\n");
}

/* Test 9: Lock-free read-only log_ring tail read, wrap-around & dirty-slot skip. */
static void test_log_ring_read_recent_and_wrap(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t9");
    shm_unlink(name);

    ShmBusHandle rw, ro;
    assert(shm_bus_open_create(&rw, name) == 0);
    assert(shm_bus_open_attach(&ro, name, 1) == 0);

    IpcLogPayload buf[IPC_LOG_RING_CAPACITY];
    IpcLogPayload single;

    /* 1. Empty log_ring */
    assert(shm_read_logs_recent(&ro, buf, 10) == 0U);
    assert(shm_read_log_at(&ro, 0ULL, &single) == -ENOENT);

    /* 2. Partial fill across all 5 log levels */
    const uint32_t lvls[5] = {
        IPC_LOG_DEBUG, IPC_LOG_INFO, IPC_LOG_WARN, IPC_LOG_ERROR, IPC_LOG_FATAL
    };
    const char* msgs[5] = {
        "dbg-1", "inf-2", "wrn-3", "err-4", "ftl-5"
    };
    for (int i = 0; i < 5; ++i) {
        assert(shm_log_append(&rw, lvls[i], msgs[i]) == 0);
    }

    assert(shm_read_logs_recent(&ro, buf, 3) == 3U);
    assert(buf[0].seq == 3U && buf[0].level == IPC_LOG_WARN && strcmp(buf[0].msg, "wrn-3") == 0);
    assert(buf[1].seq == 4U && buf[1].level == IPC_LOG_ERROR && strcmp(buf[1].msg, "err-4") == 0);
    assert(buf[2].seq == 5U && buf[2].level == IPC_LOG_FATAL && strcmp(buf[2].msg, "ftl-5") == 0);

    assert(shm_read_logs_recent(&ro, buf, 10) == 5U);
    for (size_t i = 0; i < 5; ++i) {
        assert(buf[i].seq == (uint32_t)(i + 1U));
        assert(buf[i].level == lvls[i]);
        assert(strcmp(buf[i].msg, msgs[i]) == 0);
    }

    /* 3. Ring wrap-around: total 5 + 532 = 537 entries (cap = 512) */
    char msg[64];
    const uint32_t target_total = IPC_LOG_RING_CAPACITY + 25U;
    for (uint32_t seq = 6U; seq <= target_total; ++seq) {
        snprintf(msg, sizeof(msg), "wrap-msg-%u", seq);
        assert(shm_log_append(&rw, IPC_LOG_INFO, msg) == 0);
    }

    assert(shm_read_logs_recent(&ro, buf, 5) == 5U);
    for (size_t i = 0; i < 5; ++i) {
        uint32_t expect_seq = target_total - 4U + (uint32_t)i;
        snprintf(msg, sizeof(msg), "wrap-msg-%u", expect_seq);
        assert(buf[i].seq == expect_seq && strcmp(buf[i].msg, msg) == 0);
    }

    assert(shm_read_logs_recent(&ro, buf, IPC_LOG_RING_CAPACITY) == (size_t)IPC_LOG_RING_CAPACITY);
    assert(buf[0].seq == 26U && strcmp(buf[0].msg, "wrap-msg-26") == 0);
    assert(buf[IPC_LOG_RING_CAPACITY - 1U].seq == target_total);
    for (size_t i = 1; i < IPC_LOG_RING_CAPACITY; ++i) {
        assert(buf[i].seq == buf[i - 1U].seq + 1U);
    }

    /* 4. Torn odd slot & CRC-corrupted slot skipped safely via PROT_READ handle */
    uint64_t seq_odd = target_total - 2U; /* 535 */
    uint64_t seq_crc = target_total - 1U; /* 536 */
    IpcLogEntry* e_odd = &rw.region->log_ring.entries[(seq_odd - 1ULL) & (IPC_LOG_RING_CAPACITY - 1U)];
    IpcLogEntry* e_crc = &rw.region->log_ring.entries[(seq_crc - 1ULL) & (IPC_LOG_RING_CAPACITY - 1U)];
    ipc_atomic_store_rel_u64(&e_odd->slot_seq, (seq_odd << 1) - 1ULL);
    e_crc->crc32 ^= 0x5A5A5A5AU;

    assert(shm_read_logs_recent(&ro, buf, 5) == 3U);
    assert(buf[0].seq == 533U);
    assert(buf[1].seq == 534U);
    assert(buf[2].seq == 537U);

    shm_bus_close(&ro);
    shm_bus_close(&rw);
    shm_unlink(name);
    printf("[PASS] test_log_ring_read_recent_and_wrap\n");
}

/* Test 10: Blackbox falls back to recent log_ring tail when entries are older than 5s. */
static void test_blackbox_stale_log_fallback(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t10");
    shm_unlink(name);

    ShmBusHandle rw;
    assert(shm_bus_open_create(&rw, name) == 0);
    assert(shm_log_append(&rw, IPC_LOG_WARN, "pre-hang log entry") == 0);

    /* Backdate entry[0] by 12s and refresh CRC32 so 5s time window returns 0 lines. */
    IpcLogEntry* e0 = &rw.region->log_ring.entries[0];
    if (e0->payload.timestamp_mono_ns >= 12000000000ULL) {
        e0->payload.timestamp_mono_ns -= 12000000000ULL;
    } else {
        e0->payload.timestamp_mono_ns = 0ULL;
    }
    e0->crc32 = ipc_log_payload_crc(&e0->payload);

    char td[] = "/tmp/rk3576_bb_fb_XXXXXX";
    assert(mkdtemp(td) != NULL);

    char probe_path[256];
    snprintf(probe_path, sizeof(probe_path), "%s/probe.txt", td);
    assert(shm_log_dump_last_ns(&rw, 5000000000ULL, probe_path) == 0U);
    unlink(probe_path);

    BlackboxEventInfo info;
    memset(&info, 0, sizeof(info));
    info.crash_seq = 1;
    info.child_pid = 2001;
    info.signal_num = SIGKILL;
    info.killed_for_hang = 1;
    info.ota_active_slot = IPC_OTA_SLOT_A;
    info.vm_rss_kb = 4096;
    info.open_fds = 12;
    strncpy(info.ota_version, "1.0.0", IPC_OTA_VERSION_MAX - 1);
    assert(blackbox_capture(td, &rw, &info) == 0);

    DIR* d = opendir(td);
    assert(d != NULL);
    struct dirent* ent;
    int found = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "crash_", 6) != 0) continue;
        char logs_path[512];
        snprintf(logs_path, sizeof(logs_path), "%s/%s/shm_logs_last5s.txt", td, ent->d_name);
        FILE* fp = fopen(logs_path, "r");
        assert(fp != NULL);
        char buf[1024];
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
        buf[n] = '\0';
        assert(n > 0U);
        assert(strstr(buf, "fallback: no logs within last 5s") != NULL);
        assert(strstr(buf, "pre-hang log entry") != NULL);
        found = 1;
    }
    closedir(d);
    assert(found == 1);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", td);
    assert(system(cmd) == 0);
    shm_bus_close(&rw);
    shm_unlink(name);
    printf("[PASS] test_blackbox_stale_log_fallback\n");
}

/* Helper to write a mock thermal_zoneN/{type,temp} under root. */
static void write_mock_zone(const char* root, const char* zone, const char* type_str, const char* temp_str) {
    char zdir[256], p[320];
    snprintf(zdir, sizeof(zdir), "%s/%s", root, zone);
    assert(mkdir(zdir, 0755) == 0);
    snprintf(p, sizeof(p), "%s/type", zdir);
    FILE* f = fopen(p, "w");
    assert(f != NULL);
    fprintf(f, "%s\n", type_str);
    fclose(f);
    snprintf(p, sizeof(p), "%s/temp", zdir);
    f = fopen(p, "w");
    assert(f != NULL);
    fprintf(f, "%s\n", temp_str);
    fclose(f);
}

/* Test 11: Dynamic thermal matching by type (soc-thermal/npu-thermal), missing & invalid guard. */
static void test_thermal_dynamic_type_matching(void) {
    char td[] = "/tmp/rk3576_th_XXXXXX";
    assert(mkdtemp(td) != NULL);

    /* Non-zero indices to prove matching is by `type`, never hardcoded thermal_zone0. */
    write_mock_zone(td, "thermal_zone0", "gpu-thermal", "45000");
    write_mock_zone(td, "thermal_zone3", "soc-thermal", "42500");
    write_mock_zone(td, "thermal_zone7", "npu-thermal", "48250");

    ThermalMonitor mon;
    assert(thermal_monitor_init(&mon, td) == 2);
    assert(mon.scanned_zones == 3U);
    assert(mon.soc_matched == 1 && strcmp(mon.soc_zone, "thermal_zone3") == 0);
    assert(mon.npu_matched == 1 && strcmp(mon.npu_zone, "thermal_zone7") == 0);

    ThermalReading tr;
    thermal_monitor_read(&mon, &tr);
    assert(tr.soc_valid == 1 && tr.soc_temp_c > 42.4f && tr.soc_temp_c < 42.6f);
    assert(tr.npu_valid == 1 && tr.npu_temp_c > 48.2f && tr.npu_temp_c < 48.3f);

    /* Out-of-range temperature must be rejected (valid == 0, never silently trusted). */
    char npu_temp[320];
    snprintf(npu_temp, sizeof(npu_temp), "%s/thermal_zone7/temp", td);
    FILE* f = fopen(npu_temp, "w");
    assert(f != NULL);
    fprintf(f, "999999\n");
    fclose(f);
    thermal_monitor_read(&mon, &tr);
    assert(tr.soc_valid == 1);
    assert(tr.npu_valid == 0);

    /* Missing npu-thermal directory must report partial match (1/2) and npu_valid == 0. */
    char td2[] = "/tmp/rk3576_th2_XXXXXX";
    assert(mkdtemp(td2) != NULL);
    write_mock_zone(td2, "thermal_zone1", "soc-thermal", "39100");
    ThermalMonitor mon2;
    assert(thermal_monitor_init(&mon2, td2) == 1);
    assert(mon2.soc_matched == 1 && mon2.npu_matched == 0);
    thermal_monitor_read(&mon2, &tr);
    assert(tr.soc_valid == 1 && tr.npu_valid == 0);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s %s", td, td2);
    assert(system(cmd) == 0);
    printf("[PASS] test_thermal_dynamic_type_matching\n");
}

/* Test 12: Watchdog dry-run feed cadence, hang pause (skip feeds), resume & safe close. */
static void test_wdt_dry_run_pause_resume(void) {
    WdtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.dev_path = "/dev/nonexistent_wdt";
    cfg.requested_mode = WDT_MODE_DRY_RUN;
    cfg.timeout_sec = 15U;
    cfg.feed_interval_ms = 1000U;

    WdtController wdt;
    uint64_t t = 1000000000ULL;
    assert(wdt_init(&wdt, &cfg, t) == 0);
    assert(wdt.mode == WDT_MODE_DRY_RUN);
    assert(wdt.actual_timeout_sec == 15U);

    /* First feed succeeds; feed 500ms later skipped; feed 1000ms later succeeds. */
    assert(wdt_feed(&wdt, t + 100000000ULL, 0) == 1);
    assert(wdt.feed_count == 1ULL);
    assert(wdt_feed(&wdt, t + 600000000ULL, 0) == 0);
    assert(wdt.feed_count == 1ULL);
    assert(wdt_feed(&wdt, t + 1100000000ULL, 0) == 1);
    assert(wdt.feed_count == 2ULL);

    /* Pause during business hang: feeds must be skipped and counted. */
    wdt_pause(&wdt, "unit_test_hang", t + 1200000000ULL);
    assert(wdt.paused == 1);
    assert(wdt_feed(&wdt, t + 2500000000ULL, 0) == 0);
    assert(wdt_feed(&wdt, t + 3500000000ULL, 1) == 0);
    assert(wdt.feed_count == 2ULL);
    assert(wdt.paused_skip_count == 2ULL);

    /* Resume after recovery: immediately performs a keepalive feed. */
    assert(wdt_resume(&wdt, "unit_test_recovered", t + 3600000000ULL) == 1);
    assert(wdt.paused == 0);
    assert(wdt.feed_count == 3ULL);

    wdt_close_safe(&wdt);
    assert(wdt.mode == WDT_MODE_DISABLED);
    printf("[PASS] test_wdt_dry_run_pause_resume\n");
}

/* Test 13: Hardware WDT refuses silent downgrade on open error unless allow_fallback=1. */
static void test_wdt_no_silent_downgrade(void) {
    WdtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.dev_path = "/dev/rk3576_definitely_missing_wdt";
    cfg.requested_mode = WDT_MODE_HARDWARE;
    cfg.allow_fallback = 0;
    cfg.timeout_sec = 15U;
    cfg.feed_interval_ms = 1000U;

    WdtController wdt;
    assert(wdt_init(&wdt, &cfg, shm_mono_ns()) == -ENOENT);
    assert(wdt.mode == WDT_MODE_DISABLED);

    cfg.allow_fallback = 1;
    assert(wdt_init(&wdt, &cfg, shm_mono_ns()) == 0);
    assert(wdt.mode == WDT_MODE_DRY_RUN);
    wdt_close_safe(&wdt);
    printf("[PASS] test_wdt_no_silent_downgrade\n");
}

/* Test 14: Blackbox meta.txt records dual thermal zones, NPU P99, rec queue, and WDT state. */
static void test_blackbox_thermal_and_wdt_fields(void) {
    char name[64];
    make_shm_name(name, sizeof(name), "t14");
    shm_unlink(name);

    ShmBusHandle rw;
    assert(shm_bus_open_create(&rw, name) == 0);
    assert(shm_log_append(&rw, IPC_LOG_ERROR, "hang detected on test worker") == 0);

    char td[] = "/tmp/rk3576_bb14_XXXXXX";
    assert(mkdtemp(td) != NULL);

    BlackboxEventInfo info;
    memset(&info, 0, sizeof(info));
    info.crash_seq = 1;
    info.child_pid = 3001;
    info.signal_num = SIGKILL;
    info.killed_for_hang = 1;
    info.ota_active_slot = IPC_OTA_SLOT_A;
    strncpy(info.ota_version, "1.0.0", IPC_OTA_VERSION_MAX - 1);
    info.vm_rss_kb = 12345;
    info.open_fds = 48;
    info.soc_temp_c = 41.6f;
    info.npu_temp_c = 42.1f;
    info.soc_temp_valid = 1;
    info.npu_temp_valid = 1;
    info.last_fps = 0.0f;
    info.npu_p99_us = 38500U;
    info.rec_queue_depth = 7U;
    info.wdt_feed_count = 42ULL;
    info.wdt_paused = 1;
    snprintf(info.wdt_mode, sizeof(info.wdt_mode), "HARDWARE");
    assert(blackbox_capture(td, &rw, &info) == 0);

    DIR* d = opendir(td);
    assert(d != NULL);
    struct dirent* ent;
    int found = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "crash_", 6) != 0) continue;
        char meta_path[512];
        snprintf(meta_path, sizeof(meta_path), "%s/%s/meta.txt", td, ent->d_name);
        FILE* fp = fopen(meta_path, "r");
        assert(fp != NULL);
        char buf[2048];
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
        buf[n] = '\0';
        assert(strstr(buf, "soc_temp_c=41.6 (valid=1)") != NULL);
        assert(strstr(buf, "npu_temp_c=42.1 (valid=1)") != NULL);
        assert(strstr(buf, "npu_p99_us=38500") != NULL);
        assert(strstr(buf, "rec_queue_depth=7") != NULL);
        assert(strstr(buf, "wdt_mode=HARDWARE") != NULL);
        assert(strstr(buf, "wdt_paused=1") != NULL);
        found = 1;
    }
    closedir(d);
    assert(found == 1);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", td);
    assert(system(cmd) == 0);
    shm_bus_close(&rw);
    shm_unlink(name);
    printf("[PASS] test_blackbox_thermal_and_wdt_fields\n");
}

/* Test 15: Ed25519 signature verification & strict tamper/fake-sig discard. */
static void test_ed25519_verify_and_tamper_reject(void) {
    char td[] = "/tmp/rk3576_ed25519_XXXXXX";
    assert(mkdtemp(td) != NULL);

    char priv[256], pub[256], priv2[256], pub2[256], art[256], sig[256], bad_art[256], bad_sig[256];
    snprintf(priv, sizeof(priv), "%s/ed_priv.pem", td);
    snprintf(pub, sizeof(pub), "%s/ed_pub.pem", td);
    snprintf(priv2, sizeof(priv2), "%s/ed_priv2.pem", td);
    snprintf(pub2, sizeof(pub2), "%s/ed_pub2.pem", td);
    snprintf(art, sizeof(art), "%s/firmware.bin", td);
    snprintf(sig, sizeof(sig), "%s/firmware.sig", td);
    snprintf(bad_art, sizeof(bad_art), "%s/firmware_tampered.bin", td);
    snprintf(bad_sig, sizeof(bad_sig), "%s/firmware_bad.sig", td);

    FILE* fp = fopen(art, "wb");
    assert(fp != NULL);
    fprintf(fp, "RK3576-OTA-PAYLOAD-V2-AUTHENTIC-BINARY-CONTENT-1234567890");
    fclose(fp);

    char sha[65];
    assert(sha256_file_hex(art, sha) == 0);

    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "openssl genpkey -algorithm ED25519 -out %s 2>/dev/null && "
             "openssl pkey -in %s -pubout -out %s 2>/dev/null && "
             "openssl genpkey -algorithm ED25519 -out %s 2>/dev/null && "
             "openssl pkey -in %s -pubout -out %s 2>/dev/null && "
             "openssl pkeyutl -sign -inkey %s -rawin -in %s -out %s 2>/dev/null",
             priv, priv, pub, priv2, priv2, pub2, priv, art, sig);
    assert(system(cmd) == 0);

#ifdef HAVE_OPENSSL
    /* 1. Valid SHA-256 + Ed25519 passes and preserves file. */
    assert(ota_verify_artifact_strict(art, sha, pub, sig, 1) == 0);
    assert_file_exists(art);

    /* 2. Wrong public key fails and discards file. */
    snprintf(cmd, sizeof(cmd), "cp %s %s", art, bad_art);
    assert(system(cmd) == 0);
    assert(ota_verify_artifact_strict(bad_art, sha, pub2, sig, 1) < 0);
    assert_file_absent(bad_art);

    /* 3. Tampered 1 byte fails and discards file. */
    snprintf(cmd, sizeof(cmd), "cp %s %s", art, bad_art);
    assert(system(cmd) == 0);
    FILE* tf = fopen(bad_art, "r+b");
    assert(tf != NULL);
    fputc('X', tf);
    fclose(tf);
    assert(ota_verify_artifact_strict(bad_art, NULL, pub, sig, 1) < 0);
    assert_file_absent(bad_art);

    /* 4. Corrupted signature fails and discards file. */
    snprintf(cmd, sizeof(cmd), "cp %s %s && cp %s %s", art, bad_art, sig, bad_sig);
    assert(system(cmd) == 0);
    FILE* sf = fopen(bad_sig, "r+b");
    assert(sf != NULL);
    int b0 = fgetc(sf);
    rewind(sf);
    fputc(b0 ^ 0xFF, sf);
    fclose(sf);
    assert(ota_verify_artifact_strict(bad_art, sha, pub, bad_sig, 1) < 0);
    assert_file_absent(bad_art);
#else
    assert(ota_verify_ed25519_file(art, pub, sig) == -ENOTSUP);
#endif

    snprintf(cmd, sizeof(cmd), "rm -rf %s", td);
    assert(system(cmd) == 0);
    printf("[PASS] test_ed25519_verify_and_tamper_reject\n");
}

/* Test 16: bsdiff/bspatch delta synthesis + Ed25519 verified atomic stage. */
static void test_bspatch_delta_and_verified_stage(void) {
    char td[] = "/tmp/rk3576_bspatch_XXXXXX";
    assert(mkdtemp(td) != NULL);

    char slots[256], state[256], old_app[320], v2_bin[256], patch[256], priv[256], pub[256], sig[256];
    snprintf(slots, sizeof(slots), "%s/slots", td);
    snprintf(state, sizeof(state), "%s/state", td);
    snprintf(old_app, sizeof(old_app), "%s/slot_a/app", slots);
    snprintf(v2_bin, sizeof(v2_bin), "%s/app_v2.bin", td);
    snprintf(patch, sizeof(patch), "%s/v1_to_v2.patch", td);
    snprintf(priv, sizeof(priv), "%s/ed_priv.pem", td);
    snprintf(pub, sizeof(pub), "%s/ed_pub.pem", td);
    snprintf(sig, sizeof(sig), "%s/app_v2.sig", td);

    assert(ota_state_init(slots, state, "1.0.0", "0.0.0") == 0);

    FILE* f1 = fopen(old_app, "wb");
    assert(f1 != NULL);
    for (int i = 0; i < 4096; ++i) fprintf(f1, "V1_LINE_%04d_RK3576_EDGE_VISION\n", i);
    fclose(f1);
    chmod(old_app, 0755);

    FILE* f2 = fopen(v2_bin, "wb");
    assert(f2 != NULL);
    for (int i = 0; i < 4096; ++i) {
        fprintf(f2, "%s_%04d_RK3576_EDGE_VISION\n", (i % 10 == 0) ? "V2_PATCHED" : "V1_LINE", i);
    }
    fclose(f2);

    char sha_v2[65];
    assert(sha256_file_hex(v2_bin, sha_v2) == 0);

    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "bsdiff %s %s %s && "
             "openssl genpkey -algorithm ED25519 -out %s 2>/dev/null && "
             "openssl pkey -in %s -pubout -out %s 2>/dev/null && "
             "openssl pkeyutl -sign -inkey %s -rawin -in %s -out %s 2>/dev/null",
             old_app, v2_bin, patch, priv, priv, pub, priv, v2_bin, sig);
    assert(system(cmd) == 0);

#ifdef HAVE_OPENSSL
    /* Valid delta patch + Ed25519 stages cleanly into slot_b. */
    assert(ota_stage_verified_update(slots, state, "2.0.0", NULL, patch, sha_v2, pub, sig) == 0);

    char slot_b_app[320], actual_sha[65];
    snprintf(slot_b_app, sizeof(slot_b_app), "%s/slot_b/app", slots);
    assert(sha256_file_hex(slot_b_app, actual_sha) == 0);
    assert(strcmp(actual_sha, sha_v2) == 0);

    OtaStagedRecord staged;
    assert(ota_load_staged(state, &staged) == 0);
    assert(staged.target_slot == IPC_OTA_SLOT_B && strcmp(staged.new_version, "2.0.0") == 0);

    /* Tampered SHA must reject before staging. */
    assert(ota_stage_verified_update(slots, state, "2.0.1", NULL, patch,
                                     "0000000000000000000000000000000000000000000000000000000000000000",
                                     pub, sig) < 0);
#endif

    snprintf(cmd, sizeof(cmd), "rm -rf %s", td);
    assert(system(cmd) == 0);
    printf("[PASS] test_bspatch_delta_and_verified_stage\n");
}

/* Test 17: libcurl HTTPS + HTTP Range (206) resume verification with TLS CA cert. */
static void test_libcurl_https_range_resume(void) {
#ifdef HAVE_CURL
    char td[] = "/tmp/rk3576_https_XXXXXX";
    assert(mkdtemp(td) != NULL);

    char payload[256], cert[256], key[256], srv_py[256], port_file[256], dst[256], part[280];
    snprintf(payload, sizeof(payload), "%s/pkg.bin", td);
    snprintf(cert, sizeof(cert), "%s/cert.pem", td);
    snprintf(key, sizeof(key), "%s/key.pem", td);
    snprintf(srv_py, sizeof(srv_py), "%s/https_range_srv.py", td);
    snprintf(port_file, sizeof(port_file), "%s/port.txt", td);
    snprintf(dst, sizeof(dst), "%s/downloaded.bin", td);
    snprintf(part, sizeof(part), "%s.part", dst);

    /* Create 256 KB deterministic payload. */
    FILE* pf = fopen(payload, "wb");
    assert(pf != NULL);
    for (int i = 0; i < 262144; ++i) fputc((i * 31 + 7) & 0xFF, pf);
    fclose(pf);

    char expected_sha[65];
    assert(sha256_file_hex(payload, expected_sha) == 0);

    /* Pre-populate first 100 KB into .part to simulate interrupted download. */
    FILE* in = fopen(payload, "rb");
    FILE* out = fopen(part, "wb");
    assert(in && out);
    uint8_t buf[4096];
    size_t rem = 102400;
    while (rem > 0) {
        size_t chunk = rem < sizeof(buf) ? rem : sizeof(buf);
        assert(fread(buf, 1, chunk, in) == chunk);
        assert(fwrite(buf, 1, chunk, out) == chunk);
        rem -= chunk;
    }
    fclose(in);
    fclose(out);

    /* Generate self-signed TLS cert with SAN=IP:127.0.0.1,DNS:localhost. */
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "openssl req -x509 -newkey rsa:2048 -keyout %s -out %s -days 1 -nodes "
             "-subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1' 2>/dev/null",
             key, cert);
    assert(system(cmd) == 0);

    FILE* py = fopen(srv_py, "w");
    assert(py != NULL);
    fprintf(py,
            "import http.server, ssl, os, sys\n"
            "data = open(sys.argv[1], 'rb').read()\n"
            "class H(http.server.BaseHTTPRequestHandler):\n"
            "    def log_message(self, *a): pass\n"
            "    def do_GET(self):\n"
            "        rng = self.headers.get('Range')\n"
            "        if rng and rng.startswith('bytes='):\n"
            "            s = int(rng.split('=')[1].split('-')[0])\n"
            "            body = data[s:]\n"
            "            self.send_response(206)\n"
            "            self.send_header('Content-Range', f'bytes {s}-{len(data)-1}/{len(data)}')\n"
            "            self.send_header('Content-Length', str(len(body)))\n"
            "            self.end_headers()\n"
            "            self.wfile.write(body)\n"
            "        else:\n"
            "            self.send_response(200)\n"
            "            self.send_header('Content-Length', str(len(data)))\n"
            "            self.end_headers()\n"
            "            self.wfile.write(data)\n"
            "srv = http.server.HTTPServer(('127.0.0.1', 0), H)\n"
            "ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)\n"
            "ctx.load_cert_chain(sys.argv[2], sys.argv[3])\n"
            "srv.socket = ctx.wrap_socket(srv.socket, server_side=True)\n"
            "open(sys.argv[4], 'w').write(str(srv.server_address[1]))\n"
            "srv.handle_request()\n");
    fclose(py);

    pid_t spid = fork();
    assert(spid >= 0);
    if (spid == 0) {
        execlp("python3", "python3", srv_py, payload, cert, key, port_file, NULL);
        _exit(127);
    }

    int port = 0;
    for (int i = 0; i < 50; ++i) {
        FILE* pfp = fopen(port_file, "r");
        if (pfp) {
            if (fscanf(pfp, "%d", &port) == 1 && port > 0) {
                fclose(pfp);
                break;
            }
            fclose(pfp);
        }
        usleep(50000);
    }
    assert(port > 0);

    char url[256];
    snprintf(url, sizeof(url), "https://127.0.0.1:%d/pkg.bin", port);
    OtaDownloadOptions opts;
    memset(&opts, 0, sizeof(opts));
    opts.url = url;
    opts.dst_path = dst;
    opts.ca_cert_path = cert;
    opts.max_retries = 2;

    OtaDownloadStats st;
    assert(ota_download_resume(&opts, &st) == 0);
    assert(st.http_code == 206L);
    assert(st.used_range_resume == 1);
    assert(st.resumed_from_bytes == 102400ULL);
    assert(st.total_bytes == 262144ULL);

    char actual_sha[65];
    assert(sha256_file_hex(dst, actual_sha) == 0);
    assert(strcmp(actual_sha, expected_sha) == 0);

    int wst = 0;
    waitpid(spid, &wst, 0);
    snprintf(cmd, sizeof(cmd), "rm -rf %s", td);
    assert(system(cmd) == 0);
    printf("[PASS] test_libcurl_https_range_resume (HTTP 206 resumed=%lu/%luB)\n",
           (unsigned long)st.resumed_from_bytes, (unsigned long)st.total_bytes);
#else
    OtaDownloadOptions opts;
    memset(&opts, 0, sizeof(opts));
    opts.url = "https://127.0.0.1/pkg.bin";
    opts.dst_path = "/tmp/unused.bin";
    assert(ota_download_resume(&opts, NULL) == -ENOTSUP);
    printf("[PASS] test_libcurl_https_range_resume (ENOTSUP without curl)\n");
#endif
}

/* Test 18: 30s OTA trial timeout triggers immediate atomic rollback + blacklist. */
static void test_ota_trial_timeout_rollback(void) {
    char td[] = "/tmp/rk3576_to_XXXXXX";
    assert(mkdtemp(td) != NULL);

    char slots[256], state[256], art[256], cur_link[300], target[64];
    snprintf(slots, sizeof(slots), "%s/slots", td);
    snprintf(state, sizeof(state), "%s/state", td);
    snprintf(art, sizeof(art), "%s/app_bad.bin", td);
    snprintf(cur_link, sizeof(cur_link), "%s/current", slots);

    FILE* fp = fopen(art, "wb");
    assert(fp != NULL);
    fprintf(fp, "bad-v3-payload");
    fclose(fp);

    assert(ota_state_init(slots, state, "1.0.0", "0.0.0") == 0);
    assert(ota_stage_update(slots, state, "3.0.0-timeout", art, NULL) == 0);
    OtaStagedRecord staged;
    OtaStateRecord rec;
    assert(ota_load_staged(state, &staged) == 0);
    assert(ota_state_load(state, &rec) == 0);
    assert(ota_commit_staged(slots, state, &staged, &rec) == 0);
    assert(rec.active_slot == IPC_OTA_SLOT_B && rec.state == IPC_OTA_TRIAL);

    /* Simulate 30s trial window expiring without passing health check. */
    assert(ota_on_trial_timeout(slots, state, &rec) == 1);
    assert(rec.active_slot == IPC_OTA_SLOT_A && rec.state == IPC_OTA_COMMITTED);
    assert(ota_is_blacklisted(&rec, "3.0.0-timeout") == 1);

    ssize_t ln = readlink(cur_link, target, sizeof(target) - 1);
    assert(ln > 0);
    target[ln] = '\0';
    assert(strcmp(target, "slot_a") == 0);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", td);
    assert(system(cmd) == 0);
    printf("[PASS] test_ota_trial_timeout_rollback\n");
}

int main(void) {
    test_four_rings_roundtrip();
    test_reconnect_seq_continuation();
    test_bounded_retries_and_ro_safety();
    test_half_write_isolation();
    test_eventfd_scm_rights();
    test_spmc_stress_tsan();
    test_ota_state_and_rollback();
    test_blackbox_quota_and_contents();
    test_log_ring_read_recent_and_wrap();
    test_blackbox_stale_log_fallback();
    test_thermal_dynamic_type_matching();
    test_wdt_dry_run_pause_resume();
    test_wdt_no_silent_downgrade();
    test_blackbox_thermal_and_wdt_fields();
    test_ed25519_verify_and_tamper_reject();
    test_bspatch_delta_and_verified_stage();
    test_libcurl_https_range_resume();
    test_ota_trial_timeout_rollback();
    printf("[ALL PASS] 18/18 tests succeeded\n");
    return 0;
}
