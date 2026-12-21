# 荣威 飞凡ER6 车机系统升级华为HiCar作业包

## 演示视频

![演示预览](media/er6-hicar-demo.gif)

[直接打开视频](media/er6-hicar-demo.mp4)（31 秒，608×1080 H.264，5.2 MB）：车上装的 v13 包，ER6 车机 960×1280 竖屏 HiCar 投屏 + 触摸操作。

**工具列表**

1. ESP32（ESP32-S3 开发板）
2. DeepSeek Harness（AI agent）—— 人只要把工具准备好，剩下的交给它
3. 笔记本电脑
4. 手机（华为，开 HiCar）
（注：注入固件目前是 ESP32-S3 版，另有 Raspberry Pi Pico 版；其他 ESP32 型号需自行移植固件，未验证。）

![ESP32-S3 开发板](media/esp32-s3-devkitc-1.png)

（ESP32-S3-DevKitC-1 开发板，图片来自 Espressif 文档）

## 重启车机

同时按住下面三个键不放（方向盘左侧两个键 + 中控台下方一个键，红圈处），直到屏幕黑屏——会进入「斑马刷机系统 版本：03」菜单：

![重启车机三个键](media/er6-reboot-keys.webp)

![斑马刷机系统菜单](media/er6-reboot-menu.jpg)

菜单里用「音量 +/-」键上下选择，「Home」键确认：默认就是第一项「**重启系统**」，直接按 Home 键即可重启车机。

![Home 键](media/er6-reboot-home-key.png)

> 只选「重启系统」，**不要选其他项**（升级 / 擦除 / 回滚）。重启车机用这个就行，**不用整车断电冷启动**。

2020 款荣威 飞凡ER6（车机Alios 斑马系统V3.1.0 / 770883P，Linux 4.4.84 ARMv7）的公开作业材料。给 DSH 用：**先读 [HANDOFF-MAC-DSH.md](HANDOFF-MAC-DSH.md)**，照第 4、5 节执行（阶段 1 取 root + HiCar 车机只读核对）。

## 升级步骤

**小白也能上手**：人只要把工具准备好（ESP32、笔记本电脑、手机），剩下的交给 agent（DeepSeek Harness / DSH 等）。把本仓库链接和 [提示词.md](提示词.md) 发给它，让它照本 README 和 [HANDOFF-MAC-DSH.md](HANDOFF-MAC-DSH.md) 自动操作。

**要求**

- 每一步开始前，先只读验证车机是否适配（对照 HANDOFF-MAC-DSH.md 第 5 节：2020 款荣威/飞凡 ER6、V3.1.0 / 770883P、Linux 4.4.84 armv7、bt.service active、无 hci0、有 p2p-wlan0-N 热点接口、ffmpeg 在位等）；不适配就停下来。
- 按步骤顺序来：每一步开始前先提醒人该做什么，等反馈；每一步做完先验收，验收通过后再进入下一步，争取一次性搞定。

1. **第一步：刷 ESP32** —— 先把 ESP32-S3 板子通过数据线插到电脑，把注入固件刷进去，让它插到车机上时自动开出一个 4444 端口（插车机要用板子的原生 USB 口）。验收：esptool 显示 Hash of data verified。
2. **第二步：插车机 USB 提权 root** —— 开发板插到车机 USB 口，三键重启车机（不用整车断电）；车机和电脑连上同一个 Wi-Fi（比如手机开热点）后，经 4444 拿到 root，并把 4445 常驻 root shell 固化好，之后拔掉开发板。验收：car_shell 返回 uid=0(root)，carsh2 也能拿到 uid=0(root)。
3. **第三步：上传并安装升级包** —— 先开启手机热点，让车机和笔记本电脑都连上这个热点；剩下的交给 DeepSeek Harness：经 4445 把 hicar 目录下最新的升级包传到车机安装（第一次要填 hellocar.env：蓝牙 MAC、热点密码）。验收：install.sh 输出 [install] done，并记下 PIN。
4. **第四步：启动、连接手机** —— 车机上打开 Wi-Fi 热点，先断开外部 Wi-Fi，再启动会话；手机上打开 HiCar 搜「HelloCar」，输入安装时打印的 PIN。验收：车机屏幕出现手机画面、触摸可用。
5. **第五步：开机自启 / 收尾工作** —— 用 hellocar-autostart 脚本的 install 固化开机自启（装 hellocar-daily.service；默认保留远程 4445：HELLOCAR_DAILY_DISCONNECT_WIFI=0，不自动断开外部 Wi-Fi，4445 保持可达；以后每次上车自动启动会话，不想用了用 uninstall 撤掉）。验收：systemctl is-enabled hellocar-daily.service 显示 enabled。然后收尾：确认车机上有手机画面、触摸能用、有声音（没声音就按一下方向盘「下一首」）；清理车机 /tmp 里的安装包；不再需要远程 4445 就把它撤掉（停用并删掉 rootshell 服务），开发板收好。

> 4445 是**无鉴权 root shell**，只在受控网络（家里路由 / 车主手机热点）使用。4444 是**一次性**会话：任何 TCP 连接（含端口探测）都会消耗它，失败了要重新重启车机（三键重启，见上）。

傻瓜式文档：[升级操作文档.md](升级操作文档.md)。

## 给 DeepSeek Harness 的提示词

把下面这句话复制发给 DeepSeek Harness：

照着 https://github.com/LF2023/er6car 的 README 和升级操作文档，把这台 2020 款荣威 ER6 车机升级成华为 HiCar：按 5 步来，每一步开始前先只读验证车机是否适配、先提醒我做什么，做完先验收，验收通过再进下一步，争取一次性搞定。

（也可以看文件 [提示词.md](提示词.md)）

## 目录

| 路径 | 内容 |
|---|---|
| `HANDOFF-MAC-DSH.md` | 作业单：阶段 1（USB 注入取 root、4444 → 固化 4445）+ HiCar 车机只读核对、判读要点、回滚、踩坑 |
| `tools/car_shell.py` | 连车机 4444 一次性 root shell（连上等 4 秒，自动等端口最长 240 秒） |
| `tools/carsh2.py` | 连车机 4445 常驻 root shell（标记分帧，慢命令不丢输出） |
| `tools/push2.py` | 经 4445 分块 base64 上传文件（bytes/md5 校验，断点重试） |
| `reference/er6固化序列.md` | 4444 会话内固化 4445 的原始命令序列 |
| `reference/nc监听注意事项.md` | 一次性端口/时序/写 /etc 的注意事项 |
| `docs/` | 项目记录：`PROGRESS.md`、`RESEARCH.md`、`HARDWARE.md`、`AGENTS.md`、`README.md`（项目原 README）、`MANIFEST-er6-prep.md`、`logs/`、`scripts/` |
| `linuxplay-stage/stage-linuxplay.tar.gz` | LinuxPlay 路线 PC 侧部署包（原 `er6-prep/stage`，112 MB 目录打包；解压得 `stage/`） |
| `linuxplay-stage/debs-debian9-armhf.tar.gz` | 组 glibc 2.24 sysroot 用的 Debian 9 armhf debs |
| `hicar/hicar-sysroot.tar.gz` | Debian 12 armhf glibc 2.36 sysroot 候选（78 个库，解压得 `hicar-sysroot/`） |
| `hicar/hellocar-linux-armv7.tar.gz` / `hellocar-linux-x86_64.tar.gz` | HelloCar 接收端包（`fc4eae2`，来自 GitHub Actions 产物） |
| `hicar/debs-debian12-armhf.tar.gz` | Debian 12 armhf libc6 2.36 / libgcc-s1 / bluez 5.66 及依赖（28 个 deb） |
| `hicar/scripts/` | PC 侧核对脚本（WSL 路径，Mac 用需改路径）：`run_hellocar.sh`、`run_hicar_tests.sh`、`resolve_debs.py`、`make_hicar_sysroot.sh`、`read_uart.py` |
| `hicar/m2-bluez.tar.gz` | BlueZ 5.66 二进制（bluetoothd、btmgmt、bluetoothctl、hcitool、hciconfig、sdptool、btmon）+ 配置，供 M2 临时运行 |
| `hicar/scripts/m2-run.sh`、`m2-restore.sh` | M2 车机运行态验证（停 bt.service→hci0→BlueZ 5.66→恢复）与应急恢复 |
| `hicar/er6-hellocar-m3-20261219.tar.gz` | M3 手动试验部署包（13.1 MB，解压得 `er6-hellocar-m3/`）：fork 版 hellocar + hicar-consumer（armv7）、HelloCar 包 lib、glibc 2.36 sysroot、BlueZ 5.66、`install.sh`、`hellocar-session.sh`（start/stop/status/restore） |
| `hicar/er6-hellocar-m3-20261221t.tar.gz` | **当前候选**（v15-r2t，13.3 MB，sha256 `5a6be28f4ba5e0781f2078cd34e28e576425ef4e61f7ac7821ed9bb0e8d66ad9`）：Codex 独立复审包 s 的 10 条 P1 + 10 条 P2 全部修复；hellocar 1,367,300 B `846dd3ea…e757556`、hicar-consumer 844,320 B `34f7315a…b851e3d`；回滚包 i–s 与 h 均保留。**未实车验证。** |
| `hicar/er6-hellocar-m3-20261221v16.tar.gz` | **当前候选**（v16，13.3 MB，sha256 `3864b37d3f6831bc118f9a170e0dda95d037098905a58e43637cf553fa5e49ee`）：投屏成功后暂停 HiCar BLE 发现广播（认证 + session_established + 首个有效视频帧），真实投影结束后 `HELLOCAR_ADV_RESUME_DELAY_SECS`（默认 10 秒）恢复；只动广播，不动适配器/BlueZ/热点/RFCOMM/SDP/会话；BlueZ Release 回调区分主动暂停与意外释放；`HELLOCAR_PAUSE_ADV_ON_PROJECTION=0` 恢复旧行为。hellocar 1,383,684 B `1d33f090…c025bb8`、hicar-consumer 844,320 B `34f7315a…b851e3d`；回滚包 i–t 与 h 均保留。**未实车验证；待 Codex 独立审查。** |
| `hicar/hellocar-validation.json`、`hellocar-SHA256SUMS.txt`、`debian12-debs.txt` | 校验与依赖清单 |

## 相关仓库

- `https://github.com/LF2023/er6play` — `banma-er6-linuxplay` 的 fork（root-tools 全量源码、LinuxPlay 适配源码、补丁、releases）
- `https://github.com/lampofaladdin/banma-er6-linuxplay` — ER6 的 LinuxPlay 适配记录，**适配苹果手机（iPhone）的无线 CarPlay**；同一台车的另一条路线，和本项目的华为 HiCar 互斥（ER6 HiCar 的适配资料已提到它的 PR：pull/1）
- `https://github.com/Aki894/HelloCar` — HelloCar（Linux 无线 HiCar 接收端；当前候选包 v16 对应提交 `caecafe`）

## 不在本仓库里的

- 小丫板整片备份 `xiaoya-esp32s3-full-20261218.bin`（含 NVS/配对数据，不公开；在 Windows PC 的 `er6-prep\backup\`）
- `飞凡er6/` 原始照片（含 VIN/MAC）
- 未打包的中间产物（解压后的 deb、qemu、`work/` 中间目录）—— 可用仓库里的 debs 与脚本重建

## 背景（一句话）

- 车机：2020 款荣威 ER6 620 智享版，V3.1.0（770883P），硬件 2.4.7.1.5，AliOS 1.0.0-R-20200930.1625，A/B 槽当前 SYSTEMB，预计 Linux 4.4.84 ARMv7。
- 手机：华为 Mate 30 Pro 5G（LIO-AN00），HarmonyOS 4.2.0，HiCar 14.2.0.400。
- 已就绪：小丫 ESP32-S3 板已刷 mg6-inject（VID 0x0525 / PID 0xA4A7，iSerial = 94 字节主载荷 4444），屏 GPIO19/20 线已拆。
- 未做：车机侧任何操作（阶段 1 尚未执行）。

## 自动更新源（update.json）

- `update.json` — 最新版本清单：`version`、`file`、`url`、`size`、`sha256`
- 安装包放在 Gitee **发行版（Releases）附件**里，清单的 `url` 是发行版附件地址
- Raw 清单（无需登录，文件小）：`https://gitee.com/lf5949/er6car/raw/master/update.json`
- 安装包下载（无需登录，走 302 到附件 CDN）：`https://gitee.com/lf5949/er6car/releases/download/<tag>/<文件名>`
- 注意：仓库 raw 路径下的大文件（>1 MB）匿名下载会返回 `403 large file require login`，所以包用发行版附件，不要用 raw
- 车机侧下载后核对 `size` 与 `sha256`，通过后才解压并运行 `install.sh`
