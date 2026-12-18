#!/bin/sh
set -e
W=/mnt/c/Users/xiagu/er6-prep/work
X=$W/debian12-extract
S=$W/hicar-sysroot
rm -rf "$S" && mkdir -p "$S"
n=0
for d in "$X/lib/arm-linux-gnueabihf" "$X/usr/lib/arm-linux-gnueabihf"; do
  [ -d "$d" ] || continue
  for f in "$d"/*; do
    [ -f "$f" ] || continue
    case "$f" in
      *.so|*.so.*) bn=$(basename "$f"); cp -L "$f" "$S/$bn"; n=$((n+1)) ;;
    esac
  done
done
echo "sysroot files: $(ls "$S" | wc -l) (copied $n)"
ls "$S" | grep -E "^(ld-linux|libc\.so|libm\.so|libpthread|libdl\.|librt|libresolv|libnss|libgcc_s)" | tr '\n' ' '
echo
