# er6-installer 精简后隔离回归测试（无语音、无网页）

`test_installer.c` 用最小 ESP-IDF 桩编译并执行**真实** `main/main.c`（复制到隔离临时目录，不含 `wifi_secret.local.h`）；不含 HTTP/语音桩/依赖。

## 运行

```bash
bash host_test/run_tests.sh
```

- 需要 `gcc`、`pthread`、`timeout`、`grep`。先跑 `check_pure_ap.sh` 静态守卫，再编译运行。
- 假车机 shell 绑定 `127.0.0.1:4445` 或 `:4444`（T04），当前 WSL root 可绑定低端口；非 root 且 `ip_unprivileged_port_start=1024` 时 T03/T04/T05 的假 shell 会绑定失败。
- 仅主机桩模拟；不连接 ESP32、串口、车机或外部网络；不刷写。

## 覆盖（88 项断言，含 T07 启动 LED 故障注入）

- 静态守卫 `check_pure_ap.sh`：`main.c` 禁含 `wifi_secret/STA_*/WIFI_MODE_APSTA/WIFI_IF_STA/esp_wifi_connect/esp_wifi_disconnect/esp_netif_create_default_wifi_sta/nvs_*/esp_http_server/httpd_*/web_start/h_*/devlog_vprintf/status_cache/s_cache_/s_action_q/car_action/i2s_/audio_init/audio_task/prompt_post/PROMPT_/snd_/index_html/driver/i2s_std.h/REMOTE_UNKNOWN/REMOTE_VERIFY` 等；`main/CMakeLists.txt` 禁含 `EMBED_FILES/index.html/audio/esp_http_server/esp_driver_i2s/nvs_flash`；禁存在 `main/index.html`、`main/audio`、`voice`、`wifi_secret.local.h.example`；必须含 `WIFI_MODE_AP/WIFI_IF_AP/esp_netif_create_default_wifi_ap/ER6-Setup/192.168.4.1/led_task/installer_task/er6_log_esp_start_console`。
- T01 `OP_INSTALL` 单门重入拒绝 + 真实 `installer_task` 在门被占时只记一次 deferred、不触碰 AP/Wi-Fi 状态，释放后恢复并再次进入延迟；退出释放门。
- T02 `app_main` 桩运行时：只 `WIFI_MODE_AP` / `WIFI_IF_AP`、AP netif、无 STA netif、零 `esp_wifi_connect/disconnect`、AP 事件注册一次、Wi-Fi start、LED strip 初始化一次、`er6_log_esp_start_console` 调用一次；精确创建 2 个应用任务（led/installer）；串口日志有 pure-AP init、installer created、`boot metrics: free_heap=200000 tasks=3`（桩值，仅证明日志路径）。
- T03 AP 客户端 4445 路径：DHCP 租约 MAC 匹配→4445 探测→上传失败 fails=1、LED_FAULT、未写成功日志、门释放。
- T04 AP 4444 一次性路径：无 4445 时直连 4444 并直接进入 `install_on_socket`，失败后 LED_FAULT/无成功日志/门释放；4444 不被当持久查询口。
- T05 已安装/step4 完成判定：`install_verify_ok` 接受 v8、v9 自升级、拒绝 v7/disabled/hold/缺 hold 结果；真实且 `installer_attempt`：合法已装→DONE/LED_DONE/finish_normal；timer disabled、`.update-hold`、`.ro-restore-failed` → STOP/LED_FAULT/无成功日志。
- T06 LED I/O（像素/refresh）、AP_START/AP_STOP 事件状态、DHCP lease 缺失/0 IP/无客户端错误路径。
- 持久日志核心另由既有 `work/flashlog-c-tests/run_all_host_tests.sh` 对当前 `er6_log.c/er6_privacy.c` 跑：1190 checks、0 failures；差分/fuzz/golden 全通过。UART/Flash 实际硬件读写未在本轮验证。

## 22:44 精简基线结果（历史；当前 T07 结果见末尾）

- `bash host_test/run_tests.sh`：`TRIMMED_STATIC_CHECKS=PASS`，**CHECKS=66 FAILS=0，test_exit=0**；见 `results/test-output.txt`。
- ASan/UBSan：**66/0，SAN_RC=0**，运行时 stderr 空；见 `results/asan-test-output.txt`、`results/asan-runtime-stderr.txt`。
- 仅主机桩/隔离测试；本轮未刷写 ESP32/COM7、未连接车机/实车。


### T07 启动 LED 故障注入（2026-12-23）

覆盖 LED 创建、清屏、像素写入、刷新失败、LED 任务和安装任务创建失败，以及不再提示已移除网页。断言启动故障进入 LED_FAULT、记录串口/持久错误，LED 失败阻止 AP/安装启动、无成功日志。现有完整回归 88/88；ASan/UBSan 88/88、运行 stderr 空。结果文件 `results/boot-ledfix-test-output.txt`、`results/boot-ledfix-asan-output.txt`、`results/boot-ledfix-asan-stderr.txt`。

后续状态（2026-12-23 23:00）：该构建已刷写 COM7 并通过串口启动验证；主机测试仍为隔离模拟，不代表实车或物理 LED 目视验证。见顶层 README。
