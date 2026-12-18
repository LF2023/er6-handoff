#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""push2.py — 经 4445 rootshell 上传文件(分块 base64 + 尺寸/md5 校验 + 断点重试)
用法: python -u push2.py --ip <IP> <本地文件> <远端路径>
大文件(node16 ~19MB, sysroot ~几十MB)分块多轮, 每轮一个连接, 中断可续。
"""
import argparse, base64, hashlib, os, socket, sys, time

CHUNK = 900          # base64 字符/行
BATCH = 200          # 行/连接(约135KB原始数据), 每轮重连避免长连接被掐
# 注意: 同一时间只能有一个 push2 在跑! 共用 /tmp/up.b64, 并发会互相污染。

def connect(ip, port, timeout=60):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            s = socket.socket(); s.settimeout(3.0)
            s.connect((ip, port)); return s
        except Exception:
            time.sleep(1)
    raise RuntimeError('connect failed')

def drain(s, sec):
    s.settimeout(sec); buf = b''
    try:
        while True:
            d = s.recv(65535)
            if not d: break
            buf += d
    except socket.timeout:
        pass
    return buf

def cmd(s, c, marker, wait=30):
    s.sendall(('%s; echo %s\n' % (c, marker)).encode())
    buf = b''; t0 = time.time()
    s.settimeout(0.5)
    while time.time() - t0 < wait:
        try:
            d = s.recv(65535)
            if not d: break
            buf += d
            if marker.encode() in buf: break
        except socket.timeout:
            continue
    return buf.decode('utf-8', 'replace')

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('local'); ap.add_argument('remote')
    ap.add_argument('--ip', required=True)
    ap.add_argument('--port', type=int, default=4445)
    a = ap.parse_args()

    data = open(a.local, 'rb').read()
    md5 = hashlib.md5(data).hexdigest()
    b64 = base64.b64encode(data).decode()
    lines = [b64[i:i+CHUNK] for i in range(0, len(b64), CHUNK)]
    print('%s -> %s  bytes=%d md5=%s lines=%d' % (a.local, a.remote, len(data), md5, len(lines)))

    s = connect(a.ip, a.port); time.sleep(2); drain(s, 1)
    out = cmd(s, 'mkdir -p $(dirname %s); rm -f /tmp/up.b64' % a.remote, '__MK__')
    s.close()

    pos = 0; round_no = 0
    while pos < len(lines):
        round_no += 1
        batch = lines[pos:pos+BATCH]
        try:
            s = connect(a.ip, a.port); time.sleep(1.5); drain(s, 0.8)
            payload = ''.join("echo '%s' >> /tmp/up.b64\n" % c for c in batch)
            s.sendall(payload.encode())
            # 等本批写完: 发一个标记命令
            out = cmd(s, 'wc -l /tmp/up.b64', '__W%d__' % round_no, wait=60)
            s.close()
            n = 0
            for l in out.splitlines():
                l = l.strip()
                if l and l.split()[0].isdigit(): n = int(l.split()[0])
            if n < pos + len(batch):
                print('round %d: 车端行数 %d < 期望 %d, 重试本批' % (round_no, n, pos+len(batch)))
                continue
            pos += len(batch)
            if round_no % 5 == 0 or pos >= len(lines):
                print('  进度 %d/%d 行 (%.1f%%)' % (pos, len(lines), 100.0*pos/len(lines)))
        except Exception as e:
            print('round %d 异常: %s, 3秒后重连' % (round_no, e))
            try: s.close()
            except Exception: pass
            time.sleep(3)

    s = connect(a.ip, a.port); time.sleep(1.5); drain(s, 0.8)
    out = cmd(s, 'base64 -d /tmp/up.b64 > %s; rm -f /tmp/up.b64; wc -c %s; md5sum %s' % (a.remote, a.remote, a.remote), '__FIN__', wait=120)
    print(out)
    s.close()
    ok = (str(len(data)) in out) and (md5 in out)
    print('校验: %s (期望 bytes=%d md5=%s)' % ('通过' if ok else '失败!!', len(data), md5))
    return 0 if ok else 1

if __name__ == '__main__':
    sys.exit(main())
