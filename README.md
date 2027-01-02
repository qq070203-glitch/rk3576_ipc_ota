<div align="center">

# rk3576_ipc_ota

**嵌入式 Linux 无锁共享内存通信总线（`libipc_bus.so`）· 业务级假死自愈看门狗 · 应用层 A/B 增量 OTA**

[![CI](https://github.com/qq070203-glitch/rk3576_ipc_ota/actions/workflows/ci.yml/badge.svg?style=flat-square)](https://github.com/qq070203-glitch/rk3576_ipc_ota/actions/workflows/ci.yml)
![Platform](https://img.shields.io/badge/Platform-RK3576%20%28Cortex--A72%29-0f172a?style=flat-square)
![C11](https://img.shields.io/badge/C-11-0d9488?style=flat-square)
![SHM P99](https://img.shields.io/badge/1KB%20SHM%20P99-0.65%20%C2%B5s-2563eb?style=flat-square)
![Throughput](https://img.shields.io/badge/Peak%20Tput-5.03%20GB%2Fs-7c3aed?style=flat-square)
![License](https://img.shields.io/badge/License-MIT-16a34a?style=flat-square)

[架构与状态机](#一控制面架构与-ab-ota-状态机) · [核心指标](#二核心量化结果rk3576-a72-真机实测) · [实验图表](#三实验图表) · [模块与取舍](#四核心模块与设计取舍) · [构建与测试](#五构建测试与复现) · [数据面仓库 →](https://github.com/qq070203-glitch/rk3576_edge_vision)

</div>

> 与 [rk3576_edge_vision](https://github.com/qq070203-glitch/rk3576_edge_vision) 联动的嵌入式 Linux C11 控制面框架，包含三个核心组件：**① 基于 `Seqlock + C11 Acquire/Release + CRC32` 的无锁共享内存总线（`libipc_bus.so`）**、**② `epoll + signalfd` + 硬件 `/dev/watchdog` + 配额受控轻量黑匣子的业务假死自愈守护进程**、**③ 基于 `libcurl` Range + `bsdiff` + `OpenSSL Ed25519` 的应用层 A/B 原子切换与 30 s 试用期自动回滚引擎**（作用范围限定于应用层槽位，不涉及 U-Boot / Kernel / Rootfs）。

---

## 一、控制面架构与 A/B OTA 状态机

![rk3576_ipc_ota Architecture and A/B OTA State Machine](docs/assets/architecture_and_ota.svg)

---

## 二、核心量化结果（RK3576 A72 真机实测）

| 指标维度 | 实测结果 | 对比 / 关键结论 | 报告 |
| :--- | :--- | :--- | :--- |
| **`1 KB` 无锁 SHM 延迟与吞吐** | 单向 P99 **`0.64–0.65 µs`** · **`4.08–4.29 GB/s`** | 延迟较 `pipe` 低 **18×**、较 `uds` 低 **22–23×** | [stage5_shm](docs/stage5_shm_bus_report.md) |
| **查表 `ipc_crc32()`（v1.0.1 A72）** | **`0.223–0.245 GB/s`** · `296 B` P99 **`3.82 µs`** | 较逐位基线（`0.061–0.065 GB/s`）提速 **3.66×–3.77×** | [stage5_shm](docs/stage5_shm_bus_report.md) |
| **`64 KB / 1 MB` 吞吐与尾延迟** | **`5.030 GB/s`**（64 KB）/ **`4.320 GB/s`**（1 MB） | `1 MB` P99 `142.76 µs` vs `pipe 839.30 µs`（**5.9×**） | [stage5_shm](docs/stage5_shm_bus_report.md) |
| **强杀写进程零死锁（`SIGKILL`）** | **`0 µs`** 返回 `-11 (-EAGAIN)` | `dirty_read_drop_count=1`，重连自 `seq=3` 续写 | [stage5_shm](docs/stage5_shm_bus_report.md) |
| **假死检测与硬件 WDT 自愈** | `SIGSTOP` 精确 **`5,022 ms`** 触发 | 暂停喂狗 → 强杀并抓黑匣子 `7,588 B` → `100 ms` 退避拉起后恢复喂狗 | [stage3_step1](docs/stage3_step1_acceptance_report.md) |
| **A/B 增量 OTA 与自动回滚** | 双 `fsync` 切槽 **`33.67 ms`** · 回滚 **`~1.2 s`** | `HTTP 206` 续传 + 伪签 `rc=4` / 黑名单 `rc=2` 全拦截 | [stage3_step2](docs/stage3_step2_acceptance_report.md) |
| **12 h 联合长稳 & 20/20 拔电** | `edge_daemon` 恒定 **`832 KB / 9 FDs`** | `wdt_feeds=42,892 / errs=0`；87 次回滚黑匣子仍 `5 份 / 84 KB` | [soak12h](https://github.com/qq070203-glitch/rk3576_edge_vision/blob/main/docs/stage5_soak12h_report.md) |

---

## 三、实验图表

> 所有图表由零依赖脚本 [`bench/generate_charts.py`](bench/generate_charts.py) 从 `bench_logs/` 原始 CSV 确定性生成（`python3 bench/generate_charts.py`）。

### 3.1 无锁 SHM 总线 vs `Pipe` / `UDS` & v1.0.1 查表 `ipc_crc32()` A72 提速对比
![Stage 5 SHM Bus Latency and Throughput](docs/assets/stage5_shm_latency_throughput.svg)

![v1.0.1 CRC32 A72 Comparison](docs/assets/v101_crc32_a72_comparison.svg)

### 3.2 真机故障注入时间线：`SIGSTOP` 假死自愈 & 缺陷 `v2.0.0` 自动回滚
![Stage 3 WDT and OTA Timelines](docs/assets/stage3_wdt_and_ota_timelines.svg)

<details>
<summary><b>展开查看更多实验图表（2 张）：原始采样经验延迟 CDF 尾分布 · 12h 联合长稳 Daemon 与 WDT 健康曲线</b></summary>

#### 原始采样经验尾延迟 CDF（`4,000 / 1,500 / 300` 样本，非平均值）
![Stage 5 SHM Empirical Latency CDF](docs/assets/stage5_shm_latency_cdf.svg)

#### 12 小时联合长稳：`edge_daemon` 恒定 `832 KB / 9 FDs` 与 `42,892` 次硬件喂狗
![Stage 5 Joint 12h Daemon Health](docs/assets/stage5_joint_12h_daemon.svg)

</details>

---

## 四、核心模块与设计取舍

| 组件 | 选型与实现要点 | 设计依据 |
| :--- | :--- | :--- |
| **共享内存总线** (`libipc_bus.so`) | `64 B` 对齐 `Seqlock` + `C11 Acquire/Release` + IEEE `CRC32`；`eventfd` 仅建连时经 `UDS SCM_RIGHTS` 传递 | 消除写端 `SIGKILL` 持锁死锁风险，热路径零 `UDS` |
| **看门狗守护** (`edge_daemon`) | 单线程 `epoll + signalfd` + `/dev/watchdog`（`O_CLOEXEC`）+ 按 `type` 读温 + 限额轻量黑匣子（5 份 / 8 MB） | 避免异步信号竞态，防止大体积 Core Dump 撑爆 TF 卡；守护本身交由 `systemd` 保活 |
| **OTA 引擎** (`ota_cli` / `ota_manager`) | `libcurl`（HTTPS Range）+ `bsdiff/bspatch`（`fork+execvp`）+ `OpenSSL 3.0`（`SHA-256` / `Ed25519`）+ 双份 CRC32 状态与软链接原子切换 | 增量更新降低带宽；未启用 `ENABLE_CURL` / `ENABLE_OPENSSL` 时明确返回 `-ENOTSUP` |

- **双轨分工实测依据**：基线阶段逐位 `ipc_crc32()` 在 Cortex-A72 上吞吐上限为 `0.061–0.065 GB/s`；升级为 256 项静态查表（同多项式 `0xEDB88320`）后，RK3576 A72 真机实测提速 **3.66×–3.77×** 至 **`0.223–0.245 GB/s`**（`296 B` 直调总线单向 P99 `10.59 → 3.82 µs`，`0.032 → 0.120 GB/s`），但仍显著低于无校验 SHM（`4.26–5.04 GB/s`），充分验证“控制面走 `SHM + CRC32`、3.11 MB 视频大帧全程走 `DMA-BUF fd` 零拷贝”的边界划分。
- **已知限制与待办**：当前使用自研 C 单测套件 `src/test_ipc_ota.c`（已接入 `ctest` 且保留 `-UNDEBUG`），后续可迁至 `GoogleTest`；黑匣子内核日志已改为直读 `/dev/kmsg`（80 条环形缓冲，已在 RK3576 真机触发崩溃包核验通过）。

---

## 五、构建、测试与复现

```bash
# 宿主机全功能构建与单测（需 libcurl4-openssl-dev libssl-dev bsdiff openssl）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DENABLE_CURL=ON -DENABLE_OPENSSL=ON
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure && ./build/bench_ipc_bus

# ASan/UBSan（via CMake，与 CI 一致）
cmake -S . -B build_asan -DCMAKE_BUILD_TYPE=Debug -DENABLE_CURL=ON -DENABLE_OPENSSL=ON \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build_asan -j$(nproc) && ASAN_OPTIONS=detect_leaks=1 ./build_asan/test_ipc_ota

# 一键复现全部 CSV 矢量 SVG 图表（零第三方依赖）
python3 bench/generate_charts.py
```

### 全阶段验收报告索引
| 阶段 | 主题 | 报告 |
| :--- | :--- | :--- |
| 阶段三 Step 3.1 | 按 `type` 读温、硬件 `/dev/watchdog` 与轻量黑匣子 | [stage3_step1_acceptance_report.md](docs/stage3_step1_acceptance_report.md) |
| 阶段三 Step 3.2 | HTTPS Range + `bsdiff` + `Ed25519` A/B OTA 与 30 s 回滚 | [stage3_step2_acceptance_report.md](docs/stage3_step2_acceptance_report.md) |
| 阶段五 第 3 组 | SHM 无锁总线 vs `Pipe`/`UDS` 基准与 `SIGKILL` 零死锁 | [stage5_shm_bus_report.md](docs/stage5_shm_bus_report.md) |

---

Released under the [MIT License](LICENSE).
