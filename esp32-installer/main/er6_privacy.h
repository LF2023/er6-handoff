// er6_privacy.h — Flash 日志 v1.2 的 C 移植：写入前流式隐私脱敏。
// 参照 esp32s3-flash-log/src/flashlog/privacy.py (仅作语义参考，未修改该工程)。
// 主机可编译；不依赖 ESP-IDF。
#ifndef ER6_PRIVACY_H
#define ER6_PRIVACY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 可增长、始终 NUL 结尾的字节缓冲（仅用于文本/UTF-8）。
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} er6_buf_t;

void er6_buf_init(er6_buf_t *b);
void er6_buf_free(er6_buf_t *b);
void er6_buf_clear(er6_buf_t *b);
int er6_buf_reserve(er6_buf_t *b, size_t extra);
int er6_buf_append(er6_buf_t *b, const void *data, size_t len);
int er6_buf_append_str(er6_buf_t *b, const char *s);
int er6_buf_append_char(er6_buf_t *b, char c);
int er6_buf_appendf(er6_buf_t *b, const char *fmt, ...);
char *er6_buf_detach(er6_buf_t *b);
const char *er6_buf_cstr(const er6_buf_t *b);

#define ER6_REDACTOR_MAX_KNOWN 8
#define ER6_REDACTOR_SECRET_MAX 96

typedef struct {
    char secrets[ER6_REDACTOR_MAX_KNOWN][ER6_REDACTOR_SECRET_MAX];
    size_t secret_lens[ER6_REDACTOR_MAX_KNOWN];
    int secret_count;
} er6_redactor_t;

void er6_redactor_init(er6_redactor_t *r);
// 追加已知敏感字面量（例如配置的 Wi-Fi SSID/密码）。满则忽略。返回 0 成功 / -1 未加入。
int er6_redactor_add_known_secret(er6_redactor_t *r, const char *secret);
int er6_redactor_add_known_secret_n(er6_redactor_t *r, const char *secret, size_t len);

// 全量文本脱敏：结构 JSON → 词法 JSON 回退 → 明文规则 → 再规范化/明文。
// 返回 malloc 的 NUL 结尾字符串（调用者 free），NULL 表示内存不足。
char *er6_redact_alloc(const er6_redactor_t *r, const char *text);
int er6_redact_text(const er6_redactor_t *r, const char *text, size_t len, char **out);

// 明文规则单独入口（主要给测试/诊断；正常走 er6_redact_alloc）。
char *er6_redact_plain_alloc(const er6_redactor_t *r, const char *text);
// _meaningful_text 等价：存在非空白、非 U+FFFD/U+200B/U+FEFF 码点。
int er6_privacy_text_meaningful(const char *s, size_t n);

#define ER6_STREAM_MAX_PENDING 16384u
#define ER6_STREAM_OVERSIZE_PLACEHOLDER "[REDACTED_OVERSIZE_BLOCK]"

typedef struct {
    er6_redactor_t *redactor;
    er6_buf_t buf;
    er6_buf_t pk_raw;
    bool has_pk;
    bool closed;
    bool drop_rest;
    size_t max_pending_raw_chars;
    uint32_t overflow_drops;
    uint64_t dropped_raw_chars;
} er6_stream_t;

int er6_stream_init(er6_stream_t *s, er6_redactor_t *r, size_t max_pending_raw_chars);
void er6_stream_free(er6_stream_t *s);
int er6_stream_feed(er6_stream_t *s, const char *text, size_t len, er6_buf_t *out);
int er6_stream_finish(er6_stream_t *s, er6_buf_t *out);
size_t er6_stream_pending_raw_chars(const er6_stream_t *s);

#ifdef __cplusplus
}
#endif
#endif
