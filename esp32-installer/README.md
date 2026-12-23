# er6-installer — ESP32-S3 一键安装器（STA only）

这是给 ER6 车机安装/升级 er6-autoupdate（先走 v7→v8 救援过渡混合包）的 ESP32-S3 固件。当前构建为 **审查后修复版（2026-12-23）**：已编译、做主机侧测试，**尚未实车验证**。

- 本机参考构建（用私有 `wifi_secret.local.h` 编译，二进制不进公开仓库）：app 3,715,568 B，SHA-256 `cb6cd0d42d8857595d18d33bc2b9888dfcc1fc73d663cf9e1e0c7e47cf6eaebf`；merged 3,781,104 B，SHA-256 `59d729d380ee29372ed89192c7cbc41e841e0aa7795e087c0e8e2d073c582184`。
- 公开仓库只含脱敏源码，**不含 `dist/` 预编译二进制**；请按自己的本地 `wifi_secret.local.h` 构建（二进制会不同）。app 占 4 MB factory 约 88.6%，剩约 0.48 MB。

## 工作流程

1. 原生 USB 口（GPIO19/20）伪装成 CDC-ACM 串口，iSerial 携带和 mg6-inject 相同的 94 字节注入载荷；车机 udev 以 root 执行，开出 **4444 一次性** root shell（新车/未固化 4445 时）。
2. 固件是 **STA only**（不开 SoftAP）：默认连接编译期配置的热点。**真实热点凭据不写入 main.c**：复制 `main/wifi_secret.local.h.example` 为 `main/wifi_secret.local.h` 填入自己的 SSID/密码；该文件被 `.gitignore` 排除，不随仓库公开（本机开发目录有私有版本，勿外传）。没有该头文件时编译使用占位值，不能自动联网。首次启动或 NVS 里没有 `sta_ssid` 时用这套默认值；页面可改 SSID/密码，成功后写 NVS 并重连。
3. ESP32 先探测车机固定 IP（默认 `192.168.43.10`，单次连接超时 2,000 ms）：
   - `4445` 常驻 root shell：先 TCP 连接并立即关闭（持久服务可重连），成功后重连用于安装。
   - 若 4445 不命中，则直接连接同一个固定 IP 的 **4444 一次性**口；**连接成功就立即在这个 socket 上安装**，不做“先探针再重连”，因为一次性监听不能被消费两次。自动扫描模式只扫 4445，不走 4444。
   - 固定 IP 不在当前网段（换热点）会清空并自动扫描。固定 IP 在网段内但无应答时**不会**自动清掉：新车的 4444 可能晚几秒才打开，固件会持续每轮直接试 4444（只有 STA 拿到 IP 后才开始试）。同网段内车机 DHCP 换址时，请在网页改车机 IP 或留空切自动扫描。扫描到 4445 后把新 IP 写入 NVS，恢复固定 IP 快路径。
   - 全 /24 扫描：每主机 60 ms，仅作为 hint 为空或恢复手段。
4. 找到 shell 后上传内嵌的 **v7→v8 救援过渡混合包**（`er6-autoupdate/install.sh` + `updater-transition/`；base64，MD5 `f8e98706e225858ac589cd894ea71985` 校验）：先停 `hellocar-daily`、等 `/tmp/hellocar-run` 消失、等 bt.service active、等 `er6-autoupdate.service` 空闲，再解压、跑 `install.sh`（v7 快照 + guard 事务、自动回滚、v8 调度器/引擎/ota-trust/timer）。安装后验证 `/data/hellocar/AUTOUPDATE_VERSION` ≥8 且 timer `enabled`。任一步失败最多重试 3 次，之后红灯常闪等待断电重启。
5. 之后拔掉 ESP32。车机切到能上网的网络后由 v8 更新器按 timer 自己从签名 HTTPS 源拉新包。

## 网页

ESP32 作为热点客户端获得 IP 后，手机/电脑连同一热点，浏览器打开 `http://<ESP32 IP>/`（串口日志 `STA got IP`，或热点已连接设备里找 `er6-installer`；**不是 192.168.4.1**）。

- 状态：车机 IP、固定车机 IP 设置、4445/4444 是否监听、Hellocar 版本、自动更新器版本、timer、上次 4445 探测、STA 状态。4445 不可达时读不到版本会显示“未知”，不会误报“未安装”。
- 按钮：检查更新 / 下载 / 安装 → 经 4445 跑 `er6-autoupdate.sh check|download|install`；查看日志 → 经 4445 读 7 个日志尾部（各 40 行/1.2K）+ 状态 + 工具预检；复制日志 → 写入剪贴板（非 HTTPS 时用 textarea 回退）。
- “保存车机 IP”：设置固定 IP，或留空切换自动扫描；保存到 NVS。换 Wi-Fi 到新 SSID 时自动清空固定 IP 并改为自动扫描。
- “保存并连接” Wi-Fi：SSID 1–32 字节；密码留空（开放网络）或 8–64 字节。**POST 表单**，不把密码放 URL。
- **所有写操作都是 POST，并必须带 `X-ER6-Request: 1`**（页面已自动带；若带 Origin/Sec-Fetch-Site 还会校验同源）。GET 只能读首页/状态/日志。
  ``` 
  curl -X POST -H 'X-ER6-Request: 1' http://<ESP32 IP>/api/check
  curl -X POST -H 'X-ER6-Request: 1' http://<ESP32 IP>/api/carip -d 'ip=192.168.43.10'
  curl -X POST -H 'X-ER6-Request: 1' http://<ESP32 IP>/api/sta --data-urlencode 'ssid=Faraz' --data-urlencode 'pass=<password>'
  ```
- 写操作仍是同步执行：下载/安装期间状态刷新不会完成（页面有单请求防重入，不会堆叠）。只允许可信隔离热点；4445 是无鉴权 root shell，HTTP 也只有 CSRF 防护/同源校验，没有用户登录或 token。真实热点凭据只保留在未跟踪的 `wifi_secret.local.h` 与据此构建的本地镜像中；**公开仓库只分发脱敏源码，不包含 `dist` 预编译镜像**，使用者配置自己的本地凭据后构建。

## 用 / 刷机

板子：ESP32-S3 N16R8（小丫板 / DevKitC-1 等效；16 MB Flash）。原生 USB 口接车机；CH343/CH340 串口 115200 是日志口。

1. 按住 BOOT → 短按 RST → 松 BOOT 进下载模式。
2. 三文件刷法（**不碰 NVS/phy_init**）：
   ```
   esptool --chip esp32s3 --port <COM口> -b 460800 --before no-reset --after hard-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB 0x0 bootloader.bin 0x8000 partition-table.bin 0x10000 er6-installer.bin
   ```
   **注意：** `er6-installer-merged.bin` 从 0x0 整段写入，包含 0x9000–0xFFFF 的 `0xFF` 填充，**会清掉 NVS（保存的 SSID/密码、car_ip）和 phy_init**，恢复源码默认 STA。要用合并镜像一条命令：
   ```
   esptool --chip esp32s3 --port <COM口> -b 460800 --before no-reset --after hard-reset write-flash 0x0 er6-installer-merged.bin
   ```
   若想保留已配网信息，请用上面的三文件命令。**无论哪种，刷完都拔掉 USB 再插回（断电重上电）一次，新固件才生效**（CH340 自动复位实测不可靠）。
3. 原生 USB 口插车机 USB。车机连同一个手机热点。
   - 车机已有 4445：等它自动安装。
   - 未固化 4445：插板后按车机三键重启做一次 4444 注入；板子会优先试 4445，不中则直连 4444 完成安装。前提是车机热点 IP 与固定 hint 相同（默认 192.168.43.10）；若不同，先在网页设置正确的车机 IP，或留空自动扫描（自动扫描只找 4445）。
4. 灯/语音：绿灯闪=搜索/安装中；红灯闪=连上但安装失败（最多 3 次后停止）；灯灭+语音“安装完成，可以拔掉开发板”=完成；开机发现已是 v8+：灯灭+“自动更新器已安装，可以拔掉开发板”。
   板载 WS2812 在 GPIO48；I2S 喇叭 DOUT=GPIO39、BCLK=GPIO40、LRCK=GPIO41（MAX98357A）；其他板型引脚不同可能无声/无灯，不影响安装。串口（CH343 115200）会打进度。
5. 拔掉 ESP32；车机联网等更新器工作。

## 可靠性与测试（2026-12-23 修复版）

- 修复了 `EMBED_TXTFILES` 尾 NUL 被算入 base64 长度导致的 `b64 size mismatch`：现在用 `strlen(autoupdate_b64_txt_start)` 取 1,514,188，上传期望 1,514,188 + 1,683 行 = 1,515,871，与车机实收一致。
- 发送/读取改为 O_NONBLOCK + poll 截止时间：`send_all` 不再无限阻塞；`wait_marker` 用 KMP 跨块找 marker，输出超过输出缓冲仍继续读并丢弃尾部，不忙等、不假超时。命令超时不再被当作“不可达”重复执行有副作用动作。
- 共享状态加锁/快照；`/api/sta` 用 POST body 解析并校验长度；`/api/carip` 校验 IPv4；`IP_EVENT_STA_LOST_IP` 清状态。
- home-ai / ESP-IDF 5.5.7 编译：0 warning、0 error；`dependencies.lock` 已放回源码（解析 esp_tinyusb 2.4.0、led_strip 3.1.1、tinyusb 0.21.0~6）。
- 主机测试（从实际 main.c 抽取函数，gcc + socketpair）：20 项通过（marker 跨块、5000 B 输出 / 16 B 缓冲、超时截断、EOF、stalled send deadline、IPv4 校验、URL 解码、path 精确匹配）。`index.html` 脚本 `node --check` 通过。
- 未实车验证：4G/手机热点环境下的连接、4445/4444 实际安装、页面交互与 OTA 结果。未对物理断电、完整 HTTP 端到端写测试。**当前构建仍不是公开验证版。**
