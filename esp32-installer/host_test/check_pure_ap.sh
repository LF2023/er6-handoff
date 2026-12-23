#!/usr/bin/env bash
# Static guards for the trimmed firmware: pure AP, no voice/I2S, no HTTP/web, no NVS, no STA.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
MAIN="$ROOT/main/main.c"
CMAKE="$ROOT/main/CMakeLists.txt"
fail=0
for pat in 'wifi_secret' 'STA_SSID_DEFAULT' 'STA_PASS_DEFAULT' 'WIFI_MODE_APSTA' 'WIFI_IF_STA' 'esp_wifi_connect' 'esp_wifi_disconnect' 'esp_netif_create_default_wifi_sta' 's_sta_' 'sta_retry' 'nvs_flash_init' 'nvs_flash_erase' 'nvs_open' 'nvs_set_str' 'nvs_get_str' 'nvs_load_sta' 'nvs_save_sta' 'nvs_save_car_ip' 's_car_ip_hint' '/api/carip' 'OP_WIFI_CONFIG' 'OP_CARIP' 'OP_RECONNECT' 'op_try_begin_reconnect' 'REMOTE_UNKNOWN' 'REMOTE_VERIFY' 'esp_http_server' 'httpd_req' 'httpd_start' 'httpd_register' 'web_start' 'h_index' 'h_status' 'h_action' 'h_log' 'h_devlog' 'devlog_vprintf' 's_devlog' 'status_cache' 's_cache_' 's_action_q' 'car_action' 'i2s_' 'audio_init' 'audio_task' 'prompt_post' 'PROMPT_' 'snd_' 'index_html' 'driver/i2s_std.h' 'EMBED_FILES'; do
  if grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c still contains: $pat"; fail=1; fi
done
if grep -nE -- '/api/sta([^t]|$)' "$MAIN" >/dev/null; then echo 'FAIL main.c still contains: /api/sta'; fail=1; fi
for pat in 'WIFI_MODE_AP' 'WIFI_IF_AP' 'esp_netif_create_default_wifi_ap' 'ER6-Setup' '192.168.4.1' 'led_task' 'installer_task' 'er6_log_esp_start_console'; do
  if ! grep -nF -- "$pat" "$MAIN" >/dev/null; then echo "FAIL main.c missing required marker: $pat"; fail=1; fi
done
for pat in 'EMBED_FILES' 'index.html' 'audio/' 'esp_http_server' 'esp_driver_i2s' 'nvs_flash'; do
  if grep -nF -- "$pat" "$CMAKE" >/dev/null; then echo "FAIL main/CMakeLists.txt still contains: $pat"; fail=1; fi
done
for pat in 'er6_log.c' 'er6_log_esp.c' 'autoupdate_b64.txt'; do
  if ! grep -nF -- "$pat" "$CMAKE" >/dev/null; then echo "FAIL main/CMakeLists.txt missing: $pat"; fail=1; fi
done
for p in "$ROOT/main/index.html" "$ROOT/main/audio" "$ROOT/voice" "$ROOT/main/wifi_secret.local.h.example"; do
  if [ -e "$p" ]; then echo "FAIL removed asset still present: $p"; fail=1; fi
done
if [ $fail -eq 0 ]; then echo 'TRIMMED_STATIC_CHECKS=PASS'; else echo 'TRIMMED_STATIC_CHECKS=FAIL'; fi
exit $fail
