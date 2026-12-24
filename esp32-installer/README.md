# er6-installer — ESP32-S3 精简纯 AP 安装器（无语音、无网页服务）

2026-12-24 00:30 更新（本地未发布，未刷写）：**拆除安装门**——移除 00:10 加入的厂家授权身份/权限门、可信签名清单完整性门及依赖授权 target 的 UNKNOWN target/txn 绑定（`BLOCKED_AUTHORIZATION_UNVERIFIED` / `BLOCKED_INTEGRITY_UNVERIFIED` 状态、`ER6_TXN_BINDING`、`.er6-installer-txn`、ENTRY `TXN` 字段、`er6_log_esp_previous_unknown_binding` 一并删除）；**保留**入口状态分类与 v7 执行前兼容门、统一严格验收、超时隔离/UNKNOWN 只读恢复、LED 四态与成功发布时序（封存后绿灯）。主机 **337/0**（普通+ASan）、persist **19/19**；ESP-IDF 0 warning；app `481b5cdb…`。00:33 已按车主指令更新本地 `dist/`（merged `dc7a8a123335653201b8cb9db0a350ca618f1c300ebd36c52df849e1948de73a` 2,507,184 B）；00:34 已按车主指令刷写 COM7（新 ELF `9e60b971…` 启动确认；旧 er6log 记录让固件启动即入 UNKNOWN 隔离，见文末 00:34 节）；00:37 按车主指令擦除 er6log 分区（全 0xFF 回读），复位后已回到正常 `NOT_EXECUTED` 启动与等待车机流程（见 00:37 节）。见文末 00:30 节与 `GATE-REMOVAL-20261224.md`。

2026-12-24 00:10 更新（本地未发布，未刷写）：复审三项修复——厂家授权身份/权限门（无授权证据→`BLOCKED_AUTHORIZATION_UNVERIFIED`）、可信签名清单完整性门（缺失/无效/版本不符/文件不符→`BLOCKED_INTEGRITY_UNVERIFIED`）、UNKNOWN 绑定原授权目标+原事务（`ER6_TXN_BINDING`，恢复需匹配），并把成功发布改为“全部验收通过→Flash 成功标记并 NORMAL 封存→才写 UART 成功/绿灯常亮”。**本构建没有厂家授权接口或可信签名清单，生产默认 fail-closed，所有正向路径停止**；主机 fixture 只模拟门控。401 断言普通/ASan 通过；persist 22/22；IDF 0 warning；app `2ee60869…`。详见 00:10 节。

2026-12-23 23:58 更新（本地未发布，未刷写）：统一严格验收补 `TX_PENDING/TX_LOCK=0`、`BT_ACTIVE=active` 与 v8 产物 5/5+RESCUEDIR 完整性；安装完成态与 UNKNOWN 只读恢复都必须通过 `install_acceptance_eval`（STATE+ENTRY 分类须 `V8_PLUS_HEALTHY`）；LED 改为绿闪=等待/安装、绿常亮=验收成功、红闪=明确失败、红常亮=UNKNOWN/安全隔离、灯灭绝不算成功（成功前实测 GREEN_SOLID 帧失败→不报 SUCCESS）；所有终态 `ER6_SIGNAL state=… led=… manual=… phase=…` 同步写 UART+Flash。主机 319/0（普通+ASan）、persist 17/0；ESP-IDF 5.5.7 0 warning；app 2,441,216 B `e08981d4…`。见下文 23:58 节。

2026-12-23 23:46 更新（本地未发布）：新增统一安装入口状态分类（NOT_INSTALLED / V7_HEALTHY / V8_PLUS_HEALTHY + 五类 BLOCKED_*）、只读 ENTRY 存在性探头、唯一执行门；健康 v8+ 显式 SKIP_HEALTHY，未安装无授权包明确“暂不支持首次安装”；主机 275 断言与 ESP-IDF 0 warning 编译；**未刷写**。见下文 23:46 节。

2026-12-23 23:24 更新（本地未发布）：增加四态隔离、UNKNOWN 持久恢复、只读兼容检查与严格后置验收；仅模拟验证，未刷写。

2026-12-23 23:00 更新：22:54 重建后已刷写 COM7 并通过串口启动验证。在纯 AP 版本基础上彻底删除语音与网页功能，并修正启动状态提示与 LED 启动自检。ESP32 只做：USB iSerial 注入载荷、`ER6-Setup` 热点 + DHCP、LED 状态提示、安装任务、UART/Flash 持久日志。**没有 HTTP 服务、没有 HTML 页面、没有任何 Web API、没有语音/I2S 播报、没有 RAM devlog 缓冲。** 不提供外网。（下文 22:44–22:54 的“未刷写”是当时历史状态；最新 23:00 节为当前刷写验证结果。）

## 保留功能

- **纯 AP 热点**：SSID **ER6-Setup**，密码 **er6car2026**（固定安装器默认值，非个人凭据），ESP32 地址 **192.168.4.1/24** + DHCP（192.168.4.x）。无 STA、无上游 Wi-Fi、无 NAPT/IP_FORWARD；此热点不提供外网。
- **安装链路**：每轮用 `esp_wifi_ap_get_sta_list` 的 MAC 匹配 DHCP 租约，取得真实 AP 客户端 IP；先试 4445 常驻 root shell，再直接连接 4444 一次性口（连接成功即原 socket 进入 `install_on_socket`，不先探针消费）。不做 /24 盲扫、无固定车机 IP。上传内嵌 er6-autoupdate v8 包（base64→大小/MD5 校验→解包→`install.sh`）。入口用 `STATE_PROBE_CMD` + `ENTRY_PROBE_CMD` 分类：v8+ 健康跳过，v7 只在唯一 gate 全过时升级，未安装无授权包/所有 `BLOCKED_*` 停止；安装后与 UNKNOWN 只读恢复都走同一 `install_acceptance_eval`（STATE+ENTRY 必须 `V8_PLUS_HEALTHY`）。仍保留 `OP_INSTALL` 原子操作门与超时、错误处理及 `er6_log_esp_fail`。
- **LED**：WS2812 GPIO48；绿灯闪=等待/安装中，绿灯常亮=严格验收成功（含已安装且健康），红灯闪=明确失败，红灯常亮=UNKNOWN 或安全隔离（需人工干预），灯灭绝不代表成功。启动先验证 LED 驱动/清屏/绿色帧，并在成功前要求真实 GREEN_SOLID 帧写入成功；初始化/驱动/任务失败记 BOOT FAULT + Flash，停止启动（不初始化 USB/AP、不启动安装任务）。无语音提示。
- **UART/Flash 日志**：UART0 115200 仍输出 ESP_LOG 诊断；Flash 持久日志模块 `er6_log_esp` 保留，24 KiB `er6log` 分区、原有历史日志不清除；UART0 行命令 `ER6LOG LIST/LATEST/GET/EXPORT/CLEAR/HELP/PING/VERSION` 保留。**RAM 16 KB devlog（/api/devlog）随网页功能删除**。
- **NVS/存储**：不初始化、不擦除、不读写 NVS（`CONFIG_ESP_WIFI_NVS_ENABLED=n`）。注意：用 merged 镜像整片刷写会把 NVS/phy_init 区覆盖为 0xFF（本次已发生，旧保存值已清空）；刷后启动未向这两个分区写入任何字节（全 FF 回读，见 23:00 节）。`main/wifi_secret.local.h` 保留原样不参与编译；旧 `wifi_secret.local.h.example` 已删除。分区表未改。

## 已删除

- 全部语音资源：`voice/`、`main/audio/`、CMake `EMBED_FILES`；`audio_init/audio_task`、提示音队列、`prompt_post`、I2S 初始化/包含、`esp_driver_i2s` 依赖、LED 之外的语音调用。
- 整个 HTTP 服务与网页：`main/index.html`、CMake `index.html` 嵌入、`esp_http_server` 依赖、`web_start`、全部 `h_*`/HTTP handler、`/api/status|devlog|log|check|download|install` 等全部 Web API、CSRF 校验、网页专用状态缓存 `status_cache_*`/`s_cache_*`、async action worker/队列 `car_action_task`、网页超时 unknown 状态与 verifier、`/api/devlog` RAM 缓冲 `devlog_vprintf`、`s_action_q` 等互斥/任务/状态。
- 删除后无任何 HTTP 端口（仅 AP 的 DHCP/DNS 等网络基础与安装用 TCP 客户端 socket）；无语音资源/页面的二进制字符串。

## 串口观察（替代网页）

- 串口 115200（CH340 UART0）看 `er6-installer: ...` 日志；启动日志新增一行 `boot metrics: free_heap=<u32> tasks=<u32>`（`esp_get_free_heap_size()` / `uxTaskGetNumberOfTasks()`），供刷写后读取真实运行时数值。
- 发送 `ER6LOG ...` 命令读取历史/本次持久日志（仍受脱敏保护）。
- 无网页地址可访问；ESP32 热点上的 192.168.4.1 不再是 HTTP 服务。

## 构建与测试（22:54 本机构建；23:00 已刷 COM7）

- home-ai ESP-IDF 5.5.7 `idf.py build`：**0 warning / 0 error**。
- 主机回归 `bash host_test/run_tests.sh`：`TRIMMED_STATIC_CHECKS=PASS`，**CHECKS=88 FAILS=0**；ASan/UBSan **88/0**、stderr 空。覆盖：安装门互斥与 installer 延迟重试、纯 AP `app_main`（仅 AP netif/WIFI_MODE_AP/WIFI_IF_AP、2 个应用任务、LED/console 初始化、boot metrics）、AP 客户端 4445 安装失败/LED_FAULT/权限释放、AP 4444 一次性直连、已装/step4 timer/update-hold/v9/ro-fail 判定、LED I/O、AP 事件与 DHCP lease 异常路径，以及 T07 启动 LED/任务失败注入。
- 持久日志核心回归（现有 `work/flashlog-c-tests/run_all_host_tests.sh`，编译当前 `er6_log.c/er6_privacy.c`）：**checks=1190 failures=0 → ALL PASS**，Python 差分/fuzz/golden 全通过。
- 二进制扫描 app/merged：真实 STA 凭据值 0 命中；`wifi_secret`、`STA_*`、`WIFI_MODE_APSTA`、`/api/status`、`/api/install`、`X-ER6-Request`、`snd_boot/done/installing/already`、`ER6 HiCar`、`index.html` 等均 0 命中。

## 精简前后对比（baseline=22:31 纯 AP 带网页/语音；after=22:44 本精简版）

| 指标 | 精简前 | 精简后 | 变化 |
|---|---:|---:|---:|
| `main.c` 字节 / SHA-256 | 65,606 B / `ece87fbe…` | 35,529 B / `659545ca…` | -30,077 B |
| app `er6-installer.bin` | 3,750,096 B / `c79e1682…` | **2,402,032 B** / `99c634e6…` | **-1,348,064 B (-35.9%)** |
| ELF `er6-installer.elf` | 13,182,704 B / `6424dd0c…` | **11,353,760 B** / `86e83075…` | -1,828,944 B |
| merged `er6-installer-merged.bin` | 3,815,632 B / `56f7596d…` | **2,467,568 B** / `07c7e2d4…` | -1,348,064 B |
| IDF size Flash Data | 2,949,312 B | 1,650,008 B | -1,299,304 B |
| IDF size Flash Code | 677,442 B | 629,378 B | -48,064 B |
| IDF size DIRAM 已用 | 187,591 B | 130,855 B | -56,736 B |
| IDF size DIRAM 静态剩余 | 154,169 B | **210,905 B** | **+56,736 B** |
| 应用自建任务 | 6 个（led/audio/httpd/status_cache/car_action/installer，含 `er6_log` 控制台另计为 7 个） | **3 个**（led/installer/`er6log-con`） | 删除 audio/status_cache/car_action/httpd |
| 应用任务栈（堆）释放 | — | — | 至少 4,096+6,144+6,144 B 任务栈（另 httpd 10,240 B 不再创建） |

- **空闲堆内存说明**：上表 DIRAM 静态剩余来自 `idf.py size` 链接结果（+56,736 B）；运行时 `esp_get_free_heap_size()` 真值需刷写后从启动日志 `boot metrics` 读取。**本轮按要求未刷写**，因此不宣称已测到真机空闲堆数值；新固件已加入该日志以便下次刷写后直接读取。任务数为源码/instrumented host 计数（`xTaskCreate` 2 个 + `er6_log` 控制台 1 个；未计 ESP-IDF 系统任务）。
- 新固件（22:44 精简构建，**未刷写**）完整 SHA-256：app `99c634e6b0917f58d184247cf37ead3b35d55f38a6abba194de1de26daf0b873`；ELF `86e830758429bef83f4751fcabeba046316ebf09ab54f08ddcb7222ca6bc713d`；merged `07c7e2d4d9b8f543b3450a7f8aadbd80e6df29c468482d3e9541175dba6ae05a`；main.c `659545ca9e88376a669a6e1eac353e2ef036a5900878e1849f5c0e62fa206994`；main/CMakeLists.txt `8a422c4321fb8e7521a7ee40fa419029c3ffb080b66bd251109d758c9c901106`；bootloader `c950002c…`、partition-table `73a18b28…` 未变。本地 `dist/SHA256SUMS` 已更新核对；旧 dist 备份在 `work/dist-pre-trim-20261223-2245/`。
- 修改前完整备份：`C:\Users\xiagu\er6-prep\work\er6-installer-pre-novoice-noweb-20261223-2240\`（main.c、index.html、main-CMakeLists、README、一键说明、sdkconfig.defaults、voice、main-audio、host_test）。
- **范围与未验证**：本轮只本地源码/编译/隔离主机测试；未刷写 ESP32/COM7（板子仍运行上一版纯 AP+网页+语音构建 `6424dd0c…`）、未连接实车、未清除 NVS 或 Flash 日志、未改 MCU/CAN、未推送 GitHub/Gitee。真实 AP 启动/DHCP/4444/4445/安装、UART0 实际命令与 Flash 持久日志读写、真机运行时堆值、v8 transition 前置条件均待刷写/实车验证。


### 2026-12-23 22:49 启动状态提示修正（22:54 已重建，仅本地验证，未刷写）

- 纯 AP 启动日志仅显示热点地址与无 Web 服务，不再引导打开网页。
- 启动先校验 LED 驱动初始化、清屏、绿色像素写入和刷新，任一失败或 LED 任务创建失败时，立即记录 BOOT FAULT 与 Flash ERROR，尽力显示红色并终止启动，不初始化 USB/AP 或启动安装任务。安装任务创建失败也记录故障、保持 LED_FAULT。单纯不亮不代表成功。
- 新增 T07 故障注入。WSL 主机回归 88/88 通过，ASan/UBSan 88/88 通过，stderr 0 字节。结果在 `host_test/results/boot-ledfix-*-output.txt`。源码 SHA256 `a5239ff6f131e21de8eedcccdbc34c94b1b6973ba084fa45db894943668471f4`。修改前备份在 `er6-prep/work/er6-installer-pre-boot-ledfix-20261223-2249`。

### 2026-12-23 22:54 启动提示修正构建（home-ai ESP-IDF 5.5.7；未刷写）

- 本轮把 `main.c` 同步到 home-ai（SHA-256 与本地一致）后补做固件构建：`idf.py build` **0 warning / 0 error**；`idf.py merge-bin` 生成新 merged 镜像。`main.c` 36,546 B / `a5239ff6…`，`main/CMakeLists.txt` 保持 `8a422c43…`。
- 新产物：app **2,402,368 B** / SHA-256 `16361d4d7fb9431b113a45813e167cfafa2192f967689535df28646943de0e35`；ELF **11,354,832 B** / `9e92bc5dea7cbf0e71e29af8052277884f57072fdefb95c27b9d59bf2dad21db`；merged **2,467,904 B** / `a0442f7179d1e21a220ada23782b1d091dc58152d2bd91ef86b030e7fd957c01`。bootloader `c950002c…` 与 partition-table `73a18b28…` 未变。app 分区剩余 0x1b57c0 B（43%）。
- `idf.py size`：Flash Data 1,650,216 B；Flash Code 629,506 B；DIRAM 130,855 B 已用 / 210,905 B 静态剩余（38.29%）；IRAM 16,384 B（100%）。这是链接结果，不等于刷写后的运行时堆值。
- 重新核对当前源码（`a5239ff6…`）：WSL `host_test/run_tests.sh` → `TRIMMED_STATIC_CHECKS=PASS`，**88/88，FAILS=0，test_exit=0**；此前同一哈希的 ASan/UBSan 也为 **88/88，SAN_RC=0**、stderr 0 字节。二进制扫描 app/merged 的真实 STA 凭据值与已删功能/STA 标记均 0 命中。
- 本地 `dist/` 已更新为上述 app/merged 及 `SHA256SUMS`（四项逐项校验通过）；上一版精简 dist 备份在 `er6-prep/work/dist-pre-boot-ledfix-20261223-225605/`，新 ELF 存 `er6-prep/work/er6-boot-ledfix.elf`。**截至 22:54 尚未刷写 COM7/ESP32**；23:00 已按车主确认刷写，见下节。未连接车机、未动 MCU/CAN、未推送 GitHub/Gitee、未改 OTA。

### 2026-12-23 23:00 COM7 刷写与串口启动验证（新启动自检）

- 车主 22:58 说“刷机”后，用 Windows IDF 5.5 py3.12 的 esptool.py v4.13.0，对 ESP32-S3（QFN56 rev v0.2，16MB flash，8MB PSRAM）COM7 以 460800 写本地 `dist/er6-installer-merged.bin` 到 0x0。**`Wrote 2467904 bytes (1714911 compressed) at 0x00000000 in 39.8 seconds (495.5 kbit/s)... Hash of data verified.`**，exit 0。merged 覆盖 0x0–0x25afff，内含 NVS/phy_init 区全为 0xFF（旧保存值被清空，属本次已授权刷写范围）。
- DTR/RTS 复位后从 COM7 捕获 7,210 B 原始启动日志：`er6-prep/work/hw-boot-boot-ledfix-20261223.bin`（PowerShell 控制台文本同名前缀 `.txt`）。`app_init: ELF file SHA256: 9e92bc5de...` 与本次 ELF `9e92bc5d…` 一致；`ESP-IDF v5.5.7-dirty`、16MB flash、分区表 nvs/phy_init/factory/er6log 正确；`wifi:config NVS flash: disabled`。
- 串口关键证据：`embedded autoupdate base64: 1514188 chars`；`UART0 RX driver ready`、`UART0 line console ready`；`SoftAP ER6-Setup enabled (pure AP, address 192.168.4.1, no web service or upstream/internet)`；`SoftAP started: ... no web service`；`installer task: waiting ...`；`boot metrics: free_heap=221016 tasks=13`。**无 `BOOT FAULT`，无 `HTTP server started`/web URL。** 这证明 LED 驱动初始化/清屏/绿色帧写入/刷新与 LED、安装任务创建均通过并走到 AP + installer waiting（软件层自检通过；未目视实际灯色，未实车）。
- 启动仍打印 `phy_init: NVS has not been initialized` 并全校准回退（与之前 NVS disabled 纯 AP 启动相同，非新回归）。之后用 esptool 回读 0x9000–0xEFFF（24,576 B）与 0xF000–0xFFFF（4,096 B），全部字节为 0xFF（非 FF 字节 0），说明本次启动未向 NVS/phy_init 写数据。随后 esptool 硬复位，二次启动再次捕获 7,255 B（`work/hw-boot-boot-ledfix-second.bin`），新 ELF 与无 BOOT FAULT/纯 AP/installer waiting 均复现。
- 仍待验证：AP 客户端 DHCP 发现、4445/4444 安装流程、UART0 `ER6LOG` 命令、真实 LED 故障注入及整车机安装链路。未推送 GitHub/Gitee，未改 OTA。

### 2026-12-23 23:24 超时隔离、UNKNOWN 持久恢复与兼容性验收（本地未发布）

- **四态**：`NOT_EXECUTED`（未发送可能改持久状态的命令）/`FAILED`（明确的失败证据）/`SUCCESS`（严格后置验收通过）/`UNKNOWN`（已发送 install.sh 后超时、断线或无法得到完整结果）。串口与 Flash 以 `ER6_INSTALL_STATE=<状态>` 记录。
- **写入边界与 UNKNOWN**：`/tmp` 上传 base64/解码后仍只在 tmp；发送 `install.sh`（step3）前先 append+flush UNKNOWN 标记，若无法确认落盘则 `NOT_EXECUTED` 且不发 step3。step3 通信超时/断线、缺完整 `AU_RC` 行或 `AU_RC=0` 后验收不可达 → **UNKNOWN + LED_FAULT，不自动重试**；UNKNOWN 以 ERROR 摘要封存。
- **跨重启恢复**：`app_main` 在开新 run 前调用 `er6_log_esp_previous_install_state()`。上一记录 UNKNOWN、未封存且已进入写入、或最新记录损坏时 fail-closed 为 UNKNOWN：锁存 `s_unknown_hold`、立即 LED 故障、在新 run 里再次记 UNKNOWN 并封存；任务此后只允许 `installer_recovery_attempt()` 经 4445 做只读严格验收，绝不调用 `install_on_socket`/`install_autoupdate`，验收通过才新建成功记录并 finish_normal。复用原 `er6log` 追加记录，不重分区、不清 NVS、不 CLEAR、不覆盖历史日志。
- **安装前只读兼容**：`compat_probe_eval`/`compat_caps_eval` 经现有 root shell 只读查询：UID=0、HOST=dra7xx-evm、ARCH=armv7l、KREL/KVER 与已实测内核构建一致、AUTOVER=7、timer enabled、bt active、update-hold/ro-restore-failed/update-pending/update-lock 均 0、rescue state 为空或 v7、根 `/proc/mounts` 选项含独立 `ro`、/data≥65536 KiB 且 /≥16384 KiB、SYSUNIT=1、v7 `v7.sha256` 的 5 个文件校验值全部一致；依赖 openssl/sha256sum/cmp/timeout(-k)/flock(-n)/sed/awk/tr/wc/curl/gunzip/tar/base64/md5sum/df 存在且空输入/无副作用探针通过。任一字段缺失、畸形或不等 → NOT_EXECUTED，install.sh 与上传都不发。
- **严格成功判定**：`AU_RC=0` 不够；还须 `AUTOVER=8`（或 >8 且 updater-ab/state 第 2 字段等于它，覆盖 v8 自升级）、`TIMER_ENABLED=enabled`、`TIMER_ACTIVE=active`、`HOLD=0`、`ROFAIL=0`、`RESCUE_STATE=v8`、`RECOVERY_ACTIVE=active`、根选项 `ro`。版本/状态、hold、rescue 事务状态、根恢复任一不符 → FAILED 且不 finish_normal。TX_PENDING/TX_LOCK 后置只记录不阻断（transition 成功后可能立刻拉起新应用事务）；它们安装前必须为 0。
- **验证**：WSL 主机回归 `host_test/run_tests.sh` → **194/194 PASS，FAILS=0**；ASan/UBSan 同一 194 项 **194/0，SAN_RC=0**、stderr 0；新结果 `host_test/results/compat-test-output.txt`、`compat-asan-output.txt`、`compat-asan-stderr.txt`。覆盖执行中断线、超时后远端仍在运行、重启后仍 UNKNOWN、版本不匹配、根恢复失败、依赖/身份/基线/空间/hash 失败、落盘失败禁写、4445 与 4444 正确完成；异常路径 step3 均 1 次且成功 0 次。
- **构建**：home-ai ESP-IDF 5.5.7 `idf.py build` **0 warning / 0 error**；app 2,433,824 B `83e71954…9c0b4`；ELF 11,444,460 B `8ab141f9…b1e5`；DIRAM 137,551 B used / 204,209 B static free（40.25%）。`main.c` b0385245…、`er6_log_esp.c` b0f4533f…、`er6_log_esp.h` 13303c80…，测试 `test_installer.c` 725684bc…。**没有生成/复制新 dist merged、没有刷写 COM7/ESP32、没有连接车机、没有改权限/MCU/CAN/NVS/OTA、没有推送 GitHub/Gitee 或发布。**
- **边界/剩余风险**：主机桩/回环与交叉编译，不是实车；真实 Flash 断电、4445/4444 真实命令长度/时序、脚本实际 shell 兼容性待上车。可读字段只能证明 dra7xx-evm/armv7l/内核构建平台指纹，不能等价于主机总成零件号或菜单硬件 2.4.7.1.5。UNKNOWN 无人工解除命令；长期无法通过严格只读验收时保持红闪/只读轮询，需重刷或后续操作员确认流程。详情见 `C:\WebDAV\ER6-AliOS\TIMEOUT-COMPAT-20261223.md`。


### 2026-12-23 23:27–23:34 独立复审后加固（本地，未刷写/未发布）

- 修复复审 P0：`ER6LOG CLEAR` 在未决 UNKNOWN 时拒绝；`previous_install_state` 逐槽检查（INVALID/CORRUPT/读错→UNKNOWN），未封存无标记的最新记录回看次高 seq 的最后状态（覆盖 `start_run` 后写 UNKNOWN 前再掉电的窗口）。
- 修复复审 P1：ABLINE 完整校验（active/version/prev/prev_version/floor/NF；v8 canonical seed A 8 B 0 8 5）且 AUTOVER>=8 必须非空；重复/畸形字段 → UNKNOWN 不是 FAILED；`finish_normal` 返回 bool 且 SUCCESS 标记+封存都成功才 `LED_DONE`；严格验收和恢复都需 identity/build 指纹。
- 兼容 extra 只读检查新增：ota-trust/HELLOCAR_AB_TRUST、compat-v22、updater-ab 先存冲突、/etc+ /data timer/service 一致、恢复/guard unit 冲突（含 symlink）、etc systemd 挂载 RO/空间、daily/update 服务可静止（UPDATESTATE 必须 inactive）。
- 新增真实日志层测试 `host_test/test_log_persist.c` + `run_persist_tests.sh`：链接真实 `er6_log.c`/`er6_log_esp.c`/`er6_privacy.c`，24KiB 模拟 esp_partition；**15/15 PASS**（重启扫描、carry 窗口、CLEAR 拒绝且 Flash 不变、SUCCESS 封存、头损坏→UNKNOWN；普通+ASan）。主回归现为 **194/194 PASS（普通+ASan，0 stderr）**。
- 最终构建（`work/compat-build-5.log`）0 warning/0 error：main.c 63,682 B `b0385245…`；app 2,433,824 B `83e71954…9c0b4`；ELF 11,444,460 B `8ab141f9…b1e5`；DIRAM 137,551/204,209。
- **未关闭**：无厂家授权硬件型号/修订（2.4.7.1.5/主机零件号）只读字段，当前只有平台/内核指纹；precheck 后 timer 重启或 step3 stop 等待耗尽仍可能到车端 transition 再拒（脚本硬门控未完全补）；4444-only UNKNOWN 后只轮询 4445；UNKNOWN 无人工解除命令；真实 ESP32 Flash 掉电/车机 BusyBox 下 probes 未实机验证。

### 2026-12-23 23:46 统一安装入口状态判定（仅本地模拟/编译，未刷写、未发布）

- 新增 `ENTRY_PROBE_CMD`（`__ER6_ENTRY__`，只读存在性：AVFILE / ARTIFACTS / RESCUEDIR / ABFILE）和 `install_entry_classify`：输出 `NOT_INSTALLED`、`V7_HEALTHY`、`V8_PLUS_HEALTHY` 与 5 类 `BLOCKED_*`（VERSION_UNKNOWN / INCOMPLETE / UPGRADING / TIMEOUT_UNCONFIRMED / CONFIG_MISMATCH）。缺证据 → VERSION_UNKNOWN，不会误判为未安装。
- 入口改单一分支：`V8_PLUS_HEALTHY` → `SKIP_HEALTHY`（只读严格验收后按统一成功封存，不发送上传/install.sh、不发 CAPS/EXTRA，不降级）；`V7_HEALTHY` → CAPS/EXTRA 探头 + 唯一 `install_entry_execution_gate_eval`（身份/授权、兼容、备份、恢复四类）→ PASS 才 `install_autoupdate`；任何前置失败 → STOP/NOT_EXECUTED；`NOT_INSTALLED` → 明确“未安装：暂不支持首次安装（缺少厂家授权且已验证兼容的全新安装包）”，NOT_EXECUTED/LED_FAULT，零写入；所有阻断状态 → STOP/NOT_EXECUTED + reason，不写。
- 统一成功后判定仍是 `strict_verify_status()` + `install_state_success()`；`AU_RC=0` 不是成功；`UNKNOWN` 的持久锁存与只读恢复路径未改，未知不自动重装。
- 验证：基线 194/0；现 `bash host_test/run_tests.sh` **275/275 PASS**（+81 断言，T17 分类矩阵 / T18 未安装拒绝 / T19 阻断-STOP 矩阵 / T20 v8/v9 跳过）；ASan/UBSan 275/0、0 stderr；persist 15/15；`TRIMMED_STATIC_CHECKS=PASS`（新增单调用点等守卫）。结果 `host_test/results/entrystate-*`。
- home-ai ESP-IDF 5.5.7 `idf.py build` 0 warning/0 error（`work/entrystate-build.log`）：`main.c` 78,260 B `001c7f17...`；app 2,439,728 B `ff8bf797...`；ELF 11,456,508 B `af64b4d6...`；app 分区剩 0x1ac5d0 B (42%)。**未生成 merged/未复制/未刷写**；`dist/` 未变。
- 边界：全部为主机桩/回环 + 交叉编译，未连接车机/串口；新增 ENTRY probe 只在 WSL dash `sh -n` 与只读冒烟过；硬件型号/零件号授权字段仍未取得；未安装的全新包路径按本轮范围未实现；非 UNKNOWN 的阻断不新增持久锁存（重上电重新只读分类）。详见 `C:\WebDAV\ER6-AliOS\INSTALL-ENTRY-STATE-20261223.md`、`work\entrystate-changes.diff`。

### 2026-12-23 23:58 统一严格验收、超时隔离与 LED 语义统一（仅本地模拟/编译，未刷写、未发布）

- **统一验收**：`strict_verify_eval` 增 `BT_ACTIVE=active`、`TX_PENDING=0`、`TX_LOCK=0` 并纳入必填（缺失→`STRICT_UNKNOWN`）。v8+ 分类先判 TX=1→`BLOCKED_UPGRADING`，并要求 `RESCUEDIR=1`、`ARTIFACTS=5`（以及 `ABFILE=1`/RESCUE/ABLINE）。新增 `install_acceptance_eval(state,presence,ev)`：只让 `install_entry_classify` 的 `V8_PLUS_HEALTHY` 通过。AU_RC=0 后安装完成态与 UNKNOWN 只读恢复都走它（`STATE_PROBE_CMD`+`ENTRY_PROBE_CMD` 两条只读探头）；已装快速路径、安装完成路径、恢复路径共用同一标准。身份 / AUTOVER≥8+ABLINE / TIMER_ENABLED 精确 enabled / TIMER_ACTIVE / BT_ACTIVE / HOLD=0 / ROFAIL=0 / TX=0 / RESCUE_STATE=v8 / RECOVERY_ACTIVE=active / ROOT_OPTS ro / 5 个产物与 RESCUEDIR 缺一不可。
- **UNKNOWN**：超时/断线/缺 AU_RC/验收不可达仍进入 UNKNOWN + `s_unknown_hold`；没有计时解除，重启由 `er6_log_esp_previous_install_state()` 继续锁存；只读恢复还要求 ENTRY presence 一起通过，否则继续 UNKNOWN 且不写。仍无自动重试/上传/install.sh；er6log 24 KiB 分区 append-only（无重分区、无清历史）。
- **LED**：新增 `LED_ISOLATED`；`led_publish()` 在 FreeRTOS mutex 下写首个灯帧并返回驱动结果；`led_task`：LED_WORK=绿闪，LED_DONE=绿常亮，LED_FAULT=红闪，LED_ISOLATED=红常亮；DONE 不再清零。`install_state_success` 先要求 `led_publish(LED_DONE)==ESP_OK`，失败→`install_state_fail(UNKNOWN,"led-success")`，不写 SUCCESS 标记、不 finish_normal。`boot_fault`→`install_state_hold`(NOT_EXECUTED)+RED_SOLID；boot_unknown 初始灯同样 RED_SOLID。
- **安全隔离映射**：`BLOCKED_*`（timeout_unconfirmed 除外）、`NOT_INSTALLED` 拒绝、preflight/gate 探头超时或失败、boot fault → `install_state_hold` → NOT_EXECUTED + LED_ISOLATED（红常亮，manual=required）；FAILED 与上传/校验的明确失败→LED_FAULT（红闪）；UNKNOWN→LED_ISOLATED；等待/安装中→LED_WORK（绿闪）。
- **双日志**：新增 `ER6_SIGNAL state=<state> led=<GREEN_BLINK|GREEN_SOLID|RED_BLINK|RED_SOLID> manual=<none|required> phase=<phase>`；每次终态 `install_state_mark` 后、finish/fail 封存前，ESP_LOG 写 UART + `er6_log_esp_note` 写 Flash。原 `ER6_INSTALL_STATE` 行仍含 phase/detail 原因。
- **测试**：WSL Ubuntu 24.04 普通 **CHECKS=319 FAILS=0**、ASan/UBSan **319/0**（stderr 0）、persist **17/17**（新增 2 条 ER6_SIGNAL 在真实日志层持久化断言）、静态守卫 PASS。新增 T21 严格矩阵（TX/BT/精确 timer/缺字段/产物不完整）、T22 安装后与恢复 presence 统一（缺 presence 不成功、时间不解除 UNKNOWN）、T23 LED 绿灯帧失败不报成功且驱动恢复后可只读验收成功；T05/T11/T12 增 ER6_SIGNAL 双写断言。结果 `host_test/results/acceptance-*.txt`；改前基线 275/0 + 15/15。
- **构建**：home-ai ESP-IDF 5.5.7 `idf.py build` **0 warning / 0 error**（`work/acceptance-build.log`）；main.c 84,530 B `e4c5f6e2eb123aa5e456f78ff523d0de22cca0d5204194373aa8ab98c0df143f`；app 2,441,216 B `e08981d4c0bccf2e29065368c6128f029aadc6a6d57859d34023f527530c13f0`；ELF 11,470,656 B `29b866bf289081623a1880626d73dcd5cf0d16f118afe28b90e37c15153b9d8b`；bootloader `c950002c…`、partition `73a18b28…` 未变；app 分区剩 0x1ac000 B (42%)。产物在 `work/er6-acceptance-20261223/`；未改 dist、未生成 merged、未刷写。
- **备份/差异/报告**：`work/er6-installer-pre-acceptance-20261223-2350/`（70 文件）、`work/acceptance-changes.diff`、`C:\WebDAV\ER6-AliOS\ACCEPTANCE-HARDENING-20261223.md`。
- **未验证风险**：全部是主机桩/回环 + 交叉编译，不是实车；`transition.sh` 成功后可能立刻 `legacy-queue` 设起新的应用事务，本轮按需求把 TX_PENDING/TX_LOCK=0 设为成功必须，实车可能因此判 UNKNOWN，需上车确认；BT_ACTIVE 后置、ENTRY ARTIFACTS=5/RESCUEDIR=1 以及车机 BusyBox 上的新只读探针同样未实跑；`led_publish` 的 ESP_OK 仅证明驱动调用成功，不证明物理灯色；4444-only UNKNOWN 仍只轮询 4445；UNKNOWN 仍无人工解除命令。

### 2026-12-24 00:10 复审三项修复（仅本地模拟/编译，未刷写、未发布）

- **目标身份与授权（P1，fail-closed）**：分平台指纹 `identity_eval` 仅保留为兼容性检查，不再被当作身份或授权。新增 `install_vendor_auth_evidence_t s_vendor_auth_evidence = {0}`（available / install_permitted / device-unique target_id，8–64 字符，必须来自厂家授权接口）与 `install_authorization_eval`：接口不可用→`BLOCKED_AUTHORIZATION_UNVERIFIED/manufacturer_authorization_unavailable`；无安装许可→`manufacturer_authorization_denied`；target_id 等于 UID/HOST/ARCH/KREL/KVER 任一平台指纹→拒绝。**当前源码没有厂家授权接口实现，结构保持全零，所以 v7 升级、v8+ 健康跳过、安装后验收与恢复全部停止在安全隔离（NOT_EXECUTED/LED_ISOLATED），不写入、不报成功。** 主机测试用 fixture 模拟授权回执，只验证门控逻辑。
- **UNKNOWN 原目标+原事务绑定**：写 `install.sh` 前生成 16 位 hex txn（esp_random）并绑定厂家授权 target_id；UNKNOWN 标记后 append `ER6_TXN_BINDING target=<id> txn=<txn>`（UART+Flash）。step3 前缀把 token 写 `/data/hellocar/.er6-installer-txn`，`ENTRY_PROBE_CMD` 新增只读 `TXN` 字段。恢复必须：绑定存在、当前授权 target_id 与原记录相同、target 的 TXN 与原 txn 相同，再通过统一验收；否则仍 UNKNOWN。重启时新增 `er6_log_esp_previous_unknown_binding()` 从 append-only er6log 的 UNKNOWN 记录读回原 target/txn（旧的无绑定 UNKNOWN 永远不能清）。
- **文件完整性（P1）**：新增 `install_integrity_evidence_t s_integrity_evidence = {0}` 与 `install_signed_manifest_eval`：要求 `signed_manifest_present`、`signature_valid`、`files_checked>0`、`manifest_version==AUTOVER`、`files_match`。缺清单/未验签/版本不符/文件不符/无法验证均不成功（`BLOCKED_INTEGRITY_UNVERIFIED`）。存在/ARTIFACTS=5/未签名 v8.sha256/旧 v7 基线哈希不再单独构成健康证明。**本源码没有厂家签名清单或可信验签实现/公钥，结构全零→生产全部阻止**；三个成功路径（已装快速路径、安装后、UNKNOWN 恢复）都经 `install_acceptance_positive_gate_eval` 共用该门。
- **成功发布时序（P2）**：`install_state_success` 改为：(1) `led_publish(LED_WORK)` 驱动预检；(2) 不打印 UART 成功，直接 append+flush `ER6_INSTALL_STATE=SUCCESS` 候选并写 Flash `ER6_SIGNAL state=SUCCESS…`；(3) `er6_log_esp_finish_normal()` 可靠封存；(4) 只有封存成功后才 `led_publish(LED_DONE)`，成功后才设置 `s_install_state=SUCCESS` 并输出 UART `ER6_INSTALL_STATE=SUCCESS`/`ER6_SIGNAL`。封存失败→新 append-only 记录记 UNKNOWN/`success-persist`（RED_SOLID）；封存成功但 GREEN_SOLID 帧失败→`start_run` 追加 UNKNOWN/`led-success` 撤销（success revoked）。未封存的 SUCCESS 异常断电→上次状态 UNKNOWN（persist 测试覆盖）。
- **新增/修改**：`main/main.c`、`main/er6_log_esp.c`、`main/er6_log_esp.h`、测试、stub、README。新状态 `BLOCKED_AUTHORIZATION_UNVERIFIED`、`BLOCKED_INTEGRITY_UNVERIFIED`；正向成功日志新增 `ER6_AUTH_EVIDENCE=manufacturer-authorized …` 与 `ER6_INTEGRITY_EVIDENCE=trusted-signed-manifest …`。静态守卫增 fail-closed 默认值、新门、绑定 API、`led_publish(DONE)` 必须在 `finish_normal` 行之后等。
- **验证**：WSL 普通 **CHECKS=401 FAILS=0**、ASan/UBSan **401/0**（stderr 0）、persist **22/22**、静态守卫 PASS。新增 T24 授权矩阵（无授权/拒绝/平台指纹冒充→STOP、零写）、T25 签名清单矩阵（缺失/验签失败/版本不符/文件不符/0 文件；post-install 与 recovery 共用）、T26 UNKNOWN 目标/事务绑定与重启回读、T27 发布时序/迟到 LED 故障撤销/success 标记持久化失败。结果 `host_test/results/reviewfix-*`。
- **构建**：home-ai ESP-IDF 5.5.7 `idf.py build` 0 warning/0 error（`work/reviewfix-build.log`）；main.c 99,190 B `891daaab…`；app 2,446,336 B `2ee60869…`；ELF 11,487,068 B `e860e5bf…`；bootloader/partition 未变；app 分区剩 0x1aac00 B (42%)。产物 `work/er6-reviewfix-20261224/`；未刷写、未改 dist、未生成 merged。
- **未验证风险**：没有真正的厂家授权接口、target 唯一 ID 来源、签名清单/公钥验签实现→按题意当前生产只能 fail-closed，**本轮没有声明已解决“授权接口已接入”**；测试 fixtures 不能当厂家证据。新 `.er6-installer-txn` 目标文件写入/读回只有模拟验证；ESP32 真实 Flash 断电、BusyBox 下 TXN 读数与 1.8KB step3 前缀长度待实机。`finish_normal` 后 LED 失败会用新 UNKNOWN 撤销；如 Flash 满导致撤销记录也写不下，历史可能仍留成功候选（残余存储失效边界）。


### 2026-12-24 00:30 拆除安装门（仅本地模拟/编译，未刷写、未发布）

- 车主指令“直接拆除不保留”（此前一度要求做模块化重构，随后更正为直接拆除）。改动文件：`main/main.c`；`main/er6_log_esp.c/.h`、`host_test/stubs/er6_log_esp.h` 回退 23:58 基线；`host_test/test_installer.c`、`host_test/test_log_persist.c`、`host_test/check_pure_ap.sh`；删除 `host_test/stubs/esp_random.h`。改前备份 `work/er6-installer-pre-gateremoval-20261224-0030/`；diff `work/gateremoval-changes.diff`；报告 `C:\WebDAV\ER6-AliOS\GATE-REMOVAL-20261224.md`。
- **拆除**：`s_vendor_auth_evidence` / `s_integrity_evidence` 及 `install_target_id_valid` / `install_authorization_eval` / `install_signed_manifest_eval` / 原 `install_acceptance_positive_gate_eval` 门逻辑；`ENTRY_STATE_BLOCKED_AUTHORIZATION_UNVERIFIED` / `BLOCKED_INTEGRITY_UNVERIFIED` 状态与名称；`install_acceptance_eval` 回到“分类 = V8_PLUS_HEALTHY 即 PASS”；`install_txn_new` / `install_txn_binding_note` / `s_unknown_binding_valid` / `s_unknown_target_id` / `s_unknown_txn` / `ER6_TXN_BINDING` 及恢复时 target/txn 比对、重启 binding 回读；step3 的 `/data/hellocar/.er6-installer-txn` 前缀（恢复为直接发送 `step3_cmd`）；`ENTRY_PROBE_CMD` 的 `TXN` 字段；`er6_log_esp_previous_unknown_binding()`；`#include "esp_random.h"`。
- **保留**：入口三态 + 五类 BLOCKED_* 分类、`V7_HEALTHY` 的 `install_entry_execution_gate_eval`（identity/compat/caps/extra1/extra2）唯一执行门、`install_acceptance_eval`/严格后验（TX/BT/精确 timer/rescue/ro/ARTIFACTS 5/RESCUEDIR）、UNKNOWN 持久锁存（er6log append-only）+ 只读恢复、LED 四态（绿闪/绿常亮/红闪/红常亮）、成功发布时序（`led_publish(LED_WORK)` 预检 → SUCCESS 候选 + `ER6_SIGNAL` → `er6_log_esp_finish_normal()` 封存 → 才 `led_publish(LED_DONE)` + UART 成功；封存/标记失败→UNKNOWN/`success-persist`，封存后 LED 失败→追加 UNKNOWN/`led-success` 撤销）。
- **测试**：删 T24–T26 及授权/清单 fixture、binding stub、`esp_random` 桩、假 shell `TXN=` 回应、T05 的 `ER6_AUTH_EVIDENCE`/`ER6_INTEGRITY_EVIDENCE` 断言、T20 `manifest_version` 行；保留 T27（成功发布时序）与 T05/T16 的“封存前不显示成功”断言、T23 `led-preflight`。`test_log_persist.c` 删 3 条 binding 断言（22→19），保留“未封存 SUCCESS 断电→UNKNOWN”。`check_pure_ap.sh` 改为“被拆符号必须不在 main.c”+ 保留 `led-preflight`、`ER6_INSTALL_STATE=SUCCESS %s`、封存行早于 `led_publish(LED_DONE)` 行、`install_state_mark(INSTALL_STATE_SUCCESS` 禁现。
- **验证**（WSL Ubuntu-24.04）：普通 **CHECKS=337 FAILS=0**（`TRIMMED_STATIC_CHECKS=PASS`，`test_exit=0`）、ASan/UBSan **337/0**（stderr 0 B）、persist **19/19**（stderr 0 B）；普通 stderr 6,814 B 仅既有 warning。结果 `host_test/results/gateremoval-*`。
- **构建** home-ai ESP-IDF 5.5.7 **0 warning / 0 error**（`work/gateremoval-build.log`）：`main.c` 85,894 B `8763e9cb…`；app **2,441,648 B** `481b5cdb769c2188d861fcc030c49b7344e16dc00c54b2d9028bc5d9eccb4f1b`；ELF **11,471,376 B** `9e60b971…`；bootloader `c950002c…` / partition `73a18b28…` 未变；app 分区余 0x1abe50 B (42%)。产物 `work/er6-gateremoval-20261224/`；**00:33 按车主指令更新本地 `dist/`**（`idf.py merge-bin` 生成 merged 2,507,184 B `dc7a8a123335653201b8cb9db0a350ca618f1c300ebd36c52df849e1948de73a`；`SHA256SUMS` 4 项核对 OK；旧 dist 备份 `work/dist-pre-gateremoval-20261224-003251/`）；**00:34 已刷写 COM7**（见下）。
- **未验证风险**：全部主机桩/回环 + 交叉编译；实车 BusyBox 探针未实跑；已按要求不再要求厂家授权/签名清单证据；UNKNOWN 恢复仅凭 STATE+ENTRY 统一验收；4444-only UNKNOWN 仍只轮询 4445；UNKNOWN 无人工解除命令。

### 2026-12-24 00:34 刷写 COM7（车主“刷机”）

- 对象仅 ESP32-S3 开发板（CH340 COM7）；写入本地 `dist/er6-installer-merged.bin`（2,507,184 B `dc7a8a12…`）到 0x0。Windows IDF 5.5 py3.12 esptool.py v4.13.0，460800：ESP32-S3 QFN56 rev v0.2、8MB PSRAM；**`Wrote 2507184 bytes (1736714 compressed) at 0x00000000 in 40.4 seconds (496.6 kbit/s)... Hash of data verified.`**，exit 0（`work/gateremoval-flash.log` 4,123 B）。merged 覆盖 0x0–0x264fff，含 NVS/phy_init；er6log 分区（0x410000，0x6000）不在覆盖范围内，旧记录保留。
- 复位后 COM7 捕获 7,600 B 启动日志 `work/hw-boot-gateremoval-20261224.bin`：`app_init: ELF file SHA256: 9e60b971d...` 与新 ELF `9e60b971…` 一致；`ESP-IDF v5.5.7-dirty`；`embedded autoupdate base64: 1514188 chars`；UART0 line console ready；SoftAP `ER6-Setup` started；`installer task: waiting the head unit ...`；`boot metrics: free_heap=207472 tasks=13`；无 `BOOT FAULT`。
- **启动即进入持久 UNKNOWN 隔离**：新固件 `er6_log_esp_previous_install_state()` 读到旧记录。只读 `ER6LOG LIST`（`work/er6log-inspect-gateremoval.txt`）：seq 32/33 `POWER_LOSS` 170 B（此前硬件日志测试遗留）、seq 34–36 `ER6_INSTALL_STATE=UNKNOWN phase=boot-recovery` 267 B（本轮每次复位追加的 ERROR 记录）。串口：`ER6_SIGNAL state=UNKNOWN led=RED_SOLID manual=required phase=boot-recovery`、`installer: persisted UNKNOWN from previous boot; read-only verification only; automatic install retry disabled`。**后果**：板上红常亮，安装任务只做只读恢复轮询（需车机呈现 `V8_PLUS_HEALTHY` 才能解除并报成功）；面对 v7 车机不会启动 v7→v8 安装。`ER6LOG CLEAR` 在未决 UNKNOWN 下按设计拒绝。本轮未执行任何清日志/擦除。
- 可选处置（待车主决定，未执行）：`esptool erase_region 0x410000 0x6000` 擦除 er6log 分区旧记录后复位，可回到“无历史 → NOT_EXECUTED → 正常分类/安装流程”；属删除板载日志历史。

### 2026-12-24 00:37 擦除 er6log 分区（车主“擦除 er6log”）

- `esptool.py --chip esp32s3 --port COM7 -b 460800 --before default_reset --after no_reset erase_region 0x410000 0x6000` → `Erase completed successfully in 0.2 seconds.`，exit 0（`work/gateremoval-erase-er6log.log` 402 B）。
- 回读 0x410000+0x6000（24,576 B，`work/er6log-after-erase-20261224.bin`）：**全 0xFF**（non-FF 0 字节，`work/gateremoval-read-er6log.log`）。
- 复位后捕获 7,299 B 启动日志 `work/hw-boot-after-erase-20261224.bin`：`ELF file SHA256: 9e60b971d...`；**`ER6_INSTALL_STATE=NOT_EXECUTED phase=boot no write performed yet`**（无 `boot-recovery`、无 UNKNOWN、无 RED_SOLID）；`SoftAP ER6-Setup started`；`installer task: waiting for the head unit ...`；`boot metrics: free_heap=207212 tasks=13`。
- 只读 `ER6LOG LIST/LATEST`（`work/er6log-inspect-aftererase.txt`）：擦除后 #1 为未封存 POWER_LOSS 235 B（擦除后首次启动被随后一次串口打开复位打断，正文含 NOT_EXECUTED 标记），当前 #2 RUNNING 235 B 正文为 `BOOT: app_main start … / ER6_INSTALL_STATE=NOT_EXECUTED phase=boot no write performed yet / wifi_init done: pure AP started (no STA/uplink) / installer task: waiting for head unit / installer task created`。板子已回到正常 NOT_EXECUTED 启动/等待车机流程。


### 2026-12-24 15:00–15:45 首次实车尝试复盘与修复（`cmd_wait` 双分号 / `CAPS_PROBE_CMD` `command -v` / LED RGB 线序；已更新 dist，15:38 已刷写 COM7，待实车复测）

- **实车尝试结果（车主口述「绿灯常亮」后只读 COM7 Flash 日志）**：不清日志、DTR/RTS 不复位（`work/er6log-incar-20261224.txt`，6 条记录）。00:37 擦除 er6log 后 seq 1–6 连续无缺号，**从未出现 SUCCESS**：seq 1–3 `POWER_LOSS` 235 B（仅 boot 记录）；seq 4、5 `ERROR` `ER6_INSTALL_STATE=NOT_EXECUTED phase=preflight-io state/compatibility query failed before any write; install.sh not sent` + `ER6_SIGNAL state=NOT_EXECUTED led=RED_SOLID manual=required phase=preflight-io`；seq 6（插回 PC 后）`RUNNING` 仅 boot 记录。**车机零写入，安装未发生**。
- **根因 1（必现）**：`cmd_wait()` 固定 `snprintf("%s; echo %s\n", cmd, marker)`，而 `STATE/CAPS/EXTRA/EXTRA2/ENTRY_PROBE_CMD` 末尾自带 `;` → 拼出 `;;`，POSIX sh `syntax error near unexpected token ';;'`，整行不执行、marker 永不输出 → 30 s 超时判 `preflight-io`。已修：拼接前去掉命令尾部空白与 `;`。旧主机测试的假 shell 按子串回包、此前 `sh -n` 只测了裸探针未拼 marker，所以漏检。
- **根因 2（修后必卡）**：`CAPS_PROBE_CMD` 用裸 `command -v "$x"` 探测 15 个工具；本车 BusyBox 1.20 ash 不支持 `command -v`（12-22 `audiokeep` 已实测踩过）→ 全部误判缺失。已改为 `have()`（`command -v` → `which` → 常见目录 `[ -x ]` 兜底，与 `er6-autoupdate.sh` 同策略）。
- **根因 3（盘上修正，实测）**：本板板载 WS2812 线序为 **RGB** 而非默认 GRB；旧 `LED_STRIP_COLOR_COMPONENT_FMT_GRB` 使 `led_set(128,0,0)`（RED_SOLID/隔离）物理上亮**绿灯常亮**（即车主所见）、`led_set(0,128,0)` 亮红。`led_init` 改为 `LED_STRIP_COLOR_COMPONENT_FMT_RGB`；stub 增 RGB 定义、T06 增线序断言（`g_last_led_format == RGB`）。
- **新增回归守卫**：`host_test/check_cmd_syntax.py`（由 `run_tests.sh` 调用），按 `cmd_wait` 真实拼法对 5 个探针 + step0–3 做真实 `sh -n`，对只读探针实际执行并要求 marker 必出；并守 `cmd_wait` 去尾分号与 `CAPS_PROBE_CMD` 的 `have()`。结果 `CMD_SYNTAX_CHECKS=PASS`。
- **主机测试（WSL Ubuntu 24.04）**：普通 **CHECKS=338 FAILS=0**（`TRIMMED_STATIC_CHECKS=PASS`、`CMD_SYNTAX_CHECKS=PASS`），ASan/UBSan **338/0**（stderr 0 B），persist **19/19**。结果 `host_test/results/cmdwaitfix-*`。
- **构建**：home-ai 不可达（192.168.3.2 与 Tailscale 均超时）；本机 ESP-IDF 由 v5.5.6 checkout `v5.5.7`（submodule update；`idf_tools.py install` 装新 `xtensa-esp-elf`/`riscv32-esp-elf` `esp-14.4.0_20261030`），临时副本 `idf.py build` **0 warning / 0 error**（`work/cmdwaitfix-build-557.log`）。`main.c` 87,351 B `33d3a4ebe71ec590…`；app **2,441,984 B** `bfbd30ab1f79eecfc90bb515b170958d4e78c148eaf67722b851dd3bb087859d`；ELF **11,491,748 B** `cff11375738a8447193b252f9f0a8806c8942d0ba14e1eb8cfd72b8dbb742c51`；bootloader **20,560 B** `2552255cc273e91165a42048437ff1c95ed68b03f04539af9cb2e13354607fa3`（与 home-ai `v5.5.7-dirty` 基线同大小但哈希不同；app 内嵌 `v5.5.7`，非 dirty）；partition-table `73a18b2856ef16578ad6c3ccdb350fc1989beebe52cb88b819a410ba2f497b93` 未变；merged **2,507,520 B** `8db58f73eb1034f7a8333fe59b7729a4dc846641839c2f72eb2fcc055ae1e388`（三段落盘逐字节校验一致、长度 0x264300）。产物 `work/er6-cmdwaitfix-20261224-557/`。
- **本地 dist 已更新**并 `sha256sum -c` 4 项 OK（旧 dist 备份 `work/dist-pre-cmdwaitfix-20261224-153650/`；5.5.6 中间产物已删）。**15:38 已按车主「开修」刷写 COM7 0x0**（`Wrote 2507520 bytes ... Hash of data verified.`）。复位启动日志实测 `app_init: ELF file SHA256: cff113757...`（与新 ELF 一致）、`ESP-IDF v5.5.7`、compile time `Dec 24 2026 15:33:16`、SoftAP `ER6-Setup` started、`installer task: waiting ...`、`boot metrics: free_heap=207212 tasks=13`、无 BOOT FAULT；ER6LOG 旧 #4/#5 ERROR 保留，#6/#7 POWER_LOSS、#8 RUNNING（证据 `work/hw-boot-ledcolor-20261224.bin`、`work/er6log-pcreturn-20261224-153844.txt`）。等待态绿灯闪待车主目视确认，随后上车重测——其余实车未验证项：BusyBox `timeout -k` / `flock -n` / `openssl dgst` 等 `CAPS` 结果。


### 2026-12-24 15:46–16:04 只读 SoftAP 日志页 + 全量预检快照（已刷 COM7 并手机实测；未上车）

- **只读 HTTP（新增 `main/er6_web.c/.h`，CMake 加 `esp_http_server`）**：仅在 `ER6-Setup` SoftAP 上注册 4 个 `HTTP_GET`：`/` 手机适配页面（刷新/复制全部）、`/api/status`（uptime/install_state/led/unknown_hold/installer_busy/diag_generation/diag_bytes/http_readonly）、`/api/log`（ER6LOG EXPORT 脱敏文本，复用 `er6_log_esp_read_render` 与 console 同 mutex）、`/api/diag`（RAM 原始预检快照）。无 POST、无安装/配置/清除/OTA/NVS 接口；`Cache-Control: no-store`、`X-Content-Type-Options: nosniff`。仍是纯 AP、无 STA、无语音、不触碰 NVS。
- **一次采集全部只读预检**：`install_on_socket` 把 STATE、ENTRY 原始响应存入 8192B RAM 诊断快照；`install_entry_v7_gate_probes` 不再遇错提前返回，依次只读执行 CAPS、EXTRA、EXTRA2 并逐项把 `ER6_DIAG <probe> io=OK|TIMEOUT verdict=PASS|FAIL detail=...` 写入 ER6LOG 与快照；最终仍按原门槛顺序以首个未通过项决定 BLOCKED_CONFIG_MISMATCH/UNKNOWN，只有全部通过才调用 `install_autoupdate`（唯一调用点不变，任何探针都不写车机）。原始响应只留 RAM（重启清空），24KiB Flash 日志只增少量摘要行，避免撑爆单次正文 3656B 并保留最终 ERROR 摘要。
- **构建/刷写**：ESP-IDF v5.5.7 构建 **0 warning / 0 error**（`work/rodiag-build.log`）。app `85a20094ae7583b67a3d24de0a9401c01068bb7a2c1cd2edf597713ccf768888`（2,490,064B）；ELF `2b73d3d75a82a2bff830d5964d5f5a982a7f9606278b0c09b347f80aaee91d66`（11,797,280B）；沿用已验证 dist bootloader `2552255c…` + partition-table `73a18b28…` 合成 merged `390bae50471f87c19403c1b0f233264638977fbf1b43b3ab426fa509b9be663a`（2,555,600B）。dist 已更新、`sha256sum -c SHA256SUMS` 4/4 OK（旧 dist 备份 `work/dist-pre-rodiag-20261224-1604`）。15:5x COM7 刷 `merged` 0x0，Hash of data verified；复位 boot：ELF `2b73d3d75...` 匹配、`er6-web: read-only HTTP diagnostics on http://192.168.4.1/ ...`、SoftAP started、installer waiting、`boot metrics: free_heap=176092 tasks=14`、无 BOOT FAULT（`work/hw-boot-rodiag-20261224.bin`）。
- **手机实测**：Mate 30 Pro 5G（LIO-AN00，adb）连 `ER6-Setup` 得 192.168.4.3；华为浏览器打开 `http://192.168.4.1/` 完整显示状态、空的诊断提示与 Flash 导出；点刷新 uptime 402407→414739、时间 16:01:32→16:01:44；点复制全部首次弹华为剪贴板权限（选“仅使用期间允许”）后显示“已复制全部文本”。截图 `work/phone-rodiag-page.png`、`phone-rodiag-refreshed.png`、`phone-rodiag-copied.png`、`phone-rodiag-copy-allowed.png`。测试后手机与 PC 均恢复原 Wi-Fi Cathy；ER6LOG 仍 #5..#9 + #10 RUNNING 299B，无新增 Flash 写入。
- **主机回归**：普通 **CHECKS=350 FAILS=0**（`TRIMMED_STATIC_CHECKS=PASS`、`CMD_SYNTAX_CHECKS=PASS`）；ASan/UBSan **350/0**、stderr 0；persist **19/19**、stderr 0（`work/rodiag-all-tests.sh`、`rodiag-host-tests.txt` 等）；内嵌页 JS `node --check` 通过。新增 T28 验证全探针原始快照/verdict/零写入；静态守卫守 4 个 HTTP_GET、禁非 GET 与写端点。
- **未验证/边界**：未上车复测；`/api/diag` 现为空，只有真实连车机做预检才有内容；新全探针逻辑只经主机假 shell；原始响应只在 RAM；HTTP 为 SoftAP WPA2 内的明文只读服务；手机首次复制要允许剪贴板。


### 2026-12-24 16:07–16:13 复查修复（最终构建；已再刷 COM7）

- **复查发现 P1 诊断陈旧数据**：`cmd_wait` 在 `send_all` 失败时未清 `resp`，静态响应缓冲可能保留上次尝试文本，被新诊断误标为 timeout/partial。修复：入口校验并 `resp[0]=0`；T28 增 use-after-failed-send 回归。
- **P2 快照容量/截断**：`ER6_DIAG_MAX` 8192→**16384**（`main/er6_web.h` 与 host stub 同步），溢出时置 `s_diag_truncated` 并在 `/api/status` 输出 `diag_truncated=0|1`；T28 增填满截断断言。
- 边界：全探针只在分类 V7_HEALTHY 后全跑；STATE/ENTRY 已阻断类不跑 CAPS/EXTRA/EXTRA2（只落 STATE/ENTRY 原文与分类原因）。超时后迟到输出可能污染后一探针原文，但首错判定保守、不会误装。EXTRA/EXTRA2 仅只读命令。
- 最终回归：普通 **352/0**、ASan/UBSan **352/0**（stderr 0）、persist **19/19**（stderr 0）；静态/CMD 语法检查 PASS。
- 最终产物：`main.c` `3fc21efa…` (96,243B)、`er6_web.h` `434eaf8e…`、stub `5a3c614f…`、`test_installer.c` `5e1d0bb1…`。app **`61cdf5acf28f4c0aaa032054ddef6448a5cb354591c0912104f08774c5335817`** (2,490,144B)，ELF **`a76a65ea15c0a229a43be3e34aaaea072212cfe9c2ee595acbef9d38e324c0e4`** (11,797,664B)，merged **`092ca42f3de1d733d4ba93f5db1f52237d829cad78e540a9a7f3b17e576fc5b7`** (2,555,680B)。dist 已更新，`SHA256SUMS` 4/4 OK。COM7 再刷 `Hash of data verified`；boot `ELF file SHA256: a76a65ea1...` 匹配、`boot metrics: free_heap=159700 tasks=14`、无 BOOT FAULT（`work/hw-boot-rodiag-review-20261224.bin`）。
- 复查后真机 HTTP（PC 连 ER6-Setup 一次重试成功，测完恢复 Cathy；此后不再切换电脑 WLAN）：`GET /` 200/2905B＋`no-store`/`nosniff`；`GET /api/status` 200/186B 含 `diag_truncated=0`、`led=GREEN_BLINK`、`install_state=NOT_EXECUTED`；`GET /api/diag` 200/73B 空提示；`GET /api/log` 200/3952B；`POST /api/log`、`POST /api/status` 均 **405**；`GET /api/install` **404**。测后 `ER6LOG` #12 RUNNING 299B，无新增成功/失败记录。
- 仍未上车；手机截图是前一轮构建，页面 HTML/JS 未变；未推 GitHub/Gitee。

