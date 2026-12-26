<div align="center">

# rk3576_ipc_ota

**嵌入式 Linux 无锁共享内存通信总线（`libipc_bus.so`）· 业务级假死自愈看门狗 · 应用层 A/B 增量 OTA**

![Platform](https://img.shields.io/badge/Platform-RK3576%20%28Cortex--A72%29-0f172a?style=flat-square)
![C11](https://img.shields.io/badge/C-11-0d9488?style=flat-square)
![SHM P99](https://img.shields.io/badge/1KB%20SHM%20P99-0.65%20%C2%B5s-2563eb?style=flat-square)
![Throughput](https://img.shields.io/badge/Peak%20Tput-5.03%20GB%2Fs-7c3aed?style=flat-square)
![Watchdog](https://img.shields.io/badge/12h%20Daemon-832%20KB%20%2F%209%20FDs-16a34a?style=flat-square)
![OTA](https://img.shields.io/badge/OTA-HTTPS%20Range%20%2B%20bsdiff%20%2B%20Ed25519-ea580c?style=flat-square)

[架构与状态机](#一控制面架构与-ab-ota-状态机一眼看懂) · [核心指标](#二核心量化结果rk3576-a72-真机实测) · [可视化看板](#三核心可视化看板) · [工程边界](#四核心取舍与诚实边界) · [构建与复现](#五构建测试与图表复现) · [数据面联动仓库 →](https://github.com/qq070203-glitch/rk3576_edge_vision)

</div>

> **30 秒速览（给面试官）**：这是一个与 [rk3576_edge_vision](https://github.com/qq070203-glitch/rk3576_edge_vision) 强联动的嵌入式 Linux C11 控制面框架，聚焦 3 件最难的事：**① 零死锁 `Seqlock + C11 Acquire/Release + CRC32` 共享内存总线（`libipc_bus.so`）**、**② `epoll + signalfd` + 硬件 `/dev/watchdog` + 限额轻量黑匣子业务假死自愈**、**③ 基于 `libcurl` Range + `bsdiff` + `OpenSSL Ed25519` 的应用层 A/B 原子切换与 30 s 试用期自动回滚**（不碰 U-Boot / Kernel / Rootfs）。

---

## 一、控制面架构与 A/B OTA 状态机（一眼看懂）

![rk3576_ipc_ota Architecture and A/B OTA State Machine](docs/assets/architecture_and_ota.svg)

---

## 二、核心量化结果（RK3576 A72 真机实测）

| 指标维度 | 实测结果 | 对比 / 关键结论 | 原始报告 |
| :--- | :--- | :--- | :--- |
| **`1 KB` 无锁 SHM 延迟与吞吐** | 单向 P99 **`0.65 µs`** · **`4.076 GB/s`** | 延迟较 `pipe` 低 **18.3×**、较 `uds` 低 **23.1×** | [stage5_shm](docs/stage5_shm_bus_report.md) |
| **`64 KB / 1 MB` 吞吐与尾延迟** | **`5.030 GB/s`**（64 KB）/ **`4.320 GB/s`**（1 MB） | `1 MB` P99 `142.76 µs` vs `pipe 839.30 µs`（**5.9×**） | [stage5_shm](docs/stage5_shm_bus_report.md) |
| **强杀写进程零死锁（`SIGKILL`）** | **`0 µs`** 返回 `-11 (-EAGAIN)` | `dirty_read_drop_count=1`，重连自 `seq=3` 续写 | [stage5_shm](docs/stage5_shm_bus_report.md) |
| **假死检测与硬件 WDT 自愈** | `SIGSTOP` 精确 **`5,022 ms`** 触发 | 停喂 → 黑匣子 `7,588 B` → 强杀 → `100 ms` 退避拉起 | [stage3_step1](docs/stage3_step1_acceptance_report.md) |
| **A/B 增量 OTA 与自动回滚** | 双 `fsync` 切槽 **`33.67 ms`** · 回滚 **`~1.2 s`** | `HTTP 206` 续传 + 伪签 `rc=4` / 黑名单 `rc=2` 全拦截 | [stage3_step2](docs/stage3_step2_acceptance_report.md) |
| **12 h 联合长稳 & 20/20 拔电** | `edge_daemon` 恒定 **`832 KB / 9 FDs`** | `wdt_feeds=42,892 / errs=0`；87 次回滚黑匣子仍 `5 份 / 84 KB` | [soak12h](https://github.com/qq070203-glitch/rk3576_edge_vision/blob/main/docs/stage5_soak12h_report.md) |

---

## 三、核心可视化看板

> 所有图表均由零依赖脚本 [`bench/generate_charts.py`](bench/generate_charts.py) 从 `bench_logs/` 原始 CSV 确定性生成（`python3 bench/generate_charts.py`）。

### 3.1 无锁 SHM 总线 vs `Pipe` / `UDS`（含按位 `ipc_crc32()` 0.065 GB/s 天花板）
![Stage 5 SHM Bus Latency and Throughput](docs/assets/stage5_shm_latency_throughput.svg)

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

## 四、核心取舍与诚实边界

- **为什么丢弃 `Robust Mutex`**：统一为 `64 B` 对齐 **Seqlock + `C11 Acquire/Release` + `CRC32`**，从根本消除写端 `SIGKILL` 持锁死锁风险；`eventfd` 仅在建连时借 `UDS SCM_RIGHTS` 传递一次，热路径零 `UDS`。
- **实测双轨分工依据**：现有逐位 `ipc_crc32()` 吞吐上限为 `~0.061~0.065 GB/s`（`296 B` 心跳仅增 `4–6 µs` 可忽略，但 `1 MB` 暴增至 `18.83 ms`），因此控制面走 `SHM + CRC32`，视频大帧全程走 `DMA-BUF fd` 零拷贝。
- **拒绝裸存 Core Dump**：改用限额轻量黑匣子（最多 `5` 份 / `8 MB`），防止 TF 卡被撑爆。
- **复用行业标准库**：`libcurl`（HTTPS Range）、`bsdiff/bspatch`（`fork+execvp` 防注入）、`OpenSSL 3.0`（`SHA-256` + `Ed25519`）、`systemd`；未编译 `ENABLE_CURL` / `ENABLE_OPENSSL` 时明确返回 `-ENOTSUP`，拒绝静默降级。
- **诚实保留项**：当前单测使用自研 C 套件 `src/test_ipc_ota.c`（`CMakeLists.txt` 已加 `-UNDEBUG`），尚未迁至 `GoogleTest`。

---

## 五、构建、测试与图表复现

```bash
# 宿主机（基础无锁总线与单测）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
./build/test_ipc_ota && ./build/bench_ipc_bus
make test-asan && make test-tsan

# RK3576 板端全功能构建（含 libcurl + OpenSSL Ed25519）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DENABLE_CURL=ON -DENABLE_OPENSSL=ON
cmake --build build -j$(nproc) && ./build/test_ipc_ota

# 一键复现全部 CSV 矢量 SVG 图表（零第三方依赖）
python3 bench/generate_charts.py
```

### 全阶段验收报告索引
| 阶段 | 主题 | 报告 |
| :--- | :--- | :--- |
| 阶段三 Step 3.1 | 按 `type` 读温、硬件 `/dev/watchdog` 与轻量黑匣子 | [stage3_step1_acceptance_report.md](docs/stage3_step1_acceptance_report.md) |
| 阶段三 Step 3.2 | HTTPS Range + `bsdiff` + `Ed25519` A/B OTA 与 30 s 回滚 | [stage3_step2_acceptance_report.md](docs/stage3_step2_acceptance_report.md) |
| 阶段五 第 3 组 | SHM 无锁总线 vs `Pipe`/`UDS` 基准与 `SIGKILL` 零死锁 | [stage5_shm_bus_report.md](docs/stage5_shm_bus_report.md) |
