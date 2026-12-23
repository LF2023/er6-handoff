// er6_log.c — Flash 运行日志 v1.2 可移植 C 核心：编解码、价值优先保留、流式会话。
#include "er6_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

const char *const ER6_LOG_STATUS_NAMES[6] = {
    "NONE", "NORMAL", "ERROR", "RUNNING", "POWER_LOSS", "CORRUPT"
};

uint32_t er6_log_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

static uint16_t er6_rd16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t er6_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void er6_wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }
static void er6_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void er6_pack_header(uint8_t out[ER6_LOG_HEADER_SIZE], uint32_t seq, int64_t start_ms) {
    memset(out, 0, ER6_LOG_HEADER_SIZE);
    memcpy(out, "ER6L", 4);
    out[4] = ER6_LOG_FORMAT_VERSION;
    out[5] = ER6_LOG_HEADER_SIZE;
    er6_wr16(out + 6, 0);
    er6_wr32(out + 8, seq);
    uint64_t u = (uint64_t)start_ms;
    for (int i = 0; i < 8; i++) out[12 + i] = (uint8_t)((u >> (8 * i)) & 0xFF);
    er6_wr32(out + 20, 0);
    er6_wr32(out + 24, er6_log_crc32(out, 24));
    // out[28..31] stays 0 (padding, not verified)
}

static void er6_pack_frame(uint8_t *out, uint16_t kind, const uint8_t *data, uint16_t len) {
    er6_wr16(out, len);
    er6_wr16(out + 2, kind);
    er6_wr32(out + 4, er6_log_crc32(data, len));
    if (len) memcpy(out + 8, data, len);
}

static void er6_pack_seal(uint8_t out[ER6_LOG_TRAILER_SIZE], uint8_t status, uint16_t flags,
                          uint32_t body_len, uint32_t frame_count, uint32_t data_bytes) {
    memset(out, 0, ER6_LOG_TRAILER_SIZE);
    memcpy(out, "SEAL", 4);
    out[4] = ER6_LOG_FORMAT_VERSION;
    out[5] = status;
    er6_wr16(out + 6, flags);
    er6_wr32(out + 8, body_len);
    er6_wr32(out + 12, frame_count);
    er6_wr32(out + 16, data_bytes);
    er6_wr32(out + 20, er6_log_crc32(out, 20));
}

// ---------------------------------------------------------------------------
// UTF-8 validation / replace-sanitize (for unsealed prefixes)
// ---------------------------------------------------------------------------
static int er6_u8_decode(const uint8_t *s, size_t n, size_t *c) {
    *c = 1;
    if (n == 0) return -1;
    uint8_t b0 = s[0];
    if (b0 < 0x80) return b0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (n < 2 || (s[1] & 0xC0) != 0x80) return -1;
        *c = 2; return ((b0 & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (n < 3 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return -1;
        if (b0 == 0xE0 && s[1] < 0xA0) return -1;
        if (b0 == 0xED && s[1] >= 0xA0) return -1;
        *c = 3; return ((b0 & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (n < 4 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) return -1;
        if (b0 == 0xF0 && s[1] < 0x90) return -1;
        if (b0 == 0xF4 && s[1] >= 0x90) return -1;
        *c = 4; return ((b0 & 0x07) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    return -1;
}
static int er6_u8_valid(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t c = 1;
        if (er6_u8_decode((const uint8_t *)s + i, n - i, &c) < 0) return 0;
        i += c;
    }
    return 1;
}
static char *er6_u8_sanitize_alloc(const char *s, size_t n) {
    er6_buf_t o; er6_buf_init(&o);
    size_t i = 0;
    while (i < n) {
        size_t c = 1;
        int cp = er6_u8_decode((const uint8_t *)s + i, n - i, &c);
        if (cp < 0) { if (er6_buf_append(&o, "\xEF\xBF\xBD", 3) != 0) { er6_buf_free(&o); return NULL; } i++; }
        else { if (er6_buf_append(&o, s + i, c) != 0) { er6_buf_free(&o); return NULL; } i += c; }
    }
    if (!o.data) { char *p = (char *)malloc(1); if (!p) return NULL; p[0] = '\0'; return p; }
    return er6_buf_detach(&o);
}

// ---------------------------------------------------------------------------
// Slot scan
// ---------------------------------------------------------------------------
static int er6_all_ff(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) if (p[i] != 0xFF) return 0;
    return 1;
}
static void er6_view_clear(er6_log_view_t *v, int slot) {
    memset(v, 0, sizeof(*v));
    v->slot = (uint8_t)slot; v->kind = ER6_LOG_KIND_EMPTY; v->state = ER6_LOG_ST_NONE;
}
static void er6_slot_scan_raw(const uint8_t *raw, int slot, bool has_active, uint32_t active_seq,
                              er6_log_view_t *v, er6_buf_t *body, er6_buf_t *sum) {
    er6_view_clear(v, slot);
    if (er6_all_ff(raw, ER6_LOG_SECTOR_SIZE)) return;
    int hdr_ok = memcmp(raw, "ER6L", 4) == 0 && raw[4] == ER6_LOG_FORMAT_VERSION && raw[5] == ER6_LOG_HEADER_SIZE
                 && er6_rd16(raw + 6) == 0 && er6_rd32(raw + 20) == 0 && er6_rd32(raw + 24) == er6_log_crc32(raw, 24);
    uint32_t seq = er6_rd32(raw + 8);
    if (!hdr_ok || seq == 0) { v->kind = ER6_LOG_KIND_INVALID; return; }
    v->kind = ER6_LOG_KIND_RECORD; v->seq = seq;
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) u |= (uint64_t)raw[12 + i] << (8 * i);
    v->start_ms = (int64_t)u;

    uint32_t pos = ER6_LOG_DATA_START;
    int tail_ok = 1;
    char tail_reason[64] = "";
    uint32_t frame_count = 0, data_bytes = 0, body_bytes = 0, summary_count = 0;
    int text_after_summary = 0;
    while (pos < ER6_LOG_DATA_END) {
        if (pos + ER6_LOG_FRAME_HEADER_SIZE > ER6_LOG_DATA_END) {
            if (!er6_all_ff(raw + pos, ER6_LOG_DATA_END - pos)) { tail_ok = 0; snprintf(tail_reason, sizeof(tail_reason), "partial frame header"); }
            break;
        }
        if (er6_all_ff(raw + pos, ER6_LOG_FRAME_HEADER_SIZE)) {
            if (!er6_all_ff(raw + pos, ER6_LOG_DATA_END - pos)) { tail_ok = 0; snprintf(tail_reason, sizeof(tail_reason), "non-erased bytes after frames"); }
            break;
        }
        uint16_t flen = er6_rd16(raw + pos);
        uint16_t fkind = er6_rd16(raw + pos + 2);
        uint32_t fcrc = er6_rd32(raw + pos + 4);
        if ((fkind != 1 && fkind != 2) || flen == 0 || flen > ER6_LOG_FRAME_MAX_DATA ||
            pos + ER6_LOG_FRAME_HEADER_SIZE + (uint32_t)flen > ER6_LOG_DATA_END) {
            tail_ok = 0; snprintf(tail_reason, sizeof(tail_reason), "invalid frame header"); break;
        }
        const uint8_t *d = raw + pos + ER6_LOG_FRAME_HEADER_SIZE;
        if (er6_log_crc32(d, flen) != fcrc) { tail_ok = 0; snprintf(tail_reason, sizeof(tail_reason), "frame CRC mismatch"); break; }
        if (fkind == 1) {
            body_bytes += flen;
            if (summary_count > 0) text_after_summary = 1;
            if (body) { if (er6_buf_append(body, d, flen) != 0) break; }
        } else {
            summary_count++;
            if (sum) { if (er6_buf_append(sum, d, flen) != 0) break; }
        }
        frame_count++; data_bytes += flen; pos += ER6_LOG_FRAME_HEADER_SIZE + flen;
    }
    v->frame_count = frame_count; v->data_bytes = data_bytes;

    int seal_ok = 0;
    uint8_t sst = 0; uint16_t sfl = 0; uint32_t sbl = 0, sfc = 0, sdb = 0;
    const uint8_t *tr = raw + ER6_LOG_DATA_END;
    if (memcmp(tr, "SEAL", 4) == 0 && tr[4] == ER6_LOG_FORMAT_VERSION && tr[5] >= 1 && tr[5] <= 2 &&
        (er6_rd16(tr + 6) & (uint16_t)~ER6_LOG_FLAG_TRUNCATED) == 0 && er6_rd32(tr + 20) == er6_log_crc32(tr, 20)) {
        seal_ok = 1;
        sst = tr[5]; sfl = er6_rd16(tr + 6); sbl = er6_rd32(tr + 8); sfc = er6_rd32(tr + 12); sdb = er6_rd32(tr + 16);
    }
    if (!seal_ok) {
        v->sealed = false;
        v->state = (has_active && active_seq == seq) ? ER6_LOG_ST_RUNNING : ER6_LOG_ST_POWER_LOSS;
        v->body_bytes = body_bytes;
        v->summary_bytes = sum ? (uint32_t)sum->len : 0;
        v->body_meaningful = er6_privacy_text_meaningful(body ? er6_buf_cstr(body) : "", body ? body->len : 0);
        v->summary_meaningful = er6_privacy_text_meaningful(sum ? er6_buf_cstr(sum) : "", sum ? sum->len : 0);
        v->valuable = (v->state == ER6_LOG_ST_RUNNING) ? true : (v->body_meaningful || v->summary_meaningful);
        if (!tail_ok) snprintf(v->detail, sizeof(v->detail), "unsealed: %s", tail_reason);
        else snprintf(v->detail, sizeof(v->detail), "unsealed");
        return;
    }
    v->sealed = true; v->flags = sfl; v->truncated = (sfl & ER6_LOG_FLAG_TRUNCATED) != 0; v->stored_status = sst;
    const char *bad = NULL;
    char badbuf[64] = "";
    if (!tail_ok) bad = tail_reason;
    else if (frame_count != sfc) { snprintf(badbuf, sizeof(badbuf), "frame count mismatch"); bad = badbuf; }
    else if (data_bytes != sdb) { snprintf(badbuf, sizeof(badbuf), "data bytes mismatch"); bad = badbuf; }
    else if (body_bytes != sbl) { snprintf(badbuf, sizeof(badbuf), "body length mismatch"); bad = badbuf; }
    else if (summary_count > 1) { bad = "more than one summary frame"; }
    else if (summary_count > 0 && text_after_summary) { bad = "text frame after summary"; }
    else if (!er6_u8_valid(body ? er6_buf_cstr(body) : "", body ? body->len : 0) ||
             !er6_u8_valid(sum ? er6_buf_cstr(sum) : "", sum ? sum->len : 0)) { bad = "payload is not valid UTF-8"; }
    if (bad) {
        v->state = ER6_LOG_ST_CORRUPT;
        v->body_bytes = 0; v->summary_bytes = 0; v->body_meaningful = false; v->summary_meaningful = false;
        v->valuable = true;
        snprintf(v->detail, sizeof(v->detail), "%s", bad);
        if (body) { body->len = 0; if (body->data) body->data[0] = '\0'; }
        if (sum) { sum->len = 0; if (sum->data) sum->data[0] = '\0'; }
        return;
    }
    v->state = (sst == ER6_LOG_STATUS_NORMAL) ? ER6_LOG_ST_NORMAL : ER6_LOG_ST_ERROR;
    v->body_bytes = body_bytes; v->summary_bytes = sum ? (uint32_t)sum->len : 0;
    v->body_meaningful = er6_privacy_text_meaningful(body ? er6_buf_cstr(body) : "", body ? body->len : 0);
    v->summary_meaningful = er6_privacy_text_meaningful(sum ? er6_buf_cstr(sum) : "", sum ? sum->len : 0);
    if (v->state == ER6_LOG_ST_NORMAL) v->valuable = v->body_meaningful || v->truncated || v->summary_meaningful;
    else v->valuable = v->body_meaningful || v->summary_meaningful || v->truncated;
}

static er6_log_err_t er6_slot_inspect_full(er6_log_store_t *st, int slot, er6_log_view_t *view,
                                           er6_buf_t *body, er6_buf_t *sum) {
    if (slot < 0 || slot >= (int)ER6_LOG_SLOT_COUNT) return ER6_LOG_ERR_INVALID;
    uint8_t *raw = (uint8_t *)malloc(ER6_LOG_SECTOR_SIZE);
    if (!raw) return ER6_LOG_ERR_NOMEM;
    if (st->flash.read == NULL || st->flash.read(st->flash.ctx, (uint32_t)slot * ER6_LOG_SECTOR_SIZE, raw, ER6_LOG_SECTOR_SIZE) != 0) {
        free(raw); return ER6_LOG_ERR_IO;
    }
    er6_slot_scan_raw(raw, slot, st->active, st->active_seq, view, body, sum);
    free(raw);
    return ER6_LOG_OK;
}

er6_log_err_t er6_log_inspect(er6_log_store_t *st, int slot, er6_log_view_t *view) {
    er6_buf_t b, s; er6_buf_init(&b); er6_buf_init(&s);
    er6_log_err_t e = er6_slot_inspect_full(st, slot, view, &b, &s);
    er6_buf_free(&b); er6_buf_free(&s);
    return e;
}

void er6_log_store_init(er6_log_store_t *st, const er6_log_flash_ops_t *ops) {
    memset(st, 0, sizeof(*st));
    if (ops) st->flash = *ops;
    er6_redactor_init(&st->redactor);
}
int er6_log_store_add_known_secret(er6_log_store_t *st, const char *secret) {
    return er6_redactor_add_known_secret(&st->redactor, secret);
}

typedef struct {
    er6_log_view_t views[ER6_LOG_SLOT_COUNT];
    er6_log_kind_t kinds[ER6_LOG_SLOT_COUNT];
    int rec_slots[ER6_LOG_SLOT_COUNT];
    int n_rec;
    int retained[ER6_LOG_SLOT_COUNT];
    int n_retained;
    int stale[ER6_LOG_SLOT_COUNT];
    int n_stale;
} er6_log_scan_t;

static int er6_scan_view_better(const er6_log_view_t *a, const er6_log_view_t *b) {
    if (a->valuable != b->valuable) return a->valuable ? 1 : 0;
    if (a->seq != b->seq) return a->seq > b->seq;
    return a->slot > b->slot;
}

static er6_log_err_t er6_store_scan(er6_log_store_t *st, er6_log_scan_t *sc) {
    memset(sc, 0, sizeof(*sc));
    for (int i = 0; i < (int)ER6_LOG_SLOT_COUNT; i++) {
        er6_buf_t b, s; er6_buf_init(&b); er6_buf_init(&s);
        er6_log_err_t e = er6_slot_inspect_full(st, i, &sc->views[i], &b, &s);
        er6_buf_free(&b); er6_buf_free(&s);
        if (e != ER6_LOG_OK) return e;
        sc->kinds[i] = sc->views[i].kind;
        if (sc->kinds[i] == ER6_LOG_KIND_RECORD) sc->rec_slots[sc->n_rec++] = i;
    }
    int hist[ER6_LOG_SLOT_COUNT]; int nh = 0;
    for (int k = 0; k < sc->n_rec; k++) {
        int slot = sc->rec_slots[k];
        if (sc->views[slot].state == ER6_LOG_ST_RUNNING) sc->retained[sc->n_retained++] = slot;
        else hist[nh++] = slot;
    }
    for (int i = 1; i < nh; i++) {
        int key = hist[i]; int j = i - 1;
        while (j >= 0 && er6_scan_view_better(&sc->views[key], &sc->views[hist[j]])) { hist[j + 1] = hist[j]; j--; }
        hist[j + 1] = key;
    }
    for (int i = 0; i < nh; i++) {
        if (i < (int)ER6_LOG_ACTIVE_LIMIT) sc->retained[sc->n_retained++] = hist[i];
        else sc->stale[sc->n_stale++] = hist[i];
    }
    return ER6_LOG_OK;
}

static int er6_scan_find_seq(const er6_log_scan_t *sc, uint32_t seq) {
    for (int k = 0; k < sc->n_retained; k++) {
        int slot = sc->retained[k];
        if (sc->views[slot].seq == seq) return slot;
    }
    return -1;
}

static er6_log_err_t er6_store_read_text(er6_log_store_t *st, const er6_log_view_t *v,
                                         char **body_out, char **summary_out) {
    if (body_out) *body_out = NULL;
    if (summary_out) *summary_out = NULL;
    if (v->kind != ER6_LOG_KIND_RECORD) return ER6_LOG_ERR_NOT_FOUND;
    if (v->state == ER6_LOG_ST_CORRUPT) {
        char msg[256];
        snprintf(msg, sizeof(msg), "记录损坏：%s", v->detail[0] ? v->detail : "完整性校验失败");
        char *b = (char *)malloc(1); if (!b) return ER6_LOG_ERR_NOMEM; b[0] = '\0';
        char *s = er6_redact_alloc(&st->redactor, msg);
        if (!s) { free(b); return ER6_LOG_ERR_NOMEM; }
        if (body_out) *body_out = b; else free(b);
        if (summary_out) *summary_out = s; else free(s);
        return ER6_LOG_OK;
    }
    er6_buf_t b, s; er6_buf_init(&b); er6_buf_init(&s);
    er6_log_view_t v2;
    er6_log_err_t e = er6_slot_inspect_full(st, v->slot, &v2, &b, &s);
    if (e != ER6_LOG_OK) { er6_buf_free(&b); er6_buf_free(&s); return e; }
    char *bdec = er6_u8_sanitize_alloc(er6_buf_cstr(&b), b.len);
    char *sdec = er6_u8_sanitize_alloc(er6_buf_cstr(&s), s.len);
    er6_buf_free(&b); er6_buf_free(&s);
    if (!bdec || !sdec) { free(bdec); free(sdec); return ER6_LOG_ERR_NOMEM; }
    char *bred = er6_redact_alloc(&st->redactor, bdec);
    char *sred = er6_redact_alloc(&st->redactor, sdec);
    free(bdec); free(sdec);
    if (!bred || !sred) { free(bred); free(sred); return ER6_LOG_ERR_NOMEM; }
    if (body_out) *body_out = bred; else free(bred);
    if (summary_out) *summary_out = sred; else free(sred);
    return ER6_LOG_OK;
}

er6_log_err_t er6_log_store_read_seq(er6_log_store_t *st, uint32_t seq, er6_log_view_t *view,
                                    char **body, char **summary) {
    er6_log_scan_t sc;
    er6_log_err_t e = er6_store_scan(st, &sc);
    if (e != ER6_LOG_OK) return e;
    int slot = er6_scan_find_seq(&sc, seq);
    if (slot < 0) return ER6_LOG_ERR_NOT_FOUND;
    if (view) *view = sc.views[slot];
    return er6_store_read_text(st, &sc.views[slot], body, summary);
}

er6_log_err_t er6_log_store_read_latest(er6_log_store_t *st, er6_log_view_t *view,
                                       char **body, char **summary) {
    er6_log_scan_t sc;
    er6_log_err_t e = er6_store_scan(st, &sc);
    if (e != ER6_LOG_OK) return e;
    int best = -1;
    for (int k = 0; k < sc.n_retained; k++) {
        int slot = sc.retained[k];
        if (best < 0 || sc.views[slot].seq > sc.views[best].seq) best = slot;
    }
    if (best < 0) return ER6_LOG_ERR_NOT_FOUND;
    if (view) *view = sc.views[best];
    return er6_store_read_text(st, &sc.views[best], body, summary);
}

// MARKER_SESSION
static er6_log_err_t er6_session_write_frame(er6_log_session_t *s, uint16_t kind, const uint8_t *data, uint16_t len) {
    if (s->io_failed) return ER6_LOG_ERR_IO;
    uint8_t frame[ER6_LOG_FRAME_HEADER_SIZE + ER6_LOG_FRAME_MAX_DATA];
    er6_pack_frame(frame, kind, data, len);
    uint32_t addr = (uint32_t)s->slot * ER6_LOG_SECTOR_SIZE + s->pos;
    if (s->store->flash.program == NULL || s->store->flash.program(s->store->flash.ctx, addr, frame, ER6_LOG_FRAME_HEADER_SIZE + (size_t)len) != 0) {
        s->io_failed = true; return ER6_LOG_ERR_IO;
    }
    s->pos += ER6_LOG_FRAME_HEADER_SIZE + len;
    s->frame_count += 1;
    s->data_bytes += len;
    if (kind == 1) s->text_bytes += len;
    return ER6_LOG_OK;
}

er6_log_err_t er6_log_session_flush(er6_log_session_t *s) {
    if (!s) return ER6_LOG_ERR_INVALID;
    if (s->sealed) return ER6_LOG_OK;
    if (s->io_failed) return ER6_LOG_ERR_IO;
    if (s->pending.len == 0) return ER6_LOG_OK;
    er6_buf_t data = s->pending;
    er6_buf_init(&s->pending);
    size_t off = 0;
    while (off < data.len) {
        uint32_t avail = (uint32_t)ER6_LOG_TEXT_LIMIT - s->pos;
        if (avail <= ER6_LOG_FRAME_HEADER_SIZE) { s->truncated = true; break; }
        size_t remain = data.len - off;
        size_t take = remain;
        if (take > ER6_LOG_FRAME_MAX_DATA) take = ER6_LOG_FRAME_MAX_DATA;
        if (take > (size_t)(avail - ER6_LOG_FRAME_HEADER_SIZE)) take = (size_t)(avail - ER6_LOG_FRAME_HEADER_SIZE);
        if (take < remain) {
            while (take > 0 && (((unsigned char)data.data[off + take]) & 0xC0) == 0x80) take--;
        }
        if (take == 0) { s->truncated = true; break; }
        er6_log_err_t e = er6_session_write_frame(s, 1, (const uint8_t *)data.data + off, (uint16_t)take);
        if (e != ER6_LOG_OK) { er6_buf_free(&data); return e; }
        off += take;
        if (s->truncated) break;
    }
    if (off < data.len) {
        s->truncated = true;
        s->dropped_text_bytes += (uint32_t)(data.len - off) + (uint32_t)s->pending.len;
        er6_buf_clear(&s->pending);
    }
    er6_buf_free(&data);
    return ER6_LOG_OK;
}

static er6_log_err_t er6_session_write_summary(er6_log_session_t *s, const char *summary) {
    if (!summary || summary[0] == '\0') return ER6_LOG_OK;
    size_t len = strlen(summary);
    if (len > ER6_LOG_FRAME_MAX_DATA) {
        size_t cut = ER6_LOG_FRAME_MAX_DATA;
        while (cut > 0 && (((unsigned char)summary[cut]) & 0xC0) == 0x80) cut--;
        len = cut;
    }
    if ((size_t)(ER6_LOG_DATA_END - s->pos) < ER6_LOG_FRAME_HEADER_SIZE + len) return ER6_LOG_ERR_INTERNAL;
    return er6_session_write_frame(s, 2, (const uint8_t *)summary, (uint16_t)len);
}

static er6_log_err_t er6_store_evict_stale(er6_log_store_t *st) {
    er6_log_scan_t sc;
    er6_log_err_t e = er6_store_scan(st, &sc);
    if (e != ER6_LOG_OK) return e;
    for (int k = 0; k < sc.n_stale; k++) {
        uint32_t slot = (uint32_t)sc.stale[k];
        if (st->flash.erase_sector == NULL || st->flash.erase_sector(st->flash.ctx, slot) != 0) return ER6_LOG_ERR_IO;
    }
    return ER6_LOG_OK;
}

static er6_log_err_t er6_session_seal(er6_log_session_t *s, uint8_t status) {
    uint8_t tr[ER6_LOG_TRAILER_SIZE];
    er6_pack_seal(tr, status, s->truncated ? ER6_LOG_FLAG_TRUNCATED : 0, s->text_bytes, s->frame_count, s->data_bytes);
    uint32_t addr = (uint32_t)s->slot * ER6_LOG_SECTOR_SIZE + ER6_LOG_TRAILER_OFFSET;
    if (s->store->flash.program == NULL || s->store->flash.program(s->store->flash.ctx, addr, tr, ER6_LOG_TRAILER_SIZE) != 0) {
        s->io_failed = true; return ER6_LOG_ERR_IO;
    }
    s->sealed = true;
    if (s->store->active && s->store->active_seq == s->seq) s->store->active = false;
    er6_log_err_t e = er6_store_evict_stale(s->store);
    if (e != ER6_LOG_OK) { s->io_failed = true; return e; }
    return ER6_LOG_OK;
}

static er6_log_err_t er6_session_emit_clean(er6_log_session_t *s, const char *clean, size_t len) {
    if (len == 0) return ER6_LOG_OK;
    s->attempted_text_bytes += (uint32_t)len;
    if (s->truncated) { s->dropped_text_bytes += (uint32_t)len; return ER6_LOG_OK; }
    if (er6_buf_append(&s->pending, clean, len) != 0) return ER6_LOG_ERR_NOMEM;
    if (s->pending.len >= (size_t)s->auto_flush_bytes) return er6_log_session_flush(s);
    return ER6_LOG_OK;
}

er6_log_err_t er6_log_session_append_n(er6_log_session_t *s, const char *text, size_t len) {
    if (!s) return ER6_LOG_ERR_INVALID;
    if (s->sealed) return ER6_LOG_ERR_SEALED;
    if (s->io_failed) return ER6_LOG_ERR_IO;
    if (len == 0) return ER6_LOG_OK;
    er6_buf_t clean; er6_buf_init(&clean);
    if (er6_stream_feed(&s->sanitizer, text, len, &clean) != 0) { er6_buf_free(&clean); return ER6_LOG_ERR_NOMEM; }
    er6_log_err_t e = er6_session_emit_clean(s, er6_buf_cstr(&clean), clean.len);
    er6_buf_free(&clean);
    return e;
}

er6_log_err_t er6_log_session_append(er6_log_session_t *s, const char *text) {
    return er6_log_session_append_n(s, text, text ? strlen(text) : 0);
}

er6_log_err_t er6_log_session_finish(er6_log_session_t *s) {
    if (!s) return ER6_LOG_ERR_INVALID;
    if (s->sealed) return ER6_LOG_ERR_SEALED;
    if (s->io_failed) return ER6_LOG_ERR_IO;
    er6_buf_t clean; er6_buf_init(&clean);
    if (er6_stream_finish(&s->sanitizer, &clean) != 0) { er6_buf_free(&clean); return ER6_LOG_ERR_NOMEM; }
    er6_log_err_t e = er6_session_emit_clean(s, er6_buf_cstr(&clean), clean.len);
    er6_buf_free(&clean);
    if (e != ER6_LOG_OK) return e;
    e = er6_log_session_flush(s);
    if (e != ER6_LOG_OK) return e;
    if (s->truncated) {
        e = er6_session_write_summary(s, ER6_LOG_TRUNCATION_SUMMARY);
        if (e != ER6_LOG_OK) return e;
    }
    return er6_session_seal(s, ER6_LOG_STATUS_NORMAL);
}

er6_log_err_t er6_log_session_fail(er6_log_session_t *s, const char *summary) {
    if (!s) return ER6_LOG_ERR_INVALID;
    if (s->sealed) return ER6_LOG_ERR_SEALED;
    if (s->io_failed) return ER6_LOG_ERR_IO;
    if (!summary) return ER6_LOG_ERR_INVALID;
    size_t n = strlen(summary), a = 0, b = n;
    while (a < b && (summary[a] == ' ' || summary[a] == '\t' || summary[a] == '\n' || summary[a] == '\r' || summary[a] == '\f' || summary[a] == '\v')) a++;
    while (b > a && (summary[b - 1] == ' ' || summary[b - 1] == '\t' || summary[b - 1] == '\n' || summary[b - 1] == '\r' || summary[b - 1] == '\f' || summary[b - 1] == '\v')) b--;
    if (a >= b) return ER6_LOG_ERR_INVALID;
    er6_buf_t clean; er6_buf_init(&clean);
    if (er6_stream_finish(&s->sanitizer, &clean) != 0) { er6_buf_free(&clean); return ER6_LOG_ERR_NOMEM; }
    er6_log_err_t e = er6_session_emit_clean(s, er6_buf_cstr(&clean), clean.len);
    er6_buf_free(&clean);
    if (e != ER6_LOG_OK) return e;
    e = er6_log_session_flush(s);
    if (e != ER6_LOG_OK) return e;
    char *red = NULL;
    if (er6_redact_text(&s->store->redactor, summary + a, b - a, &red) != 0 || red == NULL) { free(red); return ER6_LOG_ERR_NOMEM; }
    e = er6_session_write_summary(s, red);
    free(red);
    if (e != ER6_LOG_OK) return e;
    return er6_session_seal(s, ER6_LOG_STATUS_ERROR);
}

void er6_log_session_free(er6_log_session_t *s) {
    if (!s) return;
    er6_stream_free(&s->sanitizer);
    er6_buf_free(&s->pending);
    free(s);
}

er6_log_err_t er6_log_store_begin_run(er6_log_store_t *st, int64_t start_ms, er6_log_session_t **out) {
    if (!st || !out) return ER6_LOG_ERR_INVALID;
    *out = NULL;
    if (st->active) return ER6_LOG_ERR_BUSY;
    er6_log_scan_t sc;
    er6_log_err_t e = er6_store_scan(st, &sc);
    if (e != ER6_LOG_OK) return e;
    int victim = -1;
    for (int i = 0; i < (int)ER6_LOG_SLOT_COUNT; i++) if (sc.kinds[i] == ER6_LOG_KIND_EMPTY) { victim = i; break; }
    if (victim < 0) for (int i = 0; i < (int)ER6_LOG_SLOT_COUNT; i++) if (sc.kinds[i] == ER6_LOG_KIND_INVALID) { victim = i; break; }
    if (victim < 0) for (int k = 0; k < sc.n_stale; k++) { victim = sc.stale[k]; break; }
    if (victim < 0) return ER6_LOG_ERR_NO_SLOT;
    uint32_t maxseq = 0;
    for (int k = 0; k < sc.n_retained; k++) {
        uint32_t q = sc.views[sc.retained[k]].seq;
        if (q > maxseq) maxseq = q;
    }
    uint32_t seq = maxseq + 1;
    er6_log_session_t *s = (er6_log_session_t *)calloc(1, sizeof(*s));
    if (!s) return ER6_LOG_ERR_NOMEM;
    if (sc.kinds[victim] != ER6_LOG_KIND_EMPTY) {
        if (st->flash.erase_sector == NULL || st->flash.erase_sector(st->flash.ctx, (uint32_t)victim) != 0) { free(s); return ER6_LOG_ERR_IO; }
    }
    uint8_t hdr[ER6_LOG_HEADER_SIZE];
    er6_pack_header(hdr, seq, start_ms);
    if (st->flash.program == NULL || st->flash.program(st->flash.ctx, (uint32_t)victim * ER6_LOG_SECTOR_SIZE, hdr, ER6_LOG_HEADER_SIZE) != 0) { free(s); return ER6_LOG_ERR_IO; }
    s->store = st; s->slot = (uint8_t)victim; s->seq = seq; s->start_ms = start_ms; s->auto_flush_bytes = 512;
    er6_stream_init(&s->sanitizer, &st->redactor, ER6_STREAM_MAX_PENDING);
    er6_buf_init(&s->pending);
    s->pos = ER6_LOG_DATA_START;
    st->active = true; st->active_seq = seq;
    *out = s;
    return ER6_LOG_OK;
}

// MARKER_RENDER
static const char *er6_state_status_text(er6_log_state_t st) {
    switch (st) {
        case ER6_LOG_ST_NORMAL: return "NORMAL（正常结束）";
        case ER6_LOG_ST_ERROR: return "ERROR（异常结束）";
        case ER6_LOG_ST_RUNNING: return "RUNNING（正在运行，尚未封存）";
        case ER6_LOG_ST_POWER_LOSS: return "POWER_LOSS（意外断电/未封存）";
        case ER6_LOG_ST_CORRUPT: return "CORRUPT（记录损坏）";
        default: return "UNKNOWN";
    }
}
static const char *er6_display_summary(er6_log_state_t st, const char *summary) {
    if (summary && summary[0]) return summary;
    switch (st) {
        case ER6_LOG_ST_NORMAL: return "—";
        case ER6_LOG_ST_ERROR: return "（未提供错误摘要）";
        case ER6_LOG_ST_RUNNING: return "正在运行中（尚未封存；正文为已提交前缀）";
        case ER6_LOG_ST_POWER_LOSS: return "意外断电（未封存，只有已提交帧可恢复）";
        case ER6_LOG_ST_CORRUPT: return "记录损坏（完整性校验失败）";
        default: return "";
    }
}

static int er6_format_time(int64_t ms, char *out, size_t cap) {
    int64_t sec = ms / 1000;
    int64_t msec = ms % 1000;
    if (msec < 0) { msec += 1000; sec -= 1; }
    int64_t days = sec / 86400;
    int64_t sod = sec % 86400;
    if (sod < 0) { sod += 86400; days -= 1; }
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned dd = doy - (153 * mp + 2) / 5 + 1;
    unsigned mo = mp < 10 ? mp + 3 : mp - 9;
    y += (mo <= 2);
    if (y < 1 || y > 9999) return snprintf(out, cap, "invalid(%lld)", (long long)ms);
    return snprintf(out, cap, "%04lld-%02u-%02u %02d:%02d:%02d.%03d UTC", (long long)y, mo, dd,
                    (int)(sod / 3600), (int)((sod % 3600) / 60), (int)(sod % 60), (int)msec);
}

static er6_log_err_t er6_render_record_into(er6_buf_t *o, const er6_log_view_t *v, const char *body, const char *summary) {
    char tb[48]; er6_format_time(v->start_ms, tb, sizeof(tb));
    if (er6_buf_appendf(o, "===== 运行日志 #%u =====\n", v->seq) != 0) return ER6_LOG_ERR_NOMEM;
    if (er6_buf_appendf(o, "序号: %u\n", v->seq) != 0) return ER6_LOG_ERR_NOMEM;
    if (er6_buf_appendf(o, "开始时间: %s\n", tb) != 0) return ER6_LOG_ERR_NOMEM;
    if (er6_buf_appendf(o, "运行状态: %s\n", er6_state_status_text(v->state)) != 0) return ER6_LOG_ERR_NOMEM;
    if (er6_buf_appendf(o, "错误摘要: %s\n", er6_display_summary(v->state, summary)) != 0) return ER6_LOG_ERR_NOMEM;
    if (er6_buf_appendf(o, "截断: %s\n", v->truncated ? "是（单次日志超出容量，只保留前缀）" : "否") != 0) return ER6_LOG_ERR_NOMEM;
    if (er6_buf_appendf(o, "正文已存字节: %u\n", v->body_bytes) != 0) return ER6_LOG_ERR_NOMEM;
    if (er6_buf_appendf(o, "存储槽位: %u\n", (unsigned)v->slot) != 0) return ER6_LOG_ERR_NOMEM;
    if (v->state == ER6_LOG_ST_CORRUPT) {
        if (er6_buf_append_str(o, "----- 日志正文 -----\n（记录损坏，未输出不可信正文；其他记录不受影响）\n") != 0) return ER6_LOG_ERR_NOMEM;
    } else if (v->state == ER6_LOG_ST_RUNNING) {
        if (er6_buf_append_str(o, "----- 已提交的日志前缀（正在运行，尚未封存） -----\n") != 0) return ER6_LOG_ERR_NOMEM;
        if (er6_buf_appendf(o, "%s\n", (body && body[0]) ? body : "（尚无已提交正文）") != 0) return ER6_LOG_ERR_NOMEM;
    } else if (v->state == ER6_LOG_ST_POWER_LOSS) {
        if (er6_buf_append_str(o, "----- 已恢复的日志前缀（最多到最后已提交帧） -----\n") != 0) return ER6_LOG_ERR_NOMEM;
        if (er6_buf_appendf(o, "%s\n", (body && body[0]) ? body : "（无已提交正文）") != 0) return ER6_LOG_ERR_NOMEM;
    } else {
        if (er6_buf_append_str(o, "----- 日志正文 -----\n") != 0) return ER6_LOG_ERR_NOMEM;
        if (er6_buf_appendf(o, "%s\n", (body && body[0]) ? body : "（空）") != 0) return ER6_LOG_ERR_NOMEM;
    }
    if (er6_buf_appendf(o, "===== 日志 #%u 结束 =====\n", v->seq) != 0) return ER6_LOG_ERR_NOMEM;
    return ER6_LOG_OK;
}

static int er6_scan_sorted_seq_slots(const er6_log_scan_t *sc, int *slots) {
    int n = sc->n_retained;
    for (int i = 0; i < n; i++) slots[i] = sc->retained[i];
    for (int i = 1; i < n; i++) {
        int key = slots[i]; int j = i - 1;
        while (j >= 0 && sc->views[slots[j]].seq > sc->views[key].seq) { slots[j + 1] = slots[j]; j--; }
        slots[j + 1] = key;
    }
    return n;
}

static er6_log_err_t er6_emit_redacted(er6_log_store_t *st, er6_buf_t *out, er6_log_emit_fn emit, void *ctx) {
    char *red = er6_redact_alloc(&st->redactor, er6_buf_cstr(out));
    er6_buf_free(out);
    if (!red) return ER6_LOG_ERR_NOMEM;
    int er = emit ? emit(ctx, red, strlen(red)) : 0;
    free(red);
    return er == 0 ? ER6_LOG_OK : ER6_LOG_ERR_EMIT;
}

er6_log_err_t er6_log_store_list(er6_log_store_t *st, er6_log_emit_fn emit, void *ctx) {
    er6_log_scan_t sc;
    er6_log_err_t e = er6_store_scan(st, &sc);
    if (e != ER6_LOG_OK) return e;
    er6_buf_t out; er6_buf_init(&out);
    if (sc.n_retained == 0) {
        if (er6_buf_append_str(&out, "暂无历史日志。\n") != 0) { er6_buf_free(&out); return ER6_LOG_ERR_NOMEM; }
    } else {
        if (er6_buf_append_str(&out, "序号  开始时间(UTC)                 状态          正文B  错误摘要\n") != 0) { er6_buf_free(&out); return ER6_LOG_ERR_NOMEM; }
        int slots[ER6_LOG_SLOT_COUNT];
        int n = er6_scan_sorted_seq_slots(&sc, slots);
        for (int k = 0; k < n; k++) {
            er6_log_view_t v = sc.views[slots[k]];
            char *body = NULL, *sum = NULL;
            e = er6_store_read_text(st, &v, &body, &sum);
            if (e != ER6_LOG_OK) { free(body); free(sum); er6_buf_free(&out); return e; }
            if (sum) { for (char *q = sum; *q; q++) if (*q == '\n') *q = ' '; }
            char tb[48]; er6_format_time(v.start_ms, tb, sizeof(tb));
            int rr = er6_buf_appendf(&out, "%-5u%-30s%-12s%-7u%s%s\n", v.seq, tb, ER6_LOG_STATUS_NAMES[v.state], v.body_bytes,
                                       er6_display_summary(v.state, sum), v.truncated ? " [TRUNCATED]" : "");
            free(body); free(sum);
            if (rr != 0) { er6_buf_free(&out); return ER6_LOG_ERR_NOMEM; }
        }
    }
    return er6_emit_redacted(st, &out, emit, ctx);
}

er6_log_err_t er6_log_store_get(er6_log_store_t *st, uint32_t seq, er6_log_emit_fn emit, void *ctx) {
    er6_log_view_t v; char *body = NULL, *sum = NULL;
    er6_log_err_t e = er6_log_store_read_seq(st, seq, &v, &body, &sum);
    if (e != ER6_LOG_OK) return e;
    er6_buf_t out; er6_buf_init(&out);
    e = er6_render_record_into(&out, &v, body, sum);
    free(body); free(sum);
    if (e != ER6_LOG_OK) { er6_buf_free(&out); return e; }
    return er6_emit_redacted(st, &out, emit, ctx);
}

er6_log_err_t er6_log_store_latest(er6_log_store_t *st, er6_log_emit_fn emit, void *ctx) {
    er6_log_view_t v; char *body = NULL, *sum = NULL;
    er6_log_err_t e = er6_log_store_read_latest(st, &v, &body, &sum);
    if (e != ER6_LOG_OK) return e;
    er6_buf_t out; er6_buf_init(&out);
    e = er6_render_record_into(&out, &v, body, sum);
    free(body); free(sum);
    if (e != ER6_LOG_OK) { er6_buf_free(&out); return e; }
    return er6_emit_redacted(st, &out, emit, ctx);
}

er6_log_err_t er6_log_store_export(er6_log_store_t *st, er6_log_emit_fn emit, void *ctx) {
    er6_log_scan_t sc;
    er6_log_err_t e = er6_store_scan(st, &sc);
    if (e != ER6_LOG_OK) return e;
    er6_buf_t out; er6_buf_init(&out);
    if (sc.n_retained == 0) {
        if (er6_buf_append_str(&out, "暂无历史日志可供导出。\n") != 0) { er6_buf_free(&out); return ER6_LOG_ERR_NOMEM; }
    } else {
        int any_running = 0;
        for (int k = 0; k < sc.n_retained; k++) if (sc.views[sc.retained[k]].state == ER6_LOG_ST_RUNNING) any_running = 1;
        if (any_running) {
            if (er6_buf_appendf(&out, "ER6-FLASH-LOG 导出：共 %d 条（历史最多 5 条 + 正在运行记录；按序号升序）\n\n", sc.n_retained) != 0) { er6_buf_free(&out); return ER6_LOG_ERR_NOMEM; }
        } else {
            if (er6_buf_appendf(&out, "ER6-FLASH-LOG 导出：共 %d 条（历史最多 5 条，有价值记录优先保留，按序号升序）\n\n", sc.n_retained) != 0) { er6_buf_free(&out); return ER6_LOG_ERR_NOMEM; }
        }
        int slots[ER6_LOG_SLOT_COUNT];
        int n = er6_scan_sorted_seq_slots(&sc, slots);
        for (int k = 0; k < n; k++) {
            er6_log_view_t v = sc.views[slots[k]];
            char *body = NULL, *sum = NULL;
            e = er6_store_read_text(st, &v, &body, &sum);
            if (e != ER6_LOG_OK) { free(body); free(sum); er6_buf_free(&out); return e; }
            e = er6_render_record_into(&out, &v, body, sum);
            free(body); free(sum);
            if (e != ER6_LOG_OK) { er6_buf_free(&out); return e; }
            if (er6_buf_append_str(&out, "\n") != 0) { er6_buf_free(&out); return ER6_LOG_ERR_NOMEM; }
        }
        if (er6_buf_append_str(&out, "ER6-FLASH-LOG 导出结束\n") != 0) { er6_buf_free(&out); return ER6_LOG_ERR_NOMEM; }
    }
    return er6_emit_redacted(st, &out, emit, ctx);
}

er6_log_err_t er6_log_store_clear(er6_log_store_t *st, uint32_t *removed) {
    if (st->active) return ER6_LOG_ERR_BUSY;
    uint32_t rm = 0;
    uint8_t *raw = (uint8_t *)malloc(ER6_LOG_SECTOR_SIZE);
    if (!raw) return ER6_LOG_ERR_NOMEM;
    for (int i = 0; i < (int)ER6_LOG_SLOT_COUNT; i++) {
        if (st->flash.read == NULL || st->flash.read(st->flash.ctx, (uint32_t)i * ER6_LOG_SECTOR_SIZE, raw, ER6_LOG_SECTOR_SIZE) != 0) { free(raw); return ER6_LOG_ERR_IO; }
        er6_log_view_t v; er6_buf_t b, s; er6_buf_init(&b); er6_buf_init(&s);
        er6_slot_scan_raw(raw, i, false, 0, &v, &b, &s);
        er6_buf_free(&b); er6_buf_free(&s);
        if (v.kind == ER6_LOG_KIND_RECORD) rm++;
        if (!er6_all_ff(raw, ER6_LOG_SECTOR_SIZE)) {
            if (st->flash.erase_sector == NULL || st->flash.erase_sector(st->flash.ctx, (uint32_t)i) != 0) { free(raw); return ER6_LOG_ERR_IO; }
        }
    }
    free(raw);
    if (removed) *removed = rm;
    return ER6_LOG_OK;
}

