# 2020 款 ER6 原厂车机软件安装研究

目标是在保留原厂座舱和车辆功能的前提下评估第三方应用、手机互联、音乐及导航。[设备记录](HARDWARE.md) · [研究与兼容性测试](RESEARCH.md) · [阶段进度](PROGRESS.md) · [固件与售后](firmware/README.md)

## Windows 局域网诊断

驻车时，从车机已有的网络信息页读取其 Wi-Fi IPv4，确认电脑在同一局域网。手机开热点时，网关通常对应手机，应以车机界面显示的地址或能明确识别车机的客户端记录为准。Fing 非必需。

在本目录使用 PowerShell 7.2 或更高版本运行：

~~~powershell
$carIP = Read-Host '输入已经核对的车机 IPv4'
.\scripts\Test-Er6Lan.ps1 -HeadUnitIP $carIP
~~~

脚本对单个指定地址的五个常用 TCP 端口分别尝试一次连接，结果保存至 logs。Connected 表示该端口接受连接，具体协议和访问权限待证；ConnectionRefused 表示当次连接被拒绝；TimedOut 还可能源于客户端隔离、防火墙或设备休眠。5555 仅覆盖常用 ADB TCP 端口，无法据此判定 Android 兼容性。回环测试日志以 loopback 开头。
