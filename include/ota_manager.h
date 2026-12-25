#ifndef RK3576_OTA_MANAGER_H_
#define RK3576_OTA_MANAGER_H_

#include "ipc_schema.h"

#include <stddef.h>
#include <stdint.h>

#define OTA_STATE_MAGIC            0x4F544131U /* "OTA1" */
#define OTA_STAGED_MAGIC           0x4F545331U /* "OTS1" */
#define OTA_MAX_BLACKLIST          8U
#define OTA_DEFAULT_MAX_FAILS      3U
#define OTA_DEFAULT_TRIAL_SEC      IPC_OTA_TRIAL_WINDOW_SEC /* 30U */
#define OTA_DEFAULT_INCIDENTS_DIR  "/var/lib/edge/incidents"
#define OTA_KPI_RING_CAPACITY      50U /* 50 * 200ms = last 10 seconds */

typedef struct OtaStateRecord {
    uint32_t magic;
    uint32_t version;
    uint64_t generation;
    uint32_t active_slot;         /* IPC_OTA_SLOT_A or IPC_OTA_SLOT_B */
    uint32_t prev_slot;
    uint32_t state;               /* enum IpcOtaState */
    uint32_t trial_failures;
    uint32_t max_trial_failures;  /* default 3 */
    uint32_t trial_window_sec;    /* default 60 */
    char     slot_version[2][IPC_OTA_VERSION_MAX];
    uint32_t blacklist_count;
    char     blacklisted[OTA_MAX_BLACKLIST][IPC_OTA_VERSION_MAX];
    uint32_t crc32;
} OtaStateRecord;

typedef struct OtaStagedRecord {
    uint32_t magic;
    uint32_t target_slot;
    char     new_version[IPC_OTA_VERSION_MAX];
    uint64_t staged_mono_ns;
    uint32_t crc32;
} OtaStagedRecord;

typedef struct OtaKpiSample {
    uint64_t timestamp_mono_ns;
    uint64_t seq;
    float    fps;
    float    stream_fps;
    uint32_t bitrate_kbps;
    uint32_t e2e_p99_us;
    uint64_t npu_infer_err_count;
    uint64_t audio_xrun_count;
    float    av_sync_offset_ms;
    uint32_t vm_rss_kb;
    uint32_t open_fds;
    float    soc_temp_c;
    uint32_t fsm_state;
    uint64_t dirty_read_drop_count;
    uint64_t crc_mismatch_count;
} OtaKpiSample;

int ota_mkdir_p(const char* path);
int ota_fsync_dir(const char* dir_path);

/* Atomic symlink switch: temp symlink -> POSIX rename() -> parent dir fsync(). */
int ota_switch_symlink_atomic(const char* ota_root, const char* target_slot_name);

/* Dual-copy CRC32 state persistence (ota_state.a.bin & ota_state.b.bin). */
int ota_state_init(const char* ota_root, const char* state_dir,
                   const char* slot_a_ver, const char* slot_b_ver);
int ota_state_load(const char* state_dir, OtaStateRecord* out);
int ota_state_save(const char* state_dir, OtaStateRecord* rec);

int ota_is_blacklisted(const OtaStateRecord* rec, const char* version);
int ota_apply_update(const char* ota_root, const char* state_dir,
                     const char* new_version, const char* src_artifact,
                     const char* expected_sha256_hex);

/* Staged update for zero-EBUSY daemon switch:
 * copy into inactive slot now; daemon stops worker (SIGTERM 3s -> SIGKILL -> waitpid),
 * then commits staged marker + atomic rename() + spawns new slot. */
int ota_stage_update(const char* ota_root, const char* state_dir,
                     const char* new_version, const char* src_artifact,
                     const char* expected_sha256_hex);
int ota_load_staged(const char* state_dir, OtaStagedRecord* out);
int ota_commit_staged(const char* ota_root, const char* state_dir,
                      const OtaStagedRecord* staged, OtaStateRecord* rec);

/* Persist failed version + last 10s KPI degradation snapshot OUTSIDE A/B slots. */
int ota_save_rollback_incident(const char* incidents_dir, const OtaStateRecord* ota,
                               const char* reason, const OtaKpiSample* samples,
                               size_t sample_count);

/* Returns 1 if rollback was triggered, 0 if trial still pending, <0 on error. */
int ota_on_trial_failure(const char* ota_root, const char* state_dir, OtaStateRecord* rec);
/* Force immediate rollback + blacklist when the 30s trial window expires without passing health check. */
int ota_on_trial_timeout(const char* ota_root, const char* state_dir, OtaStateRecord* rec);
int ota_on_trial_pass(const char* state_dir, OtaStateRecord* rec);

#endif /* RK3576_OTA_MANAGER_H_ */
