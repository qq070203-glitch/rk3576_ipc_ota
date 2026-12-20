#ifndef RK3576_BLACKBOX_H_
#define RK3576_BLACKBOX_H_

#include "shm_bus.h"

#include <stdint.h>

#define BLACKBOX_MAX_KEEP        5U
#define BLACKBOX_CORE_MAX_BYTES  (10U * 1024U * 1024U)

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
    const char* core_path; /* Optional; NULL on SIGKILL/OOM */
} BlackboxEventInfo;

/* Captures meta.txt + SHM last 5s logs + SHM last 5s prerecord video + dmesg tail
 * (works even when SIGKILL/OOM leaves NO core file), keeping latest 5 bundles. */
int blackbox_capture(const char* blackbox_dir, const ShmBusHandle* shm,
                     const BlackboxEventInfo* info);

#endif /* RK3576_BLACKBOX_H_ */
