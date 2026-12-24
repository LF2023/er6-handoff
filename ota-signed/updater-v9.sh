#!/bin/sh
# er6-autoupdate.sh — ER6 standalone auto-updater: checks the Gitee er6car update source,
# downloads, verifies and installs the er6-hellocar-m3 package when no HiCar session is active.
# Runs on the car as root:
#   check            fetch update.json and print current/latest (no changes)
#   download         check + download + verify only, keep the package in /tmp/hellocar-update
#   install          install the previously downloaded & verified package (when idle)
#   rollback NAME    restore a matching committed backup and hold timer upgrades
#   resume           clear the timer hold after review
#   migrate          first migration, daily already inactive, starts daily on success
#   recover-boot     boot prerequisite only, never run during a live transaction
#   run              check + download + verify + install when idle (systemd timer entry)
#   install-timer    install + enable er6-autoupdate.timer (systemd)
#   uninstall-timer  stop + disable + remove the update timer/service units
#   status           version + timer state + last update.log lines
#
# Safety:
#   * Requires an explicit idle acknowledgement from the active receiver.
#   * Version only moves forward: manifest version must be > $BASE/VERSION (missing = 0).
#   * Stops hellocar-daily.service around the install (factory Bluetooth is restored by its
#     stop trap) and starts it again afterwards if it was active before.
#   * Previous hellocar/hicar-consumer are kept in $BASE/backups/update-from-<old>/.
#
# Env: HELLOCAR_BASE (default /data/hellocar), HELLOCAR_RUN (default /tmp/hellocar-run),
#      HELLOCAR_UPDATE_URL (default Gitee raw update.json; also read from hellocar.env),
#      HELLOCAR_UPDATE_DIR (default /tmp/hellocar-update),
#      HELLOCAR_UPDATE_SYSTEMD_DIR (default /etc/systemd/system; tests).
set -u
umask 077
ENGINE_VERSION=9
BASE=${HELLOCAR_BASE:-/data/hellocar}
RUN=${HELLOCAR_RUN:-/tmp/hellocar-run}
WORK=${HELLOCAR_UPDATE_DIR:-/tmp/hellocar-update}
SYSTEMD_DIR=${HELLOCAR_UPDATE_SYSTEMD_DIR:-/etc/systemd/system}
ENV_FILE=$BASE/hellocar.env
DEFAULT_URL=https://gitee.com/lf5949/er6car/raw/master/update.json
UNIT_SERVICE=er6-autoupdate.service
UNIT_TIMER=er6-autoupdate.timer
VERSION_FILE=$BASE/VERSION
AUTOUPDATE_VERSION_FILE=$BASE/AUTOUPDATE_VERSION
LOGF=$BASE/logs/autoupdate.log
SCREEN_UPDATING=${HELLOCAR_SCREEN_UPDATING:-$BASE/media/screen_updating.h264}
SCREEN_UPDATED=${HELLOCAR_SCREEN_UPDATED:-$BASE/media/screen_updated.h264}
SCREEN_PID=""
LOG_MAX_KB=${HELLOCAR_LOG_MAX_KB:-4096}
case "$LOG_MAX_KB" in ''|*[!0-9]*|0) LOG_MAX_KB=4096 ;; esac

mkdir -p "$BASE/logs" 2>/dev/null

# Optional URL override from the car env file (never required; defaults to Gitee).
_env_url=${HELLOCAR_UPDATE_URL:-}
if [ "${1:-}" != recover-boot ] && [ -f "$ENV_FILE" ]; then
  . "$ENV_FILE" 2>/dev/null || true
fi
URL=${_env_url:-${HELLOCAR_UPDATE_URL:-$DEFAULT_URL}}
if [ -n "${HELLOCAR_AB_TRUST:-}" ]; then
  URL="$(cat "$HELLOCAR_AB_TRUST/origin" 2>/dev/null)/update.json"
fi

log(){
  echo "[er6-autoupdate] $*"
  echo "[er6-autoupdate $(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null)] $*" >> "$LOGF" 2>/dev/null
}
rotate_log(){
  [ -f "$LOGF" ] || return 0
  _sz=$(wc -c < "$LOGF" 2>/dev/null) || _sz=0
  case "$_sz" in ''|*[!0-9]*) return 0 ;; esac
  if [ "$_sz" -gt $((LOG_MAX_KB * 1024)) ]; then
    mv -f "$LOGF" "$LOGF.1" 2>/dev/null || true
  fi
}

have(){
  command -v "$1" >/dev/null 2>&1 && return 0
  which "$1" >/dev/null 2>&1 && return 0
  for _d in /usr/local/sbin /usr/local/bin /usr/sbin /usr/bin /sbin /bin; do
    [ -x "$_d/$1" ] && return 0
  done
  return 1
}

# Full-screen update notice on the car's 960x1280 center display via the same
# GStreamer waylandsink pipeline HiCar uses (XDG_RUNTIME_DIR=/data/wayland,
# WAYLAND_DISPLAY=wayland-0). The media file is a single H.264 IDR frame; re-feeding
# it every 0.5 s keeps the image up until screen_stop. Best effort: silently skipped
# when gst-launch or the Wayland socket is missing, or with HELLOCAR_SCREEN=0.
screen_show(){
  [ "${HELLOCAR_SCREEN:-1}" = "1" ] || return 0
  _f=$1
  [ -f "$_f" ] || return 0
  have gst-launch-1.0 || return 0
  _wd=${XDG_RUNTIME_DIR:-/data/wayland}
  _wdisp=${WAYLAND_DISPLAY:-wayland-0}
  [ -S "$_wd/$_wdisp" ] || return 0
  screen_stop
  ( while :; do cat "$_f" 2>/dev/null || break; sleep 0.5; done ) | \
    XDG_RUNTIME_DIR="$_wd" WAYLAND_DISPLAY="$_wdisp" \
    gst-launch-1.0 -q fdsrc ! video/x-h264,stream-format=byte-stream ! h264parse ! \
      ducatih264decvpe ! videoconvert ! waylandsink sync=false >/dev/null 2>&1 &
  SCREEN_PID=$!
  log "screen prompt: $_f"
}
screen_stop(){
  [ -n "${SCREEN_PID:-}" ] || return 0
  kill "$SCREEN_PID" 2>/dev/null || true
  wait "$SCREEN_PID" 2>/dev/null || true
  SCREEN_PID=""
}

# v9 only accepts the authenticated A/B channel. Never fall back to a
# different downloader after a TLS failure or redirect to a non-HTTPS URL.
fetch(){
  _u=$1; _o=$2; _t=${3:-300}
  case "$_u" in https://*) ;; *) return 1 ;; esac
  case "$_u" in *.json.sig) _cap=1024;; *.json) _cap=65536;; *) _cap=134217728;; esac
  rm -f "$_o" || return 1
  if curl -q -fsSL --proto '=https' --proto-redir '=https' --max-redirs 5 \
    --max-filesize "$_cap" --connect-timeout 15 --max-time "$_t" -o "$_o" "$_u" \
    >/dev/null 2>&1 && [ -s "$_o" ] && [ "$(wc -c < "$_o")" -le "$_cap" ]; then
    echo curl
    return 0
  fi
  rm -f "$_o"
  return 1
}

# Manifest JSON is line-oriented: one "key": value per line.
jnum(){ sed -n 's/^[[:space:]]*"'"$1"'"[[:space:]]*:[[:space:]]*\([0-9][0-9]*\).*$/\1/p' "$2" 2>/dev/null | head -n 1; }
jstr(){ sed -n 's/^[[:space:]]*"'"$1"'"[[:space:]]*:[[:space:]]*"\([^"]*\)".*$/\1/p' "$2" 2>/dev/null | head -n 1; }

current_version(){
  _v=$(cat "$VERSION_FILE" 2>/dev/null | tr -d ' \r\n\t')
  case "$_v" in ''|*[!0-9]*) echo 0 ;; *) echo "$_v" ;; esac
}

DAILY=hellocar-daily.service
TX=$BASE/.update-pending
STOP_RECOVERY=$BASE/.update-stop-recovery
ITEMS="hellocar hicar-consumer sysroot bluez lib scripts/hellocar-session.sh scripts/hellocar-autostart.sh scripts/hellocar-audiokeep.sh systemd/hellocar-daily.service hellocar.env.sample hellocar.env"

live_pid(){
  _pid=$(awk 'NR==1{print $1}' "$RUN/$1.pid" 2>/dev/null) || return 1
  case "$_pid" in ''|*[!0-9]*|0|1) return 1;; esac
  kill -0 "$_pid" 2>/dev/null
}

# The owner answers only when it can suspend new connections. A legacy
# receiver, an inactive service or an unreadable pid must never imply idle.
update_blocked(){
  systemctl is-active --quiet "$DAILY" && live_pid hellocar || return 0
  _owner=$_pid
  _id="$$$(date +%s)"
  rm -f "$RUN/update.ack" || return 0
  printf %s "$_id" > "$RUN/update.tmp" &&
    mv "$RUN/update.tmp" "$RUN/update.request" || return 0
  _wait=0
  while [ "$_wait" -lt 3 ]; do
    sleep 1
    if [ "$(cat "$RUN/update.ack" 2>/dev/null)" = "$_owner:$_id" ] &&
       live_pid hellocar && [ "$_pid" = "$_owner" ]; then return 1; fi
    _wait=$((_wait+1))
  done
  rm -f "$RUN/update.request"
  return 0
}

stop_verified(){
  systemctl stop "$DAILY" && [ ! -e "$RUN" ] &&
    systemctl is-active --quiet bt.service
}

# Persistent intent written before daily is stopped. Removed only after daily is verified healthy.
stop_intent_write(){
  printf 'state=maybe-stopped\nwas_active=%s\nmode=%s\n' "$1" "${MODE:-?}" > "$STOP_RECOVERY.tmp" &&
    mv "$STOP_RECOVERY.tmp" "$STOP_RECOVERY" && sync
}
stop_intent_clear(){
  rm -f "$STOP_RECOVERY" "$STOP_RECOVERY.tmp" || return 1
  sync
}
pause_autoupdate(){
  touch "$BASE/.update-hold" || { log "could not persist update hold"; return 1; }
  sync 2>/dev/null || true
}

# After stop_verified failed: never treat a staged TX as permission to restart. If daily is
# still healthy it never went down; otherwise restart only with no switch evidence, no RUN
# and active factory Bluetooth. Keep intent/TX/RUN, pause updates and return 1 on doubt.
recover_after_stop_failure(){
  _switched=''
  [ ! -e "$TX/journal" ] || _switched='install transaction has started'
  if [ -z "$_switched" ]; then
    for _f in $ITEMS; do
      if [ -e "$TX/old/$_f" ]; then _switched="files already switched ($_f)"; break; fi
    done
  fi
  if [ -n "$_switched" ]; then
    log "cannot auto-restore daily: $_switched; stop recovery intent retained, updates paused"
    pause_autoupdate
    return 1
  fi
  if systemctl is-active --quiet "$DAILY"; then
    if healthy; then
      if rm -rf "$TX" && stop_intent_clear; then
        log "daily remained active and healthy; update aborted; stop recovery intent cleared"
        return 0
      fi
      log "daily is healthy but staged transaction or stop recovery intent could not be cleared"
    else
      log "daily still active but not verified healthy; stop recovery intent retained, updates paused"
    fi
    pause_autoupdate
    return 1
  fi
  _why=''
  if [ -e "$RUN" ]; then _why='run directory still present'; fi
  if [ -z "$_why" ] && ! systemctl is-active --quiet bt.service; then _why='factory bt.service is not active'; fi
  if [ -n "$_why" ]; then
    log "cannot auto-restore daily: $_why; stop recovery intent retained, updates paused"
    pause_autoupdate
    return 1
  fi
  if start_verified; then
    if ! rm -rf "$TX"; then
      log "daily restarted healthy but staged transaction could not be cleared; stop recovery intent retained, updates paused"
      pause_autoupdate
      return 1
    fi
    if stop_intent_clear; then
      log "old daily restarted and verified healthy; stop recovery intent cleared"
      return 0
    fi
    log "daily restarted healthy but stop recovery intent could not be cleared"
  else
    log "old daily restart or health check failed; stop recovery intent retained, updates paused"
  fi
  pause_autoupdate
  return 1
}

healthy(){
  systemctl is-active --quiet "$DAILY" &&
    live_pid hellocar && live_pid consumer && live_pid watch && live_pid bluez &&
    grep -q '"event":"ready"' "$BASE/logs/hellocar.log" 2>/dev/null
}

start_verified(){
  systemctl start "$DAILY" || return 1
  _attempt=0
  while [ "$_attempt" -lt 90 ]; do
    if healthy; then sleep 2; healthy && return 0; fi
    _attempt=$((_attempt+1))
    sleep 1
  done
  return 1
}

stage_package(){
  mkdir -p "$TX/old/scripts" "$TX/old/systemd" "$TX/new/state" || return 1
  # Preserve the real pairing state in place. Avoid generating a second identity.
  [ -s "$BASE/state/identity.json" ] && [ -f "$BASE/hellocar.env" ] || return 1
  cp "$BASE/hellocar.env" "$TX/new/" && touch "$TX/new/state/identity.json" || return 1
  (cd "$_pkg" && HELLOCAR_BASE="$TX/new" sh install.sh) > "$TX/install.log" 2>&1 || return 1
  for _item in $ITEMS; do
    [ -e "$TX/new/$_item" ] && [ -e "$BASE/$_item" ] || return 1
  done
  # Reject releases which visibly drop the idle protocol before stopping daily.
  # This checks packaging; actual readiness is verified after startup.
  if [ "$VER" -ge 23 ]; then
    grep -q 'export HELLOCAR_UPDATE_GATE=' "$TX/new/scripts/hellocar-session.sh" &&
      LC_ALL=C tr '\000' '\n' < "$TX/new/hellocar" | grep -q 'update.request' ||
      { log "missing receiver update gate"; return 1; }
  fi
}

switch_files(){
  for _item in $ITEMS; do
    mv "$BASE/$_item" "$TX/old/$_item" &&
      mv "$TX/new/$_item" "$BASE/$_item" || return 1
  done
}

restore_files(){
  for _item in $ITEMS; do
    [ -e "$TX/old/$_item" ] || continue
    if [ -e "$BASE/$_item" ]; then
      [ ! -e "$TX/new/$_item" ] || return 1
      mv "$BASE/$_item" "$TX/new/$_item" || return 1
    fi
    mv "$TX/old/$_item" "$BASE/$_item" || return 1
  done
  sync
}

rollback(){
  log "rolling back to $_cur"
  if [ "$MODE" = run ]; then
    touch "$BASE/.update-hold" || log "could not persist rollback hold"
  fi
  if [ "$MODE" = legacy ]; then
    touch "$BASE/.update-hold" || log "could not persist rollback hold"
    rm -f "$LEGACY_GATE"
  fi
  if [ "$_started" = 1 ]; then
    if systemctl is-active --quiet "$DAILY" && [ ! -e "$STOP_RECOVERY" ]; then
      stop_intent_write 1 || { log "rollback blocked: cannot record stop recovery intent"; pause_autoupdate; return 1; }
    fi
    if ! stop_verified; then
      log "rollback blocked: cannot verify stop; retained $TX"; pause_autoupdate; return 1
    fi
  fi
  restore_files || { log "rollback restore files failed; retained $TX"; pause_autoupdate; return 1; }
  if [ "$MODE" = migrate ]; then
    rm -rf "$TX"; log "offline rollback complete"; return 0
  fi
  if ! start_verified; then
    log "rollback files restored; old service unhealthy"; pause_autoupdate; return 1
  fi
  rm -rf "$TX"
  stop_intent_clear || log "could not clear stop recovery intent"
  log "rollback verified"
}

offline(){
  [ ! -e "$RUN" ] && [ "$(systemctl is-active "$DAILY" 2>/dev/null)" = inactive ] &&
    systemctl is-active --quiet bt.service &&
    systemctl is-active --quiet er6-update-recover.service
}

# Boot-only prerequisite of both units, before the daily service owns BT.
recover_boot(){
  if [ -e "$STOP_RECOVERY" ] && [ -e "$RUN" ]; then
    pause_autoupdate
    log "boot: stop-recovery intent retained; run directory still present; manual action required"
    return 1
  fi
  [ ! -e "$RUN" ] || return 1
  if [ -s "$BASE/.update-lock/owner" ]; then
    read -r owner boot < "$BASE/.update-lock/owner" || return 1
    if [ "$boot" = "$(cat /proc/sys/kernel/random/boot_id)" ] && kill -0 "$owner" 2>/dev/null; then
      log "live updater; refusing recovery"; return 1
    fi
  fi
  if [ -d "$TX" ]; then
    if [ -f "$TX/journal" ]; then
      read -r prev next < "$TX/journal" || return 1
      case "$prev:$next" in *[!0-9:]*|:*|*:) return 1;; esac
      if [ -f "$TX/reverse" ]; then
        [ "$next" -lt "$prev" ] || return 1
      else
        [ "$next" -gt "$prev" ] || return 1
      fi
      case "$(current_version)" in
        "$prev")
          if [ -e "$TX/legacy" ] || [ -e "$TX/automatic" ]; then touch "$BASE/.update-hold" || return 1; fi
          restore_files || return 1 ;;
        "$next") log "keeping committed version $next" ;;
        *) log "inconsistent version; retained transaction"; return 1 ;;
      esac
      for f in $ITEMS; do [ -e "$BASE/$f" ] || return 1; done
      dest="$BASE/backups/recovered-$prev-$next-$(date +%s)-$$"
      [ ! -e "$dest" ] && mv "$TX" "$dest" && sync || return 1
    else
      # No switch can start until the journal rename is durable.
      # Missing journal plus displaced files is ambiguous. Preserve evidence.
      if [ -d "$TX/old" ] && [ -n "$(find "$TX/old" -type f -print)" ]; then
        log "missing journal with displaced files"; return 1
      fi
      rm -rf "$TX" || return 1
    fi
  fi
  if [ -s "$BASE/.update-lock/installing" ]; then
    read -r owner boot < "$BASE/.update-lock/installing" || return 1
    if [ "$boot" = "$(cat /proc/sys/kernel/random/boot_id)" ] && kill -0 "$owner" 2>/dev/null; then
      return 0
    fi
    rm -f "$BASE/.update-lock/installing" || return 1
  fi
  if [ -d "$BASE/.update-lock" ]; then
    rm -f "$BASE/.update-lock/owner" && rmdir "$BASE/.update-lock" || return 1
  fi
  if [ -e "$STOP_RECOVERY" ]; then
    _sr_why=''
    grep -q '^was_active=1$' "$STOP_RECOVERY" || _sr_why='daily was not active before stop'
    if [ -z "$_sr_why" ] && [ -e "$TX" ]; then _sr_why='unresolved transaction remains'; fi
    if [ -z "$_sr_why" ] && ! grep -q '^state=maybe-stopped$' "$STOP_RECOVERY"; then _sr_why='invalid stop-recovery intent'; fi
    if [ -z "$_sr_why" ] && ! systemctl is-active --quiet bt.service; then _sr_why='factory bt.service is not active'; fi
    if [ -n "$_sr_why" ]; then
      pause_autoupdate
      log "boot: stop-recovery intent retained; unsafe to restart daily ($_sr_why); manual action required"
      return 1
    fi
    if ! pause_autoupdate; then
      log "boot: could not persist update pause; stop-recovery intent retained for manual action"
      return 1
    fi
    if healthy; then
      stop_intent_clear || { log "boot: stop-recovery intent could not be cleared"; return 1; }
      log "boot: daily already healthy; stop-recovery intent cleared; updates remain paused until reviewed"
    else
      systemctl --no-block start "$DAILY" || { log "boot: could not queue daily restart; intent retained"; return 1; }
      log "boot: stop-recovery intent pending; queued daily start; updates paused until healthy and reviewed"
    fi
  fi
  return 0
}

stage_backup(){
  case "$SAVE" in update-from-*|recovered-*) ;; *) return 1;; esac
  case "$SAVE" in *[!0-9a-z-]*) return 1;; esac
  src=$BASE/backups/$SAVE
  [ ! -f "$src/reverse" ] && read -r VER from < "$src/journal" || return 1
  case "$VER" in ''|*[!0-9]*) return 1;; esac
  [ "$from" = "$_cur" ] && [ "$VER" -lt "$_cur" ] || return 1
  mkdir -p "$TX/old/scripts" "$TX/old/systemd" "$TX/new" || return 1
  for item in $ITEMS; do
    [ -e "$src/old/$item" ] && [ -e "$BASE/$item" ] || return 1
  done
  [ "$(cat "$src/previous-version" 2>/dev/null)" = "$VER" ] || return 1
  cp -p "$src/previous-version" "$TX/version" &&
    cp -a "$src/old/." "$TX/new/" && touch "$TX/reverse"
}

stage_selected(){
  if [ "$MODE" = rollback ]; then stage_backup; else stage_package; fi
}

activate(){
  [ ! -e "$TX" ] || { log "unresolved transaction: $TX"; return 1; }
  [ ! -e "$STOP_RECOVERY" ] || { log "pending stop-recovery intent: $STOP_RECOVERY"; return 1; }
  mkdir -p "$BASE/backups" && mkdir "$TX" || return 1
  if ! cp -p "$VERSION_FILE" "$TX/previous-version" || ! stage_selected; then
    log "staging failed; live installation unchanged"; rm -rf "$TX"; return 1
  fi
  if [ "$MODE" = legacy ]; then
    legacy_source && [ "$LEGACY_TARGET" = "$VER" ] && offline && [ ! -e "$BASE/.update-hold" ] &&
      touch "$TX/legacy" || { log "legacy: preconditions changed"; rm -rf "$TX"; return 1; }
  elif [ "$MODE" = migrate ]; then
    offline || { log "migration requires offline daily and restored Bluetooth"; rm -rf "$TX"; return 1; }
  elif update_blocked; then
    log "deferred: no idle confirmation"; rm -rf "$TX"
    [ "$MODE" != rollback ]; return $?
  fi
  if [ "$MODE" = run ]; then
    touch "$TX/automatic" || { rm -rf "$TX"; return 1; }
  fi
  if [ "$MODE" = rollback ]; then
    touch "$BASE/.update-hold" || { rm -rf "$TX"; return 1; }
  fi
  if [ "$MODE" != migrate ] && [ "$MODE" != legacy ]; then
    _stop_was=0
    if systemctl is-active --quiet "$DAILY"; then _stop_was=1; fi
    if [ "$_stop_was" = 1 ]; then
      stop_intent_write 1 || { log "cannot record stop-recovery intent; refusing to stop daily"; rm -rf "$TX"; return 1; }
    fi
    if ! stop_verified; then
      log "stop or factory Bluetooth recovery failed; no files switched"
      if [ "$_stop_was" = 1 ]; then
        recover_after_stop_failure
      else
        rm -rf "$TX"
      fi
      return 1
    fi
  fi
  if ! { printf '%s %s\n' "$_cur" "$VER" > "$TX/journal.tmp" &&
    mv "$TX/journal.tmp" "$TX/journal" && sync; }; then
    log "journal write failed after stop; stop-recovery intent retained"
    pause_autoupdate
    return 1
  fi
  screen_show "$SCREEN_UPDATING"
  _started=0
  if switch_files; then
    if [ "$MODE" = legacy ]; then
      if ! rm -f "$LEGACY_GATE"; then rollback; return 1; fi
    fi
    _started=1
    if start_verified && { [ "$MODE" = rollback ] || printf '%s\n' "$VER" > "$TX/version"; } && sync && mv "$TX/version" "$VERSION_FILE"; then
      sync || { log "commit sync failed; retained transaction"; return 1; }
      _bk=$BASE/backups/update-from-$_cur-$(date +%s)-$$
      if [ -e "$_bk" ]; then log "backup name conflict; retained $TX"; return 1; fi
      mv "$TX" "$_bk" || log "backup retained at $TX; check before next update"
      log "installed version $VER; startup verified"
      stop_intent_clear || log "could not clear stop-recovery intent after success"
      return 0
    fi
    log "startup or version commit failed"
  else
    log "switch failed"
  fi
  rollback || log "manual recovery required: $TX"
  return 1
}
# fetch_manifest OUT — downloads update.json and fills VER/TAG/URL/SHA/SIZE.
fetch_manifest(){
  [ -n "${HELLOCAR_AB_TRUST:-}" ] || return 1
  _out=$1
  if [ -n "${HELLOCAR_AB_TRUST:-}" ]; then
    case "$URL" in https://*) ;; *) return 1;; esac
  fi
  _tool=$(fetch "$URL" "$_out" 60) || return 1
  if [ -n "${HELLOCAR_AB_TRUST:-}" ]; then
    fetch "$URL.sig" "$_out.sig" 20 >/dev/null &&
      openssl dgst -sha256 -verify "$HELLOCAR_AB_TRUST/application.pub" \
        -signature "$_out.sig" "$_out" >/dev/null 2>&1 ||
      { log "application signature rejected"; return 1; }
  fi
  log "manifest fetched via $_tool"
  VER=$(jnum version "$_out"); TAG=$(jstr tag "$_out"); PURL=$(jstr url "$_out")
  SHA=$(jstr sha256 "$_out"); SIZE=$(jnum size "$_out")
  case "$VER" in ''|*[!0-9]*) log "manifest invalid: version"; return 1 ;; esac
  case "$SIZE" in ''|*[!0-9]*) log "manifest invalid: size"; return 1 ;; esac
  case "$SHA" in *[!0-9a-f]*) log "manifest invalid: sha256"; return 1 ;; esac
  [ ${#SHA} -eq 64 ] || { log "manifest invalid: sha256"; return 1; }
  case "$PURL" in https://*) : ;; *) log "manifest invalid: url"; return 1 ;; esac
  return 0
}

do_check(){
  mkdir -p "$WORK" || { log "cannot create $WORK"; exit 1; }
  fetch_manifest "$WORK/update.json" || { log "check failed: manifest unavailable ($URL)"; exit 1; }
  _cur=$(current_version)
  log "current=$_cur latest=$VER tag=$TAG size=$SIZE"
  if [ "$VER" -gt "$_cur" ]; then log "update available"; else log "up to date"; fi
  exit 0
}

do_download(){
  rotate_log
  log "download start"
  mkdir -p "$WORK" || { log "cannot create $WORK"; exit 1; }
  if ! fetch_manifest "$WORK/update.json"; then
    log "download: manifest unavailable ($URL)"; exit 1
  fi
  _cur=$(current_version)
  log "current=$_cur latest=$VER tag=$TAG"
  if [ "$VER" -le "$_cur" ]; then log "up to date (current=$_cur)"; exit 0; fi
  _tool=$(fetch "$PURL" "$WORK/pkg.tar.gz" 600) || { log "package download failed"; exit 1; }
  log "package downloaded via $_tool"
  _gsz=$(wc -c < "$WORK/pkg.tar.gz" 2>/dev/null | tr -d ' ')
  if [ "$_gsz" != "$SIZE" ]; then log "size mismatch: got=$_gsz want=$SIZE; abort"; rm -f "$WORK/pkg.tar.gz" "$WORK/pkg.meta"; exit 1; fi
  _gsha=$(sha256sum "$WORK/pkg.tar.gz" 2>/dev/null | awk '{print $1}')
  if [ "$_gsha" != "$SHA" ]; then log "sha256 mismatch: got=$_gsha want=$SHA; abort"; rm -f "$WORK/pkg.tar.gz" "$WORK/pkg.meta"; exit 1; fi
  log "package verified (size=$SIZE sha256 ok)"
  printf 'VER=%s\nTAG=%s\nSHA=%s\nSIZE=%s\n' "$VER" "$TAG" "$SHA" "$SIZE" > "$WORK/pkg.meta"
  log "downloaded version $VER tag=$TAG (ready to install)"
  exit 0
}

# Install the already-downloaded, verified package in $WORK (uses VER/TAG/SHA/SIZE from the
# caller). Returns 0 on success (or deferred/up-to-date), 1 on failure.
_install_verified(){
  _cur=$(current_version)
  if [ "$VER" -le "$_cur" ]; then log "already at version $_cur (latest=$VER)"; return 0; fi
  rm -rf "$WORK/x"; mkdir -p "$WORK/x" || { log "cannot create $WORK/x"; return 1; }
  if ! gunzip -c "$WORK/pkg.tar.gz" | tar xf - -C "$WORK/x"; then
    log "extract failed; abort"; rm -rf "$WORK/x"; return 1
  fi
  _pkg=$WORK/x/er6-hellocar-m3
  if [ ! -f "$_pkg/install.sh" ]; then log "unexpected package layout (no $_pkg/install.sh); abort"; rm -rf "$WORK/x"; return 1; fi
  if [ "$MODE" = legacy ] && [ "$VER" = 22 ]; then
    # Published v22 has CRLF in these three text files. Never alter the archive.
    # Both published ARM binaries require GLIBC_2.39, missing in v22's own
    # sysroot. Use only the pinned rebuilds from the same v22 sources.
    for bin in hellocar hicar-consumer; do
      case "$bin" in
        hellocar) want=5639ccc663788029136f2a4ee320d65c6516181fae9c81bfbd9b2dc52ce4c3f5 ;;
        hicar-consumer) want=d99e69e9c50561893b2c1e529cb4e35baa4653cdf290c3e88d24063435f1cf66 ;;
      esac
      cp "$BASE/compat-v22/$bin" "$_pkg/files/$bin" &&
        [ "$(sha256sum < "$_pkg/files/$bin" | awk '{print $1}')" = "$want" ] ||
        { log "legacy: invalid v22 compatibility binary $bin"; return 1; }
    done
    log "legacy: v22 ARM compatibility build verified"
    for rel in install.sh files/scripts/hellocar-session.sh files/scripts/hellocar.env.sample; do
      path=$_pkg/$rel
      [ -f "$path" ] && [ ! -L "$path" ] &&
        sed "s/$(printf '\r')\$//" "$path" > "$path.lf" &&
        sh -n "$path.lf" && mv "$path.lf" "$path" ||
        { log "legacy: failed to normalize $rel"; return 1; }
    done
  fi
  activate
  _rc=$?
  rm -rf "$WORK/x"
  return "$_rc"
}

do_install(){
  [ -n "${HELLOCAR_AB_TRUST:-}" ] || exit 1
  rotate_log
  log "install start"
  # With A/B enabled a cached package also needs a current signed authorization.
  if [ -n "${HELLOCAR_AB_TRUST:-}" ]; then
    fetch_manifest "$WORK/update.json" || exit 1
    approved="$VER:$SHA:$SIZE"
  fi
  if [ ! -f "$WORK/pkg.meta" ]; then log "install: no downloaded package (run download first)"; exit 1; fi
  VER=""; TAG=""; SHA=""; SIZE=""
  VER=$(sed -n 's/^VER=//p' "$WORK/pkg.meta")
  SHA=$(sed -n 's/^SHA=//p' "$WORK/pkg.meta")
  SIZE=$(sed -n 's/^SIZE=//p' "$WORK/pkg.meta")
  if [ -n "${HELLOCAR_AB_TRUST:-}" ] && [ "$approved" != "$VER:$SHA:$SIZE" ]; then
    log "cached package does not match signed manifest"; exit 1
  fi
  case "$VER" in ''|*[!0-9]*) exit 1;; esac
  if [ -z "$VER" ] || [ -z "$SHA" ] || [ -z "$SIZE" ]; then log "install: bad $WORK/pkg.meta (run download again)"; exit 1; fi
  if [ ! -f "$WORK/pkg.tar.gz" ]; then log "install: package file missing (run download again)"; exit 1; fi
  _gsz=$(wc -c < "$WORK/pkg.tar.gz" 2>/dev/null | tr -d ' ')
  if [ "$_gsz" != "$SIZE" ]; then log "install: size mismatch: got=$_gsz want=$SIZE (run download again)"; exit 1; fi
  _gsha=$(sha256sum "$WORK/pkg.tar.gz" 2>/dev/null | awk '{print $1}')
  if [ "$_gsha" != "$SHA" ]; then log "install: sha256 mismatch (run download again)"; exit 1; fi
  _install_verified; exit $?
}

# v17 and v22 have no idle handshake. Only install a pinned package while
# daily is inactive. During a live session we can download but never stop it.
LEGACY_GATE=$BASE/.legacy-start-pending
legacy_source(){
  [ "$(cat "$AUTOUPDATE_VERSION_FILE" 2>/dev/null)" = "$ENGINE_VERSION" ] || return 1
  case "$(current_version)" in 17|22) ;; *) return 1;; esac
  [ -f "$BASE/hellocar" ] && [ -f "$BASE/hicar-consumer" ] || return 1
  _rx=$(sha256sum < "$BASE/hellocar" | awk '{print $1}')
  _consumer=$(sha256sum < "$BASE/hicar-consumer" | awk '{print $1}')
  case "$(current_version):$_rx:$_consumer" in
    17:e5332d33b06cd4d5739003fc86ce86370c57e81e53441510df8ece48486319dd:34f7315a0a3a2b05dc9f2626adfbc3ed272ddbcbf92f5aae1de015f43b851e3d)
      LEGACY_TARGET=22
      LEGACY_SIZE=13357660
      LEGACY_SHA=578a8b05e85c09dac90341ce94d8870718321d245e07623f46ebf63502b84cfb
      LEGACY_URL=https://gitee.com/lf5949/er6car/releases/download/v22/er6-hellocar-m3-20261222v22.tar.gz ;;
    22:42d4fd7346f5fcfc7f3fa2537e29253c15a776e8dd55c884852c648dba6ad29c:a33ca5ace554f4c37e4ab2c6ae30b5e2d130eea60298bea6ec57b553ffb2f5e9|\
    22:5639ccc663788029136f2a4ee320d65c6516181fae9c81bfbd9b2dc52ce4c3f5:d99e69e9c50561893b2c1e529cb4e35baa4653cdf290c3e88d24063435f1cf66)
      LEGACY_TARGET=23
      LEGACY_SIZE=13277754
      LEGACY_SHA=c5c05271c64a207a60e59240b67b065b0d9cfc5736fc5dd89dc2ac3aa730ee2d
      LEGACY_URL=https://gitee.com/lf5949/er6car/releases/download/v23/er6-hellocar-m3-v23.tar.gz ;;
    *) return 1 ;;
  esac
  LEGACY_CACHE=$BASE/.legacy-v$LEGACY_TARGET.tar.gz
}
legacy_valid(){
  [ -f "$1" ] && [ "$(wc -c < "$1" | tr -d ' ')" = "$LEGACY_SIZE" ] &&
    [ "$(sha256sum < "$1" | awk '{print $1}')" = "$LEGACY_SHA" ]
}
legacy_queue(){
  [ ! -e "$BASE/.update-hold" ] && legacy_source || return 0
  systemctl --no-block start "$UNIT_SERVICE" || log "initial check deferred to timer"
}
legacy_boot(){
  rm -f "$LEGACY_GATE" || return 1
  if [ ! -e "$BASE/.update-hold" ] && legacy_source && legacy_valid "$LEGACY_CACHE"; then
    # Skip the initial daily job only if there is a complete verified local copy.
    touch "$LEGACY_GATE" || return 1
    systemctl --no-block start "$UNIT_SERVICE" || rm -f "$LEGACY_GATE"
  fi
  return 0
}
legacy_cleanup(){
  if [ -e "$LEGACY_GATE" ] && [ ! -d "$TX" ]; then
    rm -f "$LEGACY_GATE"
    systemctl --no-block start "$DAILY" || log "daily restart failed"
  fi
}
legacy_run(){
  legacy_source || { log "legacy: unknown build or updater; no changes"; return 1; }
  [ ! -e "$TX" ] || { log "legacy: pending recovery"; return 1; }
  if ! legacy_valid "$LEGACY_CACHE"; then
    [ ! -e "$LEGACY_GATE" ] || return 1
    fetch_manifest "$WORK/update.json" || { log "legacy: offline; timer will retry"; return 1; }
    if [ "$VER" -lt "$LEGACY_TARGET" ]; then
      log "legacy: no newer release"; return 0
    elif [ "$VER" -gt "$LEGACY_TARGET" ] && [ "$TAG" = "v$VER" ] && [ "$PURL" != "$LEGACY_URL" ]; then
      log "legacy: latest v$VER; taking pinned v$LEGACY_TARGET first"
    elif [ "$VER" != "$LEGACY_TARGET" ] || [ "$SHA" != "$LEGACY_SHA" ] ||
         [ "$SIZE" != "$LEGACY_SIZE" ] || [ "$PURL" != "$LEGACY_URL" ]; then
      log "legacy: expected pinned v$LEGACY_TARGET manifest; rejected"; return 1
    fi
    if ! fetch "$LEGACY_URL" "$LEGACY_CACHE.part" 480 >/dev/null || ! legacy_valid "$LEGACY_CACHE.part"; then
      rm -f "$LEGACY_CACHE.part"; log "legacy: incomplete or invalid download"; return 1
    fi
    mv "$LEGACY_CACHE.part" "$LEGACY_CACHE" && sync || return 1
  fi
  if [ -e "$LEGACY_GATE" ]; then
    tries=0
    while ! offline && [ "$tries" -lt 30 ]; do sleep 1; tries=$((tries+1)); done
  fi
  if ! offline; then log "legacy: cached v$LEGACY_TARGET; waiting for inactive daily and factory Bluetooth"; return 0; fi
  touch "$LEGACY_GATE" || return 1
  MODE=legacy
  TAG=v$LEGACY_TARGET
  VER=$LEGACY_TARGET
  cp "$LEGACY_CACHE" "$WORK/pkg.tar.gz" && legacy_valid "$WORK/pkg.tar.gz" || return 1
  _install_verified || return 1
  [ "$(current_version)" = "$LEGACY_TARGET" ] || return 1
  rm -f "$LEGACY_CACHE"
  screen_show "$SCREEN_UPDATED"
  sleep 10
  return 0
}

do_run(){
  if [ -n "${ER6_STARTED:-}" ]; then
    printf '%s\n' "$ENGINE_VERSION" > "$ER6_STARTED" || exit 125
  fi
  if [ -e "$STOP_RECOVERY" ]; then
    if [ -e "$TX" ] || ! healthy; then log "pending stop-recovery intent; transaction remains or daily not healthy; manual recovery required"; exit 1; fi
    stop_intent_clear || { log "could not clear stop-recovery intent"; exit 1; }
    log "daily healthy; stop-recovery intent cleared"
  fi
  if [ -f "$BASE/.update-hold" ]; then log "automatic updates paused after rollback"; exit 0; fi
  rotate_log
  log "run start (signed engine v9)"
  mkdir -p "$WORK" || { log "cannot create $WORK"; exit 1; }
  case "$(current_version)" in
    17|22) legacy_run; exit $? ;;
    0) log "missing or invalid application VERSION"; exit 1 ;;
  esac
  if ! fetch_manifest "$WORK/update.json"; then
    log "run: manifest unavailable ($URL); will retry on next timer run"
    exit 1
  fi
  _cur=$(current_version)
  log "current=$_cur latest=$VER tag=$TAG"
  if [ "$VER" -le "$_cur" ]; then log "up to date (current=$_cur)"; exit 0; fi
  if update_blocked; then log "deferred: HiCar session active ($RUN present); next run retries"; exit 0; fi
  rm -f "$RUN/update.request"
  _tool=$(fetch "$PURL" "$WORK/pkg.tar.gz" 600) || { log "package download failed"; screen_stop; exit 1; }
  log "package downloaded via $_tool"
  _gsz=$(wc -c < "$WORK/pkg.tar.gz" 2>/dev/null | tr -d ' ')
  if [ "$_gsz" != "$SIZE" ]; then log "size mismatch: got=$_gsz want=$SIZE; abort"; rm -f "$WORK/pkg.tar.gz"; screen_stop; exit 1; fi
  _gsha=$(sha256sum "$WORK/pkg.tar.gz" 2>/dev/null | awk '{print $1}')
  if [ "$_gsha" != "$SHA" ]; then log "sha256 mismatch: got=$_gsha want=$SHA; abort"; rm -f "$WORK/pkg.tar.gz"; screen_stop; exit 1; fi
  log "package verified (size=$SIZE sha256 ok)"
  if _install_verified; then
    if [ "$(current_version)" = "$VER" ]; then
      screen_show "$SCREEN_UPDATED"
      sleep 10
    fi
  else
    exit 1
  fi
  screen_stop
  exit 0
}

RECOVERY=er6-update-recover.service
DROP=10-recovery.conf
UNITS="$RECOVERY $DAILY.d/$DROP $UNIT_SERVICE.d/$DROP $UNIT_SERVICE $UNIT_TIMER"

# Restore all unit files from backup, undo services started/enabled by this attempt, reload and verify.
# Uses _t_* globals set by do_install_timer. Returns 0 only when every recovery step verified.
timer_units_rollback(){
  _rb_ok=1
  if [ "$_t_started_timer" = 1 ] && [ "$_t_had_timer_active" = 0 ]; then
    systemctl stop "$UNIT_TIMER" || { log "timer rollback: stop timer failed"; _rb_ok=0; }
  fi
  if [ "$_t_enabled_timer" = 1 ] && [ "$_t_had_timer_enabled" = 0 ]; then
    systemctl disable "$UNIT_TIMER" || { log "timer rollback: disable timer failed"; _rb_ok=0; }
  fi
  if [ "$_t_started_recovery" = 1 ] && [ "$_t_had_recovery_active" = 0 ]; then
    systemctl stop "$RECOVERY" || { log "timer rollback: stop recovery failed"; _rb_ok=0; }
  fi
  for u in $UNITS; do
    if [ -f "$_t_bk/old/$u" ]; then
      mkdir -p "$SYSTEMD_DIR/$(dirname "$u")" || _rb_ok=0
      if cp -p "$_t_bk/old/$u" "$SYSTEMD_DIR/$u.tmp" &&
         cmp -s "$_t_bk/old/$u" "$SYSTEMD_DIR/$u.tmp" &&
         mv -f "$SYSTEMD_DIR/$u.tmp" "$SYSTEMD_DIR/$u" &&
         cmp -s "$_t_bk/old/$u" "$SYSTEMD_DIR/$u"; then :; else
        log "timer rollback: restore failed for unit $u"; _rb_ok=0
      fi
    else
      rm -f "$SYSTEMD_DIR/$u" "$SYSTEMD_DIR/$u.tmp" || _rb_ok=0
      { [ ! -e "$SYSTEMD_DIR/$u" ] && [ ! -L "$SYSTEMD_DIR/$u" ]; } || { log "timer rollback: could not remove new unit $u"; _rb_ok=0; }
    fi
  done
  for u in $UNITS; do rm -f "$SYSTEMD_DIR/$u.tmp" || _rb_ok=0; done
  sync || { log "timer rollback: sync failed"; _rb_ok=0; }
  systemctl daemon-reload || { log "timer rollback: daemon-reload failed"; _rb_ok=0; }
  for u in $UNITS; do
    if [ -f "$_t_bk/old/$u" ]; then
      cmp -s "$_t_bk/old/$u" "$SYSTEMD_DIR/$u" || { log "timer rollback: restored content mismatch for unit $u"; _rb_ok=0; }
    elif [ -e "$SYSTEMD_DIR/$u" ] || [ -L "$SYSTEMD_DIR/$u" ]; then
      log "timer rollback: originally absent unit $u is present"; _rb_ok=0
    fi
  done
  if [ "$_t_had_recovery_active" = 0 ]; then systemctl is-active --quiet "$RECOVERY" && { log "timer rollback: recovery still active"; _rb_ok=0; }; else systemctl is-active --quiet "$RECOVERY" || { log "timer rollback: recovery not active as before"; _rb_ok=0; }; fi
  if [ "$_t_had_timer_active" = 0 ]; then systemctl is-active --quiet "$UNIT_TIMER" && { log "timer rollback: timer still active"; _rb_ok=0; }; else systemctl is-active --quiet "$UNIT_TIMER" || { log "timer rollback: timer not active as before"; _rb_ok=0; }; fi
  if [ "$_t_had_timer_enabled" = 0 ]; then systemctl is-enabled --quiet "$UNIT_TIMER" >/dev/null 2>&1 && { log "timer rollback: timer still enabled"; _rb_ok=0; }; else systemctl is-enabled --quiet "$UNIT_TIMER" >/dev/null 2>&1 || { log "timer rollback: timer not enabled as before"; _rb_ok=0; }; fi
  if [ "$_rb_ok" = 1 ]; then
    log "previous unit files restored; daemon-reload and service state verified; backup $_t_bk"
    return 0
  fi
  if pause_autoupdate; then
    log "ROLLBACK FAILED: backup retained at $_t_bk; automatic updates paused (.update-hold); manual recovery required"
  else
    log "ROLLBACK FAILED: backup retained at $_t_bk; update hold could not be written; manual recovery required"
  fi
  return 1
}

do_install_timer(){
  [ "$(id -u)" = 0 ] || exit 2
  [ ! -e "$RUN" ] && [ ! -e "$TX" ] || { log "offline installation required"; exit 1; }
  for u in $UNITS; do
    [ -s "$BASE/systemd/$u" ] || { log "missing unit $u"; exit 1; }
  done
  bk="$BASE/backups/systemd-$(date +%s)-$$"
  mkdir -p "$BASE/backups" || exit 1
  mkdir "$bk" || { log "cannot create backup dir $bk"; exit 1; }
  mkdir -p "$bk/new" "$bk/old" || exit 1
  # 1) stage and verify every new unit before touching live systemd files.
  for u in $UNITS; do
    mkdir -p "$bk/new/$(dirname "$u")" || { log "stage dir failed: $u; live units unchanged"; exit 1; }
    if ! { cp "$BASE/systemd/$u" "$bk/new/$u" && chmod 644 "$bk/new/$u" && cmp -s "$BASE/systemd/$u" "$bk/new/$u"; }; then
      log "stage failed: $u; live units unchanged; partial staging $bk"; exit 1
    fi
  done
  # 2) back up every existing unit and remember which paths were absent originally.
  : > "$bk/present" && : > "$bk/absent" || { log "cannot write backup manifest; live units unchanged"; exit 1; }
  for u in $UNITS; do
    if [ -e "$SYSTEMD_DIR/$u" ]; then
      if [ -f "$SYSTEMD_DIR/$u" ] && mkdir -p "$bk/old/$(dirname "$u")" && cp -p "$SYSTEMD_DIR/$u" "$bk/old/$u" && cmp -s "$SYSTEMD_DIR/$u" "$bk/old/$u" && printf '%s\n' "$u" >> "$bk/present"; then :; else
        log "backup failed: $u; live units unchanged"; exit 1
      fi
    else
      printf '%s\n' "$u" >> "$bk/absent" || { log "backup manifest write failed; live units unchanged"; exit 1; }
    fi
  done
  sync || { log "sync before unit replacement failed; live units unchanged"; exit 1; }
  _t_bk=$bk
  _t_had_recovery_active=0; systemctl is-active --quiet "$RECOVERY" && _t_had_recovery_active=1
  _t_had_timer_active=0; systemctl is-active --quiet "$UNIT_TIMER" && _t_had_timer_active=1
  _t_had_timer_enabled=0; systemctl is-enabled --quiet "$UNIT_TIMER" >/dev/null 2>&1 && _t_had_timer_enabled=1
  _t_started_recovery=0; _t_enabled_timer=0; _t_started_timer=0
  for u in $UNITS; do
    if ! { mkdir -p "$SYSTEMD_DIR/$(dirname "$u")" && cp "$bk/new/$u" "$SYSTEMD_DIR/$u.tmp" && chmod 644 "$SYSTEMD_DIR/$u.tmp" && cmp -s "$bk/new/$u" "$SYSTEMD_DIR/$u.tmp" && mv -f "$SYSTEMD_DIR/$u.tmp" "$SYSTEMD_DIR/$u" && cmp -s "$bk/new/$u" "$SYSTEMD_DIR/$u"; }; then
      log "unit replacement or verification failed at $u; restoring backup $bk"
      timer_units_rollback; exit 1
    fi
  done
  if ! sync; then log "sync after unit replacement failed; restoring backup $bk"; timer_units_rollback; exit 1; fi
  if ! systemctl daemon-reload; then log "daemon-reload failed after unit replacement; restoring backup $bk"; timer_units_rollback; exit 1; fi
  # Mark each attempted side effect before the call: a failed systemctl may still have changed state.
  _t_started_recovery=1
  if ! systemctl start "$RECOVERY"; then log "start $RECOVERY failed; restoring backup $bk"; timer_units_rollback; exit 1; fi
  if ! systemctl is-active --quiet "$RECOVERY"; then log "$RECOVERY not active after start; restoring backup $bk"; timer_units_rollback; exit 1; fi
  _t_enabled_timer=1
  if ! systemctl enable "$UNIT_TIMER"; then log "enable $UNIT_TIMER failed; restoring backup $bk"; timer_units_rollback; exit 1; fi
  _t_started_timer=1
  if ! systemctl start "$UNIT_TIMER"; then log "start $UNIT_TIMER failed; restoring backup $bk"; timer_units_rollback; exit 1; fi
  if ! systemctl is-active --quiet "$UNIT_TIMER"; then log "$UNIT_TIMER not active after start; restoring backup $bk"; timer_units_rollback; exit 1; fi
  log "recovery ready and timer active; previous unit backup $bk"
}

do_uninstall_timer(){
  [ "$(id -u)" = 0 ] && [ ! -e "$TX" ] || exit 1
  systemctl stop "$UNIT_TIMER" && systemctl disable "$UNIT_TIMER" || exit 1
  # Keep daily's boot prerequisite even when automatic updates are off.
  rm -f "$SYSTEMD_DIR/$UNIT_TIMER" "$SYSTEMD_DIR/$UNIT_SERVICE" "$SYSTEMD_DIR/$UNIT_SERVICE.d/$DROP" || exit 1
  systemctl daemon-reload || exit 1
  log "timer removed; daily recovery retained"
}

do_status(){
  [ ! -f "$BASE/.update-hold" ] || log "automatic updates paused after rollback"
  log "current Hellocar version: $(current_version) ($VERSION_FILE)"
  log "autoupdater version: $(cat "$AUTOUPDATE_VERSION_FILE" 2>/dev/null || echo unknown)"
  log "update url: $URL"
  if have systemctl; then
    log "timer enabled: $(systemctl is-enabled "$UNIT_TIMER" 2>&1)"
    log "timer active: $(systemctl is-active "$UNIT_TIMER" 2>&1)"
  fi
  [ -f "$LOGF" ] && { echo "--- autoupdate.log (tail)"; tail -8 "$LOGF"; }
  exit 0
}

MODE=${1:-}
case "$MODE" in
  ab-probe)
    for fn in recover_boot activate restore_files rollback do_run fetch_manifest; do
      command -v "$fn" >/dev/null || exit 1
    done
    [ "$(printf '"version": 42\n' | jnum version /dev/stdin)" = 42 ] || exit 1
    [ -d "$BASE/scripts" ] && [ -w "$BASE" ] || exit 1
    printf 'ER6-READY %s\n' "$ENGINE_VERSION"; exit 0 ;;
  legacy-queue) legacy_queue; exit $? ;;
  legacy-source) legacy_source; exit $? ;;
  recover-boot)
    recover_boot || exit 1
    case "$(current_version)" in
      22) rm -f "$BASE/.legacy-v22.tar.gz" ;;
      23) rm -f "$BASE/.legacy-v23.tar.gz" ;;
    esac
    if [ ! -e "$BASE/.update-lock/installing" ]; then legacy_boot || exit 1; fi
    exit 0 ;;
  check|download|install|run|migrate|rollback|resume)
    mkdir "$BASE/.update-lock" 2>/dev/null || { log "busy or stale update lock"; exit 1; }
    trap 'screen_stop; if [ "$MODE" = run ] || [ "$MODE" = legacy ]; then legacy_cleanup; fi; rm -f "$BASE/.update-lock/owner"; rmdir "$BASE/.update-lock"' 0
    echo "$$ $(cat /proc/sys/kernel/random/boot_id)" > "$BASE/.update-lock/owner" || exit 1
    trap 'exit 1' 1 2 15
    ;;
esac
case "${1:-}" in
  check) do_check ;;
  download) do_download ;;
  install) do_install ;;
  resume)
    if [ -e "$STOP_RECOVERY" ]; then
      if [ -e "$TX" ] || ! healthy; then log "cannot resume: stop-recovery intent pending and transaction remains or daily is not healthy"; exit 1; fi
      stop_intent_clear || exit 1
    fi
    rm -f "$BASE/.update-hold"; exit $? ;;
  rollback) [ "$#" = 2 ] || exit 2; SAVE=$2; _cur=$(current_version); activate; exit $? ;;
  migrate) offline && do_install; exit 1 ;;
  run) do_run ;;
  install-timer) do_install_timer ;;
  uninstall-timer) do_uninstall_timer ;;
  status) do_status ;;
  *) echo "usage: er6-autoupdate.sh check|download|install|run|migrate|rollback NAME|resume|recover-boot|install-timer|uninstall-timer|status"; exit 2 ;;
esac
