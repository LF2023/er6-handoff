// er6_log.h — Flash 运行日志 v1.2 的可移植 C 核心（不依赖 ESP-IDF）。
//
// 布局（与 esp32s3-flash-log v1.2 一致）：
//   24 KiB = 6 个 4096 B 独立扇区；一次运行独占一个扇区。
//   32 B Header（ER6L/版本/头长/flags/seq/start_ms/保留/CRC32 + 4B 填充）
//   8 B 帧头（len u16, kind u16, crc32 u32）+ data <= 256 B（kind 1 TEXT / 2 SUMMARY）
//   [4072..4095] 24 B Seal（SEAL/version/status/flags/body_len/frame_count/data_bytes/CRC32）
//   TEXT 区到 3808 为止，为 256 B SUMMARY 帧始终保留 264 B。
// 状态：NORMAL / ERROR（封存有效）、RUNNING（live active_seq）、POWER_LOSS（头有效未封存）、CORRUPT。
#ifndef ER6_LOG_H
#define ER6_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "er6_privacy.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ER6_LOG_SECTOR_SIZE 4096u
#define ER6_LOG_SLOT_COUNT 6u
#define ER6_LOG_ACTIVE_LIMIT 5u
#define ER6_LOG_FORMAT_VERSION 1u
#define ER6_LOG_HEADER_SIZE 32u
#define ER6_LOG_FRAME_HEADER_SIZE 8u
#define ER6_LOG_FRAME_MAX_DATA 256u
#define ER6_LOG_TRAILER_OFFSET (ER6_LOG_SECTOR_SIZE - 24u)
#define ER6_LOG_TRAILER_SIZE 24u
#define ER6_LOG_DATA_START ER6_LOG_HEADER_SIZE
#define ER6_LOG_DATA_END ER6_LOG_TRAILER_OFFSET
#define ER6_LOG_DATA_CAPACITY (ER6_LOG_DATA_END - ER6_LOG_DATA_START)
#define ER6_LOG_TEXT_LIMIT (ER6_LOG_DATA_END - 264u)
#define ER6_LOG_TEXT_AREA_BYTES (ER6_LOG_TEXT_LIMIT - ER6_LOG_DATA_START)
#define ER6_LOG_TOTAL_SIZE (ER6_LOG_SECTOR_SIZE * ER6_LOG_SLOT_COUNT)
#define ER6_LOG_STATUS_NORMAL 1u
#define ER6_LOG_STATUS_ERROR 2u
#define ER6_LOG_FLAG_TRUNCATED 0x0001u
#define ER6_LOG_BODY_BUFFER_MAX (ER6_LOG_TEXT_AREA_BYTES + 1u)
#define ER6_LOG_SUMMARY_BUFFER_MAX 257u
#define ER6_LOG_TRUNCATION_SUMMARY "LOG_TRUNCATED: 单次日志超过容量上限，已截断；其余历史不受影响"

typedef enum {
    ER6_LOG_OK = 0,
    ER6_LOG_ERR_INVALID = -1,
    ER6_LOG_ERR_NOMEM = -2,
    ER6_LOG_ERR_IO = -3,
    ER6_LOG_ERR_BUSY = -4,
    ER6_LOG_ERR_SEALED = -5,
    ER6_LOG_ERR_NO_SLOT = -6,
    ER6_LOG_ERR_NOT_FOUND = -7,
    ER6_LOG_ERR_INTERNAL = -8,
    ER6_LOG_ERR_EMIT = -9
} er6_log_err_t;

typedef enum {
    ER6_LOG_KIND_EMPTY = 0,
    ER6_LOG_KIND_RECORD = 1,
    ER6_LOG_KIND_INVALID = 2
} er6_log_kind_t;

typedef enum {
    ER6_LOG_ST_NONE = 0,
    ER6_LOG_ST_NORMAL = 1,
    ER6_LOG_ST_ERROR = 2,
    ER6_LOG_ST_RUNNING = 3,
    ER6_LOG_ST_POWER_LOSS = 4,
    ER6_LOG_ST_CORRUPT = 5
} er6_log_state_t;

// 硬件薄封装：所有地址是分区内相对地址（0..24575）。返回 0 成功，非 0 失败。
typedef struct {
    void *ctx;
    int (*read)(void *ctx, uint32_t addr, void *dst, size_t len);
    int (*program)(void *ctx, uint32_t addr, const void *src, size_t len);
    int (*erase_sector)(void *ctx, uint32_t slot);
} er6_log_flash_ops_t;

typedef struct {
    uint8_t slot;
    er6_log_kind_t kind;
    er6_log_state_t state;
    uint32_t seq;
    int64_t start_ms;
    bool sealed;
    bool truncated;
    uint16_t flags;
    uint8_t stored_status;
    uint32_t body_bytes;      // 已提交/已恢复 TEXT 字节数（原始，不因脱敏而变）
    uint32_t summary_bytes;
    uint32_t frame_count;
    uint32_t data_bytes;
    bool body_meaningful;
    bool summary_meaningful;
    bool valuable;
    char detail[96];          // CORRUPT 等诊断
} er6_log_view_t;

typedef struct {
    er6_log_flash_ops_t flash;
    er6_redactor_t redactor;
    bool active;
    uint32_t active_seq;
} er6_log_store_t;

typedef struct er6_log_session {
    er6_log_store_t *store;
    uint8_t slot;
    uint32_t seq;
    int64_t start_ms;
    int auto_flush_bytes;
    er6_stream_t sanitizer;
    er6_buf_t pending;         // sanitized bytes waiting for a frame boundary
    uint32_t pos;              // sector-relative append offset
    uint32_t text_bytes;
    uint32_t frame_count;
    uint32_t data_bytes;
    bool sealed;
    bool truncated;
    bool io_failed;
    uint32_t attempted_text_bytes;
    uint32_t dropped_text_bytes;
} er6_log_session_t;

typedef int (*er6_log_emit_fn)(void *ctx, const char *data, size_t len);

uint32_t er6_log_crc32(const void *data, size_t len);
extern const char *const ER6_LOG_STATUS_NAMES[6]; // indexed by er6_log_state_t

void er6_log_store_init(er6_log_store_t *st, const er6_log_flash_ops_t *ops);
int er6_log_store_add_known_secret(er6_log_store_t *st, const char *secret);

// Inspect one slot (read-only). Fills view; no text buffers.
er6_log_err_t er6_log_inspect(er6_log_store_t *st, int slot, er6_log_view_t *view);

// Start a run: allocate seq = max(retained seq)+1, erase a blank/invalid/stale slot if needed,
// program the 32-byte header. Returns malloc'ed session in *out (free with _free).
er6_log_err_t er6_log_store_begin_run(er6_log_store_t *st, int64_t start_ms, er6_log_session_t **out);
er6_log_err_t er6_log_session_append_n(er6_log_session_t *s, const char *text, size_t len);
er6_log_err_t er6_log_session_append(er6_log_session_t *s, const char *text);
er6_log_err_t er6_log_session_flush(er6_log_session_t *s);
er6_log_err_t er6_log_session_finish(er6_log_session_t *s);
er6_log_err_t er6_log_session_fail(er6_log_session_t *s, const char *summary);
void er6_log_session_free(er6_log_session_t *s);

// Read APIs: never program/erase. Body/summary returned are malloc'ed and boundary-redacted.
er6_log_err_t er6_log_store_read_seq(er6_log_store_t *st, uint32_t seq, er6_log_view_t *view,
                                    char **body, char **summary);
er6_log_err_t er6_log_store_read_latest(er6_log_store_t *st, er6_log_view_t *view,
                                       char **body, char **summary);
er6_log_err_t er6_log_store_list(er6_log_store_t *st, er6_log_emit_fn emit, void *ctx);
er6_log_err_t er6_log_store_get(er6_log_store_t *st, uint32_t seq, er6_log_emit_fn emit, void *ctx);
er6_log_err_t er6_log_store_latest(er6_log_store_t *st, er6_log_emit_fn emit, void *ctx);
er6_log_err_t er6_log_store_export(er6_log_store_t *st, er6_log_emit_fn emit, void *ctx);
er6_log_err_t er6_log_store_clear(er6_log_store_t *st, uint32_t *removed);

#ifdef __cplusplus
}
#endif
#endif
