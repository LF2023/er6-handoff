#!/usr/bin/env bash
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
B="$(mktemp -d "${TMPDIR:-/tmp}/er6-persist-test.XXXXXX")"
trap 'rm -rf "$B"' EXIT
gcc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function -I "$HERE/logpersist_stubs" -I "$HERE/stubs" -I "$ROOT/main" "$HERE/test_log_persist.c" "$ROOT/main/er6_log.c" "$ROOT/main/er6_privacy.c" -o "$B/test_log_persist" || exit 4
timeout 30s "$B/test_log_persist"
rc=$?
echo "persist_exit=$rc"
exit $rc
