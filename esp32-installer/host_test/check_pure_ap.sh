#!/usr/bin/env bash
# Static guards: pure AP, no voice/I2S/NVS/STA; only the minimal GET-only diagnostics web server.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
MAIN="$ROOT/main/main.c"
CMAKE="$ROOT/main/CMakeLists.txt"
fail=0
for pat in 'wifi_secret' 'STA_SSID_DEFAULT' 'STA_PASS_DEFAULT' 'WIFI_MODE_APSTA' 'WIFI_IF_STA' 'esp_wifi_connect' 'esp_wifi_disconnect' 'esp_netif_create_default_wifi_sta' 's_sta_' 'sta_retry' 'nvs_flash_init' 'nvs_flash_erase' 'nvs_open' 'nvs_set_str' 'nvs_get_str' 'nvs_load_sta' 'nvs_save_sta' 'nvs_save_car_ip' 's_car_ip_hint' '/api/carip' 'OP_WIFI_CONFIG' 'OP_CARIP' 'OP_RECONNECT' 'op_try_begin_reconnect' 'REMOTE_UNKNOWN' 'REMOTE_VERIFY' 'esp_http_server' 'httpd_req' 'httpd_start' 'httpd_register' 'h_index' 'h_status' 'h_action' 'h_log' 'h_devlog' 'devlog_vprintf' 's_devlog' 'status_cache' 's_cache_' 's_action_q' 'car_action' 'i2s_' 'audio_init' 'audio_task' 'prompt_post' 'PROMPT_' 'snd_' 'index_html' 'driver/i2s_std.h' 'EMBED_FILES'; do
  if grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c still contains: $pat"; fail=1; fi
done
if grep -nE -- '/api/sta([^t]|$)' "$MAIN" >/dev/null; then echo 'FAIL main.c still contains: /api/sta'; fail=1; fi
for pat in 'WIFI_MODE_AP' 'WIFI_IF_AP' 'esp_netif_create_default_wifi_ap' 'ER6-Setup' '192.168.4.1' 'led_task' 'installer_task' 'er6_log_esp_start_console'; do
  if ! grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c missing required marker: $pat"; fail=1; fi
done
# Unified install-entry state machine / single gate structural guards.
for pat in 'install_entry_classify' 'install_entry_execution_gate_eval' 'ENTRY_PROBE_CMD' 'ER6_ENTRY_STATE=' 'ER6_ENTRY_DECISION=' '暂不支持首次安装' 'SKIP_HEALTHY' 'BLOCKED_CONFIG_MISMATCH' 'BLOCKED_VERSION_UNKNOWN' 'BLOCKED_INCOMPLETE' 'BLOCKED_UPGRADING' 'BLOCKED_TIMEOUT_UNCONFIRMED'; do
  if ! grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c missing entry-state marker: $pat"; fail=1; fi
done
if [ "$(grep -cF 'result = install_autoupdate(s);' "$MAIN")" -ne 1 ]; then
  echo 'FAIL main.c must have exactly one install_autoupdate call site (behind the unified gate)'; fail=1
fi
if ! grep -nF 'ENTRY_GATE_PASS' "$MAIN" >/dev/null; then echo 'FAIL main.c missing ENTRY_GATE_PASS decision marker'; fail=1; fi
# Unified strict acceptance, UNKNOWN isolation and LED semantics guards (2026-12-23).
for pat in 'install_acceptance_eval' 'install_state_hold' 'install_state_signal_log' 'LED_ISOLATED' 'led_publish(LED_DONE)' 'GREEN_SOLID' 'RED_SOLID' 'GREEN_BLINK' 'RED_BLINK' 'ER6_SIGNAL state=%s led=%s manual=%s' 'manual=%s' 'led=%s' 'phase=%s' 'TX_PENDING' 'TX_LOCK' 'BT_ACTIVE' 'led-success'; do
  if ! grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c missing acceptance/LED guard: $pat"; fail=1; fi
done
if grep -nF 'done_cleared' "$MAIN" >/dev/null; then echo 'FAIL main.c still clears LED after success (old DONE=off semantics)'; fail=1; fi
if [ "$(grep -cF 'install_acceptance_eval(' "$MAIN")" -lt 3 ]; then echo 'FAIL main.c post-install and recovery must both call install_acceptance_eval()'; fail=1; fi
if [ "$(grep -cF 'led_publish(LED_DONE) != ESP_OK' "$MAIN")" -ne 1 ]; then echo 'FAIL main.c success path must gate on a working solid-green LED frame'; fail=1; fi
# Install-gate removal (2026-12-24): the manufacturer-authorization / signed-manifest /
# target+transaction-binding gates are removed and must not come back; the success
# publication order (durable NORMAL seal before GREEN_SOLID) is kept.
for pat in 'BLOCKED_AUTHORIZATION_UNVERIFIED' 'BLOCKED_INTEGRITY_UNVERIFIED' 'install_authorization_eval' 'install_signed_manifest_eval' 'install_acceptance_positive_gate_eval' 'ER6_TXN_BINDING' 'install_txn_new' 'er6_log_esp_previous_unknown_binding' 'ER6_AUTH_EVIDENCE=' 'ER6_INTEGRITY_EVIDENCE=' 's_vendor_auth_evidence' 's_integrity_evidence' 'esp_random.h' '.er6-installer-txn' 'p TXN'; do
  if grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c still contains removed install-gate symbol: $pat"; fail=1; fi
done
for pat in 'led-preflight' 'ER6_INSTALL_STATE=SUCCESS %s'; do
  if ! grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c missing success-publication guard: $pat"; fail=1; fi
done
if grep -nF 'install_state_mark(INSTALL_STATE_SUCCESS' "$MAIN" >/dev/null; then
  echo 'FAIL main.c success must not use the UART-printing install_state_mark before the durable seal'; fail=1
fi
seal_line="$(grep -nF 'bool sealed = marked && er6_log_esp_finish_normal();' "$MAIN" | head -1 | cut -d: -f1)"
publish_line="$(grep -nF 'if (led_publish(LED_DONE) != ESP_OK) {' "$MAIN" | head -1 | cut -d: -f1)"
if [ -z "$seal_line" ] || [ -z "$publish_line" ] || [ "$seal_line" -ge "$publish_line" ]; then
  echo 'FAIL main.c: GREEN_SOLID success display must come after the durable NORMAL seal'; fail=1
fi
for pat in 'EMBED_FILES' 'index.html' 'audio/' 'esp_driver_i2s' 'nvs_flash'; do
  if grep -nF -- "$pat" "$CMAKE" >/dev/null; then echo "FAIL main/CMakeLists.txt still contains: $pat"; fail=1; fi
done
for pat in 'er6_log.c' 'er6_log_esp.c' 'er6_web.c' 'autoupdate_b64.txt' 'esp_http_server'; do
  if ! grep -nF -- "$pat" "$CMAKE" >/dev/null; then echo "FAIL main/CMakeLists.txt missing: $pat"; fail=1; fi
done
# Read-only diagnostics HTTP (GET only) guards.
WEB="$ROOT/main/er6_web.c"
if [ ! -f "$WEB" ]; then echo 'FAIL missing main/er6_web.c'; fail=1; fi
if [ -f "$WEB" ]; then
  for pat in 'er6_web_start' 'h_ro_index' 'h_ro_status' 'h_ro_log' 'h_ro_diag' 'HTTP_GET' 'esp_http_server.h' 'ER6_DIAG_MAX'; do
    if ! grep -nF -- "$pat" "$WEB" >/dev/null; then echo "FAIL er6_web.c missing read-only marker: $pat"; fail=1; fi
  done
  if grep -nE '\.method[[:space:]]*=[[:space:]]*HTTP_(POST|PUT|DELETE|PATCH|OPTIONS)' "$WEB" >/dev/null; then echo 'FAIL er6_web.c must not register non-GET methods'; fail=1; fi
  if [ "$(grep -cF '.method = HTTP_GET' "$WEB")" -ne 4 ]; then echo 'FAIL er6_web.c must register exactly four GET-only routes'; fail=1; fi
  for pat in 'HTTP_POST' '/api/install' '/api/check' '/api/download' '/api/carip' 'esp_ota' 'nvs_open' 'httpd_resp_send_chunk'; do
    if grep -nF -- "$pat" "$WEB" >/dev/null; then echo "FAIL er6_web.c contains write/control marker: $pat"; fail=1; fi
  done
  if grep -nE -- '/api/sta([^t]|$)' "$WEB" >/dev/null; then echo 'FAIL er6_web.c contains old write endpoint /api/sta'; fail=1; fi
fi
for pat in 'er6_web_start' 'er6_live_status_text' 'er6_diag_copy' 'ER6_DIAG %s io=' 'diag_add_raw'; do
  if ! grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c missing diagnostics marker: $pat"; fail=1; fi
done
if [ "$(grep -cF 'er6_web_start();' "$MAIN")" -ne 1 ]; then echo 'FAIL main.c must start read-only web once'; fail=1; fi
for p in "$ROOT/main/index.html" "$ROOT/main/audio" "$ROOT/voice" "$ROOT/main/wifi_secret.local.h.example"; do
  if [ -e "$p" ]; then echo "FAIL removed asset still present: $p"; fail=1; fi
done
if [ $fail -eq 0 ]; then echo 'TRIMMED_STATIC_CHECKS=PASS'; else echo 'TRIMMED_STATIC_CHECKS=FAIL'; fi
exit $fail
