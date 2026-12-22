# 第三方许可声明

本仓库收录了多个独立软件包。根目录的 [GPL-3.0-or-later](LICENSE) 适用于 er6car 原创代码和脚本。引用、打包或镜像第三方内容不会改变其原有许可。以下汇编用文件路径分隔原文，便于按组件查找。

## HelloCar 与 HiCar 运行库

- [HelloCar 上游](https://github.com/Aki894/HelloCar) 的项目代码采用 MIT，版权声明为 `Copyright (c) 2026 CarLink contributors`。ER6 v17 的[接收端与 er6-consumer 源码](https://github.com/LF2023/er6car/tree/797fbb4ff415bf747afb8eed2cb0ee8badfd273b)及[适配记录](https://github.com/LF2023/er6car/blob/fdcc01e32c15bb3fd75cf60f881a8aa4fff098b4/ER6-CHANGES.md)保留该分支的许可。
- [HelloCar 许可与版权原文](licenses/HelloCar.txt)汇集了 `hicar/hellocar-linux-armv7.tar.gz` 和 `hicar/hellocar-linux-x86_64.tar.gz` 中相同的 LICENSE、NOTICE 及 share/licenses 文件。单独转发 M3 包时，请随附相应声明。
- OpenHarmony DeviceAuth、HUKS 采用 Apache-2.0，securec 采用 MulanPSL-2.0。具体版本见[原生依赖清单](https://github.com/LF2023/er6car/blob/fdcc01e32c15bb3fd75cf60f881a8aa4fff098b4/native/sources.json)。cJSON、mbed TLS、OpenSSL 及 Rust 依赖各自的条款见汇编中的 runtime 和 rust 部分。

## LinuxPlay 与 Node.js（历史归档）

LinuxPlay 预编译包已从当前版本撤下。上游 NOTICE 说明认证材料需单独授权，其再分发权尚未确认。下列原始声明仅用于追溯。

- 历史部署包中的 LinuxPlay 1.0.0 由 [Roylyl](https://github.com/Roylyl/LinuxPlay) 开发，采用 GPL-3.0-or-later。参见 [ER6 适配仓库的源代码和补丁](https://github.com/LF2023/er6play/tree/68463561846cbb04b9fa4b0c3b9851c86f31627e)及[适配项目上游](https://github.com/lampofaladdin/banma-er6-linuxplay)。
- [LinuxPlay 原始声明](licenses/LinuxPlay.txt)来自上述适配仓库的 `upstream/linuxplay/`，包括 LICENSE、NOTICE、MacPlay-NOTICE 和第三方依赖声明。上游列出的组件与本仓库实际打包范围可能不同。
- [Node.js 16.20.2 和 npm 依赖许可](licenses/LinuxPlay-runtime.txt)按部署包内路径汇集，包含应用和 Node.js 自带依赖的声明。

## Debian 运行环境

| 包或目录 | 版权与许可原文 |
| --- | --- |
| `hicar/debs-debian12-armhf.tar.gz` | [Debian 12](licenses/Debian12.txt)，包括 BlueZ、glibc 等。libgcc-s1 的版权目录指向 gcc-12-base。 |
| `linuxplay-stage/debs-debian9-armhf.tar.gz` | [Debian 9](licenses/Debian9.txt)，包括 glibc。libatomic1、libgcc1 和 libstdc++6 共用 [gcc-6-base 6.3.0-18+deb9u1](https://archive.debian.org/debian/pool/main/g/gcc-6/) 的版权文件。 |
| `/usr/share/common-licenses/` | [Debian 通用许可全文](licenses/Debian-common.txt)，取自 [base-files 12.4+deb12u15](https://deb.debian.org/debian/pool/main/b/base-files/)，供查阅版权文件中引用的条款。 |

可按汇编中的包名和版本，在 [Debian 源码库](https://sources.debian.org/) 或 [Debian 历史快照](https://snapshot.debian.org/) 查找源包。[Debian 12 依赖清单](hicar/debian12-debs.txt)提供部分源包路径。核对 M2、M3 和 sysroot 时，请以相应版本实际包含的文件为准。

## 再分发

这些声明用于保留作者署名和许可条款。源码链接按所列版本提供，未逐版核对每个历史二进制包的完整对应源码。再分发时，请随附适用的许可和版权声明，并按各组件条款提供对应源码、构建脚本及修改记录。

HiCar、HarmonyOS、CarPlay 等商标归各自权利人所有。项目与相关厂商无官方隶属关系。
