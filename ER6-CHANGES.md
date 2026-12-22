# ER6 fork notes — user-space RFCOMM/SDP (no kernel `rfcomm.ko`)

Fork of HelloCar (`Aki894/HelloCar` @ `fc4eae2`) for the 2020 Roewe/Feifan ER6 head unit
(Linux 4.4.84 armv7, `bluetooth.ko` + `hci_uart.ko` present, **no `rfcomm.ko`**).

The stock radio uses kernel RFCOMM sockets (`BTPROTO_RFCOMM`), BlueZ `ProfileManager1`
and `/usr/bin/sdptool` — all unavailable without kernel RFCOMM. This fork routes the
same protocol over kernel **L2CAP** sockets (`BTPROTO_L2CAP`) with user-space TS 07.10
and SDP from the bundled `hicar-rfcomm/` crate (same git tree as `LF2023/hicar-rfcomm`).

## What changed

| File | Change |
|---|---|
| `Cargo.toml` | new dependency `hicar-rfcomm = { path = "hicar-rfcomm" }` |
| `hicar-rfcomm/` | user-space TS 07.10 / SDP crate (frame codec, SDP server/client, RFCOMM server/client sessions, L2CAP socket FFI) |
| `src/hicar/user_rfcomm.rs` | new: bridge threads between L2CAP and the backend's stream fds — `dial()` (client role: PSM 3 connect + ClientSession handshake + byte pump over a socketpair), `start_listeners()` (SDP server PSM 1 + RFCOMM listener PSM 3; one socketpair per accepted DLC, stream selected by DLCI: `channel*2` = control, `(channel+1)*2` = business), `SdpQuery` (client SDP query replacing `sdptool`) |
| `src/hicar/radio.rs` | removed `rfcomm_socket`/`rfcomm_ready`/sdptool `SdpQuery`/`rfcomm_channel`; `activate()` starts user-space listeners instead of BlueZ `ProfileManager1.RegisterProfile`; reconnect/business dials use `user_rfcomm::dial`; `poll_inbound()` forwards accepted DLCs to the backend as `rfcomm` events; `hotspot()` reads the **vendor P2P-GO hotspot** (iw / sysfs / ip) instead of creating an AP via NetworkManager |
| `src/hicar/le_adv.rs` | new (unix): raw-HCI legacy LE advertising fallback — `HCI_LE_Set_Advertising_Parameters` (ADV_IND, 100 ms, public addr, all 3 channels) / `Set_Advertising_Data` / `Set_Advertising_Enable` sent over an `AF_BLUETOOTH` `SOCK_RAW` HCI socket with Cmd Complete/Status checking; payload built to match BlueZ `bt_ad_generate()` (Service Data 0xFDEE=beacon payload, Complete Local Name `HelloCar`, Flags 0x06; 28 bytes) |
| `src/hicar/session.rs` | `Offer::parse` relaxed: owner/client must be in the same private /24 (was hard-coded `192.168.49.x`), frequency any 5 GHz value (was `5745` only) |

Still uses BlueZ (D-Bus) for: `AgentManager1` pairing agent, `Adapter1` properties/address,
`Device1` properties, and the raw HCI `mgmt` socket for bondable/connectable settings.

LE advertising: `activate()` still tries BlueZ `LEAdvertisingManager1.RegisterAdvertisement`
first and, if that fails, falls back to `le_adv::start_advertising()` (see above); the fallback
is stopped in `cleanup()`. Log lines: `[radio] LE advertising via BlueZ unavailable: ...; trying raw HCI LE advertising`
then `[radio] raw HCI LE advertising enabled (28 bytes)` or `[radio] raw HCI LE advertising failed: ...`.

## New environment/config inputs

| Variable | Meaning |
|---|---|
| `HELLOCAR_AP_PASSWORD` | **required** in vendor-hotspot mode: the existing P2P-GO hotspot passphrase (the phone receives it in the offer) |
| `HELLOCAR_CLIENT_IP` | optional: IP offered to the phone as its own address (default: owner IP with last octet +1) |

`--network-interface IFACE` must name the existing P2P-GO interface (e.g. `p2p-wlan0-0`);
it is read, not created or modified.

## Known limitations / to verify on the car

- **SDP**: resolved by registering the FE35/FE36 ServiceRecords (with `ServiceRecord` XML, no
  `Channel` option) through BlueZ `ProfileManager1.RegisterProfile`; BlueZ's own SDP server on
  PSM 1 answers the queries and does not open a kernel RFCOMM socket. Our user-space SDP server
  is no longer started (`sdp_loop` kept for reference).
- **LE advertising**: on Linux 4.4 BlueZ 5.66 registers no `LEAdvertisingManager1` (it needs mgmt
  `Add Advertising`, >= 4.12), so the BlueZ path fails and the raw-HCI `le_adv` fallback takes
  over. Verified only by unit tests + compile so far; the connectable `ADV_IND` on hci0 and the
  phone seeing `HelloCar` still need on-car confirmation.
- Client-side TS 07.10 TX is credit-gated with plain 120-byte chunking (the iAP2-specific
  message-boundary handling of the author's bridge is not ported; HiCar may need its own).
- No cross-compile target added yet (`armv7-unknown-linux-gnueabihf`); code is `#![cfg(unix)]`
  and builds on x86_64 Linux with the existing test suite: 57/57 lib tests pass.
- Verified only as `cargo check` / `cargo test --lib` on x86_64; no on-car run yet.

## Cross-compile (x86_64 Linux host -> armv7-unknown-linux-gnueabihf)

Build host: home-ai (Ubuntu 24.04, x86_64). The car runs Debian 12 glibc 2.36 sysroot (`hicar-sysroot`),
so the binary must not require symbols newer than 2.36.

```sh
# 1) Rust target (rsproxy mirror was used on home-ai)
RUSTUP_DIST_SERVER=https://rsproxy.cn rustup target add armv7-unknown-linux-gnueabihf --toolchain stable
# 2) Cross gcc + armhf libc headers
sudo apt-get install -y --no-install-recommends gcc-arm-linux-gnueabihf libc6-dev-armhf-cross
# 3) Debian 12 armhf glibc 2.36 sysroot for linking
#    (Ubuntu's cross libc is 2.39 -> "GLIBC_2.39 not found" on the car sysroot)
curl -O https://security.debian.org/debian-security/pool/updates/main/g/glibc/libc6_2.36-9+deb12u15_armhf.deb
curl -O https://security.debian.org/debian-security/pool/updates/main/g/glibc/libc6-dev_2.36-9+deb12u15_armhf.deb
mkdir -p ~/armhf-sysroot && cd ~/armhf-sysroot
dpkg-deb -x ../libc6_2.36-9+deb12u15_armhf.deb . && dpkg-deb -x ../libc6-dev_2.36-9+deb12u15_armhf.deb .
# 4) Build
export CARGO_TARGET_ARMV7_UNKNOWN_LINUX_GNUEABIHF_LINKER=arm-linux-gnueabihf-gcc
S=$HOME/armhf-sysroot
export RUSTFLAGS="-C link-arg=-B$S/usr/lib/arm-linux-gnueabihf/ -C link-arg=-Wl,--sysroot=$S"
cargo build --release --target armv7-unknown-linux-gnueabihf
```

Notes:
- `-B <dir>` + `-Wl,--sysroot` are both needed: Ubuntu's cross gcc ignores `--sysroot` alone for its
  multiarch libc search and still links `/usr/arm-linux-gnueabihf/lib/libc.so.6` (2.39). `-B` redirects
  crt/libc startfile search to the Debian sysroot and `ld --sysroot` resolves the libc.so linker script's
  absolute `/lib/...` paths inside it.
- Result: `target/armv7-unknown-linux-gnueabihf/release/hellocar` (ELF 32-bit ARM, needs GLIBC <= 2.34),
  sha256 `6a0613bea19635a24b5a7de0d336620a6e73333d3686c34bb0d8c7f117ec924a` (1,219,844 bytes; includes er6-consumer + le_adv).
  Smoke-tested with qemu-arm + the Debian 12 glibc 2.36 sysroot: `--help` / `--version` OK.
- If crates.io is slow: `cargo --config 'source.crates-io.replace-with="rsproxy-sparse"' --config 'source.rsproxy-sparse.registry="sparse+https://rsproxy.cn/index/"' ...`.

## er6-consumer (`er6-consumer/`)

Rust (std only, no deps) consumer for HelloCar's `media.sock` (records: u32 LE N | kind | flags | reserved | pts_us | payload).

- Listens on `--live-socket /run/hellocar/media.sock` (Unix stream server), accepts the receiver.
- Video (kind 2, H.264 Annex B) -> stdin of `gst-launch-1.0 -q fdsrc ! video/x-h264,stream-format=byte-stream ! h264parse !
  ducatih264decvpe ! videoconvert ! waylandsink sync=false` (env `XDG_RUNTIME_DIR=/data/wayland`, `WAYLAND_DISPLAY=wayland-0`
  if unset) — the same pipeline host_er6.js verified on this unit (no videoscale: ducatih264decvpe hangs).
- Audio (kind 3, PCM s16le 44100 stereo) -> stdin of `aplay -q -D default -f S16_LE -r 44100 -c 2 -t raw -`
  (ALSA default = card0 IIS0, the audible sink per host_er6.js); kind 5 audio on/off honoured.
- kind 6 video fence -> restart the gst pipeline; kind 4/7/8 logged; kind 1 config logged.
- Touch `/dev/input/event5` (16-byte armv7) state machine (slot 0, ABS_MT_POSITION_X/Y, TRACKING_ID, BTN_TOUCH, SYN_DROPPED) ->
  kind 129 `{"type":"touch","contacts":[{"x":..,"y":..,"down":true}]}` / release `contacts:[]`, normalized over
  `--touch-area MINX,MINY,MAXX,MAXY` (default `0,0,959,1279`, full screen — set to the video rectangle once layout is known).
- Keys `/dev/input/event0`: 402 -> 9 previous, 403 -> 8 next, 164 -> 7 play/pause, 139 -> 0 home, 169 -> 2 confirm
  (provisional mapping, verify on car) -> kind 129 `{"type":"key-press","code":N}`.
- Options: `--video-cmd`, `--audio-cmd`, `--no-video`, `--no-audio`, `--no-input`, `--touch-dev`, `--key-dev`,
  `--record DIR` (dumps `video.h264` / `audio.s16le` for protocol validation).
- armv7 build: same toolchain/sysroot recipe as above (`cargo build --release --target armv7-unknown-linux-gnueabihf`
  inside `er6-consumer/`): 633,904 bytes, sha256 `7598ea859293ea3218f9cc57e737946f8e250d0f288a253840676c132ee6e239`,
  symbols <= GLIBC_2.34. Unit tests 9/9; fake-receiver smoke test dumped video/audio and logged fence/return_to_car.
- Not implemented: mic uplink (kind 7 / 130), return_to_car action (logged only), touch mapping for the 800x480-in-960x1280
  layout, mute/volume key sync (ER6 runs its own AudioManager; host_er6.js used am-keysync.sh — not wired here).

## 2026-12-19 Codex 审查修复（P0/P1）

Test counts: hicar-rfcomm 39/39, hellocar lib 64/64, hicar-consumer 10/10 (host x86_64);
upstream python harnesses pass for codec/session/backend/live/dmsdp/hisight/identity-init.
armv7 release: hellocar 1,264,900 B sha256 `547b5e52b3180ed8125ead9dc86fc6e91a72b11f88f9d89a6e6a295e0bbe3978`,
hicar-consumer 664,024 B sha256 `cf2ceea363ae3149ef6cc3fec489db4b1cf93e6f1e16cb3c525a0c46d2629cda`.

| Area | Change |
|---|---|
| `hicar-rfcomm/ts0710.rs` | P0-1: UIH FCS over Address+Control only, command FCS over Address+Control+Length (Linux `__fcs`/`__fcs2`, btstack, banma bridge); 2-octet length is `len<<1` LE (`l0=(len&0x7f)<<1, l1=len>>7`, decode `(l0>>1)|(l1<<7)`; Linux `__len16`, btstack, Wireshark), UIH only; `Frame::valid`/`Frame::accepted()`; independent Linux-derived test vectors |
| `hicar-rfcomm/rfcomm.rs` | P0-1: sessions drop `!accepted()` frames (counted, `bad_frames()`); `ClientSession` applies credits on payload+credit frames; `ServerSession` is a real multiplexer (BTreeMap per DLCI: PN/SABM/etc. per DLC, DISC/DM per DLC or DLCI 0, per-DLC pending TX/chunking, RX credit replenish 15 when <5 under credit flow control, `close_dlc`); `Event` now carries `dlci` |
| `src/hicar/user_rfcomm.rs` | inbound `conn_worker` handles several DLCIs per L2CAP connection (one bridge stream each; `stream` by `dlci/2`); `start_listeners` binds L2CAP PSM 3 synchronously (bind failure is returned, not just logged); `SdpQuery` keeps `device` (BlueZ path) and `address` (MAC) separately (P1-2) |
| `src/hicar/radio.rs` | P0-3: `activate()` emits stage events `bluetooth_ready` → `services_ready` → `advertising_ready`; RFCOMM listen / profile registration / advertising failures are fatal (`stage:<stage>:<reason>`); LE advertising falls back to raw HCI and if both fail activation fails; P1-2: reconnect SDP query keyed by device path, dials the stored address; P1-1: `client_ip_for()` validates/derives the offered client address (same /24, not network/broadcast/owner) |
| `src/hicar/session.rs` | P1-1: `Offer` keeps the hotspot `frequency`; credentials and negotiation (capability role reply + client selection check) use it instead of the hard-coded 5745; tests for 5180/5200/5745/5825 |
| `src/hicar/backend.rs` | P0-2: worker stdout/stderr dup the owner stdout (hellocar.log) instead of `Stdio::null()`; `stage` events printed; `session_established` (DMSDP negotiated), `media_received` (first video frame), `display_ready` (consumer pipeline stage) emitted once per epoch; P1-3: `worker_command()` re-executes workers through the original loader invocation from /proc/self/cmdline when `current_exe()` is ld.so; hidden `hellocar spawn-selftest`; P1-1: TCP accept also allows any host in the hotspot /24 and learns the actual phone IP; test mode may omit session/media fds to spawn the real workers |
| `src/hicar/live.rs` | accepts consumer feedback `{"type":"display-status","stage":...}` → `consumer_display` in status; media-worker probe for spawn-selftest |
| `src/hicar/{cli,session,radio}.rs` | worker probe reply for spawn-selftest |
| `er6-consumer/src/main.rs` | P0-3: `[consumer] stage ...` lines (listening/receiver_connected/config/video=prerolled|playing|error|keyframe/fence/pipeline_*_restart/display=stopped/recording=stopped/session=end); gst stdout is parsed and reported to HelloCar as display-status feedback; P1-4: recording opt-in with caps `--record-max-mb` 64, `--record-max-secs` 300, `--record-min-free-mb` 256, dir 0700/files 0600, stops on cap/low disk; P1-5: pipeline restart on exit/write failure/fence with rate limit, waits for IDR after restart/fence, sends `keyframe` feedback, `return_to_car` releases the video sink, keeps listening and re-accepts a reconnecting receiver, releases touch on exit, SIGTERM/SIGINT cleanup |
| `er6-consumer/src/lib.rs` | `display_feedback(stage)` + test |

## 2026-12-19 第二轮复审修复（Codex 独立复审）

Artifacts: armv7 hellocar 1,273,092 B sha256 `59c08643ed24c6982c6d1d95c742dae1446133fcf3e2efcb3860a01d3ef88143`;
hicar-consumer 669,268 B sha256 `824a7cfdbacbd3ea0cd1c383d8ac3c00d5b8843e270d1fef47a76db61ae6711b`.
Unit tests: hicar-rfcomm 43/43, hellocar lib 74/74, hicar-consumer 11/11.

| Item | Change |
|---|---|
| P0-1 TX credits/MTU | `ServerSession` TX is credit-gated per DLC and capped by the PN-negotiated MTU (one frame per credit; PN with 0 credits holds TX until UIH P/F credits); PN response credits are added. `ClientSession` stores the peer MTU from the PN response and caps chunks. Tests: MTU 64 + 1 credit -> one 64-byte frame then wait; two DLCs independent; DISC + reopen same DLCI; zero-credit hold; client MTU cap |
| P0-2 log redaction | `backend::redact_log` masks MAC addresses and BlueZ `dev_XX_...` paths; every emitted event line (incl. `target_selected`, `hicar_error` in main.rs) goes through `emit()`/redaction; tests assert synthetic identifiers are masked and the upstream backend harness asserts no raw peer MAC in any event |
| P0-3 le_adv HCI | `HCI_CHANNEL_RAW` command packets now start with `HCI_COMMAND_PKT (0x01)`; socket filter `SOL_HCI/HCI_FILTER` limits events to Command Complete/Status; Command Status opcode parsed at buf[5..7] (after status+ncmd), Command Complete at buf[4..6] with status buf[6]; Command Status(status 0) keeps waiting for Command Complete; pure `command_packet`/`parse_event`/`wait_command` (generic fd) with no-hardware tests for layout, event parsing, status failure, timeout |
| P0-3 network_ready | emitted only after Offer validation (test-mode loopback check / `Offer::parse`) |
| P0-3 display_ready | consumer default video command is `gst-launch-1.0 -m ...` (no `-q`, which suppresses bus messages); stdout bus lines classified by `classify_gst_line` (`(state-changed)` pipeline0 new-state playing/paused — lower-case nicks as printed by GStreamer; error/eos; `Pipeline is PREROLLED` fallback); backend emits `display_ready` only when this epoch received video frames and the consumer reports playing; `consumer_display` reset per video session; visible picture still owner-verified |
| P0-4 session script | sweep force-kill re-verifies starttime+argv after the TERM grace period; hci0残留 after GPIO reset is a hard verification failure; factory TTY holder check restricted to bt.service (MainPID, descendants, cgroup) with zero foreign holders required; robust pid_matches skipping self; detached `watch` process started after `ready` restores factory BT if any session process dies later; script paths overridable via `HELLOCAR_*` for fake-process tests (`er6-prep/m3/tests/test-hellocar-session.py`, 8/8 scenarios) |
| P1-1 peer binding | `admit_peer()`: first accepted TCP channel binds the session peer (offered client IP or a DHCP address inside the hotspot /24); all later channels must come from that same address; second host rejected; binding resets in `stop_projection`; tests |
| P1-2 reconnect | `business_dial_outcome()` + `control_reconnect_allowed()` helpers; pending business dial cancelled when control slot disappears / projection active / duplicate business slot / selection lost; late control dial results rejected unless session empty; tests |
| P1-3 spawn-selftest | `probe_worker` validates ok/probe/worker name; `spawn_selftest` returns Err (exit 1) if any worker fails (verified under qemu without binfmt); test-mode `--test-preauth` lets the real main process spawn a real media-worker on a Control TCP accept (ARM qemu evidence: `media_worker_ready detail=worker`) |
| P1-4 recording | one Recorder per process (budgets persist across receiver reconnects); existing file sizes count toward the byte cap; pre-write remaining-budget check (a record that would exceed the cap is not written); unknown disk state stops recording (`disk_unknown`); install.sh migrates the exact legacy sample line `CONSUMER_ARGS="--record /data/hellocar/records"` to empty (custom explicit args kept); verified |
| P1-5 video recovery | consumer never answers a kind 6 fence with another keyframe request (fence sets keyframe_requested=true); keyframe requests sent at most once per recovery cycle (cleared on accepted IDR); `return_to_car` locks video + input forwarding (touch release sent, IDRs ignored, pipeline not restarted) until an explicit resume (kind 6 fence or Source active=true); Source inactive locks, active requests one keyframe; pipeline stdin is non-blocking with bounded pending buffer (Blocked -> restart + one keyframe request); `stop_video` resets consumer_display |
| P2 docs | README/package/task/progress/report synced for this round |

## 2026-12-20 第四版实车结果后的电脑端修复（3/4/5）

第四版 M3 实车在 `network_ready` 失败（`iw dev p2p-wlan0-0 info` 无 channel/frequency 行 → `hotspot frequency unavailable or not 5 GHz`）；恢复时首次自动校验因 tty 持有者时序 rc=2。本轮修复：

| 项 | 改动 |
|---|---|
| 恢复时序（脚本） | `restore_all`：`bt.service` active 后轮询等待工厂进程打开 `/dev/ttyS2`（默认 30 步 × 0.5 s = 15 s，`HELLOCAR_TTY_WAIT_STEPS` 可调），超时才判失败；成功日志加 `tty_wait_steps=N`；失败日志加 `tty_wait_steps=N`。假进程测试新增延迟开 tty 容忍与超时仍失败两场景（10/10 通过） |
| 错误回传（radio/backend/脚本） | `radio.rs` 新增 `prepare_failure()` 映射：`prepare()` 失败时发 `stage:<stage>:<reason>`（hotspot 频率缺失→`network_ready:hotspot_frequency_unavailable`，ssid/ipv4/client_ip/ap_password/interface/ssh 等各有 token，其余→`bluetooth_ready:adapter_or_bus_unavailable`），通过 IPC 回 `{"ok":false,"error":"stage:…"}` 并发送 stage ok:false 事件；`backend::Owner::start` 在 prepare 失败后也 `emit_stages()`；脚本 `START_FAILED` 优先取含 `"detail":"stage:` 的 hicar_error 行（根因而非 `private radio closed`）。单测 `prepare_failure_maps_hotspot_errors_to_network_stage` |
| 文档（5） | BT_MAC 取法更正（本车 `.ddb` 偏移 608 / BtDeviceDatabase 偏移 216 均不匹配 saic_addr.txt；以 `saic_addr.txt` 与 `Adapter.*.ddb` 文件名交叉核对为准）；`tar xzf` 实测需 fallback `gunzip -c | tar xf -`；runbook/TASK 同步 |

Artifacts: armv7 hellocar 1,273,092 B sha256 `ae203b3599129da8923a3b0774bb07ed9b3787474b17b7c20363f65460ffa864`；hicar-consumer 不变（669,268 B sha256 `824a7cfdbacbd3ea0cd1c383d8ac3c00d5b8843e270d1fef47a76db61ae6711b`）。测试：hellocar lib 75/75、session 脚本假进程 10/10、ARM spawn-selftest ok、上游 backend harness PASS。

## 2026-12-20 频率回退（shim 验证后的下一版包）

实车（车主同意下临时 iw shim）确认：P2P-GO 实际 `freq=5745`（wpa_supplicant 控制口），`iw dev p2p-wlan0-0 info` 无 channel 行。本轮在 `radio.rs hotspot()` 加入只读频率回退链（按序，仅当前值为空/不在 4900–5900 时尝试下一级）：
1. `iw dev <if> info` 的 `channel N (F MHz)`（原逻辑）；
2. `iwconfig <if>` 的 `Frequency:5.745 GHz`/`5745 MHz`；
3. `iw dev <if> link` 的 `freq: 5745`；
4. `wpa_supplicant` 控制口 `STATUS` 的 `freq=5745`（AF_UNIX SOCK_DGRAM，默认 `/keyinfo/misc/wifi/wpa_ctrl`，可用 `HELLOCAR_WPA_CTRL` 覆盖；跳过 `<…` 主动事件；并在 iw 无 ssid 时用 `ssid=` 兜底）；
5. 环境变量 `HELLOCAR_AP_FREQ`（MHz）或 `HELLOCAR_AP_CHANNEL`（5 GHz 信道表）；
6. 最后回退信道 149 = 5745 MHz（与作者公开脚本 ER6_AP_CHANNEL 默认 149 一致）。
取得频率后打印 `[radio] hotspot frequency <MHz> (source=<iw-info|iwconfig|iw-link|wpa-status|env-freq|env-channel|default-149>)`；失败仍报原错误（`prepare_failure` → `network_ready:hotspot_frequency_unavailable`）。单测新增 `hotspot_frequency_fallback_parsers`（各解析器 + 信道表）与 `wpa_ctrl_status_talks_dgram_protocol`（本地 UnixDatagram 模拟 STATUS 请求/主动事件/回复）。

Artifacts: armv7 hellocar 1,305,860 B sha256 `b8ea5272fe5c8a2e311ad7924dd1c1cad672fe6204590a67948587b8fac88ec0`；hicar-consumer 不变；tests hellocar lib 77/77、backend harness PASS、ARM spawn-selftest ok。

## 2026-12-20 v7：wpa_ctrl 命令修正为 IFNAME=<interface> STATUS

DSH v6 预检（issue #1 第 9 条评论）实测：本车 `/keyinfo/misc/wifi/wpa_ctrl` 对裸 `STATUS` 只返回接口列表（无 freq/ssid）；`IFNAME=p2p-wlan0-0 STATUS` 才返回 `freq=5745`。v6 的 `wpa_ctrl_status()` 发的是裸 `STATUS`，wpa-status 回退分支实际不生效。修复：

- `wpa_ctrl_status(ctrl_path, interface)` 发送 `IFNAME=<interface> STATUS`（interface 校验同 Config：非空、≤15、仅字母数字与 `_.-`，否则不碰 socket 直接返回 None）；`hotspot()` 传入 `&interface`。
- 单测 `wpa_ctrl_status_talks_dgram_protocol` 的 fake server 改为断言请求为 `IFNAME=p2p-wlan0-0 STATUS`，并断言非法接口名被拒绝。
- 测试：hellocar `--lib` 77/77；ARM spawn-selftest ok。新 hellocar 1,305,860 B sha256 `be34d5a43129af132d257e7f68e46e8330556342ed403fda01fbf9c02a42a8b0`。
- 为避免覆盖 DSH 正在使用的第六版包，公开仓改用新文件名 `hicar/er6-hellocar-m3-20261220.tar.gz`（v6 的 `...20261219.tar.gz` 保留不动）。

## 2026-12-20 v8：RFCOMM PN 收敛层修复 + 认证/RFCOMM 全链路诊断日志

v7 实车：BT JustWorks 临时配对成功；失败在 HiChain BIND（手机发 403 字节 passthrough 后 ~10 s 超时 `0x80000002`，车机只记录 `authentication_progress operation=1`，无后续）。电脑端对照 AOSP RFCOMM 源码发现并修复协议缺陷，同时补齐脱敏诊断：

- **PN 响应收敛层字节**（`hicar-rfcomm/src/rfcomm.rs` `ServerSession::handle_mcc`、`ClientSession::handle_mcc`）：请求 `cl=0xF0`（CBFC_I）必须回 `0xE0`（CBFC_R），请求 `cl=0` 回 `0`（TS 07.10 §5.5.3；AOSP `PORT_ParNegCnf` 仅见 `0xE0` 才启用 credit 流控）。v7 原样回显 `0xF0`，Android/HarmonyOS 因此退回 TS 07.10 基本模式：不认我们的 credit 帧、也不补充 TX credit；我们按 PN 给的 k（≤7）每帧 120 B 门控发送，累计约 840 B 后出站静默卡死（op1 / HiChain 回包可能因此被截断或发不出），且 rx 额度 <5 时补发的 credit UIH 会被对端当作无 credit 字节的帧解析而失步。
- 新增 `credit_mode`：PN 为 CBFC 时按 credit 门控收发并补 credit；TS 07.10 基本模式（cl=0）不门控、不发 credit 帧。
- **可观测性（不记录 payload/密钥/PIN/MAC）**：
  - `[rfcomm]`（`user_rfcomm.rs` + `ServerSession::take_trace()`）：每帧 `rx <kind> dlci= cr= pf= len= credit= accepted=`、PN 请求/响应字段（cl/mtu/k/credit_mode/tx_credits）、`queue`、`tx UIH ... tx_credits_left pending_left`、`tx credit`；conn_worker 错误也会打印（以前被 `let _ =` 吞掉）。
  - backend：`auth_rx_chunk`（每次 business 读取字节数）、`auth_envelope_rx`（仅数值摘要：oper_type/version_len/data_len/message/payload_keys 等）、`auth_step`（operation/message/native_code/native_ms/envelope_bytes/inner_bytes/replies/results/key_ready/reply_bytes）、`auth_worker_error`、`auth_stream_closed`（failed/authenticated/buffered/stream_failed）。
  - `auth_parse_stopped.reason` 细分：`auth_not_json_object`/`auth_invalid_json`/`auth_json_limit`/`auth_json_nesting`/`auth_invalid_utf8`/`auth_json_reset`/`auth_json_incomplete`；worker RPC 错误分为 `worker_timeout`/`worker_closed`/`worker_truncated`/`worker_oversize`/`worker_send`（`Rpc::call` 读取超时与 EOF 分开；`auth` 读超时 2s→5s）。
  - session-worker：失败时 stderr 打印 `session_worker_error`（仅静态错误文本，无包内容）；auth metadata 增加 `native_ms`/`envelope_bytes`/`inner_bytes`/`reply_bytes`。
- 判定：手机侧 `bt_rfcomm: Bad UIH - response` 是 AOSP `rfc_ts_frames.cc` 对 UIH C/R 位的容忍日志（仍返回 `RFC_EVENT_UIH` 处理；AOSP 自己作为 responder 也发 cr=0），不是丢帧原因；对应日志来自我们带 `variant.a=true` 的 MCC 响应帧。
- 测试：hicar-rfcomm 45/45（新增 TS710 回退、credit 补发/追踪不泄露 payload、PN 响应 cl=0xE0 断言）；hellocar lib 78/78；backend harness PASS；ARMv7 qemu `spawn-selftest` ok（3 worker）。

Artifacts: armv7 hellocar 1,334,532 B sha256 `195336d6385679125f3ece0beda63ad5b017ad54527211e6c91fd6a4612cd82f`；hicar-consumer 不变（669,268 B sha256 `824a7cfd…`）。包文件名 `hicar/er6-hellocar-m3-20261220b.tar.gz`。

## 2026-12-20 v9：接受 HiChain 认证后的 oper_type=4 通知信封（不再断开认证会话）

v8 实车（14:24 `hellocar.log`）：PN 修复生效（`rsp cl=0xe0 k=15`），HiChain 3 轮全部成功（message 1→2→3，`native_code=0`，`results=[2,3,0]`，`authenticated=true`；message 1 的 403 B 请求、车机 1061 B 回包靠 credit 补充分 10 帧发完，v7 逻辑会在约 840 B 卡死）。随后手机发来 63 B 的 `{"oper_type":4,"version_len":10}`（无 `data` 字段）通知信封；旧 `json::envelope` 只允许 1/3，报 `invalid auth sequence` → `auth_parse_stopped auth_envelope` → `auth_stream_closed failed=true`，后端按失败撤销认证并停止投影，Nearby 通道随后 `authentication_timeout`。

- `json::envelope`（`src/hicar/json.rs`）：在 identity 已见的前提下接受 `oper_type==4`；允许无 `data`/null/空串（可选 string data 仍须是 JSON 对象）；其余未知 oper_type 仍拒绝；identity 前仍拒绝。
- `session.rs` worker `auth`：op4 返回 ok（metadata `operation:4, notification:true, backend:hichain, results, key_ready`），不调用 native、不回 envelope、不重置 `business.native`/`resource`/认证状态。
- `backend.rs`：`authentication_progress` 允许 operation 4；`key_ready` 但 op4 不重新导入 key（无 key 字段）；`auth_step` 照常打印 operation 4/results/key_ready。
- `json::envelope_summary`：增加 `key_count/other_keys/data_present/synctime_present/trace_id_len`（仍无数值文本），便于确认 op4 字段结构。
- 测试：hellocar `--lib` 78/78（含 op4 接受/拒绝/摘要断言）；backend harness PASS；ARMv7 qemu `spawn-selftest` ok。

Artifacts: armv7 hellocar 1,338,628 B sha256 `b183a2bdf2d926311a1a47a7856da17c103512608e2da5628f431f9e2b091d1b`；hicar-consumer 不变（669,268 B sha256 `824a7cfd…`）。包文件名 `hicar/er6-hellocar-m3-20261220c.tar.gz`。

## 2026-12-20 v10：启动流程固化 Adapter1.Alias=HelloCar

v8/v9 实车验证中，bluetoothd 启动时适配器 Alias 为默认 `BlueZ 5.66`，DSH 在运行期手工 `busctl set-property … Adapter1 Alias s HelloCar` 后手机才看到 remote name HelloCar；重启后不会保留。本轮把该设置固化到启动流程：

- `src/hicar/radio.rs prepare()`：读取 `org.bluez.Adapter1 Alias`，若不为 `HelloCar` 则调用 `org.freedesktop.DBus.Properties.Set(org.bluez.Adapter1, Alias, variant "HelloCar")`，成功打印 `[radio] adapter Alias set to HelloCar`，失败打印 `[radio] adapter Alias set failed: …` 并继续（不阻塞启动）。
- `files/scripts/hellocar-session.sh`：在 `Powered` 检查之后、启动 hellocar 之前，如果 `Adapter1 Alias` 不是 `HelloCar`，用 `busctl --system set-property … Alias s HelloCar` 设置（best-effort，日志 `adapter alias set HelloCar (was …)` / `adapter alias set failed (continuing; radio will retry)`）；radio 侧仍会复查。
- 测试：hellocar `--lib` 78/78；backend harness PASS；ARMv7 qemu `spawn-selftest` ok（3 worker）；{{SECRET_m3tbaivb}}（10/10，含 foreign tty/残留进程/恢复校验）。

Artifacts: armv7 hellocar 1,338,628 B sha256 `3a305569c5904db3c67650dfafe3aefffd60502b147b30222a74433b1cd46e2c`；hicar-consumer 不变（669,268 B sha256 `824a7cfd…`）。包文件名 `hicar/er6-hellocar-m3-20261220d.tar.gz`。

## 2026-12-20 审查修复（问题 1/2；仅电脑端，未构建新包）

对 v8–v10 未复审改动的静态审查发现两项中等问题，本轮修复：

- **问题 1：频率回退不再覆盖已知读数**（`src/hicar/radio.rs`）：新增纯函数 `resolve_hotspot_freq(reading, env_freq, env_channel)`。按 iw info → iwconfig → iw link → wpa_supplicant STATUS 顺序取**第一个明确读数**并视为权威：读数不在 4900–5900 MHz 时直接失败（`hotspot frequency <MHz> from <source> is not 5 GHz` → `stage:network_ready:hotspot_not_5ghz`），不再被 env 或默认 149/5745 覆盖；只有没有任何来源报告频率时才使用 `HELLOCAR_AP_FREQ`/`HELLOCAR_AP_CHANNEL`（显式值无效或非 5 GHz 时报错 → `ap_frequency_override_invalid`，不再静默回退），最后才是 default-149。失败时 `[radio]` 日志保留具体数值与来源。本车行为不变（wpa-status 读数 5745）。
- **问题 2：worker 侧 auth 失败原因细分**（`src/hicar/session.rs`、`src/hicar/backend.rs`）：`failure_code` 增加静态信封/JSON 分类 `auth_sequence`、`auth_operation`、`auth_envelope_metadata`、`auth_envelope_not_object`、`auth_data_type`、`auth_body_not_object`、`auth_invalid_json`、`auth_json_limit`、`auth_before_identity`、`auth_native_response`、`auth_native_text`（两个通用 JSON 错误仅在 `op=="auth"` 时归类）；owner `safe_failure` 接受这些 token，`auth_worker_error.reason` / `auth_parse_stopped.reason` 不再一律 `auth_envelope`。
- 更正审查结论：`safe_failure` 里 `auth_not_json_object` 等原始字符串条目不是死代码——owner 侧 `step_channels` 会把 `json::Stream`/`json::parse` 的静态错误送入 `safe_failure` 并以 `auth_parse_stopped.reason` 输出；缺口只在 worker 侧信封错误被 `failure_code` 压成 `auth_envelope`。
- 测试：新增 `hotspot_frequency_never_replaces_a_reported_reading`；`failure_code`/`safe_failure` 单测扩展（含 worker token ↔ owner 映射一致性断言）。hellocar `--lib` 79/79、backend harness PASS（home-ai，stable 1.100.1；固定工具链 1.90.0 在该机未安装）。未做 ARM 交叉编译与 qemu，未构建新包。

## 2026-12-20 v11：适配 ER6 竖屏 960×1280 全屏与触控坐标（电脑侧，待实车验证）

v10 实车已完整投屏（`tcp_connected` → `session_established` → `hisight_connected` → `media_received`），但手机按 800×480 横屏编码，ER6 中控实际是 960×1280 竖屏（HDMI-A-1，见 LinuxPlay 实车记录），导致画面不全屏、触摸坐标错位（consumer 按全屏 0..959×0..1279 归一化，live 再乘 800×480）。

- `src/hicar/mod.rs`：统一常量 `SCREEN_WIDTH=960`、`SCREEN_HEIGHT=1280`。
- `src/hicar/hisight.rs`：`his_video_formats` 改为 `scr-w 960;scr-h 1280;width 960;height 1280`，让手机按竖屏 960×1280 渲染/编码（HiCar 支持竖屏，见 AutoKit 竖屏说明）。
- `src/hicar/dmsdp.rs`：display1 服务属性 `1009/1010` 由 800/480 改为 `SCREEN_WIDTH/SCREEN_HEIGHT`（服务发现/display_status 两处）。
- `src/hicar/live.rs`：media.sock Config 记录由 800×480 改为 `SCREEN_WIDTH×SCREEN_HEIGHT`；touch 归一化映射改为 `x*SCREEN_WIDTH / y*SCREEN_HEIGHT`（clamp 959/1279）；增加输入诊断：`[media] set-video media_port=… input_port=… input_connected=…`、首个触摸 `[media] first touch feedback …`、state 增 `input_port/input_dropped`。
- `src/hicar/media.rs`：UIBC touch 边界改为 960×1280。
- 测试参照同步：`tests/reference/hisight.py`、`hisight_input.py`、`control_wire.py`、`tools/test-hicar-rust-live.py`。
- 脚本（包内 `hellocar-session.sh`）：无 P2P-GO 接口时提示先打开车机热点；`wlan0` 连通外部 Wi-Fi/热点时打印 WARNING（不在脚本内断开，避免经 4445 操作时自杀；需操作者在连接前手动断开外部 Wi-Fi，并先打开车机热点）。
- 测试：hellocar `--lib` 79/79；backend harness PASS；dmsdp 182、hisight 145、live 差分 harness PASS；ARMv7 qemu `spawn-selftest` ok。

Artifacts: armv7 hellocar 1,342,724 B sha256 `13f3720fdfca946e3291b4181a1216ba883cc9dd43e8c5e017c6686cee8d469d`；hicar-consumer 不变（669,268 B sha256 `824a7cfd…`）。包文件名 `hicar/er6-hellocar-m3-20261220e.tar.gz`。

## 2026-12-20 v12–v14（仅包脚本；HelloCar 代码与二进制未变）

- v12：daily 默认改为启动前断开外部 Wi-Fi 一次；v13 修正为 `HELLOCAR_DAILY_DISCONNECT_WIFI=0` 默认从不断开（保住经 wlan0 的 4445 维护壳），`once` 只在启动前断一次、之后手动重连不再断；移除 2 s 重连循环；`HELLOCAR_BOOT_WAIT_SECS=0` 默认无限等待出厂 bt.service + P2P-GO 热点；保留 v11 二进制。
- v14：新增 `hellocar-audiokeep.sh`（每 ~0.3 s 以 `amixer -c 0` 保持 `Asp Primary-Route=3`、`Asp Primary-Mute` 按 AudioManager、`Asp Primary-VolumeDb` 按 Media 音量；由 session 在 consumer listening 后启动、stop/restore 停止），解决冷启动无声与原生音乐播放器抢路由/静音；见私有仓 `docs/V14-AUDIOKEEP-HANDOFF-20261220.md`。

## 2026-12-20 v15：手机开机自动回连 + 麦克风上行转发（电脑侧，待实车验证）

### 自动回连

- `src/hicar/backend.rs`：新增 `persist_last_peer(identity, address)`。每次接受 RFCOMM（control/business）连接并通过 peer 校验后，将已接受手机的蓝牙地址（大写、仅地址）原子写入 `identity.json` 同目录的 `last_peer`（临时文件 + rename，0600；内容未变时不重写），成功打印 `{"event":"last_peer_saved"}`，失败打印 `{"event":"last_peer_save_failed","error":…}`；不打印地址。`--peer` 模式同样刷新该文件；`--pair` 模式下首个被接受的手机即被记住。
- 包内 `hellocar-session.sh`：新增 `norm_mac()`；`do_start` 选择手机优先级为 `PHONE_MAC`（hellocar.env，非空且合法）→ `$BASE/state/last_peer`（第一行，转大写并校验 MAC）→ `--pair PAIR_SECS`。日志只写来源 `PEER=<peer:env>` / `<peer:stored>` / `<pair-window Ns>`，不输出 MAC；非法 `PHONE_MAC` 警告后继续按 stored/pair 选择，非法/空 `last_peer` 警告后回退配对窗口。`last_peer` 存在时 `hellocar` 以 `--peer` 启动，该手机可在任意时刻回连（无 120 s 配对窗口期限）。
- 实车注意：升级到 v15 后首次连接时 `state/last_peer` 尚不存在，需在 120 s 配对窗口内连接一次；后端接受后写入 `last_peer`，之后重启/冷启动即按 stored peer 等待回连。手机侧需开启蓝牙与 HiCar 自动连接。切换手机：删除 `/data/hellocar/state/last_peer` 或在 hellocar.env 设置 `PHONE_MAC`。`last_peer` 属车机私有（仅手机蓝牙地址，0600），不入库、不写入文档。

### 麦克风上行（ER6 实车采集 → kind 130）

- `er6-consumer/src/lib.rs`：新增 `KIND_MIC_PCM=130`、`microphone_record(generation, pcm, pts_us)`（`N=12+8+pcm`，payload=`u64 LE generation` + PCM16LE；拒绝 generation=0、空/奇数/超 16384 字节）、`parse_mic_ctl()`（解析 kind 7 JSON `generation/active/sample_rate/channels`）、`MicDsp`（4ch 48k s16le → 单声道 16k：默认 ch0 主麦，80 Hz 一阶高通，3 点平均降采样，20 ms 640 字节帧；帧级 AGC 目标 RMS 3500、增益 1..40、attack 0.08/release 0.35 与软限幅；`fixed_gain>0` 时固定增益上限 30000）。
- `er6-consumer/src/main.rs`：`MicCapture` 工作线程（临时代替主循环，停止时 kill+wait+join）：
  - 收到 kind 7 `active=true, 16000 Hz, 1 ch, generation>0` 且 generation 变化时启动/替换采集；`active=false` 仅当 generation 匹配当前采集时才停止；保留旧 generation 的 inactive 与新 generation 的 active 不会误停；同 generation 重复 active 不重启；不支持的格式忽略并记日志。
  - `discover_mic_cid()`：`HELLOCAR_MIC_CID` 覆盖；否则 `pactl list source-outputs`（5 s 超时）取第一个 `Mute: no` 块中的 `connection_id = "…"`；失败/为空回退 `VR:MIC-35`（与 LinuxPlay 实车规则一致）。
  - 启动 `parecord --device=$HELLOCAR_MIC_DEVICE(默认 alsa_input.multicapture) --format=s16le --rate=48000 --channels=4 --raw`，环境 `PULSE_SERVER`（默认 `unix:/run/pulse/native`）、`PULSE_PROP="connection_id=<cid> application.name=hellocar-mic"`；stdout 读入 `MicDsp`，每 640 字节通过 `send_fb` 发送一条 kind 130（`pts_us` = 采集开始后的单调微秒）；每块 20 ms。`HELLOCAR_MIC_CH`(0..3)、`HELLOCAR_MIC_GAIN`(0=AGC)、`HELLOCAR_MIC_DEVICE` 可由 hellocar.env 覆盖。
  - `parecord` 退出/失败（非停止状态）按 0.5→1→2→4→5 s 退避重试，保持同一 generation；有数据后重置退避；stderr 前 6 条非空行记入 consumer 日志（截 200 字符）。
  - 停止路径：kind 7 inactive（匹配 generation）、新 generation、`Source active=false`、`return_to_car`、socket EOF/协议错误、consumer 退出；停止时先 kill parecord 并 join 工作线程，旧 generation 不再发送。
  - 日志：`[consumer] mic ctl …`、`[consumer] mic capture start/stop generation=…`、`[consumer] mic capture started/ended generation=… pid=… cid=…`、`[consumer] stage mic=streaming generation=… blocks=… bytes=…`（首帧及每 500 块）。
- 包内 `hellocar-session.sh`：consumer 启动前把 hellocar.env 中非空的 `HELLOCAR_MIC_CID/CH/GAIN/DEVICE` 导出给 consumer。
- 已知边界：未改 HelloCar 的 live.rs/uplink.rs（kind 130 解析、6 块上限、AAC/RTP 已有）；手机侧回声消除/通话焦点由手机与 DMSDP 控制；实际通话/语音助手录音与回连需实车验证。

### 其它修正

- `do_status` 末尾显式 `return 0`（此前缺少 audio.log 等情况下 `status` 返回 1，影响脚本调用方/测试）。
- `hellocar.env.sample`：更新 `PHONE_MAC` 说明（空 → 使用 `state/last_peer` → 配对窗口），新增 `HELLOCAR_MIC_*` 注释与空值。
- 测试：
  - hellocar `--lib` 80/80（新增 `last_peer_is_persisted_private_and_updated_atomically`）；backend harness PASS；live harness PASS；dmsdp 182、hisight 145 PASS；ARM qemu `spawn-selftest` rc=0（3 worker）；ARM `hicar-consumer --help` 可启动。
  - hicar-consumer `--lib` 14/14（新增 kind 130 布局/边界、MicCtl JSON、4ch48k→640 字节帧 DSP 测试）。
  - 主机端 consumer 麦克风集成测试 `m3/tests/test-consumer-mic.py`（fake pactl/parecord）：PASS（kind 130 generation/640 字节 PCM、connection_id 发现、同 generation 不重启、停止/替换/重连、EOF 清理）。
  - session fake-process 测试 16/16（新增 stored peer 大写选择与日志不含 MAC、hellocar.env PHONE_MAC 覆盖 stored、非法 last_peer 回退配对窗口）。

Artifacts: armv7 hellocar 1,346,820 B sha256 `3acd6d6d0c228245aa28b6141aeb76a6541924e4338a12eed5073a2363f17c24`；hicar-consumer 741,840 B sha256 `7f063f4e42ad614fb29451aeb18f707c6b50330954d643b612eab691c8c3d45c`。包文件名 `hicar/er6-hellocar-m3-20261220i.tar.gz`。

## 2026-12-20 v15 Codex 独立审查修复（电脑侧；未实车验证）

对 v15 首包的 Codex 静态审查意见逐项核实并修复（详见私有仓 `docs/V15-RECONNECT-MIC-HANDOFF-20261220.md` 的 v15-r2 段落）：

- **last_peer 写入时机**：`backend.rs` 移除 `attach_radio` 中过早的 `persist_last_peer`；`Channel` 记录 `peer_address`，仅在 `receive_business` HiChain `key_ready`（非 op4）导入 key、`authenticated=true` 之后写入 `last_peer`。未认证 RFCOMM/control、认证失败、协议错误不创建/不覆盖已有文件；权限 0600、临时文件+rename、旧文件在临时路径失败时保持不动；日志不输出地址。新增 Rust 单测（0600/覆盖/临时路径失败不破坏旧文件）与 backend harness 集成测试（未认证不创建、认证失败保留旧文件、认证成功写入且日志无 MAC）。
- **自动回连边界**：`hellocar-session.sh` 新增 `forget-peer`（兼容别名 `unpair`）：清除 `state/last_peer`，下次 start 回到配对窗口（`PHONE_MAC` 仍优先）；文档明确 `--peer` 仅允许指定手机随时回连，手机需开启蓝牙/HiCar 自动连接且手机侧信任丢失无法由车机恢复，非法 `last_peer` 告警回落配对窗口，切换手机需 `forget-peer` 后重新配对。session fake 测试新增有效 stored peer、非法回退、`forget-peer` 后新配对/不误用旧地址。
- **麦克风采集健壮性**（`er6-consumer/src/{lib,main}.rs`）：
  - 每次尝试先用 `pactl list sources` 校验源存在且 `Sample Specification` 为 `s16le 4ch 48000Hz`；记录实际 source/format/rate/channels；缺失→`source_missing`、格式不符→`format_mismatch`、pactl 不可用→`pulse_unavailable`，不启动 `parecord`。
  - `PULSE_PROP` CID 解析：`HELLOCAR_MIC_CID`（`env`）→ 首个未静音 source-output 的 `connection_id`（`auto`）→ 固定回退 `VR:MIC-35`（`fallback`，LinuxPlay 实测值但非永久保证）；回退启动采集后重新执行一次 `pactl list source-outputs`，发现不同 CID 时记为 `post_start` 并重启一次（打破 source-output 只在流建立后才出现的循环依赖）；不输出完整 pactl 内容。
  - 仅首帧非零有效 PCM 才发送 kind 130 并报告 `stage mic=streaming`；全零输出→`no_valid_pcm`（raw bytes 跟踪，避免误报 streaming），无输出→`no_output`，中途停滞→`stalled`。
  - 失败分类（`spawn_failed`/`permission_denied`/`source_missing`/`parecord_failed`/`no_output`/`no_valid_pcm`/`stalled`/`format_mismatch` 等），指数退避 0.5→1→2→4→8 s，`HELLOCAR_MIC_MAX_RETRIES`（默认 5，即最多 6 次；`HELLOCAR_MIC_RETRY_MS` 等覆盖）；达上限记录 `stage mic=failed … attempts=N/N will_retry=false`，发送 `mic-status failed`（HelloCar `live.rs` 状态字段 + `backend.rs` 顶层 `mic_failed`/`mic_streaming` 事件），不再重试；成功流式后清除失败计数；inactive/EOF/停止立即取消重试；同 generation active 在 worker 已退出后可重启。
  - stderr 读取线程改为非阻塞 poll + `StderrGuard` 保存 `JoinHandle`，停止/EOF/异常退出 join；输出限 8 行、单行 160 字符；子进程退出但孙进程占用 stderr 时不再挂住 worker。
  - `mic-status`/`audio-status` kind 129 反馈；`live.rs` 暴露 `microphone_consumer_stage/reason/attempts`、`consumer_audio_stage/reason`，`stop_video` 清理麦克风状态；`src/lib.rs` 增加 `#![recursion_limit="256"]` 以编译扩充后的 `json!`。
- **aplay 管道状态**（`er6-consumer/src/main.rs`）：音频 stderr 单独管道分类（`device_busy`/`permission_denied`/`device_missing`/`open_error`）；`stage audio=error reason=…`、`audio-status` 反馈；管道存活 ≥250 ms 才报 `stage audio=opened`（不代表用户可闻）；退出/写失败后 0.5→1→2→4 s 退避重开，不按包立即重启；不杀原厂播放器。
- **audiokeep 会话化与安全边界**（`hellocar-session.sh` + `hellocar-audiokeep.sh`）：移除 `start` 阶段在 consumer listening 后立即启动 helper 的逻辑；由 `watch`（0.2 s tick、每 2 tick 检查日志）仅在 `session_established` 或 `hicar_audio_service ready` 且显示处于活动状态时启动 helper，`hisight_closed`/断开/`Source active=false`/`return_to_car` 停止，恢复时重启；helper 意外退出只告警、不循环重启、不影响主会话或原厂恢复；启动前快照原始 `Asp Primary-Route/Primary-Mute/Primary-VolumeDb`，TERM/INT/HUP/父进程退出时恢复；每次写入后 `cget` 复读校验并记录实际值；连续验证失败达 `HELLOCAR_AUDIO_FAIL_LIMIT` 报 `audio_keeper_failed reason=write_verify_failed` 退出 4；缺少控件/设备/工具分类报 `audio_keeper_failed` 退出 2/3；`HELLOCAR_AUDIO_ROUTE` 限制 0..3；Media 步数限制 0..32、音量值 clamp 0..312；AudioManager 不可用只等待不写 mixer；用户静音（normal/global）写入 mute=1，off 才 mute=0；不杀原生播放器。`hellocar.env.sample` 增加 `HELLOCAR_AUDIO_ROUTE/FAIL_LIMIT` 注释；会话脚本导出 `HELLOCAR_MIC_*`/`HELLOCAR_AUDIO_*`。
- **测试（home-ai，电脑端 fake/合成，无车机）**：hellocar `--lib` 81/81（含 `consumer_mic_and_audio_feedback_updates_status`）；hicar-consumer `--lib` 18/18（PulseAudio source/source-output 解析、aplay 分类、状态反馈布局）；backend harness PASS（含 last_peer 认证时序）；live harness PASS；dmsdp 182、hisight 145 PASS；`test-consumer-mic.py` 20/20（源校验/格式/启动失败/无输出/全零/权限/重试上限/恢复/inactive/EOF/CID env·auto·fallback·post_start/stderr 洪泛与孤儿/新 generation 等）；`test-consumer-audio.py` 3/3（opened、device_busy 退避、permission_denied）；`test-audiokeep.py` 8/8（复读校验、写入成功但未变、控件缺失、设备不可用、AudioManager 不可用、音量/静音变化、非法 route、父进程退出恢复）；session fake-process 19/19（新增 forget-peer/切换手机、audiokeep 延迟启动/断开·返回原车停止/恢复重启、helper 失败不阻塞恢复）；ARMv7 交叉编译 + qemu `spawn-selftest` rc=0（3 worker）、`hicar-consumer --help` 正常、qemu `consumer_tests2.py` 8/8；`sh -n` 通过。
- **Artifacts**：armv7 hellocar 1,355,012 B sha256 `6d5ee7c12c2eeac9e2e48d58e0504996a7ece71609bd78e5efdbef251579133d`；hicar-consumer 791,636 B sha256 `af58524d771a4b6e9c51088eea4411ba521e69adcba9346dca5166483c13748d`。新包 `hicar/er6-hellocar-m3-20261220j.tar.gz`，13,285,846 B，sha256 `892d20235d71cf0efa06e9c9edccd7d4b390f1e5e86174f6bde8bd93a07e6ace`；回滚包 `hicar/er6-hellocar-m3-20261220i.tar.gz`（13,254,208 B，sha256 `30e81e6acff9e3ee9a5e584c517e0f052569beeee668ee6e24bd5d61762dc0d7`）保留在公开仓。**未实车验证**；完成后交 Codex 独立复审。

## 2026-12-20 v15-r2：Codex 独立复审（对包 j）阻塞项修复（电脑侧；待再次独立复审；未实车验证）

Codex 对包 j（HelloCar `57a092d`/`c251047`）独立复审结论为“暂缓实车”，阻塞项：
- P1 `AudioCtl(on=false)` 调用 `p.restart()` 重启而非停止 aplay，持续占用 PCM，不释放原厂设备；
- P1 PCM 写失败（`audio_write_failed`）只记重启日志，不发 `audio-status error`；
- P1 `stage audio=opened` 仅是“进程存活 ≥250 ms”，不能证明 ALSA 设备打开/可写（codex 认为只能叫 process-alive）；
- 非阻塞：aplay stderr reader 线程 detached 无句柄/停止/join；自动 CID 选择只取第一个未静音 source-output（可能误选无关流）；pactl 错误统一为 pulse_unavailable；watch 依赖日志标记推断断开的边界（`_as` 行号未与 hisight_closed 比较）等。

本轮修复：
- **AudioCtl off/on**（`er6-consumer/src/main.rs`）：`on=false` 调用 `ProcSink::stop_audio_output()`：kill+wait aplay 子进程、清 stdin/pending、join 音频读取线程、置 `stage audio=stopped` 并发送 `audio-status stopped`；不再重启。`on=true` 在管道不存在时重启新管道。
- **PCM 写失败**：`audio_write_failed()` 立即置 `audio-status error reason=write_failed`/`stage audio=error reason=write_failed`，join 线程并退避重开，不再只报普通 exit。
- **aplay 打开证明**：默认音频命令改为 `aplay -v -D default -f S16_LE -r 44100 -c 2 -t raw -`（`-v` 产生 `Hardware Params`/`HW Params` verbose 行）；`lib.rs` 新增 `is_aplay_opened_line`；`ProcSink` 只有在该行出现后才报 `stage audio=opened source=aplay_params` 并发送 `audio-status opened`。仅存活 ≥250 ms 报 `stage audio=alive` + `audio-status alive`（`live.rs`/`feedback` 接受 `alive`；`audio_status_feedback` 允许 `alive`）。无 marker 的自定义 audio-cmd 不会误报 opened。
- **aplay 读取线程生命周期**：新增 `spawn_audio_pipe_reader`（非阻塞 poll+停止标志+JoinHandle），同时管理 stdout 和 stderr，`ProcSink.audio_threads` 在 restart/stop/kill/Drop 时设置 stop 并 join；日志限前 64 行、单行 300 字符；孙进程持有管道也不会留下残留线程。
- **CID 选择规则**：`find_source_output_cid` 只用未静音且 `application.name` 含 `natp`/`vr`（不区分大小写）或 `connection_id` 以 `VR:` 开头的 source-output；无关未静音流（如 music）被跳过；无匹配则回退 `VR:MIC-35`/`HELLOCAR_MIC_CID` 覆盖优先级不变。新增单测与 fake 集成场景。
- **pactl 错误分类**：`pulse_command` 捕获 stderr，`classify_pulse_error` 区分 `permission_denied`、`pulse_unavailable`（connection failure/refused/no such file/daemon）、`pactl_failed`；`check_pulse_source` 映射 `pactl_missing`/`pactl_timeout`/`permission_denied`/`pulse_unavailable`/`pactl_failed`（均在启动 parecord 前失败并上报 `mic-status failed`）。新增 fake 场景 permission/pulse_unavailable。
- **watch（audiokeep 断开）**：`_as` 除要求 `hicar_audio_service ready` 晚于 `stopped` 外，还要求晚于最近一次 `hisight_closed`（避免旧的 audio ready 记录使 helper 在断开后继续保留）；更新 t18 fake 场景在 hisight_closed 前加入 audio_service ready 行验证。
- **测试**（home-ai，fake/合成，非实车）：hellocar `--lib` 81/81；hicar-consumer `--lib` 18/18（更新 CID 过滤/pulse/aplay 单测）；backend harness PASS；live harness PASS；`test-consumer-mic.py` 23/23（新增不相关 source-output 跳过/仅不相关回退、pactl 权限与连接失败分类）；`test-consumer-audio.py` 5/5（aplay verbose marker→opened、存活无 marker→alive、AudioCtl off 释放子进程+stopped+on 重启、write_failed 反馈、busy 退避、permission）；`test-audiokeep.py` 8/8；`test-hellocar-session.py` 19/19（最终脚本重新全跑）；ARMv7 交叉编译 + qemu `spawn-selftest` rc=0（3 worker）、`hicar-consumer --help`、qemu `consumer_tests2.py` 8/8；`sh -n` 通过。
- **Artifacts**：armv7 hellocar 1,355,012 B sha256 `97cdda41dada71969b06bcff9113e7e20f890185e453170ab6226a2aeaedc70c`；hicar-consumer 803,880 B sha256 `0ce112213760b0022a750f3b8c40732be89d3c9d469a30849e76e3d7865615c8`；新包 `hicar/er6-hellocar-m3-20261220k.tar.gz` 13,290,128 B，sha256 `73a1c4936c5bbcf4e585358566e81afe408cc0a5c012812717c3b4e2e0e3715a`；回滚包 `i`（首包 v15，sha `30e81e6a…`）与 `j`（Codex 暂缓版，sha `892d2023…`）保留在公开仓。**未实车验证；待再次交 Codex 独立复审。**

## 2026-12-20 v15-r2l：Codex 再次复审（对包 k）问题修复（电脑侧；待再次独立复审/实车验证）

Codex 对包 k（HelloCar `865ff57` / 公开 `9e45209`）再次复审结论仍为“暂缓实车”，确认上一轮 3 个阻塞项代码已改到，但发现新问题：
- P1：aplay reader 线程直接调用阻塞 `send_fb()`，若反馈 socket 背压，`kill()` join 会死锁主媒体循环；
- P1：`pulse_command` 在 `try_wait` 期间不读 stdout/stderr，pactl 大输出填满管道会误判 timeout；
- P1：`is_aplay_opened_line` 只匹配 `Hardware Params`/`HW Params`，而常见 `aplay -v` 输出是 `Hardware PCM card ...` / `Its setup is:`，真实车机可能永远只报 alive；
- P2：`alive()` 检测子进程退出时未立即 stop/join reader，孙进程持管道时线程残留到下次重启；stdout/stderr 各自 64 行，合计可达 128 行与文档不一致；
- P2：CID 规则缺少真实车机 source-output 证据；last_peer 固定 tmp 无跨进程锁/rename 后 chmod 错误忽略未记录；watch 日志推断在缺失事件/轮转时边界未记录。

本轮修复：
- **audio reader 不死锁**：`handle_audio_line` 仅更新 `AudioWatch`，不再调用 `send_fb`/不阻塞反馈；`ProcSink::report_audio_status()` 在主媒体循环统一比较 stage/reason 并输出日志、发送 `audio-status` 反馈（`starting` 不输出；`opened`/`alive`/`error`/`stopped`/`exit` 变化才发）；reader 线程停止时先非阻塞 drain 已写入字节再退出（孙进程持管道遇 WouldBlock 立即退出）。`spawn_audio_pipe_reader` 新签名为 `(pipe, is_stderr, status, stop)`。
- **aplay opened 标记**：`is_aplay_opened_line` 增加 `Its setup is` / `Hardware PCM card`（保留 `Hardware Params`/`HW Params`）；fake GOOD 改为输出 `Playing raw data...`、`Hardware PCM card...`、`Its setup is:`；单测覆盖四种 marker。README 同步。
- **pulse_command 并发读取**：新增 `read_pipe_bounded`（stdout 512 KiB/stderr 64 KiB 截断但持续读到 EOF），两个线程并发 drain，`try_wait` 超时/退出后 kill+wait+join 线程，再分类 stderr；大输出不会误判 timeout。`test-consumer-mic.py` 新增 t24 large pactl 输出（约 240 KiB padding+合法 sources）在 <3.5 s 内正常 streaming。
- **reader 生命周期**：`alive()` 检测到子进程退出（`try_wait` Some）后立即清理 child/stdin/pending，并调用 `stop_audio_readers()` 设置 stop+join；`kill()`/restart/stop/off/drop 统一 join；`audio_write_failed` 保留已分类错误（如 `device_busy`，不覆盖为 write_failed）；`serve` 的 Audio 分支先 `alive()` 检测退出再写，避免对已退出 aplay 写导致误报 write_failed。
- **日志/doc**：README 明确每个流最多 64 行×300 字符（合计最多 128 行）；记录 last_peer 单 owner/固定 tmp、rename 后 chmod 不检查（temp 已 0600）边界；记录 watch 日志推断日志轮转/缺失事件边界与 stop/restore 兜底；记录 CID 规则依据 LinuxPlay 实测 natp VR `VR:MIC-35/36` 仍需车机确认字段。
- **测试（home-ai，fake/合成，非实车）**：hellocar `--lib` 81/81；hicar-consumer `--lib` 18/18；backend harness PASS；live harness PASS；`test-consumer-mic.py` 24/24（新增 large pactl）；`test-consumer-audio.py` 5/5（更新 realistic aplay -v 输出、opened/alive/AudioCtl off 释放/write_failed/busy/permission）；`test-audiokeep.py` 8/8；`test-hellocar-session.py` 19/19（脚本未再变，沿用最终脚本全量结果）；ARMv7 重编 consumer（hellocar 未变）+ qemu `spawn-selftest` rc=0、`hicar-consumer --help`、qemu `consumer_tests2.py` 8/8；`sh -n` 通过。
- **Artifacts**：hellocar 1,355,012 B sha256 `97cdda41dada71969b06bcff9113e7e20f890185e453170ab6226a2aeaedc70c`（未变）；hicar-consumer 817,464 B sha256 `1085279a51987d02005a798a6972358045571dea4a4934850d42b322cebd706b`；新包 `hicar/er6-hellocar-m3-20261220l.tar.gz` 13,294,718 B，sha256 `96a0bffc5e5b21a1b23f82a4ff01ae079c603335f0a25b91d479838494e44a4a`；回滚包 `i`（首包 v15）、`j`（暂缓）、`k`（暂缓）、v14 `h` 均保留。**未实车验证；待再次交 Codex 独立复审。**

## 2026-12-20 v15-r2m：Codex 第三次复审（对包 l）问题修复（电脑侧；未实车验证）

Codex 对包 l（HelloCar `026cb43` / 公开 `5c42843`）复审仍为“暂缓实车”，确认 reader 线程死锁消除、pactl 直接管道填满修复、opened marker 代码层面补齐、alive join 与日志边界已修；剩余 P1：`report_audio_status()`/主循环仍直接阻塞 `send_fb()`（write_all）遇反馈 socket 背压会卡住主媒体循环；P2：pactl reader join 无严格超时边界、`hardware pcm` 子串过宽（可能匹配 "unable to open hardware PCM"）、ER6 真实 aplay/pactl/CID transcript 仍缺（需实车）。

本轮修复：
- **非阻塞有界反馈队列**（`er6-consumer/src/main.rs`）：新增 `Feedback`（`VecDeque` 有界 256 条/256 KiB + `Condvar` + 独立 writer 线程）。`send_fb` 仅入队（队满丢最旧，实时语义），不再在主循环/触摸/键盘/麦克风/音频状态路径阻塞 socket；writer 线程用 `libc::send(MSG_DONTWAIT|MSG_NOSIGNAL)` 写并保存 partial offset，遇 WouldBlock 用 100 ms `POLLOUT` 等待，遇 stop/关闭或不可恢复错误退出；`Feedback::close()` 在 `serve()` 清理末尾 stop+notify+join（writer 循环每轮检查 stop，即使有 partial frame 也能 ≤100 ms 退出）。所有 `Arc<Mutex<UnixStream>>` 参数改为 `Arc<Feedback>`。
- **pactl reader 可取消**：`read_pipe_bounded(pipe, limit, stop)` 改为非阻塞 fd + 50 ms poll + stop；pulse_command 在 child 退出/超时 kill+wait 后置 stop，reader 以非阻塞方式 drain 已缓冲字节（WouldBlock/EOF 即退）再 join，孙进程持管道也不会无限等待；大输出仍持续丢弃读到 EOF。
- **opened marker 收紧**：`is_aplay_opened_line` 用 `Hardware PCM card` 代替宽泛 `hardware pcm`（保留 `Its setup is` / `Hardware Params` / `HW Params`）；单测新增 `Plug PCM: Hardware PCM card ...` 正例与 `unable to open hardware PCM` 反例；fake GOOD 输出 realistic `aplay -v` 行不变。
- **测试（home-ai，fake/合成，非实车，作者报告）**：hellocar `--lib` 81/81；hicar-consumer `--lib` 18/18；backend harness PASS；live harness PASS；`test-consumer-mic.py` 25/25（新增 t25：flood 采集 + 不读反馈使 socket/队列背压，仍能在 2 s 内响应 MicCtl inactive 并退出 worker；t24 large pactl 仍过）；`test-consumer-audio.py` 5/5；`test-audiokeep.py` 8/8；`test-hellocar-session.py` 19/19（脚本未变，沿用最终脚本全量结果）；ARMv7 consumer 重编（hellocar 未变）+ qemu `spawn-selftest` rc=0、`hicar-consumer --help`、qemu `consumer_tests2.py` 8/8；`sh -n` 通过。
- **Artifacts**：hellocar 1,355,012 B sha256 `97cdda41dada71969b06bcff9113e7e20f890185e453170ab6226a2aeaedc70c`（未变）；hicar-consumer 827,820 B sha256 `640683078c06ea88fa1bf79be159bfc3857fafe3ba48282d6e88c57a0e5d4259`；新包 `hicar/er6-hellocar-m3-20261220m.tar.gz` 13,294,964 B，sha256 `011f899789b66bbe27f35761cfcb5d29e6a294f0d61467525f01e6dfef36d556`；回滚包 `i`/`j`/`k`/`l`/v14 `h` 保留。**未实车验证；待 Codex 再次独立复审。**

## 2026-12-20 v15-r2n：Codex 第四次复审（对包 m）剩余 P2 修复（电脑侧；未实车验证）

Codex 对包 m（HelloCar `1965f0b` / 公开 `bb3ecac`）复审结论仍为“暂缓实车”，确认 **P1 主循环反馈阻塞已实质修复**（Feedback 队列 + 非阻塞 writer、partial write/队列上限/关闭路径正确）；剩余均为 P2：pactl reader 在孙进程持续输出时 stop 后仍可能无限 drain；`Feedback::close()` 立即 stop 可能丢关闭阶段最终反馈（mic/touch/display stopped）；aplay marker 仍保留宽泛 `hardware params`/`hw params` 子串；以及 ER6 真实现场证据/测试独立复现限制（后者属车机阶段/环境）。

本轮修复：
- **pactl reader 有界退出**：`read_pipe_bounded` 进入 stop 后记录 `stop_at`，最多继续 drain 200 ms（即使孙进程持续写入也按时退出）；`pulse_command` kill/wait 后 stop，join 有界 ≤~250 ms；大输出仍按 512 KiB/64 KiB 截断并丢弃到 stop。新增 `test-consumer-mic.py` t26：fake `pactl` 启动持续写 stdout 的孙进程后退出，consumer 在 <2.5 s 内得到 `source_missing` 且不挂起（测试清理孙进程）。
- **Feedback 优雅有界关闭**：`Feedback` 新增 `inflight` 标志；`close()` 先等待队列空且无 inflight 最多 `FB_CLOSE_GRACE_MS=300 ms`，再 stop/notify/join writer，保证正常情况下 mic stopped/touch released/display stopped 等最终反馈尽量发出，socket 背压时仍 ≤300 ms 结束不卡主循环。新增 t27：客户端 `shutdown(SHUT_WR)` 后半关闭，仍能收到 `mic-status stopped`、`touch` contacts=[]、`display-status stopped` 三类最终反馈。
- **aplay marker 收紧**：`is_aplay_opened_line` 仅接受 `its setup is:`（含冒号）、`hardware pcm card`、行首 `hardware params`、行首 `hw params`；新增反例 `unable to open hardware params`、`cannot open hw params`；单测覆盖。
- **测试（home-ai，fake/合成，非实车，作者报告）**：hellocar `--lib` 81/81；hicar-consumer `--lib` 18/18；backend harness PASS；live harness PASS；`test-consumer-mic.py` 27/27（新增 t26 pactl grandchild 持续输出有界 join、t27 关闭阶段最终反馈排空）；`test-consumer-audio.py` 5/5；`test-audiokeep.py` 8/8；`test-hellocar-session.py` 19/19（脚本未变，最终脚本全量结果）；ARMv7 consumer 重编（hellocar 未变）+ qemu `spawn-selftest` rc=0、`hicar-consumer --help`、qemu `consumer_tests2.py` 8/8；`sh -n` 通过。
- **Artifacts**：hellocar 1,355,012 B sha256 `97cdda41dada71969b06bcff9113e7e20f890185e453170ab6226a2aeaedc70c`（未变）；hicar-consumer 827,996 B sha256 `59bfee04312bc511179416a7760bd2817d974bc5b9a8f5d230f03615ecd19284`；新包 `hicar/er6-hellocar-m3-20261220n.tar.gz` 13,297,170 B，sha256 `66739045b24d44dfe94776145f3f81af22a107d06419f03095766f302a064ee6`；回滚包 i/j/k/l/m/h 保留。**未实车验证；Codex 复审在 Windows 环境无法独立运行 Cargo/Python/QEMU 测试，作者测试仍标注为作者报告。**

## 2026-12-20 v15-r2o：Codex 第五次复审（对包 n）剩余 P2 修复（电脑侧；未实车验证）

Codex 对包 n（HelloCar `5ab78bc` / 公开 `2a7649c`）复审确认 pactl reader 有界退出、Feedback 正常排空、marker 主要误报均已修复；结论仍为暂缓实车，代码侧剩余 P2：writer 出错 break 未清 inflight、`close()` 300 ms grace + 100 ms poll 实际可到 ~400 ms、`hardware pcm card` 仍任意子串可被 "unable to open hardware PCM card" 误报、touch/key 生产者线程未显式 join；其余为 ER6 现场证据与 Codex 环境不能运行测试。

本轮修复：
- `Feedback` 新增 `writer_dead`；writer 不可恢复错误退出时清 `inflight=false`、置 `writer_dead=true`；`close()` 看到 `writer_dead` 立即结束等待；writer `POLLOUT` 等待由 100 ms 降为 50 ms、`FB_CLOSE_GRACE_MS` 由 300 降为 250 ms（关闭上界 ≤~300 ms，含调度余量）。文档同步。
- `is_aplay_opened_line` 收紧 `hardware pcm card` 为行首 `hardware pcm card` 或 `Plug PCM:` 行内 `hardware pcm card`；保留 `its setup is:`、行首 `hardware params`/`hw params`；新增反例 `unable to open hardware PCM card`、`audio open error: unable to open hardware PCM card`。
- `spawn_touch`/`spawn_key` 返回 `JoinHandle<()>`；`serve()` 保存句柄，清理时在 `fb.close()` 前先 join（200 ms poll），确保关闭阶段生产者已退出、不再向关闭后队列入队。
- 测试（home-ai，fake/合成，非实车，作者报告）：hellocar `--lib` 81/81；hicar-consumer `--lib` 18/18；backend harness PASS；live harness PASS；`test-consumer-mic.py` 27/27（含 t26/t27）；`test-consumer-audio.py` 5/5；`test-audiokeep.py` 8/8；`test-hellocar-session.py` 19/19（脚本未变，最终脚本全量结果）；ARMv7 consumer 重编（hellocar 未变）+ qemu `spawn-selftest` rc=0、`hicar-consumer --help`、qemu `consumer_tests2.py` 8/8；`sh -n` 通过。
- **Artifacts**：hellocar 1,355,012 B sha256 `97cdda41dada71969b06bcff9113e7e20f890185e453170ab6226a2aeaedc70c`（未变）；hicar-consumer 832,112 B sha256 `2c2b33ee39e6717aeb00ecb494a88149a6e1c94206615d0279bc99b4c3ab63a1`；新包 `hicar/er6-hellocar-m3-20261220o.tar.gz` 13,299,441 B，sha256 `ed285023fa1ffacf514555f1159f126cefbda4553c08dd3c491db7942ca87fb4`；回滚包 i/j/k/l/m/n/h 保留。**未实车验证；Codex 复审环境无法独立运行 Cargo/Python/QEMU/Git Bash 测试，作者测试仍标注为作者报告；ER6 现场证据（实际 aplay -v/pactl source-output/音频听感/回连）需实车确认。**

## 2026-12-20 v15-r2p：Codex 对包 o 复审的剩余代码侧 P2 修复（电脑侧；未实车验证）

Codex 对包 o（HelloCar `c75f027` / 公开 `30b95d0`）复审：writer_dead/inflight、pactl reader 有界 join、反馈 close 上界、touch/key join 名义修复已确认；仍为暂缓实车，代码侧 P2：`its setup is:` 仍任意位置 contains（错误前缀行可误报）、`Plug PCM:` marker 非结构化；touch/key 顺序 join 使整个 session 清理在反馈 writer 上界之外再多约 400 ms；`read_exact` 异常短读可阻塞线程退出；P3 文档表述偏强。

本轮修复：
- `is_aplay_opened_line` 改为 `trim_start()` 后结构匹配：行首 `Its setup is:`、行首 `Hardware PCM card`、`Plug PCM:` 后 trim_start 仅允许以 `Hardware PCM card` 开头、行首 `Hardware Params`/`HW Params`；新增反例 `error: its setup is:`、`audio open error: its setup is:`、`Plug PCM: error: Hardware PCM card`、`Plug PCM: unable to open hardware PCM card` 等，正例覆盖缩进。
- `spawn_touch`/`spawn_key`：打开后设 fd 非阻塞，poll 超时 200→50 ms，单次 `read` 且仅接受恰好 16 字节事件（短读/WouldBlock 忽略，不再使用 `read_exact`）；`serve()` 清理时 touch/key 并行 join（key 在辅助线程 join，touch 在主线程 join），再 `fb.close()`。README 明确区分 feedback writer 关闭上界 ≤~300 ms 与 session 清理额外输入 join ~50–100 ms。
- 新增 `m3/tests/test-consumer-input.py`：FIFO 假 touch/key 设备持续写 8 字节短读事件，客户端半关闭后 session 必须在 <1 s 内结束且 consumer 保持存活（实测 0.02 s）。
- 测试（home-ai，fake/合成，非实车，作者报告）：hellocar `--lib` 81/81；hicar-consumer `--lib` 18/18；backend/live harness PASS；`test-consumer-input.py` PASS；`test-consumer-mic.py` 27/27；`test-consumer-audio.py` 5/5；`test-audiokeep.py` 8/8；`test-hellocar-session.py` 19/19（脚本未变，最终脚本全量）；ARMv7 consumer 重编（hellocar 未变）+ qemu `spawn-selftest` rc=0、`hicar-consumer --help`、qemu `consumer_tests2.py` 8/8；`sh -n` 通过。
- **Artifacts**：hellocar 1,355,012 B sha256 `97cdda41dada71969b06bcff9113e7e20f890185e453170ab6226a2aeaedc70c`（未变）；hicar-consumer 837,264 B sha256 `1bcee2b4d0ec8516a7d57eb0394651849454c07dafd78b635c9f4eadda406a4a`；新包 `hicar/er6-hellocar-m3-20261220p.tar.gz` 13,297,944 B，sha256 `e98485045d72a1d8381b28f1c6494e75b36df881a6c0604f548c718b9c82f8fc`；回滚包 i/j/k/l/m/n/o/h 保留。**未实车验证。**

## 2026-12-21 v15-r2q：自查审查（50 条）后的 P0 + P1 修复（电脑侧；未实车验证）

本轮不是 Codex 复审驱动的，而是 Claude 自查：四路并行只读审查 + 逐条实测核实（报告
`er6-prep/work/review-v15r2p-claude.md`，830 行）。共 50 条（2 个 P0、14 个 P1、15 个 P2、
19 个 P3），另有 14 条候选经实测推翻或降级（BusyBox ash 的 exec 优化、evdev 短读、
`mac_at` 越界、AGC 噪声门影响量级等）。只修 P0 + P1 + 与之直接相关的脚本项。

**P0（2 条，均已实测复现）**
- `redact_log` 的 `dev_at` 长度守卫是 `len<20`，但 k=5 时读 `s[20]`（`dev_` + 6 对 = 21 字节）
  → 以 20 字节 `dev_` 前缀结尾的日志行越界 panic；release 是 `panic = "abort"` → 整个接收端
  SIGABRT。真实 crate 代码上实测复现：`index out of bounds: the len is 20 but the index is 20`。
- 同一函数步进量是 20 而非 21 → 完整 BlueZ 路径脱敏后**末位 hex 原样留在日志里**
  （实测 `dev_AA_BB_CC_DD_EE_FF` → `dev_xx_xx_xx_xx_xx_xxF`），违反"设备唯一编号不入库"。
- 修复：引入 `MAC_LEN=17` / `DEV_LEN=21` 常量，守卫与步进都用精确长度；新增
  `redaction_never_panics_on_truncated_or_exact_length_identifiers`（长度 19..24 全覆盖 +
  断言无标识符字节残留）。MAC 那条原本就是字节精确的（17/17），未改。

**P1 接收端（4 条，会拆掉整个会话）**
- 第二条 control 连接：`begin_media()` 返回 `projection already active` 后错误分支调
  `stop_projection()` 拆掉正在工作的投屏，且 `next_epoch()` 已先执行使旧 channel 被跳过
  `dmsdp-close`。改为投影已活跃时拒绝新连接（`control_stream_rejected`），保旧。
- 非选定 RFCOMM 描述符：`attach_radio` 直接 `Err` → 冒泡出 `run()` → `exit(1)` → watcher
  恢复原厂蓝牙。改为释放描述符并记 `rfcomm_descriptor_rejected` 后返回 Ok。
- media worker 崩溃：`stats()` 的 `media_call(...)?` 冒泡终止 owner，且 owner 无重启 media
  worker 的能力。改为结束本次投影（`media_worker_lost`），不终止 owner。
- control 8 秒超时：`last_valid` 只在产生 events 时刷新，8 秒预算同时覆盖 DMSDP 协商阶段。
  改为协商前 30 秒、协商后 8 秒。**初判"8 秒会杀空闲会话"不成立**（harness 注释明确
  "Partial data must not refresh valid-message time"，decoder 会缓冲半包不报错），只修协商期。

**P1 consumer 麦克风（7 条，会叠加成"通话中自己断链 + 无限重启"）**
- 数字静音误判：`stalled` 同时看 `last_valid`（非零 PCM），主麦静音/切 modem 路径时
  2 秒后被杀。改为 `stalled` 只看字节流停顿；静音单独用 `HELLOCAR_MIC_SILENCE_MS`
  （默认 60 s，0=永不），报 `stage mic=ended reason=silence` 且**不计入重试**。
- 重试上限被绕过：`if end.blocks > 0 { failures = 0 }` 使任何"流出数据后"的失败
  `will_retry` 恒为 true，`HELLOCAR_MIC_MAX_RETRIES` 形同虚设。改为建立失败与流建立后中断
  分开计数（`after_stream=true`），上限对两者都生效。
- 同 generation 无限重启：`m.finished()` 让重发的同 generation MicCtl 重新拉起整个重试周期。
  改为 worker 放弃时置 `exhausted`，主循环对已放弃的 generation 忽略重发。
- 停止时冻结主循环：`pulse_command` 不感知 stop，`MicCapture::stop()` 同步 join 卡满 5 秒。
  加 `cancel: &AtomicBool` 参数，命中即 kill 子进程返回 `stopped`。
- CID 刷新误判 stalled：刷新在读循环内最长 5 秒且不读 stdout。刷新后重置 `last_data`。
- 视频写失败无节流重启：`SinkWrite::Failed/Blocked` 无条件 `p.restart()`，而 exited 路径是
  节流的；`sh -c` 找不到 gst-launch 时返回 127（spawn 成功、Err 分支不触发），每个 GOP 重启
  一次并写 4 条日志。两条路径统一按 `next_video_restart` 节流。
- `AudioWatch` 读-改-写竞态：`tick()` 先 clone stage 再重新取锁写 `alive`，可能覆盖读线程
  刚写的 `opened`（`restart_failures` 永不清零，退避卡在 4 秒）或 `error`（故障不上报）。
  改为单次持锁完成"判断 + 写 alive"。

**P1 aplay 释放（跨端）**
- consumer 的 `Source active=false` / `return_to_car` 分支只停 video 和 mic，不停 audio sink。
- 接收端 `session(false)` 推完 kind 4 之后又**无条件推 kind 5 = ON**，会立刻重启 aplay 抵消
  consumer 的释放。两边都改：consumer 在两个分支调 `stop_audio_output()`；接收端改为
  AudioCtl 跟随会话状态。回原车 UI 后 ALSA 设备不再被占（与此前"播放器抢 hicar 声音"相关）。

**P1 日志（`println!` panic + 无轮转）**
- 全部 `println!`/`eprintln!`（consumer 88 处、接收端 42 处）替换为不 panic 的
  `logln!`/`logerrln!` 宏（`writeln!` + 忽略错误）。实测 `println!` 在 ENOSPC 下 panic
  退出码 101；`/data` 写满会让投屏直接消失，接收端同样中招（`panic=abort`）。
- `hellocar-session.sh` 加日志轮转（`HELLOCAR_LOG_MAX_KB` 默认 4096，保留一代），start 时与
  watcher 循环里各转一次。

**脚本（与 P1 直接相关）**
- watcher 的 6 次全量 `grep -n` 每 0.4 秒一次；`bridge_stats` 每秒 ~1.9 KB，1.5 小时到 10 MB，
  按车机 eMMC 冷读估算 10 MB 时每 tick 扫描 0.75–2 秒，会拖慢同一循环里的崩溃检测。
  改为只扫尾部 `HELLOCAR_AUDIO_SCAN_LINES`（默认 20000 行），行号仍为绝对值。
- `pid_alive` 把僵尸（Z 状态）视为已退出：实测 `kill -0` 对僵尸仍成功，旧逻辑对每个进程白等
  2.5 秒 + 无效 SIGKILL + 1 秒，`restore_all` 停 5 个进程最多多花 ~17 秒。
- `sweep_procs` 的 `proc_is_our_cmd` 增加 audiokeep helper：`_audio_dead` 分支会 `rm` pid 文件，
  之后 `stop_pid audio` 直接 return、sweep 也不匹配 → 孤儿 helper 持续每 0.3 秒改 mixer。
- `BT_MAC` 解析补 `tr -d ' \r\n\t'`（与 `norm_mac` 一致）：CRLF 行尾的 env 会让 start 静默失败。
- audiokeep 的 mixer 读取取多值控件的第一个值（`: values=5,5`），否则 `mix_set_verify` 永远
  判失败。ER6 上三个 `Asp Primary-*` 是否多值**仍无实车 `amixer contents` 记录**。

**流程**
- 部署脚本（935 行）与主机测试（2544 行）首次纳入版本控制：私有交接仓 `deployment/`
  （`scripts/`、`tests/`、`install.sh`、README）。此前只存在于本地 prep 目录和已发布 tarball，
  `hellocar-session.sh` 含 GPIO/patchram/BlueZ/恢复原厂蓝牙逻辑却无版本控制与回滚点。

**测试（home-ai，fake/合成，非实车，作者报告）**
hellocar `--lib` 82/82（+1）；hicar-consumer `--lib` 18/18；backend/live/hisight/dmsdp/
identity-init harness PASS；`test-consumer-mic.py` 30/30（+3）；`test-consumer-audio.py` 6/6（+1）；
`test-consumer-input.py` PASS；`test-audiokeep.py` 8/8；`test-hellocar-session.py` 19/19（sudo）；
三个脚本 `busybox sh -n` 与 `dash -n` 均通过。
**新增的 4 个场景均已确认能抓到 bug**：把对应修复回退后它们全部失败（mic 3 个 + audio 1 个）。
**未验证**：ARMv7 交叉编译成功（hellocar 1,359,108 B、hicar-consumer 841,224 B），
但 qemu `spawn-selftest` 本轮**未能复现历史记录的 rc=0** —— worker 重新 exec 时丢失 qemu 包装
（"Syntax error: word unexpected"），本机 binfmt_misc 不可写无法注册 qemu-arm。
`consumer_tests2.py` 同样依赖 binfmt，本轮未跑。

**Artifacts**：hellocar 1,359,108 B sha256 `6d4ae0ce382d85a2ff1da6694e991dc48cdd0719a834adad06f253e3929f7d3b`；
hicar-consumer 841,224 B sha256 `773d3a6780b2aa768f45d9be821dba4fa3de3dbe5a28edf0ac77fc3d057ae811`；
新包 `hicar/er6-hellocar-m3-20261221q.tar.gz` 12.7 MB，sha256
`689cf71f80f4e7acc0456e00e58bbf9363d6f574b36cef198c88ec8992e1c86c`；回滚包 i–p 与 h 保留。
**未实车验证；P2/P3 共 34 条未修（详见报告）。**

## 2026-12-21 v15-r2r：报告剩余 P2/P3 修复（电脑侧；未实车验证）

r2q 修了 P0 + P1；本轮把报告里剩下的 P2/P3 也做掉。**仍未实车验证。**

**P2**
- evdev EOF 忙等：touch/key 读线程 `read()` 返回 0 时 `continue`，而 `poll` 持续报 POLLHUP →
  实测 0.5 秒 43.8 万次空转、吃满一个核。两条线程都改为 0 字节即 EOF 退出；新增测试
  断言退出后进程 CPU 低于单核 25%。
- 视频 stdout reader detached：跨重启无法 join，旧 pipeline 的 display-status 会覆盖新 pipeline
  的，且持有 `Arc<Feedback>` 越过 `fb.close()`。改为保存 stop 标志 + JoinHandle（与音频一致）、
  非阻塞 poll、每 pipeline 日志上限 256 条。
- 音频 reader 停止时的 drain 无上界（与 `read_pipe_bounded` 的 200 ms 不一致），孙进程持续写会
  让 `stop_audio_readers()` 的 join 永不返回。加 200 ms deadline。
- 音频部分写丢弃剩余字节可能破坏 s16le 立体声对齐（pipe 部分写不保证 4 的倍数）。改为按 4 字节
  对齐截断。
- `live.rs push()` 队列溢出后缺 `return`：`disconnect()` 清空队列后仍把记录推入，队列与字节计数
  不自洽，且 `media()` 会在已死的 socket 上标记 `established`。改为返回 false 并丢弃。
- radio 事件积压超过 8 条会丢弃携带 fd 的 `rfcomm` 事件（`OwnedFd` 关闭 → 手机连接尝试丢失且
  无痕迹）。改为：带 fd 的事件不被普通事件挤掉，只在全部排队事件都带 fd 时才报错。
- `persist_last_peer` 目录用 umask 默认（通常 0755）兜底创建，改为 0700。

**P3**
- `Feedback::send` 不检查 `stop`：close 之后入队无消费者的队列。改为 no-op（**这条是新写的
  单元测试抓出来的**）。
- `close()` 上界实测 310–320 ms，超出文档的 ~300 ms。改为从 grace 里预留 writer 的 poll 窗口。
- `hotspot_ipv4_ready` 是死代码且硬编码 192.168.49.1，而 `admit_peer` 按前三段判断"同一热点"。
  改为接线到 `hotspot()`、按实际地址校验，非 /24 时 `network_ready` 阶段失败
  （`hotspot_prefix_not_24`）——比删除更有价值，因为前提本身需要验证。
- **consumer crate 进 CI**：`tools/build.sh` 增加 `er6-consumer` 的 `cargo test/build --locked`
  （含 armv7 target），并提交 `er6-consumer/Cargo.lock`。此前 v15 的麦克风与 aplay 状态机
  从未在 CI 构建或测试。
- **`main.rs` 新增 9 个单元测试**（feedback 队列/aplay 帧对齐/视频重启节流/mic 配置/退避档位/
  视频日志上限）。此前 1981 行状态机逻辑零单测，这是状态机 bug 反复出现的根因。
- DSP 每帧两次堆分配（50 次/秒）改为原地处理；固定增益路径改用与 AGC 相同的软限幅
  （原为 30000 硬截断，会削顶产生谐波）。
- 录制器单路失败：原条件要求 video 和 audio **都**未打开才重试，video 成功而 audio 失败时
  audio 永不重试且不计入预算。改为各自独立重试。
- MicCtl 日志改为打印解析后的字段，不打印原始 JSON（上游协议若加凭据字段会泄漏）。
- 删除死参数 `stats(force)`（唯一调用点恒为 false，`stop_projection` 已 `take()` 掉 media，
  无法再取真实状态）与 `control_connect` 里冗余的时间戳（`Dial::ready()` 自带 `HANDSHAKE_TIMEOUT`，
  原先有两处超时来源）。
- `return_projection_feedback()` 补注释说明：接收端处理该消息，但 consumer 侧尚无触发路径。

**测试（home-ai，fake/合成，非实车，作者报告）**
hellocar `--lib` 82/82；hicar-consumer `--lib` 18/18 + **bin 9/9（新增）**；backend/live/hisight/
dmsdp/identity-init harness PASS；`test-consumer-mic.py` 30/30；`test-consumer-audio.py` 6/6；
`test-consumer-input.py` 2/2（含新增 EOF 忙等场景）；`test-audiokeep.py` 8/8；
`test-hellocar-session.py` 19/19。**新增的 EOF 忙等测试已确认回退修复后失败。**
**未验证**：ARMv7 交叉编译成功，但 qemu `spawn-selftest` 仍受本机 binfmt_misc 不可写限制，
`consumer_tests2.py` 未跑（与 r2q 相同）。

**Artifacts**：hellocar 1,363,204 B sha256 `28c5a8e74df32f0e53203fefe393d8d237a9275d63696fcba7e3c5e65208a276`；
hicar-consumer 838,676 B sha256 `4e1a601a256c83a4282f17f5d364ef5dd203a4fd58a60a8cc8d77a7979fbee37`；
新包 `hicar/er6-hellocar-m3-20261221r.tar.gz` 12.7 MB，sha256
`34ae21a209f72b4a58a17abcc95f578aaf8b36e700ace2add63e83998403e6b9`；回滚包 i–q 与 h 保留。
**未实车验证。**

## 2026-12-21 v15-r2s：自查复审 r2q + r2r（电脑侧；未实车验证）

复审对象是 r2q + r2r 的完整 diff（`d050378..f9975eb`，+987/−268，12 文件），目标是找
**修复本身引入的缺陷**。找到 7 处，其中 5 处是那两轮自己引入的。

**r2q/r2r 引入的（5 处）**
- `Radio::call`：积压满时，**不带 fd** 的事件直接返回 Err → 队列里所有带 fd 的事件连同
  `OwnedFd` 一起丢弃，正是 r2r 想避免的丢失。改为挤掉最旧的普通事件；抽出
  `enqueue_radio_event()` 并加单测（已确认回退后失败）。
- 麦克风：`silence` 结束后 worker 已退出但 `exhausted=false`，而 `mic` 仍持有 `Some(..)`
  → 重发同 generation 的 MicCtl 既不匹配"已放弃"也不匹配"generation 不同"，**采集卡死**。
  用探针实测（starts 1→1，"NOT RESTARTED"）。已修；`exhausted` 场景仍不重启，两者各有测试。
- `pid_alive` 用 `awk '{print $3}'` 解析 `/proc/<pid>/stat`，但 comm（第 2 字段）不转义、
  可含空格和括号 → 带空格时返回 `prog)`，僵尸检测从未生效。改为取最后一个 `)` 之后的内容。
- `spawn_video_pipe_reader` 用 `push(b as char)` 累积字节 → UTF-8 多字节变 mojibake
  （它替换掉的 `BufReader::lines()` 本来解码正确）。改为按完成行解码。
- r2r 的热点 /24 校验会拒绝 `ip -j address` 根本没描述该地址的情况（正是 owner IP 来自
  ifconfig 兜底时）——原本能启动的热点会被拒。改为只在**已知**非 /24 时失败，未知则记日志
  并沿用 /24 假设。

**原有、同根因（2 处）**
- `proc_starttime` 用 `awk '{print $22}'` 解析同一行 → 带空格 comm 时 starttime 读到 `1`，
  `pid_matches` 失败。在真实进程（comm=`my prog (x)`）上实测：旧 state=`prog`、starttime=`1`；
  新 state=`S`、starttime 为真实值。
- `audio_line` 同样的 `push(b as char)` mojibake。

**覆盖缺口**：r2r 的 `push()` 溢出路径与 radio 积压驱逐**都没有测试**。各补一个，均已确认
回退修复后失败。

**测试**：hellocar `--lib` 84/84（+2）；consumer `--lib` 18/18 + bin 9/9；backend/live/hisight/
dmsdp/identity-init harness PASS；`test-consumer-mic.py` 32/32（+2）；`test-consumer-audio.py`
6/6；`test-consumer-input.py` 2/2；`test-audiokeep.py` 8/8；`test-hellocar-session.py` 19/19
（stat 解析改动后重跑）。**未验证**：qemu `spawn-selftest` 仍受本机 binfmt_misc 不可写限制，
`consumer_tests2.py` 未跑。

**Artifacts**：hellocar 1,363,204 B sha256 `ca8f92f51b71d99ed7be1ab6a3eb9781a33e4adac979b5a62b35a0c7c8aa30af`；
hicar-consumer 838,540 B sha256 `d2561a73e081425c79be6f9e1dc35cf3b3e21b098d2e303b71cae757388bcf25`；
新包 `hicar/er6-hellocar-m3-20261221s.tar.gz` 12.7 MB，sha256
`e6340abbdb89502872303234f645e25f480fd60c0588479e568e215216951da3`；回滚包 i–r 与 h 保留。
**未实车验证。**

## 2026-12-21 v15-r2t：Codex 对包 s 独立复审的 P1/P2 修复（电脑侧；未实车验证）

Codex 独立复审了包 s（它在 home-ai 上实际编译并运行测试，含变异测试），结论
"需要再修"：未发现新的 P0，10 条 P1、10 条 P2。全部已处理。

**P1（10 条）**
1. **音频背压无界增长**（r2r 引入）：管道阻塞时保留全部积压——按 4 字节对齐截断在已对齐
   时什么都没丢，实测 1000 块后 3,470,984 B 积压，恢复后还会播放过期音频。改为只保留补齐
   aplay 当前帧所需的后缀。原"测试"复制了被测公式，现用真实子进程持管道，回退后复现同一数字。
2. **返回原车后迟到 PCM 重启 aplay**（r2q 引入）：`stop_audio_output()` 把 `next_restart`
   设为 now 而 `audio_on` 仍为 true。修时暴露第二个 bug：`return_to_car` 不设
   `source_active`，导致后续 resume 跳过恢复分支、音频永久关闭。
3. **deferred 旧记录覆盖新状态**（r2s 引入）：`session()` 假设 deferred 永远更新。
4. **麦克风恢复的 5 个子问题**（r2s 引入）：序号/时钟未从工作 uplink 取；未校验
   报告的 generation（迟到重复反馈会重建健康 encoder）；generation 先于 encoder 递增；
   恢复预算不重置；达上限只写日志而 uplink 继续跑。
5. **长期静音后采集不恢复**（r2s 引入）：生产接收端没有周期重发 MicCtl，测试却手动重发。
   改为静音只报告一次、采集继续；源死仍由字节流 stall 检测。
6. **视频回滚丢麦克风状态**（r2s 引入）；7. **`Feedback::close()` 丢唤醒**
   （r2q 引入）；8. **运行中轮转日志后写入者继续写 `.1`**（r2q 引入，watcher 改原地截断，
   BusyBox ash 实测）；9. **状态每轮从零推断会遗忘长期会话**（r2q 引入，改为增量 +
   检测日志缩小）；10. **release 重试可能删掉已重建的槽**（r2s 引入）。

**P2（10 条）**：单一 FIFO radio 队列（保序 + fd 优先）；AudioWatch 两条竞态；
热点前缀故障被二次改报为蓝牙异常；耗尽判断的并发窗口；CID 刷新误触发首次超时；
关闭中的 channel 挡住重连；视频 stderr 错误未达 owner；`audio_last_line` 末行无换行时
少算一行（实测）；进程识别匹配 argv 任意位置（r2s 引入，改为只认程序位置，
`vi`/`tail`/`grep` 不再误匹配）；audiokeep 多值控件只存第一个通道 + `cset_rc` 被覆盖。

**未复现的一项**：P1-7 是时序竞态，Codex 用调度插桩触发；我用同样方法两次都未触发，
该修复基于代码推理而非实测。

**测试**：hellocar `--lib` 90/90；consumer `--lib` 18/18 + bin 10/10；backend/live/hisight/
dmsdp/identity-init harness PASS；radio contracts-only 18/18；`test-consumer-mic.py` 32/32；
`test-consumer-audio.py` 6/6；`test-consumer-input.py` 2/2；`test-audiokeep.py` 8/8；
`test-hellocar-session.py` 20/20。
**未验证**：qemu `spawn-selftest` / `consumer_tests2.py` 仍受本机 binfmt_misc 不可写限制。

**Artifacts**：hellocar 1,367,300 B sha256 `846dd3ea10f1a26212521d89d8039416940bc0b5f9aa456f6e591651ee757556`；
hicar-consumer 844,320 B sha256 `34f7315a0a3a2b05dc9f2626adfbc3ed272ddbcbf92f5aae1de015f43b851e3d`；
新包 `hicar/er6-hellocar-m3-20261221t.tar.gz` 13,318,555 B，sha256
`5a6be28f4ba5e0781f2078cd34e28e576425ef4e61f7ac7821ed9bb0e8d66ad9`；回滚包 i–s 与 h 保留。
**未实车验证。**

## 2026-12-21 v16：投屏成功后暂停 HiCar 发现广播，断开 10 秒后恢复（电脑侧；未实车验证）

**需求**：车主有多部华为手机，上车只用 Mate 30 Pro。投屏成功后 HelloCar 仍持续发 BLE
发现广播，其他手机反复弹 HiCar 连接窗口。要在车机端解决，不要求其他手机关蓝牙。

**实现**

radio worker（`src/hicar/radio.rs`）
- 新增 `advertising-pause` / `advertising-resume` op，只作用于实际启动广播的那条路径：
  BlueZ 走 `UnregisterAdvertisement`/`RegisterAdvertisement`，raw HCI 走
  `le_adv::stop_advertising`/`start_advertising`。记录 `adv_method`，恢复时不会重复注册
  或留下孤儿 raw-HCI 广播。
- 不动适配器电源、BlueZ、P2P-GO 热点、用户态 RFCOMM/SDP 监听、已认证会话。
- `Release` 回调区分四种情况：主动暂停、正常注销、BlueZ 意外释放、整个服务退出。
  前两种是 no-op（此前一律 `self.stopped=true`，会在投屏中途停掉 worker）；意外释放
  改为上报 `advertising_released_unexpectedly`。
- 启动广播后发 `advertising_started`（含 method）。

owner（`src/hicar/backend.rs`）
- 暂停条件 = 认证成功 + `session_established`（DMSDP 已协商）+ 本 epoch 首个有效视频帧
  （`media_received`）。`rfcomm_connected`/`target_selected`/`projection_active` 刻意不算
  （仍在协商阶段）；`display_ready` 不作强制条件（v11/v13 实车出画面但该事件不稳定）。
  判定抽成纯函数 `projection_ready_to_pause()`。
- 恢复：仅 `stop_projection()`（真实投影结束、发 `hisight_closed`）启动**一个**单调时钟
  计时器，默认 10 秒。非阻塞（主循环轮询，不 sleep）；重复断开不重置；旧 epoch 的计时器
  不会在新会话中恢复；窗口内重连成功则取消。源暂停、回原车 UI、视频 fence、解码器重启、
  短暂网络抖动都不会启动它。
- 失败处理：暂停失败只报 `advertising_pause_failed`，不影响投屏；恢复失败按 2×/4×/8×
  退避（上限 600 s）重试，3 次后 `advertising_resume_abandoned`。`shutdown` 先取消计时器，
  退出/原厂恢复时绝不重新开广播。

配置（`hellocar.env.sample` + `hellocar-session.sh` 导出）
- `HELLOCAR_PAUSE_ADV_ON_PROJECTION`（默认 1；`0` 恢复旧的始终广播行为，便于回归排查）
- `HELLOCAR_ADV_RESUME_DELAY_SECS`（默认 10）
- 旧 env 缺这两项时用默认值，不覆盖已有配置。

**测试**（home-ai，fake/合成，非实车）
- 单元 4 项：`projection_ready_to_pause` 的边界（未认证/只有 session/只有视频帧/两者都有）、
  退避有界、`env_flag` 只认显式 off 值、`env_u64` 回退。hellocar `--lib` 94/94。
- backend harness 新增 5 场景：认证不暂停→投屏后暂停且无计时器；暂停失败不影响会话；
  投影结束只产生一个 10 秒计时器；开关关闭保持旧行为；恢复失败有界重试后放弃且不杀进程。
- 现有回归全绿：backend/live/hisight/dmsdp/identity-init harness、radio contracts-only
  18/18、consumer lib 18/18 + bin 10/10、mic 32/32、audio 6/6、input 2/2、audiokeep 8/8。

**未覆盖**：需求列出的 20 个场景中，"连续连接断开 50 次无泄漏"、"手机锁屏不误恢复"、
"Wi-Fi 接管导致 ACL 断开不误恢复"等依赖真实时序，未单独建场景——它们由
`stop_projection()` 只在 media 真被拆掉时才发 `hisight_closed` 这一条路径保证，
而非由独立测试保证。

**Artifacts**：hellocar 1,383,684 B sha256 `1d33f09032e6006fbe5c7feb9957633391efcad83f4f46e3896f1bbf4c025bb8`；
hicar-consumer 844,320 B sha256 `34f7315a0a3a2b05dc9f2626adfbc3ed272ddbcbf92f5aae1de015f43b851e3d`（未变）；
新包 `hicar/er6-hellocar-m3-20261221v16.tar.gz` 13,327,356 B，sha256
`3864b37d3f6831bc118f9a170e0dda95d037098905a58e43637cf553fa5e49ee`；回滚包 i–t 与 h 保留。
**未实车验证；待 Codex 独立审查。**

## 2026-12-22 修复 issue #2：v16 发现广播暂停/恢复逻辑（仅电脑侧；未上车）

**背景**：v16 上车前复审（私仓 issue #2，结论暂缓 v16 上车）发现：投屏结束 10 秒恢复后立刻再次停播
（P0-1）；重连失败吞掉恢复计时器、成功重连不取消旧计时（P0-2）；停播失败每个主循环都重试
（x86_64 首秒 117 次）且同步 IPC 最长 2 s；BlueZ 注销失败后已置暂停、下次调用假成功（P1-2）；
Release 状态 owner/worker 不同步、空闲意外释放无恢复（P1-3）；raw-HCI 三命令 2 s/命令超过
owner 2 s IPC 等待、迟到成功被丢弃（P1-4）；退出取消耗时器后 `stop_projection()` 又输出
`scheduled`（P1-5）。按工单要求先在隔离环境（WSL + 3da880d）复现（P0-1 10.01 s 恢复、10.02 s
再次 pause、11.8 s 仍暂停；P0-2 第 8 s 失败重连后 11.8 s resume 计数 0；P1-1 1 s 内 117 次
pause；P1-5 cancelled 后又 scheduled；P1-3 空闲 Release 后 3 s 无恢复），再修复。

**backend.rs（owner）**
- P0-1：新增 live 投屏状态 `session_live`/`media_live`（`receive_control` 协商成功 / `stats`
  本 epoch 首帧时置位；`stop_projection()`、`next_epoch()`、`begin_media()` 清除）；暂停资格
  改用 `projection_active(authenticated, session_live, media_live)`，不再读 `stage_bits`
  日志标记；`stop_projection()` 记录 `projection_ended = media.is_some()`，只有 media 真被拆除
  才 arm 恢复计时器（临时状态/空闲调用都不会）。
- P0-2：去掉 `adv_resume_epoch` 校验（失败重连开新 epoch 不再使计时器失效）；只有新投屏达标
  进入 `maybe_pause_advertising()` 才 `adv_resume_at.take()` 取消旧计时（事件
  `advertising_resume_cancelled` reason=`new_projection`）；已暂停时新投屏直接接管（不发第二次
  pause）；新投屏结束再 arm 新计时器（重置重试预算）。
- P1-1：`ADV_PAUSE_MAX_ATTEMPTS=3`、`adv_pause_backoff_secs`（1 s、2 s；上限 16 s）；失败计
  `advertising_pause_failed {failures}`，用尽后 `advertising_pause_abandoned` 且本投屏不再重试，
  会话/投屏不受影响；`adv_pause_retry_at` 等退避。
- P1-2/P1-3/P1-4（owner 侧）：`advertising_pause_confirmed`（迟到 Release/迟到成功，幂等；空闲时
  自动 schedule 恢复）、`advertising_released`（空闲→安排恢复；投屏中→视为已暂停，结束后恢复）、
  带 `id` 的迟到成功回复（`advertising_paused`/`advertising_resumed`, `late:true`；迟到成功会
  取消已排程重试，迟到失败忽略避免重复计数）。`schedule_advertising_resume` 不再受
  `HELLOCAR_PAUSE_ADV_ON_PROJECTION` 限制（开关关闭时 BlueZ 意外释放仍恢复）。续播失败统一走
  `resume_attempt_failed`（3 次、2×/4× 退避、上限 600 s）。
- P1-5：`shutdown` 先置 `adv_shutdown` 再取消耗时器并清 pause 重试；之后 schedule/pause/resume/
  事件处理都短路，不再输出误导性的 `scheduled`。
- 测试支持：`--test-media-fd` 可重复（其余进 `extra_media_fds`，`Owner.mock_media` 改为
  `VecDeque`，`begin_media()` FIFO 消费；旧单 fd 行为不变），支持多会话/重连场景。
  `safe_failure` 增加 `advertising_*`/`radio_timeout`/`radio_rejected`/`radio_closed` token。

**radio.rs（worker）**
- 新增纯状态机 `AdvMachine`（`AdvPhase`: Off/On/Pausing/PauseUnknown/Paused/Resuming/
  ResumeUnknown；`AdvAction`/`AdvOutcome`/`ReleaseEffect`），`State.adv` 统一承载；`Release`
  回调只经 `adv.on_release()` 分类：Pausing/PauseUnknown→PauseConfirmed；
  On/Resuming/ResumeUnknown→Unexpected；Off/Paused→Duplicate；closing 忽略。P1-2：报成功只在确认
  之后（Paused/On），拒绝回滚 On/Off，超时进 PauseUnknown/ResumeUnknown（`status` 暴露
  `advertising_state`）；`advertising_paused` 字段按 `phase==Paused`。
- BlueZ 5.66 `src/advertising.c` 核对：自己发起的 UnregisterAdvertisement 不会触发 Release
  （只有 client_destroy/client_timeout 才发），因此 PauseUnknown 的确认主要靠重试时
  UnregisterAdvertisement 返回 `DoesNotExist`（→Absent=已注销）；RegisterAdvertisement 返回
  `AlreadyExists`（→Present=已注册）对账 ResumeUnknown 重试。`Bus::call` 保留 error name
  （`dbus_message_get_error_name`，错误文案 `D-Bus error <name>`）。
- P1-3：意外 Release → phase Off 并上报 `advertising_released_unexpectedly {method}`；再次 resume
  走 Register/start。
- P1-4：BlueZ advertising 调用等 800 ms（`ADV_DBUS_TIMEOUT`）；raw-HCI 每命令 500 ms、整段
  （含 Unknown 重试前的 reconcile disable，0x0C 视为已关闭）总预算 1500 ms——最坏 worker 回复
  < owner 2 s IPC 等待。On 时重复 resume 直接成功（不发命令）；Unknown 重试按上面规则对账。
- cleanup 用 `adv.shutdown()` 决定是否还需 Unregister/disable。

**le_adv.rs**
- `wait_command` 改走 `wait_command_within`，新增类型化 `HciFailure::{Status{opcode,status},
  Timeout{opcode},Local}`（保留原错误文案与既有测试）；`send_cmd_until` 按 deadline 计剩余
  时间；拆出 `start_sequence`/`stop_sequence` 便于 socketpair 模拟控制器；
  `ADV_COMMAND_TIMEOUT=500 ms`、`ADV_START_BUDGET=1500 ms` 取代 2 s/命令；`is_disallowed()` 识别 0x0C。

**测试（电脑侧，fake/模拟；未实车）**
- 单元：hellocar `--lib` x86_64 **107/107**（原 94 + le_adv 3 + radio `adv_tests` 9 + backend 1）：
  AdvMachine 拒绝/超时/调用中 Release/超时后迟到 Release/意外释放/Resuming 中 Release/
  AlreadyExists/DoesNotExist/raw-HCI 各相位/重复 resume 不再注册/shutdown/分类；le_adv 命令顺序、
  0x0C、命令超时与总预算上限、stop 0x0C；backend live 资格与 pause 退避。
- `tools/test-hicar-rust-backend.py`（扩展，删除恒真等待）：真实 10 s 计时 + 恢复后观察 ≥13 s
  （x86_64 实测 `advertising_resume_scheduled`→resume 请求 10.0085 s、事件 10.0148 s；ARM QEMU
  落在 9.7–11.5 s 断言内；恢复后 3 s 保持广播、每轮 pause/resume 各 1 次，观察至断开后 ≥13 s）；开关关闭；停播失败 3 次（1 s/2 s 间隔，首 0.9 s
  仅 1 次）后 abandoned、会话保持；失败后重试成功；第 8 s 两次失败重连保留原截止时间、约 10 s
  恢复；第 3 s 成功重投取消旧计时、第 6 s 再断 → ~16 s 恢复；第 8 s 成功重投同样取消旧计时、越过原截止
  时间仍保持暂停，新投屏结束后重新计 10 s；回原车/锁屏(停帧)/临时断流/ACL
  断开不误恢复、真结束才计时；意外释放（空闲 1 s 后恢复；投屏中等到结束）；IPC 超时后迟到成功
  （late=true，取消重试，resume 请求仍 1 次）；退出取消耗时器且不再 scheduled；恢复失败 3 次
  abandoned；**连续 50 轮**（pause/resume/scheduled 各 50，无 failed/abandoned，fd 不增、RSS 增幅
  < 8 MiB）；阻塞暂停 1.2 s 对心跳影响实测（x86_64 暂停调用 1.207 s→最大心跳间隔 1.424 s；ARM 1.203 s→1.415 s，会话不丢）。
  x86_64 源码编译与 ARMv7 包内二进制 QEMU 均 PASS。
- 新增 `tools/test-hicar-rust-advertising.py`（真实 radio-worker + 私有 dbus-daemon 模拟 BlueZ，
  需 dbus-next）：确认暂停/恢复、重复 pause/resume 不重复 D-Bus、注销拒绝回滚 On、注销超时
  →pause_unknown→DoesNotExist 对账、超时+迟到 Release 确认（不再发注销）、BlueZ 意外 Release
  →off 且 pause 无 I/O、注册拒绝回滚 Off、注册超时→resume_unknown→AlreadyExists 对账、
  Resuming 中 Release 作废、close 全注销。x86_64 debug+release PASS（register 12 / unregister 10）。
  ARM QEMU：qemu-user 8.2.2 下 `start_listeners` 的 AF_BLUETOOTH L2CAP PSM3 bind 失败
  （`stage:services_ready:rfcomm_listen_failed`），未进入广播阶段，**跳过**（环境限制，非代码差异）。
- 回归：radio contracts 18/18（x86_64 + ARM）、differential 1700（x86_64 + ARM）、identity-init、
  dmsdp 182+15、hisight 145+10、live、hicar-consumer 18+10 全过。ARMv7 `cargo test --lib`：
  105 passed / 2 failed——失败的两项 `hicar::live::unix::consumer_giving_up_*` 与
  `microphone_recovery_backoff_*` 在未改动的 3da880d 上同样失败（92 passed / 2 failed），属既有
  qemu-user 环境问题；新增 13 项在 ARM 下全过。

**候选产物**：armv7 `hellocar` 1,395,972 B sha256 `e5332d33b06cd4d5739003fc86ce86370c57e81e53441510df8ece48486319dd`；
x86_64 release `hellocar` 1,621,832 B sha256 `acdac5f88f66729f1a7123f9571ee647037670bee80eae3c05980703a1e02764`；
`hicar-consumer` 不变（844,320 B sha256 `34f7315a0a3a2b05dc9f2626adfbc3ed272ddbcbf92f5aae1de015f43b851e3d`）。
候选包 `hicar/er6-hellocar-m3-20261222v17.tar.gz`（13,333,906 B sha256 `a93161dca083e472c06a08c43f5ebab0329e155c22c0281b781913910d3d9136`，仅 `files/hellocar` 与 README 相对 v16 变化）；回退 = v16 包
`hicar/er6-hellocar-m3-20261221v16.tar.gz`（13,327,356 B sha256
`3864b37d3f6831bc118f9a170e0dda95d037098905a58e43637cf553fa5e49ee`，保留）。**未通知 DSH，未上车。**

**未验证**：真实 bluetoothd 5.66 实车上的 D-Bus 时序/Release 行为（仅以 BlueZ 5.66 源码 + 模拟总线
验证）；真实 BCM4349B1 的 raw-HCI 三命令 500 ms 超时边界与 0x0C 语义；真机锁屏/回原车/
Wi-Fi 接管是否确不触发 `stop_projection()`；其他华为手机是否不再弹窗（需车主另行授权实车验证）。
