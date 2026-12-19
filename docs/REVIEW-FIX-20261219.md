# ER6 HiCar M3 — Codex 审查复核与修复报告（2026-12-19）

范围：对 Codex 交叉静态审查（LF2023/HelloCar `1aa4236`、LF2023/er6-handoff `3495dba`、LF2023/er6-private）逐条复核并在**电脑端**修复、编译、模拟测试；本轮**未操作车机**。
相关仓库提交：LF2023/hicar-rfcomm `095d5d6`、LF2023/HelloCar `76ec02e`（+ `7a56395`）、LF2023/er6-handoff `e66f391`、LF2023/er6-private `d15c5c4`（本报告另见 `docs/PROGRESS.md`）。

### 2026-12-19 Codex 独立审查复核与修复（仅电脑端，未动车机）

车主转来 Codex 对 LF2023/HelloCar `1aa4236`、er6-handoff `3495dba`、er6-private 的交叉静态审查（P0-1..4 / P1-1..5 / P2），要求先复核再修，只在电脑端改码/编译/模拟测试，完成后交 Codex 复审。

**逐条复核结论**
- P0-1.1 UIH FCS 范围：确认存在。旧码对所有帧按 addr+ctrl+len 算 FCS；Linux `net/bluetooth/rfcomm/core.c` `__fcs`/`__fcs2`/`__check_fcs`、btstack（注释 RFCOMM §5.1.1）、banma Perl 桥（fcs2/fcs3）均为 UIH 只覆盖 addr+ctrl、非 UIH 覆盖 addr+ctrl+len。已修复。
- P0-1.2 fcs_ok 未检查：确认存在（两会话均不检查）。已改为 `Frame::accepted()=valid&&fcs_ok`，坏帧丢弃并计数 `bad_frames()`。
- P0-1.3 两字节长度编码：确认存在。旧码 `l1=((len>>7)<<1)|1`、解码 `(l1>>1)<<7`；Linux `__len16(len)=len<<1`（LE16）、btstack `(len&0x7f)<<1, len>>7`、Wireshark `(l0>>1)|(l1<<7)` 三者一致。已按该规则重写编解码，并限制 2 字节长度仅 UIH 可用（命令帧 2 字节长度或非零长度判无效）。
- P0-1.4 自回环测试掩盖：确认（测试盲区）。已加不依赖本 crate 编码器的 Linux 派生向量（SABM 03 3f 01 1c、UA 1b 73 01 18、DM 1b 1f 01 f9、DISC 13 53 01 77、UIH 1b ef 07 41 42 43 8f、credit 1b ff 01 0f 93、MSC 03 ef 09 e3 05 0b 8d 70、长度 128/200/300/666/0x7fff）；发现 Perl case 3 的 FCS 0x99 是占位值（既不匹配 2 字节 0x70 也不匹配 3 字节 0xf2），改为断言其无效。
- P0-1.5 载荷+credit 帧漏更新额度：确认存在（`ClientSession` 用 `else if`）。已改为先独立累加 credit 再处理载荷；`ServerSession` 也读取对端 credit。
- P0-1.6 同连接多 DLCI：确认存在（ServerSession 单 dlci、conn_worker 单 bridge）。已重写为每 DLCI 独立状态（PN/SABM/DISC/DM 按 DLCI、独立 pending/chunk），conn_worker 每 DLCI 一个 bridge（control=channel、business=channel+1，未知信道回 DISC）；另补 RX credit 补发（flow_on 且余量<5 时补 15），README/tests 同步。
- P0-2 子进程日志丢失：确认存在（`spawn()` stdout/stderr=null）。已改为子进程 stdout/stderr dup 主进程 stdout（进 hellocar.log）；worker 行 `[radio]`/`[rfcomm]`/`[session]`；错误用固定 token（`stage:<stage>:<reason>`），`auth` 元数据仍只输出白名单数值，日志无 PIN/密码；install/脚本 umask 077、目录 700、env/录制 600。
- P0-3 假启动成功：确认存在。已实现：`start_listeners` 同步绑定 PSM3（失败即 Err）；radio `activate()` 依次发 stage `bluetooth_ready→services_ready→advertising_ready`，注册/监听/广播（BlueZ 与 raw-HCI 都失败）均致命；backend 发 `network_ready/session_worker_ready/media_listeners_ready` 后才 `ready`，运行期加 `session_established`（DMSDP negotiated）、`media_received`（epoch_video_frames>0）、`display_ready`（consumer 回报 pipeline playing）；消费者输出 `[consumer] stage …` 并经 media.sock kind129 `display-status` 回报，live.rs 暴露 `consumer_display`；脚本 start 等 ready 行并打印 stage 序列，失败 fail_restore。**显示成功**只做到管道 PREROLLED/PLAYING 的证据，真实出画面待实车目视。
- P0-4 会话脚本：确认存在（原无中断 trap、pid 无身份校验、`ps|grep -F` 模糊匹配、恢复只看 is-active、无失败诊断）。已改：start 装 EXIT/INT/TERM/HUP trap 自动 restore；pid 记录 `pid /proc/<pid>/stat starttime` 并校验 argv 含精确程序路径；清理改为遍历 /proc 精确匹配 argv 中的程序路径（loader 或直启均可）；stop/restore 加验 bt.service MainPID 存活且至少一进程持有 /dev/ttyS2，失败 rc=2 并把 systemctl status/ttyS2 持有者/ps/hciattach 尾追加到 `logs/recovery-fail.log`、保留 /tmp/hellocar-run；restore 幂等；原厂完整验收（手机重连/音乐/电话/方向盘按键/配对记录）写入 runbook 由车主确认。
- P1-1 热点参数：确认存在（`Offer` 不保存频率，credentials/协商硬编码 5745；client_ip 默认 owner+1 且 backend 严格要求等于 peer_ip）。已改：Offer 保存 frequency 并用于 credentials、能力应答与客户端选择校验（测试 5180/5200/5745/5825 + 2412/6000 拒绝）；`client_ip_for()` 校验/推导同 /24 非网络/广播/owner 地址；backend TCP accept 允许热点 /24 内其他主机（仍需已认证），学习实际源地址为 peer_ip（`peer_ip_learned`）供 HiSight/media 使用。
- P1-2 自动回连：确认存在（`SdpQuery.peer` 存 MAC 却被当设备路径传给 `selection.allows` → 查询立即被取消；成功分支还会因 `selection.address(peer)` 失败报 invalid reconnect peer）。已改 SdpQuery 分 `device`（BlueZ 路径，用于选择校验与 slots）/`address`（SDP+dial）；加单测。完整回连状态机（已配对/断开重连/超时/设备切换）车机待验证。
- P1-3 加载器/worker：确认存在且严重。实测 `ld.so --library-path … hellocar` 时 /proc/self/exe=ld.so，旧 `Command::new(current_exe())` 会让 ld.so 把 "radio-worker" 当程序执行。已加 `worker_command()`：/proc/self/cmdline 首参为 ld-linux/ld.so 时按原加载器参数+程序路径重组；另加隐藏 `hellocar spawn-selftest`（三个 worker 各发 probe）与 test-mode 可省略 session/media fd 以生成真实 worker。
- P1-4 录制：确认存在（env 默认 `--record /data/hellocar/records` 追加写、无上限、权限宽）。已改默认关闭；`--record` 时默认上限 64 MiB / 300 s / 剩余 <256 MiB 自动停录；目录 0700、文件 0600；触发上限/低盘/写失败即 `stage recording=stopped reason=…`。
- P1-5 显示与退出：确认（仅日志、无恢复、EOF 即退出、return_to_car 仅打印）。已改：解析 gst-launch stdout 的 PREROLLED/PLAYING/ERROR 并发 display-status；管道退出/写失败/围栏按 2 s 限速重启并请求 keyframe；重启/围栏后只从 IDR 喂帧；ReturnToCar 停止视频管道释放画面层（待实车验证可见性）；会话结束/退出发 touch 释放、杀子进程；SIGTERM/SIGINT 干净退出；keep listening 并在 receiver 断开后重新 accept（重连）。保持 800×480 默认，未做竖屏/触摸映射优化。原厂倒车影像/空调界面优先级依赖原厂 UI/DRM 分层，未验证。
- P2 文档：已同步（见下）。

**修改文件与提交**
- LF2023/hicar-rfcomm `095d5d6`：`src/ts0710.rs`、`src/rfcomm.rs`、`README.md`。
- LF2023/HelloCar `76ec02e`（+ 文档提交 `7a56395`）：`hicar-rfcomm/src/{ts0710,rfcomm}.rs`（vendored 同步）、`src/hicar/{user_rfcomm,radio,session,backend,live,cli}.rs`、`er6-consumer/src/{main,lib}.rs`、`er6-consumer/Cargo.toml`、`ER6-CHANGES.md`。
- LF2023/er6-handoff `e66f391`：`hicar/er6-hellocar-m3-20261219.tar.gz` + `.sha256`。
- LF2023/er6-private `d15c5c4`：`TASK.md`、`docs/PROGRESS.md`、`docs/M3-RUNBOOK-20261219.md`。本地 WebDAV 同步更新 [M3-RUNBOOK-20261219.md](M3-RUNBOOK-20261219.md) 与本文件。
- 部署包源目录 `er6-prep/m3/pkg/er6-hellocar-m3/`：`install.sh`、`README.md`、`files/scripts/hellocar-session.sh`、`files/scripts/hellocar.env.sample`、`files/hellocar`、`files/hicar-consumer`。

**验证结果（均 home-ai，x86_64 单测 + armv7 交叉编译 + qemu-arm-static 8.2.2 模拟）**
- 单测：hicar-rfcomm 39/39；hellocar `--lib` 64/64（含 le_adv 2、session 频率 4、radio client_ip/回连 2、er6_tests）；hicar-consumer 10/10（含 display_feedback）。
- 上游 python harness（x86_64 debug 二进制）：test-hicar-rust.py 1700 例 passed；session 184 + invalid 3 passed；backend passed（私有 worker/超时/reconnect 等）；live passed；dmsdp 182/15 passed；hisight 145/10 passed；identity-init passed。radio harness 未过：需 dbus-next（已装 venv）且其 mock 期望原版 NetworkManager/Channel 行为与无硬件下 activate 成功——与 fork 设计冲突，属预期，非回归。
- ARMv7：binfmt_misc 注册 qemu-arm-static 后以 `ld-linux-armhf.so.3 --library-path sysroot:lib` 显式加载运行：`hellocar spawn-selftest` → exe=ld.so（证实前提）、radio-worker/session-worker/media-worker 全 ok（argv0=hellocar）；`hellocar run --test-mode --test-radio-fd`（mock radio，省略 session/media fd → 真实 session-worker）输出 stage `network_ready`("hotspot_offer")→`session_worker_ready`("worker")→`media_listeners_ready`→`ready`，SIGTERM 后 `stopped`、退出码 0、stderr 空；`hicar-consumer`（假 gst/aplay 命令）输出 listening→receiver_connected→video=prerolled/playing→config→keyframe→display=stopped(return_to_car)→恢复→recording=stopped reason=limit_bytes(1,052,604 B)→session=end→重新 accept（receiver_connected 计数 2）→consumer=stopped，退出 0；录制目录 700、文件 600。media-worker 与 radio-worker 在真实主进程内的完整协议流未在 qemu 下跑（无真实 D-Bus/BlueZ/HCI），仅 spawn-selftest 覆盖启停与应答。
- 独立协议样本：ts0710 测试内 Linux 派生向量 + Perl 向量（见 P0-1.4）。

**最新产物**
- armv7 `hellocar`：1,264,900 B，sha256 `547b5e52b3180ed8125ead9dc86fc6e91a72b11f88f9d89a6e6a295e0bbe3978`（GLIBC ≤2.34）。
- armv7 `hicar-consumer`：664,024 B，sha256 `cf2ceea363ae3149ef6cc3fec489db4b1cf93e6f1e16cb3c525a0c46d2629cda`。
- M3 tarball：13,157,333 B，sha256 `93afc6791acb9069cb2b56ea52fa95cd0120f2f47de37c8a927007b1c511daee`（公开仓 `e66f391`）。

**未解决风险 / 实车验收清单（待 M3，交 Codex 复审后由 DSH 执行）**
1. raw-HCI LE 广播是否被 BCM4349B1 接受、Mate 30 Pro 是否搜到 HelloCar（advertising_ready detail=raw_hci 或 bluez）。
2. BlueZ 5.66 与本车 D-Bus 1.8.2/kdbus+ubus 混用、ProfileManager1 无 Channel 注册、SDP 查询。
3. 与手机真实 RFCOMM 互操作：新 FCS 规则、2 字节长度、多 DLCI（control+business 同一 L2CAP）、RX credit 补发是否被华为栈接受；若手机拒帧将表现为 SABM/DISC 循环或 bad FCS 计数。
4. 真实 HiCar 会话/媒体/画面：session_established→media_received→display_ready，是否真在屏上看到画面及位置（800×480 on 960×1280）、触摸映射；return_to_car 后原厂界面是否可见；倒车影像/空调界面优先级。
5. 原厂恢复：stop RC=0 + MainPID/ttyS2 校验 + 车主确认手机重连/音乐/电话/方向盘按键/配对记录；中断恢复 trap、pid 复用保护仅在电脑端静态审阅，未实机执行。
6. 回连模式（PHONE_MAC）与客户端 DHCP 实际地址（peer_ip_learned）未实测；dmesg 未采集。
