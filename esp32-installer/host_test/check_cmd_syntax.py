#!/usr/bin/env python3
"""Real-shell regression guard for cmd_wait command lines.

The loopback fake shell in test_installer.c answers by substring, so it cannot
catch a broken shell command line. This guard reconstructs exactly what
cmd_wait() sends ("<trimmed cmd>; echo <marker>\\n") for every probe macro and
literal command it can see in main.c, then runs it through a real POSIX sh:
  * `sh -n` must accept the line (syntax),
  * `sh` must execute it and print the marker on stdout.
It also guards against the BusyBox-1.20-ash incompatibility where CAPS_PROBE_CMD
used a bare `command -v "$x" || ...` availability check.
"""
import json
import os
import re
import subprocess
import sys
import tempfile

MAIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    os.path.dirname(os.path.abspath(__file__)), '..', 'main', 'main.c')
SH = os.environ.get('ER6_CHECK_SH', '/bin/sh')

src = open(MAIN, encoding='utf-8').read()


def decode_c_literals(raw):
    return ''.join(json.loads(s) for s in re.findall(r'"(?:[^"\\]|\\.)*"', raw))


def trim_cmd(cmd):
    return cmd.rstrip('; \t\r\n')


def main():
    fails = []
    defines = {}
    for m in re.finditer(r'#define\s+(\w+_CMD)\s+((?:"(?:[^"\\]|\\.)*"\s*)+)', src):
        defines[m.group(1)] = decode_c_literals(m.group(2))

    # All string-define macros (probes and their markers).
    all_defs = {m.group(1): decode_c_literals(m.group(2))
                for m in re.finditer(r'#define\s+(\w+)\s+((?:"(?:[^"\\]|\\.)*"\s*)+)', src)}

    # cmd_wait(s, out, cap, CMD, MARKER, ...) -- resolve macros, step3_cmd and literals.
    calls = re.findall(
        r'cmd_wait\(\s*\w+\s*,[^,]+,[^,]+,\s*([^,]+?)\s*,\s*([^,]+?)\s*,', src)
    checked = []
    markers = {'STATE_PROBE_CMD': '__ER6_STATE__', 'CAPS_PROBE_CMD': '__ER6_CAPS__',
               'EXTRA_PROBE_CMD': '__ER6_EXTRA__', 'EXTRA2_PROBE_CMD': '__ER6_EXTRA2__',
               'ENTRY_PROBE_CMD': '__ER6_ENTRY__'}
    for expr, marker_tok in calls:
        expr = expr.strip()
        marker_tok = marker_tok.strip()
        if marker_tok.startswith('"'):
            marker = decode_c_literals(marker_tok)
        elif marker_tok in all_defs:
            marker = all_defs[marker_tok]
        else:
            fails.append(f'cannot resolve marker {marker_tok!r} for {expr!r}')
            continue
        if expr in defines:
            cmd = defines[expr]
            label = expr
            execute = True     # read-only probes may be executed with a real sh
        elif expr == 'step3_cmd':
            m = re.search(r'step3_cmd\[\]\s*=\s*((?:"(?:[^"\\]|\\.)*"\s*)+)', src)
            cmd = decode_c_literals(m.group(1))
            label = 'step3_cmd'
            execute = False    # side-effecting / waits on the car; syntax check only
        elif expr.startswith('"'):
            cmd = decode_c_literals(expr)
            label = 'literal:' + cmd[:30]
            execute = False
        elif expr == 'cmd':
            # exec_on_socket forwards its runtime cmd to cmd_wait; its callers are the
            # STATE/ENTRY probes already covered above plus recovery paths.
            continue
        else:
            fails.append(f'cannot resolve cmd_wait arg: {expr!r}')
            continue
        checked.append((label, cmd, marker, execute))

    if len(defines) < 5:
        fails.append(f'expected >=5 *_CMD defines, found {len(defines)}')
    for name, marker in markers.items():
        if name not in defines:
            fails.append(f'missing macro {name}')
        elif not any(c == defines[name] for _, c, _, _ in checked):
            fails.append(f'{name} not observed in any cmd_wait call')

    # Guard: CAPS_PROBE_CMD must not use the broken bare command -v availability check.
    caps = defines.get('CAPS_PROBE_CMD', '')
    if 'command -v "$x"' in caps:
        fails.append('CAPS_PROBE_CMD still uses bare command -v "$x" (BusyBox 1.20 ash unsafe)')
    if 'have(){' not in caps or 'which' not in caps:
        fails.append('CAPS_PROBE_CMD lacks have() fallback (command -v/which/dirs)')

    # Guard: cmd_wait must trim trailing ';' before appending its own separator.
    if "cmd[clen - 1] == ';'" not in src or '"%.*s; echo %s\\n"' not in src:
        fails.append('cmd_wait does not trim trailing semicolon before "; echo <marker>"')

    with tempfile.TemporaryDirectory(prefix='er6-cmdcheck-') as td:
        for i, (label, cmd, marker, execute) in enumerate(checked):
            line = f'{trim_cmd(cmd)}; echo {marker}\n'
            if len(line.encode()) >= 2048:
                fails.append(f'{label}: assembled line {len(line.encode())} B >= 2048 (cmd_wait buffer)')
            fp = os.path.join(td, f'cmd_{i}.sh')
            with open(fp, 'w', encoding='utf-8', newline='\n') as f:
                f.write(line)
            syn = subprocess.run([SH, '-n', fp], capture_output=True, timeout=10)
            if syn.returncode != 0:
                fails.append(f'{label}: sh -n rc={syn.returncode}: '
                             f'{syn.stderr.decode("utf-8", "replace").strip()[:200]}')
                continue
            if not execute:
                print(f'ok   {label}: bytes={len(line.encode())} sh -n rc=0 (syntax only)')
                continue
            try:
                run = subprocess.run([SH, fp], capture_output=True, timeout=20)
            except subprocess.TimeoutExpired:
                fails.append(f'{label}: sh execution timed out')
                continue
            out = run.stdout.decode('utf-8', 'replace')
            if run.returncode != 0 or marker not in out:
                fails.append(f'{label}: sh rc={run.returncode} marker_printed={marker in out} '
                             f'stderr={run.stderr.decode("utf-8", "replace").strip()[:160]}')
            print(f'ok   {label}: bytes={len(line.encode())} sh_rc={run.returncode} marker=present')

    if fails:
        for f in fails:
            print('FAIL ' + f)
        print('CMD_SYNTAX_CHECKS=FAIL')
        return 1
    print('CMD_SYNTAX_CHECKS=PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
