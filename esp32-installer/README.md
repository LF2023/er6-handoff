# er6-installer — ESP32-S3 精简纯 AP 安装器（无语音、无网页服务）

2026-12-23 23:00 更新：22:54 重建后已刷写 COM7 并通过串口启动验证。在纯 AP 版本基础上彻底删除语音与网页功能，并修正启动状态提示与 LED 启动自检。ESP32 只做：USB iSerial 注入载荷、`ER6-Setup` 热点 + DHCP、LED 状态提示、安装任务、UART/Flash 持久日志。**没有 HTTP 服务、没有 HTML 页面、没有任何 Web API、没有语音/I2S 播报、没有 RAM devlog 缓冲。** 不提供外网。（下文 22:44–22:54 的“未刷写”是当时历史状态；最新 23:00 节为当前刷写验证结果。）

## 保留功能

- **纯 AP 热点**：SSID **ER6-Setup**，密码 **er6car2026**（固定安装器默认值，非个人凭据），ESP32 地址 **192.168.4.1/24** + DHCP（192.168.4.x）。无 STA、无上游 Wi-Fi、无 NAPT/IP_FORWARD；此热点不提供外网。
- **安装链路**：每轮用 `esp_wifi_ap_get_sta_list` 的 MAC 匹配 DHCP 租约，取得真实 AP 客户端 IP；先试 4445 常驻 root shell，再直接连接 4444 一次性口（连接成功即原 socket 进入 `install_on_socket`，不先探针消费）。不做 /24 盲扫、无固定车机 IP。上传内嵌 er6-autoupdate v8 包（base64→大小/MD5 校验→解包→`install.sh`），step4/已安装快速路径都校验：版本 `>=8`、timer `enabled`、必须出现 `ER6_NO_UPDATE_HOLD` 且无 `ER6_UPDATE_HOLD`；存在 `.ro-restore-failed` 时红灯停止。仍保留 `OP_INSTALL` 原子操作门（防重入/并发安装）与原有超时、错误处理和 `er6_log_esp_fail`。
- **LED**：WS2812 GPIO48；绿灯闪=搜索/安装中，红灯闪=连上 shell 但安装失败（最多 3 次后停），灯灭=成功/已安装。启动时先验证 LED 驱动初始化、清屏、绿色像素写入和刷新；失败会记 `BOOT FAULT` 与 Flash ERROR、尽力显示红色并停止启动（不初始化 USB/AP、不启动安装任务），不会把单纯不亮当成功。无语音提示。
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
