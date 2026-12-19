#!/bin/sh
# m2-restore.sh — emergency restore after an interrupted M2 test.
# Kills only test processes (hciattach on ttyS2 / /tmp/m2 bluez bluetoothd), restores GPIO169, starts factory bt.service.
GPIO=/sys/class/gpio/gpio169/value
for p in $(ps 2>/dev/null | grep -E 'hciattach -n /dev/ttyS2|/tmp/m2/bluez/.*bluetoothd' | grep -v grep | awk '{print $1}'); do
  kill "$p" 2>/dev/null
done
sleep 1
for p in $(ps 2>/dev/null | grep -E 'hciattach -n /dev/ttyS2|/tmp/m2/bluez/.*bluetoothd' | grep -v grep | awk '{print $1}'); do
  kill -9 "$p" 2>/dev/null
done
sleep 1
[ -w "$GPIO" ] && echo 1 > "$GPIO" 2>/dev/null
systemctl start bt.service
if systemctl is-active --quiet bt.service; then echo "[m2] RESTORE: bt.service active"; else echo "[m2] RESTORE_FAILED"; exit 1; fi
ls /sys/class/bluetooth 2>/dev/null
echo "[m2] restore done"
