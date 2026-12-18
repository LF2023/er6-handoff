#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
car_shell.py --- 连接车机 4444 端口的 root shell

重要时序（踩过的坑）：
  连上后必须等约 4 秒，nc 的 sh 才挂好；立刻发命令数据会丢。
  本脚本已内置该等待。

用法：
  python -u car_shell.py                       # 交互模式
  python -u car_shell.py "id" "ls /data"       # 执行命令后退出（推荐）
  python -u car_shell.py --ip 192.168.137.25 "id"

提示：
  4444 是【一次性】shell。一次连接用完就没，
  要再拿必须：拔插 Pico + 重启车机主机。
  因此脚本一开始就去连接，连成功即为消耗。

务必用 python -u，否则输出会被缓冲，看起来像"没反应"。
"""

import argparse
import select
import socket
import sys
import time

DEFAULT_IP = "192.168.137.25"
DEFAULT_PORT = 4444
WARMUP = 4.0          # 连上后等待秒数（关键）
CONNECT_TIMEOUT = 240  # 等待端口出现的最长时间


def connect(ip, port, timeout=CONNECT_TIMEOUT):
    t0 = time.time()
    while time.time() - t0 < timeout:
        s = None
        try:
            s = socket.socket()
            s.settimeout(2.0)
            s.connect((ip, port))
            return s
        except Exception:
            try:
                if s:
                    s.close()
            except Exception:
                pass
            time.sleep(2)
    return None


def drain(s, sec):
    buf = b""
    s.settimeout(sec)
    try:
        while True:
            d = s.recv(65535)
            if not d:
                break
            buf += d
            if len(buf) > 500000:
                break
    except Exception:
        pass
    return buf


def run_commands(s, cmds):
    # 唤醒
    s.sendall(b"\n")
    time.sleep(0.8)
    drain(s, 1.0)
    for c in cmds:
        s.sendall(c.encode() + b"\n")
        time.sleep(1.2)
        out = drain(s, 2.5).decode("utf-8", "replace")
        sys.stdout.write(out)
        sys.stdout.flush()


def interactive(s):
    print("[+] 进入交互模式（Ctrl+C 退出）")
    s.settimeout(0.5)
    try:
        while True:
            try:
                data = s.recv(65535)
                if data:
                    sys.stdout.write(data.decode("utf-8", "replace"))
                    sys.stdout.flush()
            except socket.timeout:
                pass
            except Exception:
                break
            try:
                r, _, _ = select.select([sys.stdin], [], [], 0.1)
                if r:
                    line = sys.stdin.readline()
                    if not line:
                        break
                    s.sendall(line.encode())
            except Exception:
                pass
    except KeyboardInterrupt:
        pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmds", nargs="*", help="要执行的命令")
    ap.add_argument("--ip", default=DEFAULT_IP)
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--warmup", type=float, default=WARMUP)
    args = ap.parse_args()

    print("[*] 等待 %s:%d ..." % (args.ip, args.port))
    s = connect(args.ip, args.port)
    if not s:
        print("[!] 超时：端口未开放")
        print("    排查：")
        print("      1. Pico 是否插在车机 USB 口")
        print("      2. 车机主机是否重启过（这台机器必须重启注入才生效）")
        print("      3. Pico 是否在车机启动时就插着（运行中插拔不保证触发）")
        return 1

    print("[+] 已连接，等待 %.1f 秒让 shell 就绪 ..." % args.warmup)
    time.sleep(args.warmup)

    try:
        if args.cmds:
            run_commands(s, args.cmds)
        else:
            interactive(s)
    finally:
        try:
            s.close()
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
