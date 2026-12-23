# er6-installer 主机并发回归测试

`test_op_mutex.c` 通过最小 ESP-IDF 桩编译并执行**真实** `main/main.c`（运行脚本先复制到隔离临时目录，不含 `wifi_secret.local.h`，测试中不会读取或打印真实 Wi-Fi 凭据）。

## 运行

在 WSL Ubuntu（或任意带 pthread 的 Linux）中，于固件源码根目录执行：

```bash
bash host_test/run_tests.sh
```

- 需要 `gcc`、`pthread`、`timeout`。
- 测试使用 `127.0.0.1:4445` 回环假车机 shell；当前 WSL 以 root 运行，绑定低端口通过。若改用非 root 且 `net.ipv4.ip_unprivileged_port_start=1024`，T04/T05/T08 的假 shell 绑定会失败（其余纯锁/HTTP 桩用例仍可运行，但脚本会以非零退出）。
- 仅主机桩模拟，不连接 ESP32、串口、车机或任何外部网络；不刷写固件。

## 覆盖（对应 P1 修复）

- T01 `op_try_begin` 原子竞争：200 轮 barrier 双线程竞争安装/Wi-Fi 权限，恰有一个成功；4 线程压力下任一时刻最多 1 个 owner。
- T02 安装持有 `OP_INSTALL`：`/api/sta`、`/api/carip`、`/api/log`、4 个并发重复 `/api/install` 立即 409 busy；Wi-Fi/NVS/探测计数与共享状态零变化；`/api/status` 仍 200 并显示安装中/忙碌缓存快照；`/api/devlog` 可用。
- T03 真实 `h_sta` 阻塞在 `esp_wifi_set_config` 持有 `OP_WIFI_CONFIG` 时启动真实 `installer_task`：安装任务只记录 deferred、不探测/不改 Wi-Fi/NVS/LED/失败计数，等待网络配置完成释放后才重新取得权限执行一次安装探测。
- T04 真实 `installer_task` 经回环假 shell 走到上传步骤失败：失败计数 1、LED=FAULT、未写成功日志，`OP_INSTALL` 已释放；随后 `/api/sta` 成功。
- T05 `/api/check` 对挂起假 shell：HTTP handler 立即返回；worker 超时后置 unknown（不把超时当结束），租约未确认时 `/api/sta`/`/api/install`/`/api/log` 立即 409 unknown 且零副作用，`/api/status` 200 显示未知；假车机锁释放后 verifier 清 unknown，随后 `/api/sta` 成功；`/api/sta` 中途 NVS 失败返回 500 后也释放并可再次成功。
- T06 自动重连门控：安装持有权限时重试定时器和 STA_START 均不调用 `esp_wifi_connect`，只置 pending；释放后仅执行一次；Wi-Fi 配置持有期间的自动重连也延迟。
- T07 各 handler 400/非法参数等早退路径均释放权限；空闲时 `/api/status`、`/api/log`、`/api/devlog` 正常。
- T08 `/api/carip` 持有权限时 `/api/sta`、`/api/install` 与安装权限申请均被拒绝且无副作用；活跃 `/api/check`（异步 worker 持 `OP_CAR_ACTION`）期间重复 `/api/install` 立即 409、无新增假 shell 连接，`/api/status` 立即 200 本地忙碌快照，h_action 回调在 60s 级命令完成前返回，随后超时响应送达并进入 unknown，verifier 确认后恢复。
- T09 重连竞争：3000 轮 barrier 对齐 owner `op_end` 与 `sta_retry_cb`，每轮必须恰 1 次 `esp_wifi_connect`、pending=0、gate free（验证原子 claim/pending，无漏唤醒）。
- T10 状态缓存：初始/缓存字段/忙碌状态下 `h_status` 均零 netif 调用，不清空/不取门；`status_cache_refresh_once` 取门执行并释放。
- T11 安装完成判定：合法 `A=8/T=enabled/ER6_NO_UPDATE_HOLD` 走 DONE；`T=disabled` 或 `ER6_UPDATE_HOLD` 走 STOP/LED_FAULT 且不写成功日志；`install_verify_ok` 接受 v9 自升级、拒绝 disabled/v7/hold/缺少 hold 结果。

## 限制

- 这是主机桩测试，不是 ESP-IDF 双核/中断/优先级/看门狗台架；异步 HTTP API 与车机 flock 探针消息用桩模拟（begin 分配副本、complete 回写响应；假 shell 返回 ER6_VERIFY_WEB_TASK 的锁状态），真实 ESP-IDF HTTP/async 套接字、Wi-Fi 事件时序、真实 4445 并行连接/flock 行为仍应在硬件/台架阶段验证。测试未直接执行安装成功 DONE、ro-restore-failed/三连失败 STOP，也未注入 async begin/队列失败、10 分钟隔离到期实测；这些路径由静态审查覆盖。
## 本轮运行结果（2026-12-23）

- WSL Ubuntu 24.04 / gcc 13.3.0：`bash host_test/run_tests.sh` → **CHECKS=154 FAILS=0，test_exit=0**；原始输出见 `results/test-output.txt`，编译器只有 main.c 原有的 strncpy 截断告警（存 `results/compiler-warnings.txt`）。
- ASan/UBSan 构建（`-O1 -g -fsanitize=address,undefined`）→ 同样 **CHECKS=154 FAILS=0，SAN_RC=0**、运行时 stderr 为空；见 `results/asan-test-output.txt`、`results/asan-runtime-stderr.txt`。
- 以上均为主机桩模拟；未连接或刷写 ESP32/COM7/车机。
