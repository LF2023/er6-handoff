# 研究记录 · 2026-12-05

| 证据与来源 | 可以支持的判断 | 适用范围 |
|---|---|---|
| [汽车之家 2020 年上市报道](https://www.autohome.com.cn/news/202008/1022620.html) | 首发 ER6 采用基于 AliOS 的斑马智行 3.0-Pro 方案 | 媒体车型资料，未给出 770883P 的内核或应用 ABI |
| [新出行 ER6 智享版座舱实测](https://www.xchuxing.com/article/28184) | 测试车搭载高德地图车机版及酷我音乐，记录了高德账号同步与发送到车 | 同配置媒体一手体验，构建号未知，当前云服务及鸿蒙手机适配待测 |
| [汽车之家 2021 改款实拍](https://www.autohome.com.cn/advice/202106/1168773.html) | 新动版改用六核处理器及 VENUS | 改款证据，旧主机芯片仍未知 |
| [上汽集团关于 MAXUS 斑马 3.0 更新的公告](https://www.saicmotor.com/chinese/xwzx/xwk/2019/52701.shtml) | 同生态有过按车型分发的 OTA | 厂商一手资料，只覆盖公告指定车型 |
| [汽车之家 RX5 论坛升级记录](https://club.autohome.com.cn/bbs/threadowner/e3c9e9599adaf6d2/97307872-1.html) | 老款 RX5 有 VENUS OTA 的公开说法 | 社区记录，未建立主机零件号对应关系 |
| [英国 MG 车主社区的 ZS EV 主机版本讨论](https://www.mgevs.com/threads/what-version-is-your-head-unit-running-gen2.10202/) | 海外车主记录了另一车系主机的版本差异 | 车友自述，不能作为国产 ER6 固件依据 |
| [飞凡汽车官方服务入口](https://www.risingauto.com/service) | 可查询授权服务网点，页面列有 400-820-8288 | 厂商服务渠道，尚未取得本车工单或升级通告 |

检索涵盖中英文车型名、精确构建号、国内外车友论坛、GitHub/Gitee 域限定搜索。GitHub 仓库 API 经本机代理返回 HTTP 403；公开索引未给出可核对至 770883P 的仓库、调试手册、原生 SDK、签名安装包或恢复镜像。检索结果集中在国内上市报道和车主体验；供应商维修资料可能仅对授权网点开放。

## 兼容性验证顺序

1. 导航先核对原厂高德版本，再用手机高德发送一个公共地点，分别记录车机是否收到、能否规划以及是否有语音播报。避开家庭地址。
2. 音乐先查看原厂酷我能否播放，再用已配对的手机测试蓝牙媒体音频、切歌及导航播报后的音乐恢复，分别记录结果。
3. 手机互联先记录原厂菜单列出的协议。高德目的地同步、蓝牙音频、整屏投射各自验证。HarmonyOS 6 与本车 HiCar 的兼容性未知。
4. 原生应用首先需要确认目标 ABI、运行库、窗口系统、音频接口、包格式、签名和授权安装入口。内核识别为 Linux 仍不足以选择安装包。
5. 厂商提供只读 Shell 后，在授权范围内分别读取 `uname -r`、`uname -m`、`getconf LONG_BIT`；设备树存在时读取 `/proc/device-tree/model` 和 `compatible`（NUL 分隔）。仅记录平台字段；工具缺失或设备树不可读时保留原状态。应用框架优先核对同版本 SDK 或厂商软件清单，单一文件名不足以证实兼容层。

## 相同硬件版本的升级线索

[闲鱼对照图](飞凡er6/xianyu_1794819624175.jpg)显示另一台设备的软件 v3.1.0（771117P）、硬件 2.4.7.1.5、AliOS 1.0.0-R-20201218.1942。两图设备标识不同，不能构成同车升级前后记录。精确构建号补查未检出公开说明。可向售后点名核对 770883P → 771117P 是否存在适用本车的服务公告、主机零件号限制及回退条件。

本车地图实拍将斑马地图和高德数据分列，评测中的“高德地图车机版”尚不足以确认本车可安装通用高德车机包。

## ER6 的原厂手机互联线索

[2020 年上汽乘用车总监专访](https://www.autohome.com.cn/news/202007/1016745.html)明确提到 ER6 支持 BYOD 多用户随心控。适用范围为车型宣传，未列出端口、应用层协议、硬件版本和鸿蒙适配情况。[RX5 MAX 同生态操作记录](https://cloud.tencent.com/developer/news/609865)提到乘客手机连接车载网络后，由车机“添加设备”。可据此寻找本车菜单；ER6 的实际连接方向和 5000 端口用途均待核实。

## 2026-12-05 第三方 APK 安装途径专项检索

车主明确想装特定安卓 APK。按 ER6 专车、斑马生态、AliOS 平台、英文四个角度检索（firecrawl MCP；本机未装 firecrawl CLI 与 PowerShell 7）。结论：**未发现适用于本车（斑马 3.0-Pro / 770883P）的公开第三方 APK 安装方法；同生态真实车主报告为阴性；网传教程多属其他系统或 AI 内容农场。**

| 来源 | 内容 | 证据等级与适用性 |
|---|---|---|
| [吾爱破解 2024-10 名爵ONE 求助帖](https://www.52pojie.cn/thread-1972329-1-1.html) | 斑马系统车主实测：adb 找不到 USB 调试、U盘只认媒体不认 apk、甲壳虫/悟空助手搜不到设备、找不到工程模式、经隐私政策链接调起浏览器后点安装无响应；帖内无已验证解法，仅回帖提议抓包伪造应用商店接口（未证实） | 车主一手失败记录，同生态不同代车型，方向性参考 |
| [汽车之家问答：荣威i5](https://www.autohome.com.cn/ask/22237707.html) | 19 款 i5 斑马系统不支持安装第三方应用 | 问答类，质量低但方向一致 |
| [汽车之家问答 18461825](https://www.autohome.com.cn/ask/18461825.html)、[汽车大师](https://q.qcds.com/content-detail/nr9Qp) | 称斑马需「破解」，笔记本+公对公 USB 线 | 未注明代际与车型，疑指老款 RX5（斑马 1.0/2.0 时代）；无 3.0-Pro 适用证据 |
| [汽车之家「斑马2.0刷机包」帖](https://club.autohome.com.cn/bbs/thread/eb970d92c3c77764/82275130-1.html) | 社区有斑马 2.0 刷机包讨论 | 老代际；跨车型试包为本项目规则禁止 |
| [汽车之家 2019 款安装教程帖](https://club.autohome.com.cn/bbs/thread/7647a50aacde1d1d/85843589-1.html) | U盘建 appsinstall 文件夹、apk 改名 1.apk/2.apk、拨号盘暗码进安装界面 | 经抓取全文核实为**帝豪GS 论坛（吉利 GKUI，安卓底）**，与斑马无关，不适用 |
| [太平洋汽车「斑马系统装第三方软件教程」](https://www.pcauto.com.cn/note/868524388348068549.html)、百度 b2bwiki 同类文 | U盘 FAT32 + 文件管理器点 apk 的通用流程 | AI 内容农场（poster_ai 题图、同模板批量覆盖凯美瑞/极氪/思域等无关车型），描述通用安卓车机界面，非斑马实证 |
| [ifanr 2020](https://www.ifanr.com/1235576)、[eeworld 2018](https://news.eeworld.com.cn/qcdz/2018/ic-news092523799.html) | 斑马智行「有别于 Android」，早期主张「去APP化」 | 媒体报道，支持 3.0 世代非安卓底的判断 |
| [斑马官网核心技术页](https://cdn.ebanma.com/coreTechnology)、[bitauto.my AliOS 词条](https://www.bitauto.my/zh/wiki/AliOS车载系统/) | 现款 AliOS 宣传「兼容 Android/Linux 应用」 | 指 2023 年后多系统版 AliOS，无证据覆盖 2020 款 3.0-Pro，不能据此推断本车有安卓兼容层 |

检索偏倚说明：中文结果以内容农场和问答为主，真实车主一手记录少；英文检索只命中 Android Auto 与通用安卓车机，无 AliOS sideload 资料。阴性结论的边界：未检索到不等于不存在，厂家授权渠道或未公开工程入口仍可能有路，但公开网络层面此路目前不通。

下一步：取得目标 APK 名称后，查该应用是否有斑马/AliOS 原生版或小程序版；否则走售后授权渠道或手机互联。

## 2026-12-11 ER6 官方升级包检索

范围：本车 2020 款 ER6 620 智享版，V3.1.0（770883P）、硬件 2.4.7.1.5。检索精确构建号 PAS28AVN770883P、770883P、770760P、771117P，以及 ER6/荣威/飞凡/斑马 3.0-Pro 的升级包、OTA、服务公告和官方站点。未下载或执行任何固件。

| 来源 | 核实结果 | 结论边界 |
|---|---|---|
| [飞凡官方服务页](https://www.risingauto.com/service) | 提供授权门店、在线客服及 400-820-8288 | 是厂家服务入口，不是固件下载页 |
| [荣威官方车主手册查询](https://www.roewe.com.cn/manual/) | 需输入车辆识别代码查询对应手册 | 可用于核对本车官方操作说明，不提供公开固件链接 |
| [懂车帝 2021 款新动版实测](https://m.dongchedi.com/test/4304?version=v2) | 测试车记录为 V3.1.0（770883P） | 只能证明其他实测车也使用 770883P，不能证明存在更新包或跨硬件升级路径 |
| [黑猫投诉车主记录](https://tousu.sina.cn/complaint/view/17376664432?sld=0479f966ed84889fa88d7f60d7ce41fe) | 车主称长期未获车机升级，并曾被客服告知没有升级计划 | 个案投诉，不是厂家针对本车的正式答复，不能替代按车查询 |

结论：**公开网络中未找到可核对至本车、由厂家公开提供的 YunOS 升级包或 770883P → 771117P 服务公告。**搜到的 U 盘刷机教程主要是通用内容、其他车型或引流下载，均未建立与本车主机及硬件版本的对应关系，不作为候选固件。771117P 目前仍只有项目中另一设备的同硬件版本照片线索，不能视为本车可用升级。

下一步：通过飞凡官方客服或授权网点，按本车信息查询是否存在 770883P → 771117P 的服务公告、主机零件号限制、升级内容、费用及失败恢复方案；若厂家提供包或工单，再核对签名/校验、适配范围与恢复条件，未核实前不进入“升级 YunOS”。

## 2026-12-17 公开仓库：ER6 无线 CarPlay 适配（banma-er6-linuxplay）

车主提供仓库链接并告知已 fork。本轮只读克隆核对，未对车机或本机做任何写入。

| 项目 | 内容 |
|---|---|
| 来源 | GitHub [lampofaladdin/banma-er6-linuxplay](https://github.com/lampofaladdin/banma-er6-linuxplay)（API `full_name` 同）；2026-12-17 创建并推送，单提交，非 LinuxPlay 官方发布 |
| 车主 fork | [LF2023/er6play](https://github.com/LF2023/er6play)，2026-12-17T14:58:50Z 创建，HEAD 与上游一致（6846356），无自有改动。本地克隆在 `banma-er6-linuxplay/`（origin 为 fork，upstream 为原仓库） |
| 基线 | LinuxPlay 1.0.0（上游 GPL-3.0），`upstream/linuxplay/` 为对照快照；仓库根目录未声明许可证 |
| 对象 | 飞凡 ER6 原厂中控，Linux 4.4.84 / ARMv7，v3.1.0 770883P |

**做法（作者自述）：**

- 取 root：Pico 或 ESP32-S3 伪装 USB CDC-ACM 串口，把 shell 命令写进 iSerial；车机 udev 规则将序列号拼进 shell 命令行，以 root 执行。须插车机 USB 并整车彻底断电冷启动触发；一次性 4444 root shell → 在会话内写 `/etc/rootshell.sh` 与 `/etc/systemd/system/rootshell.service`，固化 4445 常驻（无鉴权）root shell。仓库注明属“自己的车、授权改装”。
- 安装：`/data/linuxplay`（宿主 `host_er6.js`、蓝牙桥 `linux-platform-er6.pl`、配对代理、`daily-er6.js`、会话脚本、`am-keysync.sh`、`opus_helper`、`touch_cal.json`）、`/data/carplay`（Node 16.20.2 + sysroot + 应用补丁的 LinuxPlay 引擎）、`/etc/systemd/system/linuxplay-daily.service`（开机自启）。`releases/` 三个 ZIP 均为“已装好基础环境”的增量包，不是空白车机安装包。
- 运行期：会话期间停原厂 `bt.service`，用 `brcm_patchram_plus --no2bytes` + `hciattach` 起 hci0，接管蓝牙、车机 P2P-GO 热点、ALSA default 音频与音量键同步；会话结束恢复原厂蓝牙。960×1280 竖屏、触摸、方向盘切歌、通话双向、倒车影像等为作者实车记录。

**与本车的对应与差异：**

- 仓库首轮 root 输出的 `uname -a`：`Linux dra7xx-evm 4.4.84-00466-g29fd8b0-dirty #1 SMP PREEMPT Wed Sep 30 17:16:30 CST 2020 armv7l GNU/Linux`，`/proc/cmdline` 含 `init=/usr/lib/systemd/systemd`、`root=/dev/mmcblk0p11 ro`。构建日期与本车 AliOS 1.0.0-R-20200930.1625、SYSTEMB emmc v2.0.2009301620（2020-09-30）一致，软件版本同为 V3.1.0（770883P）。
- 仓库车机 `netstat` 显示 TCP 5000 监听，与本车唯一连通过的 TCP 5000 一致。
- 仓库未记录硬件版本 2.4.7.1.5、Board type、MCU 版本或主机总成零件号；作者车辆称“飞凡 ER6”，本车为 2020 款荣威 ER6。属“软件构建号 + 内核构建时间”吻合，**不是逐项硬件核对**。

**证据等级与边界：** 公开资料（作者自述实车记录），本机无法独立验证实车结论。离线核验结果：`checksums/baseline.sha256` 291 项全部通过；`ER6-Daily-20261217-1040.zip` 内 8 个文件 MD5 与仓库源码逐一一致；三个 ZIP 差异符合文档描述（1040 含 `videoFrameGate.js` 冻结修复，final 无，rollback 更早）。作者自列边界：冷启动四轮（跨修复版本）2 成 2 败；首次配对只能由车机发起；偶发热点 WPA2 握手失败；电话接听键未单测（仅挂断实测）；导航/媒体音量不能分调；音画不同步未处理。

**对项目的影响：** 不提供第三方 APK 安装或安卓兼容层，不改变“无公开 APK 安装入口”的结论；但表明 770883P 构建存在公开的 root 路线（前提是硬件与构建同源）。按 [AGENTS.md](AGENTS.md)，该路线属非厂家授权 Shell 的漏洞利用并持久修改系统，是否采用须车主明确确认；本车未执行任何操作。仓库不含完整基础环境（车机 OS、Node/sysroot、引擎运行依赖、设备认证材料、配对库、`target.conf`），且含本车专属标识（热点 SSID、出厂蓝牙 MAC 默认值等），按项目规则不抄录。
