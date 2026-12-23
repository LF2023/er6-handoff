# er6-installer — ESP32-S3 安装器（APSTA：ER6-Setup 直连 + 可选 STA）

2026-12-23 晚更新：ESP32 **常驻自己的 WPA2 热点，车机可直接连它，不再需要手机热点中转**。同时保留原 STA（连 Faraz 手机热点）路径作备选。当前固件还带**本机 RAM 日志**（网页 /api/devlog），并已集成**独立的 Flash 持久运行日志 v1.2 C 模块**（er6log 分区，COM7 实机验证，仅通过 UART 串口读取，不提供网页入口）。

- 常驻热点（AP）：SSID **ER6-Setup**，密码 **er6car2026**（固定安装器默认值，非个人凭据）；ESP32 地址 **http://192.168.4.1/**，DHCP 给客户端分配 192.168.4.x。此热点**不能上外网**。
- 当前已刷 COM7 的构建（2026-12-23 22:09，含 P1 互斥修复、状态缓存、超时未知隔离及安装链路已装/timer/.update-hold 校验修复；含 Flash 日志，用私有 `wifi_secret.local.h` 编译；含真实凭据的二进制不进公开库）：app **3,781,008 B** SHA-256 `523127098070ea989976991333907bcf71990dd6b9219b1a5798a26b38cc7d88`；merged **3,846,544 B** SHA-256 `6d15eefc56e88fc2294d5bb840a10b6709725999ecbbfdadef37a36daa9cb745`；ELF SHA-256 `e65e9603d3dbc2b7d5b469a7acea9a63fc3d15b325d4cb7e67fe7b3ea63386af`；bootloader `c950002c…`；partition-table `73a18b28…`（含 er6log）。旧版 dist 备份在 `work/dist-pre-installchain-20261223-2205/`。
- 公开仓库只含脱敏源码，不含 `dist/` 二进制；`main/wifi_secret.local.h` 被 .gitignore 排除，复制 `wifi_secret.local.h.example` 填自己的 STA 凭据后构建（没有该头文件时用占位值）。AP 默认值来自源码 `AP_SSID_DEFAULT`/`AP_PASS_DEFAULT`。
- 构建/刷写验证：home-ai ESP-IDF 5.5.7，0 warning / 0 error；2026-12-23 22:09 本地 esptool 刷写 COM7 merged 0x0：Wrote 3,846,544 bytes、**Hash of data verified**；串口启动日志 `ELF file SHA256: e65e9603d...` 与本次 ELF 一致、SoftAP/HTTP 启动；仍未实车验证。
- **实车状态**：上一版 STA 固件实车出现红灯（已连到车机 shell 但安装失败），失败原因尚未知；AP/本机日志版是在此之后加的诊断与替代链路。**AP 直连安装尚未实车验证。**

## AP 直连安装（推荐先试）

1. ESP32 原生 USB 口插车机；板子启动后广播 **ER6-Setup / er6car2026**。
2. 车机 Wi-Fi 选择 **ER6-Setup** 连接（手机/电脑要上网不用连它；要看页面时再连）。
3. ESP32 从 Wi-Fi 关联列表 + DHCP 租约中取得真实 AP 客户端 IP，对每个客户端先试 4445，再对同一批 IP 直接连 4444（一次性口连上即用，不先探针）。**不是对整个 /24 盲扫。**
4. 手机/电脑连 ER6-Setup → 浏览器 `http://192.168.4.1/` 可看状态/日志。若红灯：点 **「本机日志」**（或打开 `/api/devlog`）截图/复制发回；状态区新增「最近连接 shell 端口」可区分 4445 常驻或 4444 一次性。
5. 安装完成后拔掉 ESP32，把车机 Wi-Fi 切回能上网的家里/手机热点；车机连 ER6-Setup 时没有外网，自动更新器需要联网才能拉更新。

## 原 STA 路径（备选，保留）

- STA 仍连接 `wifi_secret.local.h` 的默认手机热点（本机为 Faraz）。页面可改 STA SSID/密码，写 NVS。
- 若 STA 已获 IP：先按固定车机 IP（默认 `192.168.43.10`，2 s）探测 4445；不中再直接试该 IP 的 4444。hint 不在当前网段会自动清空并 /24 扫描；在网段内无应答时不会自动清 hint（避免新车 4444 晚开被误判），可在页面改车机 IP/留空自动扫描。若 STA 路径没找到 shell，再尝试上述 AP 客户端直连路径。
- 页面：`http://<ESP32在热点里的IP>/`（Faraz 热点设备名 `er6-installer`）。状态含「固定车机 IP 设置」「最近连接 shell 端口」「上次 4445 探测」。
- 注意：同一时刻无线电做 AP+STA 会共享信道；以实际连接为准。手机热点 Faraz 不是必需的了。

## 网页与接口

- 首页按钮：检查更新/下载/安装（经 4445 跑 `er6-autoupdate.sh`）、查看日志（车机 7 个日志尾部）、**本机日志**（ESP32 自己最近 16 KB RAM 日志，GET `/api/devlog`，无需车机在线；断电/重启清空）、复制日志、刷新。
- 状态/首页/日志/本机日志为只读 GET；所有写操作（check/download/install/sta/carip）为 **POST + 必须带 `X-ER6-Request: 1`**，若带 Origin/Sec-Fetch-Site 会校验同源。仅适用于可信隔离网络：没有登录/token，4445 是无鉴权 root shell。
- `/api/sta` 读 POST 表单体；SSID 1–32 字节、密码空或 8–64 字节，校验错误返回 4xx/5xx。`/api/carip` 校验固定 IP 是当前 STA 子网其他可用主机；AP 路径不依赖 car_ip。
- 写操作 HTTP handler 对 check/download/install 已异步化：页面仍等待最终响应（原接口/返回体不变），但 ESP32 httpd 已可同时处理 `/api/status` 与冲突请求的 409；页面定时刷新也能在动作执行期间显示忙碌状态。无真正登录 token。

## 刷机

1. 按住 BOOT → 短按 RST → 松 BOOT 进下载模式。
2. 三文件（不碰 NVS/phy_init）：
   `esptool --chip esp32s3 --port COM口 -b 460800 --before no-reset --after hard-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 bootloader.bin 0x8000 partition-table.bin 0x10000 er6-installer.bin`
   或 merged 从 0x0：`esptool ... write-flash 0x0 er6-installer-merged.bin`。**merged 会写 0xFF 覆盖 NVS/phy_init，清掉已保存 STA/车机IP**；要保留 NVS 用三文件法。
3. **刷完拔掉 USB 再插回（断电重上电）一次**，新固件才生效。
4. 装车用 ESP32 **原生 USB 口**（GPIO19/20），不是 CH343/CH340 刷机日志口。
5. 灯/语音：绿灯闪=搜索/安装中；红灯闪=连上 shell 但安装失败（最多 3 次后停；红灯时请取本机日志）；灯灭 +「安装完成，可以拔掉开发板」= 成功；开机已是 v8+：灯灭+「自动更新器已安装」。语音 I2S 39/40/41；灯 GPIO48。

## 2026-12-23 当前验证记录

- 修复并实测通过：base64 NUL 长度（串口 `embedded autoupdate base64: 1514188 chars`）、Wi-Fi POST 设置解析、固定/自动车机 IP、流式 marker/发送超时、共享状态锁、POST+同源校验等主机测试 20 项；JS `node --check` 通过。
- **本机 PC 台架实测 AP**：PC 连 ER6-Setup 获得 192.168.4.2；`http://192.168.4.1/` 返回 200，`/api/status` 正常，`/api/devlog` 返回日志（其中含 DHCP 分配与客户端加入行）；PC 端能读到「最近连接 shell 端口: 尚未连接」。
- **尚未验证**：AP 下真实车机连接/安装（尤其 4444 路径）、红灯根因、v8 安装后验收。当前 AP/诊断版仅编译 + PC 台架验证通过，不是实车验证版。

完整过程：本地 `C:/WebDAV/ER6-AliOS/PROGRESS.md`；审查记录 `ESP32-FIRMWARE-REVIEW-20261223.md`。

## Flash 运行日志（v1.2 C 移植，2026-12-23；主机测试通过，COM7 真实 UART0 读取已验证）

- 新增独立数据分区 `er6log`：`partitions.csv` 中 `data, 0x40, 0x410000, 0x6000`（24 KiB，工厂 app 结束之后）。**nvs 0x9000 / phy_init 0xf000 / factory 0x10000 偏移与大小不变。**
- 新增模块：`main/er6_privacy.c/.h`（写入前流式 JSON/明文脱敏 + 读边界再脱敏）、`main/er6_log.c/.h`（可移植核心：6×4096 槽、32B Header+CRC32、≤256B TEXT/SUMMARY 帧、24B Seal、最多 5 条价值优先历史、RUNNING/POWER_LOSS 分离、seq 规则、UTF-8 安全截断 + 256B 摘要预留、fail 即时 ERROR 封存）、`main/er6_log_esp.c/.h`（esp_partition 薄后端、生命周期封装、UART0 行命令）。`main/CMakeLists.txt` 增列 SRCS 与 `esp_partition` REQUIRES。
- 布局/编解码/保留/流式边界语义与 `C:/WebDAV/ER6-AliOS/esp32s3-flash-log` v1.2 Python 参考一致；主要差异见 `work/flashlog-integration-progress.md`（JSON 数字词法原样保留而非浮点重排、重复键保留、解析深度 24、部分 Unicode 空白边界近似、pending 上限按字节计）。
- 生命周期：`app_main` 启动即 `er6_log_esp_init()` + `er6_log_esp_start_run()`；关键步骤写入一行一条；安装成功/已是目标版本 → `finish NORMAL`；`.ro-restore-failed` 或连续 3 次失败放弃 → `fail(ERROR 摘要)`。运行中为 RUNNING（UART 可读），重启后未封存字节自动落为 POWER_LOSS。任何分区/槽/IO 异常只禁用日志，不影响安装器。
- 读取（UART0 115200，原 CH343 日志口，与 ESP_LOG 共存）：一行一条、不区分大小写，可加 `ER6LOG` 前缀（也接受裸命令）：`LIST`、`LATEST`、`GET <seq>`、`EXPORT`、`CLEAR`、`HELP`、`PING`、`VERSION`。读取命令不写 Flash；`CLEAR` 是唯一破坏性命令，运行中返回 `ERR BUSY`。输出为已脱敏文本（非 Python 的 BEGIN/END 帧协议）。
- 保留：`GET /api/devlog` 的 RAM 16KB 日志仍在；Web/APSTA 安装逻辑未改。Flash 日志仅通过 UART0 串口读取；网页只保留原有安装器页面与 RAM 日志 `/api/devlog`，不提供持久日志网页入口或 HTTP 接口。
- 无 RTC/SNTP：`start_ms` 在时钟未校准时取开机毫秒（显示为 1970-01-01 UTC + uptime）；顺序以 seq 为准。UART0 交互与真实 esp_partition 跨复位持久化已实机验证；后加过的网页日志入口已按车主 2026-12-23 晚要求移除；真实掉电撕裂、看门狗/并发、实车安装流程尚未验证。
- 回滚：完整原始备份在 `C:/Users/xiagu/er6-prep/work/er6-installer-pre-flashlog-integration-20261223-184210`；把其中 main/CMakeLists.txt、main.c、partitions.csv、sdkconfig.defaults、README.md 等拷回并删除六个新模块文件后重编即可（不要动 `main/wifi_secret.local.h`）。
- 最终串口版（20:49 在移除网页入口后重建，COM7 实机验证）：app 3,773,600 B SHA-256 `ea39c7bf63c9fa8b4dbb221eee395d3b0aba05d7d12d9d3e11eda4752b8782e5`；merged 3,839,136 B SHA-256 `7e3e73f5e831329a5d52698a40413ae61b7fe3d177683a2465688e581c43bb17`；ELF 13,311,196 B SHA-256 `809e7c66c8cd1b51a0eddd899e2b947f3e631b669ac25aeeda4073468f5699d8`；bootloader `c950002c…`；partition-table `73a18b28…`。已写本地 dist、COM7 Hash verified，启动与 `ER6LOG VERSION/PING/LIST/LATEST/GET/EXPORT` 正常。
- 主机测试（本地 C 核心）：1190 checks 0失败、ASan/UBSan RC=0、隐私差分117例安全失败0、随机JSON fuzz400/400、5个golden快照逐字节一致；详细维护记录不随源码公开。

- 19:10 实机 UART0 RX 修复：console 读改为 `uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0)` + `uart_read_bytes()`（RX-only driver，不调用 uart_vfs_dev_use_driver，保留 console VFS 的 ESP_LOG TX 路径）；`er6_log_esp_start_console()` 提前到 app_main 早期；CMake REQUIRES 加 `esp_driver_uart`。boot 日志应为 `UART0 line console ready ... rx=uart_driver`。

- 19:14 UART0 RX 第二次修复：在 `uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0)` 之前显式 `uart_param_config`(115200 8N1) + `uart_set_pin(UART_NUM_0, GPIO43 TX, GPIO44 RX)`；只有 param/pin/install 全成功才启用驱动读。启动新日志：`UART0 RX driver ready: 115200 8N1, TX GPIO43, RX GPIO44`，收到数据时 `UART0 RX active ...` / `UART0 RX line: N bytes`（无敏感内容）。

- 19:17 实机确认 RX 已通后，console 回复 `con_write` 在 `s_uart_driver_installed` 时改走 `uart_write_bytes(UART_NUM_0, ...)`（≤256B 块、≤0 重试 5 次/2ms、每 8 次 vTaskDelay(1)）；无 driver 时保留 `write(STDOUT_FILENO)`。`tx_buffer_size=0` 时 uart_write_bytes 每调用阻塞至该块发送完并返回原长度。

- 19:19 实机确认 UART 全通后：`er6_log_esp_note` 在 `append_n` 成功后立即 `er6_log_session_flush(s_session)`（flush 失败仅 ESP_LOGW），保证每条启动/安装进度 note 及失败前关键行及时成为 CRC 帧落盘，意外断电 POWER_LOSS 可恢复正文。

## 网页入口（19:30曾加入只读 Flash 日志，20:50 已移除）

- 按车主 2026-12-23 晚要求，移除 `/api/flashlog` 路由与 `index.html` 的持久日志按钮/读取函数，同时移除 `er6_log_esp_read_render`；持久日志只通过 UART0 115200 的 `ER6LOG` 命令读取。
- 实机复测：`GET /` HTTP200，原安装器页面与 `/api/status`、`/api/devlog`（RAM 16KB 本机日志）保留；页面不含 Flash日志列表/导出Flash日志按钮；`GET /api/flashlog?op=list` HTTP404。原 COM7 串口命令 `ER6LOG VERSION/PING/LIST/LATEST/GET/EXPORT` 仍正常，历史日志仍保留。

## 2026-12-23 P1 安装/网络配置互斥修复（源码 + 主机模拟 + 编译 + COM7 刷写，未实车）

- 统一操作门：`main/main.c` 用 `s_op_kind`（受 `s_state_mux` 临界区保护的原子比较并设置）取代原先仅串行 shell I/O 的 `s_shell_mu`。安装整轮（版本探测→扫描→上传→install.sh→验证）、`/api/sta` Wi-Fi 配置/断开/重连、`/api/carip`、`/api/check|download|install`、`/api/log`、后台状态刷新与自动 STA 重连（STA_START/重试定时器）全部以非阻塞原子 try-acquire 取得同一操作权限；无“先检查再取锁”窗口，无排队等锁。`/api/status` 只读缓存，完全不取门、不做网络 I/O。
- 冲突响应：安装或网页长动作进行中 `/api/sta`、`/api/carip`、重复 `/api/install|check|download`、`/api/log` 立即 409 `busy: …`，不读 body、不改 NVS/Wi-Fi/缓存/探测；安装任务忙碌时只记一条 deferred 日志并 200ms 后重试，不计失败、不改 LED。`/api/status` 始终立即 HTTP 200，返回本地/缓存快照并显示当前操作；`/api/devlog` 保持本地可读。
- 自动重连：`op_try_begin_reconnect` 在**同一次** `s_state_mux` 临界区内完成：空闲则取得 `OP_RECONNECT` 并清 pending，忙碌则置 pending；`sta_auto_connect` 用它取代原先分开的 try-lock 与置 pending。释放 `op_end` 后若有 pending 触发一次重连；不存在“安装刚好在检查与置 pending 之间结束而漏掉重连”的窗口。安装/配置持权期间自动重连仍延迟。
- 状态缓存：`/api/status` 只读 `s_cache_*` 快照；`installer_attempt` 合并 probe 命令（版本/timer/端口 + AUTOUPDATE_VERSION + ro 标记）同时刷新缓存；安装任务退出后低优先级 `status_cache_task` 每 5s 在 `OP_SHELL_QUERY` 内后台刷新（安装运行时不与安装争门）。网页与自动安装不再因状态查询被同步网络操作阻塞或推迟。
- 网页长动作与超时未知状态：`h_action` 取得 `OP_CAR_ACTION` 后用 ESP-IDF `httpd_req_async_handler_begin` 把命令交给单 worker（`car_action_task`，队列容量 1），HTTP handler 立即返回。网页 check/download/install 命令被 `flock` 包装（`/tmp/er6-web-action.lock`，子进程继承 FD）。worker 在通信超时/输出丢失（`CAR_EXEC_CMD_FAILED`）时**不把超时当安装结束**：先置 `s_remote_task_unknown` 再释放 `OP_CAR_ACTION`；此后所有冲突操作被 `OP_REMOTE_UNKNOWN` 拒绝并返回 409“车机任务状态未知（上次网页命令超时，可能仍在运行）”，`/api/status` 显示未知/等待确认。worker 继续在后台以 `OP_REMOTE_VERIFY` 探测车机锁是否空闲且 `/data/hellocar/.update-lock` 不存在，确认后才清 unknown 并恢复操作；若 10 分钟隔离期仍无法确认，则隔离到期释放以允许恢复（仅写入 ESP_LOGW 日志与 Flash note；到期后 `s_remote_task_unknown` 清除，`/api/status` 恢复普通空闲/缓存显示，不再显示未确认）。自动重连在未知状态下仍可用（用于恢复连接），新网页动作即使隔离到期也会被车机 flock 包装立即以 `ER6_WEB_ACTION_BUSY` 拒绝并发执行。async/队列失败路径回 503 busy 且先释放权，未执行命令。
- 安全释放：`/api/sta`、`/api/carip`、`/api/check|download|install`、`/api/log` 等用 locked 内层函数 + 唯一外层 `op_end`，所有早退/失败/超时路径都释放（超时释放的是 worker 所有权，同时进入 unknown 隔离，不等于任务结束）；`installer_task` 用 `installer_attempt` 枚举返回，DONE/STOP/RETRY 都在 `op_end` 后退出/延迟，失败三次的 LED=FAULT/日志语义保留。
- 页面刷新：`index.html` 的 `refresh()` 不再因 `busy` 跳过定时状态刷新（`if(refreshing) return;`，仍单飞）；异步长动作期间同一页面也会取得 `/api/status` 的 HTTP 200 忙碌快照；内联 JS `node --check` 通过。
- 验证（2026-12-23 22:09 安装链路复核修订，已刷写 COM7、未实车）：home-ai ESP-IDF 5.5.7 `idf.py build` **0 warning / 0 error**；app **3,781,008 B** SHA-256 `523127098070ea989976991333907bcf71990dd6b9219b1a5798a26b38cc7d88`；ELF **13,340,992 B** SHA-256 `e65e9603d3dbc2b7d5b469a7acea9a63fc3d15b325d4cb7e67fe7b3ea63386af`（源码 89,046 B SHA-256 `839678ff14270868878f2423481484af4059c74aa1a3f653183db5dfa6c3e0e7`）。本地 `dist/` 已更新为本次新编译产物（`er6-installer.bin` 3,781,008 B；`er6-installer-merged.bin` 3,846,544 B SHA-256 `6d15eefc56e88fc2294d5bb840a10b6709725999ecbbfdadef37a36daa9cb745`；bootloader/partition-table 哈希不变；旧 dist 备份 `work/dist-pre-installchain-20261223-2205/`；`SHA256SUMS` 已核对）。2026-12-23 22:09 本地 esptool 刷写 COM7 merged 0x0 成功（Wrote 3,846,544 bytes、Hash of data verified）；串口复位启动日志 `ELF file SHA256: e65e9603d...` 与本次 ELF 一致，SoftAP **ER6-Setup**、HTTP server、installer task 正常启动（STA 默认热点不在，reason 201 预期）。`host_test/` 执行 `bash host_test/run_tests.sh` → **CHECKS=154 FAILS=0，test_exit=0**；ASan/UBSan 同样 **154/0**、运行时 stderr 空；结果存 `host_test/results/`。
- 主机新增验证：T09 并发竞争 3000 轮（owner `op_end` vs `sta_retry_cb`），每轮恰 1 次 `esp_wifi_connect`、pending=0、gate free；T05 超时后 unknown 为真、冲突 sta/action/log 409 且零副作用、status 200 未知、验证器确认锁空闲后才允许 sta；T08 活跃异步动作期间 status 即时 200 busy 快照、重复 install 409、超时进入 unknown 后由验证器清除；T10 status 零网络读取与缓存字段/刷新 helper 验证。
- 安装链路复核（22:04）：只读审计 installer_task→installer_attempt→find_and_install（STA/AP、4444 one-shot）→install_autoupdate step0–4 及内嵌 v8 transition，修复两类确定性误报成功：① “已安装”快速路径原先只看 `AUTOUPDATE_VERSION>=8`，现在同时要求 `T=enabled` 且无 `.update-hold`（缺失/disabled/hold 时 FAIL/STOP、LED_FAULT、写 FAIL 日志，不再报告成功）；② step4 现在要求版本 `>=8`（接受 v8 自升级到 v9 的竞态）、timer `enabled` 且必须显式出现 `ER6_NO_UPDATE_HOLD`，存在 `.update-hold` 不再绿灯。`INSTALLER_PROBE_CMD` 增加 `.update-hold` 标记；T11 覆盖合法已装 DONE、timer disabled STOP/FAULT、`.update-hold` STOP/FAULT，以及 verify 接受 v9/拒绝 disabled、v7、hold、缺少 hold 结果。
- 限制/剩余风险：已完成主机桩 + ESP-IDF 编译 + COM7 刷写与串口启动验证；未连接车机/未实车验证真实 esp_http_server async/flock 行为、Wi-Fi 事件时序、双核/看门狗；主机测试未直接覆盖 DONE/STOP、async begin/队列失败注入、并发重连压力（T09 仅压力 op_end vs 重试回调）和 10 分钟隔离到期；验证锁探针依赖车机 `flock` 可用且 `/tmp`、`/data` 可写（v8 updater 本身要求 flock），真实车机 4445 并发连接能力未核；外部热点掉线仍可能使安装失败，自动重连被推迟到权限释放后；`/api/sta` 在应用 `esp_wifi_set_config` 后 NVS 保存失败仍沿旧逻辑返回 500 但驱动已切新配置（既有问题）；慢客户端 body 读取持权受重试约束无总时限。安装两轮尝试间 2s 间隙不持门（有意允许改网）。 安装链路未验证：车机应用 VERSION 当前值未知（v8 transition 仅支持 v17/v22，其他版本会保留 `.update-hold`，新固件会报失败/红灯而不再误报成功）；车机是否具备 `flock`/`timeout -k`/`openssl`/`cmp` 等 v8 前置工具尚未实车核对；真实 4445 在停止服务期间是否保持、4444 one-shot、AP DHCP lease、1.5 MB 上传 30s/300s 超时、`/data` 只读根恢复与重启恢复均待实车确认。
