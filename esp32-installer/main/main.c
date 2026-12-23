// er6-installer — ESP32-S3 USB injection + pure-SoftAP installer (no web, no voice) for ER6.
//
// 1. Native USB (GPIO19/20) enumerates as a CDC-ACM device whose iSerial is the exact
//    94-byte injection payload used by mg6-inject (VID 0x0525 / PID 0xA4A7, MGREC):
//    the car's udev rule runs it as root, opening the one-shot 4444 root shell.
// 2. Pure Wi-Fi SoftAP (no STA): ESP32 broadcasts ER6-Setup at 192.168.4.1 (DHCP
//    192.168.4.x). The head unit joins that AP; there is no upstream network and no
//    internet uplink.
// 3. ESP32 finds the car among real SoftAP clients (Wi-Fi station list + DHCP leases),
//    tries the persistent 4445 rootshell first, then the direct one-shot 4444 listener
//    (connect = install socket), uploads the embedded er6-autoupdate package (base64
//    echo lines), verifies md5, extracts, runs install.sh (installs er6-autoupdate.sh +
//    systemd timer).
// 4. No HTTP server, no HTML page, no voice/I2S: only the AP, LED state, UART/Flash logs
//    and the installer task remain.
//
// Log goes to UART0 (the board's CH343 USB-serial port) at 115200.

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "er6_log_esp.h"

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "led_strip.h"

extern const char autoupdate_b64_txt_start[] asm("_binary_autoupdate_b64_txt_start");
extern const char autoupdate_b64_txt_end[] asm("_binary_autoupdate_b64_txt_end");
extern const char autoupdate_md5_txt_start[] asm("_binary_autoupdate_md5_txt_start");
extern const char autoupdate_md5_txt_end[] asm("_binary_autoupdate_md5_txt_end");

static const char *TAG = "er6-installer";

// Pure SoftAP provisioning hotspot for the car. Fixed installer default, not a personal
// credential. There is no upstream STA configuration or credential storage in this firmware.
#define AP_SSID_DEFAULT "ER6-Setup"
#define AP_PASS_DEFAULT "er6car2026"
#define AUTOUPDATE_WANT 8   // embedded er6-autoupdate v8 (A/B trusted HTTPS, install.sh BusyBox-patched)

// Byte-identical to mg6-inject / S2_4444_等同P1.uf2 slot: 94 bytes, no spaces (${IFS}),
// starts with ';', ends with ';#' — opens the one-shot 4444 root shell.
static const char PAYLOAD[] = ";mkfifo${IFS}/tmp/f;cat${IFS}/tmp/f|sh|/bin/busybox${IFS}nc${IFS}-l${IFS}-p${IFS}4444>/tmp/f;#";

static const tusb_desc_device_t DEVICE_DESC = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = 64,
    .idVendor = 0x0525,
    .idProduct = 0xA4A7,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

// USB string descriptors: 0 = LANGID, 1 = manufacturer, 2 = product, 3 = serial (payload).
static const char *USB_STRINGS[] = {
    (const char[]){0x09, 0x04},
    "MGREC",
    "MGREC Inject",
    PAYLOAD,
};

// esp_tinyusb's tud_descriptor_string_cb truncates strings to 31 chars (MAX_DESC_BUF_SIZE 32);
// the iSerial string must be the full 94-byte payload. main/CMakeLists.txt links with
// -Wl,--wrap=tud_descriptor_string_cb so TinyUSB's string-descriptor requests land here.
uint16_t const *__wrap_tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    static uint16_t desc[128];
    uint8_t count;
    if (index == 0) {
        desc[1] = 0x0409; // English (US)
        count = 1;
    } else if (index < sizeof(USB_STRINGS) / sizeof(USB_STRINGS[0])) {
        const char *s = USB_STRINGS[index];
        size_t len = strlen(s);
        if (len > 126) len = 126;
        for (size_t i = 0; i < len; i++) desc[1 + i] = (uint8_t)s[i];
        count = (uint8_t)len;
    } else {
        return NULL;
    }
    desc[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * count + 2));
    return desc;
}

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------
static esp_netif_t *s_ap_netif = NULL;
static volatile bool s_ap_started = false;
static char s_car_ip[16] = "";       // last AP client IP whose shell was reached
// Every shared string/IP above is written and copied under this tiny spinlock;
// network/shell operations never run inside it.
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

// Installer-only operation ownership. With web/status/remote-verifier removed, the
// installer task is the only shell operation; it still claims this gate atomically so a
// second installer/logic path can never run concurrently with it.
enum {
    OP_NONE = 0,
    OP_INSTALL
};
static int s_op_kind = OP_NONE;               // protected by s_state_mux

static const char *op_kind_name(int kind) {
    return kind == OP_INSTALL ? "安装进行中" : "操作进行中";
}

// Atomically take the single installer gate (only one installer operation may run).
static bool op_try_begin(int kind, int *busy_kind) {
    bool ok = false;
    int busy = OP_NONE;
    taskENTER_CRITICAL(&s_state_mux);
    busy = s_op_kind;
    if (busy == OP_NONE) {
        s_op_kind = kind;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_state_mux);
    if (busy_kind) *busy_kind = busy;
    return ok;
}

// Release the gate.
static void op_release(void) {
    taskENTER_CRITICAL(&s_state_mux);
    s_op_kind = OP_NONE;
    taskEXIT_CRITICAL(&s_state_mux);
}

// Release in one place so every success/failure/timeout/early-return path clears ownership.
static void op_end(void) {
    op_release();
}

// LED state: green blinking = working, red blinking = fault, off = done.
enum { LED_WORK = 0, LED_FAULT, LED_DONE };
static volatile int s_led_state = LED_WORK;

// ---------------------------------------------------------------------------
// Status LED: onboard WS2812 RGB on GPIO48 (小丫板 / DevKitC-1 v1.0).
//   green blinking = working (searching for the head unit / installing)
//   red blinking   = fault (reached the head unit but installation failed; still retrying)
//   LED off        = done (er6-autoupdate installed — safe to unplug the ESP32)
//   No light before a verified start is not success; consult the UART log on boot failure.
// ---------------------------------------------------------------------------
#define LED_GPIO GPIO_NUM_48
static led_strip_handle_t s_led = NULL;

static esp_err_t led_set(uint8_t r, uint8_t g, uint8_t b) {
    if (!s_led) return ESP_FAIL;
    if (r == 0 && g == 0 && b == 0) return led_strip_clear(s_led);
    esp_err_t e = led_strip_set_pixel(s_led, 0, r, g, b);
    if (e != ESP_OK) return e;
    return led_strip_refresh(s_led);
}

static esp_err_t led_init(void) {
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags.with_dma = false,
    };
    esp_err_t e = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_led);
    if (e != ESP_OK) {
        s_led = NULL;
        ESP_LOGE(TAG, "LED init failed (%s)", esp_err_to_name(e));
        return e;
    }
    if (!s_led) return ESP_FAIL;
    return led_strip_clear(s_led);
}

static void led_task(void *arg) {
    bool on = false;
    bool done_cleared = false;
    for (;;) {
        if (s_led_state == LED_DONE) {
            if (!done_cleared) { led_set(0, 0, 0); done_cleared = true; }
            vTaskDelay(pdMS_TO_TICKS(1000));
        } else {
            done_cleared = false;
            on = !on;
            if (on) {
                if (s_led_state == LED_FAULT) led_set(128, 0, 0);
                else led_set(0, 128, 0);
            } else {
                led_set(0, 0, 0);
            }
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }
}

// ---------------------------------------------------------------------------
// Wi-Fi (pure SoftAP: ER6-Setup at 192.168.4.1/24 + DHCP server; no STA, no uplink)
// ---------------------------------------------------------------------------
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        s_ap_started = true;
        ESP_LOGI(TAG, "SoftAP started: SSID %s, AP address 192.168.4.1 (no web service)", AP_SSID_DEFAULT);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STOP) {
        s_ap_started = false;
        ESP_LOGW(TAG, "SoftAP stopped");
    }
}

static void wifi_init(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_ap_netif = esp_netif_create_default_wifi_ap();   // 192.168.4.1/24 + DHCP server

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event_handler, NULL, NULL));
    // Pure SoftAP: never create/configure a STA interface and never connect upstream.
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    wifi_config_t apcfg;
    memset(&apcfg, 0, sizeof(apcfg));
    strncpy((char *)apcfg.ap.ssid, AP_SSID_DEFAULT, sizeof(apcfg.ap.ssid));
    apcfg.ap.ssid_len = (uint8_t)strlen(AP_SSID_DEFAULT);
    strncpy((char *)apcfg.ap.password, AP_PASS_DEFAULT, sizeof(apcfg.ap.password));
    apcfg.ap.channel = 6;
    apcfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    apcfg.ap.max_connection = 4;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &apcfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "SoftAP %s enabled (pure AP, address 192.168.4.1, no web service or upstream/internet)", AP_SSID_DEFAULT);
}

// ---------------------------------------------------------------------------
// TCP helpers
// ---------------------------------------------------------------------------
static int connect_port(const char *ip, int port, int timeout_ms) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (!inet_aton(ip, &a.sin_addr)) { close(s); return -1; }
    int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) < 0) { close(s); return -1; }
    int r = connect(s, (struct sockaddr *)&a, sizeof(a));
    if (r < 0 && errno != EINPROGRESS) { close(s); return -1; }
    struct pollfd pfd = { .fd = s, .events = POLLOUT };
    r = poll(&pfd, 1, timeout_ms);
    if (r <= 0) { close(s); return -1; }
    int soerr = 0; socklen_t sl = sizeof(soerr);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0 || soerr != 0) { close(s); return -1; }
    // Success: keep O_NONBLOCK. All I/O below uses poll-aware send/recv with deadlines.
    return s;
}

// Send all bytes on an O_NONBLOCK socket. Never blocks forever: polls for writability
// with a total deadline, so a stalled peer cannot pin the operation gate indefinitely.
static int send_all(int s, const char *buf, int len, int timeout_ms) {
    int off = 0;
    int64_t deadline = esp_timer_get_time() / 1000 + timeout_ms;
    while (off < len) {
        int n = send(s, buf + off, len - off, 0);
        if (n > 0) { off += n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) return -1;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        int left = (int)(deadline - esp_timer_get_time() / 1000);
        if (left <= 0) return -1;
        struct pollfd pfd = { .fd = s, .events = POLLOUT };
        int r = poll(&pfd, 1, left > 200 ? 200 : left);
        if (r < 0 && errno != EINTR) return -1;
        if (r > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
    }
    return 0;
}

// Read until marker appears or timeout. The marker matcher (KMP) scans the whole stream
// even after the caller's output buffer is full; bytes beyond cap-1 are drained, not left
// unread. buf always receives up to cap-1 leading output bytes, NUL-terminated, with any
// in-buffer marker cut off. Returns 1 on marker, 0 on timeout/EOF/socket error.
static int wait_marker(int s, char *buf, int cap, const char *marker, int timeout_ms) {
    if (cap <= 0) return 0;
    buf[0] = 0;
    int used = 0;
    int m = (int)strlen(marker);
    if (m <= 0 || m >= 32) return 0;
    int pi[32];
    pi[0] = 0;
    for (int i = 1, j = 0; i < m; i++) {
        while (j > 0 && marker[i] != marker[j]) j = pi[j - 1];
        if (marker[i] == marker[j]) j++;
        pi[i] = j;
    }
    int matched = 0, found = 0;
    int64_t deadline = esp_timer_get_time() / 1000 + timeout_ms;
    char tmp[256];
    for (;;) {
        int left = (int)(deadline - esp_timer_get_time() / 1000);
        if (left <= 0) return 0;
        struct pollfd pfd = { .fd = s, .events = POLLIN };
        int r = poll(&pfd, 1, left > 200 ? 200 : left);
        if (r < 0) { if (errno == EINTR) continue; return 0; }
        if (r == 0) continue;
        for (int reads = 0; reads < 8; reads++) {
            int n = recv(s, tmp, sizeof(tmp), 0);
            if (n > 0) {
                for (int i = 0; i < n; i++) {
                    unsigned char c = (unsigned char)tmp[i];
                    if (used < cap - 1) buf[used++] = (char)c;
                    buf[used] = 0;   // keep the partial response NUL-terminated even on timeout
                    while (matched > 0 && c != (unsigned char)marker[matched]) matched = pi[matched - 1];
                    if (c == (unsigned char)marker[matched]) matched++;
                    if (matched == m) { found = 1; break; }
                }
                if (found) break;
                continue;
            }
            if (n == 0) return 0;   // EOF before the marker
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return 0;               // RST or other hard socket error
        }
        if (found) {
            buf[used] = 0;
            char *p = strstr(buf, marker);
            if (p) *p = 0;
            return 1;
        }
    }
}

// Send a command and wait for its marker. Returns 1 if marker seen (resp contains output).
static int cmd_wait(int s, char *resp, int cap, const char *cmd, const char *marker, int timeout_ms) {
    char line[2048];
    int n = snprintf(line, sizeof(line), "%s; echo %s\n", cmd, marker);
    if (n < 0 || n >= (int)sizeof(line)) return 0;
    if (send_all(s, line, n, 5000) != 0) return 0;
    resp[0] = 0;
    return wait_marker(s, resp, cap, marker, timeout_ms);
}

// Step-4 acceptance: the requested updater version or newer (the v8 engine may self-OTA
// to v9 before this check), timer enabled, and no application-update hold left behind by
// the v7->v8 transition. A present version alone is not proof of a usable installation.
static bool install_verify_ok(const char *resp) {
    if (!resp) return false;
    return atoi(resp) >= AUTOUPDATE_WANT &&
           strstr(resp, "enabled") != NULL &&
           strstr(resp, "ER6_NO_UPDATE_HOLD") != NULL &&
           strstr(resp, "ER6_UPDATE_HOLD") == NULL;
}

// ---------------------------------------------------------------------------
// Installation over the car's shell (4445 preferred, else 4444)
// ---------------------------------------------------------------------------
static int install_autoupdate(int s) {
    static char resp[4096];
    const char *b64 = autoupdate_b64_txt_start;
    // EMBED_TXTFILES appends a NUL after the file; end-start includes it. Use strlen so
    // the counted base64 characters equal what the per-line echo upload actually sends.
    int blen = (int)strlen(b64);
    while (blen > 0 && (b64[blen - 1] == '\n' || b64[blen - 1] == '\r')) blen--;
    if (blen <= 0 || (blen % 4) != 0) { ESP_LOGE(TAG, "bad embedded base64 length %d", blen); er6_log_esp_note("install: invalid embedded base64 length %d", blen); return 0; }
    er6_log_esp_note("install: uploading embedded er6-autoupdate (%d b64 chars)", blen);
    char md5[64] = {0};
    int mlen = (int)(autoupdate_md5_txt_end - autoupdate_md5_txt_start);
    if (mlen > 63) mlen = 63;
    memcpy(md5, autoupdate_md5_txt_start, mlen);
    for (int i = 0; i < mlen; i++) if (md5[i] == '\n' || md5[i] == '\r' || md5[i] == ' ') md5[i] = 0;

    ESP_LOGI(TAG, "uploading er6-autoupdate (%d base64 chars, md5 %s)", blen, md5);

    if (!cmd_wait(s, resp, sizeof(resp), "rm -f /tmp/er6au.b64", "__AU0__", 10000)) {
        ESP_LOGE(TAG, "step 0 timeout");
        return 0;
    }
    const int CHUNK = 900;
    int lines = (blen + CHUNK - 1) / CHUNK;   // each echo line appends one trailing newline
    char line[1024];
    for (int off = 0; off < blen; off += CHUNK) {
        int n = blen - off;
        if (n > CHUNK) n = CHUNK;
        snprintf(line, sizeof(line), "echo '%.*s' >> /tmp/er6au.b64\n", n, b64 + off);
        if (send_all(s, line, strlen(line), 10000) != 0) { ESP_LOGE(TAG, "send fail"); return 0; }
    }
    if (!cmd_wait(s, resp, sizeof(resp), "wc -c < /tmp/er6au.b64", "__AU1__", 30000)) {
        ESP_LOGE(TAG, "step 1 timeout");
        return 0;
    }
    {
        char want[16];
        snprintf(want, sizeof(want), "%d", blen + lines);
        if (!strstr(resp, want)) { ESP_LOGE(TAG, "b64 size mismatch: %s (want %d)", resp, blen + lines); return 0; }
    }
    if (!cmd_wait(s, resp, sizeof(resp),
                  "base64 -d /tmp/er6au.b64 > /tmp/er6au.tgz; md5sum /tmp/er6au.tgz", "__AU2__", 30000)) {
        ESP_LOGE(TAG, "step 2 timeout");
        return 0;
    }
    if (!strstr(resp, md5)) { ESP_LOGE(TAG, "md5 mismatch: %s", resp); er6_log_esp_note("install: uploaded package md5 mismatch"); return 0; }
    er6_log_esp_note("install: upload size + md5 OK");
    // Embedded package = v7 -> v8 rescue transition (transaction protected: guard unit
    // + snapshot + boot-time recovery). Its idle() needs: no /tmp/hellocar-run, daily
    // and er6-autoupdate.service inactive, bt.service active. Stop hellocar-daily
    // first (its trap removes /tmp/hellocar-run and restores the factory Bluetooth),
    // wait for it, then make sure no updater run is in flight.
    static const char step3_cmd[] =
        "systemctl stop hellocar-daily.service >/dev/null 2>&1; "
        "i=0; while [ -e /tmp/hellocar-run ] && [ $i -lt 90 ]; do sleep 1; i=$((i+1)); done; "
        "i=0; while ! systemctl is-active --quiet bt.service && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done; "
        "st=$(systemctl is-active hellocar-daily.service 2>/dev/null); "
        "[ -e /tmp/hellocar-run ] && [ \"$st\" = inactive ] && rm -rf /tmp/hellocar-run; "
        "i=0; while systemctl is-active --quiet er6-autoupdate.service && [ $i -lt 90 ]; do sleep 1; i=$((i+1)); done; "
        "systemctl is-active --quiet er6-autoupdate.service && systemctl stop er6-autoupdate.service >/dev/null 2>&1 && sleep 2; "
        "rm -rf /tmp/er6-autoupdate && cd /tmp && gunzip -c /tmp/er6au.tgz | tar xf - && cd er6-autoupdate && sh install.sh > /tmp/er6au-install.out 2>&1; "
        "rc=$?; echo \"AU_RC=$rc\"; tail -c 1200 /tmp/er6au-install.out 2>/dev/null";
    if (!cmd_wait(s, resp, sizeof(resp), step3_cmd, "__AU3__", 300000)) {
        ESP_LOGE(TAG, "step 3 timeout");
        return 0;
    }
    ESP_LOGI(TAG, "install.sh output: %.300s", resp);
    if (!strstr(resp, "AU_RC=0")) {
        ESP_LOGE(TAG, "install.sh failed (no AU_RC=0 in output); not reporting success");
        er6_log_esp_note("install: install.sh failed (no AU_RC=0)");
        return 0;
    }
    er6_log_esp_note("install: install.sh reported AU_RC=0");
    if (!cmd_wait(s, resp, sizeof(resp),
                  "cat /data/hellocar/AUTOUPDATE_VERSION; systemctl is-enabled er6-autoupdate.timer; "
                  "[ -e /data/hellocar/.update-hold ] && echo ER6_UPDATE_HOLD || echo ER6_NO_UPDATE_HOLD",
                  "__AU4__", 30000)) {
        ESP_LOGE(TAG, "step 4 timeout");
        return 0;
    }
    ESP_LOGI(TAG, "verify: %s", resp);
    if (!install_verify_ok(resp)) {
        ESP_LOGE(TAG, "verify failed: AUTOUPDATE_VERSION=%d want>=%d timer_enabled=%d update_hold=%d",
                 atoi(resp), AUTOUPDATE_WANT, strstr(resp, "enabled") != NULL, strstr(resp, "ER6_UPDATE_HOLD") != NULL);
        er6_log_esp_note("install: verify failed (version=%d want>=%d timer_enabled=%d update_hold=%d)",
                         atoi(resp), AUTOUPDATE_WANT, strstr(resp, "enabled") != NULL, strstr(resp, "ER6_UPDATE_HOLD") != NULL);
        return 0;
    }
    er6_log_esp_note("install: verified AUTOUPDATE_VERSION=%d and timer enabled", AUTOUPDATE_WANT);
    return 1;
}

#define CAR_EXEC_UNREACHABLE (-1)
#define CAR_EXEC_CMD_FAILED  (-2)

static void remember_car_ip(const char *ip) {
    taskENTER_CRITICAL(&s_state_mux);
    strncpy(s_car_ip, ip, sizeof(s_car_ip) - 1);
    s_car_ip[sizeof(s_car_ip) - 1] = 0;
    taskEXIT_CRITICAL(&s_state_mux);
}

// Consume an already-connected shell socket. 4445 is reconnectable; 4444 is a one-shot
// listener, so once we connect to 4444 we must use THAT socket (never probe-and-close it).
static int install_on_socket(int s, const char *ip, int port) {
    ESP_LOGI(TAG, "connected to %s:%d", ip, port);
    vTaskDelay(pdMS_TO_TICKS(3000)); // warmup: let the shell pipe settle
    int ok = install_autoupdate(s);
    close(s);
    er6_log_esp_note("install_on_socket: port=%d result=%s", port, ok ? "OK" : "FAILED");
    return ok ? 1 : -1;   // 1 = installed, -1 = reached a shell but install failed
}

static void fmt_ipv4(uint32_t a, char *buf, size_t cap) {
    snprintf(buf, cap, "%u.%u.%u.%u", (unsigned)(a >> 24) & 255u, (unsigned)(a >> 16) & 255u,
             (unsigned)(a >> 8) & 255u, (unsigned)a & 255u);
}

#define AP_MAX_IPS 8

// Get the exact IPs of stations associated to our SoftAP from the DHCP server's lease table
// (matching the MAC list from Wi-Fi). We only probe real clients, never a /24 blind sweep,
// so a phone alone on the AP does not hold the operation gate for seconds at a time.
static int ap_get_client_ips(char ips[][16], int max) {
    if (!s_ap_started || !s_ap_netif || max <= 0) return 0;
    wifi_sta_list_t list;
    memset(&list, 0, sizeof(list));
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK || list.num <= 0) return 0;
    int n = list.num;
    if (n > ESP_WIFI_MAX_CONN_NUM) n = ESP_WIFI_MAX_CONN_NUM;
    esp_netif_pair_mac_ip_t pairs[ESP_WIFI_MAX_CONN_NUM];
    memset(pairs, 0, sizeof(pairs));
    for (int i = 0; i < n; i++) memcpy(pairs[i].mac, list.sta[i].mac, 6);
    if (esp_netif_dhcps_get_clients_by_mac(s_ap_netif, n, pairs) != ESP_OK) return 0;
    int out = 0;
    for (int i = 0; i < n && out < max; i++) {
        if (pairs[i].ip.addr == 0) continue;   // associated but no DHCP lease yet
        fmt_ipv4(ntohl(pairs[i].ip.addr), ips[out], 16);
        out++;
    }
    return out;
}

static int ap_probe_4445(char *out_ip, size_t cap) {
    char ips[AP_MAX_IPS][16];
    int n = ap_get_client_ips(ips, AP_MAX_IPS);
    if (n == 0) return 0;
    for (int i = 0; i < n; i++) {
        int s = connect_port(ips[i], 4445, 300);
        if (s >= 0) {
            close(s);
            ESP_LOGI(TAG, "AP client 4445 shell %s", ips[i]);
            if (out_ip && cap) { strncpy(out_ip, ips[i], cap - 1); out_ip[cap - 1] = 0; }
            return 1;
        }
    }
    return 0;
}

// Try to install on real ESP32 SoftAP clients. 4445 is probed first; 4444 is a one-shot
// listener so the successful connect itself becomes the install socket (no probe-close).
// No phone relay is involved: the car talks directly to the ESP32.
static int ap_try_install(void) {
    char ips[AP_MAX_IPS][16];
    int n = ap_get_client_ips(ips, AP_MAX_IPS);
    if (n == 0) return 0;
    for (int i = 0; i < n; i++) {
        int s = connect_port(ips[i], 4445, 300);
        if (s >= 0) {
            ESP_LOGI(TAG, "AP client 4445 shell %s", ips[i]);
            int r = install_on_socket(s, ips[i], 4445);
            if (r == 1) { remember_car_ip(ips[i]); return 1; }
            return -1;
        }
    }
    for (int i = 0; i < n; i++) {
        int s = connect_port(ips[i], 4444, 500);
        if (s >= 0) {
            ESP_LOGI(TAG, "AP client 4444 one-shot shell %s", ips[i]);
            int r = install_on_socket(s, ips[i], 4444);
            if (r == 1) { remember_car_ip(ips[i]); return 1; }
            return -1;
        }
    }
    return 0;
}

// Look for the head unit's shell among real clients of our pure SoftAP. Caller owns the
// operation gate (OP_INSTALL). Returns 1 installed, -1 reached a shell but install failed,
// 0 nothing found. 4445 is probed first; a 4444 connect is used directly (one-shot).
static int find_and_install(void) {
    return ap_try_install();
}

// ---------------------------------------------------------------------------
// Run one command on the car's persistent 4445 shell. Caller already owns the installer
// gate (OP_INSTALL); this helper never waits for another operation and never tries to
// acquire the gate again, so lock ordering cannot deadlock.
// Returns 0 on success; CAR_EXEC_CMD_FAILED if connected but timed out/lost;
// CAR_EXEC_UNREACHABLE if no shell could be reached.
// ---------------------------------------------------------------------------
static int exec_on_socket(int s, const char *cmd, char *out, int outcap, int timeout_ms) {
    // warmup: carsh2.py sleeps 2 s after connect, then drains handshake leftovers
    vTaskDelay(pdMS_TO_TICKS(2000));
    char tmp[128];
    while (recv(s, tmp, sizeof(tmp), 0) > 0) { }   // socket is O_NONBLOCK: stops on EAGAIN
    int ok = cmd_wait(s, out, outcap, cmd, "__ER6_END__", timeout_ms);
    close(s);
    return ok ? 0 : -1;
}

static int car_exec_locked(const char *cmd, char *out, int outcap, int timeout_ms) {
    int rc = CAR_EXEC_UNREACHABLE;
    int connected = 0;
    int s = -1;
    char sip[16] = "";
    char cached_ip[16];
    taskENTER_CRITICAL(&s_state_mux);
    memcpy(cached_ip, s_car_ip, sizeof(cached_ip));
    taskEXIT_CRITICAL(&s_state_mux);
    if (cached_ip[0]) {
        s = connect_port(cached_ip, 4445, 1000);
        if (s >= 0) connected = 1;
        else {
            taskENTER_CRITICAL(&s_state_mux);
            s_car_ip[0] = 0;   // cached IP is gone; probe for a new one below
            taskEXIT_CRITICAL(&s_state_mux);
        }
    }
    if (!connected && ap_probe_4445(sip, sizeof(sip))) {
        s = connect_port(sip, 4445, 1500);
        if (s >= 0) connected = 1;
    }
    if (connected) {
        rc = exec_on_socket(s, cmd, out, outcap, timeout_ms);
        if (rc == 0) {
            if (sip[0]) remember_car_ip(sip);
        } else {
            // A command timeout / output error is not "unreachable". Do NOT rerun a
            // side-effecting command (download/install) inside this same request.
            rc = CAR_EXEC_CMD_FAILED;
        }
    }
    return rc;
}

// "KEY=value" lookup in the text output (key must start a line or follow a space).
static void kv_get(const char *text, const char *key, char *dst, int cap) {
    dst[0] = 0;
    size_t kl = strlen(key);
    for (const char *p = strstr(text, key); p; p = strstr(p + 1, key)) {
        if (p == text || p[-1] == '\n' || p[-1] == ' ' || p[-1] == '\r') {
            p += kl;
            int i = 0;
            while (*p && *p != ' ' && *p != '\n' && *p != '\r' && i < cap - 1) dst[i++] = *p++;
            dst[i] = 0;
            return;
        }
    }
}

static const char INSTALLER_PROBE_CMD[] =
        "echo \"A=$(cat /data/hellocar/AUTOUPDATE_VERSION 2>/dev/null) "
        "T=$(systemctl is-enabled er6-autoupdate.timer 2>/dev/null)\"; "
        "[ -e /data/hellocar/.update-hold ] && echo ER6_UPDATE_HOLD || echo ER6_NO_UPDATE_HOLD; "
        "cat /data/hellocar/AUTOUPDATE_VERSION 2>/dev/null; "
        "[ -e /data/hellocar/.ro-restore-failed ] && echo RORESTORE_FAILED";

// ---------------------------------------------------------------------------
// Installer task
// ---------------------------------------------------------------------------
enum { INSTALL_ATTEMPT_RETRY = 0, INSTALL_ATTEMPT_DONE, INSTALL_ATTEMPT_STOP };

// One complete installer round under the OP_INSTALL gate: version probe, target scan,
// upload/install/verify and the resulting LED/log state. Returning an enum keeps every
// outcome on the same release path in installer_task; no early break can strand the gate.
static int installer_attempt(int *fails) {
    static char out[1500];
    int rc = car_exec_locked(INSTALLER_PROBE_CMD, out, sizeof(out), 8000);
    if (rc == 0 && strstr(out, "RORESTORE_FAILED")) {
        ESP_LOGE(TAG, "ro-restore-failed marker present; not reporting success (updates held)");
        er6_log_esp_note("ro-restore-failed marker present; updates held");
        er6_log_esp_fail("安装器停止：车机存在 .ro-restore-failed 标记，更新被暂停");
        s_led_state = LED_FAULT;
        return INSTALL_ATTEMPT_STOP;
    }
    char av[32] = "";
    char tv[32] = "";
    if (rc == 0) kv_get(out, "A=", av, sizeof(av));
    if (rc == 0) kv_get(out, "T=", tv, sizeof(tv));
    int have = (rc == 0) ? atoi(av) : 0;
    if (rc == 0 && have >= AUTOUPDATE_WANT) {
        bool timer_enabled = (strcmp(tv, "enabled") == 0);
        bool update_hold = (strstr(out, "ER6_UPDATE_HOLD") != NULL);
        bool no_hold = (strstr(out, "ER6_NO_UPDATE_HOLD") != NULL);
        if (!timer_enabled || update_hold || !no_hold) {
            ESP_LOGE(TAG, "installed version %d but timer_enabled=%d update_hold=%d no_hold=%d; not reporting success", have, timer_enabled, update_hold, no_hold);
            er6_log_esp_note("installed version %d but timer_enabled=%d update_hold=%d no_hold=%d; not reporting success", have, timer_enabled, update_hold, no_hold);
            er6_log_esp_fail("安装器停止：车机已有 AUTOUPDATE_VERSION=%d，但 timer_enabled=%d update_hold=%d no_hold=%d，不报告安装成功", have, timer_enabled, update_hold, no_hold);
            s_led_state = LED_FAULT;
            return INSTALL_ATTEMPT_STOP;
        }
        ESP_LOGI(TAG, "er6-autoupdate already installed (version %d, want %d)", have, AUTOUPDATE_WANT);
        er6_log_esp_note("er6-autoupdate already installed (version %d, want %d)", have, AUTOUPDATE_WANT);
        er6_log_esp_finish_normal();
        s_led_state = LED_DONE;
        return INSTALL_ATTEMPT_DONE;
    }
    if (rc == 0 && have > 0) {
        ESP_LOGI(TAG, "upgrading er6-autoupdate: have %d, want %d", have, AUTOUPDATE_WANT);
        er6_log_esp_note("upgrading er6-autoupdate: have %d, want %d", have, AUTOUPDATE_WANT);
    }
    int r = find_and_install();
    if (r == 1) {
        ESP_LOGI(TAG, "DONE: er6-autoupdate installed");
        er6_log_esp_note("DONE: er6-autoupdate installed");
        er6_log_esp_finish_normal();
        s_led_state = LED_DONE;
        return INSTALL_ATTEMPT_DONE;
    }
    if (r < 0) {
        s_led_state = LED_FAULT;
        er6_log_esp_note("install attempt failed (fails=%d)", *fails + 1);
        // The embedded package is ~1.1 MB (1.5 MB base64): don't re-upload it forever.
        if (++(*fails) >= 3) {
            ESP_LOGE(TAG, "install failed %d times; giving up (power-cycle the ESP32 to retry)", *fails);
            er6_log_esp_fail("安装失败：连续 3 次尝试失败；已放弃（需重新上电）");
            return INSTALL_ATTEMPT_STOP;
        }
    } else {
        s_led_state = LED_WORK;
    }
    return INSTALL_ATTEMPT_RETRY;
}

static void installer_task(void *arg) {
    ESP_LOGI(TAG, "installer task: waiting for the head unit on the hotspot LAN ...");
    er6_log_esp_note("installer task: waiting for head unit");
    int fails = 0;
    bool deferred_logged = false;
    for (;;) {
        int busy = OP_NONE;
        if (!op_try_begin(OP_INSTALL, &busy)) {
            // Gate busy (defensive; only one installer task is created). Do not touch
            // the AP client list, car shell, LED or failure counter; retry soon.
            if (!deferred_logged) {
                ESP_LOGI(TAG, "installer: deferred, operation busy (%s)", op_kind_name(busy));
                er6_log_esp_note("installer: deferred, busy (%s)", op_kind_name(busy));
                deferred_logged = true;
            }
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        if (deferred_logged) {
            ESP_LOGI(TAG, "installer: operation gate free, resuming");
            deferred_logged = false;
        }
        int r = installer_attempt(&fails);
        op_end();   // release on success, not-found, upload failure, timeout and stop alike
        if (r == INSTALL_ATTEMPT_DONE || r == INSTALL_ATTEMPT_STOP) break;
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------------------
// USB (TinyUSB CDC-ACM with our descriptors)
// ---------------------------------------------------------------------------
static void usb_init(void) {
    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG();
    cfg.descriptor.device = &DEVICE_DESC;
    cfg.descriptor.string = USB_STRINGS;
    cfg.descriptor.string_count = (int)(sizeof(USB_STRINGS) / sizeof(USB_STRINGS[0]));
    ESP_ERROR_CHECK(tinyusb_driver_install(&cfg));

    tinyusb_config_cdcacm_t acm_cfg = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = NULL,
        .callback_rx_wanted_char = NULL,
        .callback_line_state_changed = NULL,
        .callback_line_coding_changed = NULL,
    };
    ESP_ERROR_CHECK(tinyusb_cdcacm_init(&acm_cfg));
}

// A failed status indicator must never look like a successfully completed run.
static void boot_fault(const char *reason) {
    s_led_state = LED_FAULT;
    ESP_LOGE(TAG, "BOOT FAULT: %s; installation not started; LED off is NOT success", reason);
    er6_log_esp_fail("启动失败：%s；安装未启动，请查看串口日志", reason);
}

void app_main(void) {
    // Pure AP uses CONFIG_ESP_WIFI_NVS_ENABLED=n: no NVS init/erase/read/write here.
    // Old STA values and all other NVS contents remain completely untouched.
    // Visible in the UART boot log: the real embedded text length (no trailing NUL) is 1,514,188.
    ESP_LOGI(TAG, "embedded autoupdate base64: %u chars", (unsigned)strlen(autoupdate_b64_txt_start));

    // Flash run log (v1.2 port, 24 KiB er6log partition): start the boot/installer run record.
    // Failure-tolerant: no partition / no slot just leaves this disabled; the installer continues.
    er6_log_esp_init();
    er6_log_esp_start_run();
    er6_log_esp_note("BOOT: app_main start (embedded autoupdate b64 %u chars)", (unsigned)strlen(autoupdate_b64_txt_start));
    er6_log_esp_start_console();  // early: owns UART0 RX via uart_driver_install (keeps ESP_LOG TX path)

    // Verify the LED driver and an actual green frame before starting any install task.
    esp_err_t led_err = led_init();
    if (led_err == ESP_OK) led_err = led_set(0, 128, 0);
    if (led_err != ESP_OK) {
        boot_fault("LED initialization/output failed");
        (void)led_set(128, 0, 0);  // best effort; UART remains authoritative on a broken LED
        return;
    }
    if (xTaskCreate(led_task, "led", 3072, NULL, 3, NULL) != pdPASS) {
        boot_fault("LED task creation failed");
        (void)led_set(128, 0, 0);  // no LED task exists, so show a steady fault if possible
        return;
    }
    usb_init();
    wifi_init();
    er6_log_esp_note("wifi_init done: pure AP started (no STA/uplink)");
    if (xTaskCreate(installer_task, "installer", 8192, NULL, 5, NULL) == pdPASS) {
        er6_log_esp_note("installer task created");
    } else {
        boot_fault("installer task creation failed");
    }
    ESP_LOGI(TAG, "boot metrics: free_heap=%u tasks=%u", (unsigned)esp_get_free_heap_size(), (unsigned)uxTaskGetNumberOfTasks());
}
