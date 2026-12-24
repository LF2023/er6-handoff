#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""push2.py — 经 4445 rootshell 上传文件(分块 base64 + 尺寸/md5 校验 + 可自愈续传)
用法: python -u push2.py --ip <IP> <本地文件> <远端路径>
大文件(node16 ~19MB, sysroot ~几十MB)分块多轮, 每轮一个连接, 中断可续。
每轮重连后先把远端 /tmp/up.b64 截断到已确认的前 pos 行再发下一批; 只有远端
行数和字节数都等于预期才推进 pos。半批/重复行在下一轮被丢弃重发, 不再累积损坏。
"""
import argparse, base64, hashlib, re, socket, sys, time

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
    """发送一条命令并等待 "<marker>:<退出码>\n"。
    返回 (marker 之前的输出文本, 远端退出码或 None=超时/提前断开/无完整标记)。
    仅看到 marker 字样不算: 回显的命令行里也会有 marker 字面量。"""
    c = c.rstrip(' \t\r\n;')
    s.sendall(('%s; echo %s:$?\n' % (c, marker)).encode())
    buf = b''; t0 = time.time()
    s.settimeout(0.5)
    mre = re.compile(re.escape(marker.encode()) + rb':([0-9]{1,3})\r?\n')
    m = None
    while time.time() - t0 < wait:
        try:
            d = s.recv(65535)
        except socket.timeout:
            continue
        except OSError:
            break
        if not d: break
        buf += d
        m = mre.search(buf)
        if m: break
    if not m:
        return buf.decode('utf-8', 'replace'), None
    return buf[:m.start()].decode('utf-8', 'replace'), int(m.group(1))

def read_counts(s, tag, wait=60):
    """读取远端 /tmp/up.b64 的行数与字节数; 缺标记/命令失败则抛异常, 本轮重试。"""
    out, rc = cmd(s, 'echo "ER6COUNT $(wc -l < /tmp/up.b64) $(wc -c < /tmp/up.b64)"', tag, wait)
    if rc != 0:
        raise RuntimeError('%s: count query rc=%r' % (tag, rc))
    m = re.search(r'ER6COUNT\s+(\d+)\s+(\d+)', out)
    if not m:
        raise RuntimeError('%s: count reply malformed' % tag)
    return int(m.group(1)), int(m.group(2))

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
    # 已确认前 k 行在远端应占的字节数(每行由 echo 追加一个 \n)
    offsets = [0]
    for ln in lines:
        offsets.append(offsets[-1] + len(ln) + 1)
    print('%s -> %s  bytes=%d md5=%s lines=%d' % (a.local, a.remote, len(data), md5, len(lines)))

    s = connect(a.ip, a.port)
    try:
        time.sleep(2); drain(s, 1)
        out, rc = cmd(s, 'mkdir -p $(dirname %s); rm -f /tmp/up.b64 /tmp/up.b64.tmp' % a.remote, '__PUSH2_MK__')
    finally:
        s.close()
    if rc != 0:
        print('[!] 初始化远端临时文件失败 rc=%r' % (rc,))
        return 1

    pos = 0; round_no = 0
    while pos < len(lines):
        round_no += 1
        s = None
        try:
            s = connect(a.ip, a.port); time.sleep(1.5); drain(s, 0.8)
            # 自愈关键: 丢弃上次断线可能留下的半行/整批重复行, 回到已确认前缀。
            trunc = 'head -n %d /tmp/up.b64 > /tmp/up.b64.tmp 2>/dev/null; mv /tmp/up.b64.tmp /tmp/up.b64' % pos
            out, rc = cmd(s, trunc, '__PUSH2_T%d__' % round_no, wait=30)
            if rc != 0:
                raise RuntimeError('truncate rc=%r' % (rc,))
            n, nb = read_counts(s, '__PUSH2_P%d__' % round_no, wait=30)
            if n != pos or nb != offsets[pos]:
                print('round %d: 截断后远端 %d 行/%d B != 已确认前缀 %d 行/%d B, 从头重传' %
                      (round_no, n, nb, pos, offsets[pos]))
                s.close(); s = None
                pos = 0
                continue

            batch = lines[pos:pos+BATCH]
            payload = ''.join("echo '%s' >> /tmp/up.b64\n" % c for c in batch)
            s.sendall(payload.encode())
            n, nb = read_counts(s, '__PUSH2_W%d__' % round_no, wait=60)
            s.close(); s = None
            want_lines = pos + len(batch)
            want_bytes = offsets[want_lines]
            if n != want_lines or nb != want_bytes:
                print('round %d: 远端 %d 行/%d B, 期望 %d 行/%d B; 下一轮截断到已确认前缀重发本批' %
                      (round_no, n, nb, want_lines, want_bytes))
                continue
            pos = want_lines
            if round_no % 5 == 0 or pos >= len(lines):
                print('  进度 %d/%d 行 (%.1f%%)' % (pos, len(lines), 100.0*pos/len(lines)))
        except Exception as e:
            print('round %d 异常: %s, 3秒后重连' % (round_no, e))
            if s:
                try: s.close()
                except Exception: pass
            time.sleep(3)

    s = connect(a.ip, a.port)
    try:
        time.sleep(1.5); drain(s, 0.8)
        out, rc = cmd(s,
            'base64 -d /tmp/up.b64 > %s; __b64rc=$?; echo "ER6_B64RC=$__b64rc"; '
            'rm -f /tmp/up.b64 /tmp/up.b64.tmp; echo "ER6_BYTES=$(wc -c < %s)"; md5sum %s'
            % (a.remote, a.remote, a.remote), '__PUSH2_FIN__', wait=120)
    finally:
        s.close()
    print(out)
    mrc = re.search(r'ER6_B64RC=(\d+)', out)
    mbytes = re.search(r'ER6_BYTES=(\d+)', out)
    mmd5 = re.search(r'(?m)^\s*([0-9a-fA-F]{32})\s', out)
    ok = (rc == 0 and mrc is not None and int(mrc.group(1)) == 0 and
          mbytes is not None and int(mbytes.group(1)) == len(data) and
          mmd5 is not None and mmd5.group(1).lower() == md5)
    print('校验: %s (期望 bytes=%d md5=%s)' % ('通过' if ok else '失败!!', len(data), md5))
    return 0 if ok else 1

if __name__ == '__main__':
    sys.exit(main())
