# ER6 LinuxPlay 阶段 0（PC 侧准备）产物清单

日期：2026-12-18。位置：`C:\Users\xiagu\er6-prep\`（库外暂存区）。未连接、未写入车机。

## 来源

- 仓库克隆：`C:\WebDAV\ER6-AliOS\banma-er6-linuxplay`（origin `LF2023/er6play`，upstream `lampofaladdin/banma-er6-linuxplay`，HEAD `6846356`）。
- Node 16.20.2 armv7l：官方 `nodejs.org/dist/v16.20.2/` 下载，SHA-256 与官方 `SHASUMS256.txt` 一致（`5f2a2a34…8429`）。
- 认证材料：`Roylyl/LinuxPlay` 公开源码 tag `V1.0.0` 的 `resources/authentication/`（与 `main` 字节一致）。
- sysroot 候选：Debian 9 (stretch) armhf 的 `libc6_2.24-11+deb9u4`、`libstdc++6_6.3.0-18+deb9u1`、`libgcc1_6.3.0-18+deb9u1`、`libatomic1_6.3.0-18+deb9u1`（archive.debian.org，sha256 见 `downloads/debian9-armhf/` 下载记录）。**候选，未在车机验证。**

## 目录映射（stage → 车机）

| stage 路径 | 车机路径 | 说明 |
|---|---|---|
| `stage/data/carplay/n16/node-v16.20.2-linux-armv7l/` | 同左 | 官方 Node 16.20.2 armv7l（`bin/node` 74 MB） |
| `stage/data/carplay/sysroot/` | 同左 | 16 个 glibc 2.24 / libstdc++ 6.0.22 库文件（候选，见下） |
| `stage/data/carplay/node.sh` | 同左 | 启动器：`sysroot/ld-linux-armhf.so.3 --library-path sysroot:lib …/bin/node` |
| `stage/data/carplay/app/build/engine/` | 同左 | 上游 `build/engine` + `patches/linuxplay-er6.patch`，36 文件，校验通过 |
| `stage/data/carplay/app/node_modules/` | 同左 | `npm ci --omit=dev --ignore-scripts`（package-lock 锁定；134 包，17 MB） |
| `stage/data/carplay/app/package.json` | 同左 | 上游 package.json |
| `stage/data/carplay/app/resources/icons/` | 同左 | 上游图标（引擎读 `winplay-256/512.png`） |
| `stage/data/carplay/app/resources/authentication/` | 同左 | `identity.pk8`、`certificate.p7b`（公开上游源码自带） |
| `stage/data/linuxplay/*` | 同左 | host_er6.js、linux-platform-er6.pl、bt_agent-er6.pl、hotspot-full-er6.sh、daily-er6.js、am-keysync.sh、opus_helper、touch_cal.json |
| `stage/data/linuxplay/target.conf.EXAMPLE` | 不要原样上传 | 需在车机生成 `target.conf`，`MAC=` 填 iPhone 蓝牙地址 |
| `stage/etc/systemd/system/linuxplay-daily.service` | 同左 | 开机自启单元（阶段 3 才启用） |

## 已做校验（本机）

- `checksums/baseline.sha256`：291/291 通过。
- 引擎还原：`git -c core.autocrlf=false apply patches/linuxplay-er6.patch` 后 `checksums/engine-er6.sha256` 36/36 通过（Windows 默认 autocrlf=true 会写出 CRLF，导致 11 个补丁文件校验失败，必须加该参数）。
- Node tarball SHA-256 = 官方 `SHASUMS256.txt` 值；`bin/node` sha256 `6a3e4530…e33d`。
- `root-tools/pico/SHA256SUMS.txt`：全部通过（Pico UF2 固件未烧录）。
- 认证文件：V1.0.0 与 main 字节一致（identity.pk8 67 B、certificate.p7b 607 B）。
- 离线回归：`node --test tests/*.cjs` 35/35；`perl tests/test_rfcomm_parse.pl` PARSE_REGRESSION_OK；WSL `python3 -m unittest test_hotspot_full test_hotspot_rollback_offline` 20/20。
- `stage/SHA256SUMS.txt`：74 个关键文件，全部 OK（node_modules 不在内，按 lock 校验 60/60 非 dev 包在位）。
- 候选 sysroot：`readelf` 确认 libc.so.6 提供 GLIBC_2.17…2.24，libstdc++.so.6 提供 GLIBCXX_3.4.21/3.4.22、CXXABI_1.3.9/1.3.10；Node 16 二进制 NEEDED 8 个库全部在内；qemu-arm 下用 sysroot 加载器跑 Debian armhf busybox 输出 `sysroot-ok`。
- Node 在 qemu-arm 下 `-v` 段错误（strace 停在 ET_EXEC 0x10000 的 mmap MAP_FIXED），属 qemu-user 限制，不能据此判断车机，留待实车验证。

## 缺口 / 待办（上车前或上车时）

1. **车机专属参数**（脚本默认是作者车的值，必须替换，未做）：
   - `hotspot-full-er6.sh` 的 `ER6_BT_MAC` 默认值 → 本车出厂蓝牙 MAC（不符会 `MAC mismatch` 中止）。
   - 同脚本 AP 密码环境变量默认值 → 本车 AP 密码（`AP_SSID`/`AP_CH` 运行时从 `iw dev` 读，读不到会兜底到作者车 SSID）。
   - `/data/linuxplay/target.conf`：`MAC=<iPhone 蓝牙地址>`（脚本只读这一项，格式校验 `AA:BB:…`）。
2. **sysroot**：交付包原始 17 文件清单未公开；当前 16 文件为 Debian 9 armhf 候选，需实车 `node.sh -v` 与引擎启动验证。`/data/carplay/lib` 内容未知（node.sh 的 library-path 含它），暂留空目录。
3. **上传后需 `chmod +x`**：`push2.py` 不设权限；`node.sh`、`hotspot-full-er6.sh`、`am-keysync.sh`、`linux-platform-er6.pl`、`opus_helper`、`n16/.../bin/node`、`sysroot/ld-linux-armhf.so.3` 等需可执行位。
4. **未取得**：Pico / ESP32-S3 板与数据线；iPhone（及其蓝牙地址）；本车硬件版本/零件号核对。
5. **未做**：任何车机连接、root 注入、写入、烧录。
