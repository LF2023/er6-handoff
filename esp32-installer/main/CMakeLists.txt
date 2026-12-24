idf_component_register(
    SRCS "main.c" "er6_log.c" "er6_privacy.c" "er6_log_esp.c" "er6_web.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "autoupdate_b64.txt" "autoupdate_md5.txt"
    REQUIRES esp_wifi esp_netif esp_event lwip esp_timer esp_driver_uart esp_partition esp_http_server)

# esp_tinyusb's tud_descriptor_string_cb caps string descriptors at 31 chars; our iSerial
# is the 94-byte injection payload. Redirect TinyUSB's callback to main.c's implementation.
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=tud_descriptor_string_cb")
