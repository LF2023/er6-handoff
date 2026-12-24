# er6-installer 精简后隔离回归测试（无语音、无网页）

`test_installer.c` 用最小 ESP-IDF 桩编译并执行**真实** `main/main.c`（复制到隔离临时目录，不含 `wifi_secret.local.h`）；不含 HTTP/语音桩/依赖。

## 运行

```bash
bash host_test/run_tests.sh
```

- 需要 `gcc`、`pthread`、`timeout`、`grep`。先跑 `check_pure_ap.sh` 静态守卫，再编译运行。
- 假车机 shell 绑定 `127.0.0.1:4445` 或 `:4444`（T05/T08–T14），当前 WSL root 可绑定低端口；非 root 且 `ip_unprivileged_port_start=1024` 时这些假 shell 会绑定失败。
- 仅主机桩模拟；不连接 ESP32、串口、车机或外部网络；不刷写。

## 当前覆盖（337 项断言，2026-12-24 00:30 拆除安装门后）

- 静态守卫 `check_pure_ap.sh`：`main.c` 禁含 `wifi_secret/STA_*/WIFI_MODE_APSTA/WIFI_IF_STA/esp_wifi_connect/esp_wifi_disconnect/esp_netif_create_default_wifi_sta/nvs_*/esp_http_server/httpd_*/web_start/h_*/devlog_vprintf/status_cache/s_cache_/s_action_q/car_action/i2s_/audio_init/audio_task/prompt_post/PROMPT_/snd_/index_html/driver/i2s_std.h/REMOTE_UNKNOWN/REMOTE_VERIFY` 等；`main/CMakeLists.txt` 禁含 `EMBED_FILES/index.html/audio/esp_http_server/esp_driver_i2s/nvs_flash`；禁存在 `main/index.html`、`main/audio`、`voice`、`wifi_secret.local.h.example`；必须含 `WIFI_MODE_AP/WIFI_IF_AP/esp_netif_create_default_wifi_ap/ER6-Setup/192.168.4.1/led_task/installer_task/er6_log_esp_start_console`。
- T01 `OP_INSTALL` 单门重入拒绝 + 真实 `installer_task` 在门被占时只记一次 deferred、不触碰 AP/Wi-Fi 状态，释放后恢复并再次进入延迟；退出释放门。
- T02 `app_main` 桩运行时：只 `WIFI_MODE_AP` / `WIFI_IF_AP`、AP netif、无 STA netif、零 `esp_wifi_connect/disconnect`、AP 事件注册一次、Wi-Fi start、LED strip 初始化一次、`er6_log_esp_start_console` 调用一次；精确创建 2 个应用任务（led/installer）；串口日志有 pure-AP init、installer created、`boot metrics: free_heap=200000 tasks=3`（桩值，仅证明日志路径）。
- T03 只读兼容矩阵：19 个 UID/HOST/ARCH/KREL/KVER/AUTOVER/timer/bt/hold/ro-fail/tx/rescue/root ro/空间/SYSUNIT/v7 hash 破坏项与 6 个能力项/缺字段均拒绝。
- T04 严格后验矩阵：version 7、timer disabled/inactive、hold、ro-fail、rescue upgrading、recovery inactive、root rw 都拒绝；v9 只接受 updater-ab state 也=9；解析 AU_RC 行边界与畸形。
- T05 4445 正确完成（success、上传/step3 各一次、重复调用不重装）；T08 4444 one-shot 正确完成；T09 不兼容零写入；T10 断线 UNKNOWN；T11 超时后远端仍在运行；T12 重启仍 UNKNOWN；T13 版本不匹配/根恢复失败；T14 UNKNOWN 落盘失败禁写。完整夹具见下文 23:24 节。
- T06 LED I/O（像素/refresh）、AP_START/AP_STOP 事件状态、DHCP lease 缺失/0 IP/无客户端错误路径。
- 持久日志核心另由既有 `work/flashlog-c-tests/run_all_host_tests.sh` 对当前 `er6_log.c/er6_privacy.c` 跑：1190 checks、0 failures；差分/fuzz/golden 全通过。UART/Flash 实际硬件读写未在本轮验证。
- T21 严格验收加固：TX_PENDING/TX_LOCK=1、BT_ACTIVE=inactive、TIMER_ENABLED=active（非精确 enabled）拒绝；缺 TX_PENDING/BT_ACTIVE → STRICT_UNKNOWN；v8 TX=1 → BLOCKED_UPGRADING；ARTIFACTS=4 / RESCUEDIR=0 → BLOCKED_INCOMPLETE；四态 LED 名称映射。
- T22 统一验收：AU_RC=0 后 ENTRY presence=ARTIFACTS 4 → FAILED（非成功）；后置 TX_PENDING=1 → FAILED/BLOCKED_UPGRADING；后置缺 BT_ACTIVE → UNKNOWN；恢复先因 ENTRY presence 缺证据保持 UNKNOWN（等待 60ms 仍不解除、step3/上传不增加），补全后才成功并点 GREEN_SOLID；UART+Flash 双写 ER6_SIGNAL=SUCCESS/GREEN_SOLID/manual=none。
- T23 成功必须能驱动绿灯：`led_strip_refresh` 在 GREEN_SOLID 帧失败 → UNKNOWN/RED_SOLID、无 SUCCESS 标记、不 finish_normal、step3 仍 1；驱动恢复后只读恢复通过 → SUCCESS/GREEN_SOLID。
- LED 锁从 `portMUX` 改为 `xSemaphoreCreateMutex` 串行化驱动调用（避免在临界区里调可能阻塞的 led_strip_refresh）；主机 `stubs/freertos/semphr.h` 新增最小桩。
- T27 成功发布时序：success 标记写入时 LED 仍为 WORK 且 finish_normal 尚未调用；封存后 GREEN_SOLID 失败→追加 UNKNOWN/led-success 撤销、无 UART 成功；success 标记失败→UNKNOWN/success-persist、不 finish。
- 2026-12-24 00:30 拆除安装门：T24（厂家授权门）、T25（签名清单完整性）、T26（UNKNOWN target/txn 绑定）随门一并删除；T27 保留。

## 22:44 精简基线结果（历史；当前 T07 结果见末尾）

- `bash host_test/run_tests.sh`：`TRIMMED_STATIC_CHECKS=PASS`，**CHECKS=66 FAILS=0，test_exit=0**；见 `results/test-output.txt`。
- ASan/UBSan：**66/0，SAN_RC=0**，运行时 stderr 空；见 `results/asan-test-output.txt`、`results/asan-runtime-stderr.txt`。
- 仅主机桩/隔离测试；本轮未刷写 ESP32/COM7、未连接车机/实车。


### T07 启动 LED 故障注入（2026-12-23）

覆盖 LED 创建、清屏、像素写入、刷新失败、LED 任务和安装任务创建失败，以及不再提示已移除网页。断言启动故障进入 LED_FAULT、记录串口/持久错误，LED 失败阻止 AP/安装启动、无成功日志。现有完整回归 88/88；ASan/UBSan 88/88、运行 stderr 空。结果文件 `results/boot-ledfix-test-output.txt`、`results/boot-ledfix-asan-output.txt`、`results/boot-ledfix-asan-stderr.txt`。

后续状态（2026-12-23 23:00）：该构建已刷写 COM7 并通过串口启动验证；主机测试仍为隔离模拟，不代表实车或物理 LED 目视验证。见顶层 README。

### 2026-12-23 23:24 超时隔离与兼容性验收（本地模拟）

- 当前 `bash host_test/run_tests.sh`：**`CHECKS=194 FAILS=0 test_exit=0`**；结果 `results/compat-test-output.txt`；ASan/UBSan **194/0，SAN_RC=0**、stderr 0 字节，结果 `results/compat-asan-output.txt`、`compat-asan-stderr.txt`。
- 假 shell 支持 `STATE_PROBE_MARKER`、`CAPS_PROBE_MARKER`、`__AU0..3__`、上传 echo 计数；脚本化 step3 行为：0=AU_RC=0、1=AU_RC=1、2=收到 step3 即 close、3=hold 300ms（客户端 step3 超时设 150ms）、4=缺 AU_RC。
- T10 执行中断线：UNKNOWN/LED_FAULT/不 finish_normal/step3=1；随后只读严格验收成功，step3 与上传仍为 1。
- T11 超时后任务仍在运行：150ms 超时后 UNKNOWN，300ms 后“远端完成”；只读 `installer_recovery_attempt()` 成功，不重发 step3。
- T12 设备重启：stub `g_prev_install_state=ER6_PREV_INSTALL_UNKNOWN`，app_main 读旧状态→s_unknown_hold、LED_FAULT、Flash 记 UNKNOWN；任务只读探测，step3=0、上传=0。
- T13 版本不匹配 / 根还原失败：AU_RC=0 后仍因版/兼容条件或 RORESTORE 失败 → FAILED，不 finish_normal。T14 无法写 UNKNOWN 时 step3=0。
- T01/T02/T06/T07 保留并适配。`check_pure_ap.sh` 静态守卫 PASS。以上仅主机桩/回环模拟；UART/Flash 真实硬件读写、真实 4445 命令长度/时序、实车均未验证。未刷写、未发布。


### 2026-12-23 23:34 独立复审后最终覆盖

- 主回归 **194/194 PASS**（普通与 ASan/UBSan，0 stderr）；结果 `results/compat-test-output.txt` / `compat-asan-output.txt`。新增：ABLINE 缺失/畸形/非 canonical v8 seed 拒绝、UPDATESTATE=failed 不当作已静止、extra 兼容矩阵、严格 identity 负例、缺字段→UNKNOWN、finish_normal 失败→不 LED_DONE。
- **真实日志层持久化测试 15/15 PASS（普通+ASan，0 stderr）**：`host_test/test_log_persist.c` 直接 `#include` 真实 `main/er6_log_esp.c` 并链接 `er6_log.c`、`er6_privacy.c`，用 24KiB 模拟 esp_partition。跑 `bash host_test/run_persist_tests.sh`。覆盖：NONE/NOT_EXECUTED/UNKNOWN、CLEAR 拒绝且 Flash 不变、重启用 actual scan 仍 UNKNOWN、carry-window、SUCCESS/NORMAL 封存、最新记录 header 位翻转→UNKNOWN。结果 `results/compat-persist-output.txt` / `compat-persist-asan-output.txt`。


### 2026-12-23 23:46 统一安装入口状态判定（新增 81 断言）

- `bash host_test/run_tests.sh` → `TRIMMED_STATIC_CHECKS=PASS`，**CHECKS=275 FAILS=0，test_exit=0**；ASan/UBSan **275/0，SAN_RC=0**、stderr 0；持久日志回归仍 15/15。结果 `results/entrystate-test-output.txt`、`entrystate-asan-output.txt`、`entrystate-asan-stderr.txt`、`entrystate-persist-output.txt`。
- 假 shell 新增 `ENTRY_PROBE_MARKER` 应答；state/presence fixtures 增加 `AVFILE ARTIFACTS RESCUEDIR ABFILE` 与 `make_not_installed_state`。
- T17 纯分类矩阵：NOT_INSTALLED / V7_HEALTHY / V8_PLUS_HEALTHY（v8 与 v9），以及 BLOCKED_VERSION_UNKNOWN、BLOCKED_INCOMPLETE、BLOCKED_UPGRADING、BLOCKED_TIMEOUT_UNCONFIRMED、BLOCKED_CONFIG_MISMATCH 的全部主路径；缺 state/presence/UID、版本畸形、旧版本、B 哈希损坏、残留、AB 缺失、rescue 升级中、TX pending/lock、timeout 覆盖健康状态、v8 hold/根 rw/ABLINE 畸形、not-installed 不能绕过身份。
- T18 未安装：完整 4445 入口 → `ER6_ENTRY_STATE=NOT_INSTALLED`、`ER6_ENTRY_DECISION=REFUSE_FRESH_UNSUPPORTED`、日志含“暂不支持首次安装”；STOP / NOT_EXECUTED / LED_FAULT，step3/上传/CAPS/EXTRA 全 0，无成功封存。
- T19 阻断矩阵（真实 `installer_attempt`）：版本空、B1 损坏、RESCUE_STATE=upgrading、timer disabled（gate）、CAPS 缺 curl（gate）、GUARDCONFLICT（gate）、DATA_AVAIL_KB=65535（gate）、v8 HOLD=1 → 一律 STOP/NOT_EXECUTED、零写入、原因入日志。
- T20 健康 v8/v9：DONE/SUCCESS/LED_DONE；`ER6_ENTRY_STATE=V8_PLUS_HEALTHY`、`ER6_ENTRY_DECISION=SKIP_HEALTHY`；step3=0、上传=0、CAPS/EXTRA=0、统一成功封存一次；v9 同样只跳过不降级。
- 静态守卫新增：新分类器/gate/decision 标志必须在；`result = install_autoupdate(s);` 恰好一处（唯一可执行分支只从 gate 后进入）。T05/T09 增补分类日志断言。
- 本轮仅主机桩/回环 + ESP-IDF 交叉编译；未刷写 COM7/ESP32、未连接车机/实车、未发布。


### 2026-12-23 23:58 严格验收/LED 语义/时间隔离回归（本地模拟）

- 普通 `bash host_test/run_tests.sh` → `TRIMMED_STATIC_CHECKS=PASS`，**CHECKS=319 FAILS=0，test_exit=0**；ASan/UBSan **319/0，SAN_RC=0**，stderr 0；`run_persist_tests.sh` **17/17**（新增 2 条真实 Flash 层 `ER6_SIGNAL` 文本保留断言）。结果：`results/acceptance-test-output.txt`、`acceptance-test-stderr.txt`（仅既有 8 条警告）、`acceptance-asan-output.txt`、`acceptance-asan-stderr.txt`、`acceptance-asan-compiler-warnings.txt`、`acceptance-persist-output.txt`、`acceptance-persist-stderr.txt`。
- 新增 T21（strict 补 TX/BT/精确 timer/缺字段/v8 产物 5 件与 RESCUEDIR）、T22（post-install 与 recovery 共用 STATE+ENTRY `install_acceptance_eval`；缺 presence 不成功；等待时间不解除 UNKNOWN；双日志断言）、T23（成功帧 LED 推送失败不报 SUCCESS；修复后只读恢复）。T05/T11/T12 增 `ER6_SIGNAL`、GREEN_SOLID 实际 RGB(0,128,0) 和 RED_SOLID 断言。
- `check_pure_ap.sh` 增：LED_ISOLATED/GREEN_SOLID/RED_SOLID/GREEN_BLINK/RED_BLINK、install_acceptance_eval、install_state_hold、install_state_signal_log、ER6_SIGNAL 格式、TX/BT、led-success 必在；`done_cleared` 禁在（旧“成功即灭灯”已删除）；`install_acceptance_eval(` 至少 3 处（定义+后验+恢复）；`led_publish(LED_DONE) != ESP_OK` 恰好 1 处。
- 假 shell 支持 `car_exec_locked(ENTRY_PROBE_CMD)`（`__ER6_END__` 路径）并新增主机 semphr 桩；reset_runtime_state 模拟已自检通过的 LED 及新 mutex。
- 全部为隔离主机桩/回环；未刷写、未连车机、未改 NVS/日志历史。报告见 `C:\WebDAV\ER6-AliOS\ACCEPTANCE-HARDENING-20261223.md`。


### 2026-12-24 00:10 复审三项修复回归（本地模拟）

- 普通 `bash host_test/run_tests.sh` → `TRIMMED_STATIC_CHECKS=PASS`，**CHECKS=401 FAILS=0，test_exit=0**；ASan/UBSan **401/0**，stderr 0；`run_persist_tests.sh` **22/22**。结果 `results/reviewfix-test-output.txt`、`reviewfix-test-stderr.txt`（仅既有 8 条 warning）、`reviewfix-asan-output.txt`、`reviewfix-asan-stderr.txt`（0 B）、`reviewfix-asan-compiler-warnings.txt`、`reviewfix-persist-output.txt`、`reviewfix-persist-stderr.txt`（0 B）。
- 主机 fixture 默认注入模拟厂家授权回执 + v8 签名清单证据；T24–T27 分别清空/篡改验证门控。生产源码默认二者为 `{0}`，没有写入路径 → fail-closed。
- 假 shell 在 ENTRY 回应自动追加 `TXN=<s_install_txn>`；新增 `esp_random` 最小桩、`er6_log_esp_previous_unknown_binding()` stub、`g_fail_led_after_success_mark`/`g_fail_success_mark`/success-mark 钩子用于时序断言。
- 持久日志测试新增：无绑定 UNKNOWN 读不到 binding、写入 `ER6_TXN_BINDING` 后精确回读、重启发实际 Flash 仍能读回、SUCCESS 标记未封存（power loss）→ previous state UNKNOWN。
- 完整报告 `C:\WebDAV\ER6-AliOS\REVIEW-FIX-20261224.md`；全部为隔离模拟，未刷写/未连实车。

### 2026-12-24 00:30 拆除安装门回归（本地模拟）

- 普通 `bash host_test/run_tests.sh` → `TRIMMED_STATIC_CHECKS=PASS`，**CHECKS=337 FAILS=0，test_exit=0**；ASan/UBSan **337/0**，stderr 0；`run_persist_tests.sh` **19/19**。结果 `results/gateremoval-test-output.txt`、`gateremoval-test-stderr.txt`（6,814 B，仅既有 warning）、`gateremoval-asan-output.txt`、`gateremoval-asan-stderr.txt`（0 B）、`gateremoval-asan-compiler-warnings.txt`、`gateremoval-persist-output.txt`、`gateremoval-persist-stderr.txt`（0 B）。
- `check_pure_ap.sh`：被拆符号（BLOCKED_AUTHORIZATION_UNVERIFIED / BLOCKED_INTEGRITY_UNVERIFIED / install_authorization_eval / install_signed_manifest_eval / install_acceptance_positive_gate_eval / ER6_TXN_BINDING / install_txn_new / er6_log_esp_previous_unknown_binding / ER6_AUTH_EVIDENCE= / ER6_INTEGRITY_EVIDENCE= / s_vendor_auth_evidence / s_integrity_evidence / esp_random.h / .er6-installer-txn / p TXN）禁现在 main.c；`led-preflight`、`ER6_INSTALL_STATE=SUCCESS %s`、`finish_normal` 行早于 `led_publish(LED_DONE)` 行仍必须满足；`install_state_mark(INSTALL_STATE_SUCCESS` 仍禁。
- 测试改动：删 T24–T26 及授权/清单 fixture、binding stub（`g_prev_binding_*`、`er6_log_esp_previous_unknown_binding`）、`esp_random` 桩、假 shell `TXN=` 回应、T05 AUTH/INTEGRITY 日志断言、T20 `manifest_version` 行；保留 T27、T05/T16“封存前不显示成功”断言、T23 `led-preflight`；`test_log_persist.c` 删 3 条 binding 断言（22→19），保留未封存 SUCCESS 断电→UNKNOWN。
- 报告 `C:\WebDAV\ER6-AliOS\GATE-REMOVAL-20261224.md`；未刷写/未连实车。


### 2026-12-24 15:00–15:45 `cmd_wait` 双分号 / `CAPS` command -v / LED 线序修复回归（本地模拟）

- 新增 `host_test/check_cmd_syntax.py`（`run_tests.sh` 调用）：按 `cmd_wait` 实拼法（去尾 `;` 后 `; echo <marker>\n`）对 5 个探针宏 + step0–3 字符串做真实 `sh -n`，对 5 个只读探针实际执行并要求 marker 必出；守 `cmd_wait` 去尾分号逻辑与 `CAPS_PROBE_CMD` 的 `have()` 兜底（禁止裸 `command -v "$x"`）。`CMD_SYNTAX_CHECKS=PASS`（修前 5 探针全部 `;;` 语法错、无 marker）。
- 普通 `bash host_test/run_tests.sh` → `TRIMMED_STATIC_CHECKS=PASS`、`CMD_SYNTAX_CHECKS=PASS`，**CHECKS=338 FAILS=0，test_exit=0**；ASan/UBSan **338/0**（stderr 0 B）；`run_persist_tests.sh` **19/19**。结果 `results/cmdwaitfix-test-output.txt`、`cmdwaitfix-test-stderr.txt`（6,814 B，仅既有 warning）、`cmdwaitfix-asan-output.txt`、`cmdwaitfix-asan-stderr.txt`（0 B）、`cmdwaitfix-asan-compiler-warnings.txt`、`cmdwaitfix-persist-output.txt`、`cmdwaitfix-persist-stderr.txt`（0 B）。
- 新增 T06 断言 `g_last_led_format == LED_STRIP_COLOR_COMPONENT_FMT_RGB`（stub `led_strip.h` 增 RGB=1）；338 = 旧 337 + 该断言。
- 报告：`C:\WebDAV\ER6-AliOS\PROGRESS.md` 2026-12-24 15:00 条目；diff `work/cmdwaitfix-changes.diff`；未刷写/未连实车。

### 2026-12-24 16:07–16:15 只读 HTTP / 全量预检诊断与复查回归

- 新增 `stubs/er6_web.h` 与 `er6_web_start` host stub；`test_installer.c` 更新 T02/T07 旧“无网页”断言，T19d/e 改为验证失败后仍只读跑完全部探针且零写入，新增 **T28**：RAM 原始 STATE/ENTRY/CAPS/EXTRA/EXTRA2 快照、逐项 `ER6_DIAG ... verdict`、`/api/status` 文本、`cmd_wait` 发送失败清陈旧响应、8192→**16384** 字节快照溢出显式 `diag_truncated`。
- `check_pure_ap.sh` 更新：仍禁止 main.c 直连 HTTP/旧网页与写端点；`er6_web.c` 必须恰有 4 个 `.method = HTTP_GET`，禁止 `HTTP_POST`/`/api/install` 等写标记；要求 `er6_web.c/.h`、`esp_http_server` CMake 依赖和诊断标记 `ER6_DIAG %s io=` 等。
- 最终结果：普通 `bash host_test/run_tests.sh` → `TRIMMED_STATIC_CHECKS=PASS`、`CMD_SYNTAX_CHECKS=PASS`，**CHECKS=352 FAILS=0、test_exit=0**；ASan/UBSan **352/0**（stderr 0B）；persist **19/19**（stderr 0B）。见 `results/rodiag-test-output.txt`、`rodiag-test-stderr.txt`（既有编译 warning 6,754B）、`rodiag-asan-output.txt`、`rodiag-asan-compiler-warnings.txt`、`rodiag-asan-stderr.txt`、`rodiag-persist-output.txt`、`rodiag-persist-stderr.txt`。
- 页面内嵌 JS 另用 Node 提取后 `node --check` 通过；ESP-IDF v5.5.7 固件构建 0 warning / 0 error，真机 PC HTTP 实测（GET 200 / POST 405 / /api/install 404）与手机浏览器显示、刷新、复制权限流程通过；实车未测。

