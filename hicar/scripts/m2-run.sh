#!/bin/sh
# m2-run.sh — ER6 M2 runtime validation (root, via 4445).
# hci0 bring-up sequence ported from the author's hotspot-full-er6.sh (same car model/build).
# Usage on car:  sh /tmp/m2/m2-run.sh <FACTORY_BT_MAC>
# Writes only /tmp/m2 (and /var/lib/bluetooth if bluetoothd creates it; removed if newly created).
# Stops factory bt.service for the test; restores it on exit (trap).
set -u
MAC="${1:-}"
case "$MAC" in
  [0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]) ;;
  *) echo "usage: m2-run.sh <BT_MAC>"; exit 2 ;;
esac
MAC=$(echo "$MAC" | tr 'a-f' 'A-F')
M2=/tmp/m2
S=$M2/hicar-sysroot
B=$M2/bluez
GPIO=/sys/class/gpio/gpio169/value
PRP=/usr/share/bluetooth-files/brcm_patchram_plus
FW=/usr/share/bluetooth-files/BCM4349B1_fw.hcd
HCIATTACH=/usr/sbin/hciattach
HCICONFIG=/usr/sbin/hciconfig
att= bd= low=0 stopped=0 created_varlib=0
if timeout -t 1 true 2>/dev/null; then TO="timeout -t"; elif timeout 1 true 2>/dev/null; then TO="timeout"; else echo "[m2] no timeout command"; exit 2; fi
nap(){ usleep "$1" 2>/dev/null || sleep 1; }
log(){ echo "[m2] $*"; }
cleanup(){
  rc=$?
  trap - EXIT HUP INT TERM
  if [ -n "$bd" ]; then kill "$bd" 2>/dev/null; sleep 1; kill -9 "$bd" 2>/dev/null; fi
  if [ -n "$att" ]; then kill "$att" 2>/dev/null; sleep 1; kill -9 "$att" 2>/dev/null; fi
  if [ "$low" = 1 ]; then echo 1 > "$GPIO" 2>/dev/null; low=0; fi
  i=0; while [ $i -lt 30 ] && [ -e /sys/class/bluetooth/hci0 ]; do nap 100000; i=$((i+1)); done
  if [ "$created_varlib" = 1 ]; then rm -rf /var/lib/bluetooth 2>/dev/null; fi
  if [ "$stopped" = 1 ]; then
    if $TO 20 systemctl start bt.service && systemctl is-active --quiet bt.service; then
      log "RESTORE: bt.service active"
    else
      log "RESTORE_FAILED: bt.service not active"
      rc=3
    fi
  fi
  log "end rc=$rc"
  exit $rc
}
trap cleanup EXIT HUP INT TERM

[ "$(id -u)" = 0 ] || { log "NOT_ROOT"; exit 2; }
for f in "$S/ld-linux-armhf.so.3" "$B/usr/libexec/bluetooth/bluetoothd" "$B/etc/bluetooth/main.conf" "$GPIO" "$PRP" "$FW" "$HCIATTACH" "$HCICONFIG"; do
  [ -e "$f" ] || { log "MISSING $f"; exit 2; }
done
[ -e /sys/class/bluetooth/hci0 ] && { log "hci0 already exists; abort"; exit 2; }
systemctl is-active --quiet bt.service || { log "bt.service not active before test; abort"; exit 2; }
[ -d /var/lib/bluetooth ] || created_varlib=1

log "stopping factory bt.service"
systemctl stop bt.service || { log "STOP_FAILED"; exit 1; }
stopped=1
nap 300000
systemctl is-active --quiet bt.service && { log "bt.service still active after stop"; exit 1; }
log "factory stopped"

log "GPIO169 reset"
echo 0 > "$GPIO"; low=1; nap 300000
echo 1 > "$GPIO"; low=0; nap 800000

patchram(){
  _baud=$1; _tmo=$2; shift 2
  $TO "$_tmo" "$PRP" -d --patchram "$FW" --baudrate "$_baud" --bd_addr "$MAC" --no2bytes "$@" /dev/ttyS2 > $M2/prp.log 2>&1
  rc=$?
  [ $rc -eq 0 ] && grep -q '04 0e 04 01 4e fc 00' $M2/prp.log
}
ATT_BAUD=115200
if patchram 921600 20 --use_baudrate_for_download; then
  ATT_BAUD=921600; log "patchram 921600 ok"
else
  log "patchram 921600 failed; retry 115200"
  echo 0 > "$GPIO"; low=1; nap 300000; echo 1 > "$GPIO"; low=0; nap 800000
  if patchram 115200 90; then ATT_BAUD=115200; log "patchram 115200 ok"
  else log "PATCHRAM_FAILED"; tail -4 $M2/prp.log 2>/dev/null; exit 1; fi
fi

"$HCIATTACH" -n /dev/ttyS2 any "$ATT_BAUD" flow > $M2/hciattach.log 2>&1 &
att=$!
i=0; while [ $i -lt 30 ] && [ ! -e /sys/class/bluetooth/hci0 ]; do nap 100000; i=$((i+1)); done
[ -e /sys/class/bluetooth/hci0 ] || { log "HCI0_MISSING"; tail -3 $M2/hciattach.log 2>/dev/null; exit 1; }
$TO 15 "$HCICONFIG" hci0 up || { log "HCI0_UP_FAILED"; exit 1; }
CUR=$("$HCICONFIG" hci0 2>/dev/null | sed -n 's/.*BD Address: \([0-9A-F:]*\).*/\1/p')
log "hci0 addr=$CUR (expected $MAC) baud=$ATT_BAUD"
[ "$CUR" = "$MAC" ] || { log "HCI0_MAC_MISMATCH"; exit 1; }
log "hci0 up"

log "start bluetoothd 5.66 (glibc 2.36 sysroot)"
"$S/ld-linux-armhf.so.3" --library-path "$S" "$B/usr/libexec/bluetooth/bluetoothd" -n -d -f "$B/etc/bluetooth/main.conf" > $M2/bluetoothd.log 2>&1 &
bd=$!
i=0; while [ $i -lt 20 ]; do busctl --system list 2>/dev/null | grep -q 'org\.bluez' && break; nap 500000; i=$((i+1)); done
i=0; while [ $i -lt 20 ]; do busctl --system tree org.bluez 2>/dev/null | grep -q 'hci0' && break; nap 500000; i=$((i+1)); done
log "--- org.bluez name"
busctl --system list --no-pager 2>/dev/null | grep -i bluez | head -3
log "--- org.bluez tree"
busctl --system tree org.bluez 2>&1 | head -20
log "--- Adapter1 (hci0)"
busctl --system introspect org.bluez /org/bluez/hci0 org.bluez.Adapter1 2>&1 | head -12
log "--- LEAdvertisingManager1"
busctl --system introspect org.bluez /org/bluez/hci0 org.bluez.LEAdvertisingManager1 2>&1 | head -12
log "--- ProfileManager1"
busctl --system introspect org.bluez /org/bluez org.bluez.ProfileManager1 2>&1 | head -10
log "--- btmgmt info"
"$S/ld-linux-armhf.so.3" --library-path "$S" "$B/usr/bin/btmgmt" --index 0 info 2>&1 | grep -E "hci0|current settings|supported settings" | head -6
log "--- bluetoothd.log tail"
tail -12 $M2/bluetoothd.log 2>/dev/null
log "M2_DONE"
