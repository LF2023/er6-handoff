#!/bin/sh
Q=/mnt/c/Users/xiagu/er6-prep/downloads/qemu-ext/usr/bin/qemu-arm-static
S=/mnt/c/Users/xiagu/er6-prep/work/hicar-sysroot
H=/mnt/c/Users/xiagu/er6-prep/work/hellocar-pkg/armv7/hellocar-linux-armv7
HOST=/mnt/c/Users/xiagu/er6-prep/work/hellocar-pkg/x86_64/hellocar-linux-x86_64
REPO=/mnt/c/WebDAV/ER6-AliOS/HelloCar
export HELLOCAR_RUST_RUNNER="[\"$Q\",\"$S/ld-linux-armhf.so.3\",\"--library-path\",\"$S:$H/lib\"]"
cd "$REPO" || exit 1
BIN="$H/libexec/hellocar"
for t in test-hicar-rust-hisight.py test-hicar-rust-dmsdp.py test-hicar-rust-identity-init.py; do
  echo "=== $t"
  timeout 300 python3 tools/$t "$BIN" 2>&1 | tail -2
done
echo "=== radio contracts-only"
timeout 300 python3 tools/test-hicar-rust-radio.py "$BIN" --contracts-only 2>&1 | tail -2
echo "=== auth"
timeout 300 python3 tools/test-hicar-rust-auth.py "$BIN" "$HOST/lib/libhellocar_hichain.so" "$H/lib/libhellocar_hichain.so" 2>&1 | tail -2
echo "=== session"
timeout 300 python3 tools/test-hicar-rust-session.py "$BIN" "$HOST/lib/libhellocar_hichain.so" "$H/lib/libhellocar_hichain.so" 2>&1 | tail -2
