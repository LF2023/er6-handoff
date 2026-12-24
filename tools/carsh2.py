#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""carsh2.py — 4445 持久 rootshell 专用连接工具(标记分帧, 慢命令不丢输出)
用法: python -u carsh2.py --ip <IP> "cmd1" "cmd2" ...
每条命令用唯一标记包裹, 等带退出码的标记出现才继续, 单条超时默认 60s。
返回码: 0=全部成功; 远程命令非零时返回其退出码(多条取第一条非零);
        超时=124; 发送失败/连接在结束标记前断开/缺少完整标记=1。
"""
import argparse, os, re, socket, sys, time

TIMEOUT_RC = 124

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

    overall = 0
    for i, c in enumerate(args.cmds):
        # 去掉尾部空白/分号, 避免拼出 ";;" 语法错误; echo 在同一 shell 中读取上一条命令的 $?
        cmd = c.rstrip(' \t\r\n;')
        if not cmd:
            sys.stderr.write('[!] 命令 #%d 为空\n' % i); sys.stderr.flush()
            overall = overall or 2
            continue
        marker = '__END_%d_%d_%d__' % (os.getpid(), int(time.time() * 1000), i)
        try:
            s.sendall(('%s; echo %s:$?\n' % (cmd, marker)).encode())
        except OSError as e:
            sys.stderr.write('[!] 命令 #%d 发送失败: %s\n' % (i, e)); sys.stderr.flush()
            try: s.close()
            except Exception: pass
            return overall or 1

        # 必须看到 "<marker>:<数字>\n"; 仅看到 marker 字样可能是回显的命令行, 不算成功。
        mre = re.compile(re.escape(marker.encode()) + rb':([0-9]{1,3})\r?\n')
        buf = b''
        deadline = time.time() + args.cmd_timeout
        match = None
        reason = 'timeout'
        while True:
            if time.time() >= deadline:
                reason = 'timeout'; break
            try:
                d = s.recv(65535)
            except socket.timeout:
                continue
            except OSError as e:
                reason = 'recv error: %s' % (e,); break
            if not d:
                reason = 'connection closed before end marker'; break
            buf += d
            match = mre.search(buf)
            if match: break

        body = buf[:match.start()] if match else buf
        out = body.decode('utf-8', 'replace')
        # 去掉命令回显行与结束标记
        lines = out.splitlines()
        preview = cmd[:40] + ';'
        lines = [l for l in lines if marker not in l and not l.strip().startswith(preview)]
        print('\n'.join(lines))
        sys.stdout.flush()
        if not match:
            sys.stderr.write('[!] 命令 #%d 未收到带退出码的完整结束标记 (%s)\n' % (i, reason)); sys.stderr.flush()
            try: s.close()
            except Exception: pass
            return TIMEOUT_RC if reason == 'timeout' else 1
        rc = int(match.group(1))
        if rc != 0:
            sys.stderr.write('[!] 命令 #%d 远端退出码 %d\n' % (i, rc)); sys.stderr.flush()
            overall = overall or rc
    s.close()
    return overall

if __name__ == '__main__':
    sys.exit(main())
