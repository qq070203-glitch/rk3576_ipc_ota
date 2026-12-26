# 阶段五 · 第 3 组验收报告：跨进程无锁共享内存总线基准（vs `Pipe` / `UDS`）

> **日期**：2026-12-25  
> **仓库与分支**：`rk3576_ipc_ota` 分支 `feat/stage5-shm-bench`（基线 `main@a8afa47`，已合入阶段三）  
> **ABI 守恒**：`include/ipc_schema.h` **零修改**（ABI v2.0 `0x00020000U`，`sizeof(IpcShmRegion) == 91456 B`）  
> **原始证据目录**：`bench_logs/stage5_shm_bench/`（`02_env_before.txt`、`02_ipc_bus_a72.log`、`02_ipc_bus_summary_a72.csv`、`02_ipc_bus_raw_a72.csv`，`.gitignore` 已排除）  
> **安全边界**：不含任何内网 IP、SSH 别名、密钥或凭据。

---

## 一、 测试环境与方法口径

- **硬件平台**：FriendlyElec NanoPi M5（RK3576，`aarch64`，8 核 big.LITTLE：`cpu0..3` Cortex-A53 max `2.016 GHz`、`cpu4..7` Cortex-A72 max `2.208 GHz`）
- **系统与编译**：Ubuntu 24.04.4 LTS，Linux `6.1.141`，GCC `13.3.0`，`-O2 -Wall -Wextra -Werror`
- **进程与绑定**：`fork()` 双独立进程，生产者绑定 `cpu4`（A72）、消费者绑定 `cpu5`（A72）；`scaling_governor=ondemand`（测试前 `soc-thermal=34.23 °C`，测试后 `37.92 °C`，时长 ~11 s，无重负载并发）
- **内核默认缓冲**：`pipe` `F_GETPIPE_SZ = 65536 B`；`uds_stream`（`AF_UNIX SOCK_STREAM`）`SO_SNDBUF = SO_RCVBUF = 212992 B`
- **延迟口径**：乒乓往返 `RTT/2` 估算单向延迟（单位 `us`，`CLOCK_MONOTONIC`，消除跨进程时钟偏差；`rtt_p99_us = 2 * one_way_p99_us`），先跑预热迭代再记录全部原始样本至 `02_ipc_bus_raw_a72.csv`
- **吞吐口径**：无损流控连续发送与校验（消费者逐条核验 `seq` 与首尾字节，确保零丢包零覆写），单位为十进制 `GB/s`（`1e9 B/s`）
- **实现口径（诚实区分）**：
  - `296 B`（`libipc_bus_poll` / `libipc_bus_efd`）：直接调用 `libipc_bus.so` 的 `shm_write_telemetry()` / `shm_read_telemetry_ro()` / `shm_write_control()` / `shm_read_control_ro()`（含 64 位原子词拷贝 + 按位 IEEE 802.3 `ipc_crc32()`；`eventfd` 仅在建连时借 `UDS SCM_RIGHTS` 传递一次）。吞吐模式通过外部页 `ext_read_seq` 逐帧流控（1 槽在途）防覆盖，因此吞吐显著低于 16 槽流水线，主要反映单次全链路安全校验开销。
  - `1 KB / 64 KB / 1 MB`（`shm_seqlock_poll` / `shm_seqlock_efd` / `shm_seqlock_crc32_efd`）：因 ABI v2.0 `IpcShmRegion` 固定为 `91,456 B` 且不含 1 MB 通道，故使用与 `libipc_bus.so` 完全一致的 **64 B 缓存行对齐 Seqlock SPSC 协议**（`odd -> fence_rel -> body -> fence_rel -> even(rel) -> write_seq(rel)`）配合 `read_seq` 无损背压，并分别给出**无软件 CRC32** 与**带按位 `ipc_crc32()`** 两组数据以显式量化校验代价。
- **中断现场保留说明**：首轮 `01_*` 在 `pipe,65536` 第 `1450/1500` 条采样处因板端突然复位中断（`pstore` 为空、`journalctl -b -1` 无 panic/OOM），已保留现场未删除；确认板端恢复稳定后独立运行 `02_*` 全量完成。

---

## 二、 RK3576 A72（CPU 4,5）实测结果总表

![Stage 5 SHM Bus Latency and Throughput](assets/stage5_shm_latency_throughput.svg)

![Stage 5 SHM Empirical Latency CDF](assets/stage5_shm_latency_cdf.svg)

![Stage 5 Joint 12h Daemon Health](assets/stage5_joint_12h_daemon.svg)

| 消息尺寸 | 传输通道 | 环槽 | RTT 样本 | 单向 P50 (us) | 单向 P95 (us) | 单向 P99 (us) | 单向 Max (us) | 吞吐 (GB/s) | 吞吐 (msg/s) | 脏读/CRC 错 |
| ---: | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| **296 B** | `libipc_bus_poll`（直调） | 16 | 4,000 | **6.89** | 10.58 | **10.59** | 71.21 | 0.032 | 109,583 | 0 / 0 |
| **296 B** | `libipc_bus_efd`（直调+eventfd） | 16 | 4,000 | 21.66 | 21.99 | 25.10 | 53.79 | 0.018 | 62,135 | 0 / 0 |
| **296 B** | `pipe` | — | 4,000 | 10.86 | 11.27 | 11.65 | 25.64 | 0.258 | 873,064 | 0 / 0 |
| **296 B** | `uds_stream` | — | 4,000 | 13.21 | 13.90 | 14.84 | 55.96 | 0.129 | 435,283 | 0 / 0 |
| **1 KB** | `shm_seqlock_poll` | 16 | 4,000 | **0.24** | 0.42 | **0.65** | 7.67 | **4.076** | 3,980,398 | 0 / 0 |
| **1 KB** | `shm_seqlock_efd` | 16 | 4,000 | 10.25 | 10.66 | 10.90 | 48.78 | 2.117 | 2,067,687 | 0 / 0 |
| **1 KB** | `shm_seqlock_crc32_efd` | 16 | 1,000 | 34.57 | 34.99 | 38.83 | 46.71 | 0.064 | 62,665 | 0 / 0 |
| **1 KB** | `pipe` | — | 4,000 | 11.03 | 11.43 | 11.89 | 45.62 | 0.850 | 830,257 | 0 / 0 |
| **1 KB** | `uds_stream` | — | 4,000 | 12.54 | 13.62 | 14.99 | 50.39 | 0.421 | 410,961 | 0 / 0 |
| **64 KB** | `shm_seqlock_poll` | 16 | 1,500 | **16.23** | 17.44 | **21.23** | 34.82 | 3.105 | 47,378 | 0 / 0 |
| **64 KB** | `shm_seqlock_efd` | 16 | 1,500 | 19.63 | 20.12 | 25.40 | 57.77 | **5.030** | 76,747 | 0 / 0 |
| **64 KB** | `shm_seqlock_crc32_efd` | 16 | 200 | 1,588.26 | 1,604.80 | 1,608.08 | 1,611.35 | 0.065 | 996 | 0 / 0 |
| **64 KB** | `pipe` | — | 1,500 | 54.91 | 66.50 | 115.49 | 128.94 | 0.870 | 13,278 | 0 / 0 |
| **64 KB** | `uds_stream` | — | 1,500 | 39.24 | 46.39 | 58.95 | 83.02 | 2.471 | 37,706 | 0 / 0 |
| **1 MB** | `shm_seqlock_poll` | 8 | 300 | **129.72** | 136.33 | **142.76** | 149.27 | **4.320** | 4,120 | 0 / 0 |
| **1 MB** | `shm_seqlock_efd` | 8 | 300 | 183.80 | 191.42 | 194.53 | 202.62 | 3.819 | 3,642 | 0 / 0 |
| **1 MB** | `shm_seqlock_crc32_efd` | 8 | 40 | 18,827.47 | 20,152.79 | 20,202.52 | 20,207.04 | 0.061 | 58 | 0 / 0 |
| **1 MB** | `pipe` | — | 300 | 786.03 | 833.66 | 839.30 | 846.76 | 0.689 | 657 | 0 / 0 |
| **1 MB** | `uds_stream` | — | 300 | 258.66 | 269.16 | 275.23 | 280.85 | 2.218 | 2,115 | 0 / 0 |

---

## 三、 核心工程结论与波动解释

1. **延迟与吞吐优势（无损流控下）**：
   - `1 KB`：`shm_seqlock_poll` 单向 `P99` 为 **`0.65 us`**，较 `pipe`（`11.89 us`）低 **18.3×**、较 `uds_stream`（`14.99 us`）低 **23.1×**；吞吐 **`4.076 GB/s`**（为 `pipe` 的 **4.8×**、`uds_stream` 的 **9.7×**）。
   - `64 KB`：`shm_seqlock_poll` `P99` **`21.23 us`**（较 `pipe` 低 **5.4×**、较 `uds_stream` 低 **2.8×**）；`shm_seqlock_efd` 吞吐达 **`5.030 GB/s`**（为 `pipe` 的 **5.8×**、`uds_stream` 的 **2.0×**）。
   - `1 MB`：`shm_seqlock_poll` `P99` **`142.76 us`**（较 `pipe` 低 **5.9×**、较 `uds_stream` 低 **1.9×**）；吞吐 **`4.320 GB/s`**（为 `pipe` 的 **6.3×**、`uds_stream` 的 **1.95×**）。
2. **`64 KB` 下 `shm_seqlock_efd` 吞吐（`5.030 GB/s`）高于 `poll`（`3.105 GB/s`）的原因**：
   - `poll` 模式下消费者高频自旋 `read_seq` / `write_seq` 触发双核间 L2 缓存行争用，叠加 `scaling_governor=ondemand` 的动态调频波动；`efd` 模式在吞吐阶段每 4 条发一次唤醒且消费者批处理连续读取，反而降低了总线争用。
3. **关键架构实证——按位 `ipc_crc32()` 的适用边界**：
   - 现有 `ipc_schema.h` 的 `ipc_crc32()` 为逐位循环实现，吞吐上限被严格锁在 **`~0.061~0.065 GB/s`**（`296 B` 单帧仅增加 ~`4~6 us` 可忽略；但 `64 KB` 暴增至 `1.59 ms`、`1 MB` 达 **`18.83 ms`**）。
   - 这直接量化验证了本架构的双轨分工：**控制面心跳/日志/告警（`136~296 B`）走 `libipc_bus.so` + Seqlock + CRC32 防撕裂**；**数据面视频大帧（`3.11 MB` NV12）绝不进共享内存拷贝或软件 CRC32，全程走 `DMA-BUF fd` 零拷贝传递**。
4. **强杀写进程零死锁实证（`[sigkill-check]`）**：
   - 模拟写入者在 `slot 1` 置奇数 `slot_seq` 后遭 `SIGKILL` 强杀：消费者 `shm_read_telemetry_ro()` 于 **`0 us`** 内快速返回 `-11 (-EAGAIN)` 零死锁、`dirty_read_drop_count=1`、前序合法槽 `seq=1` 未受污染，后续重连写入者自 `seq=3` 无缝续写恢复 → **PASS**。
5. **双仓库单测复核**：
   - 阶段三合入 `main@a8afa47` 后，板端 ARM64 GCC 13.3.0 干净编译零警告，`test_ipc_ota` **18/18 PASS**。

---

## 四、 v1.0.1 256 项查表版 `ipc_crc32()` 真机 A72 复测对比（2026-12-26）

![v1.0.1 CRC32 A72 Comparison](assets/v101_crc32_a72_comparison.svg)

在保持 ABI v2.0 与 IEEE 802.3 多项式 `0xEDB88320` 完全不变的前提下，v1.0.1 将 `include/ipc_schema.h` 的 `ipc_crc32()` 升级为 256 项静态查表实现，并在同一台 RK3576 NanoPi M5（`cpu4,5` Cortex-A72，`GCC 13.3.0 -O2`）以相同参数重跑 `bench_ipc_bus --pin-cpus 4,5`（原始证据 `bench_logs/v101_shm_bench/v101_ipc_bus_summary_a72.csv`，`[sigkill-check] 0 us PASS`，全通道 `drop=0 / crc=0`）：

| 通道 & 消息尺寸 | 逐位基线 P50 / P99 (µs) | v1.0.1 查表 P50 / P99 (µs) | 逐位吞吐 (GB/s) | v1.0.1 查表吞吐 (GB/s) | 吞吐倍率 |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `libipc_bus_poll` (296 B) | 6.89 / 10.59 | **2.02 / 3.82** | 0.032 | **0.120** (`406,003 msg/s`) | **3.75×** |
| `libipc_bus_efd` (296 B) | 21.66 / 25.10 | **12.00 / 13.51** | 0.018 | **0.033** (`112,191 msg/s`) | **1.83×** |
| `shm_seqlock_crc32_efd` (1 KB) | 34.57 / 38.83 | **14.61 / 16.69** | 0.064 | **0.236** (`230,823 msg/s`) | **3.69×** |
| `shm_seqlock_crc32_efd` (64 KB) | 1,588.26 / 1,608.08 | **373.97 / 413.68** | 0.065 | **0.245** (`3,744 msg/s`) | **3.77×** |
| `shm_seqlock_crc32_efd` (1 MB) | 18,827.47 / 20,202.52 | **6,085.40 / 6,428.11** | 0.061 | **0.223** (`212 msg/s`) | **3.66×** |

- **结论**：查表版在 Cortex-A72 上将带校验吞吐稳定提升 **3.66×–3.77×**（`0.061–0.065 → 0.223–0.245 GB/s`），`296 B` 直调总线单向 P99 由 `10.59 µs` 降至 **`3.82 µs`**；同时 `0.22–0.25 GB/s` 仍远低于无校验 SHM（`4.26–5.04 GB/s`），进一步佐证“控制面走 `SHM + CRC32`、大帧视频走 `DMA-BUF fd` 零拷贝”的架构分工。
