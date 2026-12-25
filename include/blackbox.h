#ifndef RK3576_BLACKBOX_H_
#define RK3576_BLACKBOX_H_

#include "shm_bus.h"

#include <stdint.h>
#include <sys/types.h>

#define BLACKBOX_MAX_KEEP         5U
#define BLACKBOX_MAX_TOTAL_BYTES  (8U * 1024U * 1024U) /* 8 MB hard disk quota */

typedef struct BlackboxEventInfo {
    uint64_t crash_seq;
    pid_t    child_pid;
    int      signal_num;
    int      exit_code;
    int      killed_for_hang;
    uint32_t ota_active_slot;
    char     ota_version[IPC_OTA_VERSION_MAX];
    uint32_t vm_rss_kb;
    uint32_t open_fds;
    float    soc_temp_c;
    float    npu_temp_c;
    int      soc_temp_valid;
    int      npu_temp_valid;
    float    last_fps;
    uint32_t npu_p99_us;
    uint32_t rec_queue_depth;
    uint64_t wdt_feed_count;
    int      wdt_paused;
    char     wdt_mode[16];
} BlackboxEventInfo;

/* Lightweight quota-bounded crash blackbox (NO raw Core Dump):
 * captures meta.txt + SHM last 5s logs + recent alarm events + dmesg tail,
 * keeping at most BLACKBOX_MAX_KEEP bundles within BLACKBOX_MAX_TOTAL_BYTES. */
int blackbox_capture(const char* blackbox_dir, const ShmBusHandle* shm,
                     const BlackboxEventInfo* info);

#endif /* RK3576_BLACKBOX_H_ */
