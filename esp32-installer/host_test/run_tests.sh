#!/usr/bin/env bash
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
BUILD="$(mktemp -d "${TMPDIR:-/tmp}/er6-trimmed-test.XXXXXX")"
trap 'rm -rf "$BUILD"' EXIT
cp "$ROOT/main/main.c" "$BUILD/main_under_test.c"
if [ -e "$BUILD/wifi_secret.local.h" ]; then echo 'ERROR: secret header present in isolated build dir' >&2; exit 3; fi
bash "$HERE/check_pure_ap.sh" || exit 5
if command -v python3 >/dev/null 2>&1; then
  python3 "$HERE/check_cmd_syntax.py" "$ROOT/main/main.c" || exit 6
else
  echo "WARN: python3 not found; real-shell cmd_wait syntax check skipped" >&2
fi
echo "main_under_test sha256: $(sha256sum "$BUILD/main_under_test.c" | awk '{print $1}')"
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function -pthread -I "$HERE/stubs" -I "$BUILD" "$HERE/test_installer.c" -o "$BUILD/test_installer" || exit 4
timeout 45s "$BUILD/test_installer"
rc=$?
echo "test_exit=$rc"
exit $rc
