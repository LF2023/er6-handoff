#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""carsh2.py — 4445 持久 rootshell 专用连接工具(标记分帧, 慢命令不丢输出)
用法: python -u carsh2.py --ip <IP> "cmd1" "cmd2" ...
每条命令用唯一标记包裹, 等标记出现才继续, 单条超时默认 60s。
"""
import argparse, socket, sys, time

def connect(ip, port, timeout=60):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            s = socket.socket()
            s.settimeout(2.0)
            s.connect((ip, port))
            return s
        except Exception:
            time.sleep(1)
    return None

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cmds', nargs='+')
    ap.add_argument('--ip', required=True)
    ap.add_argument('--port', type=int, default=4445)
    ap.add_argument('--cmd-timeout', type=float, default=60)
    args = ap.parse_args()

    s = connect(args.ip, args.port)
    if not s:
        print('[!] 连接失败'); return 1
    time.sleep(2)
    s.settimeout(0.5)
    # 排空握手残留
    try:
        while s.recv(65535): pass
    except socket.timeout:
        pass

    for i, c in enumerate(args.cmds):
        marker = '__END_%d_%d__' % (int(time.time()), i)
        s.sendall(('%s; echo %s\n' % (c, marker)).encode())
        buf = b''
        t0 = time.time()
        while time.time() - t0 < args.cmd_timeout:
            try:
                d = s.recv(65535)
                if not d: break
                buf += d
                if marker.encode() in buf: break
            except socket.timeout:
                continue
        out = buf.decode('utf-8', 'replace')
        # 去掉命令回显行与结束标记
        lines = out.splitlines()
        lines = [l for l in lines if marker not in l and not l.strip().startswith(c[:40] + ';')]
        print('\n'.join(lines))
        sys.stdout.flush()
    s.close()
    return 0

if __name__ == '__main__':
    sys.exit(main())
