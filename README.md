# 荣威 飞凡ER6 车机系统升级华为HiCar作业包

## 给 DeepSeek Harness 的提示词

把下面这句话复制发给 DeepSeek Harness：

照着 https://github.com/LF2023/er6car 的 README 和升级操作文档，把这台 2020 款荣威 ER6 车机升级成华为 HiCar：按 5 步来，每一步开始前先只读验证车机是否适配、先提醒我做什么，做完先验收，验收通过再进下一步，争取一次性搞定。

（也可以看文件 [提示词.md](提示词.md)）

## 演示视频

![演示预览](media/er6-hicar-demo.gif)

[直接打开视频](media/er6-hicar-demo.mp4)（31 秒，608×1080 H.264，5.2 MB）：车上装的 v13 包，ER6 车机 960×1280 竖屏 HiCar 投屏 + 触摸操作。

## 工具列表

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
| `linuxplay-stage/debs-debian9-armhf.tar.gz` | 组 glibc 2.24 sysroot 用的 Debian 9 armhf debs |
| `hicar/hicar-sysroot.tar.gz` | Debian 12 armhf glibc 2.36 sysroot 候选（78 个库，解压得 `hicar-sysroot/`） |
| `hicar/hellocar-linux-armv7.tar.gz` / `hellocar-linux-x86_64.tar.gz` | HelloCar 接收端包（`fc4eae2`，来自 GitHub Actions 产物） |
| `hicar/debs-debian12-armhf.tar.gz` | Debian 12 armhf libc6 2.36 / libgcc-s1 / bluez 5.66 及依赖（28 个 deb） |
| `hicar/scripts/` | PC 侧核对脚本（WSL 路径，Mac 用需改路径）：`run_hellocar.sh`、`run_hicar_tests.sh`、`resolve_debs.py`、`make_hicar_sysroot.sh`、`read_uart.py` |
| `hicar/m2-bluez.tar.gz` | BlueZ 5.66 二进制（bluetoothd、btmgmt、bluetoothctl、hcitool、hciconfig、sdptool、btmon）+ 配置，供 M2 临时运行 |
| `hicar/scripts/m2-run.sh`、`m2-restore.sh` | M2 车机运行态验证（停 bt.service→hci0→BlueZ 5.66→恢复）与应急恢复 |
| `hicar/er6-hellocar-m3-20261219.tar.gz` | M3 手动试验部署包（13.1 MB，解压得 `er6-hellocar-m3/`）：fork 版 hellocar + hicar-consumer（armv7）、HelloCar 包 lib、glibc 2.36 sysroot、BlueZ 5.66、`install.sh`、`hellocar-session.sh`（start/stop/status/restore） |
| `hicar/er6-hellocar-m3-20261221t.tar.gz` | **历史包**（v15-r2t，13.3 MB，sha256 `5a6be28f4ba5e0781f2078cd34e28e576425ef4e61f7ac7821ed9bb0e8d66ad9`）：Codex 独立复审包 s 的 10 条 P1 + 10 条 P2 全部修复；hellocar 1,367,300 B `846dd3ea…e757556`、hicar-consumer 844,320 B `34f7315a…b851e3d`；回滚包 i–s 与 h 均保留。**未实车验证。** |
| `hicar/er6-hellocar-m3-20261221v16.tar.gz` | **回退包**（v16，13.3 MB，sha256 `3864b37d3f6831bc118f9a170e0dda95d037098905a58e43637cf553fa5e49ee`）：投屏成功后暂停 HiCar BLE 发现广播（认证 + session_established + 首个有效视频帧），真实投影结束后 `HELLOCAR_ADV_RESUME_DELAY_SECS`（默认 10 秒）恢复；只动广播，不动适配器/BlueZ/热点/RFCOMM/SDP/会话；BlueZ Release 回调区分主动暂停与意外释放；`HELLOCAR_PAUSE_ADV_ON_PROJECTION=0` 恢复旧行为。hellocar 1,383,684 B `1d33f090…c025bb8`、hicar-consumer 844,320 B `34f7315a…b851e3d`；回滚包 i–t 与 h 均保留。**未实车验证；待 Codex 独立审查。** |
| `hicar/er6-hellocar-m3-20261222v17.tar.gz` | 上一版（v17，13.3 MB，sha256 `a93161dca083e472c06a08c43f5ebab0329e155c22c0281b781913910d3d9136`）：HiCar 发现广播暂停/恢复修复（Issue #2）；保留作回退包 |
| `hicar/er6-hellocar-m3-20261222v22.tar.gz` | **当前版本 v22**，下载地址、长度与 SHA-256 见 [update.json](update.json)；日志网页加「打包下载」`/download`（er6-logs.txt，6 个日志各末尾 48 KB） |
| `hicar/er6-hellocar-m3-20261222v21.tar.gz` | 上一版（v21），下载地址、长度与 SHA-256 见 [update.json](update.json)；车机局域网日志网页 `http://<车机IP>:8090/`（hicar-consumer 只读 HTTP，`/log?f=consumer.log`） |
| `hicar/er6-hellocar-m3-20261222v20.tar.gz` | 上一版（v20），下载地址、长度与 SHA-256 见 [update.json](update.json)；蓝牙广播/显示名 HelloCar → **ER6Car**（其余同 v19） |
| `hicar/er6-hellocar-m3-20261222v19.tar.gz` | 上一版（v19），下载地址、长度与 SHA-256 见 [update.json](update.json)；投屏时方向盘按键 EVIOCGRAB（原厂不再同时响应）+ uinput 回灌音量/静音键、电话键→接听/挂断、语音/SRC 键映射（HELLOCAR_KEY_VOICE / HELLOCAR_KEY_SRC）、audiokeep `have()` 修复 |
| `hicar/hellocar-validation.json`、`hellocar-SHA256SUMS.txt`、`debian12-debs.txt` | 校验与依赖清单 |
| `esp32-installer/` | **ESP32-S3 安装器（精简纯 AP；无语音；只读诊断页）源码**（2026-12-24）：ER6-Setup 纯 AP 热点 + DHCP（无 STA/上游外网、无语音/I2S、无写 API）；新增只读 HTTP（仅 GET `/`、`/api/status`、`/api/log`、`/api/diag`），手机/电脑连热点可直接看状态、ER6LOG 导出与 RAM 原始预检快照，不能安装/改配置；修复 `cmd_wait` 尾分号 `;;`、CAPS `command -v` 兼容、LED GRB→RGB 线序（等待绿闪/成功绿常亮/明确失败红闪/隔离红常亮，车主已目视确认绿闪）；CAPS/EXTRA/EXTRA2 全量只读采集并逐项写 `ER6_DIAG` verdict，原始响应只留 RAM（16 KiB，溢出显式 `diag_truncated`），失败仍 fail-closed、仅 PASS 才进入唯一安装路径；统一入口分类、严格验收、UNKNOWN 持久锁存、NORMAL 封存后才报成功均保留；UART0/Flash 持久日志 v1.2；主机回归 352/352（ASan/UBSan 352/0、stderr 0）、持久日志 19/19、静态/命令语法检查 PASS、ESP-IDF 5.5.7 0 warning/0 error；COM7 已刷写并启动验证（ELF a76a65ea…，free_heap=159700 tasks=14），PC/手机只读 HTTP 实测通过（GET 200、POST 405、未注册写路径 404），**未上车安装验证；公开库仅脱敏源码，不含预编译镜像/真实凭据** |

## 版本追溯与打包

[历史包与源码对照表](hicar/M3-SOURCES.md)按 SHA-256 区分同名包。独立的 HelloCar 双架构包使用上游 fc4eae2f 的验证记录，在 `hicar/` 下可运行 `sha256sum -c hellocar-SHA256SUMS.txt`。M3 安装包使用各自的 `.sha256`。

维护者生成新 M3 包时，先从受控部署目录构建候选包，再运行以下命令。输入和输出须使用不同文件名。此步骤仅用于后续发版，车主安装无需执行。

```sh
python3 tools/package_m3.py candidate.tar.gz "$NEW_PACKAGE" "$HELLOCAR_COMMIT"
```

`NEW_PACKAGE` 是未使用过的新包路径，`HELLOCAR_COMMIT` 是实际构建使用的 40 位源码提交号。工具在包内 `er6-hellocar-m3/notices/` 加入许可、第三方声明和源码地址，生成新包及校验文件。发布前核对新增依赖、包内声明与源码对应关系，补充版本清单，完成实车验收后再发布。工具不会修改更新源。

LinuxPlay 预编译包已撤下，认证材料的再分发授权尚未确认。HiCar 安装与更新均不依赖该包。

## 开源许可

本项目的原创代码和脚本采用 [GNU 通用公共许可证](LICENSE)。你可以选择第 3 版，或自由软件基金会发布的任何后续版本（`GPL-3.0-or-later`）。

允许商用、修改和再分发。分发受 GPL 覆盖的二进制文件时，请按许可证第 6 条提供对应源码，并保留适用的版权和许可声明。软件按现状提供，不附带担保。

HelloCar、LinuxPlay、Debian 软件包及其他第三方内容保留各自的许可。组件来源、版权原文和源码入口见[第三方许可声明](THIRD_PARTY_NOTICES.md)。上述 GPL 授权不涵盖车辆固件、商标、照片、视频或其他未明确授权的素材。

## 相关仓库

- `https://gitee.com/lf5949/er6car` — 本仓库的 Gitee 地址
- `https://github.com/LF2023/er6play` — `banma-er6-linuxplay` 的 fork（root-tools 全量源码、LinuxPlay 适配源码、补丁、releases）
- `https://github.com/lampofaladdin/banma-er6-linuxplay`（Gitee：`https://gitee.com/lampofaladdin/banma-er6-linuxplay`） — ER6 的 LinuxPlay 适配记录，**适配苹果手机（iPhone）的无线 CarPlay**；同一台车的另一条路线，和本项目的华为 HiCar 互斥（ER6 HiCar 的适配资料已提到它的 PR：pull/1）
- `https://github.com/LF2023/er6car/tree/hellocar/main` — HelloCar（Linux 无线 HiCar 接收端；ER6 适配源码在本仓库 `hellocar/main` 分支，原 fork 已并入本仓库并删除；v17 打包时对应 `797fbb4`，`fdcc01e` 补充了测试和记录；上游 `https://github.com/Aki894/HelloCar`）

## 背景（一句话）

- 车机：2020 款荣威 ER6 620 智享版，V3.1.0（770883P），硬件 2.4.7.1.5，AliOS 1.0.0-R-20200930.1625，A/B 槽当前 SYSTEMB，预计 Linux 4.4.84 ARMv7。
- 手机：华为 Mate 30 Pro 5G（LIO-AN00），HarmonyOS 4.2.0，HiCar 14.2.0.400。
- 已就绪：小丫 ESP32-S3 板已刷 mg6-inject（VID 0x0525 / PID 0xA4A7，iSerial = 94 字节主载荷 4444），屏 GPIO19/20 线已拆。
- 未做：车机侧任何操作（阶段 1 尚未执行）。
