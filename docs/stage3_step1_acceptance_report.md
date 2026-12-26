# 阶段三 · Step 3.1 验收报告与 AICR 自审查（`rk3576_ipc_ota`）

> **日期**：2026-12-24  
> **仓库与分支**：`rk3576_ipc_ota` 分支 `feat/stage3-step1-thermal-wdt`（基线 commit `5635a1c`）  
> **只读对照仓库**：`rk3576_edge_vision`（commit `c5c33d7`；原脱敏提交 `9359392` 已在公开前历史清理中折叠，`include/ipc_schema.h` ABI v2.0 逐字节一致，零修改）  
> **测试硬件**：FriendlyElec NanoPi M5（RK3576, Linux 6.1.141 aarch64, GCC 13.3.0）

---

## 一、 改动清单

| 文件 | 变更说明 |
| :--- | :--- |
| `include/sys_health.h` / `src/sys_health.c` | 新增按 `/sys/class/thermal/thermal_zone*/type` 动态匹配 `soc-thermal` / `npu-thermal` 模块（支持 `--thermal-root` 注入 Mock 目录，缺失/越界显式标记 `valid=0`，拒绝静默降级）；新增 `/dev/watchdog` 控制器（`WDIOC_GETSUPPORT`/`SETTIMEOUT`/`GETTIMEOUT`/`KEEPALIVE`、假死 `pause`/`resume`、安全退出 magic close `'V'`、非静默降级保护及显式 `--wdt-dry-run`/`--wdt-allow-fallback`/`--no-wdt` 开关）。 |
| `include/blackbox.h` / `src/blackbox.c` | 扩展轻量黑匣子 `meta.txt`：补充 `soc_temp_c (valid)`、`npu_temp_c (valid)`、`last_fps`、`npu_p99_us`、`rec_queue_depth`、`wdt_mode`、`wdt_feed_count`、`wdt_paused`；保持 5 份 / 8 MB 硬配额与无裸 Core Dump。 |
| `src/edge_daemon.c` | 在 `epoll + signalfd` 统一事件循环中接入 `ThermalMonitor` 与 `WdtController`；假死（`FPS==0` 或心跳停滞 >= 5s）时立即停喂 WDT、打轻量黑匣子、强杀并指数退避拉起，拉起后恢复喂狗；新增 `--metrics-csv` 全程原始采样输出。 |
| `src/test_ipc_ota.c` | 扩充 4 项单测（10 → 14 项）：温区按 `type` 动态匹配/缺失/越界拦截、WDT dry-run 喂狗/停喂/恢复、硬件 WDT 拒绝静默降级、黑匣子双温区与 WDT 字段落盘校验。 |
| `CMakeLists.txt` | 将 `src/sys_health.c` 编入 `ipc_ota_core`；所有目标启用 `-Wall -Wextra -Werror`；为 `test_ipc_ota` 添加 `-UNDEBUG` 确保 Release 模式下断言不失效。 |
| `deploy/rk3576-edge-daemon.service` | 补充 `--wdt-timeout-sec 15 --wdt-feed-ms 1000` 服务启动参数。 |

---

## 二、 目标指标对照表（事前申报 vs 实测）

![Stage 3 Live Fault-Injection Timelines](assets/stage3_wdt_and_ota_timelines.svg)

| 指标项 | 事前申报目标值 | 实测结果 | 判定 | 证据位置 |
| :--- | :--- | :--- | :--- | :--- |
| 温区按 `type` 匹配成功率 | 100%（2/2 精确匹配；缺失 `valid=0`，0 静默冒充） | 板端扫描 6 个 zone，精确匹配 `soc-thermal=thermal_zone0`、`npu-thermal=thermal_zone4`（2/2，100%）；29/29 采样 `valid=1`（`41.6~47.2 °C` / `41.6~46.2 °C`）；单测验证缺失与越界均置 `valid=0` | PASS | `bench_logs/stage3_step1_acceptance/02_daemon_and_vision.log`、`03_daemon_metrics.csv`、`test_ipc_ota` #11 |
| 看门狗喂狗周期与超时裕度 | 周期 1000 ms，硬件超时 >= 15 s（裕度 >= 15×），安全退出 `'V'` 100% 成功（0 误重启） | 硬件识别 `Synopsys DesignWare Watchdog`（`magic_close=1`），请求 15s 硬件圆整生效 `22s`，喂狗周期 `1000 ms`，裕度 **22.0×**；`feeds=30, errs=0, max_gap=1146ms`；退出写入 `'V'` 后等待 18s+ 板端在线 0 误重启；非 root 运行报 `EACCES` 退出码 `4` 拒绝静默降级 | PASS | `01_perm_refuse.log`、`02_daemon_and_vision.log`、`06_wdt_survival.txt` |
| 假死判定窗口（5s 规则） | `FPS==0` 或心跳停滞 `5.0 s ± 0.5 s` 触发拦截（停喂+黑匣子+强杀+退避拉起），自愈后恢复喂狗 | 对运行中 `rk3576_edge_vision`（PID 2466）注入 `SIGSTOP` 冻结，精确于 **5022 ms** 触发 `HANG DETECTED` → `FEED PAUSED`（停喂 285 ms）→ 黑匣子落盘 → `SIGKILL` → 100 ms 退避拉起 PID 2502 → `FEED RESUMED` → 恢复 `~6.0 FPS` 心跳与双核 RKNN 推理 | PASS | `02_daemon_and_vision.log`、`03_daemon_metrics.csv`、`04_edge_ctl_snapshots.log` |
| 黑匣子磁盘配额 | <= 8 MB，最多 5 份，无裸 Core Dump，含 4 类轻量现场文件 | 实测单份 `crash_000001_1193475` 仅 **7,588 B（7.4 KB）**（含 `meta.txt`、`shm_logs_last5s.txt` fallback 18 条、`shm_alarms_recent.txt`、`dmesg_tail.txt`），无 Core Dump；单测 7 次写入自动轮转保留 5 份 | PASS | `05_blackbox_summary.txt`、`test_ipc_ota` #8/#10/#14 |
| 宿主机编译与 Sanitizer | `-Wall -Wextra -Werror` 0 告警；单测 100%；`ASan/UBSan` 0 错、`TSan` 0 竞态 | Release 0 告警 **14/14 PASS**；`ASan/UBSan`（`detect_leaks=1`）0 错 **14/14 PASS**；`TSan`（`setarch -R` 规避 Linux 6.x 高熵 ASLR 与 GCC 11 TSan 冲突）0 竞态 **14/14 PASS**（SPMC 20k 写 / 63,560 并发读） | PASS | 宿主机构建与 Sanitizer 执行记录 |
| 板端 ARM64 构建与运行期资源 | 0 新增告警；`edge_daemon` `VmRSS <= 16 MB`（波动 <= 1 MB）、`OpenFDs <= 32`（波动 <= 4） | ARM64 GCC 13.3.0 0 告警，**14/14 PASS**；全程 29 秒 CSV：`daemon_fds` 恒定 **9**（波动 **0**）；`daemon_rss_kb` 稳态 832 KB，首次黑匣子 `popen` 后一次性升至 1732 KB（1.69 MB）并连续 12 秒恒定 1732 KB 无单调增长（波动 900 KB <= 1 MB） | PASS | `03_daemon_metrics.csv` |

---

## 三、 数据一致性核对

1. **喂狗计数闭环**：`edge_daemon` 运行约 29.5 秒，喂狗周期 1000 ms，初始喂狗 1 次 + 周期喂狗 29 次 = `feeds=30`，与 CSV 第 1~29 行 `wdt_feeds`（1 → 29）及退出日志 `feeds=30` 完全闭环。
2. **双进程 SHM 计数闭环**：`DirtyDrops=0`、`CrcMismatch=0`；假死前 PID 2466 最后心跳 seq=350，自愈后 PID 2502 重新从 seq=1 推进至 350（`rknn_ok=349, rknn_err=0, dqbuf=351, qbuf=359, inflight=0`），`edge_ctl status` 显示 `Restarts=1, Blackbox=1, WDT=ON`。
3. **退出与存活验证**：`edge_daemon` 收到 `SIGTERM` 后先优雅停止 `edge_vision`（释放 V4L2/MPP），再发送 magic close `'V'` 并退出码 `0`；随后静置 18s+ 及拉取证据全程板端在线，0 误重启。

---

## 四、 AICR 自审查（按「严重程度 × 置信度」分级）

| 维度 | 审查发现 | 严重程度 × 置信度 | 处理结论 |
| :--- | :--- | :--- | :--- |
| 1. 并发与生命周期 | `edge_daemon` 单线程 `epoll + signalfd` 统一事件循环无异步信号竞态；`fork` 子进程前恢复原始信号掩码；`/dev/watchdog` 以 `O_CLOEXEC` 打开避免泄露到 `edge_vision` 子进程。 | 无高风险问题 | 通过（TSan 14/14 PASS） |
| 2. 资源泄漏 | 全程 29s CSV 显示 `daemon_fds` 恒定 9、`worker_fds` 恒定 75；`daemon_rss_kb` 首次 `blackbox_capture` 后从 832 KB 升至 1732 KB 并稳定不变（glibc arena/stdio 一次性预热，非单调泄漏）。 | 低严重 × 高置信 | 持续观察（后续长时拷机确认） |
| 3. 热路径性能 | 200 ms epoll tick 下仅读 2 个 sysfs 节点与 `/proc` 状态，WDT 按 1000 ms 节流 `ioctl`，不触碰视频零拷贝热路径。 | 无问题 | 通过 |
| 4. 异常恢复 | (a) `SIGSTOP` 冻结场景中 `tel_snap.fps` 保留旧值直至 `hb_age >= 5000ms` 才触发 `hb_stale`，导致 CSV `hang_ms` 列在冻结前 4s 为 0（不影响 5022ms 精准触发）；(b) 当前连续假死每次拉起新 worker 均恢复喂狗，尚未提供“连续 N 次自愈失败后彻底停喂触发整机硬复位”的策略开关。 | (a) 低严重 × 高置信；(b) 中严重 × 低置信 | (a) 后续可在 CSV 增列 `hb_age_ms`；(b) 交负责人裁决是否需在 Step 3.2/收尾阶段增加显式硬复位阈值开关 |
| 5. 规范一致性 | `ipc_schema.h` 零改动；未引入 `Robust Mutex`/裸 `Core Dump`/套娃守护/`libcurl`/`OpenSSL`/`ALSA`；安全扫描无内网 IP、SSH 别名、密钥或凭据。 | 无问题 | 通过 |
