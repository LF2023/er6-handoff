# ER6 现场固化命令序列（4444 一次性会话内一次做完）

> 用 `root-tools/tools/car_shell.ps1 -IP <车机IP> -Port 4444 -Cmds "..."` 发送。
> **每条命令是单行**（会话是 sh 管道，多行 heredoc 会卡死，勿用 README 原文的 `<<'EOS'` 写法）。
> 长文件用 `printf '%s\n'` 多参数逐行写。每步写完必须回读校验。
> 若 4445 已监听（别人固化过），跳过本文件直接连 4445 用。

## ① 确认 root + 摸底（ER6 首次建档，输出拍照/保存）

```
id
uname -a
cat /proc/cmdline
mount -o remount,rw /
df -h
```

看到 `uid=0(root)` 才继续。`remount` 报错 → 根分区可能 dm-verity 保护，停下来记录报错再议。

## ② 写 /etc/rootshell.sh（4445 常驻，fifo 用 /tmp/p5 与载荷隔离）

```
printf '%s\n' '#!/bin/sh' 'while true; do' '  rm -f /tmp/p5' '  mkfifo /tmp/p5' '  cat /tmp/p5 | /bin/sh | /bin/busybox nc -l -p 4445 >/tmp/p5' '  sleep 1' 'done' > /etc/rootshell.sh
chmod +x /etc/rootshell.sh
cat /etc/rootshell.sh
```

回读必须与上面 7 行一致（管道链必须含 `sh`，否则只回显不执行）。

## ③ 写 systemd 单元

```
printf '%s\n' '[Unit]' 'Description=root shell on 4445' 'After=network.target' '' '[Service]' 'ExecStart=/bin/sh /etc/rootshell.sh' 'Restart=always' 'RestartSec=2' '' '[Install]' 'WantedBy=multi-user.target' > /etc/systemd/system/rootshell.service
cat /etc/systemd/system/rootshell.service
```

注意 printf 的空字符串参数产生空行，分隔 [Unit]/[Service]/[Install]。

## ④ 启用并验证

```
systemctl daemon-reload
systemctl enable rootshell.service
systemctl start rootshell.service
netstat -ltn | grep 4445
```

`0.0.0.0:4445 LISTEN` = 成功。**此时不要断开 4444**，先在笔记本另开一个 PowerShell：

```
root-tools/tools/car_shell.ps1 -IP <车机IP> -Port 4445 -Cmds "id"
```

看到 `uid=0(root)` → 固化完成，4444 会话可以断开，板子可以拔了。

## ⑤ 失败回退

- `systemctl` 不存在/报错 → ER6 可能不是 systemd，记录 `ls /etc/init* /etc/rc*` 输出，改用 rc 脚本方案（现场再定）
- 4445 起不来 → 在 4444 会话里 `sh /etc/rootshell.sh &` 手动起，`netstat` 复查；能起说明脚本没问题，是自启方式不对
- 任何一步不确定 → 把输出原样带回，勿盲目重试消耗会话

## ⑥ 撤销固化（以后需要时）

```
systemctl disable --now rootshell
rm -f /etc/rootshell.sh /etc/systemd/system/rootshell.service
```
