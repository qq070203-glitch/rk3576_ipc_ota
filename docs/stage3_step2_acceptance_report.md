# 阶段三 · Step 3.2 验收报告与 AICR 自审查（`rk3576_ipc_ota`）

> **日期**：2026-12-24  
> **仓库与分支**：`rk3576_ipc_ota` 分支 `feat/stage3-step2-ota-ab-rollback`（基于 Step 3.1 `d88176f`）  
> **ABI 守恒**：`include/ipc_schema.h` 零修改（ABI v2.0 `0x00020000U`，与 `rk3576_edge_vision` `c5c33d7` 逐字节一致；原 `9359392` 已在公开前历史清理中折叠）  
> **测试硬件与依赖**：FriendlyElec NanoPi M5（RK3576, Linux 6.1.141 aarch64, GCC 13.3.0, `libcurl 8.5.0`, `OpenSSL 3.0.13`, `bsdiff/bspatch 4.3-23`）

---

## 一、 改动清单

| 文件 | 变更说明 |
| :--- | :--- |
| `include/ota_crypto_net.h` / `src/ota_crypto_net.c` | 新增应用层 OTA 传输、验签与差分模块：`ota_download_resume()`（`libcurl` HTTPS + `CURLOPT_RESUME_FROM_LARGE` Range 断点续传 + `.part` `fsync` + `rename` + 父目录 `fsync`）、`ota_verify_ed25519_file()`（OpenSSL 3.0 `EVP_DigestVerify` Ed25519 验签）、`ota_verify_artifact_strict()`（SHA-256 + Ed25519 联合校验，失败立刻 `unlink()` 丢弃并输出 `[ota-audit]` 审计日志）、`ota_apply_bspatch()`（`fork+execvp("bspatch")` 无 shell 注入风险）、`ota_stage_verified_update()`（端到端验证后原子写入非激活槽位）。未编译 `HAVE_CURL`/`HAVE_OPENSSL` 时明确返回 `-ENOTSUP`，拒绝静默降级。 |
| `include/ota_manager.h` / `src/ota_manager.c` | 在 `ota_commit_staged()` 中记录并打印 `CLOCK_MONOTONIC` 双 `fsync` 原子切换耗时（`dual_fsync_switch_us`）；新增 `ota_on_trial_timeout()` 支持 30s 试用窗超时未健康时立即触发原子回滚与拉黑。 |
| `src/edge_daemon.c` | 在 `epoll + signalfd` 主循环中补强 30s OTA 试用期超时兜底回滚路径（`trial_el_sec >= trial_window_sec && trial_healthy_ticks < 2`），回滚前落盘 `rollback_*.json` 并优雅停止旧子进程后切回旧槽位。 |
| `src/ota_cli.c` | 新增 `download`、`verify`、`patch-stage`、`full-update` 子命令，打通 HTTPS Range 下载 → `bspatch` 合成 → `SHA-256` + `Ed25519` 验签 → 原子 stage 通知 `edge_daemon` 切槽全流程。 |
| `src/test_ipc_ota.c` | 扩充 4 项单测（14 → 18 项）：Ed25519 真验签与篡改/伪签/错公钥拦截丢弃、`bsdiff/bspatch` 增量合成与验签切槽、`libcurl` 本地 TLS HTTPS + `HTTP 206` Range 续传、30s 试用期超时强制回滚与黑名单。 |
| `CMakeLists.txt` | 将 `src/ota_crypto_net.c` 编入 `ipc_ota_core`，开启 `-DENABLE_CURL=ON -DENABLE_OPENSSL=ON` 全链路编译。 |

---

## 二、 目标指标对照表（事前申报 vs 实测）

![Stage 3 Live Fault-Injection Timelines](assets/stage3_wdt_and_ota_timelines.svg)

| 指标项 | 事前申报目标值 | 实测结果 | 判定 | 证据位置 |
| :--- | :--- | :--- | :--- | :--- |
| HTTPS Range 断点续传恢复成功率 | 100%（`.part` 断点触发 `HTTP 206` 续传且 `SHA-256` 100% 匹配） | 板端预写 1,079 / 2,158 B（50%）`.part` 后经 TLS HTTPS 续传返回 `HTTP 206`（`resumed=1079B range_used=1`），合成产物 `SHA-256` 100% 一致；单测 256 KB 载荷从 100 KB 续传 100% 一致 | PASS | `bench_logs/stage3_step2_acceptance/01_https_srv.log`、`04_ota_audit_and_ctl.log`、`test_ipc_ota` #17 |
| 坏包 / 假签名 / 黑名单拦截率 | 100%（篡改/假签名/黑名单 100% 拦截丢弃并记审计日志，0 误切槽） | 伪造 Ed25519 签名（翻转 1 字节）经 `SHA-256` 通过后被 Ed25519 拦截并立即 `unlink` 丢弃（`FORGED_SIG_RC=4`），`current` 保持 `slot_a`；黑名单版本二次升级被拒（`BLACKLIST_REJECT_RC=2`）；单测覆盖篡改字节、错公钥、伪签名、错 SHA 全部 100% 拦截 | PASS | `04_ota_audit_and_ctl.log`、`test_ipc_ota` #15/#16 |
| `bsdiff/bspatch` 增量合成与原子切换双 `fsync` 耗时 | 合成产物 `SHA-256` + `Ed25519` 100% 匹配；双 `fsync` 原子切换 <= 50 ms | `slot_a/app`（780 KB）→ `v2.0.0-bad`（70 KB）差分补丁仅 2,158 B，`bspatch` 合成后 `SHA-256` + `Ed25519` 100% 通过；板端真机双 `fsync` 原子切换耗时 **33.67 ms**（单测 29.83 ms / 35.40 ms），全部 <= 50 ms | PASS | `01_artifacts_sizes.txt`、`02_daemon_ota.log` |
| 30s 业务健康回滚触发与恢复耗时 | 坏版本崩溃 <= 5 s 回滚恢复；假死 <= 20 s（30s 窗内）回滚；双份 CRC32 单份损坏 100% 自动修复 | `v2.0.0-bad` 切至 `slot_b` 后 3/3 崩溃（exit 42，退避 100/200/400 ms），**~1.2 s** 内落盘 `rollback_1664240_2.0.0-bad.json`（49 条 KPI）、原子回滚 `current -> slot_a`、拉黑 `2.0.0-bad`，~2 s 内拉起 `slot_a` 真实 `rk3576_edge_vision` 恢复 `~6.0 FPS` 与双核 RKNN；破坏 `ota_state.a.bin` 后 100% 从 B 份自动修复；单测验证 30s 超时强制回滚 | PASS | `02_daemon_ota.log`、`04_ota_audit_and_ctl.log`、`05_rollback_incident.txt`、`test_ipc_ota` #7/#18 |
| 宿主机与板端编译 / Sanitizer 通过率 | `ENABLE_CURL=ON` + `ENABLE_OPENSSL=ON` + `-Wall -Wextra -Werror` 0 告警；单测 & Sanitizer 100% PASS | 宿主机 Release / ASan+UBSan / TSan（`setarch -R`）全部 0 告警 **18/18 PASS**；板端 ARM64 GCC 13.3.0 0 告警 **18/18 PASS**；板端全程 20s CSV `daemon_fds` 恒定 9、`daemon_rss_kb` 稳态 1.69 MB，`/dev/watchdog` `feeds=21 errs=0` 写 `'V'` 安全退出 0 误重启 | PASS | `03_ota_metrics.csv`、`06_wdt_survival.txt` |

---

## 三、 AICR 自审查（按「严重程度 × 置信度」分级）

| 维度 | 审查发现 | 严重程度 × 置信度 | 处理结论 |
| :--- | :--- | :--- | :--- |
| 1. 并发与生命周期 | `ota_apply_bspatch()` 使用 `fork()+execvp()` 直接传参，避免 `system()` 命令注入；`libcurl` 设置 `CURLOPT_NOSIGNAL=1L` 避免多线程/信号冲突；`edge_daemon` 切槽前严格 `SIGTERM(3s)->SIGKILL->waitpid` 释放 V4L2/MPP 句柄（零 `EBUSY`）。 | 无高风险问题 | 通过（TSan 18/18 PASS） |
| 2. 资源泄漏 | `EVP_PKEY`、`EVP_MD_CTX`、`CURL*`、临时堆缓冲与所有 `FILE*`/`fd` 在成功与全部错误路径均成对释放；板端 CSV 全程 `daemon_fds=9` 零增长，`ASan/LSan` 0 字节泄漏。 | 无问题 | 通过（ASan/UBSan 18/18 PASS） |
| 3. 热路径性能 | OTA 下载、差分合成与 Ed25519 验签全在独立 `ota_cli` 进程与非激活槽位完成，不阻塞 `edge_vision` 视频热路径与 `edge_daemon` 200 ms 看门狗事件循环；真正切换窗口仅 33.67 ms。 | 无问题 | 通过 |
| 4. 异常恢复 | (a) `ota_verify_ed25519_file()` 一次性读入完整文件做 Ed25519 验签（OpenSSL Ed25519 协议要求 one-shot），已设 64 MB 上限防 OOM，适用于应用层二进制（当前 < 2 MB）；(b) 当前验证的是单次双份状态文件破坏恢复，20 次连续物理拔电源压测按看板计划归入收尾 5 组混沌压测统一执行。 | (a) 低严重 × 高置信；(b) 中严重 × 高置信（已规划） | (a) 满足应用层 OTA 定位；(b) 归入收尾混沌压测清单 |
| 5. 规范一致性 | 严守应用层 A/B 槽位，未触碰 U-Boot/Rootfs；全用 `libcurl` + `OpenSSL` + `bsdiff/bspatch` 行业标准库，无手写 TCP 续传或自研加密；`ipc_schema.h` 零改动；安全扫描无内网 IP、SSH 别名、密钥或凭据。 | 无问题 | 通过 |
