# ER6 车机作业单（macOS / DSH）

生成：2026-12-18，由 Windows 上的 Claude 会话写给在 macOS 上运行的 DSH。用途：在车主车上执行 **阶段 1（USB 注入取 root + 固化 4445）** 与 **HiCar 车机只读核对**，并把结果记回 `PROGRESS.md`。

## 0. 获取（GitHub）

- 本仓库（公开）：https://github.com/LF2023/er6-handoff
- 在 Mac 上直接 clone，不用从 Windows 拷文件：

```bash
git clone https://github.com/LF2023/er6-handoff.git ~/er6-handoff
```

- 仓库内容：

| 路径 | 内容 |
|---|---|
| `HANDOFF-MAC-DSH.md` | 本作业单 |
| `tools/car_shell.py` | 连车机 4444 一次性 root shell（连上后等 4 秒，自动等端口最长 240 秒） |
| `tools/carsh2.py` | 连车机 4445 常驻 root shell（标记分帧，慢命令不丢输出） |
| `tools/push2.py` | 经 4445 分块 base64 上传文件（bytes/md5 校验，断点重试） |
| `reference/er6固化序列.md`、`reference/nc监听注意事项.md` | 固化命令原文与踩坑（来自 banma-er6-linuxplay） |
| `docs/` | 项目记录：`PROGRESS.md`、`RESEARCH.md`、`HARDWARE.md`、`AGENTS.md`、`README.md`、`logs/`、`scripts/`、`MANIFEST-er6-prep.md` |
| `linuxplay-stage/` | LinuxPlay 路线部署包（`stage-linuxplay.tar.gz`，112 MB 目录打包）+ Debian 9 armhf debs |
| `hicar/` | HiCar 路线 PC 侧核对产物：`hicar-sysroot.tar.gz`（Debian 12 glibc 2.36 sysroot 候选，78 库）、`hellocar-linux-armv7.tar.gz` / `hellocar-linux-x86_64.tar.gz`、`debs-debian12-armhf.tar.gz`、`scripts/`、`hellocar-validation.json`、`hellocar-SHA256SUMS.txt` |

- 完整源码仓库（不在本包内，按需 clone）：
  - `https://github.com/LF2023/er6play` — `banma-er6-linuxplay` 的 fork（root-tools 全量源码与文档、LinuxPlay 适配源码、补丁、releases）
- `https://github.com/LF2023/er6car/tree/hellocar/main` — HiCar 接收端源码（ER6 适配版；上游 `https://github.com/Aki894/HelloCar`，原 fork 已并入本仓库 `hellocar/*` 分支）
- **未上传到公开仓库**：小丫板整片备份 `xiaoya-esp32s3-full-20261218.bin`（含 NVS/配对数据，留在 Windows PC 的 `er6-prep\backup\`）；`飞凡er6/` 原始照片（含 VIN/MAC）。阶段 1 与只读核对都不需要它们。

## 1. 一句话目标

用已刷好 mg6-inject 的小丫 ESP32-S3 板插车机 USB，整车断电冷启动触发注入，拿车机 root（4444 一次性 → 固化 4445 常驻），再经 4445 做 HiCar 可行性只读核对，写结果。

## 2. 角色、路径与硬规则

- 你运行在车主的 macOS 电脑上（DSH）。假设仓库 clone 在 `~/er6-handoff`；路径不同自行替换。Mac 需有 `python3`（`/usr/bin/python3`，没有就 `xcode-select --install`）。阶段 1 只用 Python 标准库，不需要装别的。
- 车：2020 款荣威 ER6 620 智享版原厂车机；软件 V3.1.0（770883P），硬件 2.4.7.1.5，AliOS 1.0.0-R-20200930.1625；A/B 槽，当前 SYSTEMB 770883P；预计内核 Linux 4.4.84 ARMv7（与公开仓库同构建，以本车实测为准）。
- 手机：华为 Mate 30 Pro 5G（LIO-AN00），HarmonyOS 4.2.0，HiCar 14.2.0.400（已核对）。
- **硬规则（必须遵守）**
  1. 保留原厂座舱和车辆功能；禁止改 MCU、CAN 或车辆控制程序；不猜密码、不盲刷、不跨车型试包。
  2. **4444 是一次性会话：任何 TCP 连接（含端口探测、`nc -z`、telnet、扫描）都会消耗它。** 要么直接正式连接，要么完全不碰；`ping` / `arp` 安全。
  3. 4445 是**无鉴权 root shell**（`0.0.0.0` 监听）：只在受控网络（家里路由 / 车主手机热点）下使用；作业完按需撤销；不要暴露到公网。
  4. 凭据、VIN、账号、设备唯一编号（蓝牙 MAC、序列号等）不得写进文档、命令记录或汇报；汇报时脱敏。
  5. 车机根分区默认只读：每次写 `/etc` 前 `mount -o remount,rw /`，写完 `cat` 回读；重启后回到只读。
  6. 一步失败就记录原始输出并停下汇报，不要盲目重试消耗 4444。
  7. **本次车主授权范围**：阶段 1（注入取 root、写 `/etc/rootshell.sh` + `rootshell.service` 固化 4445）+ 车机只读核对 + 记录到 `PROGRESS.md`。核对通过后若要往 `/data` 部署或装服务，先向车主汇报并确认。

## 3. 小丫板现状（注入器，已核验）

- 固件 mg6-inject（主载荷 4444），USB 描述符已与原版 Pico 逐字节核对：VID `0x0525` / PID `0xA4A7`，iManufacturer `MGREC`，iProduct `MGREC Inject`，iSerial = 94 字节主载荷。
- 插车机用板子的 **OTG（原生 USB）口**，不是 CH340/TTL 口。
- 板子现在运行 mg6-inject；原 xiaozhi 固件的整片备份只在 Windows PC（见第 0 节），恢复小丫需要那份备份。

## 4. 阶段 1：取 root

### 4.1 物理触发
1. 板子 OTG 口插车机 USB 口（必须在车机冷启动之前插着；运行中插拔不保证触发）。
2. 整车彻底断电再上电：熄火、锁车，等 USB 真正断电——以板子电源灯熄灭为准（纯电车锁车后车机可能仍供电，必要时等几分钟）；然后上电。
3. 等 40–60 秒，让车机启动完成、载荷管道建立。

### 4.2 找车机 IP（不要碰 4444）
- 车机要连在 Mac 可达的 Wi-Fi 上（之前记录 192.168.3.40，弱信号，IP 会变）。
- 路由器后台，或 `ping` 扫网段 / `arp -a` 找；`ping <IP>` 安全。

### 4.3 连 4444（一次性）

```bash
python3 -u ~/er6-handoff/tools/car_shell.py --ip <车机IP> "id"
```

- 脚本自动等端口（最长 240 秒），连上后等 4 秒再发命令。
- 看到 `uid=0(root) gid=0(root)` 才算成功。
- 端口没开：检查板子是否冷启动前插好、是否真正断电、IP 是否正确。重试要重新整车断电冷启动（软重启不断 USB 电，不触发）。

### 4.4 同一次 4444 会话内固化 4445

4444 断开即关闭，以下必须在**同一次连接**里做完（`car_shell.py` 支持一次传多个命令参数；对应 `reference/er6固化序列.md` ①–④）：

```bash
python3 -u ~/er6-handoff/tools/car_shell.py --ip <车机IP> \
  "id" "uname -a" "cat /proc/cmdline" "df -h" \
  "mount -o remount,rw /" \
  "printf '%s\n' '#!/bin/sh' 'while true; do' '  rm -f /tmp/p5' '  mkfifo /tmp/p5' '  cat /tmp/p5 | /bin/sh | /bin/busybox nc -l -p 4445 >/tmp/p5' '  sleep 1' 'done' > /etc/rootshell.sh" \
  "chmod +x /etc/rootshell.sh" \
  "cat /etc/rootshell.sh" \
  "printf '%s\n' '[Unit]' 'Description=root shell on 4445' 'After=network.target' '' '[Service]' 'ExecStart=/bin/sh /etc/rootshell.sh' 'Restart=always' 'RestartSec=2' '' '[Install]' 'WantedBy=multi-user.target' > /etc/systemd/system/rootshell.service" \
  "cat /etc/systemd/system/rootshell.service" \
  "systemctl daemon-reload" "systemctl enable rootshell.service" "systemctl start rootshell.service" \
  "sleep 2" "netstat -ltn | grep 4445"
```

- 看第一组输出：`uid=0(root)`；`mount -o remount,rw /` 若报错（可能 dm-verity）→ 停，记录报错。
- `cat` 回读两份文件必须与写入内容一致（7 行脚本、unit 文件）。
- `netstat -ltn | grep 4445` 应出现 `0.0.0.0:4445 LISTEN`。
- `systemctl` 不存在/报错：记录 `ls /etc/init* /etc/rc*`，停，汇报。
- 4445 没起来：在 4444 会话里 `sh /etc/rootshell.sh &` 手动起再 `netstat -ltn | grep 4445`；能起说明脚本没问题、是自启方式问题。

### 4.5 验证 4445（另开一个终端）

```bash
python3 -u ~/er6-handoff/tools/carsh2.py --ip <车机IP> "id"
```

→ `uid=0(root)` 即固化完成。之后 4444 可断开，板子可拔（重触发需再冷启动）。

## 5. 车机只读核对（HiCar 可行性，经 4445，不改任何东西）

```bash
python3 -u ~/er6-handoff/tools/carsh2.py --ip <车机IP> \
  "uname -a" "cat /proc/cmdline" "df -h" \
  "cat /etc/os-release 2>/dev/null | head -5" \
  "ls -l /lib/ld-* /lib/libc.so.6 2>&1; strings /lib/libc.so.6 2>/dev/null | grep -m1 'GNU C Library'" \
  "ls -l /usr/share/bluetooth-files/ 2>&1 | head -20" \
  "which bluetoothd hcitool hciconfig hciattach btmgmt 2>&1" \
  "ls -ld /usr/lib/bluetooth /var/lib/bluetooth /etc/bluetooth 2>&1" \
  "systemctl is-active bt.service; systemctl status bt.service --no-pager 2>&1 | head -5" \
  "ls /sys/class/bluetooth 2>&1" \
  "ls /keyinfo/bt/bluesdk/ 2>&1 | head" \
  "zcat /proc/config.gz 2>/dev/null | grep -E 'CONFIG_BT(=|_)|CONFIG_BT_HCIUART|CONFIG_BT_LE' | head -20; ls /boot/config* 2>&1" \
  "systemctl status dbus --no-pager 2>&1 | head -3; ls /usr/share/dbus-1/system.d/ 2>&1 | head" \
  "which nmcli NetworkManager 2>&1; systemctl list-units --type=service 2>/dev/null | grep -iE 'network|wpa|dnsmasq|hostapd' | head" \
  "iw dev 2>&1 | head -30" \
  "iw list 2>&1 | grep -E 'valid interface combinations|Interface combinations|AP$|5745|5180|149' | head -20" \
  "ifconfig -a 2>/dev/null | sed -n 's/^\(p2p-wlan0-[0-9]*\).*/\1/p'" \
  "which ffmpeg; ffmpeg -version 2>&1 | head -2; ffmpeg -hide_banner -codecs 2>/dev/null | grep -i aac | head" \
  "ls /sys/class/gpio/ 2>&1 | head; ls /data /etc/systemd/system 2>&1 | head -40"
```

判读要点（对照 HelloCar 的需求）：

- **glibc**：预期 2.21（作者车）；HelloCar 需 2.34+。PC 侧已备 Debian 12 armhf glibc 2.36 sysroot（仓库 `hicar/hicar-sysroot.tar.gz`，78 个库），不需要升级车机 glibc。
- **蓝牙**：预期没有 bluetoothd / BlueZ 目录（原厂是 BlueSdk 用户态栈，`/keyinfo/bt/bluesdk`，`/usr/share/bluetooth-files/BCM4349B1_fw.hcd` + `brcm_patchram_plus` 在位）；`bt.service` 应为 active。→ 需要另起 BlueZ 5（PC 侧已验证 Debian 12 armhf `bluetoothd 5.66` 在 sysroot 下可跑）。
- **内核**：`CONFIG_BT`、`CONFIG_BT_LE`、`CONFIG_BT_HCIUART`、mgmt 接口等；没有 `/proc/config.gz` 就查 `/boot`、`/lib/modules/$(uname -r)/`。
- **D-Bus**：system bus 存在（`dbus-1.service`，`busctl` 可用）。
- **NetworkManager**：预期没有（原厂 nettoold/dnsmasq/P2P-GO 热点，`iw` 管理）→ HelloCar 的 `radio.rs` 需要改。
- **Wi-Fi**：`iw dev` 应有 `p2p-wlan0-N`、`type P2P-GO`（原厂热点）；`iw list` 看是否支持 AP 模式与 5 GHz（149 / 5745 MHz）。
- **ffmpeg**：有；看 `aac` 解码/编码（`ffmpeg -hide_banner -codecs | grep -i aac` 的 A/D 标志）。
- **空间**：`/data` 余量（LinuxPlay 部署约 150 MB；HelloCar 另计）。

## 6. 结果记录与汇报

- 把结果追加到本仓库 `docs/PROGRESS.md`（或本地副本）末尾（`YYYY-MM-DD` 一节，格式照现有条目）：阶段 1 结果（是否 `uid=0`、固化是否成功、4445 是否 LISTEN）、只读核对表（每项 值 / 通过-不通过-未验证）、未验证项、下一步。
- 不写敏感值。
- 向车主汇报：简短 pass/fail 表 + 卡住的地方 + 建议。

## 7. 若核对通过

按 H2/H3 计划（先电脑上适配，再上车；写入 `/data` 或装服务前先向车主确认）：

- **H2**：`/data/hellocar` 运行环境（`hicar/hicar-sysroot.tar.gz` + `hicar/hellocar-linux-armv7.tar.gz` + Debian 12 bluez 5.66 + 启动器）；fork HelloCar 改 `radio.rs`（去掉 NetworkManager，改用原厂 P2P-GO 热点 / `iw` / dnsmasq，网段 `192.168.49.0/24`、网关 `192.168.49.1`、149 信道）；写消费端（`media.sock` → GStreamer/ALSA/触摸/按键）；会话脚本 + 恢复。
- **H3**：上传 `/data` → 首次 `--pair 120` 配对 → 上屏/触摸/音频验证 → 退出恢复原厂。

## 8. 回滚 / 恢复

- 撤销 4445：

```sh
systemctl disable --now rootshell
rm -f /etc/rootshell.sh /etc/systemd/system/rootshell.service
```

- 恢复小丫板（需要时；备份在 Windows PC，未上公开仓库）：接回屏 GPIO19/20 线；Mac 上装 esptool（`python3 -m pip install --user esptool`）；`ls /dev/cu.*` 找 CH340 口；`python3 -m esptool --chip esp32s3 --port /dev/cu.usbserial-XXXX -b 460800 write-flash 0x0 <备份路径>/xiaoya-esp32s3-full-20261218.bin`；刷完物理拔插 USB。
- 车机侧：阶段 1 只写入 `/etc/rootshell.sh` 与 `/etc/systemd/system/rootshell.service`；rootfs remount 的改动重启后回只读。

## 9. 坑（别踩）

- 4444 一次性：探测/扫描/重连都会消耗；重试 = 重新冷启动。
- `car_shell.py` 每条命令只收 2.5 秒输出；慢命令用 `carsh2.py`（4445，标记分帧，默认 60 秒/条）。
- 板子要插 OTG（原生 USB）口，且在冷启动前插好；软重启不触发（USB 不重新枚举）。
- 车机 IP 每次可能变。
- 漏了 `mount -o remount,rw /` 会静默写入失败（echo 标记照样打印）。
- 凭据 / VIN / MAC / 序列号不入文档。
- 本仓库 `hicar/scripts/` 里的 `.sh` 是 WSL 路径（`/mnt/c/...`），在 Mac 上用需改路径；仅作参考。
