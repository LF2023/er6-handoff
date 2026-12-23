# ER6 自动更新器 v8 A/B · HTTPS 跳转修正版

> **仅电脑验证，未实车验证。** [独立签名通道](../ota-signed/)已发布更新器 v9 和 HiCar v23。根目录 update.json 保持原版 v22。旧版 v8 不能自动获得本次下载修正。

| 文件 | 用途 | SHA-256 |
|---|---|---|
| [v7 → v8 升级救援包（HTTPS 修正版）](./er6-updater-v7-v8-ab-rescue-trusted-https-pc.tar.gz) | 含 v7 救援与回退，适用于已核对的 v7 | [校验文件](./er6-updater-v7-v8-ab-rescue-trusted-https-pc.tar.gz.sha256) |
| [v8 独立安装包（HTTPS 修正版）](./er6-autoupdate-v8-ab-trusted-https-pc.tar.gz) | 不含 v7 救援工具 | [校验文件](./er6-autoupdate-v8-ab-trusted-https-pc.tar.gz.sha256) |

两个修正版在下载更新器清单、签名及引擎时允许最多五次 HTTPS 跳转，拒绝降级到 HTTP。保留原公钥与验签逻辑。签名私钥不在仓库内。

电脑测试通过 Gitee 实际地址完成 v8 → v9 和 HiCar v17 → v22 兼容版 → v23。v22 运行期间先缓存 v23，模拟下一次启动后切换。测试使用 WSL 临时服务、缩短的定时器、模拟蓝牙与投屏状态及 QEMU 命令行启动检查。未验证真实车机网络、手机连接或物理断电。

## 历史版本 · 内置正式公钥的 v8 初版

以下两个旧包仅供追溯。Gitee 原始文件地址返回 302 时，旧包无法正确下载更新器签名清单。

| 文件 | 用途 | SHA-256 |
|---|---|---|
| [v7 → v8 升级救援包](./er6-updater-v7-v8-ab-rescue-trusted-pc.tar.gz) | 从已核对的 v7 升级，含更新器回退与中断恢复工具 | [校验文件](./er6-updater-v7-v8-ab-rescue-trusted-pc.tar.gz.sha256) |
| [v8 独立安装包](./er6-autoupdate-v8-ab-trusted-pc.tar.gz) | 独立安装 v8，不含 v7 救援工具 | [校验文件](./er6-autoupdate-v8-ab-trusted-pc.tar.gz.sha256) |

## 历史版本 · v8 兼容候选包（不含上述公钥集成）

> **仅电脑验证，未实车验证。** 两个包均供离线评估。本次未修改 OTA 更新清单，清单仍指向原版 HiCar v22。

| 文件 | 用途 | SHA-256 |
|---|---|---|
| [v7 → v8 兼容升级救援包](./er6-updater-v7-v8-legacy-rescue-pc.tar.gz) | 从更新器 v7 升级，含更新器回退与中断恢复工具 | [校验文件](./er6-updater-v7-v8-legacy-rescue-pc.tar.gz.sha256) |
| [v8 兼容版独立安装包](./er6-autoupdate-v8-legacy-pc.tar.gz) | 单独安装更新器，不含 v7 → v8 救援工具 | [校验文件](./er6-autoupdate-v8-legacy-pc.tar.gz.sha256) |

**安装后的行为**　匹配指定的 HiCar v17 构建时，新版 v8 会自动检查并下载 v22。投屏服务运行时只缓存，待下次启动满足条件后再切换。兼容版在暂存目录转换脚本换行，并使用随包提供、按 v22 运行库重新链接的两个 ARM 程序。原 v22 归档保持不变。

**电脑验证范围**　已用本地 HTTP 源、WSL 用户级 systemd 和 QEMU 检查下载重试、升级、启动失败回退及进程中断恢复。蓝牙、手机和投屏服务使用模拟环境。未验证实际车机、热点网络或物理断电。v22 默认开放日志 HTTP 接口，需注意局域网访问范围。

## 旧版 v8 候选包（不含上述兼容功能）

> **仅电脑验证，未实车验证。** 本包供离线评估，不建议直接上车。未修改 OTA 更新清单，未发布新的 HiCar 应用版本。

[下载 v8 候选包](./er6-autoupdate-v8-pc.tar.gz) · [SHA-256 校验文件](./er6-autoupdate-v8-pc.tar.gz.sha256)

文件大小为 44,736 字节，SHA-256 为 `ccfd4f5b7e877f984c653ecf7edd8d51dc7be552ac748b5a84f2fcecd052bcda`。

## 验证范围

- 在电脑的 WSL 环境用临时 systemd 用户服务验证了恢复依赖、定时升级、启动失败自动回滚、手动回滚及暂停和恢复更新。
- 56 项迁移与中断测试、11 项更新器回归测试通过。通过强制终止进程模拟中断，未进行物理断电测试。
- 下载源、蓝牙、手机连接和接收端握手均为模拟。尚未验证车机系统服务兼容性、实际存储写入和断电恢复。

旧版接收端不支持空闲确认，首次迁移需离线处理。v8 是自动更新器的版本号，测试中的应用版本 23 仅用于电脑验证。
