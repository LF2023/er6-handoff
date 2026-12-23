// er6_privacy.c — 可移植 C 版 Flash 日志 v1.2 隐私过滤（不依赖 ESP-IDF）。
//
// 语义参照 esp32s3-flash-log/src/flashlog/privacy.py v1.2：
//   * 完整 JSON：结构解析 + 敏感字段整个子树替换 + 非敏感字符串再做明文/内嵌 JSON 处理；
//   * 畸形 JSON：词法回退（引号键 + 冒号，值按引号/容器/裸值整体替换）；
//   * 明文规则：私钥块、JWT、Authorization、URL userinfo、token 前缀、Wi-Fi KV、
//     通用 secret KV、VIN、MAC、device_id、known_secrets；
//   * 流式：只释放完整行 / 完整 JSON 块 / 完整 PEM 块，未闭合原始字节留在 RAM。
// C 端差异（详见 work/flashlog-integration-progress.md）：
//   * 以 UTF-8 字节计 pending 上限（Python 按 code point）；
//   * JSON 数字按原词法拷贝（Python 会重排浮点格式）；重复键全部保留；
//   * 解析深度上限 24；超限回退词法脱敏；
//   * \u0000 解码为 U+FFFD；孤立代理项编码为 U+FFFD；
//   * 不支持 Python 的全部 Unicode 空白边界（覆盖常用空白/U+3000 等）。
#include "er6_privacy.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define ER6_BUF_HARD_CAP (16u * 1024u * 1024u)
#define ER6_JSON_MAX_PARSE_DEPTH 24

// ---------------------------------------------------------------------------
// growable NUL-terminated buffer
// ---------------------------------------------------------------------------
void er6_buf_init(er6_buf_t *b) { b->data = NULL; b->len = 0; b->cap = 0; }
void er6_buf_free(er6_buf_t *b) { free(b->data); b->data = NULL; b->len = 0; b->cap = 0; }
void er6_buf_clear(er6_buf_t *b) { b->len = 0; if (b->data) b->data[0] = '\0'; }
const char *er6_buf_cstr(const er6_buf_t *b) { return b->data ? b->data : ""; }

int er6_buf_reserve(er6_buf_t *b, size_t extra) {
    if (extra > ER6_BUF_HARD_CAP || b->len > ER6_BUF_HARD_CAP - extra) return -1;
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return 0;
    size_t nc = b->cap ? b->cap : 64;
    while (nc < need) { if (nc > ER6_BUF_HARD_CAP / 2) { nc = need; break; } nc *= 2; }
    char *p = (char *)realloc(b->data, nc);
    if (!p) return -1;
    b->data = p; b->cap = nc; b->data[b->len] = '\0';
    return 0;
}

int er6_buf_append(er6_buf_t *b, const void *data, size_t len) {
    if (len == 0 || data == NULL) return 0;
    if (er6_buf_reserve(b, len) != 0) return -1;
    memcpy(b->data + b->len, data, len);
    b->len += len; b->data[b->len] = '\0';
    return 0;
}
int er6_buf_append_str(er6_buf_t *b, const char *s) { return er6_buf_append(b, s, strlen(s)); }
int er6_buf_append_char(er6_buf_t *b, char c) { return er6_buf_append(b, &c, 1); }

int er6_buf_appendf(er6_buf_t *b, const char *fmt, ...) {
    va_list ap, cp;
    va_start(ap, fmt);
    va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (n < 0) { va_end(ap); return -1; }
    if (er6_buf_reserve(b, (size_t)n) != 0) { va_end(ap); return -1; }
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
    return 0;
}

char *er6_buf_detach(er6_buf_t *b) {
    if (b->data == NULL) {
        char *p = (char *)malloc(1);
        if (p) p[0] = '\0';
        b->len = 0; b->cap = 0;
        return p;
    }
    char *p = b->data;
    b->data = NULL; b->len = 0; b->cap = 0;
    return p;
}

// ---------------------------------------------------------------------------
// ASCII/UTF-8 helpers (Python str/bytes approximations, documented above)
// ---------------------------------------------------------------------------
static int er6_is_lb_ascii_word(unsigned char c) { return isalnum(c) || c == '_' || c == '-'; }
static int er6_utf8_decode(const unsigned char *s, size_t n, size_t *consumed);
// Approximation of Python \w for boundary checks: ASCII alnum/_ plus non-punctuation high code points.
static int er6_is_word_cp(int cp) {
    if (cp < 0x80) return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || cp == '_';
    if (cp == 0xD7 || cp == 0xF7) return 0;
    if (cp >= 0x80 && cp <= 0xBF) return 0;
    if (cp >= 0x2000 && cp <= 0x2BFF) return 0;
    if (cp >= 0x2E00 && cp <= 0x2E7F) return 0;
    if (cp >= 0x3000 && cp <= 0x303F) return 0;
    if (cp >= 0xFE00 && cp <= 0xFE6F) return 0;
    if (cp >= 0xFF01 && cp <= 0xFF20) return 0;
    if (cp >= 0xFF3B && cp <= 0xFF40) return 0;
    if (cp >= 0xFF5B && cp <= 0xFF65) return 0;
    if (cp >= 0x1F000) return 0;
    if (cp == 0xFEFF || cp == 0x200B) return 0;
    return 1;
}


static size_t er6_ws_len_at(const char *s, size_t n, size_t i) {
    if (i >= n) return 0;
    unsigned char c = (unsigned char)s[i];
    if ((c >= 0x09 && c <= 0x0d) || c == 0x20 || (c >= 0x1c && c <= 0x1f)) return 1;
    if (c == 0xC2 && i + 1 < n && ((unsigned char)s[i + 1] == 0x85 || (unsigned char)s[i + 1] == 0xA0)) return 2;
    if (c == 0xE1 && i + 2 < n && (unsigned char)s[i + 1] == 0x9A && (unsigned char)s[i + 2] == 0x80) return 3;
    if (c == 0xE2 && i + 2 < n) {
        unsigned char b1 = (unsigned char)s[i + 1], b2 = (unsigned char)s[i + 2];
        if (b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8A) || b2 == 0xA8 || b2 == 0xA9 || b2 == 0xAF)) return 3;
        if (b1 == 0x81 && b2 == 0x9F) return 3;
    }
    if (c == 0xE3 && i + 2 < n && (unsigned char)s[i + 1] == 0x80 && (unsigned char)s[i + 2] == 0x80) return 3;
    return 0;
}
static size_t er6_skip_ws(const char *s, size_t n, size_t i) {
    while (i < n) { size_t w = er6_ws_len_at(s, n, i); if (!w) break; i += w; }
    return i;
}
static int er6_ci_match(const char *s, size_t n, size_t i, const char *lit) {
    size_t l = strlen(lit);
    if (i > n || l > n - i) return 0;
    for (size_t k = 0; k < l; k++) {
        unsigned char a = (unsigned char)s[i + k], b = (unsigned char)lit[k];
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + 32);
        if (a != b) return 0;
    }
    return 1;
}
static int er6_starts_at(const char *s, size_t n, size_t i, const char *lit) {
    size_t l = strlen(lit);
    return i <= n && l <= n - i && memcmp(s + i, lit, l) == 0;
}
static int er6_lb_ok_ascii(const char *s, size_t i) {
    return i == 0 || !er6_is_lb_ascii_word((unsigned char)s[i - 1]);
}
static int er6_boundary_before(const char *s, size_t i) {
    if (i == 0) return 1;
    size_t j = i - 1;
    while (j > 0 && (((unsigned char)s[j] & 0xC0) == 0x80)) j--;
    size_t c = 0;
    int cp = er6_utf8_decode((const unsigned char *)s + j, i - j, &c);
    if (cp < 0) return 1;
    return !er6_is_word_cp(cp);
}
static int er6_boundary_after(const char *s, size_t n, size_t i) {
    if (i >= n) return 1;
    size_t c = 0;
    int cp = er6_utf8_decode((const unsigned char *)s + i, n - i, &c);
    if (cp < 0) return 1;
    return !er6_is_word_cp(cp);
}

// decode one UTF-8 code point; returns -1 on invalid (consumed=1).
static int er6_utf8_decode(const unsigned char *s, size_t n, size_t *consumed) {
    *consumed = 1;
    if (n == 0) return -1;
    unsigned char b0 = s[0];
    if (b0 < 0x80) return b0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (n < 2 || (s[1] & 0xC0) != 0x80) return -1;
        *consumed = 2; return ((b0 & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (n < 3 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return -1;
        if (b0 == 0xE0 && s[1] < 0xA0) return -1;
        if (b0 == 0xED && s[1] >= 0xA0) return -1;
        *consumed = 3; return ((b0 & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (n < 4 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) return -1;
        if (b0 == 0xF0 && s[1] < 0x90) return -1;
        if (b0 == 0xF4 && s[1] >= 0x90) return -1;
        *consumed = 4; return ((b0 & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    return -1;
}

// True iff there exists a code point that is neither whitespace nor U+FFFD/U+200B/U+FEFF.
int er6_privacy_text_meaningful(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t w = er6_ws_len_at(s, n, i);
        if (w) { i += w; continue; }
        size_t c = 1;
        int cp = er6_utf8_decode((const unsigned char *)s + i, n - i, &c);
        if (cp < 0) { i += c; continue; }  // invalid byte decodes to U+FFFD (replace) -> not meaningful
        if (cp == 0xFFFD || cp == 0x200B || cp == 0xFEFF) { i += c; continue; }
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// PEM private-key block matcher (used by plain pass and streaming boundary logic)
// ---------------------------------------------------------------------------
static int er6_pk_header_ok(const char *s, size_t j, size_t t) {
    if (t >= j + 17 && memcmp(s + t - 17, "PRIVATE KEY BLOCK", 17) == 0) return 1;
    if (t >= j + 11 && memcmp(s + t - 11, "PRIVATE KEY", 11) == 0) return 1;
    return 0;
}
static int er6_pk_begin_at(const char *s, size_t n, size_t i, size_t *hdr_end) {
    if (i > n || n - i < 16) return 0;
    if (memcmp(s + i, "-----BEGIN ", 11) != 0) return 0;
    size_t j = i + 11, t = j;
    while (t < n) { unsigned char c = (unsigned char)s[t]; if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ') t++; else break; }
    if (!er6_pk_header_ok(s, j, t)) return 0;
    if (t + 5 > n || memcmp(s + t, "-----", 5) != 0) return 0;
    *hdr_end = t + 5; return 1;
}
static int er6_pk_end_at(const char *s, size_t n, size_t i, size_t *end_after) {
    if (i > n || n - i < 14) return 0;
    if (memcmp(s + i, "-----END ", 9) != 0) return 0;
    size_t j = i + 9, t = j;
    while (t < n) { unsigned char c = (unsigned char)s[t]; if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ') t++; else break; }
    if (!er6_pk_header_ok(s, j, t)) return 0;
    if (t + 5 > n || memcmp(s + t, "-----", 5) != 0) return 0;
    *end_after = t + 5; return 1;
}
static int er6_find_pk_end(const char *s, size_t n, size_t from, size_t *end_after) {
    for (size_t i = from; i + 14 <= n; i++) {
        if (s[i] == '-' && memcmp(s + i, "-----END ", 9) == 0) {
            size_t e;
            if (er6_pk_end_at(s, n, i, &e)) { *end_after = e; return 1; }
        }
    }
    return 0;
}
// Returns 1 and sets *out_start to the first BEGIN that has no matching END after it.
static int er6_find_unclosed_pem_start(const char *s, size_t n, size_t *out_start) {
    size_t pos = 0;
    while (pos < n) {
        size_t i = pos, he = 0;
        int found = 0;
        for (; i + 16 <= n; i++) {
            if (s[i] == '-' && memcmp(s + i, "-----BEGIN ", 11) == 0 && er6_pk_begin_at(s, n, i, &he)) { found = 1; break; }
        }
        if (!found) return 0;
        size_t ee;
        if (er6_find_pk_end(s, n, he, &ee)) { pos = ee; continue; }
        *out_start = i; return 1;
    }
    return 0;
}

static char *er6_pass_private_key(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        size_t he = 0;
        if (er6_pk_begin_at(s, n, i, &he)) {
            size_t ee = 0;
            int found = er6_find_pk_end(s, n, he, &ee);
            if (er6_buf_append_str(&o, "[REDACTED_PRIVATE_KEY]") != 0) goto oom;
            i = found ? ee : n;
            continue;
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static int er6_is_jwt_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}
static char *er6_pass_jwt(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        if (i + 3 <= n && memcmp(s + i, "eyJ", 3) == 0 && er6_boundary_before(s, i)) {
            size_t p = i + 3, c = 0;
            while (p < n && er6_is_jwt_char((unsigned char)s[p])) { p++; c++; }
            if (c >= 5 && p < n && s[p] == '.') {
                size_t p1 = p + 1; c = 0;
                while (p1 < n && er6_is_jwt_char((unsigned char)s[p1])) { p1++; c++; }
                if (c >= 5 && p1 < n && s[p1] == '.') {
                    size_t p2 = p1 + 1; c = 0;
                    while (p2 < n && er6_is_jwt_char((unsigned char)s[p2])) { p2++; c++; }
                    if (c >= 5 && er6_boundary_after(s, n, p2)) {
                        if (er6_buf_append_str(&o, "[REDACTED_JWT]") != 0) goto oom;
                        i = p2; continue;
                    }
                }
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static char *er6_pass_auth(const char *s, size_t n) {
    static const char *const schemes[] = {"Bearer", "Basic", "Token"};
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        size_t kl = 0;
        if (er6_boundary_before(s, i)) {
            if (er6_ci_match(s, n, i, "proxy-authorization")) kl = 19;
            else if (er6_ci_match(s, n, i, "authorization")) kl = 13;
        }
        if (kl) {
            size_t p = er6_skip_ws(s, n, i + kl);
            if (p < n && (s[p] == ':' || s[p] == '=')) {
                p = er6_skip_ws(s, n, p + 1);
                size_t v = p;
                for (size_t k = 0; k < sizeof(schemes) / sizeof(schemes[0]); k++) {
                    size_t sl = strlen(schemes[k]);
                    if (er6_ci_match(s, n, v, schemes[k])) {
                        size_t w = er6_skip_ws(s, n, v + sl);
                        if (w > v + sl && w < n && !er6_ws_len_at(s, n, w) && s[w] != ',' && s[w] != ';') { v = w; break; }
                    }
                }
                size_t e = v;
                while (e < n && !er6_ws_len_at(s, n, e) && s[e] != ',' && s[e] != ';') e++;
                if (e > v) {
                    if (er6_buf_append(&o, s + i, p - i) != 0) goto oom;
                    if (er6_buf_append_str(&o, "[REDACTED_AUTH]") != 0) goto oom;
                    i = e; continue;
                }
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static char *er6_pass_url_userinfo(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        if (er6_boundary_before(s, i) && isalpha((unsigned char)s[i])) {
            size_t p = i + 1;
            while (p < n && (isalnum((unsigned char)s[p]) || s[p] == '+' || s[p] == '.' || s[p] == '-')) p++;
            if (p + 3 <= n && s[p] == ':' && s[p + 1] == '/' && s[p + 2] == '/') {
                size_t u = p + 3;
                while (u < n && !er6_ws_len_at(s, n, u) && s[u] != '/' && s[u] != ':' && s[u] != '@') u++;
                if (u > p + 3 && u < n && s[u] == ':') {
                    size_t q = u + 1;
                    while (q < n && s[q] != '@' && !er6_ws_len_at(s, n, q)) q++;
                    if (q > u + 1 && q < n && s[q] == '@') {
                        if (er6_buf_append(&o, s + i, u + 1 - i) != 0) goto oom;
                        if (er6_buf_append_str(&o, "[REDACTED_URL_PASSWORD]") != 0) goto oom;
                        if (er6_buf_append_char(&o, '@') != 0) goto oom;
                        i = q + 1; continue;
                    }
                }
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static size_t er6_count_class(const char *s, size_t n, size_t i, int kind) {
    size_t p = i;
    while (p < n) {
        unsigned char c = (unsigned char)s[p];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        if (kind == 0) ok = ok || c == '_';
        else if (kind == 1) ok = ok || c == '_' || c == '-';
        else ok = ok || c == '-';
        if (!ok) break;
        p++;
    }
    return p - i;
}
static size_t er6_token_prefix_len(const char *s, size_t n, size_t i) {
    size_t p, c;
    if (er6_starts_at(s, n, i, "github_pat_")) {
        p = i + 11; c = er6_count_class(s, n, p, 0); p += c;
        if (c >= 20 && er6_boundary_after(s, n, p)) return p - i;
    }
    if (i + 4 <= n && s[i] == 'g' && s[i + 1] == 'h' && strchr("pousr", s[i + 2]) != NULL && s[i + 2] != '\0' && s[i + 3] == '_') {
        p = i + 4; c = er6_count_class(s, n, p, 0); p += c;
        if (c >= 20 && er6_boundary_after(s, n, p)) return p - i;
    }
    if (er6_starts_at(s, n, i, "AIza")) {
        p = i + 4; c = er6_count_class(s, n, p, 1); p += c;
        if (c >= 20 && er6_boundary_after(s, n, p)) return p - i;
    }
    if (er6_starts_at(s, n, i, "AKIA")) {
        if (i + 20 <= n) {
            int ok = 1;
            for (size_t k = 0; k < 16; k++) { unsigned char c2 = (unsigned char)s[i + 4 + k]; if (!((c2 >= '0' && c2 <= '9') || (c2 >= 'A' && c2 <= 'Z'))) { ok = 0; break; } }
            if (ok && er6_boundary_after(s, n, i + 20)) return 20;
        }
    }
    if (i + 5 <= n && s[i] == 'x' && s[i + 1] == 'o' && s[i + 2] == 'x' && strchr("baprs", s[i + 3]) != NULL && s[i + 3] != '\0' && s[i + 4] == '-') {
        p = i + 5; c = er6_count_class(s, n, p, 2); p += c;
        if (c >= 10 && er6_boundary_after(s, n, p)) return p - i;
    }
    if (er6_starts_at(s, n, i, "sk-")) {
        p = i + 3; c = er6_count_class(s, n, p, 1); p += c;
        if (c >= 20 && er6_boundary_after(s, n, p)) return p - i;
    }
    return 0;
}
static char *er6_pass_token_prefix(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        if (er6_boundary_before(s, i)) {
            size_t tl = er6_token_prefix_len(s, n, i);
            if (tl) {
                if (er6_buf_append_str(&o, "[REDACTED_TOKEN]") != 0) goto oom;
                i += tl; continue;
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static size_t er6_match_any_ci(const char *s, size_t n, size_t p, const char *const *list, size_t cnt) {
    for (size_t k = 0; k < cnt; k++) {
        if (er6_ci_match(s, n, p, list[k])) return strlen(list[k]);
    }
    return 0;
}

static size_t er6_match_wifi_key(const char *s, size_t n, size_t i) {
    static const char *const suf_a[] = {"ssid", "name", "password", "pass", "psk", "key", "名称", "名", "密码", "口令", "凭据"};
    static const char *const suf_b[] = {"ssid", "name", "password", "pass", "psk", "key"};
    static const char *const suf_hot[] = {"名称", "名", "密码", "口令"};
    static const char *const suf_wl[] = {"名称", "密码"};
    if (i >= n || !er6_lb_ok_ascii(s, i)) return 0;
    if (er6_ci_match(s, n, i, "wi")) {
        size_t p = i + 2;
        if (p < n && s[p] == '-') p++;
        if (er6_ci_match(s, n, p, "fi")) {
            p = er6_skip_ws(s, n, p + 2);
            size_t l = er6_match_any_ci(s, n, p, suf_a, sizeof(suf_a) / sizeof(suf_a[0]));
            if (l) return p + l - i;
        }
    }
    if (er6_ci_match(s, n, i, "wifi")) {
        size_t p = i + 4;
        if (p < n && (s[p] == '_' || s[p] == '-')) p++;
        size_t l = er6_match_any_ci(s, n, p, suf_b, sizeof(suf_b) / sizeof(suf_b[0]));
        if (l) return p + l - i;
    }
    if (er6_ci_match(s, n, i, "ssid")) return 4;
    if (er6_ci_match(s, n, i, "wpa")) {
        size_t p = i + 3;
        if (p < n && (s[p] == '_' || s[p] == '-')) p++;
        if (er6_ci_match(s, n, p, "psk")) return p + 3 - i;
    }
    if (er6_ci_match(s, n, i, "psk")) return 3;
    if (er6_ci_match(s, n, i, "pre")) {
        size_t p = i + 3;
        if (p < n && (s[p] == '_' || s[p] == '-')) p++;
        if (er6_ci_match(s, n, p, "shared")) {
            p += 6;
            if (p < n && (s[p] == '_' || s[p] == '-')) p++;
            if (er6_ci_match(s, n, p, "key")) return p + 3 - i;
        }
    }
    if (er6_starts_at(s, n, i, "热点")) {
        size_t p = er6_skip_ws(s, n, i + 6);
        size_t l = er6_match_any_ci(s, n, p, suf_hot, sizeof(suf_hot) / sizeof(suf_hot[0]));
        if (l) return p + l - i;
        return 6;
    }
    if (er6_starts_at(s, n, i, "无线")) {
        size_t p = i + 6;
        if (er6_starts_at(s, n, p, "网络") || er6_starts_at(s, n, p, "连接")) p += 6;
        p = er6_skip_ws(s, n, p);
        size_t l = er6_match_any_ci(s, n, p, suf_wl, sizeof(suf_wl) / sizeof(suf_wl[0]));
        if (l) return p + l - i;
    }
    if (er6_starts_at(s, n, i, "网络名称")) return 12;
    return 0;
}

// After a key, match Python's sep + _VALUE pattern. On success *val_start is the first byte
// of the value (after whitespace) and *val_end is one past it.
static int er6_kv_mask_value(const char *s, size_t n, size_t key_end, size_t *val_start, size_t *val_end) {
    size_t p = er6_skip_ws(s, n, key_end);
    size_t sepl = 0;
    if (p < n) {
        if (s[p] == '=' || s[p] == ':') sepl = 1;
        else if (er6_starts_at(s, n, p, "：") || er6_starts_at(s, n, p, "是") || er6_starts_at(s, n, p, "为")) sepl = 3;
    }
    if (!sepl) return 0;
    p = er6_skip_ws(s, n, p + sepl);
    if (p >= n) return 0;
    if (er6_starts_at(s, n, p, "[REDACTED")) return 0;   // (?!\[REDACTED)
    size_t e = p;
    unsigned char qc = (unsigned char)s[p];
    if (qc == '"' || qc == '\'') {
        size_t t = p + 1;
        int closed = 0;
        while (t < n) {
            if (s[t] == '\\') { t += 2; continue; }
            if ((unsigned char)s[t] == qc) { closed = 1; t++; break; }
            t++;
        }
        if (closed) {
            *val_start = p; *val_end = t; return 1;
        }
    }
    while (e < n) {
        if (er6_ws_len_at(s, n, e)) break;
        unsigned char c = (unsigned char)s[e];
        if (c == '&' || c == ',' || c == ';' || c == ')' || c == ']' || c == '}') break;
        if (er6_starts_at(s, n, e, "，") || er6_starts_at(s, n, e, "；")) break;
        e++;
    }
    if (e <= p) return 0;
    *val_start = p; *val_end = e; return 1;
}

static char *er6_pass_wifi_kv(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        size_t kl = er6_match_wifi_key(s, n, i);
        if (kl) {
            size_t vs = 0, ve = 0;
            if (er6_kv_mask_value(s, n, i + kl, &vs, &ve)) {
                if (er6_buf_append(&o, s + i, vs - i) != 0) goto oom;
                if (er6_buf_append_str(&o, "[REDACTED_WIFI_CREDENTIAL]") != 0) goto oom;
                i = ve; continue;
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static const char *const ER6_SECRET_KEY_VARIANTS[] = {
    "password", "passwd", "passphrase",
    "apikey", "api_key", "api-key",
    "xapikey", "xapi_key", "xapi-key",
    "x_apikey", "x_api_key", "x_api-key",
    "x-apikey", "x-api_key", "x-api-key",
    "accesstoken", "access_token", "access-token",
    "refreshtoken", "refresh_token", "refresh-token",
    "idtoken", "id_token", "id-token",
    "authtoken", "auth_token", "auth-token",
    "clientsecret", "client_secret", "client-secret",
    "credential", "credentials",
    "privatekey", "private_key", "private-key",
    "setcookie", "set_cookie", "set-cookie",
    "proxyauthorization", "proxy_authorization", "proxy-authorization",
    "cookie", "authorization", "secret", "token", "pass", "pwd",
    "私钥", "密码", "口令", "令牌", "密钥"
};

static char *er6_pass_secret_kv(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    const size_t nv = sizeof(ER6_SECRET_KEY_VARIANTS) / sizeof(ER6_SECRET_KEY_VARIANTS[0]);
    size_t i = 0;
    while (i < n) {
        int matched = 0;
        if (er6_lb_ok_ascii(s, i)) {
            for (size_t k = 0; k < nv; k++) {
                size_t kl = strlen(ER6_SECRET_KEY_VARIANTS[k]);
                if (!er6_ci_match(s, n, i, ER6_SECRET_KEY_VARIANTS[k])) continue;
                size_t vs = 0, ve = 0;
                if (er6_kv_mask_value(s, n, i + kl, &vs, &ve)) {
                    if (er6_buf_append(&o, s + i, vs - i) != 0) goto oom;
                    if (er6_buf_append_str(&o, "[REDACTED]") != 0) goto oom;
                    i = ve; matched = 1; break;
                }
            }
        }
        if (matched) continue;
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static int er6_is_vin_char(unsigned char c) {
    if (c >= '0' && c <= '9') return 1;
    if (c >= 'A' && c <= 'Z') return c != 'I' && c != 'O' && c != 'Q';
    return 0;
}

static char *er6_pass_vin_label(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        size_t kl = 0;
        if (er6_ci_match(s, n, i, "vin") && er6_boundary_before(s, i) && er6_boundary_after(s, n, i + 3)) kl = 3;
        else if (er6_starts_at(s, n, i, "车辆识别代号")) kl = 18;
        else if (er6_starts_at(s, n, i, "车辆识别码")) kl = 15;
        else if (er6_starts_at(s, n, i, "车架号")) kl = 9;
        if (kl) {
            size_t key_end = i + kl;
            size_t p = er6_skip_ws(s, n, key_end);
            int has_sep = 0;
            if (p < n) {
                if (s[p] == '=' || s[p] == ':') { p++; has_sep = 1; }
                else if (er6_starts_at(s, n, p, "：") || er6_starts_at(s, n, p, "是") || er6_starts_at(s, n, p, "为")) { p += 3; has_sep = 1; }
                if (has_sep) p = er6_skip_ws(s, n, p);
            }
            if (p + 17 <= n) {
                int ok = 1;
                for (size_t k = 0; k < 17; k++) if (!er6_is_vin_char((unsigned char)s[p + k])) { ok = 0; break; }
                if (ok && er6_boundary_after(s, n, p + 17)) {
                    if (er6_buf_append(&o, s + i, kl) != 0) goto oom;
                    if (p == key_end) { if (er6_buf_append_char(&o, '=') != 0) goto oom; }
                    else if (er6_buf_append(&o, s + key_end, p - key_end) != 0) goto oom;
                    if (er6_buf_append_str(&o, "[REDACTED_VIN]") != 0) goto oom;
                    i = p + 17; continue;
                }
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static char *er6_pass_vin_generic(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        if (er6_boundary_before(s, i) && i + 17 <= n) {
            int ok = 1, has_digit = 0, has_alpha = 0;
            for (size_t k = 0; k < 17; k++) {
                unsigned char c = (unsigned char)s[i + k];
                if (!er6_is_vin_char(c)) { ok = 0; break; }
                if (c >= '0' && c <= '9') has_digit = 1; else has_alpha = 1;
            }
            if (ok && has_digit && has_alpha && er6_boundary_after(s, n, i + 17)) {
                if (er6_buf_append_str(&o, "[REDACTED_VIN]") != 0) goto oom;
                i += 17; continue;
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static int er6_is_hex(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static char *er6_pass_mac_colon(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        if (i > 0 && (er6_is_hex((unsigned char)s[i - 1]) || s[i - 1] == ':')) {
            if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
            i++; continue;
        }
        size_t p = i; int ok = 1;
        for (int g = 0; g < 5 && ok; g++) {
            if (p + 3 > n || !er6_is_hex((unsigned char)s[p]) || !er6_is_hex((unsigned char)s[p + 1]) || (s[p + 2] != ':' && s[p + 2] != '-')) { ok = 0; break; }
            p += 3;
        }
        if (ok) {
            if (p + 2 > n || !er6_is_hex((unsigned char)s[p]) || !er6_is_hex((unsigned char)s[p + 1])) ok = 0;
            else if (p + 2 < n && (er6_is_hex((unsigned char)s[p + 2]) || s[p + 2] == ':')) ok = 0;
        }
        if (ok) {
            if (er6_buf_append_str(&o, "[REDACTED_MAC]") != 0) goto oom;
            i = p + 2; continue;
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static char *er6_pass_mac_dot(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        if (er6_boundary_before(s, i) && i + 14 <= n && s[i + 4] == '.' && s[i + 9] == '.') {
            int ok = 1;
            for (size_t k = 0; k < 14; k++) {
                if (k == 4 || k == 9) continue;
                if (!er6_is_hex((unsigned char)s[i + k])) { ok = 0; break; }
            }
            if (ok && er6_boundary_after(s, n, i + 14)) {
                if (er6_buf_append_str(&o, "[REDACTED_MAC]") != 0) goto oom;
                i += 14; continue;
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static size_t er6_match_mac_label_key(const char *s, size_t n, size_t i) {
    size_t kl = 0;
    if (er6_ci_match(s, n, i, "base")) {
        size_t p = i + 4;
        if (p < n && (s[p] == ' ' || s[p] == '_' || s[p] == '-')) p++;
        if (er6_ci_match(s, n, p, "mac")) kl = p + 3 - i;
    }
    if (!kl && er6_ci_match(s, n, i, "mac")) {
        size_t p = er6_skip_ws(s, n, i + 3);
        if (er6_starts_at(s, n, p, "地址")) kl = p + 6 - i;
        else kl = 3;
    }
    if (!kl && er6_ci_match(s, n, i, "bssid")) kl = 5;
    if (!kl && er6_starts_at(s, n, i, "物理地址")) kl = 12;
    if (kl && !er6_boundary_after(s, n, i + kl)) kl = 0;
    return kl;
}
static char *er6_pass_mac_label(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        if (er6_boundary_before(s, i)) {
            size_t kl = er6_match_mac_label_key(s, n, i);
            if (kl) {
                size_t p = er6_skip_ws(s, n, i + kl);
                if (p < n) {
                    if (s[p] == ':' || s[p] == '=') p++;
                    else if (er6_starts_at(s, n, p, "：")) p += 3;
                }
                p = er6_skip_ws(s, n, p);
                if (p + 12 <= n) {
                    int ok = 1;
                    for (size_t k = 0; k < 12; k++) if (!er6_is_hex((unsigned char)s[p + k])) { ok = 0; break; }
                    if (ok && er6_boundary_after(s, n, p + 12)) {
                        if (er6_buf_append(&o, s + i, kl) != 0) goto oom;
                        if (er6_buf_append_str(&o, "=[REDACTED_MAC]") != 0) goto oom;
                        i = p + 12; continue;
                    }
                }
            }
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static const char *const ER6_DEVICE_KEY_VARIANTS[] = {
    "sn", "s/n", "serial", "serial_number", "serialnumber", "serial_no", "serialno",
    "设备唯一编号", "设备唯一标识", "设备编号", "设备号", "设备ID",
    "deviceid", "device_id", "device-id", "uniqueid", "unique_id", "unique-id",
    "udid", "meid", "imei", "uuid", "androidid", "android_id", "android-id",
    "advertisingid", "advertising_id", "advertising-id"
};

static char *er6_pass_device_id(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    const size_t nv = sizeof(ER6_DEVICE_KEY_VARIANTS) / sizeof(ER6_DEVICE_KEY_VARIANTS[0]);
    size_t i = 0;
    while (i < n) {
        int matched = 0;
        if (er6_lb_ok_ascii(s, i)) {
            for (size_t k = 0; k < nv; k++) {
                size_t kl = strlen(ER6_DEVICE_KEY_VARIANTS[k]);
                if (!er6_ci_match(s, n, i, ER6_DEVICE_KEY_VARIANTS[k])) continue;
                size_t p = er6_skip_ws(s, n, i + kl);
                size_t sepl = 0;
                if (p < n) {
                    if (s[p] == '=' || s[p] == ':') sepl = 1;
                    else if (er6_starts_at(s, n, p, "：") || er6_starts_at(s, n, p, "是") || er6_starts_at(s, n, p, "为")) sepl = 3;
                }
                if (!sepl) continue;
                p = er6_skip_ws(s, n, p + sepl);
                if (p >= n) continue;
                size_t e = p; int vok = 0;
                unsigned char qc = (unsigned char)s[p];
                if (qc == '"' || qc == '\'') {
                    size_t t = p + 1;
                    while (t < n) {
                        if (s[t] == '\\') { t += 2; continue; }
                        if ((unsigned char)s[t] == qc) { e = t + 1; vok = 1; break; }
                        t++;
                    }
                } else {
                    while (e < n) { unsigned char c = (unsigned char)s[e]; if (isalnum(c) || c == ':' || c == '+' || c == '.' || c == '_' || c == '-') e++; else break; }
                    if (e > p) vok = 1;
                }
                if (!vok) continue;
                if (er6_buf_append(&o, s + i, p - i) != 0) goto oom;
                if (er6_buf_append_str(&o, "[REDACTED_DEVICE_ID]") != 0) goto oom;
                i = e; matched = 1; break;
            }
        }
        if (matched) continue;
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

static char *er6_pass_known_secrets(const er6_redactor_t *r, const char *s, size_t n) {
    if (r == NULL || r->secret_count <= 0) {
        char *copy = (char *)malloc(n + 1);
        if (!copy) return NULL;
        memcpy(copy, s, n); copy[n] = '\0'; return copy;
    }
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        int hit = -1;
        for (int k = 0; k < r->secret_count; k++) {
            size_t l = r->secret_lens[k];
            if (l && i + l <= n && memcmp(s + i, r->secrets[k], l) == 0) { hit = k; break; }
        }
        if (hit >= 0) {
            if (er6_buf_append_str(&o, "[REDACTED_CREDENTIAL]") != 0) goto oom;
            i += r->secret_lens[hit]; continue;
        }
        if (er6_buf_append_char(&o, s[i]) != 0) goto oom;
        i++;
    }
    return er6_buf_detach(&o);
oom: er6_buf_free(&o); return NULL;
}

char *er6_redact_plain_alloc(const er6_redactor_t *r, const char *text) {
    if (!text) text = "";
    size_t n = strlen(text);
    char *cur = (char *)malloc(n + 1);
    if (!cur) return NULL;
    memcpy(cur, text, n + 1);
    char *nx;
#define ER6_PLAIN_STEP(call) do { nx = (call); free(cur); cur = nx; if (!cur) return NULL; } while (0)
    ER6_PLAIN_STEP(er6_pass_private_key(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_jwt(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_auth(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_url_userinfo(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_token_prefix(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_wifi_kv(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_secret_kv(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_vin_label(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_vin_generic(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_mac_colon(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_mac_dot(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_mac_label(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_device_id(cur, strlen(cur)));
    ER6_PLAIN_STEP(er6_pass_known_secrets(r, cur, strlen(cur)));
#undef ER6_PLAIN_STEP
    return cur;
}

// ---------------------------------------------------------------------------
// JSON helpers: UTF-8 decode, canonical key classification, parser/emitter
// ---------------------------------------------------------------------------
static int er6_hex4(const char *s, size_t n, size_t i, unsigned *out) {
    if (i + 4 > n) return 0;
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
        char c = s[i + k]; int h;
        if (c >= '0' && c <= '9') h = c - '0';
        else if (c >= 'a' && c <= 'f') h = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') h = c - 'A' + 10;
        else return 0;
        v = (v << 4) | (unsigned)h;
    }
    *out = v; return 1;
}
static int er6_buf_append_cp(er6_buf_t *b, unsigned cp) {
    char t[4];
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) { t[0] = (char)cp; return er6_buf_append(b, t, 1); }
    if (cp < 0x800) { t[0] = (char)(0xC0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 0x3F)); return er6_buf_append(b, t, 2); }
    if (cp < 0x10000) { t[0] = (char)(0xE0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[2] = (char)(0x80 | (cp & 0x3F)); return er6_buf_append(b, t, 3); }
    t[0] = (char)(0xF0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); t[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[3] = (char)(0x80 | (cp & 0x3F)); return er6_buf_append(b, t, 4);
}

// Decode a JSON string literal s[start..] (must start with double quote) into out.
// \u0000 and lone surrogates become U+FFFD so the C string stays usable.
static int er6_json_decode_string(const char *s, size_t n, size_t start, size_t *end_out, er6_buf_t *out) {
    if (start >= n || s[start] != '"') return 0;
    size_t i = start + 1;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') { *end_out = i + 1; return 1; }
        if (c == '\\') {
            if (i + 1 >= n) return 0;
            char e = s[i + 1];
            switch (e) {
                case '"': if (er6_buf_append_char(out, '"') != 0) return -1; i += 2; break;
                case '\\': if (er6_buf_append_char(out, '\\') != 0) return -1; i += 2; break;
                case '/': if (er6_buf_append_char(out, '/') != 0) return -1; i += 2; break;
                case 'b': if (er6_buf_append_char(out, '\b') != 0) return -1; i += 2; break;
                case 'f': if (er6_buf_append_char(out, '\f') != 0) return -1; i += 2; break;
                case 'n': if (er6_buf_append_char(out, '\n') != 0) return -1; i += 2; break;
                case 'r': if (er6_buf_append_char(out, '\r') != 0) return -1; i += 2; break;
                case 't': if (er6_buf_append_char(out, '\t') != 0) return -1; i += 2; break;
                case 'u': {
                    unsigned cp;
                    if (!er6_hex4(s, n, i + 2, &cp)) return 0;
                    i += 6;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        unsigned lo;
                        if (i + 6 <= n && s[i] == '\\' && s[i + 1] == 'u' && er6_hex4(s, n, i + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i += 6;
                        } else cp = 0xFFFD;
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) cp = 0xFFFD;
                    if (er6_buf_append_cp(out, cp) != 0) return -1;
                    break;
                }
                default: return 0;
            }
            continue;
        }
        if (c < 0x20) return 0;
        if (er6_buf_append_char(out, (char)c) != 0) return -1;
        i++;
    }
    return 0;
}

static int er6_canonical_key(const char *key, er6_buf_t *out) {
    size_t n = strlen(key), i = 0;
    while (i < n) {
        size_t c = 1;
        int cp = er6_utf8_decode((const unsigned char *)key + i, n - i, &c);
        if (cp < 0) { i += c; continue; }
        if (cp >= 'A' && cp <= 'Z') cp += 32;
        if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9') || (cp >= 0x4E00 && cp <= 0x9FFF)) {
            if (er6_buf_append_cp(out, (unsigned)cp) != 0) return -1;
        }
        i += c;
    }
    return 0;
}
static int er6_str_in_list(const char *s, const char *const *list, size_t cnt) {
    for (size_t i = 0; i < cnt; i++) if (strcmp(s, list[i]) == 0) return 1;
    return 0;
}
// Tri-state: 1 = sensitive (*out_ph set), 0 = non-sensitive, -1 = OOM (fail closed; caller aborts redaction).
static int er6_json_placeholder_for_key(const char *key, const char **out_ph) {
    *out_ph = NULL;
    static const char *const L1[] = {"wireless", "networkname", "热点", "热点名"};
    static const char *const L2[] = {"mac", "bssid", "basemac", "wifimac", "ethernetmac", "physicaladdress"};
    static const char *const L3[] = {"sn", "uuid", "serial", "devicesn"};
    static const char *const L4[] = {"pwd", "pass"};
    static const char *const L5[] = {"auth", "bearer"};
    er6_buf_t c; er6_buf_init(&c);
    if (er6_canonical_key(key, &c) != 0) { er6_buf_free(&c); return -1; }
    const char *cat = er6_buf_cstr(&c);
    const char *ph = NULL;
    size_t l = strlen(cat);
    if (l == 0) goto done;
    if (strstr(cat, "privatekey") || strstr(key, "私钥")) ph = "[REDACTED_PRIVATE_KEY]";
    else if (strstr(cat, "cookie")) ph = "[REDACTED_COOKIE]";
    else if (strstr(cat, "authorization") || er6_str_in_list(cat, L5, 2)) ph = "[REDACTED_AUTH]";
    else if (strstr(cat, "ssid") || strstr(cat, "wifi") || strstr(cat, "wlan") || strstr(cat, "psk") || er6_str_in_list(cat, L1, 4)) ph = "[REDACTED_WIFI_CREDENTIAL]";
    else if (strncmp(cat, "vin", 3) == 0 || (l >= 3 && strcmp(cat + l - 3, "vin") == 0) || strstr(cat, "vehicleidentification") || strcmp(cat, "vehicleid") == 0) ph = "[REDACTED_VIN]";
    else if (strstr(cat, "macaddress") || strstr(cat, "macaddr") || er6_str_in_list(cat, L2, 6)) ph = "[REDACTED_MAC]";
    else if (strstr(cat, "deviceid") || strstr(cat, "deviceidentifier") || strstr(cat, "uniqueid") || strstr(cat, "udid") || strstr(cat, "imei") || strstr(cat, "meid") || strstr(cat, "serialnumber") || strstr(cat, "serialno") || strstr(cat, "androidid") || strstr(cat, "advertisingid") || er6_str_in_list(cat, L3, 4)) ph = "[REDACTED_DEVICE_ID]";
    else if (strstr(cat, "password") || strstr(cat, "passwd") || strstr(cat, "passphrase") || strstr(cat, "secret") || er6_str_in_list(cat, L4, 2)) ph = "[REDACTED]";
    else if (strstr(cat, "token") || strstr(cat, "apikey") || strstr(cat, "accesskey") || strstr(cat, "credential")) ph = "[REDACTED_TOKEN]";
done:
    er6_buf_free(&c);
    *out_ph = ph;
    return ph != NULL ? 1 : 0;
}

typedef struct {
    const char *s;
    size_t n;
    size_t i;
    const er6_redactor_t *r;
    er6_buf_t *out;
    int parse_depth;
} er6_jp_t;

static int er6_jp_redact_spans(const er6_redactor_t *r, const char *text, int depth, char **out);
static int er6_jp_value(er6_jp_t *p, int emit, int sdepth);

static void er6_jp_ws(er6_jp_t *p) {
    while (p->i < p->n) {
        char c = p->s[p->i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->i++; else break;
    }
}
static int er6_jp_emit_string(er6_jp_t *p, const char *s, size_t len) {
    er6_buf_t *o = p->out;
    if (er6_buf_append_char(o, '"') != 0) return -1;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') { if (er6_buf_append(o, "\\\"", 2) != 0) return -1; }
        else if (c == '\\') { if (er6_buf_append(o, "\\\\", 2) != 0) return -1; }
        else if (c == '\b') { if (er6_buf_append(o, "\\b", 2) != 0) return -1; }
        else if (c == '\f') { if (er6_buf_append(o, "\\f", 2) != 0) return -1; }
        else if (c == '\n') { if (er6_buf_append(o, "\\n", 2) != 0) return -1; }
        else if (c == '\r') { if (er6_buf_append(o, "\\r", 2) != 0) return -1; }
        else if (c == '\t') { if (er6_buf_append(o, "\\t", 2) != 0) return -1; }
        else if (c < 0x20) { char t[7]; snprintf(t, sizeof(t), "\\u%04x", (unsigned)c); if (er6_buf_append(o, t, 6) != 0) return -1; }
        else { if (er6_buf_append_char(o, (char)c) != 0) return -1; }
    }
    return er6_buf_append_char(o, '"');
}
static int er6_json_number_end(const char *s, size_t n, size_t i, size_t *end) {
    size_t q = i;
    if (q < n && s[q] == '-') q++;
    if (q >= n) return 0;
    if (s[q] == '0') q++;
    else if (s[q] >= '1' && s[q] <= '9') { q++; while (q < n && s[q] >= '0' && s[q] <= '9') q++; }
    else return 0;
    if (q < n && s[q] == '.') { q++; if (q >= n || s[q] < '0' || s[q] > '9') return 0; while (q < n && s[q] >= '0' && s[q] <= '9') q++; }
    if (q < n && (s[q] == 'e' || s[q] == 'E')) { q++; if (q < n && (s[q] == '+' || s[q] == '-')) q++; if (q >= n || s[q] < '0' || s[q] > '9') return 0; while (q < n && s[q] >= '0' && s[q] <= '9') q++; }
    *end = q; return 1;
}

static int er6_jp_object(er6_jp_t *p, int emit, int sdepth);
static int er6_jp_array(er6_jp_t *p, int emit, int sdepth);

static int er6_jp_value(er6_jp_t *p, int emit, int sdepth) {
    if (sdepth > 8) {
        int r = er6_jp_value(p, 0, -1);
        if (r <= 0) return r;
        if (emit && er6_buf_append_str(p->out, "\"[REDACTED_RECURSION_LIMIT]\"") != 0) return -1;
        return 1;
    }
    if (p->i >= p->n) return 0;
    char c = p->s[p->i];
    if (c == '{') return er6_jp_object(p, emit, sdepth);
    if (c == '[') return er6_jp_array(p, emit, sdepth);
    if (c == '"') {
        er6_buf_t dec; er6_buf_init(&dec);
        size_t end = 0;
        int rr = er6_json_decode_string(p->s, p->n, p->i, &end, &dec);
        if (rr != 1) { er6_buf_free(&dec); return rr; }
        p->i = end;
        if (emit) {
            char *plain = er6_redact_plain_alloc(p->r, er6_buf_cstr(&dec));
            if (!plain) { er6_buf_free(&dec); return -1; }
            char *safe = plain;
            if (sdepth >= 0 && sdepth < 6 && (strchr(plain, '{') || strchr(plain, '['))) {
                char *nested = NULL;
                int nr = er6_jp_redact_spans(p->r, plain, sdepth + 1, &nested);
                if (nr != 0) { free(plain); er6_buf_free(&dec); return -1; }
                free(plain); safe = nested;
            }
            int er = er6_jp_emit_string(p, safe, strlen(safe));
            free(safe);
            er6_buf_free(&dec);
            return er == 0 ? 1 : -1;
        }
        er6_buf_free(&dec);
        return 1;
    }
    if (c == 't' && p->i + 4 <= p->n && memcmp(p->s + p->i, "true", 4) == 0) {
        if (emit && er6_buf_append(p->out, "true", 4) != 0) return -1;
        p->i += 4; return 1;
    }
    if (c == 'f' && p->i + 5 <= p->n && memcmp(p->s + p->i, "false", 5) == 0) {
        if (emit && er6_buf_append(p->out, "false", 5) != 0) return -1;
        p->i += 5; return 1;
    }
    if (c == 'n' && p->i + 4 <= p->n && memcmp(p->s + p->i, "null", 4) == 0) {
        if (emit && er6_buf_append(p->out, "null", 4) != 0) return -1;
        p->i += 4; return 1;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t end = 0;
        if (!er6_json_number_end(p->s, p->n, p->i, &end)) return 0;
        if (emit && er6_buf_append(p->out, p->s + p->i, end - p->i) != 0) return -1;
        p->i = end; return 1;
    }
    return 0;
}

static int er6_jp_object(er6_jp_t *p, int emit, int sdepth) {
    if (p->i >= p->n || p->s[p->i] != '{') return 0;
    if (p->parse_depth >= ER6_JSON_MAX_PARSE_DEPTH) return 0;
    p->parse_depth++;
    p->i++;
    int res = 0;
    if (emit && er6_buf_append_char(p->out, '{') != 0) { res = -1; goto out; }
    er6_jp_ws(p);
    if (p->i < p->n && p->s[p->i] == '}') {
        p->i++;
        if (emit && er6_buf_append_char(p->out, '}') != 0) { res = -1; goto out; }
        res = 1; goto out;
    }
    for (;;) {
        if (p->i >= p->n || p->s[p->i] != '"') { res = 0; break; }
        er6_buf_t key; er6_buf_init(&key);
        size_t kend = 0;
        int kr = er6_json_decode_string(p->s, p->n, p->i, &kend, &key);
        if (kr != 1) { er6_buf_free(&key); res = kr; break; }
        p->i = kend;
        er6_jp_ws(p);
        if (p->i >= p->n || p->s[p->i] != ':') { er6_buf_free(&key); res = 0; break; }
        p->i++;
        er6_jp_ws(p);
        const char *ph = NULL;
        int ph_res = er6_json_placeholder_for_key(er6_buf_cstr(&key), &ph);
        if (ph_res < 0) { er6_buf_free(&key); res = -1; break; }
        if (emit) {
            if (er6_jp_emit_string(p, er6_buf_cstr(&key), key.len) != 0 || er6_buf_append_char(p->out, ':') != 0) { er6_buf_free(&key); res = -1; break; }
        }
        int vr;
        if (ph) {
            if (emit && er6_jp_emit_string(p, ph, strlen(ph)) != 0) { er6_buf_free(&key); res = -1; break; }
            vr = er6_jp_value(p, 0, -1);
        } else {
            vr = er6_jp_value(p, emit, sdepth < 0 ? -1 : sdepth + 1);
        }
        er6_buf_free(&key);
        if (vr <= 0) { res = vr; break; }
        er6_jp_ws(p);
        if (p->i < p->n && p->s[p->i] == ',') { p->i++; if (emit && er6_buf_append_char(p->out, ',') != 0) { res = -1; break; } er6_jp_ws(p); continue; }
        if (p->i < p->n && p->s[p->i] == '}') {
            p->i++;
            if (emit && er6_buf_append_char(p->out, '}') != 0) { res = -1; break; }
            res = 1; break;
        }
        res = 0; break;
    }
out:
    p->parse_depth--;
    return res;
}

static int er6_jp_array(er6_jp_t *p, int emit, int sdepth) {
    if (p->i >= p->n || p->s[p->i] != '[') return 0;
    if (p->parse_depth >= ER6_JSON_MAX_PARSE_DEPTH) return 0;
    p->parse_depth++;
    p->i++;
    int res = 0;
    if (emit && er6_buf_append_char(p->out, '[') != 0) { res = -1; goto out; }
    er6_jp_ws(p);
    if (p->i < p->n && p->s[p->i] == ']') {
        p->i++;
        if (emit && er6_buf_append_char(p->out, ']') != 0) { res = -1; goto out; }
        res = 1; goto out;
    }
    for (;;) {
        int vr = er6_jp_value(p, emit, sdepth < 0 ? -1 : sdepth + 1);
        if (vr <= 0) { res = vr; break; }
        er6_jp_ws(p);
        if (p->i < p->n && p->s[p->i] == ',') { p->i++; if (emit && er6_buf_append_char(p->out, ',') != 0) { res = -1; break; } er6_jp_ws(p); continue; }
        if (p->i < p->n && p->s[p->i] == ']') {
            p->i++;
            if (emit && er6_buf_append_char(p->out, ']') != 0) { res = -1; break; }
            res = 1; break;
        }
        res = 0; break;
    }
out:
    p->parse_depth--;
    return res;
}

// Returns 0 on success and sets *out (malloc'ed); -1 on OOM. Invalid JSON spans are left
// as literal text for the lexical fallback pass.
static int er6_jp_redact_spans(const er6_redactor_t *r, const char *text, int depth, char **out) {
    size_t n = strlen(text);
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        if (text[i] == '{' || text[i] == '[') {
            size_t len0 = o.len;
            er6_jp_t p;
            p.s = text; p.n = n; p.i = i; p.r = r; p.out = &o; p.parse_depth = 0;
            int rr = er6_jp_value(&p, 1, depth + 1);
            if (rr > 0) { i = p.i; continue; }
            if (rr < 0) { er6_buf_free(&o); return -1; }
            o.len = len0; if (o.data) o.data[len0] = '\0';
        }
        if (er6_buf_append_char(&o, text[i]) != 0) { er6_buf_free(&o); return -1; }
        i++;
    }
    *out = er6_buf_detach(&o);
    return 0;
}

static int er6_buf_replace_all(er6_buf_t *b, const char *pat, const char *repl) {
    size_t pl = strlen(pat), rl = strlen(repl);
    if (pl == 0) return 0;
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < b->len) {
        if (i + pl <= b->len && memcmp(b->data + i, pat, pl) == 0) {
            if (er6_buf_append(&o, repl, rl) != 0) { er6_buf_free(&o); return -1; }
            i += pl;
        } else {
            if (er6_buf_append_char(&o, b->data[i]) != 0) { er6_buf_free(&o); return -1; }
            i++;
        }
    }
    free(b->data); *b = o; return 0;
}

static int er6_decode_json_like_key(const char *tok, size_t len, er6_buf_t *out) {
    if (len >= 1 && tok[0] == '"') {
        er6_buf_t tmp; er6_buf_init(&tmp);
        size_t e = 0;
        int r = er6_json_decode_string(tok, len, 0, &e, &tmp);
        if (r == -1) { er6_buf_free(&tmp); return -1; }
        if (r == 1 && e == len) { *out = tmp; return 0; }
        er6_buf_free(&tmp);
    }
    size_t a = 1;
    size_t e = (len >= 2) ? len - 1 : len;
    if (a > e) a = e;
    er6_buf_t inner; er6_buf_init(&inner);
    if (er6_buf_append(&inner, tok + a, e - a) != 0) { er6_buf_free(&inner); return -1; }
    if (er6_buf_replace_all(&inner, "\\\"", "\"") != 0) { er6_buf_free(&inner); return -1; }
    if (er6_buf_replace_all(&inner, "\\'", "'") != 0) { er6_buf_free(&inner); return -1; }
    if (er6_buf_replace_all(&inner, "\\\\", "\\") != 0) { er6_buf_free(&inner); return -1; }
    er6_buf_t wrapped; er6_buf_init(&wrapped);
    if (er6_buf_append_char(&wrapped, '"') != 0) { er6_buf_free(&wrapped); er6_buf_free(&inner); return -1; }
    for (size_t i = 0; i < inner.len; i++) {
        if (inner.data[i] == '"') { if (er6_buf_append(&wrapped, "\\\"", 2) != 0) { er6_buf_free(&wrapped); er6_buf_free(&inner); return -1; } }
        else if (er6_buf_append_char(&wrapped, inner.data[i]) != 0) { er6_buf_free(&wrapped); er6_buf_free(&inner); return -1; }
    }
    if (er6_buf_append_char(&wrapped, '"') != 0) { er6_buf_free(&wrapped); er6_buf_free(&inner); return -1; }
    er6_buf_t dec; er6_buf_init(&dec);
    size_t de = 0;
    size_t wl = wrapped.len;
    int r = er6_json_decode_string(er6_buf_cstr(&wrapped), wl, 0, &de, &dec);
    er6_buf_free(&wrapped);
    if (r == 1 && de == wl) { er6_buf_free(&inner); *out = dec; return 0; }   // note wrapped.len stale after free: checked before? see below
    er6_buf_free(&dec);
    *out = inner; return 0;
}

static size_t er6_scan_quoted(const char *s, size_t n, size_t start, int *closed) {
    char q = s[start];
    size_t i = start + 1;
    while (i < n) {
        if (s[i] == '\\') { i += 2; continue; }
        if (s[i] == q) { *closed = 1; return i + 1; }
        i++;
    }
    *closed = 0; return n;
}

// 0 = closed, 1 = open/unterminated, 2 = mismatched (bad).
static int er6_scan_container(const char *s, size_t n, size_t start, size_t *end) {
    char stack[128];
    int sp = 0;
    char quote = 0;
    size_t i = start;
    while (i < n) {
        char ch = s[i];
        if (quote) {
            if (ch == '\\') { i += 2; continue; }
            if (ch == quote) quote = 0;
        } else {
            if (ch == '"' || ch == '\'') quote = ch;
            else if (ch == '{' || ch == '[') {
                if (sp >= 128) { *end = n; return 1; }  // treat as open: conservative mask-to-end
                stack[sp++] = (ch == '{') ? '}' : ']';
            } else if (ch == '}' || ch == ']') {
                if (sp == 0 || ch != stack[sp - 1]) { *end = i + 1; return 2; }
                sp--;
                if (sp == 0) { *end = i + 1; return 0; }
            }
        }
        i++;
    }
    *end = n; return 1;
}

static int er6_looks_like_json_start(const char *s, size_t n, size_t i) {
    char ch = s[i];
    size_t j = i + 1;
    while (j < n) { size_t w = er6_ws_len_at(s, n, j); if (!w) break; j += w; }
    if (ch == '{') return j >= n || s[j] == '"' || s[j] == '\'' || s[j] == '}';
    if (ch == '[') {
        if (j >= n) return 1;
        return strchr("{[\"'-0123456789tfn", s[j]) != NULL;
    }
    return 0;
}

static void er6_json_candidate_info(const char *s, size_t n, int *incomplete, size_t *last_end) {
    size_t i = 0, last = 0;
    while (i < n) {
        if ((s[i] == '{' || s[i] == '[') && er6_looks_like_json_start(s, n, i)) {
            size_t e = 0;
            int st = er6_scan_container(s, n, i, &e);
            if (st != 0) { *incomplete = 1; *last_end = last; return; }
            last = e; i = e; continue;
        }
        i++;
    }
    *incomplete = 0; *last_end = last;
}

static int er6_redact_json_lexical(const char *text, char **out) {
    size_t n = strlen(text);
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        char ch = text[i];
        if (ch != '"' && ch != '\'') {
            if (er6_buf_append_char(&o, ch) != 0) goto oom;
            i++; continue;
        }
        int closed = 0;
        size_t end = er6_scan_quoted(text, n, i, &closed);
        if (!closed) { if (er6_buf_append(&o, text + i, n - i) != 0) goto oom; break; }
        size_t j = er6_skip_ws(text, n, end);
        if (j < n && text[j] == ':') {
            er6_buf_t kb; er6_buf_init(&kb);
            if (er6_decode_json_like_key(text + i, end - i, &kb) != 0) { er6_buf_free(&kb); goto oom; }
            const char *ph = NULL;
            int ph_res = er6_json_placeholder_for_key(er6_buf_cstr(&kb), &ph);
            er6_buf_free(&kb);
            if (ph_res < 0) goto oom;
            if (ph) {
                if (er6_buf_append(&o, text + i, end - i) != 0) goto oom;
                if (er6_buf_append(&o, text + end, j + 1 - end) != 0) goto oom;
                size_t k = j + 1;
                while (k < n) { size_t w = er6_ws_len_at(text, n, k); if (!w) break; if (er6_buf_append(&o, text + k, w) != 0) goto oom; k += w; }
                if (k >= n) { if (er6_buf_append_char(&o, '"') != 0 || er6_buf_append_str(&o, ph) != 0 || er6_buf_append_char(&o, '"') != 0) goto oom; i = k; continue; }
                char vch = text[k];
                if (vch == '"' || vch == '\'') {
                    int c2 = 0;
                    size_t vend = er6_scan_quoted(text, n, k, &c2);
                    if (er6_buf_append_char(&o, vch) != 0 || er6_buf_append_str(&o, ph) != 0 || er6_buf_append_char(&o, vch) != 0) goto oom;
                    i = vend; continue;
                }
                if (vch == '{' || vch == '[') {
                    size_t vend = 0;
                    int st = er6_scan_container(text, n, k, &vend);
                    if (er6_buf_append_char(&o, '"') != 0 || er6_buf_append_str(&o, ph) != 0 || er6_buf_append_char(&o, '"') != 0) goto oom;
                    i = (st == 0) ? vend : n; continue;
                }
                size_t vend = k;
                while (vend < n && text[vend] != ',' && text[vend] != '}' && text[vend] != ']' && text[vend] != '\n' && text[vend] != '\r') vend++;
                if (er6_buf_append_char(&o, '"') != 0 || er6_buf_append_str(&o, ph) != 0 || er6_buf_append_char(&o, '"') != 0) goto oom;
                i = vend; continue;
            }
            if (er6_buf_append(&o, text + i, end - i) != 0) goto oom;
            i = end; continue;
        }
        if (er6_buf_append(&o, text + i, end - i) != 0) goto oom;
        i = end;
    }
    *out = er6_buf_detach(&o); return 0;
oom: er6_buf_free(&o); return -1;
}

void er6_redactor_init(er6_redactor_t *r) { if (r) memset(r, 0, sizeof(*r)); }

int er6_redactor_add_known_secret_n(er6_redactor_t *r, const char *secret, size_t len) {
    if (!r || !secret || len == 0 || len >= ER6_REDACTOR_SECRET_MAX) return -1;
    for (int i = 0; i < r->secret_count; i++) {
        if (r->secret_lens[i] == len && memcmp(r->secrets[i], secret, len) == 0) return 0;
    }
    if (r->secret_count >= ER6_REDACTOR_MAX_KNOWN) return -1;
    memcpy(r->secrets[r->secret_count], secret, len);
    r->secrets[r->secret_count][len] = '\0';
    r->secret_lens[r->secret_count] = len;
    r->secret_count++;
    // longest first (Python sorts known_secrets by length descending)
    for (int i = 0; i < r->secret_count; i++) {
        for (int j = i + 1; j < r->secret_count; j++) {
            if (r->secret_lens[j] > r->secret_lens[i]) {
                char tmp[ER6_REDACTOR_SECRET_MAX];
                size_t tl = r->secret_lens[i];
                memcpy(tmp, r->secrets[i], ER6_REDACTOR_SECRET_MAX);
                memcpy(r->secrets[i], r->secrets[j], ER6_REDACTOR_SECRET_MAX);
                memcpy(r->secrets[j], tmp, ER6_REDACTOR_SECRET_MAX);
                r->secret_lens[i] = r->secret_lens[j]; r->secret_lens[j] = tl;
            }
        }
    }
    return 0;
}

int er6_redactor_add_known_secret(er6_redactor_t *r, const char *secret) {
    return secret ? er6_redactor_add_known_secret_n(r, secret, strlen(secret)) : -1;
}

char *er6_redact_alloc(const er6_redactor_t *r, const char *text) {
    if (!text) text = "";
    char *s1 = NULL;
    if (er6_jp_redact_spans(r, text, 0, &s1) != 0) return NULL;
    char *s2 = NULL;
    if (er6_redact_json_lexical(s1, &s2) != 0) { free(s1); return NULL; }
    free(s1);
    char *s3 = er6_redact_plain_alloc(r, s2);
    free(s2);
    if (!s3) return NULL;
    char *s4 = NULL;
    if (er6_jp_redact_spans(r, s3, 0, &s4) != 0) { free(s3); return NULL; }
    if (strcmp(s4, s3) != 0) {
        char *s5 = er6_redact_plain_alloc(r, s4);
        free(s4); free(s3);
        return s5;
    }
    free(s3);
    return s4;
}

int er6_redact_text(const er6_redactor_t *r, const char *text, size_t len, char **out) {
    if (!out) return -1;
    *out = NULL;
    if (!text) len = 0;
    er6_buf_t tmp; er6_buf_init(&tmp);
    for (size_t i = 0; i < len; i++) {
        if (text[i] == '\0') { if (er6_buf_append(&tmp, "\xEF\xBF\xBD", 3) != 0) { er6_buf_free(&tmp); return -1; } }
        else if (er6_buf_append_char(&tmp, text[i]) != 0) { er6_buf_free(&tmp); return -1; }
    }
    char *res = er6_redact_alloc(r, er6_buf_cstr(&tmp));
    er6_buf_free(&tmp);
    if (!res) return -1;
    *out = res; return 0;
}

// ---------------------------------------------------------------------------
// Streaming privacy buffer
// ---------------------------------------------------------------------------
static char *er6_redact_slice(const er6_redactor_t *r, const char *s, size_t n) {
    char *tmp = (char *)malloc(n + 1);
    if (!tmp) return NULL;
    if (n) memcpy(tmp, s, n);
    tmp[n] = '\0';
    char *res = er6_redact_alloc(r, tmp);
    free(tmp);
    return res;
}

int er6_stream_init(er6_stream_t *s, er6_redactor_t *r, size_t max_pending_raw_chars) {
    if (!s) return -1;
    memset(s, 0, sizeof(*s));
    s->redactor = r;
    s->max_pending_raw_chars = max_pending_raw_chars ? max_pending_raw_chars : 1;
    return 0;
}

void er6_stream_free(er6_stream_t *s) {
    if (!s) return;
    er6_buf_free(&s->buf);
    er6_buf_free(&s->pk_raw);
    s->has_pk = false;
}

size_t er6_stream_pending_raw_chars(const er6_stream_t *s) {
    if (!s) return 0;
    return s->buf.len + (s->has_pk ? s->pk_raw.len : 0);
}

static int er6_stream_overflow(er6_stream_t *s, er6_buf_t *out) {
    s->dropped_raw_chars += s->buf.len + (s->has_pk ? s->pk_raw.len : 0);
    s->buf.len = 0; if (s->buf.data) s->buf.data[0] = '\0';
    s->pk_raw.len = 0; if (s->pk_raw.data) s->pk_raw.data[0] = '\0';
    s->has_pk = false;
    s->drop_rest = true;
    s->overflow_drops++;
    return er6_buf_append_str(out, ER6_STREAM_OVERSIZE_PLACEHOLDER);
}

int er6_stream_feed(er6_stream_t *s, const char *text, size_t len, er6_buf_t *out) {
    if (!s || !out) return -1;
    if (s->closed) return -1;
    if (len == 0) return 0;
    if (s->drop_rest) { s->dropped_raw_chars += len; return 0; }
    if (er6_buf_append(&s->buf, text, len) != 0) return -1;
    for (;;) {
        if (s->has_pk) {
            if (er6_buf_append(&s->pk_raw, s->buf.data ? s->buf.data : "", s->buf.len) != 0) return -1;
            s->buf.len = 0; if (s->buf.data) s->buf.data[0] = '\0';
            const char *pk = s->pk_raw.data ? s->pk_raw.data : "";
            size_t ee = 0;
            if (!er6_find_pk_end(pk, s->pk_raw.len, 0, &ee)) {
                if (s->pk_raw.len > s->max_pending_raw_chars) { if (er6_stream_overflow(s, out) != 0) return -1; }
                break;
            }
            size_t nl = s->pk_raw.len;
            for (size_t q = ee; q < s->pk_raw.len; q++) if (s->pk_raw.data[q] == '\n') { nl = q; break; }
            if (nl == s->pk_raw.len) break;  // wait for newline after END
            char *clean = er6_redact_slice(s->redactor, s->pk_raw.data, nl + 1);
            if (!clean) return -1;
            int ar = er6_buf_append_str(out, clean);
            free(clean);
            if (ar != 0) return -1;
            size_t rest = s->pk_raw.len - (nl + 1);
            if (rest) memmove(s->pk_raw.data, s->pk_raw.data + nl + 1, rest);
            s->pk_raw.len = rest; if (s->pk_raw.data) s->pk_raw.data[rest] = '\0';
            er6_buf_free(&s->buf);
            s->buf = s->pk_raw;
            er6_buf_init(&s->pk_raw);
            s->has_pk = false;
            continue;
        }
        if (s->buf.len == 0) break;
        int incomplete = 0;
        size_t last_end = 0;
        er6_json_candidate_info(s->buf.data, s->buf.len, &incomplete, &last_end);
        if (incomplete) {
            if (s->buf.len > s->max_pending_raw_chars) { if (er6_stream_overflow(s, out) != 0) return -1; }
            break;
        }
        size_t boundary = 0;
        for (size_t q = s->buf.len; q > 0; q--) { if (s->buf.data[q - 1] == '\n') { boundary = q; break; } }
        if (last_end > boundary) boundary = last_end;
        if (boundary == 0) {
            if (s->buf.len > s->max_pending_raw_chars) { if (er6_stream_overflow(s, out) != 0) return -1; }
            break;
        }
        size_t upos = 0;
        if (er6_find_unclosed_pem_start(s->buf.data, boundary, &upos)) {
            if (upos > 0) {
                char *clean = er6_redact_slice(s->redactor, s->buf.data, upos);
                if (!clean) return -1;
                int ar = er6_buf_append_str(out, clean);
                free(clean);
                if (ar != 0) return -1;
            }
            size_t rest = s->buf.len - upos;
            if (rest) memmove(s->buf.data, s->buf.data + upos, rest);
            s->buf.len = rest; if (s->buf.data) s->buf.data[rest] = '\0';
            er6_buf_free(&s->pk_raw);
            s->pk_raw = s->buf;
            er6_buf_init(&s->buf);
            s->has_pk = true;
            continue;
        }
        char *clean = er6_redact_slice(s->redactor, s->buf.data, boundary);
        if (!clean) return -1;
        int ar = er6_buf_append_str(out, clean);
        free(clean);
        if (ar != 0) return -1;
        size_t rest = s->buf.len - boundary;
        if (rest) memmove(s->buf.data, s->buf.data + boundary, rest);
        s->buf.len = rest; if (s->buf.data) s->buf.data[rest] = '\0';
    }
    return 0;
}

int er6_stream_finish(er6_stream_t *s, er6_buf_t *out) {
    if (!s || !out) return -1;
    if (s->closed) return 0;
    s->closed = true;
    if (s->drop_rest) {
        s->dropped_raw_chars += s->buf.len;
        s->buf.len = 0; if (s->buf.data) s->buf.data[0] = '\0';
        return 0;
    }
    if (s->has_pk) {
        if (er6_buf_append(&s->pk_raw, s->buf.data ? s->buf.data : "", s->buf.len) != 0) return -1;
        s->buf.len = 0; if (s->buf.data) s->buf.data[0] = '\0';
        char *clean = er6_redact_slice(s->redactor, s->pk_raw.data ? s->pk_raw.data : "", s->pk_raw.len);
        s->pk_raw.len = 0; if (s->pk_raw.data) s->pk_raw.data[0] = '\0';
        s->has_pk = false;
        if (!clean) return -1;
        int ar = er6_buf_append_str(out, clean); free(clean); return ar;
    }
    char *clean = er6_redact_slice(s->redactor, s->buf.data ? s->buf.data : "", s->buf.len);
    s->buf.len = 0; if (s->buf.data) s->buf.data[0] = '\0';
    if (!clean) return -1;
    int ar = er6_buf_append_str(out, clean); free(clean); return ar;
}
