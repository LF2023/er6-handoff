// er6-installer — ESP32-S3 USB injection + Wi-Fi STA installer + web page for ER6.
//
// 1. Native USB (GPIO19/20) enumerates as a CDC-ACM device whose iSerial is the exact
//    94-byte injection payload used by mg6-inject (VID 0x0525 / PID 0xA4A7, MGREC):
//    the car's udev rule runs it as root, opening the one-shot 4444 root shell.
// 2. Wi-Fi STA only (no SoftAP): ESP32 joins the phone hotspot (default STA_SSID_DEFAULT;
//    overridable from the page form, saved to NVS). The head unit joins the same hotspot.
// 3. ESP32 probes the car's shell (fixed car IP by default, or /24 scan when the hint is
//    empty; :4445 persistent rootshell first, and on a fixed IP also the direct :4444
//    one-shot fallback), uploads the embedded er6-autoupdate package (base64 echo lines),
//    verifies md5, extracts, runs install.sh (installs er6-autoupdate.sh + systemd timer).
// 4. HTTP page on the ESP32's hotspot-LAN IP (shown in the serial log as "STA got IP"):
//    port/version status + buttons (检查更新 / 下载 / 安装 / 查看日志) that run commands on
//    the head unit through the 4445 shell.
//
// Log goes to UART0 (the board's CH343 USB-serial port) at 115200.

#include <stdio.h>
#include <stdarg.h>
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
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "er6_log_esp.h"

#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "led_strip.h"
#include "driver/i2s_std.h"

extern const char autoupdate_b64_txt_start[] asm("_binary_autoupdate_b64_txt_start");
extern const char autoupdate_b64_txt_end[] asm("_binary_autoupdate_b64_txt_end");
extern const char autoupdate_md5_txt_start[] asm("_binary_autoupdate_md5_txt_start");
extern const char autoupdate_md5_txt_end[] asm("_binary_autoupdate_md5_txt_end");
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static const char *TAG = "er6-installer";

// Default upstream STA when NVS has no saved sta_ssid/sta_pass (overridable from the web page).
// Real hotspot credentials belong in an untracked local header. Copy wifi_secret.local.h.example
// to wifi_secret.local.h and fill in your own values; never commit that header.
#if defined(__has_include)
# if __has_include("wifi_secret.local.h")
#  include "wifi_secret.local.h"
# endif
#endif
#ifndef STA_SSID_DEFAULT
#define STA_SSID_DEFAULT "YOUR_HOTSPOT_SSID"
#endif
#ifndef STA_PASS_DEFAULT
#define STA_PASS_DEFAULT "YOUR_HOTSPOT_PASSWORD"
#endif
// SoftAP always-on provisioning hotspot for the car and (if needed) the phone.
// Password is a fixed installer default, not a personal credential.
#define AP_SSID_DEFAULT "ER6-Setup"
#define AP_PASS_DEFAULT "er6car2026"
#define CAR_IP_HINT_DEFAULT "192.168.43.10"  // fixed head-unit IP; empty hint falls back to /24 scan
#define CAR_IP_PROBE_TIMEOUT_MS 2000           // per-attempt TCP connect timeout in fixed-IP mode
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
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static volatile bool s_ap_started = false;
static char s_car_ip[16] = "";
static volatile uint32_t s_probe_ms = 0;
static char s_probe_ip[16] = "";
static char s_car_ip_hint[16] = CAR_IP_HINT_DEFAULT;
static char s_sta_ssid[33] = "";
static char s_sta_pass[65] = "";
static volatile bool s_sta_connected = false;
static char s_sta_ip[16] = "";
static esp_timer_handle_t s_sta_retry_timer = NULL;
// Every shared string/IP above, plus s_car_ip/s_probe_ip/s_car_ip_hint, is written and
// copied under this tiny spinlock; network/shell operations never run inside it.
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

// Unified operation ownership. Installing, changing the STA Wi-Fi, changing the car IP,
// running a mutating web action and asking the car for a status/log snapshot all use the
// same gate. Every caller must claim it atomically with a non-blocking try-acquire: there
// is no "check busy, then take later" window and no request waits behind a 600 s operation.
// s_op_kind itself is the single authority, tested and set inside one s_state_mux critical
// section. A deferred STA reconnect is requested here and serviced only after the gate is
// free (see sta_auto_connect/op_end).
enum {
    OP_NONE = 0,
    OP_INSTALL,       // installer_task: version probe + find/probe/upload/install/verify
    OP_WIFI_CONFIG,   // /api/sta: validate/apply STA config, NVS save, disconnect/connect
    OP_CARIP,         // /api/carip: change car IP hint/probe cache
    OP_CAR_ACTION,    // /api/check|download|install: mutating command on the car shell
    OP_SHELL_QUERY,   // /api/log or background status cache refresh
    OP_RECONNECT,     // automatic esp_wifi_connect from event/timer
    OP_REMOTE_VERIFY, // background confirmation after a web action timed out
    OP_REMOTE_UNKNOWN // synthetic busy reason only (never stored as owner)
};
static int s_op_kind = OP_NONE;               // protected by s_state_mux
static bool s_sta_reconnect_pending = false;  // protected by s_state_mux
static bool s_remote_task_unknown = false;    // protected by s_state_mux
static int64_t s_remote_unknown_since_ms = 0; // protected by s_state_mux
static bool s_installer_running = true;       // protected by s_state_mux
#define REMOTE_UNKNOWN_MAX_MS (10 * 60 * 1000)

static const char *op_kind_name(int kind) {
    switch (kind) {
        case OP_INSTALL:     return "安装进行中";
        case OP_WIFI_CONFIG: return "Wi-Fi 配置/重连中";
        case OP_CARIP:       return "车机 IP 设置中";
        case OP_CAR_ACTION:  return "车机命令执行中";
        case OP_SHELL_QUERY: return "车机状态/日志查询中";
        case OP_RECONNECT:   return "Wi-Fi 自动重连中";
        case OP_REMOTE_VERIFY: return "车机任务状态未知（正在确认）";
        case OP_REMOTE_UNKNOWN: return "车机任务状态未知（上次网页命令超时，可能仍在运行）";
        default:             return "操作进行中";
    }
}

// Atomically take the single operation gate (compare-and-set under s_state_mux). Returns
// false immediately with the exact current owner when any other operation owns it. After a
// web command timeout, all conflicting operations are refused with OP_REMOTE_UNKNOWN until
// the out-of-band verifier confirms the car-side task is no longer running (or a bounded
// 10-minute quarantine expires so recovery is possible when the car stays unreachable).
static bool op_try_begin(int kind, int *busy_kind) {
    bool ok = false;
    int busy = OP_NONE;
    bool expired = false;
    int64_t now_ms = esp_timer_get_time() / 1000;
    taskENTER_CRITICAL(&s_state_mux);
    busy = s_op_kind;
    if (busy == OP_NONE && s_remote_task_unknown && kind != OP_REMOTE_VERIFY) {
        if (now_ms - s_remote_unknown_since_ms < REMOTE_UNKNOWN_MAX_MS) {
            busy = OP_REMOTE_UNKNOWN;
        } else {
            s_remote_task_unknown = false;
            expired = true;
        }
    }
    if (busy == OP_NONE) {
        s_op_kind = kind;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_state_mux);
    if (expired) {
        ESP_LOGW(TAG, "remote task unknown for >%d ms; quarantine expired without confirmation", REMOTE_UNKNOWN_MAX_MS);
    }
    if (busy_kind) *busy_kind = busy;
    return ok;
}

// Atomic automatic-reconnect claim. "Gate is free and claim it" and "gate is busy, set
// pending" happen in ONE s_state_mux critical section, so a concurrent op_release either
// sees pending=true or runs before this claim (in which case the claim succeeds). This
// removes the lost-wakeup window between a failed try-lock and setting the pending flag.
// It deliberately ignores s_remote_task_unknown: Wi-Fi auto-reconnect is recovery, not a
// user Wi-Fi configuration change, and may be required to verify the car again.
static bool op_try_begin_reconnect(int *busy_kind) {
    bool ok = false;
    int busy = OP_NONE;
    taskENTER_CRITICAL(&s_state_mux);
    busy = s_op_kind;
    if (busy == OP_NONE) {
        s_op_kind = OP_RECONNECT;
        s_sta_reconnect_pending = false;   // claim consumes any pending reconnect
        ok = true;
    } else {
        s_sta_reconnect_pending = true;    // defer atomically with observing busy
    }
    taskEXIT_CRITICAL(&s_state_mux);
    if (busy_kind) *busy_kind = busy;
    return ok;
}

// Release the gate and return whether an automatic reconnect was deferred while busy.
static bool op_release(void) {
    bool pending;
    taskENTER_CRITICAL(&s_state_mux);
    s_op_kind = OP_NONE;
    pending = s_sta_reconnect_pending;
    taskEXIT_CRITICAL(&s_state_mux);
    return pending;
}

static void sta_auto_connect(void);

// Release in one place so every success/failure/timeout/early-return path also services
// a reconnect that arrived while the gate was held.
static void op_end(void) {
    if (op_release()) sta_auto_connect();
}

// ---- On-board diagnostic log (last 16 KB of ESP_LOG output) ---------------------------
// The car's shell may be one-shot (4444), so once an install attempt fails the webpage may
// no longer reach any log on the car. This ring is RAM-only on the ESP32 itself and is
// served by GET /api/devlog; it survives Wi-Fi changes and a consumed 4444 shell, but not
// a power cycle. No credentials are logged here: only the regular ESP_LOG stream.
#define DEVLOG_CAP 16384
static char s_devlog[DEVLOG_CAP];
static size_t s_devlog_len = 0;
static portMUX_TYPE s_devlog_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_last_shell_port = 0;

static int devlog_vprintf(const char *fmt, va_list args) {
    va_list copy;
    va_copy(copy, args);
    char tmp[256];
    int n = vsnprintf(tmp, sizeof(tmp), fmt, copy);
    va_end(copy);
    if (n > 0) {
        size_t m = (size_t)n;
        if (m >= sizeof(tmp)) m = sizeof(tmp) - 1;
        if (m > DEVLOG_CAP - 2) m = DEVLOG_CAP - 2;
        taskENTER_CRITICAL(&s_devlog_mux);
        if (s_devlog_len + m > DEVLOG_CAP - 1) {
            size_t drop = s_devlog_len + m - (DEVLOG_CAP - 1);
            if (drop >= s_devlog_len) s_devlog_len = 0;
            else { memmove(s_devlog, s_devlog + drop, s_devlog_len - drop); s_devlog_len -= drop; }
        }
        memcpy(s_devlog + s_devlog_len, tmp, m);
        s_devlog_len += m;
        s_devlog[s_devlog_len] = 0;
        taskEXIT_CRITICAL(&s_devlog_mux);
    }
    return vprintf(fmt, args);   // still print to the UART as before
}

// LED state: green blinking = working, red blinking = fault, off = done.
enum { LED_WORK = 0, LED_FAULT, LED_DONE };
static volatile int s_led_state = LED_WORK;

// ---------------------------------------------------------------------------
// Status LED: onboard WS2812 RGB on GPIO48 (小丫板 / DevKitC-1 v1.0).
//   green blinking = working (searching for the head unit / installing)
//   red blinking   = fault (reached the head unit but installation failed; still retrying)
//   LED off        = done (er6-autoupdate installed — safe to unplug the ESP32)
//                    (the speaker announces 安装完成,可以拔掉开发板)
// ---------------------------------------------------------------------------
#define LED_GPIO GPIO_NUM_48
static led_strip_handle_t s_led = NULL;

static void led_set(uint8_t r, uint8_t g, uint8_t b) {
    if (!s_led) return;
    if (r == 0 && g == 0 && b == 0) { led_strip_clear(s_led); return; }
    led_strip_set_pixel(s_led, 0, r, g, b);
    led_strip_refresh(s_led);
}

static void led_init(void) {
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
        ESP_LOGW(TAG, "LED init failed (%s); continuing without LED", esp_err_to_name(e));
        return;
    }
    led_strip_clear(s_led);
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
// Voice prompts: I2S TX -> MAX98357A amp (DOUT=GPIO39, BCLK=GPIO40, LRCK=GPIO41,
// same wiring as xiaozhi bread-compact-wifi-s3cam). 24 kHz, 32-bit mono/left-slot
// PCM embedded from Chinese TTS (see voice/ and main/audio/).
// ---------------------------------------------------------------------------
enum { PROMPT_BOOT = 0, PROMPT_INSTALLING, PROMPT_DONE, PROMPT_ALREADY };
extern const uint8_t snd_boot_pcm_start[] asm("_binary_snd_boot_pcm_start");
extern const uint8_t snd_boot_pcm_end[] asm("_binary_snd_boot_pcm_end");
extern const uint8_t snd_installing_pcm_start[] asm("_binary_snd_installing_pcm_start");
extern const uint8_t snd_installing_pcm_end[] asm("_binary_snd_installing_pcm_end");
extern const uint8_t snd_done_pcm_start[] asm("_binary_snd_done_pcm_start");
extern const uint8_t snd_done_pcm_end[] asm("_binary_snd_done_pcm_end");
extern const uint8_t snd_already_pcm_start[] asm("_binary_snd_already_pcm_start");
extern const uint8_t snd_already_pcm_end[] asm("_binary_snd_already_pcm_end");

static i2s_chan_handle_t s_i2s_tx = NULL;
static QueueHandle_t s_prompt_q = NULL;
static volatile bool s_announced_installing = false;

static void audio_init(void) {
    s_prompt_q = xQueueCreate(4, sizeof(uint8_t));
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    // Zero each DMA buffer right after it has been sent; otherwise the last fragment keeps
    // looping into the amplifier when no new data arrives (audible "da-da-da" noise).
    chan_cfg.auto_clear_after_cb = true;
    if (i2s_new_channel(&chan_cfg, &s_i2s_tx, NULL) != ESP_OK) {
        s_i2s_tx = NULL;
        ESP_LOGW(TAG, "I2S init failed; continuing without voice prompts");
        return;
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(24000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = GPIO_NUM_40,
            .ws = GPIO_NUM_41,
            .dout = GPIO_NUM_39,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    esp_err_t e = i2s_channel_init_std_mode(s_i2s_tx, &std_cfg);
    if (e == ESP_OK) e = i2s_channel_enable(s_i2s_tx);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "I2S init failed (%s); continuing without voice prompts", esp_err_to_name(e));
        i2s_del_channel(s_i2s_tx);
        s_i2s_tx = NULL;
    }
}

static void prompt_post(uint8_t p) {
    if (s_prompt_q) xQueueSend(s_prompt_q, &p, 0);
}

static void audio_task(void *arg) {
    for (;;) {
        uint8_t p = 0;
        if (xQueueReceive(s_prompt_q, &p, portMAX_DELAY) != pdTRUE) continue;
        if (!s_i2s_tx) continue;
        const uint8_t *buf = NULL;
        size_t len = 0;
        switch (p) {
            case PROMPT_BOOT: buf = snd_boot_pcm_start; len = (size_t)(snd_boot_pcm_end - snd_boot_pcm_start); break;
            case PROMPT_INSTALLING: buf = snd_installing_pcm_start; len = (size_t)(snd_installing_pcm_end - snd_installing_pcm_start); break;
            case PROMPT_DONE: buf = snd_done_pcm_start; len = (size_t)(snd_done_pcm_end - snd_done_pcm_start); break;
            case PROMPT_ALREADY: buf = snd_already_pcm_start; len = (size_t)(snd_already_pcm_end - snd_already_pcm_start); break;
        }
        if (!buf) continue;
        size_t done = 0;
        while (done < len) {
            size_t w = 0;
            if (i2s_channel_write(s_i2s_tx, buf + done, len - done, &w, pdMS_TO_TICKS(10000)) != ESP_OK || w == 0) break;
            done += w;
        }
    }
}

// ---------------------------------------------------------------------------
// Wi-Fi (STA only: joins the phone hotspot; the car joins the same hotspot)
// ---------------------------------------------------------------------------
static void nvs_load_sta(void) {
    nvs_handle_t h;
    if (nvs_open("er6", NVS_READONLY, &h) != ESP_OK) return;
    size_t l = sizeof(s_sta_ssid);
    if (nvs_get_str(h, "sta_ssid", s_sta_ssid, &l) != ESP_OK) s_sta_ssid[0] = 0;
    l = sizeof(s_sta_pass);
    if (nvs_get_str(h, "sta_pass", s_sta_pass, &l) != ESP_OK) s_sta_pass[0] = 0;
    // Missing "car_ip" keeps the compile-time default; a saved empty string means auto-scan.
    size_t hl = sizeof(s_car_ip_hint);
    (void)nvs_get_str(h, "car_ip", s_car_ip_hint, &hl);
    nvs_close(h);
}

static esp_err_t nvs_save_sta(const char *ssid, const char *pass) {
    nvs_handle_t h;
    esp_err_t e = nvs_open("er6", NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_str(h, "sta_ssid", ssid);
    if (e == ESP_OK) e = nvs_set_str(h, "sta_pass", pass);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static esp_err_t nvs_save_car_ip(const char *ip) {
    nvs_handle_t h;
    esp_err_t e = nvs_open("er6", NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_str(h, "car_ip", ip);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

// Automatic (re)connect is itself an operation. It must never call esp_wifi_connect while
// installer/web Wi-Fi config/car action owns the gate. op_try_begin_reconnect atomically
// either claims OP_RECONNECT (and consumes pending) or records pending while busy, so an
// owner finishing concurrently can never miss a reconnect request.
static void sta_auto_connect(void) {
    for (;;) {
        int busy = OP_NONE;
        if (!op_try_begin_reconnect(&busy)) {
            ESP_LOGI(TAG, "STA reconnect deferred: %s", op_kind_name(busy));
            return;
        }
        esp_err_t e = esp_wifi_connect();
        if (e != ESP_OK && e != ESP_ERR_WIFI_STATE) {
            ESP_LOGW(TAG, "STA connect request failed: %s", esp_err_to_name(e));
        }
        if (!op_release()) return;
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        sta_auto_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        taskENTER_CRITICAL(&s_state_mux);
        s_sta_connected = false;
        s_sta_ip[0] = 0;
        taskEXIT_CRITICAL(&s_state_mux);
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "STA disconnected (reason %d); retry in 3s", d ? (int)d->reason : -1);
        if (s_sta_retry_timer) esp_timer_start_once(s_sta_retry_timer, 3 * 1000 * 1000);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        char ipbuf[16];
        snprintf(ipbuf, sizeof(ipbuf), IPSTR, IP2STR(&e->ip_info.ip));
        taskENTER_CRITICAL(&s_state_mux);
        strncpy(s_sta_ip, ipbuf, sizeof(s_sta_ip) - 1);
        s_sta_ip[sizeof(s_sta_ip) - 1] = 0;
        s_sta_connected = true;
        taskEXIT_CRITICAL(&s_state_mux);
        ESP_LOGI(TAG, "STA got IP %s", ipbuf);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        taskENTER_CRITICAL(&s_state_mux);
        s_sta_connected = false;
        s_sta_ip[0] = 0;
        taskEXIT_CRITICAL(&s_state_mux);
        ESP_LOGW(TAG, "STA lost IP");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        s_ap_started = true;
        ESP_LOGI(TAG, "SoftAP started: SSID %s, open http://192.168.4.1/", AP_SSID_DEFAULT);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STOP) {
        s_ap_started = false;
        ESP_LOGW(TAG, "SoftAP stopped");
    }
}

static void sta_retry_cb(void *arg) { sta_auto_connect(); }

static void wifi_init(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (s_sta_netif) esp_netif_set_hostname(s_sta_netif, "er6-installer");
    s_ap_netif = esp_netif_create_default_wifi_ap();   // 192.168.4.1/24 + DHCP server (always on)

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                                        wifi_event_handler, NULL, NULL));

    const esp_timer_create_args_t targs = { .callback = sta_retry_cb, .name = "sta_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_sta_retry_timer));

    nvs_load_sta();
    if (s_sta_ssid[0] == 0) {
        strncpy(s_sta_ssid, STA_SSID_DEFAULT, sizeof(s_sta_ssid) - 1);
        strncpy(s_sta_pass, STA_PASS_DEFAULT, sizeof(s_sta_pass) - 1);
    }
    // AP+STA at once: the ESP32 is always a provisioning hotspot for the car (no phone
    // relay needed) while still optionally joining Faraz for a second LAN/web path.
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    wifi_config_t sc;
    memset(&sc, 0, sizeof(sc));
    strncpy((char *)sc.sta.ssid, s_sta_ssid, sizeof(sc.sta.ssid));
    strncpy((char *)sc.sta.password, s_sta_pass, sizeof(sc.sta.password));
    wifi_config_t apcfg;
    memset(&apcfg, 0, sizeof(apcfg));
    strncpy((char *)apcfg.ap.ssid, AP_SSID_DEFAULT, sizeof(apcfg.ap.ssid));
    apcfg.ap.ssid_len = (uint8_t)strlen(AP_SSID_DEFAULT);
    strncpy((char *)apcfg.ap.password, AP_PASS_DEFAULT, sizeof(apcfg.ap.password));
    apcfg.ap.channel = 6;
    apcfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    apcfg.ap.max_connection = 4;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &apcfg));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sc));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "Wi-Fi power save disabled (%s)", esp_err_to_name(ps));
    ESP_LOGI(TAG, "SoftAP %s enabled; STA connecting to %s", AP_SSID_DEFAULT, s_sta_ssid);
}

// Configure the optional upstream STA Wi-Fi at runtime (from the page).
// Caller owns the operation gate (OP_WIFI_CONFIG); every early return releases it in h_sta.
static esp_err_t sta_set_locked(const char *ssid, const char *pass) {
    size_t sl = strlen(ssid), pl = strlen(pass);
    if (sl == 0 || sl > 32 || pl > 64 || (pl > 0 && pl < 8)) return ESP_ERR_INVALID_ARG;
    char old_ssid[33];
    taskENTER_CRITICAL(&s_state_mux);
    memcpy(old_ssid, s_sta_ssid, sizeof(old_ssid));
    taskEXIT_CRITICAL(&s_state_mux);
    int ssid_changed = strcmp(old_ssid, ssid) != 0;
    // Validate/apply the radio config BEFORE committing NVS or shared state, so a
    // rejected config cannot leave the UI/NVS saying "saved" for an unapplied network.
    wifi_config_t sc;
    memset(&sc, 0, sizeof(sc));
    strncpy((char *)sc.sta.ssid, ssid, sizeof(sc.sta.ssid));
    strncpy((char *)sc.sta.password, pass, sizeof(sc.sta.password));
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (e == ESP_OK) e = esp_wifi_set_config(WIFI_IF_STA, &sc);
    if (e != ESP_OK) return e;
    e = nvs_save_sta(ssid, pass);
    if (e != ESP_OK) return e;
    if (ssid_changed) (void)nvs_save_car_ip("");   // new network -> auto-scan until a car IP is learned
    taskENTER_CRITICAL(&s_state_mux);
    strncpy(s_sta_ssid, ssid, sizeof(s_sta_ssid) - 1);
    s_sta_ssid[sizeof(s_sta_ssid) - 1] = 0;
    strncpy(s_sta_pass, pass, sizeof(s_sta_pass) - 1);
    s_sta_pass[sizeof(s_sta_pass) - 1] = 0;
    s_sta_connected = false;
    s_sta_ip[0] = 0;
    s_car_ip[0] = 0;
    s_probe_ip[0] = 0;
    s_probe_ms = 0;
    if (ssid_changed) s_car_ip_hint[0] = 0;
    taskEXIT_CRITICAL(&s_state_mux);
    esp_wifi_disconnect();
    e = esp_wifi_connect();
    // ESP_ERR_WIFI_STATE here just means the disconnect event's 3 s retry will connect.
    return (e == ESP_OK || e == ESP_ERR_WIFI_STATE) ? ESP_OK : e;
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

// Last status snapshot read from the car shell. Written only under the operation gate by
// the installer probe or the background refresher; /api/status only reads this cache.
static int s_cache_rc = CAR_EXEC_UNREACHABLE;
static char s_cache_v[32] = "";
static char s_cache_a[32] = "";
static char s_cache_t[32] = "";
static char s_cache_l4[8] = "";
static char s_cache_l5[8] = "";

static void remember_car_ip(const char *ip) {
    taskENTER_CRITICAL(&s_state_mux);
    strncpy(s_car_ip, ip, sizeof(s_car_ip) - 1);
    s_car_ip[sizeof(s_car_ip) - 1] = 0;
    taskEXIT_CRITICAL(&s_state_mux);
}

// Consume an already-connected shell socket. 4445 is reconnectable; 4444 is a one-shot
// listener, so once we connect to 4444 we must use THAT socket (never probe-and-close it).
static int install_on_socket(int s, const char *ip, int port) {
    s_last_shell_port = port;
    ESP_LOGI(TAG, "connected to %s:%d", ip, port);
    if (!s_announced_installing) { s_announced_installing = true; prompt_post(PROMPT_INSTALLING); }
    vTaskDelay(pdMS_TO_TICKS(3000)); // warmup: let the shell pipe settle
    int ok = install_autoupdate(s);
    close(s);
    er6_log_esp_note("install_on_socket: port=%d result=%s", port, ok ? "OK" : "FAILED");
    return ok ? 1 : -1;   // 1 = installed, -1 = reached a shell but install failed
}

// Probe the STA (upstream hotspot) subnet for the persistent 4445 shell.
// hint non-empty = fast path for exactly that IP (2 s timeout). A hint outside the current
// subnet is dropped so the device can recover on a new hotspot. Empty hint = /24 scan.
static int sta_probe_4445(char *out_ip, size_t cap) {
    if (!s_sta_netif) return 0;
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(s_sta_netif, &info) != ESP_OK || info.ip.addr == 0) return 0;
    int64_t t0 = esp_timer_get_time();
    char hint[16];
    taskENTER_CRITICAL(&s_state_mux);
    s_probe_ip[0] = 0;
    memcpy(hint, s_car_ip_hint, sizeof(hint));
    taskEXIT_CRITICAL(&s_state_mux);
    uint32_t ip = ntohl(info.ip.addr);
    uint32_t mask = ntohl(info.netmask.addr);
    uint32_t base = ip & mask;
    uint32_t span = ~mask;
    if (span == 0 || span > 1023) return 0;
    if (hint[0]) {
        struct in_addr ha;
        if (inet_aton(hint, &ha) && ((ntohl(ha.s_addr) & mask) == base) && ntohl(ha.s_addr) != ip) {
            int s = connect_port(hint, 4445, CAR_IP_PROBE_TIMEOUT_MS);
            uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
            taskENTER_CRITICAL(&s_state_mux);
            s_probe_ms = ms;
            if (s >= 0) {
                strncpy(s_probe_ip, hint, sizeof(s_probe_ip) - 1);
                s_probe_ip[sizeof(s_probe_ip) - 1] = 0;
            }
            taskEXIT_CRITICAL(&s_state_mux);
            if (s >= 0) {
                close(s);
                if (out_ip && cap) { strncpy(out_ip, hint, cap - 1); out_ip[cap - 1] = 0; }
                return 1;
            }
            return 0;   // fixed IP mode: only probe the hint, no /24 sweep here
        }
        // The saved/default hint cannot belong to this hotspot (new subnet). Fall through
        // to scanning once; a successful scan saves the new car IP and restores fast mode.
        ESP_LOGW(TAG, "fixed car IP %s is not usable in the current subnet; switching to auto scan", hint);
        taskENTER_CRITICAL(&s_state_mux);
        s_car_ip_hint[0] = 0;
        taskEXIT_CRITICAL(&s_state_mux);
    }
    for (uint32_t h = 1; h < span; h++) {   // skip network (.0) and broadcast (.255) addresses
        uint32_t a = base + h;
        if (a == ip) continue;
        char ipbuf[16];
        snprintf(ipbuf, sizeof(ipbuf), "%u.%u.%u.%u",
                 (unsigned)(a >> 24) & 255u, (unsigned)(a >> 16) & 255u,
                 (unsigned)(a >> 8) & 255u, (unsigned)a & 255u);
        int s = connect_port(ipbuf, 4445, 60);
        if (s >= 0) {
            close(s);
            uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
            taskENTER_CRITICAL(&s_state_mux);
            s_probe_ms = ms;
            strncpy(s_probe_ip, ipbuf, sizeof(s_probe_ip) - 1);
            s_probe_ip[sizeof(s_probe_ip) - 1] = 0;
            strncpy(s_car_ip_hint, ipbuf, sizeof(s_car_ip_hint) - 1);
            s_car_ip_hint[sizeof(s_car_ip_hint) - 1] = 0;
            taskEXIT_CRITICAL(&s_state_mux);
            (void)nvs_save_car_ip(ipbuf);
            if (out_ip && cap) { strncpy(out_ip, ipbuf, cap - 1); out_ip[cap - 1] = 0; }
            return 1;
        }
    }
    uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    taskENTER_CRITICAL(&s_state_mux);
    s_probe_ms = ms;
    taskEXIT_CRITICAL(&s_state_mux);
    return 0;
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
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < n; i++) {
        int s = connect_port(ips[i], 4445, 300);
        if (s >= 0) {
            close(s);
            uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
            taskENTER_CRITICAL(&s_state_mux);
            s_probe_ms = ms;
            strncpy(s_probe_ip, ips[i], sizeof(s_probe_ip) - 1);
            s_probe_ip[sizeof(s_probe_ip) - 1] = 0;
            taskEXIT_CRITICAL(&s_state_mux);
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

// Look for the head unit's shell. Caller owns the operation gate (OP_INSTALL).
// Returns 1 installed, -1 reached a shell but install failed, 0 nothing found.
// First tries the old phone-hotspot (STA) path when Faraz is connected; then the direct
// SoftAP path (car is a client of the ESP32's own ER6-Setup hotspot).
static int find_and_install(void) {
    bool sta_up;
    taskENTER_CRITICAL(&s_state_mux);
    sta_up = s_sta_connected;
    taskEXIT_CRITICAL(&s_state_mux);
    if (sta_up) {
        char sip[16] = "";
        int probe_hit = sta_probe_4445(sip, sizeof(sip));
        if (probe_hit) {
            ESP_LOGI(TAG, "STA 4445 shell %s", sip);
            int s = connect_port(sip, 4445, 2000);
            if (s >= 0) {
                int r = install_on_socket(s, sip, 4445);
                if (r == 1) { remember_car_ip(sip); (void)nvs_save_car_ip(sip); return 1; }
                return -1;
            }
            // 4445 vanished between probe and connect; fall through to the direct 4444 try.
        }
        char hint[16];
        taskENTER_CRITICAL(&s_state_mux);
        memcpy(hint, s_car_ip_hint, sizeof(hint));
        taskEXIT_CRITICAL(&s_state_mux);
        // 4444 is a one-shot listener opened by the USB iSerial payload on a fresh car.
        // Try it directly only on the configured/learned hint; connecting to it CONSUMES it,
        // so this must be the real install connection, never a throwaway probe.
        if (hint[0] && (!probe_hit || strcmp(hint, sip) == 0)) {
            int s = connect_port(hint, 4444, CAR_IP_PROBE_TIMEOUT_MS);
            if (s >= 0) {
                int r = install_on_socket(s, hint, 4444);
                if (r == 1) { remember_car_ip(hint); (void)nvs_save_car_ip(hint); return 1; }
                return -1;
            }
            // Keep the fixed hint: a fresh car's 4444 listener may appear late. Do not turn
            // a 4444 timeout into "switch to 4445-only scan" (that would never find 4444).
        }
    }
    // Direct ESP32 SoftAP path: works without any phone relay and even if Faraz is absent.
    int ar = ap_try_install();
    if (ar != 0) return ar;
    return 0;
}

// ---------------------------------------------------------------------------
// Run one command on the car's persistent 4445 shell. Caller already owns the operation
// gate (OP_INSTALL / OP_CAR_ACTION / OP_SHELL_QUERY); this helper never waits for another
// operation and never tries to acquire the gate again, so lock ordering cannot deadlock.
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
    if (!connected && sta_probe_4445(sip, sizeof(sip))) {
        s = connect_port(sip, 4445, 1500);
        if (s >= 0) connected = 1;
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

// ---------------------------------------------------------------------------
// Status cache: /api/status never performs network I/O. The installer's periodic probe
// updates this snapshot while installer_task is alive; after it exits, a low-priority
// background task refreshes the cache (and never competes with a running installer).
// ---------------------------------------------------------------------------
static const char STATUS_QUERY_CMD[] =
        "echo \"V=$(cat /data/hellocar/VERSION 2>/dev/null) A=$(cat /data/hellocar/AUTOUPDATE_VERSION 2>/dev/null) "
        "T=$(systemctl is-enabled er6-autoupdate.timer 2>/dev/null)\"; "
        "echo \"L4444=$(netstat -ltn 2>/dev/null | grep -c ':4444 ')\"; "
        "echo \"L4445=$(netstat -ltn 2>/dev/null | grep -c ':4445 ')\"";
static const char INSTALLER_PROBE_CMD[] =
        "echo \"V=$(cat /data/hellocar/VERSION 2>/dev/null) A=$(cat /data/hellocar/AUTOUPDATE_VERSION 2>/dev/null) "
        "T=$(systemctl is-enabled er6-autoupdate.timer 2>/dev/null)\"; "
        "echo \"L4444=$(netstat -ltn 2>/dev/null | grep -c ':4444 ')\"; "
        "echo \"L4445=$(netstat -ltn 2>/dev/null | grep -c ':4445 ')\"; "
        "[ -e /data/hellocar/.update-hold ] && echo ER6_UPDATE_HOLD || echo ER6_NO_UPDATE_HOLD; "
        "cat /data/hellocar/AUTOUPDATE_VERSION 2>/dev/null; "
        "[ -e /data/hellocar/.ro-restore-failed ] && echo RORESTORE_FAILED";

static void status_cache_store(int rc, const char *out) {
    char v[32] = "", a[32] = "", t[32] = "", l4[8] = "", l5[8] = "";
    if (rc == 0 && out) {
        kv_get(out, "V=", v, sizeof(v));
        kv_get(out, "A=", a, sizeof(a));
        kv_get(out, "T=", t, sizeof(t));
        kv_get(out, "L4444=", l4, sizeof(l4));
        kv_get(out, "L4445=", l5, sizeof(l5));
    }
    taskENTER_CRITICAL(&s_state_mux);
    s_cache_rc = rc;
    strncpy(s_cache_v, v, sizeof(s_cache_v) - 1); s_cache_v[sizeof(s_cache_v) - 1] = 0;
    strncpy(s_cache_a, a, sizeof(s_cache_a) - 1); s_cache_a[sizeof(s_cache_a) - 1] = 0;
    strncpy(s_cache_t, t, sizeof(s_cache_t) - 1); s_cache_t[sizeof(s_cache_t) - 1] = 0;
    strncpy(s_cache_l4, l4, sizeof(s_cache_l4) - 1); s_cache_l4[sizeof(s_cache_l4) - 1] = 0;
    strncpy(s_cache_l5, l5, sizeof(s_cache_l5) - 1); s_cache_l5[sizeof(s_cache_l5) - 1] = 0;
    taskEXIT_CRITICAL(&s_state_mux);
}

static int status_cache_refresh_once(void) {
    int busy = OP_NONE;
    if (!op_try_begin(OP_SHELL_QUERY, &busy)) return 0;
    static char out[1500];
    int rc = car_exec_locked(STATUS_QUERY_CMD, out, sizeof(out), 15000);
    status_cache_store(rc, out);
    op_end();
    return 1;
}

static void status_cache_task(void *arg) {
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        bool running;
        taskENTER_CRITICAL(&s_state_mux);
        running = s_installer_running;
        taskEXIT_CRITICAL(&s_state_mux);
        if (running) continue;   // installer probe already updates the cache; do not contend
        (void)status_cache_refresh_once();
    }
}

// ---------------------------------------------------------------------------
// Web page
// ---------------------------------------------------------------------------
static esp_err_t h_index(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, index_html_start, strlen(index_html_start));   // skip EMBED_TXTFILES trailing NUL
    return ESP_OK;
}

static esp_err_t h_status(httpd_req_t *req) {
    static char resp[2048];
    // Read-only cache snapshot: no gate, no socket, no waiting. Network refresh runs in the
    // installer probe (while it is alive) or status_cache_task after installer stops.
    char v[32] = "", a[32] = "", t[32] = "", l4[8] = "", l5[8] = "";
    // Snapshot shared state under the lock; never read strings being rewritten by Wi-Fi events.
    char sta_ssid[33], sta_ip[16], car_ip[16], probe_ip[16], hint[16];
    bool sta_connected, remote_unknown;
    uint32_t probe_ms;
    int last_port, op_kind, rc;
    taskENTER_CRITICAL(&s_state_mux);
    memcpy(sta_ssid, s_sta_ssid, sizeof(sta_ssid));
    memcpy(sta_ip, s_sta_ip, sizeof(sta_ip));
    sta_connected = s_sta_connected;
    memcpy(car_ip, s_car_ip, sizeof(car_ip));
    memcpy(probe_ip, s_probe_ip, sizeof(probe_ip));
    memcpy(hint, s_car_ip_hint, sizeof(hint));
    probe_ms = s_probe_ms;
    last_port = s_last_shell_port;
    op_kind = s_op_kind;
    remote_unknown = s_remote_task_unknown;
    rc = s_cache_rc;
    memcpy(v, s_cache_v, sizeof(v));
    memcpy(a, s_cache_a, sizeof(a));
    memcpy(t, s_cache_t, sizeof(t));
    memcpy(l4, s_cache_l4, sizeof(l4));
    memcpy(l5, s_cache_l5, sizeof(l5));
    taskEXIT_CRITICAL(&s_state_mux);
    char sta[220];
    if (!sta_ssid[0]) snprintf(sta, sizeof(sta), "未配置");
    else if (sta_connected) snprintf(sta, sizeof(sta), "已连接 %s (IP %s)", sta_ssid, sta_ip);
    else snprintf(sta, sizeof(sta), "连接中/失败: %s", sta_ssid);
    char shell_state[160];
    if (remote_unknown) {
        snprintf(shell_state, sizeof(shell_state), "状态未知：上次网页命令超时，车机任务可能仍在运行（等待确认）");
    } else if (op_kind == OP_REMOTE_VERIFY) {
        snprintf(shell_state, sizeof(shell_state), "车机任务状态未知，正在后台确认（显示缓存快照）");
    } else if (op_kind != OP_NONE) {
        snprintf(shell_state, sizeof(shell_state), "忙碌：%s（显示缓存快照，未主动查询）", op_kind_name(op_kind));
    } else if (rc == 0) {
        snprintf(shell_state, sizeof(shell_state), "可达（缓存）");
    } else if (rc == CAR_EXEC_CMD_FAILED) {
        snprintf(shell_state, sizeof(shell_state), "已连接但命令读取失败/超时（缓存）");
    } else {
        snprintf(shell_state, sizeof(shell_state), "不可达/未找到（缓存）");
    }
    const char *op_text;
    if (remote_unknown) op_text = "车机任务状态未知（上次网页命令超时，等待确认）";
    else if (op_kind == OP_NONE) op_text = "空闲";
    else op_text = op_kind_name(op_kind);
    int n = snprintf(resp, sizeof(resp),
        "车机 IP: %s\n"
        "固定车机 IP 设置: %s\n"
        "端口 4445（常驻 root shell）: %s\n"
        "端口 4444（一次性，仅新机注入）: %s\n"
        "车机 Hellocar 版本: %s\n"
        "自动更新器版本: %s\n"
        "更新器 timer: %s\n"
        "最近连接 shell 端口: %s\n"
        "上次 4445 探测: %s (%u ms)\n"
        "ESP32 上网 Wi-Fi（STA）: %s\n"
        "当前操作: %s",
        car_ip[0] ? car_ip : "（未找到）",
        hint[0] ? hint : "自动扫描（无固定 IP）",
        shell_state,
        rc == 0 ? (l4[0] && l4[0] != '0' ? "监听中" : "未监听") : "未知",
        rc == 0 && v[0] ? v : "?",
        rc == 0 ? (a[0] ? a : "未安装") : "未知（未能读取）",
        rc == 0 && t[0] ? t : "?",
        last_port == 4445 ? "4445（常驻）" : (last_port == 4444 ? "4444（一次性）" : "尚未连接"),
        probe_ip[0] ? probe_ip : "未命中", (unsigned)probe_ms,
        sta,
        op_text);
    if (n >= (int)sizeof(resp)) n = sizeof(resp) - 1;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, resp, n);
    return ESP_OK;
}

static bool path_is(const char *uri, const char *path) {
    size_t n = strlen(path);
    return strncmp(uri, path, n) == 0 && (uri[n] == '\0' || uri[n] == '?');
}

static void send_plain_status(httpd_req_t *req, const char *status, const char *msg) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_sendstr(req, msg);
}

// Conflict response for a mutating/conflicting request: HTTP 409, explicit busy text,
// and no state/radio/NVS change. The caller must check op_try_begin's result first.
static void send_busy_status(httpd_req_t *req, const char *path, int busy_kind) {
    char msg[224];
    int n = snprintf(msg, sizeof(msg), "busy: %s；%s 请求被拒绝，未执行任何更改，请稍后重试",
                     op_kind_name(busy_kind), path);
    ESP_LOGW(TAG, "rejected %s: busy (%s)", path, op_kind_name(busy_kind));
    if (n < 0) n = 0;
    if (n >= (int)sizeof(msg)) n = sizeof(msg) - 1;
    send_plain_status(req, "409 Conflict", msg);
}

// Mutating endpoints are POST + X-ER6-Request: 1. Cross-site forms/images cannot add
// that header, so this blocks browser CSRF. It is NOT authentication: any client on the
// hotspot can set headers itself. Deploy only on a trusted hotspot (the 4445 shell has no
// auth either); an access token would need a separate provisioning/display path.
static bool web_action_allowed(httpd_req_t *req) {
    char v[16], origin[96], host[64], sfs[24];
    if (httpd_req_get_hdr_value_str(req, "X-ER6-Request", v, sizeof(v)) != ESP_OK || strcmp(v, "1") != 0) return false;
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK) {
        if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return false;
        if (strncmp(origin, "http://", 7) != 0 || strcmp(origin + 7, host) != 0) return false;
    }
    if (httpd_req_get_hdr_value_str(req, "Sec-Fetch-Site", sfs, sizeof(sfs)) == ESP_OK) {
        if (strcmp(sfs, "same-origin") != 0 && strcmp(sfs, "none") != 0) return false;
    }
    return true;
}

static int read_request_body(httpd_req_t *req, char *buf, size_t cap) {
    if (req->content_len == 0 || req->content_len >= cap) return -1;
    size_t got = 0, total = req->content_len;
    int timeouts = 0;
    while (got < total) {
        int r = httpd_req_recv(req, buf + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) { if (++timeouts > 5) return -1; continue; }
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    buf[got] = 0;
    return (int)got;
}

static bool parse_ipv4_text(const char *s, struct in_addr *out) {
    unsigned a, b, c, d; char tail;
    if (strlen(s) > 15 || sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    char canon[20];
    snprintf(canon, sizeof(canon), "%u.%u.%u.%u", a, b, c, d);
    if (strcmp(canon, s) != 0) return false;   // reject leading zeros/whitespace/shorthand
    if (out) out->s_addr = htonl(((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | (uint32_t)d);
    return true;
}

// Caller owns OP_CAR_ACTION; all exits release in h_action below.
static esp_err_t h_action_locked(httpd_req_t *req, const char *cmd, int tmo, int *rc_out) {
    static char out[1500];
    static char resp[1800];
    int rc = car_exec_locked(cmd, out, sizeof(out), tmo);
    int n;
    if (rc == 0) n = snprintf(resp, sizeof(resp), "%s", out);
    else if (rc == CAR_EXEC_CMD_FAILED) n = snprintf(resp, sizeof(resp), "ERROR: 4445 connected but the command timed out or its output was lost; 车机任务是否仍在运行未确认 / car-side task may still be running (not retried). ESP32 will verify the car-side task before allowing conflicting operations.");
    else n = snprintf(resp, sizeof(resp), "ERROR: 4445 shell unreachable (车机没连上热点？)");
    if (n < 0) n = 0;
    if (n >= (int)sizeof(resp)) n = sizeof(resp) - 1;
    if (rc_out) *rc_out = rc;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, resp, n);
    return ESP_OK;
}

// Long-running check/download/install commands run on one worker task using ESP-IDF's
// async HTTP handler API. The single httpd task therefore returns immediately and can
// still serve /api/status (200 local busy snapshot) and reject conflicting requests with
// 409 while the worker owns OP_CAR_ACTION. The operation gate guarantees at most one job.
typedef struct {
    httpd_req_t *req;      // async copy owned until httpd_req_async_handler_complete
    const char *cmd;       // static dispatch string
    int timeout_ms;
} car_action_job_t;
static QueueHandle_t s_action_q = NULL;

// A web command that times out may still be running on the car after ESP32 closed the
// socket. Every web command is wrapped in an flock held for its whole lifetime (inherited
// by children); after a timeout, retry this probe until the lock is free and no app
// transaction marker exists. Only then is the remote task known to have ended.
static const char WEB_ACTION_VERIFY_CMD[] =
        "echo ER6_VERIFY_WEB_TASK; "
        "( exec 9>/tmp/er6-web-action.lock; if flock -n 9; then echo ER6_WEB_LOCK_FREE; else echo ER6_WEB_LOCK_HELD; fi ) 2>/dev/null; "
        "[ -e /data/hellocar/.update-lock ] && echo ER6_APP_TX_PRESENT || echo ER6_APP_TX_ABSENT";

static void remote_unknown_set(void) {
    int64_t now_ms = esp_timer_get_time() / 1000;
    taskENTER_CRITICAL(&s_state_mux);
    s_remote_task_unknown = true;
    s_remote_unknown_since_ms = now_ms;
    taskEXIT_CRITICAL(&s_state_mux);
}

static bool remote_unknown_clear_if_confirmed(void) {
    int busy = OP_NONE;
    if (!op_try_begin(OP_REMOTE_VERIFY, &busy)) return false;
    static char out[256];
    int rc = car_exec_locked(WEB_ACTION_VERIFY_CMD, out, sizeof(out), 8000);
    bool confirmed = (rc == 0 && strstr(out, "ER6_WEB_LOCK_FREE") != NULL && strstr(out, "ER6_APP_TX_ABSENT") != NULL);
    if (confirmed) {
        taskENTER_CRITICAL(&s_state_mux);
        s_remote_task_unknown = false;
        taskEXIT_CRITICAL(&s_state_mux);
        ESP_LOGI(TAG, "timed-out web task confirmed finished on car (lock free, no app transaction)");
        er6_log_esp_note("web action timeout: car-side task confirmed finished");
    }
    op_end();
    return confirmed;
}

static void remote_verify_until_finished(void) {
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        int64_t now_ms = esp_timer_get_time() / 1000;
        bool unknown;
        int64_t since;
        taskENTER_CRITICAL(&s_state_mux);
        unknown = s_remote_task_unknown;
        since = s_remote_unknown_since_ms;
        if (unknown && now_ms - since >= REMOTE_UNKNOWN_MAX_MS) {
            s_remote_task_unknown = false;
            unknown = false;
        }
        taskEXIT_CRITICAL(&s_state_mux);
        if (!unknown) {
            if (now_ms - since >= REMOTE_UNKNOWN_MAX_MS) {
                ESP_LOGW(TAG, "timed-out web task still unverified after quarantine; releasing");
                er6_log_esp_note("web action timeout: verification quarantine expired");
            }
            return;
        }
        if (remote_unknown_clear_if_confirmed()) return;
    }
}

static void car_action_task(void *arg) {
    QueueHandle_t q = (QueueHandle_t)arg;
    for (;;) {
        car_action_job_t job;
        if (xQueueReceive(q, &job, portMAX_DELAY) != pdTRUE) continue;
        int rc = CAR_EXEC_UNREACHABLE;
        (void)h_action_locked(job.req, job.cmd, job.timeout_ms, &rc);
        bool uncertain = (rc == CAR_EXEC_CMD_FAILED);
        if (uncertain) {
            // Mark unknown BEFORE releasing OP_CAR_ACTION so no conflicting request can
            // slip into the gap and change Wi-Fi while the car task may still be running.
            remote_unknown_set();
            ESP_LOGW(TAG, "web action timeout: car-side task state unknown; refusing conflicts until verified");
            er6_log_esp_note("web action timeout: car-side task may still run; quarantine until verified");
        }
        op_end();
        if (httpd_req_async_handler_complete(job.req) != ESP_OK) {
            ESP_LOGW(TAG, "httpd_req_async_handler_complete failed");
        }
        if (uncertain) remote_verify_until_finished();
    }
}

static esp_err_t h_action(httpd_req_t *req) {
    if (!web_action_allowed(req)) {
        send_plain_status(req, "403 Forbidden", "forbidden: POST with X-ER6-Request: 1 from the installer page");
        return ESP_OK;
    }
    const char *uri = req->uri;
    const char *cmd; int tmo;
    // The flock wrapper is inherited by children and held for the whole car-side command,
    // so after a communication timeout the verifier can tell whether it is still running.
    if (path_is(uri, "/api/check"))          { cmd = "( exec 9>/tmp/er6-web-action.lock; if flock -n 9; then sh /data/hellocar/scripts/er6-autoupdate.sh check; else echo ER6_WEB_ACTION_BUSY; exit 75; fi ) 2>&1";    tmo = 60000; }
    else if (path_is(uri, "/api/download"))  { cmd = "( exec 9>/tmp/er6-web-action.lock; if flock -n 9; then sh /data/hellocar/scripts/er6-autoupdate.sh download; else echo ER6_WEB_ACTION_BUSY; exit 75; fi ) 2>&1"; tmo = 600000; }
    else if (path_is(uri, "/api/install"))   { cmd = "( exec 9>/tmp/er6-web-action.lock; if flock -n 9; then sh /data/hellocar/scripts/er6-autoupdate.sh install; else echo ER6_WEB_ACTION_BUSY; exit 75; fi ) 2>&1";  tmo = 120000; }
    else { send_plain_status(req, "400 Bad Request", "unknown action"); return ESP_OK; }

    int busy = OP_NONE;
    if (!op_try_begin(OP_CAR_ACTION, &busy)) {
        send_busy_status(req, uri, busy);
        return ESP_OK;
    }
    httpd_req_t *async_req = NULL;
    esp_err_t e = httpd_req_async_handler_begin(req, &async_req);
    if (e != ESP_OK) {
        op_end();
        ESP_LOGE(TAG, "httpd_req_async_handler_begin failed: %s", esp_err_to_name(e));
        send_plain_status(req, "503 Service Unavailable", "busy: failed to allocate async request; command not run");
        return ESP_OK;
    }
    car_action_job_t job = { .req = async_req, .cmd = cmd, .timeout_ms = tmo };
    if (!s_action_q || xQueueSend(s_action_q, &job, 0) != pdTRUE) {
        httpd_req_async_handler_complete(async_req);
        op_end();
        send_plain_status(req, "503 Service Unavailable", "busy: action worker unavailable; command not run");
        return ESP_OK;
    }
    return ESP_OK;   // worker owns the gate and sends the HTTP response asynchronously
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char *s) {
    char *d = s;
    for (; *s; s++) {
        if (*s == '+') { *d++ = ' '; }
        else if (*s == '%' && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
            *d++ = (char)(hexval(s[1]) * 16 + hexval(s[2]));
            s += 2;
        } else *d++ = *s;
    }
    *d = 0;
}

// Caller owns OP_WIFI_CONFIG; all exits release in h_sta below.
static esp_err_t h_sta_locked(httpd_req_t *req) {
    char body[512], ssid[128] = "", pass[256] = "";
    if (read_request_body(req, body, sizeof(body)) <= 0) {
        send_plain_status(req, "400 Bad Request", "missing form body");
        return ESP_OK;
    }
    if (httpd_query_key_value(body, "ssid", ssid, sizeof(ssid)) != ESP_OK) {
        send_plain_status(req, "400 Bad Request", "missing or too long ssid");
        return ESP_OK;
    }
    esp_err_t qe = httpd_query_key_value(body, "pass", pass, sizeof(pass));
    if (qe != ESP_OK && qe != ESP_ERR_NOT_FOUND) {
        send_plain_status(req, "400 Bad Request", "pass is too long");
        return ESP_OK;
    }
    url_decode(ssid);
    url_decode(pass);
    size_t sl = strlen(ssid), pl = strlen(pass);
    if (sl == 0 || sl > 32) { send_plain_status(req, "400 Bad Request", "SSID must be 1-32 bytes"); return ESP_OK; }
    if (pl > 0 && (pl < 8 || pl > 64)) { send_plain_status(req, "400 Bad Request", "password must be 8-63 chars/64 hex or empty"); return ESP_OK; }
    esp_err_t e = sta_set_locked(ssid, pass);
    if (e != ESP_OK) {
        char msg[96]; snprintf(msg, sizeof(msg), "save failed: %s", esp_err_to_name(e));
        send_plain_status(req, "500 Internal Server Error", msg);
        return ESP_OK;
    }
    er6_log_esp_add_known_secret(ssid);
    er6_log_esp_add_known_secret(pass);
    er6_log_esp_note("web: Wi-Fi credentials updated");
    char resp[260];
    int n = snprintf(resp, sizeof(resp), "已保存 SSID=%s，正在连接…（几秒后刷新状态看是否连上）", ssid);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(resp)) n = sizeof(resp) - 1;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, resp, n);
    return ESP_OK;
}

static esp_err_t h_sta(httpd_req_t *req) {
    if (!web_action_allowed(req)) {
        send_plain_status(req, "403 Forbidden", "forbidden: POST with X-ER6-Request: 1 from the installer page");
        return ESP_OK;
    }
    // Claim the gate before reading the body or touching NVS/radio: during an install
    // (or any other operation) this is an immediate 409 with zero side effects.
    int busy = OP_NONE;
    if (!op_try_begin(OP_WIFI_CONFIG, &busy)) {
        send_busy_status(req, "/api/sta", busy);
        return ESP_OK;
    }
    esp_err_t e = h_sta_locked(req);
    op_end();
    return e;
}

// Caller owns OP_CARIP; all exits release in h_carip below.
static esp_err_t h_carip_locked(httpd_req_t *req) {
    char body[160], ip[64] = "";
    if (read_request_body(req, body, sizeof(body)) <= 0) { send_plain_status(req, "400 Bad Request", "missing form body"); return ESP_OK; }
    if (httpd_query_key_value(body, "ip", ip, sizeof(ip)) != ESP_OK) { send_plain_status(req, "400 Bad Request", "missing ip field"); return ESP_OK; }
    url_decode(ip);
    struct in_addr a;
    if (ip[0] && !parse_ipv4_text(ip, &a)) { send_plain_status(req, "400 Bad Request", "invalid IPv4; use e.g. 192.168.43.10 or leave empty for auto scan"); return ESP_OK; }
    if (ip[0]) {
        esp_netif_ip_info_t info;
        if (!s_sta_netif || esp_netif_get_ip_info(s_sta_netif, &info) != ESP_OK || info.ip.addr == 0) {
            send_plain_status(req, "409 Conflict", "STA is not connected yet; cannot validate a fixed car IP. Retry after WiFi gets an IP.");
            return ESP_OK;
        }
        uint32_t mask = ntohl(info.netmask.addr);
        uint32_t my = ntohl(info.ip.addr);
        uint32_t target = ntohl(a.s_addr);
        uint32_t net = my & mask, bcast = net | ~mask;
        if ((target & mask) != net || target == my || target == net || target == bcast) {
            send_plain_status(req, "400 Bad Request", "fixed car IP must be another usable host in this ESP32's current STA subnet");
            return ESP_OK;
        }
    }
    esp_err_t e = nvs_save_car_ip(ip);
    if (e != ESP_OK) {
        char msg[96]; snprintf(msg, sizeof(msg), "save failed: %s", esp_err_to_name(e));
        send_plain_status(req, "500 Internal Server Error", msg);
        return ESP_OK;
    }
    taskENTER_CRITICAL(&s_state_mux);
    strncpy(s_car_ip_hint, ip, sizeof(s_car_ip_hint) - 1);
    s_car_ip_hint[sizeof(s_car_ip_hint) - 1] = 0;
    s_car_ip[0] = 0; s_probe_ip[0] = 0; s_probe_ms = 0;
    taskEXIT_CRITICAL(&s_state_mux);
    char resp[180];
    int n = snprintf(resp, sizeof(resp), ip[0] ? "已设置固定车机 IP: %s（下一轮探测生效）" : "已切换为自动扫描（不再固定单一车机 IP）", ip);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(resp)) n = sizeof(resp) - 1;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, resp, n);
    return ESP_OK;
}

static esp_err_t h_carip(httpd_req_t *req) {
    if (!web_action_allowed(req)) {
        send_plain_status(req, "403 Forbidden", "forbidden: POST with X-ER6-Request: 1 from the installer page");
        return ESP_OK;
    }
    // Car-IP hint/cache changes conflict with an install target scan too; same atomic
    // gate, immediate 409 while any install/network/config/action/query owns it.
    int busy = OP_NONE;
    if (!op_try_begin(OP_CARIP, &busy)) {
        send_busy_status(req, "/api/carip", busy);
        return ESP_OK;
    }
    esp_err_t e = h_carip_locked(req);
    op_end();
    return e;
}

// Caller owns OP_SHELL_QUERY; all exits release in h_log below.
static esp_err_t h_log_locked(httpd_req_t *req) {
    static char out[16000];
    static const char cmd[] =
        "echo '== logs (tail) =='; "
        "for f in autoupdate.log updater-ab.log session.log consumer.log hellocar.log audio.log bluetoothd.log; do "
        "echo \"--- $f ---\"; "
        "if [ -f /data/hellocar/logs/$f ]; then tail -n 40 /data/hellocar/logs/$f | tail -c 1200; else echo '(none)'; fi; done; "
        "echo; echo '== state =='; "
        "[ -d /tmp/hellocar-run ] && echo 'session: /tmp/hellocar-run present' || echo 'session: none'; "
        "echo \"hellocar-daily: $(systemctl is-active hellocar-daily.service 2>/dev/null)\"; "
        "echo \"autoupdate timer: $(systemctl is-active er6-autoupdate.timer 2>/dev/null)\"; "
        "echo \"VERSION=$(cat /data/hellocar/VERSION 2>/dev/null) AUTOUPDATE_VERSION=$(cat /data/hellocar/AUTOUPDATE_VERSION 2>/dev/null)\"; "
        "echo; echo '== tools =='; "
        "for t in openssl flock timeout cmp sha256sum curl; do p=''; "
        "for d in /bin /usr/bin /sbin /usr/sbin /usr/local/bin; do [ -x \"$d/$t\" ] && p=\"$d/$t\" && break; done; "
        "[ -z \"$p\" ] && p=$(which $t 2>/dev/null); "
        "echo \"$t: ${p:-MISSING}\"; done; "
        "timeout -k 2 10 true >/dev/null 2>&1; echo \"timeout -k rc=$?\"; "
        "flock -w 1 /tmp/er6.fp true >/dev/null 2>&1; echo \"flock -w rc=$?\"; "
        "( exec 7>/tmp/er6.fp; flock -n 7 ) 2>/dev/null; echo \"flock -n rc=$?\"; "
        "h=$(openssl dgst -sha256 </dev/null 2>/dev/null | awk '{print $NF}'); [ \"$h\" = e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 ] && echo openssl-dgst=OK || echo openssl-dgst=BAD; "
        "h=$(sha256sum </dev/null 2>/dev/null | awk '{print $1}'); [ \"$h\" = e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 ] && echo sha256sum=OK || echo sha256sum=BAD; "
        "cmp -s /dev/null /dev/null && echo cmp=OK || echo cmp=BAD";
    int rc = car_exec_locked(cmd, out, sizeof(out), 30000);
    char *m = strstr(out, "__ER6_END__");
    if (m) *m = 0;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    if (rc == CAR_EXEC_CMD_FAILED) {
        httpd_resp_sendstr(req, "ERROR: 4445 connected but the command failed or its output timed out (not retried)");
    } else if (rc != 0) {
        httpd_resp_sendstr(req, "ERROR: 4445 shell unreachable (车机没连上热点？)");
    } else {
        httpd_resp_sendstr(req, out);
    }
    return ESP_OK;
}

static esp_err_t h_log(httpd_req_t *req) {
    // Read-only, but still uses the shared shell: try once, and immediately return a busy
    // status instead of queueing behind an install or another action. /api/status and
    // /api/devlog remain available (local snapshots) while this is rejected.
    int busy = OP_NONE;
    if (!op_try_begin(OP_SHELL_QUERY, &busy)) {
        char msg[192];
        int n = snprintf(msg, sizeof(msg), "busy: %s；本次未读取车机日志，请稍后重试", op_kind_name(busy));
        if (n < 0) n = 0;
        if (n >= (int)sizeof(msg)) n = sizeof(msg) - 1;
        send_plain_status(req, "409 Conflict", msg);
        return ESP_OK;
    }
    esp_err_t e = h_log_locked(req);
    op_end();
    return e;
}

// Last 16 KB of the ESP32's own log, held in RAM. Useful when the car's one-shot 4444
// shell was already consumed (or 4445 is gone) and /api/log cannot reach any car log.
static esp_err_t h_devlog(httpd_req_t *req) {
    static char snapshot[DEVLOG_CAP];
    size_t n;
    taskENTER_CRITICAL(&s_devlog_mux);
    n = s_devlog_len;
    if (n >= DEVLOG_CAP) n = DEVLOG_CAP - 1;
    memcpy(snapshot, s_devlog, n);
    taskEXIT_CRITICAL(&s_devlog_mux);
    snapshot[n] = 0;
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, snapshot, n);
    return ESP_OK;
}

static void web_start(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 10240;
    cfg.max_uri_handlers = 12;
    cfg.lru_purge_enable = true;
    httpd_handle_t srv = NULL;
    if (httpd_start(&srv, &cfg) != ESP_OK) { ESP_LOGE(TAG, "httpd_start failed"); return; }
    httpd_uri_t uris[] = {
        { .uri = "/",             .method = HTTP_GET, .handler = h_index },
        { .uri = "/api/status",   .method = HTTP_GET, .handler = h_status },
        // Mutating endpoints are POST-only (plus X-ER6-Request / same-origin checks in handlers).
        { .uri = "/api/check",    .method = HTTP_POST, .handler = h_action },
        { .uri = "/api/download", .method = HTTP_POST, .handler = h_action },
        { .uri = "/api/install",  .method = HTTP_POST, .handler = h_action },
        { .uri = "/api/sta",      .method = HTTP_POST, .handler = h_sta },
        { .uri = "/api/carip",    .method = HTTP_POST, .handler = h_carip },
        { .uri = "/api/log",      .method = HTTP_GET, .handler = h_log },
        { .uri = "/api/devlog",   .method = HTTP_GET, .handler = h_devlog },
    };
    for (int i = 0; i < (int)(sizeof(uris) / sizeof(uris[0])); i++) httpd_register_uri_handler(srv, &uris[i]);
    ESP_LOGI(TAG, "HTTP server started (open http://<ESP32 STA IP>/ on the hotspot LAN)");
}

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
    status_cache_store(rc, out);   // the installer probe is the live status refresh source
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
        prompt_post(PROMPT_ALREADY);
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
        prompt_post(PROMPT_DONE);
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
            // A network config, web car action or status query is in progress. Do not
            // touch Wi-Fi, the car shell, the LED or the failure counter; retry soon.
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
    taskENTER_CRITICAL(&s_state_mux);
    s_installer_running = false;   // status_cache_task takes over cache refresh now
    taskEXIT_CRITICAL(&s_state_mux);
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

void app_main(void) {
    esp_log_set_vprintf(devlog_vprintf);   // keep the last 16 KB of log in RAM for /api/devlog
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    // Visible in the UART boot log: the real embedded text length (no trailing NUL) is 1,514,188.
    ESP_LOGI(TAG, "embedded autoupdate base64: %u chars", (unsigned)strlen(autoupdate_b64_txt_start));

    // Flash run log (v1.2 port, 24 KiB er6log partition): start the boot/installer run record.
    // Failure-tolerant: no partition / no slot just leaves this disabled; the installer continues.
    er6_log_esp_init();
    er6_log_esp_add_known_secret(STA_SSID_DEFAULT);
    er6_log_esp_add_known_secret(STA_PASS_DEFAULT);
    er6_log_esp_start_run();
    er6_log_esp_note("BOOT: app_main start (embedded autoupdate b64 %u chars)", (unsigned)strlen(autoupdate_b64_txt_start));
    er6_log_esp_start_console();  // early: owns UART0 RX via uart_driver_install (keeps ESP_LOG TX path)

    led_init();
    xTaskCreate(led_task, "led", 3072, NULL, 3, NULL);
    audio_init();
    if (s_prompt_q) xTaskCreate(audio_task, "audio", 4096, NULL, 4, NULL);
    usb_init();
    wifi_init();
    er6_log_esp_add_known_secret(s_sta_ssid);
    er6_log_esp_add_known_secret(s_sta_pass);
    er6_log_esp_note("wifi_init done: APSTA started");
    QueueHandle_t action_q = xQueueCreate(1, sizeof(car_action_job_t));
    if (action_q && xTaskCreate(car_action_task, "car_action", 6144, action_q, 5, NULL) == pdPASS) {
        s_action_q = action_q;
    } else {
        ESP_LOGE(TAG, "car action worker unavailable; /api/check|download|install will return 503");
    }
    if (xTaskCreate(status_cache_task, "status_cache", 6144, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "status cache task unavailable; /api/status will show last cached snapshot");
    }
    web_start();
    er6_log_esp_note("web server started");
    taskENTER_CRITICAL(&s_state_mux);
    s_installer_running = false;
    taskEXIT_CRITICAL(&s_state_mux);
    if (xTaskCreate(installer_task, "installer", 8192, NULL, 5, NULL) == pdPASS) {
        taskENTER_CRITICAL(&s_state_mux);
        s_installer_running = true;
        taskEXIT_CRITICAL(&s_state_mux);
        er6_log_esp_note("installer task created");
    } else {
        ESP_LOGE(TAG, "installer task unavailable; background status refresh enabled");
    }
    prompt_post(PROMPT_BOOT);
}
