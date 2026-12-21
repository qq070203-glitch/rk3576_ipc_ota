#ifndef RK3576_SHM_BUS_H_
#define RK3576_SHM_BUS_H_

#include "ipc_schema.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Maximum anti-tearing read retries before returning -EAGAIN (never spin forever). */
#define SHM_BUS_MAX_RETRIES 3U

typedef struct ShmBusHandle {
    int           fd;
    int           event_fd;       /* Optional eventfd (-1 if unused) */
    int           owns_event_fd;  /* 1 if shm_bus_close should close event_fd */
    int           read_only;
    char          name[128];
    IpcShmRegion* region;
} ShmBusHandle;

uint64_t shm_mono_ns(void);

/* Open/create SHM region. If the region already exists, validates ABI v2.0 header
 * WITHOUT zeroing the region or resetting any ring's write_seq. */
int  shm_bus_open_create(ShmBusHandle* h, const char* name);
int  shm_bus_open_attach(ShmBusHandle* h, const char* name, int read_only);
void shm_bus_close(ShmBusHandle* h);

/* Optional eventfd wakeup helpers. eventfd must be inherited via fork() OR passed
 * once during connection handshake via UDS SCM_RIGHTS (never per-message UDS). */
int      shm_bus_attach_eventfd(ShmBusHandle* h, int efd, int take_ownership);
int      shm_bus_notify(const ShmBusHandle* h);
uint64_t shm_bus_drain_eventfd(const ShmBusHandle* h);
int      shm_bus_send_fd(int uds_fd, int fd_to_send);
int      shm_bus_recv_fd(int uds_fd);

/* Lock-free SPMC Telemetry Ring (Single Writer: rk3576_edge_vision / fault_worker). */
int shm_write_telemetry(ShmBusHandle* h, const IpcTelemetryPayload* p);
int shm_read_telemetry_ro(const ShmBusHandle* h, IpcTelemetryPayload* out);

/* Lock-free SPMC Control Ring (Single Writer: edge_daemon). */
int shm_write_control(ShmBusHandle* h, const IpcControlPayload* p);
int shm_read_control_ro(const ShmBusHandle* h, IpcControlPayload* out);

/* Lock-free SPMC Alarm Event Ring (Single Writer: rk3576_edge_vision / fault_worker). */
int shm_write_alarm(ShmBusHandle* h, const IpcAlarmEvent* ev);
int shm_read_alarm_latest(const ShmBusHandle* h, IpcAlarmEvent* out);
int shm_read_alarm_at(const ShmBusHandle* h, uint64_t seq_1based, IpcAlarmEvent* out);

/* Lock-free SPMC Pre-Crash Log Ring.
 * SINGLE-WRITER CONSTRAINT: ONLY the supervised worker (rk3576_edge_vision or
 * fault_worker) may call shm_log_append(). edge_daemon is strictly read-only and
 * MUST log its own operational events via stderr/syslog/journald. */
int    shm_log_append(ShmBusHandle* h, uint32_t level, const char* msg);
int    shm_read_log_at(const ShmBusHandle* h, uint64_t seq_1based, IpcLogPayload* out);
size_t shm_read_logs_recent(const ShmBusHandle* h, IpcLogPayload* out_entries, size_t max_entries);
size_t shm_log_dump_last_ns(const ShmBusHandle* h, uint64_t window_ns, const char* out_path);
size_t shm_alarm_dump_recent(const ShmBusHandle* h, const char* out_path);

#ifdef __cplusplus
}
#endif

#endif /* RK3576_SHM_BUS_H_ */
