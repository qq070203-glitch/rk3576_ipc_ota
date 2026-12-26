# rk3576_ipc_ota（嵌入式 Linux 无锁通信总线与高可靠应用层 OTA 框架）

> **当前状态**：**阶段三与阶段五全部完成验收并合入 `main`**（基于 NanoPi M5 / RK3576 真机完成 SHM 无锁总线基准、硬件看门狗假死自愈、真实 HTTPS Range + `bsdiff` + `Ed25519` 应用层 A/B OTA 回滚，并与 [rk3576_edge_vision](https://github.com/qq070203-glitch/rk3576_edge_vision) 完成 12 小时联合长稳拷机及 20/20 物理拔电混沌验证）。
> **架构哲学**：外围全面复用行业标准库，集中死磕**跨进程无锁共享内存总线、业务级假死自愈看门狗与轻量崩溃黑匣子、应用层 A/B 原子切换与 30 秒业务健康自动回滚**。

---

## 一、系统架构与状态机（Mermaid）

### 1.1 控制面总线、看门狗与 OTA 总体架构
```mermaid
flowchart TB
    SD["systemd\n(rk3576-edge-daemon.service)"]
    ED["edge_daemon\nSingle-Thread epoll + signalfd"]
    WDT["/dev/watchdog (O_CLOEXEC)\nDesignWare 22 s / 1 s Keepalive"]
    TH["ThermalMonitor\nMatch by thermal_zone*/type\n(soc-thermal, npu-thermal)"]
    BB["Lightweight Blackbox\nCap: 5 bundles / 8 MB"]

    subgraph BUS["libipc_bus.so · POSIX SHM ABI v2.0 (91,456 B)"]
      RING["64 B-Aligned Seqlock SPSC/SPMC\nC11 Acquire/Release + IEEE CRC32"]
      EFD["eventfd Notification\n(Handshake via UDS SCM_RIGHTS once)"]
    end

    WK["edge_vision Worker\n(Data Plane, slot_a / slot_b)"]
    CTL["edge_ctl CLI\n(status / logs)"]
    OTA["ota_cli\nlibcurl HTTPS Range + bspatch + Ed25519"]
    ST["Dual CRC32 State Files\n(ota_state.a.bin / .b.bin)\n+ Atomic Symlink rename() + dir fsync()"]

    SD --> ED
    ED --> WDT
    ED --> TH
    ED --> BB
    WK -->|"1 Hz Telemetry"| RING
    RING -->|"RO Read + CRC32"| ED
    CTL -->|"RO Read / logs"| RING
    EFD -.->|"Zero UDS on hot path"| ED
    OTA -->|"Verify & Stage"| ST -->|"Graceful Switch"| ED
    ED -->|"fork/exec & signalfd"| WK
```

### 1.2 应用层 A/B 双槽位增量 OTA 状态机
```mermaid
stateDiagram-v2
    [*] --> IDLE: Running slot_a (HEALTHY)
    IDLE --> DOWNLOADING: ota_cli HTTPS Range (.part)
    DOWNLOADING --> VERIFYING: SHA-256 + Ed25519 (OpenSSL)
    VERIFYING --> REJECTED: Tampered / Wrong Key / Blacklisted
    REJECTED --> IDLE: unlink() + ota-audit log
    VERIFYING --> PATCHING: fork+execvp(bspatch) to inactive slot
    PATCHING --> STAGED: File fsync + rename + dir fsync
    STAGED --> SWITCHING: Graceful SIGTERM worker + symlink rename (33.67 ms)
    SWITCHING --> TRIAL: Start new slot (30 s trial window)
    TRIAL --> HEALTHY: Sustained healthy FPS heartbeats
    HEALTHY --> IDLE: Commit active slot (dual CRC32 state)
    TRIAL --> ROLLBACK: 3x crash OR timeout without healthy FPS
    ROLLBACK --> IDLE: Save rollback_*.json + Blacklist + Atomic revert slot_a
```

---

## 二、可视化量化基准与故障注入时间线（全部源自真实板端 CSV）

> 所有图表均由零依赖脚本 [`bench/generate_charts.py`](bench/generate_charts.py) 从 `bench_logs/` 原始采样 CSV 确定性生成（`python3 bench/generate_charts.py` 可一键复现）。

### 2.1 无锁 SHM 总线 vs `Pipe` / `UDS`（RK3576 A72, `cpu4 ↔ cpu5`）
![Stage 5 SHM Bus Latency and Throughput](docs/assets/stage5_shm_latency_throughput.svg)

#### 实测原始采样经验 CDF 尾分布（4,000 / 1,500 / 300 样本，非均值）
![Stage 5 SHM Empirical Latency CDF](docs/assets/stage5_shm_latency_cdf.svg)

### 2.2 阶段三真机故障注入时间线：`SIGSTOP` 假死自愈 & 缺陷新版自动回滚
![Stage 3 WDT and OTA Timelines](docs/assets/stage3_wdt_and_ota_timelines.svg)

### 2.3 12 小时联合长稳：`edge_daemon` 资源与硬件看门狗曲线
![Stage 5 Joint 12h Daemon Health](docs/assets/stage5_joint_12h_daemon.svg)

---

## 三、行业标准库选型与工程边界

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

## 四、关键真机实测结果汇总（RK3576 / NanoPi M5）

> 硬件：FriendlyElec NanoPi M5（RK3576，`aarch64`，Ubuntu 24.04.4 LTS，Linux `6.1.141`，GCC `13.3.0`，`libcurl 8.5.0`，`OpenSSL 3.0.13`，`bsdiff/bspatch 4.3-23`）。

| 验证维度 | 关键实测值 | 报告 |
| :--- | :--- | :--- |
| SHM 总线 vs `Pipe` / `UDS`（A72 cpu4↔5） | **`1 KB`**：`shm_seqlock_poll` 单向 P99 **`0.65 µs`**（较 `pipe` 低 18.3×、`uds` 低 23.1×）、吞吐 **`4.076 GB/s`**；**`64 KB`**：`shm_seqlock_efd` **`5.030 GB/s`**；**`1 MB`**：`shm_seqlock_poll` P99 **`142.76 µs`**、吞吐 **`4.320 GB/s`** | [stage5_shm_bus_report.md](docs/stage5_shm_bus_report.md) |
| 按位 `ipc_crc32()` 边界量化 | 吞吐上限锁在 `~0.061~0.065 GB/s`（`296 B` 控制帧仅增 ~`4~6 µs`；`1 MB` 达 `18.83 ms`），量化证实“控制面走 SHM+CRC32、数据面走 `DMA-BUF fd`”双轨架构必要性 | [stage5_shm_bus_report.md](docs/stage5_shm_bus_report.md) |
| 强杀写进程零死锁（`SIGKILL`） | `shm_read_telemetry_ro()` **`0 µs`** 返回 `-11 (-EAGAIN)`、`dirty_read_drop_count=1`，前序合法槽无损，重连自 `seq=3` 无缝续写 | [stage5_shm_bus_report.md](docs/stage5_shm_bus_report.md) |
| 温区动态匹配 & 硬件 WDT & 假死自愈 | `soc-thermal=zone0` / `npu-thermal=zone4`（2/2）；`Synopsys DesignWare Watchdog`（请求 15 s、圆整 22 s，裕度 `22.0×`）；`SIGSTOP` 精确 **`5,022 ms`** 触发停喂→黑匣子 `7,588 B`→强杀→`100 ms` 退避拉起；退出写 `'V'` 0 误重启 | [stage3_step1_acceptance_report.md](docs/stage3_step1_acceptance_report.md) |
| HTTPS Range + `bsdiff` + `Ed25519` + 回滚 | `HTTP 206` 续传 `100%` 匹配；伪签 `rc=4`、黑名单 `rc=2` 拦截丢弃；`780 KB → 2,158 B` 差分；双 `fsync` 原子切换 **`33.67 ms`**；缺陷新版 `~1.2 s` 原子回滚旧槽位并落盘 `rollback_*.json`；`test_ipc_ota` **18/18 PASS** | [stage3_step2_acceptance_report.md](docs/stage3_step2_acceptance_report.md) |
| 12h 联合长稳 & 20/20 物理拔电（联动） | `edge_daemon` 12 h 恒定 **`832 KB / 9 FDs`**、`wdt_feeds=42,892 / errs=0`；隔离 OTA 拔电 **20/20** 双份 CRC32 `valid=2/2`，87 次自动回滚后黑匣子仍严控 `5` 份 / `84 KB` | [stage5_soak12h](https://github.com/qq070203-glitch/rk3576_edge_vision/blob/main/docs/stage5_soak12h_report.md) / [stage5_chaos_powercut](https://github.com/qq070203-glitch/rk3576_edge_vision/blob/main/docs/stage5_chaos_powercut_report.md) |

### 诚实保留项
- 当前单元测试使用自研 C 测试套件 `src/test_ipc_ota.c`（`CMakeLists.txt` 已为该目标加 `-UNDEBUG`），尚未迁移至 `GoogleTest`。

---

## 五、目录结构与验收报告索引

- `src/` / `include/`：`shm_bus.c`（`libipc_bus.so`）、`edge_daemon.c`、`edge_ctl.c`、`ota_manager.c`、`ota_crypto_net.c`、`ota_cli.c`、`blackbox.c`、`sys_health.c`、`sha256.c`、`fault_worker.c`、`test_ipc_ota.c`、`bench_ipc_bus.c` 及共享头 `include/ipc_schema.h`
- `deploy/`：`systemd` 保活服务单元（`rk3576-edge-daemon.service`）
- `cmake/`：`toolchain-aarch64.cmake`
- `bench/`：`run_bench.py`、`generate_charts.py`（原始数据目录 `bench_logs/` 由 `.gitignore` 排除）
- `docs/assets/`：4 张由原始 CSV 生成的矢量 SVG 图表
- `docs/`：全阶段验收报告索引
  - [阶段三 Step 3.1：动态温区匹配、硬件看门狗与黑匣子](docs/stage3_step1_acceptance_report.md)
  - [阶段三 Step 3.2：HTTPS Range + bsdiff + Ed25519 A/B OTA 与 30 s 回滚](docs/stage3_step2_acceptance_report.md)
  - [阶段五 第 3 组：SHM 无锁总线 vs Pipe/UDS 基准与强杀零死锁](docs/stage5_shm_bus_report.md)

---

## 六、构建、测试与图表复现

### 宿主机（基础无锁总线与单测）
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
./build/test_ipc_ota
./build/bench_ipc_bus

# Makefile 快捷目标（含 ASan/UBSan 与 TSan）
make test-asan
make test-tsan

# 从本地 bench_logs/ 一键重新生成全部矢量 SVG 图表（零第三方依赖）
python3 bench/generate_charts.py
```

### RK3576 板端全功能构建（含 `libcurl` + `OpenSSL`）
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_CURL=ON -DENABLE_OPENSSL=ON
cmake --build build -j$(nproc)
./build/test_ipc_ota
```
