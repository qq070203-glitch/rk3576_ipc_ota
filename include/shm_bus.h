#ifndef RK3576_SHM_BUS_H_
#define RK3576_SHM_BUS_H_

#include "ipc_schema.h"

#include <stddef.h>
#include <stdint.h>

enum ShmLockStatus {
    SHM_LOCK_OK        = 0,
    SHM_LOCK_RECOVERED = 1, /* EOWNERDEAD recovered after dirty-slot rollback */
    SHM_LOCK_TIMEOUT   = 2, /* ETIMEDOUT: holder likely hung */
    SHM_LOCK_ERROR     = -1
};

typedef struct ShmBusHandle {
    int fd;
    int read_only;
    char name[128];
    IpcShmRegion* region;
} ShmBusHandle;

uint64_t shm_mono_ns(void);

int shm_bus_open_create(ShmBusHandle* h, const char* name);
int shm_bus_open_attach(ShmBusHandle* h, const char* name, int read_only);
void shm_bus_close(ShmBusHandle* h);

/* Timed robust mutex lock using CLOCK_MONOTONIC (immune to NTP wall-clock jumps).
 * On EOWNERDEAD, inspects commit_magic + CRC32 and rolls back dirty slots
 * BEFORE calling pthread_mutex_consistent(). */
int shm_lock_robust_timed(pthread_mutex_t* mtx, uint32_t timeout_ms,
                          IpcShmRegion* region, int is_control);
int shm_unlock_robust(pthread_mutex_t* mtx);

int shm_write_telemetry(ShmBusHandle* h, const IpcTelemetryPayload* p, uint32_t timeout_ms);
int shm_read_telemetry_ro(const ShmBusHandle* h, IpcTelemetryPayload* out);

int shm_write_control(ShmBusHandle* h, const IpcControlPayload* p, uint32_t timeout_ms);
int shm_read_control_ro(const ShmBusHandle* h, IpcControlPayload* out);

void shm_log_append(ShmBusHandle* h, uint32_t level, const char* msg);
size_t shm_log_dump_last_ns(const ShmBusHandle* h, uint64_t window_ns, const char* out_path);
size_t shm_prerecord_dump(const ShmBusHandle* h, const char* out_path);

#endif /* RK3576_SHM_BUS_H_ */
