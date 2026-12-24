// er6-installer — ESP32-S3 USB injection + pure-SoftAP installer (read-only diagnostics page, no voice) for ER6.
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
// 4. No voice/I2S and no write API. A minimal READ-ONLY HTTP server on the SoftAP serves
//    / (page), /api/status, /api/log (ER6LOG export) and /api/diag (in-RAM raw probe snapshot).
//    The installer task, LED state, UART console and Flash log stay authoritative.
//
// Log goes to UART0 (the board's CH343 USB-serial port) at 115200.

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "er6_log_esp.h"
#include "er6_web.h"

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

// LED state semantics (single authoritative mapping):
//   LED_WORK     = green blinking : waiting for the head unit / installing
//   LED_DONE     = green solid    : strict acceptance passed (new install or healthy existing)
//   LED_FAULT    = red blinking   : definite failure (explicit negative result)
//   LED_ISOLATED = red solid      : UNKNOWN or safety hold (manual intervention required)
// LED off is never a success signal. LED init/driver failure is a boot fault and is not success.
enum { LED_WORK = 0, LED_FAULT, LED_DONE, LED_ISOLATED };
static volatile int s_led_state = LED_WORK;

static const char *led_signal_name(int st) {
    switch (st) {
        case LED_WORK: return "GREEN_BLINK";
        case LED_DONE: return "GREEN_SOLID";
        case LED_FAULT: return "RED_BLINK";
        case LED_ISOLATED: return "RED_SOLID";
        default: return "UNKNOWN_SIGNAL";
    }
}

// ---------------------------------------------------------------------------
// Status LED: onboard addressable RGB on GPIO48 (小丫板 / DevKitC-1 v1.0).
// Hardware note (measured on this board 2026-12-24): its wire order is RGB, not the
// WS2812-default GRB. With GRB the logical green frame lit red and the red isolation
// frame lit green (preflight failure was mistaken for success). Keep led_init set to
// LED_STRIP_COLOR_COMPONENT_FMT_RGB so the colours below reach the physical LED.
//   green blinking = working (searching for the head unit / installing)
//   green solid    = strict acceptance success (including an already healthy install)
//   red blinking   = definite failure (manifest rejection, AU_RC!=0, strict verify FAIL)
//   red solid      = UNKNOWN / safety isolation (manual intervention required)
//   LED off        = never success; consult the UART log on boot failure.
// The driver is verified with a real frame before any install task starts.
// ---------------------------------------------------------------------------
#define LED_GPIO GPIO_NUM_48
static led_strip_handle_t s_led = NULL;
static SemaphoreHandle_t s_led_lock = NULL;  // serializes LED driver access (mutex, never a critical section)

static esp_err_t led_set(uint8_t r, uint8_t g, uint8_t b) {
    if (!s_led) return ESP_FAIL;
    if (r == 0 && g == 0 && b == 0) return led_strip_clear(s_led);
    esp_err_t e = led_strip_set_pixel(s_led, 0, r, g, b);
    if (e != ESP_OK) return e;
    return led_strip_refresh(s_led);
}

static esp_err_t led_init(void) {
    if (s_led_lock == NULL) s_led_lock = xSemaphoreCreateMutex();
    if (s_led_lock == NULL) { ESP_LOGE(TAG, "LED lock init failed"); return ESP_FAIL; }
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_RGB,  // this board is RGB order (measured; GRB swaps red/green)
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

// Publish a LED state and immediately present its first frame. Returns the driver
// result so a success transition can refuse to report success when the solid-green
// frame cannot be written. LED output is serialized with led_task by a mutex
// (never inside a critical section: led_strip_refresh may block).
static esp_err_t led_publish(int st) {
    esp_err_t e;
    if (s_led_lock) xSemaphoreTake(s_led_lock, portMAX_DELAY);
    if (st != LED_WORK && st != LED_FAULT && st != LED_DONE && st != LED_ISOLATED) st = LED_ISOLATED;
    s_led_state = st;
    if (st == LED_DONE) e = led_set(0, 128, 0);
    else if (st == LED_ISOLATED || st == LED_FAULT) e = led_set(128, 0, 0);
    else e = led_set(0, 128, 0);
    if (s_led_lock) xSemaphoreGive(s_led_lock);
    return e;
}

static void led_task(void *arg) {
    bool on = false;
    for (;;) {
        TickType_t delay = pdMS_TO_TICKS(500);
        if (s_led_lock) xSemaphoreTake(s_led_lock, portMAX_DELAY);
        int st = s_led_state;
        if (st == LED_DONE) {
            led_set(0, 128, 0);          // green solid = acceptance success
            delay = pdMS_TO_TICKS(1000);
        } else if (st == LED_ISOLATED) {
            led_set(128, 0, 0);          // red solid = UNKNOWN / safety isolation
            delay = pdMS_TO_TICKS(1000);
        } else {
            on = !on;
            if (on) {
                if (st == LED_FAULT) led_set(128, 0, 0);
                else led_set(0, 128, 0);
            } else {
                led_set(0, 0, 0);
            }
        }
        if (s_led_lock) xSemaphoreGive(s_led_lock);
        vTaskDelay(delay);
    }
}

// ---------------------------------------------------------------------------
// Wi-Fi (pure SoftAP: ER6-Setup at 192.168.4.1/24 + DHCP server; no STA, no uplink)
// ---------------------------------------------------------------------------
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        s_ap_started = true;
        ESP_LOGI(TAG, "SoftAP started: SSID %s, AP address 192.168.4.1 (read-only diagnostics on GET /)", AP_SSID_DEFAULT);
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
    ESP_LOGI(TAG, "SoftAP %s enabled (pure AP, address 192.168.4.1; read-only diagnostics only; no upstream/internet)", AP_SSID_DEFAULT);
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
// Probe commands (STATE/CAPS/EXTRA/EXTRA2/ENTRY_PROBE_CMD) already end with ';'. Appending
// "; echo <marker>" verbatim produced ";;" — a POSIX shell syntax error that executes
// nothing and never prints the marker (real-car preflight-io timeout). Trim trailing
// whitespace and semicolons first so the joining ';' is always single.
static int cmd_wait(int s, char *resp, int cap, const char *cmd, const char *marker, int timeout_ms) {
    if (resp == NULL || cap <= 0) return 0;
    resp[0] = 0;   // clear first: a failed send must not leave an older response as a fake timeout partial
    char line[2048];
    size_t clen = strlen(cmd);
    while (clen > 0 && (cmd[clen - 1] == ';' || cmd[clen - 1] == ' ' || cmd[clen - 1] == '\t' ||
                        cmd[clen - 1] == '\r' || cmd[clen - 1] == '\n')) {
        clen--;
    }
    if (clen == 0) return 0;
    int n = snprintf(line, sizeof(line), "%.*s; echo %s\n", (int)clen, cmd, marker);
    if (n < 0 || n >= (int)sizeof(line)) return 0;
    if (send_all(s, line, n, 5000) != 0) return 0;
    resp[0] = 0;
    return wait_marker(s, resp, cap, marker, timeout_ms);
}

// ---------------------------------------------------------------------------
// Strict install outcome + read-only compatibility / acceptance checks
// NOT_EXECUTED = no persistent-write command was sent
// FAILED       = an explicit device answer proved the required state false
// SUCCESS      = every postcondition below passed
// UNKNOWN      = a write may have begun but its result is unconfirmed
// ---------------------------------------------------------------------------
enum {
    INSTALL_STATE_NOT_EXECUTED = 0,
    INSTALL_STATE_FAILED,
    INSTALL_STATE_SUCCESS,
    INSTALL_STATE_UNKNOWN,
    INSTALL_STATE_NO_TARGET = -1
};
static volatile int s_install_state = INSTALL_STATE_NOT_EXECUTED;
static volatile bool s_unknown_hold = false; // persistent UNKNOWN latch: read-only recovery only
static int s_step3_timeout_ms = 300000;      // host tests shorten; production 5 min
static bool s_unknown_mismatch_emitted = false;

#define COMPAT_EXPECT_UID "0"
#define COMPAT_EXPECT_HOST "dra7xx-evm"
#define COMPAT_EXPECT_ARCH "armv7l"
#define COMPAT_EXPECT_KREL "4.4.84-00466-g29fd8b0-dirty"
#define COMPAT_EXPECT_KVER "#1_SMP_PREEMPT_Wed_Sep_30_17:16:30_CST_2020"
#define COMPAT_MIN_DATA_KB 65536u   // room for the v8 payload and v7 snapshot
#define COMPAT_MIN_ROOT_KB 16384u   // room for systemd unit mirror / recovery files
#define EMPTY_SHA256 "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
static const char *const COMPAT_V7_SHA256[5] = {
    "1b82753eec446828ceee4dbcd85c93ac2fd8c274b67dd2a4031cef3990d60c72",
    "39be117023478d3692d5140899ce6b8c6b5e26bca0f17f1aa1df8cb36e56d88b",
    "40a0cf0a316a81e05264c2bb9da36f993e8a81e39c782d68c44ae341149d6bfd",
    "7c93d014af71aa145dd3f7347d44300a849ad1eadfe9c728818c59adc180398f",
    "a784be71fc94c1334d97b5650804dcf264b7079fb07263e1311fc1cf3a833d17"
};

// Read-only shell queries only (cat/id/uname/systemctl is-*/df/awk/sha256sum).
#define STATE_PROBE_CMD "p(){ printf '%s=%s\\n' \"$1\" \"$2\"; }; p UID \"$(id -u 2>/dev/null)\"; p HOST \"$(uname -n 2>/dev/null)\"; p ARCH \"$(uname -m 2>/dev/null)\"; p KREL \"$(uname -r 2>/dev/null)\"; p KVER \"$(uname -v 2>/dev/null | tr ' ' '_')\"; p AUTOVER \"$(cat /data/hellocar/AUTOUPDATE_VERSION 2>/dev/null)\"; p TIMER_ENABLED \"$(systemctl is-enabled er6-autoupdate.timer 2>/dev/null)\"; p TIMER_ACTIVE \"$(systemctl is-active er6-autoupdate.timer 2>/dev/null)\"; p RECOVERY_ACTIVE \"$(systemctl is-active er6-update-recover.service 2>/dev/null)\"; p BT_ACTIVE \"$(systemctl is-active bt.service 2>/dev/null)\"; p HOLD \"$([ -e /data/hellocar/.update-hold ] && echo 1 || echo 0)\"; p ROFAIL \"$([ -e /data/hellocar/.ro-restore-failed ] && echo 1 || echo 0)\"; p TX_PENDING \"$([ -e /data/hellocar/.update-pending ] && echo 1 || echo 0)\"; p TX_LOCK \"$([ -e /data/hellocar/.update-lock ] && echo 1 || echo 0)\"; p RESCUE_STATE \"$(cat /data/hellocar/.updater-rescue/state 2>/dev/null)\"; p ABLINE \"$(awk 'NF { print $1, $2, $3, $4, $5, NF; exit }' /data/hellocar/updater-ab/state 2>/dev/null)\"; p ROOT_OPTS \"$(awk '$2==\"/\"{print $4; exit}' /proc/mounts 2>/dev/null)\"; p DATA_AVAIL_KB \"$(df -Pk /data 2>/dev/null | awk 'NR==2 {print $4}')\"; p ROOT_AVAIL_KB \"$(df -Pk / 2>/dev/null | awk 'NR==2 {print $4}')\"; p SYSUNIT \"$([ -d /etc/systemd/system ] && echo 1 || echo 0)\"; p B1 \"$(sha256sum /data/hellocar/systemd/er6-autoupdate.service 2>/dev/null | awk '{print $1}')\"; p B2 \"$(sha256sum /data/hellocar/scripts/er6-autoupdate.sh 2>/dev/null | awk '{print $1}')\"; p B3 \"$(sha256sum /data/hellocar/media/screen_updating.h264 2>/dev/null | awk '{print $1}')\"; p B4 \"$(sha256sum /data/hellocar/systemd/er6-autoupdate.timer 2>/dev/null | awk '{print $1}')\"; p B5 \"$(sha256sum /data/hellocar/media/screen_updated.h264 2>/dev/null | awk '{print $1}')\";"
// BusyBox 1.20 ash on the car has no usable "command -v" (see er6-autoupdate.sh have()).
// A bare command -v marked every tool as missing; probe availability the same robust way.
#define CAPS_PROBE_CMD "p(){ printf '%s=%s\\n' \"$1\" \"$2\"; }; have(){ case \"$1\" in */*) [ -x \"$1\" ] && return 0 || return 1;; esac; command -v \"$1\" >/dev/null 2>&1 && return 0; which \"$1\" >/dev/null 2>&1 && return 0; for _d in /usr/local/sbin /usr/local/bin /usr/sbin /usr/bin /sbin /bin; do [ -x \"$_d/$1\" ] && return 0; done; return 1; }; p MISSING \"$(for x in openssl sha256sum cmp timeout flock sed awk tr wc curl gunzip tar base64 md5sum df; do have \"$x\" || printf '%s,' \"$x\"; done)\"; p TIMEOUT_K \"$(timeout -k 1 5 true >/dev/null 2>&1; echo $?)\"; p SHA_EMPTY \"$(sha256sum </dev/null 2>/dev/null | awk '{print $1}')\"; p OPENSSL_EMPTY \"$(openssl dgst -sha256 </dev/null 2>/dev/null | awk '{print $NF}')\"; cmp -s /dev/null /dev/null; p CMP_RC \"$?\"; ( exec 9>/dev/null; flock -n 9 >/dev/null 2>&1 ); p FLOCK_N_RC \"$?\";"
#define STATE_PROBE_MARKER "__ER6_STATE__"
#define CAPS_PROBE_MARKER "__ER6_CAPS__"
#define EXTRA_PROBE_CMD "p TRUSTC \"$(if [ -e /data/hellocar/ota-trust ] || [ -L /data/hellocar/ota-trust ] || { [ -f /data/hellocar/hellocar.env ] && grep -q HELLOCAR_AB_TRUST /data/hellocar/hellocar.env; }; then echo 1; else echo 0; fi)\"; p COMPAT22 \"$([ -e /data/hellocar/compat-v22 ] && echo 1 || echo 0)\"; p ABCONFLICT \"$(if [ -e /data/hellocar/scripts/er6-engine-v8.sh ] || [ -e /data/hellocar/updater-ab ]; then echo 1; else echo 0; fi)\"; p UNITSMATCH \"$(if cmp -s /etc/systemd/system/er6-autoupdate.timer /data/hellocar/systemd/er6-autoupdate.timer && cmp -s /etc/systemd/system/er6-autoupdate.service /data/hellocar/systemd/er6-autoupdate.service; then echo 1; else echo 0; fi)\";"
#define EXTRA_PROBE_MARKER "__ER6_EXTRA__"
#define EXTRA2_PROBE_CMD "p RECONFLICT \"$(if [ -e /data/hellocar/systemd/er6-update-recover.service ] || [ -e /etc/systemd/system/er6-update-recover.service ] || [ -e /data/hellocar/systemd/er6-autoupdate.service.d/10-recovery.conf ] || [ -e /data/hellocar/systemd/hellocar-daily.service.d/10-recovery.conf ] || [ -e /etc/systemd/system/er6-autoupdate.service.d/10-recovery.conf ] || [ -e /etc/systemd/system/hellocar-daily.service.d/10-recovery.conf ]; then echo 1; else echo 0; fi)\"; p GUARDCONFLICT \"$(if [ -e /etc/systemd/system/er6-updater-rescue.service ] || [ -L /etc/systemd/system/er6-updater-rescue.service ] || [ -e /etc/systemd/system/er6-autoupdate.service.d/05-updater-rescue.conf ] || [ -L /etc/systemd/system/er6-autoupdate.service.d/05-updater-rescue.conf ] || [ -e /etc/systemd/system/hellocar-daily.service.d/05-updater-rescue.conf ] || [ -L /etc/systemd/system/hellocar-daily.service.d/05-updater-rescue.conf ] || [ -e /etc/systemd/system/er6-update-recover.service.d/05-updater-rescue.conf ] || [ -L /etc/systemd/system/er6-update-recover.service.d/05-updater-rescue.conf ] || [ -e /etc/systemd/system/multi-user.target.wants/er6-updater-rescue.service ] || [ -L /etc/systemd/system/multi-user.target.wants/er6-updater-rescue.service ]; then echo 1; else echo 0; fi)\"; p SYSRO \"$(mp=$(awk -v p=/etc/systemd/system 'BEGIN{l=0} {m=$2; if(m==\"/\" || index(p,m)==1) { n=length(m); if(n>l) {l=n;mp=m} } } END { if(l>0) print mp }' /proc/mounts); [ -n \"$mp\" ] || mp=/; o=$(awk -v m=\"$mp\" '$2==m {print $4; exit}' /proc/mounts); case \",$o,\" in *,ro,*) echo 1;; *) echo 0;; esac)\"; p SYSAVAIL \"$(df -Pk /etc/systemd/system 2>/dev/null | awk 'NR==2 {print $4}')\"; p DAILYSTATE \"$(systemctl is-active hellocar-daily.service 2>/dev/null)\"; p UPDATESTATE \"$(systemctl is-active er6-autoupdate.service 2>/dev/null)\";"
#define EXTRA2_PROBE_MARKER "__ER6_EXTRA2__"
#define ENTRY_PROBE_CMD "p(){ printf '%s=%s\\n' \"$1\" \"$2\"; }; p AVFILE \"$([ -e /data/hellocar/AUTOUPDATE_VERSION ] && echo 1 || echo 0)\"; p ARTIFACTS \"$(n=0; for f in /data/hellocar/scripts/er6-autoupdate.sh /data/hellocar/systemd/er6-autoupdate.service /data/hellocar/systemd/er6-autoupdate.timer /etc/systemd/system/er6-autoupdate.service /etc/systemd/system/er6-autoupdate.timer; do [ -e \"$f\" ] && n=$((n+1)); done; echo $n)\"; p RESCUEDIR \"$([ -e /data/hellocar/.updater-rescue ] && echo 1 || echo 0)\"; p ABFILE \"$([ -e /data/hellocar/updater-ab/state ] && echo 1 || echo 0)\";"
#define ENTRY_PROBE_MARKER "__ER6_ENTRY__"
_Static_assert(sizeof(STATE_PROBE_CMD) + sizeof(STATE_PROBE_MARKER) + 16 < 2048, "STATE_PROBE_CMD exceeds cmd_wait line buffer");
_Static_assert(sizeof(CAPS_PROBE_CMD) + sizeof(CAPS_PROBE_MARKER) + 16 < 2048, "CAPS_PROBE_CMD exceeds cmd_wait line buffer");
_Static_assert(sizeof(EXTRA_PROBE_CMD) + sizeof(EXTRA_PROBE_MARKER) + 16 < 2048, "EXTRA_PROBE_CMD exceeds cmd_wait line buffer");
_Static_assert(sizeof(EXTRA2_PROBE_CMD) + sizeof(EXTRA2_PROBE_MARKER) + 16 < 2048, "EXTRA2_PROBE_CMD exceeds cmd_wait line buffer");
_Static_assert(sizeof(ENTRY_PROBE_CMD) + sizeof(ENTRY_PROBE_MARKER) + 16 < 2048, "ENTRY_PROBE_CMD exceeds cmd_wait line buffer");

static const char *install_state_name(int st) {
    switch (st) {
        case INSTALL_STATE_NOT_EXECUTED: return "NOT_EXECUTED";
        case INSTALL_STATE_FAILED: return "FAILED";
        case INSTALL_STATE_SUCCESS: return "SUCCESS";
        case INSTALL_STATE_UNKNOWN: return "UNKNOWN";
        default: return "UNKNOWN";
    }
}

// ---------------------------------------------------------------------------
// Read-only diagnostics: latest raw probe snapshot in RAM + live status text for the
// local GET-only HTTP page. Installer task writes; HTTP task only copies under the mutex.
// Raw responses are never dumped wholesale into the 24 KiB Flash log; concise verdict lines
// are appended there instead, so a blocked attempt cannot crowd out its final ERROR summary.
// ---------------------------------------------------------------------------
static SemaphoreHandle_t s_diag_lock = NULL;
static char s_diag_buf[ER6_DIAG_MAX + 1];
static size_t s_diag_len = 0;
static unsigned s_diag_generation = 0;
static bool s_diag_truncated = false;

static void diag_ensure_init(void) { if (s_diag_lock == NULL) s_diag_lock = xSemaphoreCreateMutex(); }
static void diag_lock(void) { if (s_diag_lock) xSemaphoreTake(s_diag_lock, portMAX_DELAY); }
static void diag_unlock(void) { if (s_diag_lock) xSemaphoreGive(s_diag_lock); }
static void diag_append_locked(const char *s, size_t n) {
    if (s == NULL || n == 0) return;
    if (s_diag_len >= ER6_DIAG_MAX) { s_diag_truncated = true; return; }
    size_t left = (size_t)ER6_DIAG_MAX - s_diag_len;
    if (n > left) { n = left; s_diag_truncated = true; }
    memcpy(s_diag_buf + s_diag_len, s, n);
    s_diag_len += n;
    s_diag_buf[s_diag_len] = 0;
}
static void diag_begin(const char *tag) {
    diag_ensure_init();
    diag_lock();
    s_diag_len = 0; s_diag_buf[0] = 0; s_diag_generation++; s_diag_truncated = false;
    char hdr[160];
    int n = snprintf(hdr, sizeof(hdr), "ER6_DIAG read-only probe snapshot generation=%u uptime_ms=%lld tag=%s\n",
                     s_diag_generation, (long long)(esp_timer_get_time() / 1000), tag ? tag : "?");
    if (n > 0) diag_append_locked(hdr, strlen(hdr));
    diag_unlock();
}
static void diag_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void diag_add(const char *fmt, ...) {
    if (fmt == NULL) return;
    char tmp[640];
    va_list ap; va_start(ap, fmt); vsnprintf(tmp, sizeof(tmp), fmt, ap); va_end(ap);
    diag_lock(); diag_append_locked(tmp, strlen(tmp)); diag_unlock();
}
static void diag_add_raw(const char *title, const char *raw) {
    diag_ensure_init();
    diag_lock();
    const char *t = title ? title : "raw";
    diag_append_locked("\n--- ", 5); diag_append_locked(t, strlen(t)); diag_append_locked(" (raw) ---\n", sizeof(" (raw) ---\n") - 1);
    if (raw && raw[0]) {
        size_t n = strlen(raw);
        diag_append_locked(raw, n);
        if (raw[n - 1] != '\n') diag_append_locked("\n", 1);
    } else {
        diag_append_locked("(empty response)\n", sizeof("(empty response)\n") - 1);
    }
    diag_unlock();
}

// Persist a compact verdict line to ER6LOG and mirror it into the RAM snapshot. Long raw
// responses stay in the snapshot; this line is bounded well below er6_log_esp_note's 320 B buffer.
static void diag_record_verdict(const char *tag, bool io_ok, bool ok, const char *detail) {
    const char *verdict = !io_ok ? "TIMEOUT" : (ok ? "PASS" : "FAIL");
    const char *det = (detail && detail[0]) ? detail : "";
    diag_add("EVAL %s io=%s verdict=%s%s%s\n", tag, io_ok ? "OK" : "TIMEOUT", verdict, det[0] ? " detail=" : "", det);
    er6_log_esp_note("ER6_DIAG %s io=%s verdict=%s%s%s", tag, io_ok ? "OK" : "TIMEOUT", verdict, det[0] ? " detail=" : "", det);
}

// Read-only getter for er6_web.c: copies the latest snapshot, always NUL-terminated.
size_t er6_diag_copy(char *dst, size_t cap) {
    if (dst == NULL || cap == 0) return 0;
    diag_ensure_init();
    diag_lock();
    size_t n = s_diag_len;
    if (n >= cap) n = cap - 1;
    memcpy(dst, s_diag_buf, n);
    dst[n] = 0;
    diag_unlock();
    return n;
}

// Read-only live status for GET /api/status. No network, shell, gate or Flash access.
void er6_live_status_text(char *out, size_t cap) {
    if (out == NULL || cap == 0) return;
    int op;
    taskENTER_CRITICAL(&s_state_mux); op = s_op_kind; taskEXIT_CRITICAL(&s_state_mux);
    diag_lock(); unsigned gen = s_diag_generation; size_t dlen = s_diag_len; bool dtrunc = s_diag_truncated; diag_unlock();
    snprintf(out, cap,
             "ER6 installer read-only status\n"
             "uptime_ms=%lld\n"
             "install_state=%s\n"
             "led=%s\n"
             "unknown_hold=%d\n"
             "installer_busy=%d\n"
             "diag_generation=%u\n"
             "diag_bytes=%u\n"
             "diag_truncated=%d\n"
             "http_readonly=1\n",
             (long long)(esp_timer_get_time() / 1000), install_state_name(s_install_state),
             led_signal_name(s_led_state), s_unknown_hold ? 1 : 0, op == OP_INSTALL ? 1 : 0,
             gen, (unsigned)dlen, dtrunc ? 1 : 0);
}

static void install_state_detail(char *out, int cap, const char *phase, const char *detail) {
    snprintf(out, (size_t)cap, "phase=%s%s%s", phase ? phase : "?",
             (detail && detail[0]) ? " " : "", (detail && detail[0]) ? detail : "");
}

// Append + flush an explicit state marker; true only when it reached Flash.
static bool install_state_mark(int st, const char *phase, const char *detail) {
    char d[320] = "";
    install_state_detail(d, sizeof(d), phase, detail);
    s_install_state = st;
    if (st == INSTALL_STATE_SUCCESS || st == INSTALL_STATE_NOT_EXECUTED)
        ESP_LOGI(TAG, "ER6_INSTALL_STATE=%s %s", install_state_name(st), d);
    else
        ESP_LOGE(TAG, "ER6_INSTALL_STATE=%s %s", install_state_name(st), d);
    bool ok = er6_log_esp_mark_install_state(install_state_name(st), d);
    if (!ok) ESP_LOGW(TAG, "INSTALL_STATE persistence failed: %s", install_state_name(st));
    return ok;
}

// One structured line in BOTH UART and Flash for every terminal outcome: exact state,
// LED signal and whether a human must intervene. The preceding state marker carries
// the phase/reason detail (also written to both logs).
static void install_state_signal_log(int st, int led, const char *phase) {
    const char *manual = (st == INSTALL_STATE_SUCCESS) ? "none" : "required";
    if (st == INSTALL_STATE_SUCCESS)
        ESP_LOGI(TAG, "ER6_SIGNAL state=%s led=%s manual=%s phase=%s",
                 install_state_name(st), led_signal_name(led), manual, phase ? phase : "?");
    else
        ESP_LOGE(TAG, "ER6_SIGNAL state=%s led=%s manual=%s phase=%s",
                 install_state_name(st), led_signal_name(led), manual, phase ? phase : "?");
    er6_log_esp_note("ER6_SIGNAL state=%s led=%s manual=%s phase=%s",
                     install_state_name(st), led_signal_name(led), manual, phase ? phase : "?");
}

static void install_state_fail_ex(int st, int led, const char *phase, const char *detail) {
    char d[320] = "";
    install_state_detail(d, sizeof(d), phase, detail);
    (void)install_state_mark(st, phase, detail);
    (void)led_publish(led);
    install_state_signal_log(st, led, phase);
    er6_log_esp_fail("ER6_INSTALL_STATE=%s %s", install_state_name(st), d);
}

// FAILED and pre-write upload/validation failures are definite failures -> red blinking.
// UNKNOWN is isolated (red solid), never treated as success or auto-retried.
static void install_state_fail(int st, const char *phase, const char *detail) {
    install_state_fail_ex(st, st == INSTALL_STATE_UNKNOWN ? LED_ISOLATED : LED_FAULT, phase, detail);
}

// Safety hold (blocked entry state, unknown evidence, no authorised package): stop with
// existing data intact. Not an explicit install failure -> red solid isolation.
static void install_state_hold(const char *phase, const char *detail) {
    install_state_fail_ex(INSTALL_STATE_NOT_EXECUTED, LED_ISOLATED, phase, detail);
}

static bool install_state_success(const char *phase, const char *detail) {
    char d[320] = "";
    install_state_detail(d, sizeof(d), phase, detail);

    // Fail closed before any success is recorded or displayed. GREEN_BLINK is the
    // normal working indication; it only checks the driver at this point.
    if (led_publish(LED_WORK) != ESP_OK) {
        install_state_fail(INSTALL_STATE_UNKNOWN, "led-preflight",
                           "acceptance passed but LED preflight (GREEN_BLINK) failed; success not reported");
        return false;
    }

    // Phase 1: persist a success candidate and seal NORMAL. No UART success line and
    // no green-solid LED are emitted before this durable seal succeeds. A power loss
    // after the marker but before seal leaves an unsealed SUCCESS -> previous state
    // UNKNOWN on the next boot (fail closed).
    bool marked = er6_log_esp_mark_install_state("SUCCESS", d);
    if (marked) {
        er6_log_esp_note("ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none phase=%s", phase ? phase : "?");
    }
    bool sealed = marked && er6_log_esp_finish_normal();
    if (!marked || !sealed) {
        // finish_normal frees the session even on failure: open a fresh append-only
        // record so an explicit UNKNOWN supersedes the failed success candidate.
        er6_log_esp_start_run();
        install_state_fail(INSTALL_STATE_UNKNOWN, "success-persist",
                           "strict success could not be durably marked and sealed NORMAL; not reporting SUCCESS");
        return false;
    }

    // Phase 2: the durable success record is sealed. Only now publish success: the
    // LED must accept the GREEN_SOLID frame. If it does not, append a new UNKNOWN
    // record to revoke the candidate; never report success on a driver failure.
    if (led_publish(LED_DONE) != ESP_OK) {
        er6_log_esp_start_run();
        install_state_fail(INSTALL_STATE_UNKNOWN, "led-success",
                           "sealed success candidate could not publish GREEN_SOLID; success revoked; manual intervention required");
        return false;
    }
    s_install_state = INSTALL_STATE_SUCCESS;
    ESP_LOGI(TAG, "ER6_INSTALL_STATE=SUCCESS %s", d);
    ESP_LOGI(TAG, "ER6_SIGNAL state=SUCCESS led=GREEN_SOLID manual=none phase=%s", phase ? phase : "?");
    return true;
}

static bool line_kv_get(const char *text, const char *key, char *dst, int cap) {
    if (!text || !key || !dst || cap <= 0) return false;
    dst[0] = 0;
    size_t kl = strlen(key);
    const char *p = text;
    bool found = false;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > kl && strncmp(p, key, kl) == 0 && p[kl] == '=') {
            size_t n = len - kl - 1;
            if (n > 0 && p[len - 1] == '\r') n--;
            if (found || n >= (size_t)cap) { dst[0] = 0; return false; } // duplicate/truncated field: malformed
            memcpy(dst, p + kl + 1, n);
            dst[n] = 0;
            found = true;
        }
        if (!e) break;
        p = e + 1;
    }
    return found;
}

static bool parse_uint32_text(const char *s, unsigned long *out) {
    if (!s || !s[0] || !out) return false;
    if (s[0] == '0' && s[1] != 0) return false;   // reject non-canonical leading zeros
    unsigned long v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        if (v > 100000000ul) return false;
        v = v * 10ul + (unsigned long)(*p - '0');
    }
    *out = v;
    return true;
}

static bool mount_opts_have_ro(const char *opts) {
    if (!opts) return false;
    const char *p = opts;
    while (*p) {
        while (*p == ',') p++;
        const char *s = p;
        while (*p && *p != ',') p++;
        if ((p - s) == 2 && s[0] == 'r' && s[1] == 'o') return true;
    }
    return false;
}

static bool kv_must_equal(const char *text, const char *key, const char *want, char *why, int whycap) {
    char v[256];
    if (!line_kv_get(text, key, v, sizeof(v))) { snprintf(why, (size_t)whycap, "%s missing", key); return false; }
    if (strcmp(v, want) != 0) { snprintf(why, (size_t)whycap, "%s=%s (want %s)", key, v, want); return false; }
    return true;
}

// Pre-install compatibility over the already-open read-only shell. Any missing,
// malformed or different field stops before a persistent write is sent.
static bool compat_probe_eval(const char *r, char *why, int whycap) {
    char v[256]; unsigned long n = 0;
    if (!kv_must_equal(r, "UID", COMPAT_EXPECT_UID, why, whycap)) return false;
    if (!kv_must_equal(r, "HOST", COMPAT_EXPECT_HOST, why, whycap)) return false;
    if (!kv_must_equal(r, "ARCH", COMPAT_EXPECT_ARCH, why, whycap)) return false;
    if (!kv_must_equal(r, "KREL", COMPAT_EXPECT_KREL, why, whycap)) return false;
    if (!kv_must_equal(r, "KVER", COMPAT_EXPECT_KVER, why, whycap)) return false;
    if (!kv_must_equal(r, "AUTOVER", "7", why, whycap)) return false;
    if (!kv_must_equal(r, "TIMER_ENABLED", "enabled", why, whycap)) return false;
    if (!kv_must_equal(r, "BT_ACTIVE", "active", why, whycap)) return false;
    if (!kv_must_equal(r, "HOLD", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "ROFAIL", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "TX_PENDING", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "TX_LOCK", "0", why, whycap)) return false;
    if (!line_kv_get(r, "RESCUE_STATE", v, sizeof(v))) { snprintf(why, (size_t)whycap, "RESCUE_STATE missing"); return false; }
    if (v[0] != 0 && strcmp(v, "v7") != 0) { snprintf(why, (size_t)whycap, "RESCUE_STATE=%s (want empty or v7)", v); return false; }
    if (!line_kv_get(r, "ROOT_OPTS", v, sizeof(v)) || !mount_opts_have_ro(v)) { snprintf(why, (size_t)whycap, "root is not read-only"); return false; }
    if (!line_kv_get(r, "DATA_AVAIL_KB", v, sizeof(v)) || !parse_uint32_text(v, &n)) { snprintf(why, (size_t)whycap, "DATA_AVAIL_KB missing/invalid"); return false; }
    if (n < COMPAT_MIN_DATA_KB) { snprintf(why, (size_t)whycap, "DATA_AVAIL_KB=%lu want>=%u", n, (unsigned)COMPAT_MIN_DATA_KB); return false; }
    if (!line_kv_get(r, "ROOT_AVAIL_KB", v, sizeof(v)) || !parse_uint32_text(v, &n)) { snprintf(why, (size_t)whycap, "ROOT_AVAIL_KB missing/invalid"); return false; }
    if (n < COMPAT_MIN_ROOT_KB) { snprintf(why, (size_t)whycap, "ROOT_AVAIL_KB=%lu want>=%u", n, (unsigned)COMPAT_MIN_ROOT_KB); return false; }
    if (!kv_must_equal(r, "SYSUNIT", "1", why, whycap)) return false;
    for (int i = 0; i < 5; i++) {
        char key[16]; snprintf(key, sizeof(key), "B%d", i + 1);
        if (!line_kv_get(r, key, v, sizeof(v)) || strcmp(v, COMPAT_V7_SHA256[i]) != 0) {
            snprintf(why, (size_t)whycap, "v7 baseline %s missing/mismatch", key); return false;
        }
    }
    return true;
}

static bool compat_caps_eval(const char *r, char *why, int whycap) {
    char v[256];
    if (!line_kv_get(r, "MISSING", v, sizeof(v))) { snprintf(why, (size_t)whycap, "MISSING field absent"); return false; }
    if (v[0] != 0) { snprintf(why, (size_t)whycap, "missing commands: %s", v); return false; }
    if (!kv_must_equal(r, "TIMEOUT_K", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "SHA_EMPTY", EMPTY_SHA256, why, whycap)) return false;
    if (!kv_must_equal(r, "OPENSSL_EMPTY", EMPTY_SHA256, why, whycap)) return false;
    if (!kv_must_equal(r, "CMP_RC", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "FLOCK_N_RC", "0", why, whycap)) return false;
    return true;
}


static bool identity_eval(const char *r, char *why, int whycap) {
    if (!kv_must_equal(r, "UID", COMPAT_EXPECT_UID, why, whycap)) return false;
    if (!kv_must_equal(r, "HOST", COMPAT_EXPECT_HOST, why, whycap)) return false;
    if (!kv_must_equal(r, "ARCH", COMPAT_EXPECT_ARCH, why, whycap)) return false;
    if (!kv_must_equal(r, "KREL", COMPAT_EXPECT_KREL, why, whycap)) return false;
    if (!kv_must_equal(r, "KVER", COMPAT_EXPECT_KVER, why, whycap)) return false;
    return true;
}

static bool systemd_state_known(const char *s) {
    return s && (strcmp(s, "active") == 0 || strcmp(s, "inactive") == 0);
}

static bool compat_extra1_eval(const char *r, char *why, int whycap) {
    if (!kv_must_equal(r, "TRUSTC", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "COMPAT22", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "ABCONFLICT", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "UNITSMATCH", "1", why, whycap)) return false;
    return true;
}

static bool compat_extra2_eval(const char *r, char *why, int whycap) {
    char v[256]; unsigned long n = 0;
    if (!kv_must_equal(r, "RECONFLICT", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "GUARDCONFLICT", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "SYSRO", "1", why, whycap)) return false;
    if (!line_kv_get(r, "SYSAVAIL", v, sizeof(v)) || !parse_uint32_text(v, &n)) {
        snprintf(why, (size_t)whycap, "SYSAVAIL missing/invalid"); return false;
    }
    if (n < COMPAT_MIN_ROOT_KB) {
        snprintf(why, (size_t)whycap, "SYSAVAIL=%lu want>=%u", n, (unsigned)COMPAT_MIN_ROOT_KB); return false;
    }
    if (!line_kv_get(r, "DAILYSTATE", v, sizeof(v)) || !systemd_state_known(v)) {
        snprintf(why, (size_t)whycap, "daily service state unknown"); return false;
    }
    if (!line_kv_get(r, "UPDATESTATE", v, sizeof(v)) || strcmp(v, "inactive") != 0) {
        snprintf(why, (size_t)whycap, "update service is not confirmed inactive"); return false;
    }
    return true;
}

static bool abline_ok(const char *s, unsigned long expected_version) {
    char active[8], vv[32], prev[8], pvv[32], floor[32], nf[16], extra[8];
    int n = sscanf(s, "%7s %31s %7s %31s %31s %15s %7s", active, vv, prev, pvv, floor, nf, extra);
    if (n != 6) return false;
    if (!(strcmp(active, "A") == 0 || strcmp(active, "B") == 0)) return false;
    if (!(strcmp(prev, "A") == 0 || strcmp(prev, "B") == 0)) return false;
    if (strcmp(active, prev) == 0) return false;
    unsigned long v = 0, pv = 0, fl = 0, nfv = 0;
    if (!parse_uint32_text(vv, &v) || v != expected_version) return false;
    if (!parse_uint32_text(nf, &nfv) || nfv != 5) return false;
    if (!parse_uint32_text(pvv, &pv) || pv >= v) return false;
    if (!parse_uint32_text(floor, &fl) || fl < v) return false;
    if (expected_version == AUTOUPDATE_WANT && (strcmp(active, "A") != 0 || strcmp(prev, "B") != 0 || pv != 0))
        return false;   // canonical healthy v8 seed is active=A, previous=B, prev_version=0
    return true;
}

// A structurally complete response that contradicts a success rule is definitely
// FAILED. Missing/truncated/malformed evidence is not proof of failure: return that
// as STRICT_UNKNOWN so UNKNOWN remains latched instead of enabling a later retry.
enum { STRICT_UNKNOWN = -1, STRICT_FAIL = 0, STRICT_PASS = 1 };

static bool strict_verify_eval(const char *r, char *why, int whycap) {
    char v[256]; unsigned long ver = 0;
    if (!identity_eval(r, why, whycap)) return false;
    if (!line_kv_get(r, "AUTOVER", v, sizeof(v)) || !parse_uint32_text(v, &ver)) {
        snprintf(why, (size_t)whycap, "AUTOVER missing/invalid"); return false;
    }
    if (ver < AUTOUPDATE_WANT) { snprintf(why, (size_t)whycap, "AUTOVER=%lu want>=%d", ver, AUTOUPDATE_WANT); return false; }
    if (!line_kv_get(r, "ABLINE", v, sizeof(v))) { snprintf(why, (size_t)whycap, "ABLINE missing"); return false; }
    if (v[0] == 0 || !abline_ok(v, ver)) {
        snprintf(why, (size_t)whycap, "updater-ab state missing/malformed/mismatched"); return false;
    }
    if (!kv_must_equal(r, "TIMER_ENABLED", "enabled", why, whycap)) return false;
    if (!kv_must_equal(r, "TIMER_ACTIVE", "active", why, whycap)) return false;
    if (!kv_must_equal(r, "BT_ACTIVE", "active", why, whycap)) return false;
    if (!kv_must_equal(r, "HOLD", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "ROFAIL", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "TX_PENDING", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "TX_LOCK", "0", why, whycap)) return false;
    if (!kv_must_equal(r, "RESCUE_STATE", "v8", why, whycap)) return false;
    if (!kv_must_equal(r, "RECOVERY_ACTIVE", "active", why, whycap)) return false;
    if (!line_kv_get(r, "ROOT_OPTS", v, sizeof(v)) || !mount_opts_have_ro(v)) {
        snprintf(why, (size_t)whycap, "root is not restored read-only"); return false;
    }
    return true;
}

static int strict_verify_status(const char *r, char *why, int whycap) {
    static const char *const keys[] = {"UID","HOST","ARCH","KREL","KVER",
                                       "AUTOVER","TIMER_ENABLED","TIMER_ACTIVE","HOLD","ROFAIL",
                                       "RESCUE_STATE","RECOVERY_ACTIVE","ROOT_OPTS","ABLINE",
                                       "BT_ACTIVE","TX_PENDING","TX_LOCK"};
    char v[256]; unsigned long ver = 0;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (!line_kv_get(r, keys[i], v, sizeof(v))) {
            snprintf(why, (size_t)whycap, "strict evidence missing/malformed: %s", keys[i]);
            return STRICT_UNKNOWN;
        }
    }
    if (!line_kv_get(r, "AUTOVER", v, sizeof(v)) || !parse_uint32_text(v, &ver)) {
        snprintf(why, (size_t)whycap, "AUTOVER missing/invalid"); return STRICT_UNKNOWN;
    }
    if (ver < AUTOUPDATE_WANT) { snprintf(why, (size_t)whycap, "AUTOVER=%lu want>=%d", ver, AUTOUPDATE_WANT); return STRICT_FAIL; }
    if (!line_kv_get(r, "ABLINE", v, sizeof(v)) || v[0] == 0 || !abline_ok(v, ver)) {
        snprintf(why, (size_t)whycap, "updater-ab state missing/malformed"); return STRICT_UNKNOWN;
    }
    if (strict_verify_eval(r, why, whycap)) return STRICT_PASS;
    return STRICT_FAIL;
}

// ---------------------------------------------------------------------------
// Unified install-entry state classification (read-only evidence only).
//
// Three recognised entry states (NOT_INSTALLED / V7_HEALTHY / V8_PLUS_HEALTHY)
// and five blocking states (version unknown / incomplete / upgrading /
// timeout-unconfirmed / configuration mismatch). A blocking verdict is final:
// the caller must stop, keep existing data and report the reason. No code in
// this block writes to the car or retries any command.
// ---------------------------------------------------------------------------
typedef enum {
    ENTRY_STATE_NOT_INSTALLED = 0,
    ENTRY_STATE_V7_HEALTHY,
    ENTRY_STATE_V8_PLUS_HEALTHY,
    ENTRY_STATE_BLOCKED_VERSION_UNKNOWN,
    ENTRY_STATE_BLOCKED_INCOMPLETE,
    ENTRY_STATE_BLOCKED_UPGRADING,
    ENTRY_STATE_BLOCKED_TIMEOUT_UNCONFIRMED,
    ENTRY_STATE_BLOCKED_CONFIG_MISMATCH
} install_entry_state_t;

static const char *entry_state_name(int st) {
    switch (st) {
        case ENTRY_STATE_NOT_INSTALLED: return "NOT_INSTALLED";
        case ENTRY_STATE_V7_HEALTHY: return "V7_HEALTHY";
        case ENTRY_STATE_V8_PLUS_HEALTHY: return "V8_PLUS_HEALTHY";
        case ENTRY_STATE_BLOCKED_VERSION_UNKNOWN: return "BLOCKED_VERSION_UNKNOWN";
        case ENTRY_STATE_BLOCKED_INCOMPLETE: return "BLOCKED_INCOMPLETE";
        case ENTRY_STATE_BLOCKED_UPGRADING: return "BLOCKED_UPGRADING";
        case ENTRY_STATE_BLOCKED_TIMEOUT_UNCONFIRMED: return "BLOCKED_TIMEOUT_UNCONFIRMED";
        case ENTRY_STATE_BLOCKED_CONFIG_MISMATCH: return "BLOCKED_CONFIG_MISMATCH";
        default: return "BLOCKED_VERSION_UNKNOWN";
    }
}

typedef struct {
    int state;                  // install_entry_state_t
    unsigned long version;      // valid only when version_known
    bool version_known;
    char reason[40];            // short stable reason code
    char detail[240];           // human-readable evidence
} install_entry_verdict_t;

static void entry_verdict_block(install_entry_verdict_t *v, int state,
                                const char *reason, const char *detail) {
    v->state = state;
    snprintf(v->reason, sizeof(v->reason), "%s", reason ? reason : "blocked");
    snprintf(v->detail, sizeof(v->detail), "%s", detail ? detail : "");
}

static bool entry_is_01(const char *s) {
    return s && (strcmp(s, "0") == 0 || strcmp(s, "1") == 0);
}

static bool entry_rescue_in_progress(const char *s) {
    return s && (strcmp(s, "preparing7") == 0 || strcmp(s, "preparing8") == 0 ||
                 strcmp(s, "upgrading") == 0 || strcmp(s, "rolling-back") == 0);
}

// Classify from a successful STATE probe plus the read-only presence probe.
// Missing/malformed evidence is always "version unknown" (never NOT_INSTALLED).
// timeout_unconfirmed represents the persisted post-write UNKNOWN latch.
static void install_entry_classify(const char *state, const char *presence, bool timeout_unconfirmed,
                                   install_entry_verdict_t *out) {
    memset(out, 0, sizeof(*out));
    entry_verdict_block(out, ENTRY_STATE_BLOCKED_VERSION_UNKNOWN, "version_unknown",
                        "no usable read-only state evidence");
    if (timeout_unconfirmed) {
        entry_verdict_block(out, ENTRY_STATE_BLOCKED_TIMEOUT_UNCONFIRMED, "timeout_unconfirmed",
                            "previous install result unconfirmed; only read-only strict verification may continue; no automatic retry");
        return;
    }
    if (!state || !state[0]) return;

    static const char *const required[] = {
        "UID","HOST","ARCH","KREL","KVER","AUTOVER","TIMER_ENABLED","TIMER_ACTIVE",
        "RECOVERY_ACTIVE","BT_ACTIVE","HOLD","ROFAIL","TX_PENDING","TX_LOCK",
        "RESCUE_STATE","ABLINE","ROOT_OPTS","DATA_AVAIL_KB","ROOT_AVAIL_KB","SYSUNIT",
        "B1","B2","B3","B4","B5"
    };
    static const char *const presence_required[] = {"AVFILE","ARTIFACTS","RESCUEDIR","ABFILE"};
    char v[256], why[240] = "", d[240] = "";
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        if (!line_kv_get(state, required[i], v, sizeof(v))) {
            snprintf(out->detail, sizeof(out->detail),
                     "state evidence missing/malformed: %s", required[i]);
            return;
        }
    }

    for (size_t i = 0; i < sizeof(presence_required) / sizeof(presence_required[0]); i++) {
        if (!presence || !line_kv_get(presence, presence_required[i], v, sizeof(v))) {
            snprintf(out->detail, sizeof(out->detail),
                     "presence evidence missing/malformed: %s", presence_required[i]);
            return;
        }
    }

    unsigned long artifacts = 0;
    if (!line_kv_get(presence, "AVFILE", v, sizeof(v)) || !entry_is_01(v)) {
        snprintf(out->detail, sizeof(out->detail), "invalid boolean evidence: AVFILE");
        return;
    }
    int avfile = v[0] - '0';
    if (!line_kv_get(presence, "ARTIFACTS", v, sizeof(v)) || !parse_uint32_text(v, &artifacts) || artifacts > 5) {
        snprintf(out->detail, sizeof(out->detail), "invalid count evidence: ARTIFACTS");
        return;
    }
    if (!line_kv_get(presence, "RESCUEDIR", v, sizeof(v)) || !entry_is_01(v)) {
        snprintf(out->detail, sizeof(out->detail), "invalid boolean evidence: RESCUEDIR");
        return;
    }
    int rescuedir = v[0] - '0';
    if (!line_kv_get(presence, "ABFILE", v, sizeof(v)) || !entry_is_01(v)) {
        snprintf(out->detail, sizeof(out->detail), "invalid boolean evidence: ABFILE");
        return;
    }
    int abfile = v[0] - '0';

    char autover[256] = "", timeren[256] = "", rescue[256] = "", abline[256] = "";
    char txp[256] = "", txl[256] = "";
    (void)line_kv_get(state, "AUTOVER", autover, sizeof(autover));
    (void)line_kv_get(state, "TIMER_ENABLED", timeren, sizeof(timeren));
    (void)line_kv_get(state, "RESCUE_STATE", rescue, sizeof(rescue));
    (void)line_kv_get(state, "ABLINE", abline, sizeof(abline));
    (void)line_kv_get(state, "TX_PENDING", txp, sizeof(txp));
    (void)line_kv_get(state, "TX_LOCK", txl, sizeof(txl));

    if (!identity_eval(state, why, sizeof(why))) {
        entry_verdict_block(out, ENTRY_STATE_BLOCKED_CONFIG_MISMATCH, "target_identity", why);
        return;
    }

    if (avfile == 0) {
        if (autover[0]) {
            snprintf(d, sizeof(d), "AUTOVER=%.80s but AUTOUPDATE_VERSION is absent", autover);
            entry_verdict_block(out, ENTRY_STATE_BLOCKED_VERSION_UNKNOWN, "version_contradiction", d);
            return;
        }
        if (artifacts == 0 && rescuedir == 0 && abfile == 0 && rescue[0] == 0 && abline[0] == 0 &&
            strcmp(timeren, "enabled") != 0) {
            entry_verdict_block(out, ENTRY_STATE_NOT_INSTALLED, "not_installed",
                                "no AUTOUPDATE_VERSION, updater artifacts, rescue/AB state or enabled updater timer");
        } else {
            snprintf(d, sizeof(d), "version file absent but install remnants exist (artifacts=%lu rescuedir=%d abfile=%d rescue=%.32s timer_enabled=%.20s)",
                     artifacts, rescuedir, abfile, rescue, timeren);
            entry_verdict_block(out, ENTRY_STATE_BLOCKED_INCOMPLETE, "not_installed_with_remnants", d);
        }
        return;
    }

    if (!parse_uint32_text(autover, &out->version)) {
        entry_verdict_block(out, ENTRY_STATE_BLOCKED_VERSION_UNKNOWN, "version_malformed",
                            "AUTOUPDATE_VERSION exists but its value is empty or malformed");
        return;
    }
    out->version_known = true;

    if (entry_rescue_in_progress(rescue)) {
        snprintf(d, sizeof(d), "RESCUE_STATE=%.48s; updater transition is not committed", rescue);
        entry_verdict_block(out, ENTRY_STATE_BLOCKED_UPGRADING, "rescue_transition_in_progress", d);
        return;
    }
    if (strcmp(txp, "1") == 0 || strcmp(txl, "1") == 0) {
        snprintf(d, sizeof(d), "install has active update transaction markers (TX_PENDING=%.8s TX_LOCK=%.8s)", txp, txl);
        entry_verdict_block(out, ENTRY_STATE_BLOCKED_UPGRADING, "update_transaction_in_progress", d);
        return;
    }

    if (out->version == 7) {
        char bad[16] = "";
        for (int i = 0; i < 5; i++) {
            char key[4] = { 'B', (char)('1' + i), 0, 0 };
            if (!line_kv_get(state, key, v, sizeof(v)) || strcmp(v, COMPAT_V7_SHA256[i]) != 0) {
                snprintf(bad, sizeof(bad), "%s", key);
                break;
            }
        }
        if (bad[0]) {
            snprintf(d, sizeof(d), "v7 baseline %s is missing or does not match v7.sha256", bad);
            entry_verdict_block(out, ENTRY_STATE_BLOCKED_INCOMPLETE, "v7_baseline_mismatch", d);
            return;
        }
        if (abfile != 0) {
            entry_verdict_block(out, ENTRY_STATE_BLOCKED_CONFIG_MISMATCH, "v7_with_ab_state",
                                "v7 install unexpectedly has updater-ab/state");
            return;
        }
        if (!(rescue[0] == 0 || strcmp(rescue, "v7") == 0)) {
            snprintf(d, sizeof(d), "v7 install has non-v7 RESCUE_STATE=%.48s", rescue);
            entry_verdict_block(out, ENTRY_STATE_BLOCKED_CONFIG_MISMATCH, "v7_rescue_state_mismatch", d);
            return;
        }
        entry_verdict_block(out, ENTRY_STATE_V7_HEALTHY, "v7_baseline_ok",
                            "installed v7 baseline intact; v8 upgrade preconditions are gated separately before any write");
        return;
    }

    if (out->version >= 8) {
        if (abfile == 0 || abline[0] == 0 || rescue[0] == 0 || rescuedir == 0 || artifacts != 5) {
            snprintf(d, sizeof(d), "v8+ install lacks committed rescue/AB evidence or complete updater artifacts (abfile=%d rescuedir=%d artifacts=%lu rescue=%.32s abline=%.64s)",
                     abfile, rescuedir, artifacts, rescue, abline);
            entry_verdict_block(out, ENTRY_STATE_BLOCKED_INCOMPLETE, "v8_state_incomplete", d);
            return;
        }
        int sv = strict_verify_status(state, why, sizeof(why));
        if (sv == STRICT_PASS) {
            entry_verdict_block(out, ENTRY_STATE_V8_PLUS_HEALTHY, "v8_plus_healthy",
                                "strict existing-install verification passed; skip installation, do not overwrite or downgrade");
        } else if (sv == STRICT_UNKNOWN) {
            snprintf(d, sizeof(d), "strict evidence incomplete/malformed: %.150s", why);
            entry_verdict_block(out, ENTRY_STATE_BLOCKED_VERSION_UNKNOWN, "v8_evidence_incomplete", d);
        } else {
            snprintf(d, sizeof(d), "v8+ state fails strict health verification: %.150s", why);
            entry_verdict_block(out, ENTRY_STATE_BLOCKED_CONFIG_MISMATCH, "v8_unhealthy", d);
        }
        return;
    }

    entry_verdict_block(out, ENTRY_STATE_BLOCKED_VERSION_UNKNOWN, "unsupported_version",
                        "installed AUTOVER is below v7; no supported branch");
}

// The single precondition gate every executable branch must pass before any
// persistent write. The only branch that exists in this build is v7 -> v8; a
// future manufacturer-authorised, compatibility-verified fresh-install package
// must call this same gate rather than installing on its own.
static bool install_entry_execution_gate_eval(const char *state, const char *caps,
                                              const char *extra1, const char *extra2,
                                              char *why, int whycap) {
    if (!identity_eval(state, why, whycap)) return false;
    if (!compat_probe_eval(state, why, whycap)) return false;
    if (!compat_caps_eval(caps, why, whycap)) return false;
    if (!compat_extra1_eval(extra1, why, whycap)) return false;
    if (!compat_extra2_eval(extra2, why, whycap)) return false;
    return true;
}

static void install_entry_log_state(const install_entry_verdict_t *v) {
    char ver[32] = "unknown";
    if (v->version_known) snprintf(ver, sizeof(ver), "%lu", v->version);
    ESP_LOGI(TAG, "ER6_ENTRY_STATE=%s version=%s reason=%s detail=%s",
             entry_state_name(v->state), ver, v->reason, v->detail);
    er6_log_esp_note("ER6_ENTRY_STATE=%s version=%s reason=%s detail=%s",
                     entry_state_name(v->state), ver, v->reason, v->detail);
}

// Shared success acceptance for the post-install and read-only recovery paths:
// exactly the same V8_PLUS_HEALTHY verdict the installed fast path uses. Only a
// complete STATE + ENTRY presence probe pair can pass; missing/malformed evidence
// maps to UNKNOWN (keep the latch), any other negative to FAILED.
static int install_acceptance_eval(const char *state, const char *presence,
                                   install_entry_verdict_t *ev) {
    install_entry_classify(state, presence, false, ev);
    if (ev->state == ENTRY_STATE_V8_PLUS_HEALTHY) return STRICT_PASS;
    if (ev->state == ENTRY_STATE_BLOCKED_VERSION_UNKNOWN ||
        ev->state == ENTRY_STATE_BLOCKED_TIMEOUT_UNCONFIRMED) return STRICT_UNKNOWN;
    return STRICT_FAIL;
}

// Parse the exact AU_RC=<integer> line emitted by install.sh's wrapper.
static bool parse_au_rc(const char *resp, int *out) {
    bool found = false; int rc = 0;
    for (const char *p = resp; p && *p; ) {
        const char *q = strstr(p, "AU_RC="); if (!q) break;
        if (q == resp || q[-1] == '\n' || q[-1] == '\r') {
            const char *s = q + 6;
            char *end = NULL; long v = strtol(s, &end, 10);
            if (end != s && (*end == '\n' || *end == '\r' || *end == 0) && v >= 0 && v <= 255) { found = true; rc = (int)v; }
        }
        p = q + 6;
    }
    if (found && out) *out = rc;
    return found;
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
    if (blen <= 0 || (blen % 4) != 0) {
        ESP_LOGE(TAG, "bad embedded base64 length %d", blen);
        install_state_fail(INSTALL_STATE_NOT_EXECUTED, "upload", "invalid embedded base64; install.sh not sent");
        return INSTALL_STATE_NOT_EXECUTED;
    }
    er6_log_esp_note("install: uploading embedded er6-autoupdate (%d b64 chars)", blen);
    char md5[64] = {0};
    int mlen = (int)(autoupdate_md5_txt_end - autoupdate_md5_txt_start);
    if (mlen > 63) mlen = 63;
    memcpy(md5, autoupdate_md5_txt_start, mlen);
    for (int i = 0; i < mlen; i++) if (md5[i] == '\n' || md5[i] == '\r' || md5[i] == ' ') md5[i] = 0;

    ESP_LOGI(TAG, "uploading er6-autoupdate (%d base64 chars, md5 %s)", blen, md5);

    if (!cmd_wait(s, resp, sizeof(resp), "rm -f /tmp/er6au.b64", "__AU0__", 10000)) {
        ESP_LOGE(TAG, "step 0 timeout");
        install_state_fail(INSTALL_STATE_NOT_EXECUTED, "upload-step0", "failed before install.sh; no persistent write sent");
        return INSTALL_STATE_NOT_EXECUTED;
    }
    const int CHUNK = 900;
    int lines = (blen + CHUNK - 1) / CHUNK;   // each echo line appends one trailing newline
    char line[1024];
    for (int off = 0; off < blen; off += CHUNK) {
        int n = blen - off;
        if (n > CHUNK) n = CHUNK;
        snprintf(line, sizeof(line), "echo '%.*s' >> /tmp/er6au.b64\n", n, b64 + off);
        if (send_all(s, line, strlen(line), 10000) != 0) {
            ESP_LOGE(TAG, "send fail");
            install_state_fail(INSTALL_STATE_NOT_EXECUTED, "upload-send", "failed before install.sh; no persistent write sent");
            return INSTALL_STATE_NOT_EXECUTED;
        }
    }
    if (!cmd_wait(s, resp, sizeof(resp), "wc -c < /tmp/er6au.b64", "__AU1__", 30000)) {
        ESP_LOGE(TAG, "step 1 timeout");
        install_state_fail(INSTALL_STATE_NOT_EXECUTED, "upload-step1", "failed before install.sh; no persistent write sent");
        return INSTALL_STATE_NOT_EXECUTED;
    }
    {
        char want[16];
        snprintf(want, sizeof(want), "%d", blen + lines);
        if (!strstr(resp, want)) {
            ESP_LOGE(TAG, "b64 size mismatch: %s (want %d)", resp, blen + lines);
            install_state_fail(INSTALL_STATE_NOT_EXECUTED, "upload-size", "uploaded base64 size mismatch; install.sh not sent");
            return INSTALL_STATE_NOT_EXECUTED;
        }
    }
    if (!cmd_wait(s, resp, sizeof(resp),
                  "base64 -d /tmp/er6au.b64 > /tmp/er6au.tgz; md5sum /tmp/er6au.tgz", "__AU2__", 30000)) {
        ESP_LOGE(TAG, "step 2 timeout");
        install_state_fail(INSTALL_STATE_NOT_EXECUTED, "upload-step2", "failed before install.sh; no persistent write sent");
        return INSTALL_STATE_NOT_EXECUTED;
    }
    if (!strstr(resp, md5)) {
        ESP_LOGE(TAG, "md5 mismatch: %s", resp);
        er6_log_esp_note("install: uploaded package md5 mismatch");
        install_state_fail(INSTALL_STATE_NOT_EXECUTED, "upload-md5", "uploaded package md5 mismatch; install.sh not sent");
        return INSTALL_STATE_NOT_EXECUTED;
    }
    er6_log_esp_note("install: upload size + md5 OK");

    // From here on a persistent write may start. Persist UNKNOWN BEFORE sending
    // install.sh and treat any lost/malformed answer as UNKNOWN: never auto-retry.
    (void)led_publish(LED_ISOLATED);
    if (!install_state_mark(INSTALL_STATE_UNKNOWN, "write-precondition",
                            "install.sh may start; result unconfirmed until strict verify; no automatic retry")) {
        install_state_fail(INSTALL_STATE_NOT_EXECUTED, "persist-unknown",
                           "cannot durably record UNKNOWN; install.sh not sent");
        return INSTALL_STATE_NOT_EXECUTED;
    }
    install_state_signal_log(INSTALL_STATE_UNKNOWN, LED_ISOLATED, "write-precondition");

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
    if (!cmd_wait(s, resp, sizeof(resp), step3_cmd, "__AU3__", s_step3_timeout_ms)) {
        ESP_LOGE(TAG, "step 3 timeout/disconnect after install.sh may have started");
        install_state_fail(INSTALL_STATE_UNKNOWN, "write-timeout",
                           "install.sh sent; response timeout/disconnect; no automatic retry");
        return INSTALL_STATE_UNKNOWN;
    }
    ESP_LOGI(TAG, "install.sh output: %.300s", resp);
    int au_rc = 0;
    if (!parse_au_rc(resp, &au_rc)) {
        ESP_LOGE(TAG, "install.sh returned no complete AU_RC line; state stays UNKNOWN");
        install_state_fail(INSTALL_STATE_UNKNOWN, "write-no-result",
                           "install.sh sent; response lacked a complete AU_RC line; no automatic retry");
        return INSTALL_STATE_UNKNOWN;
    }
    if (au_rc != 0) {
        char detail[180];
        snprintf(detail, sizeof(detail), "install.sh explicit failure AU_RC=%d; updates not accepted", au_rc);
        install_state_fail(INSTALL_STATE_FAILED, "install-sh", detail);
        return INSTALL_STATE_FAILED;
    }
    er6_log_esp_note("install: install.sh reported AU_RC=0; strict postconditions still required");
    if (!cmd_wait(s, resp, sizeof(resp), STATE_PROBE_CMD, STATE_PROBE_MARKER, 30000)) {
        ESP_LOGE(TAG, "post-install strict verification timeout/disconnect");
        install_state_fail(INSTALL_STATE_UNKNOWN, "verify-timeout",
                           "AU_RC=0 but strict verification unreachable; no automatic retry");
        return INSTALL_STATE_UNKNOWN;
    }
    static char presence[1024];
    if (!cmd_wait(s, presence, sizeof(presence), ENTRY_PROBE_CMD, ENTRY_PROBE_MARKER, 15000)) {
        ESP_LOGE(TAG, "post-install acceptance presence probe timeout/disconnect");
        install_state_fail(INSTALL_STATE_UNKNOWN, "verify-presence-timeout",
                           "AU_RC=0 but unified acceptance presence probe unreachable; no automatic retry");
        return INSTALL_STATE_UNKNOWN;
    }
    install_entry_verdict_t ev;
    int sv = install_acceptance_eval(resp, presence, &ev);
    install_entry_log_state(&ev);
    if (sv == STRICT_UNKNOWN) {
        char detail[360];
        snprintf(detail, sizeof(detail), "post-install unified acceptance evidence incomplete/malformed: %s", ev.detail);
        ESP_LOGE(TAG, "%s", detail);
        install_state_fail(INSTALL_STATE_UNKNOWN, "post-verify-inconclusive", detail);
        return INSTALL_STATE_UNKNOWN;
    }
    if (sv == STRICT_FAIL) {
        char detail[360];
        snprintf(detail, sizeof(detail), "post-install unified acceptance failed: %s", ev.detail);
        ESP_LOGE(TAG, "%s", detail);
        install_state_fail(INSTALL_STATE_FAILED, "post-verify", detail);
        return INSTALL_STATE_FAILED;
    }
    if (!install_state_success("post-verify",
            "unified strict acceptance passed: identity, version/AB, timer enabled, BT active, no hold, tx quiescent, rescue v8, root ro, artifacts"))
        return INSTALL_STATE_UNKNOWN;
    return INSTALL_STATE_SUCCESS;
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
//
// Unified read-only entry: STATE probe + presence probe -> install_entry_classify().
//   V8_PLUS_HEALTHY -> skip the installation and report strict success (no write);
//   V7_HEALTHY      -> run every v8 upgrade precondition, then the single execution gate;
//   NOT_INSTALLED   -> refuse: no manufacturer-authorised, verified-compatible fresh package;
//   any BLOCKED_*   -> stop, report the reason and keep existing data untouched.
// Only install_entry_execution_gate_eval() may unlock install_autoupdate().
// Return PASS (1), a proved precondition failure (0), or an evidence timeout (-1).
// A timeout is not proof of incompatibility: it must remain a blocked unknown.
enum { ENTRY_GATE_IO_UNKNOWN = -1, ENTRY_GATE_FAIL = 0, ENTRY_GATE_PASS = 1 };
static int install_entry_v7_gate_probes(int s, const char *state_resp, char *why, int whycap) {
    static char caps[1024], extra1[1024], extra2[2048];
    char id_why[192] = "", compat_why[192] = "", caps_why[192] = "", e1_why[192] = "", e2_why[192] = "";
    bool id_ok = identity_eval(state_resp, id_why, sizeof(id_why));
    bool compat_ok = compat_probe_eval(state_resp, compat_why, sizeof(compat_why));
    diag_add("EVAL identity=%s%s%s\n", id_ok ? "PASS" : "FAIL", id_ok ? "" : " detail=", id_ok ? "" : id_why);
    diag_add("EVAL state_compat=%s%s%s\n", compat_ok ? "PASS" : "FAIL", compat_ok ? "" : " detail=", compat_ok ? "" : compat_why);
    er6_log_esp_note("ER6_DIAG identity=%s%s%s", id_ok ? "PASS" : "FAIL", id_ok ? "" : " detail=", id_ok ? "" : id_why);
    er6_log_esp_note("ER6_DIAG state_compat=%s%s%s", compat_ok ? "PASS" : "FAIL", compat_ok ? "" : " detail=", compat_ok ? "" : compat_why);

    // Diagnostic policy: attempt every read-only probe once per connection even when an
    // earlier precondition failed, so one car visit yields all findings. Nothing below writes
    // to the car; install_autoupdate is still reached only when the gate verdict is PASS.
    bool caps_io = cmd_wait(s, caps, sizeof(caps), CAPS_PROBE_CMD, CAPS_PROBE_MARKER, 15000);
    bool caps_ok = false;
    if (!caps_io) snprintf(caps_why, sizeof(caps_why), "dependency capability probe timeout/disconnect");
    else caps_ok = compat_caps_eval(caps, caps_why, sizeof(caps_why));
    diag_add_raw(caps_io ? "CAPS" : "CAPS timeout/partial", caps);
    diag_record_verdict("caps", caps_io, caps_ok, caps_why);

    bool e1_io = cmd_wait(s, extra1, sizeof(extra1), EXTRA_PROBE_CMD, EXTRA_PROBE_MARKER, 15000);
    bool e1_ok = false;
    if (!e1_io) snprintf(e1_why, sizeof(e1_why), "backup/restore conflict probe timeout/disconnect");
    else e1_ok = compat_extra1_eval(extra1, e1_why, sizeof(e1_why));
    diag_add_raw(e1_io ? "EXTRA" : "EXTRA timeout/partial", extra1);
    diag_record_verdict("extra1", e1_io, e1_ok, e1_why);

    bool e2_io = cmd_wait(s, extra2, sizeof(extra2), EXTRA2_PROBE_CMD, EXTRA2_PROBE_MARKER, 15000);
    bool e2_ok = false;
    if (!e2_io) snprintf(e2_why, sizeof(e2_why), "recovery precondition probe timeout/disconnect");
    else e2_ok = compat_extra2_eval(extra2, e2_why, sizeof(e2_why));
    diag_add_raw(e2_io ? "EXTRA2" : "EXTRA2 timeout/partial", extra2);
    diag_record_verdict("extra2", e2_io, e2_ok, e2_why);

    // Preserve original fail-closed precedence: the first non-passing stage in gate order
    // decides FAIL vs IO_UNKNOWN (an earlier explicit failure stays a failure even if a later
    // probe times out; an earlier timeout stays unknown even if a later probe returns bad data).
    if (!id_ok) { snprintf(why, (size_t)whycap, "%s", id_why); return ENTRY_GATE_FAIL; }
    if (!compat_ok) { snprintf(why, (size_t)whycap, "%s", compat_why); return ENTRY_GATE_FAIL; }
    if (!caps_io) { snprintf(why, (size_t)whycap, "%s", caps_why); return ENTRY_GATE_IO_UNKNOWN; }
    if (!caps_ok) { snprintf(why, (size_t)whycap, "%s", caps_why); return ENTRY_GATE_FAIL; }
    if (!e1_io) { snprintf(why, (size_t)whycap, "%s", e1_why); return ENTRY_GATE_IO_UNKNOWN; }
    if (!e1_ok) { snprintf(why, (size_t)whycap, "%s", e1_why); return ENTRY_GATE_FAIL; }
    if (!e2_io) { snprintf(why, (size_t)whycap, "%s", e2_why); return ENTRY_GATE_IO_UNKNOWN; }
    if (!e2_ok) { snprintf(why, (size_t)whycap, "%s", e2_why); return ENTRY_GATE_FAIL; }
    // Final check through the one shared gate (keeps the original single decision point).
    if (!install_entry_execution_gate_eval(state_resp, caps, extra1, extra2, why, whycap)) return ENTRY_GATE_FAIL;
    return ENTRY_GATE_PASS;
}

static int install_on_socket(int s, const char *ip, int port) {
    static char state_resp[4096];
    static char presence[1024];
    ESP_LOGI(TAG, "connected to %s:%d", ip, port);
    diag_begin("install_on_socket");
    vTaskDelay(pdMS_TO_TICKS(3000)); // warmup: let the shell pipe settle
    int result = INSTALL_STATE_UNKNOWN;
    char why[240] = "";
    bool state_io = cmd_wait(s, state_resp, sizeof(state_resp), STATE_PROBE_CMD, STATE_PROBE_MARKER, 30000);
    diag_add_raw(state_io ? "STATE" : "STATE timeout/partial", state_resp);
    if (!state_io) {
        diag_add("EVAL state_probe=TIMEOUT detail=preflight state query timeout/disconnect\n");
        ESP_LOGE(TAG, "preflight state query timeout/disconnect");
        install_state_hold("preflight-io",
                           "state/compatibility query failed before any write; install.sh not sent");
        result = INSTALL_STATE_NOT_EXECUTED;
    } else {
        bool entry_io = cmd_wait(s, presence, sizeof(presence), ENTRY_PROBE_CMD, ENTRY_PROBE_MARKER, 15000);
        diag_add_raw(entry_io ? "ENTRY" : "ENTRY timeout/partial", presence);
        if (!entry_io) {
            diag_add("EVAL entry_probe=TIMEOUT detail=preflight presence query timeout/disconnect\n");
            ESP_LOGE(TAG, "preflight presence query timeout/disconnect");
            install_state_hold("entry-presence-io",
                               "install presence query failed before any write; install.sh not sent");
            result = INSTALL_STATE_NOT_EXECUTED;
        } else {
            install_entry_verdict_t ev;
            install_entry_classify(state_resp, presence, s_unknown_hold, &ev);
            install_entry_log_state(&ev);
            char vtxt[32] = "unknown";
            if (ev.version_known) snprintf(vtxt, sizeof(vtxt), "%lu", ev.version);
            diag_add("EVAL entry_classify state=%s version=%s reason=%s detail=%s\n",
                     entry_state_name(ev.state), vtxt, ev.reason, ev.detail);
            if (ev.state == ENTRY_STATE_V8_PLUS_HEALTHY) {
                ESP_LOGI(TAG, "ER6_ENTRY_DECISION=SKIP_HEALTHY state=V8_PLUS_HEALTHY version=%lu; no write", ev.version);
                er6_log_esp_note("ER6_ENTRY_DECISION=SKIP_HEALTHY state=V8_PLUS_HEALTHY version=%lu; do not overwrite/downgrade", ev.version);
                result = install_state_success("preflight-skip",
                             "existing v8+ healthy; installation skipped; no overwrite or downgrade")
                             ? INSTALL_STATE_SUCCESS : INSTALL_STATE_UNKNOWN;
            } else if (ev.state == ENTRY_STATE_NOT_INSTALLED) {
                ESP_LOGE(TAG, "ER6_ENTRY_DECISION=REFUSE_FRESH_UNSUPPORTED state=NOT_INSTALLED");
                er6_log_esp_note("ER6_ENTRY_DECISION=REFUSE_FRESH_UNSUPPORTED; 未安装：暂不支持首次安装（缺少厂家授权且已验证兼容的全新安装包）");
                install_state_hold("entry-fresh-unsupported",
                                   "未安装：暂不支持首次安装（缺少厂家授权且已验证兼容的全新安装包）");
                result = INSTALL_STATE_NOT_EXECUTED;
            } else if (ev.state == ENTRY_STATE_V7_HEALTHY) {
                int gr = install_entry_v7_gate_probes(s, state_resp, why, sizeof(why));
                if (gr != ENTRY_GATE_PASS) {
                    char detail[360];
                    const char *estate = (gr == ENTRY_GATE_IO_UNKNOWN) ? "BLOCKED_VERSION_UNKNOWN" : "BLOCKED_CONFIG_MISMATCH";
                    const char *reason = (gr == ENTRY_GATE_IO_UNKNOWN) ? "gate_evidence_timeout" : "upgrade_preconditions";
                    snprintf(detail, sizeof(detail), "v7->v8 upgrade gate %s: %s",
                             gr == ENTRY_GATE_IO_UNKNOWN ? "evidence timeout" : "failed", why);
                    ESP_LOGE(TAG, "ER6_ENTRY_DECISION=STOP state=%s reason=%s detail=%s", estate, reason, detail);
                    er6_log_esp_note("ER6_ENTRY_DECISION=STOP state=%s reason=%s; existing data preserved; awaiting confirmed recovery plan: %s", estate, reason, detail);
                    install_state_hold(gr == ENTRY_GATE_IO_UNKNOWN ? "entry-gate-io" : "entry-gate", detail);
                    result = INSTALL_STATE_NOT_EXECUTED;
                } else {
                    ESP_LOGI(TAG, "ER6_ENTRY_DECISION=UPGRADE_V7_TO_V8 gate=PASS version=7");
                    er6_log_esp_note("ER6_ENTRY_DECISION=UPGRADE_V7_TO_V8 gate=PASS (identity/auth/compat/backup/recovery all passed)");
                    result = install_autoupdate(s);
                }
            } else {
                char detail[360];
                snprintf(detail, sizeof(detail), "%s reason=%s: %s", entry_state_name(ev.state), ev.reason, ev.detail);
                ESP_LOGE(TAG, "ER6_ENTRY_DECISION=STOP state=%s", detail);
                er6_log_esp_note("ER6_ENTRY_DECISION=STOP %s; existing data preserved; awaiting confirmed recovery plan", detail);
                if (ev.state == ENTRY_STATE_BLOCKED_TIMEOUT_UNCONFIRMED) {
                    install_state_fail(INSTALL_STATE_UNKNOWN, "entry-blocked", detail);
                    result = INSTALL_STATE_UNKNOWN;
                } else {
                    install_state_hold("entry-blocked", detail);
                    result = INSTALL_STATE_NOT_EXECUTED;
                }
            }
        }
    }
    close(s);
    ESP_LOGI(TAG, "install_on_socket: port=%d outcome=%s", port, install_state_name(result));
    return result;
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

// Try to verify/install on real ESP32 SoftAP clients. 4445 is probed first; 4444 is
// a one-shot listener so the successful connect itself becomes the check/install socket.
// Returns INSTALL_STATE_* from the first connected shell, or NO_TARGET if none connects.
static int ap_try_install(void) {
    char ips[AP_MAX_IPS][16];
    int n = ap_get_client_ips(ips, AP_MAX_IPS);
    if (n == 0) return INSTALL_STATE_NO_TARGET;
    for (int i = 0; i < n; i++) {
        int s = connect_port(ips[i], 4445, 300);
        if (s >= 0) {
            ESP_LOGI(TAG, "AP client 4445 shell %s", ips[i]);
            remember_car_ip(ips[i]);
            return install_on_socket(s, ips[i], 4445);
        }
    }
    for (int i = 0; i < n; i++) {
        int s = connect_port(ips[i], 4444, 500);
        if (s >= 0) {
            ESP_LOGI(TAG, "AP client 4444 one-shot shell %s", ips[i]);
            remember_car_ip(ips[i]);
            return install_on_socket(s, ips[i], 4444);
        }
    }
    return INSTALL_STATE_NO_TARGET;
}

// Look for the head unit's shell among real clients of our pure SoftAP. Caller owns the
// operation gate (OP_INSTALL). Returns an INSTALL_STATE_* value or NO_TARGET.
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

// ---------------------------------------------------------------------------
// Installer task
enum { INSTALL_ATTEMPT_RETRY = 0, INSTALL_ATTEMPT_DONE, INSTALL_ATTEMPT_STOP, INSTALL_ATTEMPT_UNKNOWN };

// One complete installer round under the OP_INSTALL gate. The per-socket path performs
// the strict verify/compat checks and records the terminal state; this wrapper only maps
// that state to the task loop. No blanket 'retry after error' exists: only NO_TARGET
// (no shell reached, so no compatibility answer) may loop for another scan.
static int installer_attempt(int *fails) {
    (void)fails;
    int r = find_and_install();
    if (r == INSTALL_STATE_NO_TARGET) { (void)led_publish(LED_WORK); return INSTALL_ATTEMPT_RETRY; }
    if (r == INSTALL_STATE_SUCCESS) return INSTALL_ATTEMPT_DONE;
    if (r == INSTALL_STATE_UNKNOWN) return INSTALL_ATTEMPT_UNKNOWN;
    return INSTALL_ATTEMPT_STOP;   // NOT_EXECUTED / FAILED (already logged; red blink or red solid)
}

// Persistent UNKNOWN is cleared only by a fresh read-only strict verification. This
// path never uploads or runs install.sh; no automatic install retry is possible here.
static int installer_recovery_attempt(void) {
    static char probe[4096];
    static char presence[1024];
    int rc = car_exec_locked(STATE_PROBE_CMD, probe, sizeof(probe), 30000);
    if (rc != 0) return INSTALL_STATE_UNKNOWN;
    rc = car_exec_locked(ENTRY_PROBE_CMD, presence, sizeof(presence), 15000);
    if (rc != 0) return INSTALL_STATE_UNKNOWN;
    install_entry_verdict_t ev;
    if (install_acceptance_eval(probe, presence, &ev) != STRICT_PASS) {
        if (!s_unknown_mismatch_emitted) {
            ESP_LOGW(TAG, "UNKNOWN remains: read-only unified acceptance not satisfied: %s", ev.detail);
            er6_log_esp_note("UNKNOWN remains: read-only unified acceptance not satisfied: %s", ev.detail);
            s_unknown_mismatch_emitted = true;
        }
        return INSTALL_STATE_UNKNOWN;
    }
    s_unknown_mismatch_emitted = false;
    install_entry_log_state(&ev);
    er6_log_esp_start_run();   // no-op while the record is active; opens a fresh one if UNKNOWN sealed it
    if (!install_state_success("recovery-verify", "persisted UNKNOWN confirmed by unified strict read-only acceptance"))
        return INSTALL_STATE_UNKNOWN;
    s_unknown_hold = false;
    return INSTALL_STATE_SUCCESS;
}

static void installer_task(void *arg) {
    ESP_LOGI(TAG, "installer task: waiting for the head unit on the hotspot LAN ...");
    er6_log_esp_note("installer task: waiting for head unit");
    if (s_unknown_hold) {
        ESP_LOGE(TAG, "installer: persisted UNKNOWN from previous boot; read-only verification only; automatic install retry disabled");
        er6_log_esp_note("installer: persisted UNKNOWN from previous boot; read-only verification only; automatic install retry disabled");
    }
    int fails = 0;
    bool deferred_logged = false;
    for (;;) {
        int busy = OP_NONE;
        if (!op_try_begin(OP_INSTALL, &busy)) {
            // Gate busy (defensive; only one installer task is created). Do not touch
            // the AP client list, car shell, LED or failure state; retry soon.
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
        if (s_unknown_hold) {
            int ur = installer_recovery_attempt();
            op_end();
            if (ur == INSTALL_STATE_SUCCESS) break;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        int r = installer_attempt(&fails);
        op_end();   // release on success, not-found, upload failure, timeout and stop alike
        if (r == INSTALL_ATTEMPT_DONE || r == INSTALL_ATTEMPT_STOP) break;
        if (r == INSTALL_ATTEMPT_UNKNOWN) { s_unknown_hold = true; vTaskDelay(pdMS_TO_TICKS(2000)); continue; }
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
    install_state_hold("boot-fault", reason);
    ESP_LOGE(TAG, "BOOT FAULT: %s; installation not started; LED off is NOT success", reason);
}

void app_main(void) {
    // Pure AP uses CONFIG_ESP_WIFI_NVS_ENABLED=n: no NVS init/erase/read/write here.
    // Old STA values and all other NVS contents remain completely untouched.
    // Visible in the UART boot log: the real embedded text length (no trailing NUL) is 1,514,188.
    ESP_LOGI(TAG, "embedded autoupdate base64: %u chars", (unsigned)strlen(autoupdate_b64_txt_start));

    // Flash run log (v1.2 port, 24 KiB er6log partition): read the last install-state
    // marker BEFORE starting a new run, then carry an unresolved UNKNOWN forward in
    // this boot's append-only record. This never erases old records or NVS.
    er6_log_esp_init();
    er6_prev_install_state_t prev_ist = er6_log_esp_previous_install_state();
    bool boot_unknown = (prev_ist == ER6_PREV_INSTALL_UNKNOWN);
    s_unknown_hold = boot_unknown;
    er6_log_esp_start_run();
    er6_log_esp_note("BOOT: app_main start (embedded autoupdate b64 %u chars)", (unsigned)strlen(autoupdate_b64_txt_start));
    er6_log_esp_start_console();  // early: owns UART0 RX via uart_driver_install (keeps ESP_LOG TX path)
    if (boot_unknown) {
        install_state_fail(INSTALL_STATE_UNKNOWN, "boot-recovery",
                           "previous boot ended unconfirmed; read-only recovery only; no automatic install retry");
    } else {
        (void)install_state_mark(INSTALL_STATE_NOT_EXECUTED, "boot", "no write performed yet");
    }

    // Verify the LED driver and an actual green frame before starting any install task.
    esp_err_t led_err = led_init();
    if (led_err == ESP_OK) led_err = led_publish(s_led_state);  // green WORK, or red ISOLATED after boot-unknown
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
    // Read-only diagnostics HTTP for a phone/laptop on ER6-Setup. GET-only; failure is non-fatal.
    diag_ensure_init();
    esp_err_t web_err = er6_web_start();
    if (web_err == ESP_OK) {
        ESP_LOGI(TAG, "read-only diagnostics HTTP ready: http://192.168.4.1/ (GET /, /api/status, /api/log, /api/diag; no write API)");
        er6_log_esp_note("web_ro: read-only diagnostics at http://192.168.4.1/ (GET only)");
    } else {
        ESP_LOGW(TAG, "read-only diagnostics HTTP start failed: %s", esp_err_to_name(web_err));
        er6_log_esp_note("web_ro: HTTP start failed: %s", esp_err_to_name(web_err));
    }
    if (xTaskCreate(installer_task, "installer", 8192, NULL, 5, NULL) == pdPASS) {
        er6_log_esp_note("installer task created");
    } else {
        boot_fault("installer task creation failed");
    }
    ESP_LOGI(TAG, "boot metrics: free_heap=%u tasks=%u", (unsigned)esp_get_free_heap_size(), (unsigned)uxTaskGetNumberOfTasks());
}
