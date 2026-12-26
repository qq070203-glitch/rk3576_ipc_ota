# rk3576_ipc_ota（嵌入式 Linux 无锁通信总线与高可靠应用层 OTA 框架）

> **当前状态**：**阶段三与阶段五全部完成验收并合入 `main`**（基于 NanoPi M5 / RK3576 真机完成 SHM 无锁总线基准、硬件看门狗假死自愈、真实 HTTPS Range + `bsdiff` + `Ed25519` 应用层 A/B OTA 回滚，并与 [rk3576_edge_vision](../rk3576_edge_vision/README.md) 完成 12 小时联合长稳拷机及 20/20 物理拔电混沌验证）。
> **架构哲学**：外围全面复用行业标准库，集中死磕**跨进程无锁共享内存总线、业务级假死自愈看门狗与轻量崩溃黑匣子、应用层 A/B 原子切换与 30 秒业务健康自动回滚**。

---

## 一、行业标准库选型与工程边界

| 模块领域 | 行业标准选型 | 明确弃用 / 工程边界 |
| :--- | :--- | :--- |
| **OTA 网络传输** | `libcurl`（HTTPS + `HTTP 206` Range 断点续传） | 不手写裸 TCP 断点续传 |
| **二进制差分** | `bsdiff / bspatch`（`fork + execvp`，无 shell 注入） | 增量补丁降低升级带宽占用 |
| **校验与签名** | `OpenSSL 3.0`（`SHA-256` + `EVP_DigestVerify` `Ed25519`） | 不自研加密与验签算法 |
| **工程基建** | `systemd`（`deploy/rk3576-edge-daemon.service`） | 不自造第二层套娃守护 |

**明确修正与边界**：
- 摒弃“无锁索引 + `Robust Mutex`”设计冲突，统一为 **64 B 缓存行对齐 Seqlock 无锁 SPSC/SPMC + `C11 Acquire / Release` 原子内存序 + `CRC32` 校验**。
- 严格限定为**应用层高可靠 A/B 双槽位增量 OTA 引擎**（不触碰 U-Boot / Kernel / Rootfs 分区）。
- 放弃裸存大体积原始 `Core Dump`，改用**硬配额轻量崩溃黑匣子**（最多 `5` 份 / `8 MB` 上限滚动轮转）。
- 未开启 `ENABLE_CURL` / `ENABLE_OPENSSL` 时明确返回 `-ENOTSUP`，拒绝静默降级。

---

## 二、核心模块与架构设计

### 1. 无锁共享内存通信总线（`libipc_bus.so`）
- 基于 `POSIX shm_open` + `mmap`（ABI v2.0 `0x00020000U`，`sizeof(IpcShmRegion) == 91456 B`）+ Seqlock（`odd → release → body → release → even`）+ IEEE 802.3 `ipc_crc32()`，强杀写进程零死锁、拦截半成品脏读。
- `eventfd` 仅在建连握手时借 `UDS`（`SCM_RIGHTS`）传递一次，建连后数据与唤醒不走 `UDS`。
- 封装为独立动态库 `libipc_bus.so` 及头文件 `include/shm_bus.h`、`include/ipc_schema.h`（与 `rk3576_edge_vision` 逐字节一致）。

### 2. `epoll + signalfd` 看门狗、业务假死自愈与轻量黑匣子
- 以 `epoll + signalfd` 统一事件循环消除异步信号竞态，自身交由 `systemd`（`deploy/rk3576-edge-daemon.service`）保活。
- **三维健康监控**：`signalfd` 捕获进程退出、按 `/sys/class/thermal/thermal_zone*/type` 动态匹配 `soc-thermal` / `npu-thermal`（缺失/越界显式标 `valid=0`）、解析 `/proc/<pid>/status`（`VmRSS`）与 `/proc/<pid>/fd`，并通过总线心跳检测业务假死（排除启动缓冲期后连续 5 s `FPS == 0` 或心跳停滞）。
- **硬件看门狗**：接管 `/dev/watchdog`（`O_CLOEXEC`，`WDIOC_SETTIMEOUT` + 周期 `KEEPALIVE`），假死时先停喂并落盘轻量黑匣子、强杀并指数退避拉起后再恢复喂狗；收到 `SIGTERM` 优雅退出子进程后写入 magic close `'V'`。

### 3. 应用层高可靠 A/B 双槽位增量 OTA 引擎
- 链路：`libcurl` HTTPS Range 断点续传（`.part` `fsync` + `rename` + 父目录 `fsync`）→ `bspatch` 增量合成 → `SHA-256` + `Ed25519` 联合验签（失败立即 `unlink` 并记 `[ota-audit]` 日志）→ 双份 CRC32 状态文件 + 软链接 `rename()` 原子切换与父目录 `fsync()`。
- **30 秒健康试用期自动回滚**：切换新版后进入 30 s 试用窗，崩溃或未持续上报正常 `FPS` 心跳时自动落盘 `rollback_*.json`、拉黑问题版本、原子回滚至旧槽位并拉起。

---

## 三、关键真机实测结果（RK3576 / NanoPi M5）

> 硬件：FriendlyElec NanoPi M5（RK3576，`aarch64`，Ubuntu 24.04.4 LTS，Linux `6.1.141`，GCC `13.3.0`，`libcurl 8.5.0`，`OpenSSL 3.0.13`，`bsdiff/bspatch 4.3-23`）。

| 验证维度 | 关键实测值 | 报告 |
| :--- | :--- | :--- |
| SHM 总线 vs `Pipe` / `UDS`（A72 cpu4↔5） | **`1 KB`**：`shm_seqlock_poll` 单向 P99 **`0.65 us`**（较 `pipe` 低 18.3×、`uds` 低 23.1×）、吞吐 **`4.076 GB/s`**；**`64 KB`**：`shm_seqlock_efd` **`5.030 GB/s`**；**`1 MB`**：`shm_seqlock_poll` P99 **`142.76 us`**、吞吐 **`4.320 GB/s`** | [stage5_shm_bus_report.md](docs/stage5_shm_bus_report.md) |
| 按位 `ipc_crc32()` 边界量化 | 吞吐上限锁在 `~0.061~0.065 GB/s`（`296 B` 控制帧仅增 ~`4~6 us`；`1 MB` 达 `18.83 ms`），量化证实“控制面走 SHM+CRC32、数据面走 `DMA-BUF fd`”双轨架构必要性 | [stage5_shm_bus_report.md](docs/stage5_shm_bus_report.md) |
| 强杀写进程零死锁（`SIGKILL`） | `shm_read_telemetry_ro()` **`0 us`** 返回 `-11 (-EAGAIN)`、`dirty_read_drop_count=1`，前序合法槽无损，重连自 `seq=3` 无缝续写 | [stage5_shm_bus_report.md](docs/stage5_shm_bus_report.md) |
| 温区动态匹配 & 硬件 WDT & 假死自愈 | `soc-thermal=zone0` / `npu-thermal=zone4`（2/2）；`Synopsys DesignWare Watchdog`（请求 15 s、圆整 22 s，裕度 `22.0×`）；`SIGSTOP` 精确 **`5,022 ms`** 触发停喂→黑匣子 `7,588 B`→强杀→`100 ms` 退避拉起；退出写 `'V'` 0 误重启 | [stage3_step1_acceptance_report.md](docs/stage3_step1_acceptance_report.md) |
| HTTPS Range + `bsdiff` + `Ed25519` + 回滚 | `HTTP 206` 续传 `100%` 匹配；伪签 `rc=4`、黑名单 `rc=2` 拦截丢弃；`780 KB → 2,158 B` 差分；双 `fsync` 原子切换 **`33.67 ms`**；缺陷新版 `~1.2 s` 原子回滚旧槽位并落盘 `rollback_*.json`；`test_ipc_ota` **18/18 PASS** | [stage3_step2_acceptance_report.md](docs/stage3_step2_acceptance_report.md) |
| 12h 联合长稳 & 20/20 物理拔电（联动） | `edge_daemon` 12 h 恒定 **`832 KB / 9 FDs`**、`wdt_feeds=42,892 / errs=0`；隔离 OTA 拔电 **20/20** 双份 CRC32 `valid=2/2`，87 次自动回滚后黑匣子仍严控 `5` 份 / `84 KB` | [stage5_soak12h](../rk3576_edge_vision/docs/stage5_soak12h_report.md) / [stage5_chaos_powercut](../rk3576_edge_vision/docs/stage5_chaos_powercut_report.md) |

### 诚实保留项
- 当前单元测试使用自研 C 测试套件 `src/test_ipc_ota.c`（`CMakeLists.txt` 已为该目标加 `-UNDEBUG`），尚未迁移至 `GoogleTest`。

---

## 四、目录结构与验收报告索引

- `src/` / `include/`：`shm_bus.c`（`libipc_bus.so`）、`edge_daemon.c`、`edge_ctl.c`、`ota_manager.c`、`ota_crypto_net.c`、`ota_cli.c`、`blackbox.c`、`sys_health.c`、`sha256.c`、`fault_worker.c`、`test_ipc_ota.c`、`bench_ipc_bus.c` 及共享头 `include/ipc_schema.h`
- `deploy/`：`systemd` 保活服务单元（`rk3576-edge-daemon.service`）
- `cmake/`：`toolchain-aarch64.cmake`
- `bench/`：`run_bench.py`（原始数据目录 `bench_logs/` 由 `.gitignore` 排除）
- `docs/`：全阶段验收报告索引
  - [阶段三 Step 3.1：动态温区匹配、硬件看门狗与黑匣子](docs/stage3_step1_acceptance_report.md)
  - [阶段三 Step 3.2：HTTPS Range + bsdiff + Ed25519 A/B OTA 与 30 s 回滚](docs/stage3_step2_acceptance_report.md)
  - [阶段五 第 3 组：SHM 无锁总线 vs Pipe/UDS 基准与强杀零死锁](docs/stage5_shm_bus_report.md)

---

## 五、构建与测试

### 宿主机（基础无锁总线与单测）
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
./build/test_ipc_ota
./build/bench_ipc_bus

# 或使用 Makefile 快捷目标（含 ASan/UBSan 与 TSan）
make test-asan
make test-tsan
```

### RK3576 板端全功能构建（含 `libcurl` + `OpenSSL`）
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_CURL=ON -DENABLE_OPENSSL=ON
cmake --build build -j$(nproc)
./build/test_ipc_ota
```
