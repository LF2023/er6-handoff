#!/usr/bin/env bash
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
BUILD="$(mktemp -d "${TMPDIR:-/tmp}/er6-opmutex-test.XXXXXX")"
trap 'rm -rf "$BUILD"' EXIT
cp "$ROOT/main/main.c" "$BUILD/main_under_test.c"
if [ -e "$BUILD/wifi_secret.local.h" ]; then echo 'ERROR: secret header present in isolated build dir' >&2; exit 3; fi
echo "main_under_test sha256: $(sha256sum "$BUILD/main_under_test.c" | awk '{print $1}')"
gcc -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function -pthread -I "$HERE/stubs" -I "$BUILD" "$HERE/test_op_mutex.c" -o "$BUILD/test_op_mutex" || exit 4
timeout 60s "$BUILD/test_op_mutex"
rc=$?
echo "test_exit=$rc"
exit $rc
