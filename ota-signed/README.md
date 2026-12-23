# ER6 独立签名更新通道

**仅电脑验证，未实车验证。** 更新器 v9 与 HiCar v23 通过不同公钥验签。此目录独立于仓库根目录的旧版 update.json，旧通道保留 v22。

- updater.json、updater.json.sig 与 updater-v9.sh 用于更新器自身升级。
- update.json 和 update.json.sig 用于应用升级。v23 附件见 [Gitee](https://gitee.com/lf5949/er6car/releases/tag/v23) 和 [GitHub](https://github.com/LF2023/er6car/releases/tag/v23)。两端签名清单字节一致，设备按清单从 Gitee 下载。
- v17 先经过固定的 v22 兼容构建，再迁移至 v23。旧服务在运行时可能需要等待下次启动。不要手动修改签名文件、换行符或压缩包内容。

**兼容性提示**　此前内置公钥的 v8 电脑验证包没有跟随更新器清单的 HTTPS 跳转。若服务器返回 302，该版本无法取得有效的更新器清单。请勿跳过验签或直接将其作为实车安装依据。
