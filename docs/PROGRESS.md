# 项目进度

工作目录：C:\WebDAV\ER6-AliOS。更新于 2026-12-18。

1. 已建立项目档案，录入车主交接版本与设备。七击软件版本号无效，后续跳过。
2. 已完成首轮公开资料筛查。同配置导航及音乐的原厂能力有实车评测可查，2021 款硬件变更有报道。本车 SoC、内核、应用框架、工程模式、授权安装入口、适配固件及恢复手段仍待验证。详见 RESEARCH.md。
3. 已编写单地址 Windows TCP 诊断脚本。尚无经车主核对的车机局域网地址，无实车端口结果、授权 Shell 或系统写入记录。
4. 下一步：取得主机零件号（优先用维修单、授权网点或已有界面）；车机与电脑同网时核对车机 IPv4，执行只读连通性检查。并行可据既有配对条件验证高德发送到车和蓝牙播放。取得厂家回复后再决定原生应用及恢复研究路径。

5. 已复核本车照片中的版本、容量、地图与升级状态。闲鱼图显示另一设备的 771117P，已作为售后查询线索归档。无需重拍已有版本页。
6. 本机回环测试生成五条 TCP 结果并成功回读 JSON，非私网测试地址按预期被拒绝。证据见 logs/loopback-20261205-172242-8697817.json；实车检测待同网地址。

## 2026-12-05 17:58 实车局域网检测

车主提供车机地址 192.168.3.40。Windows 从以太网 192.168.3.23 走直连路由 192.168.3.0/24；三次 ping 无应答。TCP 22、23、80、443、5555 各连接一次，1.5 秒内均未建立连接。此次未获得 Shell。超时原因待查，不能据此确认各服务关闭。下一步核对路由器在线客户端中该地址的实时状态、访客网络或无线客户端隔离设置。原始结果见 [检测日志](logs/specified-device-20261205-175828-8190951.json)。

## 2026-12-05 18:31 手机地址 192.168.3.21（事后由车主确认）

电脑 192.168.3.23 通过以太网走同网段直连路由。三次 ping 均超时，TCP 22、23、80、443、5555 各试一次，均在 1.5 秒内无应答。以太网邻居项为 Stale。车主随后确认该地址属于手机。下一步以车机 Wi-Fi 详情显示的当前 IPv4 为准。见 [端口日志](logs/specified-device-20261205-183150-2770351.json)。

## 2026-12-05 手机连通性复测（192.168.3.21）

18:37 首轮 ping 收到 2/3 次应答（88 ms、8 ms），五个端口 1.5 秒内均未连通。延长至 5 秒复核结果为 22=ConnectionRefused，23=ConnectionRefused，80=ConnectionRefused，443=ConnectionRefused，5555=ConnectionRefused。见 [复核日志](logs/confirmed-device-20261205-183740.json)。


## 2026-12-05 18:45 两个候选地址对比

192.168.3.38 的 ping 收到 3/3 次回应（138–186 ms），192.168.3.40 收到 0/3 次。两者的 22、23、80、443、5555 TCP 端口均在 1.5 秒内未建立连接。电脑 DNS 缓存未提供对应设备名。只确认 .38 当时可达；两者身份待核。优先对照车机 Wi-Fi 详情页地址，或比对车机断开、重连前后路由器的在线设备变化。见 [.38 日志](logs/specified-device-20261205-184537-0969492.json) 和 [.40 日志](logs/specified-device-20261205-184537-0969496.json)。

## 2026-12-05 18:48 车机地址确认及复测

车主确认本次路由器分配给 ER6 的 IPv4 为 192.168.3.40。ping 三次收到两次应答（6 ms、47 ms），一次超时。TCP 连接时限延长至 5 秒，22 超时，23、80、443、5555 明确拒绝连接。本轮已证实局域网可达，尚无可用 Shell。下一步核对主机零件号及厂家授权的只读诊断方式。见 [TCP 日志](logs/er6-20261205-184834.json)。

## 2026-12-05 18:52 弱信号复测

192.168.3.40 的 10 次 ping 收到 5 次应答，丢包率 50%，往返延迟 14–387 ms，平均 198 ms。TCP 22、23、80、443、5555 在 5 秒内全部超时。结合上轮明确拒绝连接的记录，本轮只能确认间歇可达。见 [端口日志](logs/er6-20261205-185254.json)。

## 2026-12-05 19:00 车机复测

10 次 ping 中车机回应 4 次（106、6、187、652 ms），电脑自身报告目标不可达 2 次，另有 4 次超时。按车机回包计成功率 40%，上一轮为 50%。TCP 23、80 拒绝连接，22、443、5555 在 5 秒内超时。见 [端口日志](logs/er6-20261205-190007.json)。

## 2026-12-05 19:05 车机复测

192.168.3.40 收到 7/10 次 ping 应答，丢包率 30%，延迟 23–590 ms，平均 233 ms。上一轮收到 4/10 次。TCP 22、23、80、443、5555 均在 5 秒内超时。见 [端口日志](logs/er6-20261205-190505.json)。

## 2026-12-05 19:07 扩展端口检测

对 192.168.3.40 的 16 个 TCP 端口设置 30 秒连接上限。5000 首次在 7225 ms 建立连接，单独复测结果为 Connected（105 ms）。23、5555、8081、9000 拒绝连接，其余 11 个超时。同时发出的 10 次 ping 只有一次收到车机回包（393 ms），一次由本机报告不可达，八次超时。本次只做 TCP 握手，5000 服务类型未知。[逐端口日志](logs/er6-20261205-190713.json)

## 2026-12-05 TCP 5000 服务识别

对 192.168.3.40:5000 的根路径发送一次 HTTP HEAD。TCP 握手耗时 7.022 秒；读取响应时连接被重置，未收到 HTTP 状态码。该端口再次可达，具体应用协议、手机互联及安装能力仍无实证。

## 2026-12-05 19:11 媒体服务发现

从 192.168.3.23 成功加入 mDNS 和 SSDP 组，45 秒内未收到源地址为 192.168.3.40 的组播公告；主动发送 AirPlay、RAOP 与 UPnP MediaRenderer 标准发现查询后，12 秒内没有来自车机的回复。当前路由环境及弱信号限制阴性结果。公开资料确认 ER6 车型有 BYOD 宣传，但未找到其使用 TCP 5000 的证据。下一步核对车机“多用户随心控”入口及其连接说明。见 [监听日志](logs/media-announcements-1796469090945.json) 和 [发现日志](logs/media-discovery-1796469079990.json)。

## 2026-12-05 19:19 安装途径问询复核（只读）

车主问 192.168.3.40 如何安装软件。本机无 PowerShell 7（PATH、Program Files、逐用户目录均未找到 pwsh），Test-Er6Lan.ps1 无法执行，改用 bash /dev/tcp 只做 TCP 握手、未发数据：22 六秒超时，5555 约 2.6 秒连接失败（未能区分拒绝与不可达），5000 128 ms 握手成功；ping 两次均由本机 192.168.3.23 报目标不可达，非车机回包。与 19:07 记录一致：ADB 端口未开，5000 协议未知，无网络安装通道。已答复车主：尚无经实证的第三方安装入口，可行路径为车机自带商店、售后授权渠道、手机互联；本轮未做任何写入。

## 2026-12-05 19:24 第三方 APK 专项检索

车主选定「特定安卓 APK」方向。四角度检索（firecrawl MCP）：无适用于斑马 3.0-Pro/770883P 的公开安装方法；名爵ONE 车主 2024 年实测 adb/U盘/助手类全失败；网传 appsinstall+1.apk 法经全文核实属吉利帝豪GS（GKUI），斑马「破解」说法疑指老款 RX5，均不适用；pcauto/b2bwiki 教程为 AI 内容农场；现款 AliOS「兼容安卓」宣传不覆盖 2020 款。来源与证据分级见 RESEARCH.md 同日节。下一步：车主给出目标 APK 名称，查其斑马/AliOS 原生版或小程序版。

## 2026-12-11 本车刷机系统照片复核

证据为车主于 2026-12-09 拍摄的[刷机菜单](飞凡er6/IMG_20261209_144503.jpg)和[系统信息页](飞凡er6/IMG_20261209_144528.jpg)，本轮只读照片，未对车机执行任何操作。

- 菜单显示“斑马刷机系统 版本：03”，提供重启、YunOS/V850/屏幕/地图/触摸屏升级、擦除 Cache 和 Data、系统回滚及系统信息等入口。菜单存在不代表已有适配安装包、第三方 APK 安装入口或安全恢复条件。
- 本车实测为 A/B 两槽位，当前运行 SYSTEMB。SYSTEMA(prop) 为 PAS28AVN770760P，SYSTEMB(prop) 为 PAS28AVN770883P；对应 emmc 版本分别为 v2.0.2008071507、v2.0.2009301620。B 槽与既有本车软件版本 770883P 相互印证，A 槽保留较旧构建。
- 硬件版本 2.4.7.1.5、V850 37.3.7.0、R178 1.4.6.0 与既有记录一致；另见 Board type 0xCC、Vehicle type 0x24、TPfw 0x0001、Emmc version 5.0，内部标识含义仍待厂家资料核实。
- “系统回滚”仅是未测试的菜单项，不能据此认定可安全恢复。阻塞仍为主机总成零件号、适配固件、厂家授权操作与恢复说明；下一步以维修单或授权网点核对屏幕 HW Number 字段是否对应主机零件号，并取得厂家授权资料。未取得前不选择升级、擦除或回滚。
- 原图含 VIN、MAC 及其他设备唯一标识，按项目规则不将具体值录入文档。

## 2026-12-11 官方升级包检索

按本车 770883P、硬件 2.4.7.1.5 及 A/B 槽构建号检索官方站点、精确版本号、升级包与服务公告。未找到由厂家公开提供且能核对至本车的 YunOS 升级包，也未找到 770883P → 771117P 的官方升级说明。公开实测仅能证明另一辆 2021 款新动版也使用 770883P，不能证明可跨年款或硬件升级；通用 U 盘教程和其他车型包均排除。

当前阻塞不是下载工具，而是厂家适配信息、服务公告与恢复条件。下一步通过飞凡官方服务页、在线客服、授权网点或 400-820-8288 查询 770883P → 771117P 是否有适用于本车的工单，并索取升级内容、零件号限制和失败恢复方案。证据与来源分级见 RESEARCH.md 同日节。本轮未下载固件，未对车机执行任何操作。

## 2026-12-17 ER6 原屏 HiCar 可行性与本地源码

车主指定连接手机为 Mate 30。华为[支持机型](https://consumer.huawei.com/cn/phones/hicar/available-phone/)列出 Mate 30 和 Mate 30 5G（EMUI 10.0 或 HarmonyOS 2.0 起），实际系统待核。[车型清单](https://consumer.huawei.com/cn/phones/hicar/available-car/)未检出 ER6。已复核本地系统页和刷机页照片，770883P 匹配作者目标版本，主机零件号、Linux 内核和指令集仍未在本车确认。历史局域网探测无法判断是否支持 HiCar。

本地 [banma-er6-linuxplay](banma-er6-linuxplay/README.md) 的 origin 为 LF2023/er6play，upstream 为 lampofaladdin/banma-er6-linuxplay，两者 main 均为 68463561846cbb04b9fa4b0c3b9851c86f31627e。另一次浅克隆传输停滞后中止，保留完整克隆，git fsck 通过。运行 tests 下三份 test_host* 离线测试，Node 报告 32 通过、0 失败。模拟测试未覆盖车机、手机、ESP32-S3 或 HiCar。

- [车机宿主](banma-er6-linuxplay/er6/linuxplay/host_er6.js) 第 39–45、357、518、779、893–930、1131 行分别可参考 H.264 硬解和 Wayland、ALSA 输出、通话、麦克风、触摸和引擎接口。坐标、音频焦点、原车来电、倒车优先及退出恢复需在新方案重新验证。启动器依赖独立 CarPlay 引擎，未见 HiCar 接收实现。[上游说明](banma-er6-linuxplay/upstream/linuxplay/README.md)第 35 行明确无 USB 直连，不能据此选购要求有线 CarPlay 的转换盒。
- 本地 ESP32S3 项目 sdkconfig 选择 BREAD_COMPACT_WIFI_CAM，main/CMakeLists.txt 对应 bread-compact-wifi-s3cam，config.h 第 58–59 行将屏幕 SPI 分配到 GPIO20/19，与原生 USB 共脚。旧接线表另有 47/21 方案，实物待核。S3 只作辅助开发板，不能补齐 HiCar 协议。保留小丫现有固件。
- 原屏路线优先确认是否有适配 770883P 的授权接收端。华为[准入](https://developer.huawei.com/consumer/cn/doc/DP-HiCar-Guides/apply-cooperation/)和[开发自测试](https://developer.huawei.com/consumer/cn/doc/DP-HiCar-Guides/development/)要求 Linux 合作方提供工具链，再取得匹配 SDK。未找到本机适配包、厂家授权安装入口或已验证恢复方案。缺任一项都暂不部署。若接受独立显示，可查[华为适用周边](https://consumer.huawei.com/cn/phones/hicar/available-peripheral/)中的车载智慧屏。未运行设备工具、未刷板、未连接或写入车机，未推送。

## 2026-12-17 公开 ER6 无线 CarPlay 仓库评估（只读）

车主提供 GitHub 仓库链接并告知已 fork。本轮只读克隆核对，未对车机或本机做任何写入。

- 仓库：lampofaladdin/banma-er6-linuxplay（2026-12-17 创建，单提交，非 LinuxPlay 官方发布）；车主 fork：https://github.com/LF2023/er6play （2026-12-17T14:58:50Z 创建，HEAD 与上游一致，无自有改动）。
- 内容：飞凡 ER6（v3.1.0 770883P，Linux 4.4.84 / ARMv7）无线 CarPlay 适配记录。经 Pico/ESP32-S3 USB iSerial 注入 udev 命令取 root（4444 一次性 → 4445 常驻无鉴权 root shell），写 `/data/linuxplay`、`/data/carplay` 与 systemd 自启服务，会话期间接管原厂蓝牙/热点/音频，结束恢复原厂蓝牙。
- 离线核验：`checksums/baseline.sha256` 291/291 通过；1040 增量包 8 个文件 MD5 与仓库源码一致。实车结论为作者自述，未独立验证；作者列出的边界见 RESEARCH.md 同日节。
- 与本车：软件版本 V3.1.0（770883P）与内核构建日期（2020-09-30）一致；仓库未记硬件版本 2.4.7.1.5 / 主机零件号，不能逐项确认硬件同源。
- 结论：不改变“无公开第三方 APK 安装入口”；此前“无 Shell、无公开 root 方法”的阻塞出现公开路线，但属非厂家授权漏洞利用与持久系统修改，按 AGENTS.md 须车主明确确认后才可考虑。本轮未执行。
- 下一步：若车主决定评估该路线，先核对本车硬件版本/主机零件号是否与仓库对象一致，再说明对象、影响与恢复条件并取得针对该操作的确认；否则仅作资料保留。

## 2026-12-17 23:23–23:29 Mate 30 Pro 5G 与 Windows 电脑投屏验证（北京时间）

本轮只涉及手机 USB 和本机。型号、版本见 [HARDWARE.md](HARDWARE.md)。手机启用华为 HiCar 14.2.0.400。未找到适配 770883P 的车端 HiCar SDK 或授权安装包。[华为 Linux 集成](https://developer.huawei.com/consumer/cn/doc/DP-HiCar-Guides/development/)需要车机工具链。车连易 [X1HI](https://cn.carlinkit.com/x1hi) 和 [U2HW](https://cn.carlinkit.com/u2hw) 要求有线 CarPlay。[宝马 HiBox 手册](https://ae01.alicdn.com/kf/S320f4cf2c22d40cc8a3cf54d119bf95eK.pdf)存在无线桥接示例，未证实兼容 ER6 或 LinuxPlay。

### 自研投屏实验

手机缺少 screenrecord。使用电脑现有 scrcpy 5.1 经已授权的 USB 调用 OMX.hisi.video.encoder.avc。未装 APK。scrcpy 临时服务关闭声音、输入控制、剪贴板和唤醒，Windows 命名管道内存接收，FFmpeg 转 Annex B，校验 SPS/PPS/IDR、逐帧解码数量与输入包数相符。每组限 10 秒、最高 30 fps、目标 4 Mbps。32×40 灰度缩略图中明暗差至少 20 计为有细节，任一点相邻帧差至少 12 计为变化。没有保存媒体或应用内容。结果只证明传输与画面信号，无法判断文字可读性、持续流畅度或延迟。

| 模式及起始时间 | 尺寸 | 解码帧数 / 有细节 / 有变化 | 观察 |
|---|---|---|---|
| virtual 23:27:28 | 960×1280 | 106 / 0 / 0 | 空虚拟屏未通过画面检查 |
| fit 23:27:42 | 624×1280 | 117 / 117 / 0 | 静态，按作者屏幕推算左右各留 168 px |
| crop 23:27:56 | 960×1280 | 118 / 118 / 0 | 静态，截去手机顶部和底部各 416 行 |
| 独立屏启动系统计算器 23:28:40 | 960×1280 | 124 / 90 / 18 | 确认应用在副屏，检测到画面变化 |
| calculator 脚本复测 23:29:23 | 960×1280 | 119 / 82 / 16 | 有细节及变化，Annex B 108738 字节 |

用 node scripts/Test-Mate30Video.cjs fit 或 crop 只镜像；virtual 为空屏对照，若无细节预期失败。calculator 会在临时副屏启动系统计算器，结束时销毁副屏。仅适用单台已授权且已解锁的 LIO-AN00，勿在有其他投屏任务时使用。scrcpy 有停止服务告警，复测确认临时 jar、scrcpy 进程、测试虚拟屏及计算器活动均已退出，手机主屏尺寸仍为 1176×2400。计算器可保留系统缓存进程。

[映射模块](scripts/er6-touch.cjs)按作者分辨率和居中假设换算手机坐标。运行 node --test scripts/er6-touch.test.cjs，8 项通过，含黑边、越界、断流、隐藏时释放，仅软件模拟。未发送触控指令。

下一步先验证目标导航应用的副屏兼容性、动态帧率与延迟，若不支持则保留整屏 fit。独立屏当前依赖电脑 USB 调试服务，尚未验证普通手机应用能否独立创建同等副屏或反控第三方应用。无线、原车接收、音频、倒车优先及恢复均未验收。仅考虑厂家授权的车端接入，未操作车机、未使用仓库提权工具、未刷 ESP32-S3、未改 fork。

## 2026-12-17 23:34–23:39 GitHub 现成 HiCar 接收端复现（北京时间，Windows / WSL）

车主要求先复现、再优化。暂停自研镜像与改分辨率。选择 [Aki894/HelloCar](HelloCar/README-zh.md) 的 fc4eae2f25522aa279fda54c703554852a182c60，面向 HarmonyOS 4.2，接收华为系统 HiCar。此前只核对官方 SDK，漏掉了社区独立实现。它不提供显示界面。[同作者 CarLink 的台架记录](https://github.com/Aki894/CarLink/blob/429430405b943fd3fb5b8a261e203b85adf466eb/docs/validation.md)中，华为 HiCar 经 H3 转 CarLife 有 361.9 秒观察及后续通话确认，不能推论本车具备 CarLife。另有 [安卓接收端](https://github.com/huducat586/hicar-android-receiver) 的手机实测，要求单独的安卓接收设备。ER6 项目实证仍为 iPhone CarPlay。

- GitHub [Actions 49993721336](https://github.com/Aki894/HelloCar/actions/runs/49993721336) 原始产物 17087263722 保存在 %LOCALAPPDATA%/ER6-AliOS/hellocar-fc4eae2/receiver.zip。SHA256 与 API digest 一致，91b8bfe91099b27d6bf0ae1782a00d4c7079d727e88057ab061d5d116047df5d。核对 validation.json 提交、内层 SHA256SUMS、tools/package.py --verify，x86_64 和 ARMv7 各 106 文件校验和与 ELF ABI 均通过。两仓源码无修改。
- 本机 Ubuntu 24.04 WSL，非特权用户，QEMU 及依赖解压在独立工作目录，未系统安装。日志及程序位于 /var/tmp/er6-fc4eae2-6ovwn40e，临时目录可能被系统清理。原版 examples 的 unittest 10 项通过。按 [build.sh](HelloCar/tools/build.sh) 的测试分组运行原版二进制。x86_64 的 differential、HiSight、DMSDP、live、radio、backend、identity-init、auth、session 9 组退出码均为 0。ARMv7 使用 QEMU 8.2.2 + Ubuntu ARM glibc 2.39，除 live 和 backend 外 7 组通过，radio 仅 contracts-only。两边各含 1700 个协议差分样本，使用同一批合成用例。ARM 首次帮助输出因 head 提前关管道而报 Broken pipe，改为完整重定向后两边均正常，帮助文本一致、codec 结果相同。合成测试覆盖模拟网络和媒体通路，未验证手机无线配对、真实音频、触控或显示。
- 首次实测目标保留 800×480，见 [媒体协议](HelloCar/docs/media-protocol.md)和[触摸限制](HelloCar/src/hicar/media.rs)。先在原生 Linux 上用支持 BR/EDR + BLE 广播的蓝牙和 149 信道 5 GHz AP 验证 Mate 30 Pro 发起 HiCar，能解码出可辨画面后再谈竖屏。WSL 当前只有 eth0/lo，无蓝牙控制器和 Wi-Fi PHY。Windows 有无线设备，未转交、未切换网络。ESP32-S3 缺经典蓝牙及 5 GHz AP。未触碰手机、蓝牙配对、车机和固件。
- 实测 ARMv7 hard-float 主程序和 libcrypto 需要 GLIBC_2.34 符号，项目以 Debian 12 / glibc 2.36 为基线，使用 BlueZ 5 接口与 NetworkManager。对照[作者部署记录](banma-er6-linuxplay/docs/基础设施与部署.md)的 glibc 2.24 sysroot、BlueZ4 适配，以及作者的 P2P-GO 热点，不能直接套用。作者系统与本车系统细节应分别验证。车端保留厂家授权和恢复条件，未运行任何车机工具。

## 2026-12-18 阶段 0：LinuxPlay 路线 PC 侧准备（未碰车）

按车主“先做 PC 侧准备”的指示，在库外 `C:\Users\xiagu\er6-prep\` 完成暂存（`MANIFEST.md`、`stage/SHA256SUMS.txt`），未连接、未写入车机。

- 校验：`banma-er6-linuxplay` 基线 291/291；`root-tools/pico/SHA256SUMS.txt` 全过。
- 引擎：`upstream/linuxplay/build` + `patches/linuxplay-er6.patch` 还原 36 文件，`engine-er6.sha256` 36/36 通过（Windows 需 `git -c core.autocrlf=false apply`；默认 autocrlf 写出 CRLF 会让 11 个补丁文件校验失败）。
- 依赖：`npm ci --omit=dev --ignore-scripts` 得 134 包 17 MB，lock 中 60 个非 dev 包全部在位；引擎静态只 require `@noble/curves` 与 `multicast-dns`。
- Node：官方 `node-v16.20.2-linux-armv7l.tar.xz`（19.3 MB，SHA-256 与官方 `SHASUMS256.txt` 一致）解压至 stage，`bin/node` 74 MB。
- 认证材料：`Roylyl/LinuxPlay` 公开源码 V1.0.0 的 `resources/authentication/`（identity.pk8 67 B、certificate.p7b 607 B，与 main 字节一致），仅存 stage，未入库。
- sysroot 候选：仓库无原始 17 文件清单（来源为 MG6 交付包）；用 Debian 9 armhf `libc6_2.24-11+deb9u4`、`libstdc++6_6.3.0`、`libgcc1`、`libatomic1` 组装 16 文件。readelf 确认 GLIBC_2.17…2.24、GLIBCXX_3.4.21/3.4.22、CXXABI_1.3.9/1.3.10 覆盖 Node 16 需求；qemu-arm 下用 sysroot 加载器跑 busybox 输出 `sysroot-ok`；Node 在 qemu-arm 下段错误（strace 停在 ET_EXEC 0x10000 的 mmap MAP_FIXED，属 qemu-user 限制），待实车 `node.sh -v` 验证。
- 离线回归：`node --test tests/*.cjs` 35/35；`perl tests/test_rfcomm_parse.pl` OK；WSL unittest 20/20。
- stage：`C:\Users\xiagu\er6-prep\stage\`（112 MB）按车机路径组织，`SHA256SUMS.txt` 74 文件全 OK。
- 缺口：本车专属参数未填（`ER6_BT_MAC`、AP 密码环境变量默认值、`target.conf` 的 iPhone MAC）；`/data/carplay/lib` 内容未知；上传后需 `chmod +x`；Pico/ESP32-S3、iPhone、本车硬件同源核对均未取得或未做。
- 下一步：车主确认 iPhone 与授权后进入阶段 1（取 root）；否则停在准备态。
- 2026-12-18 车主决定：停在准备态，不进入阶段 1；后续需车主另行明确确认再继续。

## 2026-12-18 ESP32-S3 注入固件与板子核对（未刷写）

车主指示先搞定 ESP32-S3。只读核对，未打开串口、未刷写任何板子。

- 仓库固件：`root-tools/esp32s3/mg6-inject/firmware/` 三个文件在位；`esptool image-info` 显示 `mg6-inject-app.bin` 为 ESP32-S3、16MB flash、checksum 与 validation hash 均 valid；`patch_payload.py` 改 `;reboot;#` 诊断载荷再 `--main` 还原与 app.bin 逐字节一致，改后镜像仍 valid。esptool 5.6.0 在 Espressif idf6.1 Python 环境可用（命令用 `write-flash`、`--before no-reset`）。
- 本机唯一 ESP32-S3：小丫板（CH340 COM3，ESP32-S3 rev 0.2 / 16 MB），运行 xiaozhi `bread-compact-wifi-s3cam` 固件。该板型把屏 SPI 放在 GPIO19/20（原生 USB 脚），分区为 OTA 布局（app 在 0x20000）。不能直接当注入器：mg6-inject 需要 GPIO19/20 原生 USB；app-only 镜像按 0x10000 写入，依赖 0x10000 factory app 的 bootloader/分区表；改刷会覆盖小丫固件并需拆屏线。
- 待车主决定：用专用 ESP32-S3 板（仓库指定泽杰 N16R8 DevKitC，16MB，双 USB：CH343 烧录口 + 原生 USB 注入口；或 Pico），还是牺牲小丫板改装（需重写 bootloader/分区表，事后恢复 xiaozhi 并重新配网配对）。未刷写。

## 2026-12-18 小丫 ESP32-S3 改为 mg6-inject 注入器（已刷写）

车主选择“改现有小丫板”。已备份并刷写，小丫 xiaozhi 语音/BLE HID 固件暂时下线。

- 备份：整片 16 MB 读回 `C:\Users\xiagu\er6-prep\backup\xiaoya-esp32s3-full-20261218.bin`（SHA256 `e780bdfe…99e325`）。解码确认：分区表与 xiaozhi 构建一致（nvs 0x9000、otadata 0xd000、phy 0xf000、ota_0 0x20000、ota_1 0x410000、assets 0x800000）；otadata seq=1/state=2 → 活动槽为 **ota_0（0x20000）**（IDF 映射 seq−1 取模，seq=1 即 ota_0）；ota_0 与 ota_1 原为 xiaozhi 2.5.2 两个构建。
- 烧录：先误按 seq=1→ota_1 写入 0x410000（校验通过，但重启仍是 xiaozhi，确认活动槽是 ota_0），随后写 **0x20000（ota_0）**，esptool 460800、DIO/80m/16MB，`Hash of data verified`。镜像为仓库 `mg6-inject-app.bin`（SHA256 `c9aa9eef…2b84db`，主载荷 4444）。
- 启动验证：CH340 COM3 115200 串口日志出现 `[mg6-inject] ESP32-S3 USB CDC-ACM injection firmware`、`VID=0525 PID=A4A7`、94 字节载荷、`USB device built, starting enumeration...`。板子现运行 mg6-inject。
- 待做（物理）：拆掉屏在 GPIO19/20 的两根线（s3cam 板型屏 SCL=GPIO19、SDA=GPIO20）；把板子 **OTG（原生 USB）口** 插电脑/车机。当前 PC 尚未枚举到 VID_0525/PID_A4A7；接入后可用 `root-tools/tools/raw_desc_check.ps1` 核对描述符与 iSerial 载荷。
- 恢复小丫：用备份整片写回（`esptool --chip esp32s3 --port COM3 -b 460800 write-flash 0x0 xiaoya-esp32s3-full-20261218.bin`），再物理拔插 USB；刷前需把屏线接回 GPIO19/20。备份含 NVS/配对与两个 ota 槽，恢复后 xiaozhi 固件与配置应与刷前一致（待实测）。

## 2026-12-18 小丫板 USB 注入设备枚举核验通过

- 拆掉屏 GPIO19/20 线并重插 OTG 后，Windows 枚举到 `USB\VID_0525&PID_A4A7`：USB Composite Device（iSerial 为大写载荷文本）+ USB 串行设备 COM4；CH340 为 COM6（仍在）。
- `root-tools/tools/raw_desc_check.ps1` 总线级读回：DeviceDescriptor 18 字节与原版 Pico **BYTE-IDENTICAL**；String[1]="MGREC"、String[2]="MGREC Inject"、String[3]=94 字节主载荷（case-exact，限 115）三项均 True；ConfigDescriptor 70 字节（CDC-ACM 双接口，EP0=64、bulk=64、interrupt=8）。
- 结论：小丫板作为 USB 注入器已就绪（mg6-inject，主载荷 4444）。下一步阶段 1（插车机 USB 口 + 整车断电冷启动）仍需车主明确确认；恢复小丫需接回 GPIO19/20 屏线并整片写回备份。
- 2026-12-18 车主决定：停在准备态，不进入阶段 1；后续需车主另行明确确认再继续。

## 2026-12-18 转 HiCar 评估（只读）

车主手机为 Mate 30 Pro 5G（LIO-AN00，HiCar 14.2.0.400 已启用），CarPlay 路线不适用，转 HiCar 评估。只读核对本地 HelloCar 克隆与 ARMv7 包，未动车机、未改文件。

- 官方原屏 HiCar：仍无适配 770883P 的授权 SDK / 安装入口（12-17 记录），不可行。
- 社区 HelloCar（Aki894/HelloCar，fc4eae2，MIT）：面向鸿蒙 4.2 的无线 HiCar 接收端，**不提供显示界面**；实验阶段，鸿蒙 5/6 不支持。ARMv7 包（`%LOCALAPPDATA%/ER6-AliOS/hellocar-fc4eae2/receiver.zip`）：`libexec/hellocar` 需 GLIBC_2.34，自带 libhellocar_hichain.so、libcrypto.so.3、libmbedcrypto.so.7、libcjson.so.1；基线 Debian 12 / glibc 2.36。
- 运行要求：BlueZ（D-Bus org.bluez：Adapter1 / LEAdvertisingManager1 / AgentManager1 / ProfileManager1）、NetworkManager（D-Bus 建临时 5GHz AP）、libdbus、iproute2、iw、FFmpeg（AAC 解码/编码）；固定信道 149/5745 MHz、子网 192.168.49.0/24、适配器 /org/bluez/hci0。媒体经 Unix socket（/run/hellocar/media.sock）：H.264 800×480@30 Annex B、PCM 44.1k 双声道、触摸归一化/按键回传、mic 16k 单声道。
- 与本车缺口：车机 glibc 2.21（需自组 Debian 12 armhf glibc 2.36 sysroot）；无 BlueZ 5 bluetoothd、无 NetworkManager（原厂 BlueSdk 栈 + nettoold/dnsmasq/P2P-GO）；BLE 广播 + BR/EDR 同开未验证（BCM4349B1 固件 LE 特性位未核）；ffmpeg 有但 AAC 编解码待核；800×480 横屏到 960×1280 竖屏的显示/音频/触摸接入端需另写（作者记录 ducatih264decvpe 加 videoscale 曾挂死）；上表之外 root 需先取得（注入器已就绪，车机未动）。
- 下一步（先只读）：① 车主确认手机 HarmonyOS 版本（HelloCar 仅目标 4.2，5/6 不支持）；② PC 侧试组 Debian 12 armhf glibc 2.36 sysroot + qemu 跑 HelloCar armv7 与 Debian 12 bluez 可行性；③ 取得 root 后只读核对车机 BT/LE、AP/信道、ffmpeg AAC、D-Bus/服务现状；④ 通过后再评估改 radio + 写消费端，写入车机前需车主明确确认。
- 备选：华为车载智慧屏等 HiCar 外设（独立屏，不动车机）。

### 2026-12-18 手机 USB 实测（adb，只读）

- 设备 LIO-AN00（Mate 30 Pro 5G），`hw_sc.build.platform.version=4.2.0`，`ro.build.version.emui=EmotionUI_14.2.0`，Android 兼容 12 / API 31，构建 `104.2.0.136C00`（`4.2.0.136(C00E136R5P4)`）。
- 包：`com.huawei.hicar` versionName 14.2.0.400（versionCode 140200400）、`com.huawei.hicard` 13.0.4.290；屏幕 1176×2400 @480。
- 结论：手机为 **HarmonyOS 4.2.0**，落在 HelloCar 兼容目标（鸿蒙 4.2）内，手机侧门槛通过；实际协议互通仍待验证。

### 2026-12-18 HiCar PC 侧核对（未动车机）

- 材料：Debian 12 (bookworm) armhf `libc6 2.36-9+deb12u15`、`libgcc-s1`、`bluez 5.66-1+deb12u3` 及其依赖共 28 个 deb（`C:\Users\xiagu\er6-prep\downloads\debian12-armhf\`，含 main/updates/security 索引）；解包到 `work\debian12-extract\`，组装 78 个 `.so` 的 glibc 2.36 sysroot 候选 `work\hicar-sysroot\`。
- qemu-arm + 该 sysroot 跑 HelloCar ARMv7 包（`hellocar-linux-armv7`，fc4eae2）：`--help` 正常；7 组测试全过：differential 1700、hisight 145、dmsdp 182、identity-init、radio contracts-only 18、auth（Rust ARM + 原生 HiChain 库，含 Python 对照）、session（含 private IPC auth）。与 12-17 用 Ubuntu ARM glibc 2.39 的结果一致。
- Debian 12 armhf `bluetoothd` 5.66 在该 sysroot 下 `--version` / `-h` 正常运行（NEEDED：libdw、libglib-2.0、libdbus-1、libasound、libc），`hciconfig` 也可运行。
- 仍未验证（需车机）：内核 4.4 与 BlueZ 5.66 的 mgmt/LE advertising 兼容、BCM4349B1 固件 BR/EDR + BLE 同开、5GHz AP/149 信道、车机 ffmpeg AAC 编解码、原厂 BlueSdk 与 bluetoothd 的切换/恢复。
- 脚本：`work\run_hellocar.sh`、`work\run_hicar_tests.sh`、`work\resolve_debs.py`、`work\make_hicar_sysroot.sh`。

### 2026-12-18 给 macOS / DSH 的车机作业单

- 新建 [HANDOFF-MAC-DSH.md](HANDOFF-MAC-DSH.md)：写给车主 Mac 上 DSH 的作业单，范围=阶段 1 取 root + 固化 4445 + HiCar 车机只读核对（只读，不改车）；含材料清单、硬规则、macOS 命令（python3）、核对判读要点、记录格式、回滚/恢复、坑。核对通过后的部署写入需车主另行确认。
