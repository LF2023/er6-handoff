# er6-installer — ESP32-S3 安装器（APSTA：ER6-Setup 直连 + 可选 STA）

2026-12-23 晚更新：ESP32 **常驻自己的 WPA2 热点，车机可直接连它，不再需要手机热点中转**。同时保留原 STA（连 Faraz 手机热点）路径作备选。当前固件还带**本机 RAM 日志**（网页 /api/devlog），并已集成**独立的 Flash 持久运行日志 v1.2 C 模块**（er6log 分区，COM7 实机验证）。

- 常驻热点（AP）：SSID **ER6-Setup**，密码 **er6car2026**（固定安装器默认值，非个人凭据）；ESP32 地址 **http://192.168.4.1/**，DHCP 给客户端分配 192.168.4.x。此热点**不能上外网**。
- 本机最终构建（含 Flash 日志，用私有 `wifi_secret.local.h` 编译；含真实凭据的二进制不进公开库）：app **3,776,848 B** SHA-256 `a00f202eb7e85ce6f8bcfa364b2e9eacbfdd16911f01a883657f36f1b5aeeef6`；merged **3,842,384 B** SHA-256 `487635a6b4d0ebc78452b0302d2a95aa2b0434ee4955e6cbc4e94092a4c56f40`；ELF SHA-256 `aa0b814c3952ced98426105b7ae49006e416d1fe00b9a796b4ea1a65414f89d8`；bootloader `c950002c…`；partition-table `73a18b28…`（含 er6log）。
- 公开仓库只含脱敏源码，不含 `dist/` 二进制；`main/wifi_secret.local.h` 被 .gitignore 排除，复制 `wifi_secret.local.h.example` 填自己的 STA 凭据后构建（没有该头文件时用占位值）。AP 默认值来自源码 `AP_SSID_DEFAULT`/`AP_PASS_DEFAULT`。
- 构建验证：home-ai ESP-IDF 5.5.7，0 warning / 0 error；COM7 刷写最终 merged 返回 Hash of data verified，启动 ELF SHA `809e7c66…`；COM7 真实 UART0 读取验证见下方 Flash 日志章节。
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
- 写操作仍同步执行（下载/安装期间会等，页面已做单请求轮询防堆叠）；无真正登录 token。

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
- 保留：`GET /api/devlog` 的 RAM 16KB 日志仍在；Web/APSTA 安装逻辑未改。网页阶段已新增只读 GET /api/flashlog 与页面入口，详见下节。
- 无 RTC/SNTP：`start_ms` 在时钟未校准时取开机毫秒（显示为 1970-01-01 UTC + uptime）；顺序以 seq 为准。UART0 交互、真实 esp_partition 跨复位持久化和 HTTP 只读接口已实机验证；真实掉电撕裂、看门狗/并发、实车安装流程尚未验证。
- 回滚：完整原始备份在 `C:/Users/xiagu/er6-prep/work/er6-installer-pre-flashlog-integration-20261223-184210`；把其中 main/CMakeLists.txt、main.c、partitions.csv、sdkconfig.defaults、README.md 等拷回并删除六个新模块文件后重编即可（不要动 `main/wifi_secret.local.h`）。
- 最终集成版本（2026-12-23 19:30 构建，含网页只读 Flash 日志）：app 3,776,848 B SHA-256 `a00f202eb7e85ce6f8bcfa364b2e9eacbfdd16911f01a883657f36f1b5aeeef6`；merged 3,842,384 B SHA-256 `487635a6b4d0ebc78452b0302d2a95aa2b0434ee4955e6cbc4e94092a4c56f40`；ELF 13,322,448 B SHA-256 `aa0b814c3952ced98426105b7ae49006e416d1fe00b9a796b4ea1a65414f89d8`；bootloader `c950002c…`；partition-table `73a18b28…`（含 er6log）。**已写本地 dist、烧 COM7 Hash verified；实机启动 ELF aa0b814c…，UART0 的 ER6LOG VERSION/PING/HELP/LIST/LATEST/GET/EXPORT 与 CLEAR BUSY 实测正常；复位后旧 RUNNING 变 POWER_LOSS 且已提交正文可读。** 未实车验证车机安装流程。
- 主机测试（本地 C 核心）：1190 checks 0失败、ASan/UBSan RC=0、隐私差分117例安全失败0、随机JSON fuzz400/400、5个golden快照逐字节一致；详细维护记录不随源码公开。

- 19:10 实机 UART0 RX 修复：console 读改为 `uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0)` + `uart_read_bytes()`（RX-only driver，不调用 uart_vfs_dev_use_driver，保留 console VFS 的 ESP_LOG TX 路径）；`er6_log_esp_start_console()` 提前到 app_main 早期；CMake REQUIRES 加 `esp_driver_uart`。boot 日志应为 `UART0 line console ready ... rx=uart_driver`。

- 19:14 UART0 RX 第二次修复：在 `uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0)` 之前显式 `uart_param_config`(115200 8N1) + `uart_set_pin(UART_NUM_0, GPIO43 TX, GPIO44 RX)`；只有 param/pin/install 全成功才启用驱动读。启动新日志：`UART0 RX driver ready: 115200 8N1, TX GPIO43, RX GPIO44`，收到数据时 `UART0 RX active ...` / `UART0 RX line: N bytes`（无敏感内容）。

- 19:17 实机确认 RX 已通后，console 回复 `con_write` 在 `s_uart_driver_installed` 时改走 `uart_write_bytes(UART_NUM_0, ...)`（≤256B 块、≤0 重试 5 次/2ms、每 8 次 vTaskDelay(1)）；无 driver 时保留 `write(STDOUT_FILENO)`。`tx_buffer_size=0` 时 uart_write_bytes 每调用阻塞至该块发送完并返回原长度。

- 19:19 实机确认 UART 全通后：`er6_log_esp_note` 在 `append_n` 成功后立即 `er6_log_session_flush(s_session)`（flush 失败仅 ESP_LOGW），保证每条启动/安装进度 note 及失败前关键行及时成为 CRC 帧落盘，意外断电 POWER_LOSS 可恢复正文。

## 网页只读 Flash 日志（19:30）

- 新增只读 GET `/api/flashlog`：无参=`op=list`；`?op=list` / `?op=latest` / `?op=export` / `?op=get&seq=N`（N 为正整数）。响应为与串口 LIST/LATEST/GET/EXPORT 相同的已脱敏 UTF-8 文本，`text/plain; charset=utf-8`、`Cache-Control: no-store`。错误：400 参数/op 错，404 get/latest 未找到，503 日志分区不可用，500 NOMEM/IO。**只注册 GET，无任何 HTTP 清除/写入口**（CLEAR 仍只串口 UART0）；GET 只读不写 Flash，与串口共用同一 mutex。
- 网页新增“持久 Flash 运行日志（只读）”卡片：Flash日志列表 / 最近Flash日志 / 导出Flash日志按钮、序号输入 + 按序号读取；输出走现有 `#out.textContent`（防 XSS），沿用 busy 防重入与 5s 状态刷新；原 RAM 本机日志保留。
- 19:30 构建（home-ai IDF 5.5.7，warnings=0 error:=0，仅 `idf.py build`+`merge-bin`）：app 3,776,848 B SHA-256 `a00f202eb7e85ce6f8bcfa364b2e9eacbfdd16911f01a883657f36f1b5aeeef6`；merged 3,842,384 B SHA-256 `487635a6b4d0ebc78452b0302d2a95aa2b0434ee4955e6cbc4e94092a4c56f40`；ELF 13,322,448 B SHA-256 `aa0b814c3952ced98426105b7ae49006e416d1fe00b9a796b4ea1a65414f89d8`。**已在 COM7 实机验证 HTTP：** GET / HTTP200 页面含新按钮；/api/flashlog?op=list 200（755B，含持久历史+当前RUNNING）、latest 200（536B）、get&seq=15 200、export 200（3172B，6条）、重复list字节一致；op=clear/缺seq/非数字400、get99 404、POST405。读取不写Flash，CLEAR仍仅串口。
