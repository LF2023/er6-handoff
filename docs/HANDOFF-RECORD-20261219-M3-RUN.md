# M3 第四版包交接记录（2026-12-19，交给 Mac DSH）

> 性质：**交接记录**（谁在何时把什么交给 DSH、要求做什么）。与**实车验收结果**分开记录；实车结果待 DSH 回传后另行追加到 `docs/PROGRESS.md`。截至本文件提交时，GitHub 上**没有** DSH 的新提交或 issue 回复。

## 决定与授权

- 2026-12-19 车主决定：不再进行第三轮 Codex 复审（第三轮 `codex exec` 因用量限制未运行，请求仅存档于 `docs/REVIEW-REQUEST3-20261219.md`），直接以**第四版（Codex 第二轮复审修复版）部署包**执行 M3。
- 车主明确授权：由 Mac 上的 DSH 按 `TASK.md` 与 `docs/M3-RUNBOOK-20261219.md`（四次更新版）经 4445 上车手动试验。

## 交接对象与状态（交接时）

| 仓库 | 交接时提交 | 说明 |
|---|---|---|
| `LF2023/er6-private` | `25985c1`（随后 `957a439` 仅补记评论链接） | `TASK.md` 状态改为「待执行（车主已决定不再进行第三轮复审，并已通过 issue #1 交给 Mac DSH 用第四版修复包上车运行 M3）」；runbook、`docs/REVIEW-FIX2-20261219.md`、`docs/CODEX-REVIEW2-20261219.md` |
| `LF2023/er6-handoff` | `7063af3` | 包文件与 `bc431fa` 相同：`hicar/er6-hellocar-m3-20261219.tar.gz` + `.sha256`；`docs/REVIEW-FIX2-20261219.md`、`docs/CODEX-REVIEW2-20261219.md` |
| `LF2023/HelloCar` | `ab10688` | 第四版代码 |
| `LF2023/hicar-rfcomm` | `828119d` | RFCOMM TX 额度/MTU 门控（vendored 到 HelloCar/hicar-rfcomm） |

校验值（交接评论中给出，要求 DSH 先核对）：
- `er6-hellocar-m3-20261219.tar.gz`：13,164,433 B，sha256 `775c6e62549ecf02ffba7f0fe1b9f2e98ce689af1ca70c95c6ae3aeeae50c180`
- 包内 `hellocar`：1,273,092 B，sha256 `59c08643ed24c6982c6d1d95c742dae1446133fcf3e2efcb3860a01d3ef88143`
- 包内 `hicar-consumer`：669,268 B，sha256 `824a7cfdbacbd3ea0cd1c383d8ac3c00d5b8843e270d1fef47a76db61ae6711b`

## Issue #1 评论时间线（当前有效指令为最后一条）

1. https://github.com/LF2023/er6-private/issues/1#issuecomment-7868622277 —— 首次交接（旧版 `e66f391`），**已被后续暂停取代**。
2. https://github.com/LF2023/er6-private/issues/1#issuecomment-7869096133 —— Codex 第二轮复审“暂缓实车”，暂停旧版交接。
3. https://github.com/LF2023/er6-private/issues/1#issuecomment-7869148144 —— 车主决定不再第三轮复审；措辞改为由车主决定。
4. https://github.com/LF2023/er6-private/issues/1#issuecomment-7869175965 —— **执行通知：恢复 M3，用第四版包**（拉取提交、校验值、start/stage/watch/stop 要点、汇报字段、红线）。

## 要求 DSH 做的事（摘要，细节见 TASK/runbook/评论 4）

1. `git pull` 私仓与公开仓，核对 tarball sha256；`push2.py` 上传，`sh install.sh`（幂等覆盖，自动迁移旧样例 `CONSUMER_ARGS="--record /data/hellocar/records"` → `""`；PIN 只给车主、不入文档）。
2. 填 `/data/hellocar/hellocar.env`：`BT_MAC`、`AP_PASSWORD`；`PHONE_MAC` 留空、`PAIR_SECS=120`、`CONSUMER_ARGS=""`。
3. `hellocar-session.sh start`（`--cmd-timeout 150`）：等待 `ready`，之前须依次 `network_ready / session_worker_ready / media_listeners_ready / bluetooth_ready / services_ready / advertising_ready` 全 ok；失败会打印失败 stage 并自动 restore。
4. 请车主手机搜 **HelloCar** → 配对输 PIN；观察日志 stage（`target_selected`（地址已脱敏）→ `rfcomm_connected` → `tcp_connected` → `session_established` → `media_received` → `display_ready`）与 `consumer.log` 的 `[consumer] stage …`；**实际出画面由车主目视确认**。
5. `stop`（`--cmd-timeout 90`）：RC=0 且日志出现 `factory bt.service active MainPID=… factory_tty_holders=1 foreign_tty_holders=0 hci0_removed=1` 才算脚本侧恢复；原厂完整验收（手机重连、蓝牙音乐、电话、方向盘按键、原厂配对记录）由车主确认；RC=2 时附 `recovery-fail.log` 尾部。若中途进程死亡由 `watch` 自动恢复，记录 `watch: … exited unexpectedly` / `watch: restore rc=…`。
6. 结果（不含 PIN/MAC/密码；日志已脱敏）追加到 `docs/PROGRESS.md`（交接记录与实车验收分开写），`git commit && git push`，并在 issue 回复结论。
7. 特别记录项（本轮新风险/行为）：`advertising_ready` 的 detail（`bluez`/`raw_hci`）；若 `[rfcomm] DLC established …` 后无车→手机数据，原样记录（ServerSession 严格按 PN 额度/MTU 发送，PN k=0 且无 credit 时会等待）；`return_to_car` 后消费端锁定视频/输入直到 fence 或 Source active=true；录制默认关闭且预算跨重连累计。

红线：只经 4445（`carsh2.py`/`push2.py`），不碰 4444；不写 `/data`、`/tmp`、`/run` 之外；`bt.service` 未恢复前不得结束；异常先 `restore`。

## 交接时状态（2026-12-19 22:56 本机时间检查）

- `LF2023/er6-private` 本地 HEAD `957a439`，远端一致；`git fetch` 后无 DSH 新提交。
- Issue #1 共 4 条评论（均来自 `LF2023`），无 DSH 回复。
- 结论：**交接已发出，等待 DSH 上车执行并回传**；实车验收结果尚未产生（无日志、无 records、无手机侧记录）。
