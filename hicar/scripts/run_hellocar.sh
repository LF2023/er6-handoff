#!/bin/sh
Q=/mnt/c/Users/xiagu/er6-prep/downloads/qemu-ext/usr/bin/qemu-arm-static
S=/mnt/c/Users/xiagu/er6-prep/work/hicar-sysroot
H=/mnt/c/Users/xiagu/er6-prep/work/hellocar-pkg/armv7/hellocar-linux-armv7
export HELLOCAR_AUTH_LIBRARY="$H/lib/libhellocar_hichain.so"
exec "$Q" "$S/ld-linux-armhf.so.3" --library-path "$S:$H/lib" "$H/libexec/hellocar" "$@"
