/*
 * author: Walter Linhares
 * created: 2026-09-22
 * modified: 2026-12-27
 */

#include "term/layout.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/piece_tree.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t GLYPH_CAP = 48;
constexpr uint64_t CHECKPOINT_INTERVAL = 4096;
constexpr uint64_t CHECKPOINT_LIMIT = 65536;
constexpr uint64_t INVALIDATE_MARGIN = 256;
constexpr uint64_t INVALIDATE_BYTES_PER_COL = 4;
constexpr uint8_t RAW_TOKEN_CELLS = 4;
constexpr uint64_t UNBOUNDED_COLS = UINT64_MAX / 2;
constexpr uint32_t GUTTER_MIN_DIGITS = 3;
constexpr uint8_t SPACE_GLYPH[1] = { ' ' };
constexpr uint64_t INDENT_SCAN_MAX = 256;

typedef enum : uint8_t {
    UNIT_GLYPH = 0,
    UNIT_TAB,
    UNIT_SYNTH,
    UNIT_TOKEN,
    UNIT_EOL,
    UNIT_VIRT,
} UnitKind;

typedef enum : uint8_t {
    SEEK_ROW = 0,
    SEEK_BYTE,
    SEEK_COL,
    SEEK_END,
} SeekKind;

typedef struct {
    uint64_t byte;
    uint32_t byte_len;
    UnitKind kind;
    LayoutVirtualStyle virt_style;
    uint8_t width;
    uint8_t attrs;
    bool lead;
    bool break_after;
    uint8_t glyph_len;
    uint8_t glyph[GLYPH_CAP];
} Unit;

typedef struct {
    PieceCursor cur;
    Utf8StreamDecoder dec;
    ByteSlice chunk;
    uint64_t pos;
    bool eof;
} TokenStream;

typedef struct {
    uint64_t start;
    uint32_t byte_len;
    TextToken first;
    uint8_t glyph_len;
    uint8_t glyph[GLYPH_CAP];
} Cluster;

typedef struct {
    TokenStream stream;
    GraphemeState gs;
    TextToken look;
    uint64_t look_start;
    bool has_look;
} ClusterReader;

typedef struct {
    ClusterReader reader;
    Unit cur;
    uint8_t exp_total;
    uint8_t exp_idx;
    uint64_t item_byte;
    uint64_t row;
    uint64_t col;
    uint64_t ord;
    uint64_t consumed_end;
    uint64_t virt_idx;
    uint64_t virt_off;
    bool finished;
} WalkState;

typedef struct {
    uint64_t tabstop;
    uint64_t wrap_cols;
    WidthMode width_mode;
    const LayoutVirtual* virt;
    const uint8_t* virt_text;
    uint64_t virt_count;
    bool wordwrap;
    bool cursor_before_virt;
} WalkCtx;

static void stream_init(TokenStream* s, const Buffer* buf, uint64_t byte) {
    piece_cursor_seek(&s->cur, buffer_pieces(buf), buffer_active_root(buf), byte);
    utf8_stream_init(&s->dec);
    s->chunk = slice_empty();
    s->pos = s->cur.pos;
    s->eof = false;
}

static bool stream_next(TokenStream* s, TextToken* tok, uint64_t* tok_start) {
    for (;;) {
        if (utf8_stream_next(&s->dec, &s->chunk, s->eof, tok)) {
            *tok_start = s->pos;
            s->pos += tok->byte_len;
            return true;
        }
        if (s->chunk.len == 0) {
            if (s->eof) {
                return false;
            }
            ByteSlice next = slice_empty();
            if (piece_cursor_next_chunk(&s->cur, &next)) {
                s->chunk = next;
            } else {
                s->eof = true;
            }
        }
    }
}

static void cluster_append(Cluster* c, TextToken tok) {
    uint8_t enc[4] = { 0 };
    uint8_t n = 1;
    if (tok.is_raw_byte) {
        enc[0] = tok.raw_byte;
    } else {
        n = utf8_encode(tok.codepoint, enc);
    }
    c->byte_len += tok.byte_len;
    uint32_t next_len = (uint32_t)c->glyph_len + n;
    if (next_len <= GLYPH_CAP) {
        core_memcpy(c->glyph + c->glyph_len, enc, n);
        c->glyph_len = u8_from_u32(next_len);
    }
}

static bool cluster_next(ClusterReader* r, Cluster* c) {
    if (!r->has_look) {
        if (!stream_next(&r->stream, &r->look, &r->look_start)) {
            return false;
        }
        (void)grapheme_step(&r->gs, r->look);
        r->has_look = true;
    }
    *c = (Cluster){ .start = r->look_start, .first = r->look };
    cluster_append(c, r->look);
    for (;;) {
        TextToken next = { 0 };
        uint64_t next_start = 0;
        if (!stream_next(&r->stream, &next, &next_start)) {
            r->has_look = false;
            return true;
        }
        r->look = next;
        r->look_start = next_start;
        if (grapheme_step(&r->gs, next)) {
            return true;
        }
        cluster_append(c, next);
    }
}

static void gen_expansion(WalkState* w) {
    w->exp_idx = u8_from_u32((uint32_t)w->exp_idx + 1U);
    w->cur = (Unit){
        .byte = w->item_byte,
        .kind = UNIT_SYNTH,
        .width = 1,
        .break_after = w->exp_idx == w->exp_total,
        .glyph_len = 1,
    };
    w->cur.glyph[0] = ' ';
}

static void set_eol(WalkState* w, uint64_t byte, uint32_t len) {
    w->cur = (Unit){ .byte = byte, .byte_len = len, .kind = UNIT_EOL, .lead = true };
}

static void gen_token(
    WalkState* w,
    const WalkCtx* ctx,
    const Cluster* cl,
    const uint8_t* chars,
    uint8_t count
) {
    assert(count >= 1 && count <= RAW_TOKEN_CELLS);
    w->cur = (Unit){
        .byte = cl->start,
        .byte_len = cl->byte_len,
        .kind = UNIT_TOKEN,
        .width = count,
        .attrs = CELL_ATTR_DIM,
        .lead = true,
        .glyph_len = count,
    };
    if ((uint64_t)count > ctx->wrap_cols) {
        w->cur.kind = UNIT_GLYPH;
        w->cur.width = 1;
        w->cur.attrs = 0;
        w->cur.glyph_len = 1;
        w->cur.glyph[0] = ' ';
        return;
    }
    core_memcpy(w->cur.glyph, chars, count);
}

static void gen_control(WalkState* w, const WalkCtx* ctx, const Cluster* cl, uint32_t cp) {
    uint8_t chars[4] = { '^', 0, 0, 0 };
    if (cp == 0x7FU) {
        chars[1] = '?';
        gen_token(w, ctx, cl, chars, 2);
    } else if (cp < 0x20U) {
        chars[1] = u8_from_u32(cp + 0x40U);
        gen_token(w, ctx, cl, chars, 2);
    } else {
        uint8_t hex[4] = { 0 };
        raw_byte_format_hex(u8_from_u32(cp), hex);
        chars[0] = '[';
        chars[1] = hex[1];
        chars[2] = hex[2];
        chars[3] = ']';
        gen_token(w, ctx, cl, chars, 4);
    }
}

static void gen_glyph(WalkState* w, const WalkCtx* ctx, const Cluster* cl) {
    uint32_t width = grapheme_width(slice_from_parts(cl->glyph, cl->glyph_len), ctx->width_mode);
    width = min_u32(width, 2U);
    w->cur = (Unit){
        .byte = cl->start,
        .byte_len = cl->byte_len,
        .kind = UNIT_GLYPH,
        .lead = true,
    };
    if ((uint64_t)width > ctx->wrap_cols) {
        w->cur.width = 1;
        w->cur.glyph_len = 1;
        w->cur.glyph[0] = ' ';
    } else {
        w->cur.width = u8_from_u32(width);
        w->cur.glyph_len = cl->glyph_len;
        core_memcpy(w->cur.glyph, cl->glyph, cl->glyph_len);
    }
    w->cur.break_after = w->cur.glyph_len == 1 && w->cur.glyph[0] == ' ';
}

static uint64_t next_cluster_start(const WalkState* w) {
    return w->reader.has_look ? w->reader.look_start : w->reader.stream.pos;
}

/*
 * emits the next virtual-text grapheme whose anchor has been reached.
 *
 * each emitted unit carries its item's style role while preserving existing wrapping and mapping.
 * returns false when the next item is beyond the current source position.
 */
static bool gen_virtual(WalkState* w, const WalkCtx* ctx) {
    while (w->virt_idx < ctx->virt_count) {
        const LayoutVirtual* item = &ctx->virt[w->virt_idx];
        if (item->byte > next_cluster_start(w)) {
            return false;
        }
        ByteSlice text = slice_from_parts(ctx->virt_text + item->text_off, item->text_len);
        if (w->virt_off >= text.len) {
            w->virt_idx += 1U;
            w->virt_off = 0;
            continue;
        }
        uint64_t next = grapheme_next_break(text, w->virt_off);
        ByteSlice cluster = slice_sub(text, w->virt_off, next);
        w->virt_off = next;
        uint32_t width = min_u32(grapheme_width(cluster, ctx->width_mode), 2U);
        w->cur = (Unit){
            .byte = item->byte,
            .kind = UNIT_VIRT,
            .virt_style = item->style,
            .width = u8_from_u32(width),
            .glyph_len = u8_from_u64(min_u64(cluster.len, GLYPH_CAP)),
        };
        if ((uint64_t)width > ctx->wrap_cols) {
            w->cur.width = 1;
            w->cur.glyph_len = 1;
            w->cur.glyph[0] = ' ';
        } else {
            core_memcpy(w->cur.glyph, cluster.ptr, w->cur.glyph_len);
        }
        w->cur.break_after = w->cur.glyph_len == 1 && w->cur.glyph[0] == ' ';
        return true;
    }
    return false;
}

static void gen_next(WalkState* w, const WalkCtx* ctx) {
    if (w->exp_idx < w->exp_total) {
        gen_expansion(w);
        return;
    }
    if (gen_virtual(w, ctx)) {
        return;
    }
    Cluster cl = { 0 };
    if (!cluster_next(&w->reader, &cl)) {
        set_eol(w, w->reader.stream.pos, 0);
        return;
    }
    if (cl.first.is_raw_byte) {
        uint8_t hex[4] = { 0 };
        raw_byte_format_hex(cl.first.raw_byte, hex);
        gen_token(w, ctx, &cl, hex, RAW_TOKEN_CELLS);
        return;
    }
    uint32_t cp = cl.first.codepoint;
    if (cp == '\n') {
        set_eol(w, cl.start, 1);
    } else if (cp == '\r' && cl.byte_len == 2U) {
        set_eol(w, cl.start, 2);
    } else if (cp == '\r') {
        const uint8_t chars[4] = { '^', 'M', 0, 0 };
        gen_token(w, ctx, &cl, chars, 2);
    } else if (cp == '\t') {
        w->cur = (Unit){
            .byte = cl.start,
            .byte_len = cl.byte_len,
            .kind = UNIT_TAB,
            .width = 1,
            .lead = true,
            .glyph_len = 1,
        };
        w->cur.glyph[0] = ' ';
    } else if (cp < 0x20U || (cp >= 0x7FU && cp <= 0x9FU)) {
        gen_control(w, ctx, &cl, cp);
    } else {
        gen_glyph(w, ctx, &cl);
    }
}

static uint64_t virt_first_at(const WalkCtx* ctx, uint64_t byte, bool after) {
    uint64_t lo = 0;
    uint64_t hi = ctx->virt_count;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        bool before = after ? ctx->virt[mid].byte <= byte : ctx->virt[mid].byte < byte;
        if (before) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool virt_at(const WalkCtx* ctx, uint64_t byte) {
    uint64_t idx = virt_first_at(ctx, byte, false);
    return idx < ctx->virt_count && ctx->virt[idx].byte == byte;
}

static void walk_init(
    WalkState* w,
    const WalkCtx* ctx,
    const Buffer* buf,
    uint64_t byte,
    uint64_t row,
    uint64_t col,
    bool resumed
) {
    *w = (WalkState){ .row = row, .col = col, .virt_idx = virt_first_at(ctx, byte, resumed) };
    stream_init(&w->reader.stream, buf, byte);
    grapheme_state_init(&w->reader.gs);
    w->consumed_end = w->reader.stream.pos;
    gen_next(w, ctx);
}

static bool place_current(WalkState* w, const WalkCtx* ctx) {
    const Unit* u = &w->cur;
    bool brk = u->break_after;
    if (u->kind == UNIT_TAB) {
        uint64_t n = ctx->tabstop - (w->col % ctx->tabstop);
        w->exp_total = u8_from_u64(n - 1U);
        w->exp_idx = 0;
        w->item_byte = u->byte;
        brk = n == 1U;
    }
    w->col += u->width;
    w->ord += 1U;
    w->consumed_end = max_u64(w->consumed_end, u->byte + u->byte_len);
    if (u->kind == UNIT_EOL) {
        w->finished = true;
        return false;
    }
    gen_next(w, ctx);
    return brk;
}

static bool row_advance(WalkState* w, const WalkCtx* ctx) {
    WalkState snap = { 0 };
    bool have_snap = false;
    for (;;) {
        const Unit* u = &w->cur;
        if (u->kind != UNIT_EOL && w->col + u->width > ctx->wrap_cols) {
            if (ctx->wordwrap && have_snap) {
                *w = snap;
            }
            w->row += 1U;
            w->col = 0;
            return false;
        }
        bool brk = place_current(w, ctx);
        if (w->finished) {
            return true;
        }
        if (ctx->wordwrap && brk) {
            snap = *w;
            have_snap = true;
        }
    }
}

static uint64_t cache_count(const LayoutCache* cache) {
    return cache->checkpoints.len / (uint64_t)sizeof(LayoutCheckpoint);
}

static LayoutCheckpoint* cache_items(const LayoutCache* cache) {
    return (LayoutCheckpoint*)cache->checkpoints.data;
}

static uint64_t cache_lower_bound(
    const LayoutCache* cache,
    uint64_t line_start,
    uint64_t byte_in_line
) {
    const LayoutCheckpoint* items = cache_items(cache);
    uint64_t lo = 0;
    uint64_t hi = cache_count(cache);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        bool before =
            items[mid].line_start < line_start
            || (items[mid].line_start == line_start && items[mid].byte_in_line < byte_in_line);
        if (before) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool checkpoint_at_or_before(const LayoutCheckpoint* e, SeekKind kind, uint64_t target) {
    switch (kind) {
    case SEEK_ROW:
        return e->visual_row <= target;
    case SEEK_BYTE:
        return e->byte_in_line <= target;
    case SEEK_COL:
        return e->visual_col <= target;
    case SEEK_END:
        return true;
    }
    return false;
}

static bool cache_find(
    const LayoutCache* cache,
    uint64_t line_start,
    SeekKind kind,
    uint64_t target,
    LayoutCheckpoint* out
) {
    const LayoutCheckpoint* items = cache_items(cache);
    uint64_t first = cache_lower_bound(cache, line_start, 0);
    uint64_t lo = first;
    uint64_t hi = cache_lower_bound(cache, line_start + 1U, 0);
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (checkpoint_at_or_before(&items[mid], kind, target)) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    if (lo == first) {
        return false;
    }
    *out = items[lo - 1U];
    return true;
}

static void cache_record(LayoutCache* cache, LayoutCheckpoint entry) {
    uint64_t n = cache_count(cache);
    if (n >= CHECKPOINT_LIMIT) {
        cache->checkpoints.len = 0;
        n = 0;
    }
    uint64_t at = cache_lower_bound(cache, entry.line_start, entry.byte_in_line);
    const LayoutCheckpoint* items = cache_items(cache);
    if (at < n && items[at].line_start == entry.line_start
        && items[at].byte_in_line == entry.byte_in_line) {
        return;
    }
    uint64_t entry_size = (uint64_t)sizeof(LayoutCheckpoint);
    if (heap_buf_resize(&cache->checkpoints, (n + 1U) * entry_size) != STATUS_OK) {
        return;
    }
    LayoutCheckpoint* grown = cache_items(cache);
    core_memmove(grown + at + 1U, grown + at, (n - at) * entry_size);
    grown[at] = entry;
}

static void cache_sync(const LayoutEnv* env) {
    LayoutCache* cache = env->cache;
    uint64_t cols = env->cfg.wrap ? env->text_cols : 0U;
    if (cache->key_valid && cache->key_cols == cols && cache->key_tabstop == env->cfg.tabstop
        && cache->key_virt_epoch == env->virt_epoch && cache->key_virt_count == env->virt_count
        && cache->key_width_mode == env->cfg.width_mode && cache->key_wrap == env->cfg.wrap
        && cache->key_wordwrap == env->cfg.wordwrap) {
        return;
    }
    cache->checkpoints.len = 0;
    cache->key_cols = cols;
    cache->key_virt_epoch = env->virt_epoch;
    cache->key_virt_count = env->virt_count;
    cache->key_tabstop = env->cfg.tabstop;
    cache->key_width_mode = env->cfg.width_mode;
    cache->key_wrap = env->cfg.wrap;
    cache->key_wordwrap = env->cfg.wordwrap;
    cache->key_valid = true;
}

static WalkCtx ctx_make(const LayoutEnv* env) {
    assert(env != nullptr);
    assert(env->cache != nullptr);
    assert(env->buf != nullptr);
    assert(env->text_cols >= 1U);
    cache_sync(env);
    return (WalkCtx){
        .tabstop = max_u32(env->cfg.tabstop, 1U),
        .wrap_cols = env->cfg.wrap ? (uint64_t)env->text_cols : UNBOUNDED_COLS,
        .width_mode = env->cfg.width_mode,
        .virt = env->virt,
        .virt_text = env->virt_text,
        .virt_count = env->virt_count,
        .wordwrap = env->cfg.wrap && env->cfg.wordwrap,
        .cursor_before_virt = env->virt_cursor_before,
    };
}

static void seek_rows(
    const LayoutEnv* env,
    const WalkCtx* ctx,
    uint64_t line_start,
    SeekKind kind,
    uint64_t target,
    WalkState* out_start,
    WalkState* out_next,
    bool* out_line_end
) {
    LayoutCheckpoint cp = { 0 };
    uint64_t rel_target = kind == SEEK_BYTE ? target - line_start : target;
    bool found = cache_find(env->cache, line_start, kind, rel_target, &cp);
    uint64_t base = found ? cp.byte_in_line : 0U;
    WalkState w = { 0 };
    walk_init(&w, ctx, env->buf, line_start + base, found ? cp.visual_row : 0U, 0U, found);
    uint64_t next_cp = base + CHECKPOINT_INTERVAL;
    for (;;) {
        WalkState next = w;
        bool line_end = row_advance(&next, ctx);
        bool done = line_end || (kind == SEEK_ROW && w.row >= target)
                    || (kind == SEEK_BYTE && target < next.consumed_end);
        if (done) {
            *out_start = w;
            *out_next = next;
            *out_line_end = line_end;
            return;
        }
        w = next;
        if (w.cur.lead && w.cur.byte - line_start >= next_cp && !virt_at(ctx, w.cur.byte)) {
            cache_record(
                env->cache, (LayoutCheckpoint){
                                .line_start = line_start,
                                .byte_in_line = w.cur.byte - line_start,
                                .visual_row = w.row,
                                .visual_col = 0,
                            }
            );
            next_cp = w.cur.byte - line_start + CHECKPOINT_INTERVAL;
        }
    }
}

static void nowrap_seek(
    const LayoutEnv* env,
    const WalkCtx* ctx,
    uint64_t line_start,
    SeekKind kind,
    uint64_t target,
    WalkState* out
) {
    assert(kind == SEEK_BYTE || kind == SEEK_COL);
    LayoutCheckpoint cp = { 0 };
    uint64_t rel_target = kind == SEEK_BYTE ? target - line_start : target;
    bool found = cache_find(env->cache, line_start, kind, rel_target, &cp);
    uint64_t base = found ? cp.byte_in_line : 0U;
    walk_init(out, ctx, env->buf, line_start + base, 0U, found ? cp.visual_col : 0U, found);
    uint64_t next_cp = base + CHECKPOINT_INTERVAL;
    for (;;) {
        const Unit* u = &out->cur;
        if (u->kind == UNIT_EOL) {
            return;
        }
        bool stop =
            kind == SEEK_BYTE ? u->byte + u->byte_len > target : out->col + u->width > target;
        stop = stop
               || (kind == SEEK_BYTE && ctx->cursor_before_virt && u->kind == UNIT_VIRT
                   && u->byte >= target);
        if (stop) {
            return;
        }
        (void)place_current(out, ctx);
        if (out->cur.lead && out->cur.byte - line_start >= next_cp
            && !virt_at(ctx, out->cur.byte)) {
            cache_record(
                env->cache, (LayoutCheckpoint){
                                .line_start = line_start,
                                .byte_in_line = out->cur.byte - line_start,
                                .visual_row = 0,
                                .visual_col = out->col,
                            }
            );
            next_cp = out->cur.byte - line_start + CHECKPOINT_INTERVAL;
        }
    }
}

LayoutConfig layout_config_default(void) {
    return (LayoutConfig){
        .tabstop = 4,
        .width_mode = WIDTH_MODE_UNICODE,
        .wrap = true,
        .wordwrap = true,
        .show_line_numbers = true,
        .relative_line_numbers = false,
    };
}

void layout_cache_init(LayoutCache* cache) {
    assert(cache != nullptr);
    *cache = (LayoutCache){ 0 };
    heap_buf_init(&cache->checkpoints);
}

void layout_cache_destroy(LayoutCache* cache) {
    assert(cache != nullptr);
    heap_buf_destroy(&cache->checkpoints);
    *cache = (LayoutCache){ 0 };
}

void layout_cache_invalidate_all(LayoutCache* cache) {
    assert(cache != nullptr);
    cache->checkpoints.len = 0;
    cache->key_valid = false;
}

typedef enum : uint8_t {
    LINE_DROP = 0,
    LINE_PREFIX,
    LINE_KEEP,
} LineFate;

typedef struct {
    const ChangeSet* changes;
    const Change* items;
    uint64_t count;
    uint64_t old_total;
    const Buffer* buf;
} RemapCtx;

static uint64_t first_ending_after(const Change* items, uint64_t count, uint64_t start) {
    uint64_t lo = 0;
    uint64_t hi = count;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2U;
        if (items[mid].pos + items[mid].deleted_len <= start) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool old_byte_is_lf(const RemapCtx* r, uint64_t old_pos) {
    uint8_t byte = 0;
    uint64_t at = change_map_pos(r->changes, old_pos, ASSOC_AFTER);
    return buffer_read(r->buf, at, 1, &byte) == STATUS_OK && byte == '\n';
}

static bool line_bytes_intact(const RemapCtx* r, uint64_t start, uint64_t first, uint64_t len) {
    uint64_t end = start + len;
    if (end > r->old_total) {
        return false;
    }
    bool has_lf = end < r->old_total;
    uint64_t extent_end = has_lf ? end + 1U : end;
    for (uint64_t i = first; i < r->count && r->items[i].pos < extent_end; i += 1U) {
        if (r->items[i].deleted_len > 0 || r->items[i].pos < end) {
            return false;
        }
    }
    return !has_lf || old_byte_is_lf(r, end);
}

static LineFate line_fate(
    const RemapCtx* r,
    uint64_t start,
    uint64_t* out_start,
    uint64_t* out_limit
) {
    uint64_t first = first_ending_after(r->items, r->count, start);
    uint64_t mapped = change_map_pos(r->changes, start, ASSOC_AFTER);
    *out_start = mapped;
    *out_limit = first < r->count ? r->items[first].pos : start;
    if (first == r->count) {
        const Change* last = &r->items[r->count - 1U];
        if (last->pos + last->deleted_len < start) {
            return LINE_KEEP;
        }
    }
    if (*out_limit < start) {
        return LINE_DROP;
    }
    uint64_t line_idx = 0;
    uint64_t line_begin = 0;
    uint64_t line_end = 0;
    if (mapped > buffer_total_bytes(r->buf)
        || buffer_byte_to_line(r->buf, mapped, &line_idx, &line_begin) != STATUS_OK
        || line_begin != mapped
        || buffer_line_range(r->buf, line_idx, &line_begin, &line_end) != STATUS_OK) {
        return LINE_DROP;
    }
    return line_bytes_intact(r, start, first, line_end - mapped) ? LINE_KEEP : LINE_PREFIX;
}

void layout_cache_on_changes(LayoutCache* cache, const Buffer* buf, const ChangeSet* changes) {
    assert(cache != nullptr);
    assert(buf != nullptr);
    assert(changes != nullptr);
    uint64_t count = change_set_count(changes);
    if (count == 0) {
        return;
    }
    RemapCtx remap = {
        .changes = changes,
        .items = change_set_items(changes),
        .count = count,
        .old_total = buffer_total_bytes(buf),
        .buf = buf,
    };
    for (uint64_t i = 0; i < count; i += 1U) {
        remap.old_total += remap.items[i].deleted_len;
        remap.old_total -= remap.items[i].inserted_len;
    }
    uint64_t margin = INVALIDATE_MARGIN + cache->key_cols * INVALIDATE_BYTES_PER_COL;
    LayoutCheckpoint* entries = cache_items(cache);
    uint64_t total = cache_count(cache);
    uint64_t kept = 0;
    uint64_t group = 0;
    while (group < total) {
        uint64_t line_start = entries[group].line_start;
        uint64_t group_end = group;
        while (group_end < total && entries[group_end].line_start == line_start) {
            group_end += 1U;
        }
        uint64_t mapped_start = 0;
        uint64_t limit = 0;
        LineFate fate = line_fate(&remap, line_start, &mapped_start, &limit);
        for (uint64_t i = group; i < group_end && fate != LINE_DROP; i += 1U) {
            LayoutCheckpoint entry = entries[i];
            bool before = entry.line_start + entry.byte_in_line + margin < limit;
            if (fate == LINE_KEEP || before) {
                entry.line_start = mapped_start;
                entries[kept] = entry;
                kept += 1U;
            }
        }
        group = group_end;
    }
    cache->checkpoints.len = kept * (uint64_t)sizeof(LayoutCheckpoint);
}

static uint32_t count_digits(uint64_t value) {
    uint32_t digits = 1;
    while (value >= 10U) {
        value /= 10U;
        digits += 1U;
    }
    return digits;
}

uint16_t layout_gutter_width(const Buffer* buf, const LayoutConfig* cfg, uint16_t rect_w) {
    assert(buf != nullptr);
    assert(cfg != nullptr);
    if (!cfg->show_line_numbers) {
        return 0;
    }
    uint32_t digits = max_u32(count_digits(buffer_line_count(buf)), GUTTER_MIN_DIGITS);
    uint32_t width = digits + 1U;
    if (width >= (uint32_t)rect_w) {
        return 0;
    }
    return u16_from_u32(width);
}

/*
 * creates a layout environment with neutral colors and view geometry.
 *
 * optional virtual-role colors default to the ordinary virtual foreground during rendering.
 * returns a ready environment that callers may configure for a view.
 */
LayoutEnv layout_env_make(
    LayoutCache* cache,
    const Buffer* buf,
    const LayoutConfig* cfg,
    ViewRect rect
) {
    assert(rect.w >= 1);
    uint16_t gutter = layout_gutter_width(buf, cfg, rect.w);
    return (LayoutEnv){
        .cache = cache,
        .buf = buf,
        .cfg = *cfg,
        .text_cols = (uint32_t)rect.w - gutter,
        .fg = color_default(),
        .bg = color_default(),
        .gutter_fg = color_default(),
        .gutter_bg = color_default(),
        .gutter_active_fg = color_default(),
        .gutter_active_attrs = 0,
        .cursorline_bg = color_default(),
        .guide_fg = color_default(),
        .virt_fg = color_default(),
        .virt_bg = color_default(),
        .virt_type_fg = color_default(),
        .virt_parameter_fg = color_default(),
    };
}

uint64_t layout_count_visual_rows(const LayoutEnv* env, uint64_t line_start) {
    WalkCtx ctx = ctx_make(env);
    if (!env->cfg.wrap) {
        return 1;
    }
    WalkState start = { 0 };
    WalkState next = { 0 };
    bool line_end = false;
    seek_rows(env, &ctx, line_start, SEEK_END, 0, &start, &next, &line_end);
    return start.row + 1U;
}

VisualPos layout_byte_to_visual(const LayoutEnv* env, uint64_t line_start, uint64_t byte) {
    assert(byte >= line_start);
    WalkCtx ctx = ctx_make(env);
    if (!env->cfg.wrap) {
        WalkState w = { 0 };
        nowrap_seek(env, &ctx, line_start, SEEK_BYTE, byte, &w);
        return (VisualPos){ .row = 0, .col = w.col, .width = w.cur.width };
    }
    WalkState start = { 0 };
    WalkState next = { 0 };
    bool line_end = false;
    seek_rows(env, &ctx, line_start, SEEK_BYTE, byte, &start, &next, &line_end);
    WalkState w = start;
    while (w.ord < next.ord) {
        if (w.cur.kind == UNIT_EOL || w.cur.byte + w.cur.byte_len > byte) {
            break;
        }
        if (ctx.cursor_before_virt && w.cur.kind == UNIT_VIRT && w.cur.byte >= byte) {
            break;
        }
        (void)place_current(&w, &ctx);
    }
    return (VisualPos){ .row = w.row, .col = w.col, .width = w.cur.width };
}

uint64_t layout_visual_to_byte(
    const LayoutEnv* env,
    uint64_t line_start,
    uint64_t row,
    uint64_t col
) {
    WalkCtx ctx = ctx_make(env);
    if (!env->cfg.wrap) {
        WalkState w = { 0 };
        nowrap_seek(env, &ctx, line_start, SEEK_COL, col, &w);
        return w.cur.byte;
    }
    WalkState start = { 0 };
    WalkState next = { 0 };
    bool line_end = false;
    seek_rows(env, &ctx, line_start, SEEK_ROW, row, &start, &next, &line_end);
    WalkState w = start;
    uint64_t last_byte = start.cur.byte;
    while (w.ord < next.ord) {
        const Unit* u = &w.cur;
        if (u->kind == UNIT_EOL) {
            return u->byte;
        }
        if (u->width > 0) {
            if (col >= w.col && col < w.col + u->width) {
                return u->byte;
            }
            last_byte = u->byte;
        }
        (void)place_current(&w, &ctx);
    }
    return last_byte;
}

static ExecStatus line_of_byte(
    const LayoutEnv* env,
    uint64_t byte,
    uint64_t* out_idx,
    uint64_t* out_start
) {
    uint64_t clamped = min_u64(byte, buffer_total_bytes(env->buf));
    return buffer_byte_to_line(env->buf, clamped, out_idx, out_start);
}

[[nodiscard]] ExecStatus layout_hit_test(
    const LayoutEnv* env,
    ViewRect rect,
    const ScrollAnchor* anchor,
    uint16_t cell_col,
    uint16_t cell_row,
    uint64_t* out_byte
) {
    assert(anchor != nullptr);
    assert(out_byte != nullptr);
    assert(cell_col >= rect.x && cell_col < (uint32_t)rect.x + rect.w);
    assert(cell_row >= rect.y && cell_row < (uint32_t)rect.y + rect.h);
    uint16_t gutter = layout_gutter_width(env->buf, &env->cfg, rect.w);
    uint64_t rel_col = (uint64_t)cell_col - rect.x;
    uint64_t col = rel_col > gutter ? rel_col - gutter : 0U;
    col += env->cfg.wrap ? 0U : anchor->horiz_col;
    uint64_t remaining = (uint64_t)cell_row - rect.y;
    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    ExecStatus st = line_of_byte(env, anchor->top_line_byte, &line_idx, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t line_count = buffer_line_count(env->buf);
    uint64_t row_in_line = env->cfg.wrap ? anchor->top_visual_row : 0U;
    for (;;) {
        uint64_t rows = env->cfg.wrap ? layout_count_visual_rows(env, line_start) : 1U;
        uint64_t left = rows > row_in_line ? rows - row_in_line : 1U;
        if (remaining < left) {
            *out_byte = layout_visual_to_byte(env, line_start, row_in_line + remaining, col);
            return STATUS_OK;
        }
        remaining -= left;
        row_in_line = 0;
        line_idx += 1U;
        if (line_idx >= line_count) {
            *out_byte = buffer_total_bytes(env->buf);
            return STATUS_OK;
        }
        st = buffer_line_start(env->buf, line_idx, &line_start);
        if (st != STATUS_OK) {
            return st;
        }
    }
}

static ExecStatus scroll_up_to_fit(
    const LayoutEnv* env,
    uint16_t view_rows,
    uint64_t cursor_line,
    uint64_t cursor_line_start,
    uint64_t cursor_row,
    ScrollAnchor* anchor
) {
    uint64_t remaining = (uint64_t)view_rows - 1U;
    if (cursor_row >= remaining) {
        anchor->top_line_byte = cursor_line_start;
        anchor->top_visual_row = cursor_row - remaining;
        return STATUS_OK;
    }
    remaining -= cursor_row;
    uint64_t line = cursor_line;
    while (remaining > 0 && line > 0) {
        line -= 1U;
        uint64_t start = 0;
        ExecStatus st = buffer_line_start(env->buf, line, &start);
        if (st != STATUS_OK) {
            return st;
        }
        uint64_t rows = layout_count_visual_rows(env, start);
        if (rows >= remaining) {
            anchor->top_line_byte = start;
            anchor->top_visual_row = rows - remaining;
            return STATUS_OK;
        }
        remaining -= rows;
    }
    anchor->top_line_byte = 0;
    anchor->top_visual_row = 0;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus layout_ensure_cursor_visible(
    const LayoutEnv* env,
    uint16_t view_rows,
    ScrollAnchor* anchor,
    uint64_t cursor_byte
) {
    assert(anchor != nullptr);
    assert(view_rows >= 1);
    uint64_t cursor_line = 0;
    uint64_t cursor_start = 0;
    ExecStatus st = line_of_byte(env, cursor_byte, &cursor_line, &cursor_start);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t clamped_cursor = min_u64(cursor_byte, buffer_total_bytes(env->buf));
    VisualPos cp = layout_byte_to_visual(env, cursor_start, clamped_cursor);

    if (env->cfg.wrap) {
        anchor->horiz_col = 0;
    } else {
        uint64_t cell_w = max_u64(cp.width, 1U);
        if (cp.col < anchor->horiz_col) {
            anchor->horiz_col = cp.col;
        } else if (cp.col + cell_w > anchor->horiz_col + env->text_cols) {
            anchor->horiz_col = cp.col + cell_w - env->text_cols;
        }
    }

    uint64_t anchor_line = 0;
    uint64_t anchor_start = 0;
    st = line_of_byte(env, anchor->top_line_byte, &anchor_line, &anchor_start);
    if (st != STATUS_OK) {
        return st;
    }
    anchor->top_line_byte = anchor_start;

    if (!env->cfg.wrap) {
        anchor->top_visual_row = 0;
        if (cursor_line < anchor_line) {
            anchor->top_line_byte = cursor_start;
            return STATUS_OK;
        }
        if (cursor_line - anchor_line < view_rows) {
            return STATUS_OK;
        }
        uint64_t top_line = cursor_line - ((uint64_t)view_rows - 1U);
        return buffer_line_start(env->buf, top_line, &anchor->top_line_byte);
    }

    uint64_t anchor_rows = layout_count_visual_rows(env, anchor_start);
    anchor->top_visual_row = min_u64(anchor->top_visual_row, anchor_rows - 1U);

    bool above = cursor_line < anchor_line
                 || (cursor_line == anchor_line && cp.row < anchor->top_visual_row);
    if (above) {
        anchor->top_line_byte = cursor_start;
        anchor->top_visual_row = cp.row;
        return STATUS_OK;
    }

    uint64_t dist = 0;
    if (cursor_line == anchor_line) {
        dist = cp.row - anchor->top_visual_row;
    } else {
        dist = anchor_rows - anchor->top_visual_row;
        for (uint64_t line = anchor_line + 1U; line < cursor_line && dist < view_rows; line += 1U) {
            uint64_t start = 0;
            st = buffer_line_start(env->buf, line, &start);
            if (st != STATUS_OK) {
                return st;
            }
            dist += layout_count_visual_rows(env, start);
        }
        dist += cp.row;
    }
    if (dist < view_rows) {
        return STATUS_OK;
    }
    return scroll_up_to_fit(env, view_rows, cursor_line, cursor_start, cp.row, anchor);
}

typedef struct {
    const LayoutSpan* spans;
    uint64_t count;
    uint64_t idx;
} SpanCursor;

static const LayoutSpan* span_lookup(SpanCursor* sc, uint64_t byte, bool is_eol) {
    while (sc->idx < sc->count) {
        const LayoutSpan* sp = &sc->spans[sc->idx];
        bool empty = sp->start == sp->end;
        if (sp->end < byte || (sp->end == byte && !empty)) {
            sc->idx += 1U;
            continue;
        }
        bool covers = sp->start <= byte && (byte < sp->end || (empty && is_eol));
        return covers ? sp : nullptr;
    }
    return nullptr;
}

static ExecStatus put_unit(
    CellGrid* grid,
    ViewRect rect,
    uint16_t gutter,
    uint16_t y,
    const Unit* u,
    uint64_t col,
    uint64_t horiz,
    uint32_t text_cols,
    CellColor base_fg,
    CellColor base_bg,
    const LayoutSpan* style
) {
    CellColor fg = style != nullptr && !color_is_default(style->fg) ? style->fg : base_fg;
    CellColor bg = style != nullptr && !color_is_default(style->bg) ? style->bg : base_bg;
    uint8_t extra = style != nullptr ? style->attrs : 0;
    if (u->kind == UNIT_EOL) {
        if (style == nullptr || col < horiz || col >= horiz + text_cols) {
            return STATUS_OK;
        }
        return cell_grid_put(
            grid, (CellPutSpec){
                      .row = u16_from_u64((uint64_t)rect.y + y),
                      .column = u16_from_u64((uint64_t)rect.x + gutter + (col - horiz)),
                      .cluster = slice_from_parts(SPACE_GLYPH, 1),
                      .width = 1,
                      .style = { .foreground = fg, .background = bg, .attrs = extra },
                  }
        );
    }
    if (u->width == 0) {
        return STATUS_OK;
    }
    if (col + u->width <= horiz || col >= horiz + text_cols) {
        return STATUS_OK;
    }
    if (u->kind == UNIT_TOKEN) {
        for (uint8_t i = 0; i < u->width; i += 1U) {
            uint64_t cell_col = col + i;
            if (cell_col < horiz || cell_col >= horiz + text_cols) {
                continue;
            }
            ExecStatus st = cell_grid_put(
                grid,
                (CellPutSpec){
                    .row = u16_from_u64((uint64_t)rect.y + y),
                    .column = u16_from_u64((uint64_t)rect.x + gutter + (cell_col - horiz)),
                    .cluster = slice_from_parts(&u->glyph[i], 1),
                    .width = 1,
                    .style = {
                        .foreground = fg,
                        .background = bg,
                        .attrs = u8_from_u32((uint32_t)u->attrs | extra),
                    },
                }
            );
            if (st != STATUS_OK) {
                return st;
            }
        }
        return STATUS_OK;
    }
    ByteSlice glyph = slice_from_parts(u->glyph, u->glyph_len);
    uint8_t width = u->width;
    uint8_t attrs = u->attrs;
    uint64_t rel = col >= horiz ? col - horiz : 0U;
    if (col < horiz || rel + width > text_cols) {
        glyph = slice_from_parts(SPACE_GLYPH, 1);
        width = 1;
        attrs = 0;
    }
    return cell_grid_put(
        grid,
        (CellPutSpec){
            .row = u16_from_u64((uint64_t)rect.y + y),
            .column = u16_from_u64((uint64_t)rect.x + gutter + rel),
            .cluster = glyph,
            .width = width,
            .style = {
                .foreground = fg,
                .background = bg,
                .attrs = u8_from_u32((uint32_t)attrs | extra),
            },
        }
    );
}

static ExecStatus put_line_number(
    CellGrid* grid,
    ViewRect rect,
    uint16_t gutter,
    uint16_t y,
    uint64_t number,
    CellColor fg,
    CellColor bg,
    uint8_t attrs
) {
    uint8_t digits[20] = { 0 };
    uint32_t count = 0;
    do {
        digits[count] = u8_from_u64('0' + number % 10U);
        count += 1U;
        number /= 10U;
    } while (number > 0);
    uint32_t field = (uint32_t)gutter - 1U;
    for (uint32_t i = 0; i < count && i < field; i += 1U) {
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = u16_from_u64((uint64_t)rect.y + y),
                      .column = u16_from_u32((uint32_t)rect.x + field - 1U - i),
                      .cluster = slice_from_parts(&digits[i], 1),
                      .width = 1,
                      .style = { .foreground = fg, .background = bg, .attrs = attrs },
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus fill_blank(CellGrid* grid, ViewRect rect, CellColor fg, CellColor bg) {
    if (rect.w == 0U || rect.h == 0U) {
        return STATUS_OK;
    }
    ByteSlice space = slice_from_parts(SPACE_GLYPH, 1);
    CellStyle style = { .foreground = fg, .background = bg, .attrs = 0U };
    for (uint16_t dy = 0; dy < rect.h; dy += 1U) {
        uint16_t r = u16_from_u32((uint32_t)rect.y + dy);
        for (uint16_t dx = 0; dx < rect.w; dx += 1U) {
            ExecStatus st = cell_grid_put(
                grid, (CellPutSpec){
                          .row = r,
                          .column = u16_from_u32((uint32_t)rect.x + dx),
                          .cluster = space,
                          .width = 1,
                          .style = style,
                      }
            );
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return STATUS_OK;
}

static ExecStatus fill_gutter_bg(
    CellGrid* grid,
    ViewRect rect,
    uint16_t gutter,
    CellColor fg,
    CellColor bg
) {
    if (gutter == 0U || color_is_default(bg)) {
        return STATUS_OK;
    }
    for (uint16_t dy = 0; dy < rect.h; dy += 1U) {
        uint16_t r = u16_from_u32((uint32_t)rect.y + dy);
        for (uint16_t dx = 0; dx < gutter; dx += 1U) {
            ExecStatus st = cell_grid_put(
                grid, (CellPutSpec){
                          .row = r,
                          .column = u16_from_u32((uint32_t)rect.x + dx),
                          .cluster = slice_from_parts(SPACE_GLYPH, 1),
                          .width = 1,
                          .style = { .foreground = fg, .background = bg, .attrs = 0U },
                      }
            );
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return STATUS_OK;
}

static ExecStatus fill_text_row(
    CellGrid* grid,
    ViewRect rect,
    uint16_t gutter,
    uint16_t y,
    uint32_t text_cols,
    CellColor fg,
    CellColor bg
) {
    for (uint32_t c = 0; c < text_cols; c += 1U) {
        ExecStatus st = cell_grid_put(
            grid, (CellPutSpec){
                      .row = u16_from_u64((uint64_t)rect.y + y),
                      .column = u16_from_u32((uint32_t)rect.x + gutter + c),
                      .cluster = slice_from_parts(SPACE_GLYPH, 1),
                      .width = 1,
                      .style = { .foreground = fg, .background = bg, .attrs = 0U },
                  }
        );
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static void place_cursor(
    RenderCursor* out,
    ViewRect rect,
    uint16_t gutter,
    uint16_t y,
    uint64_t col,
    uint64_t horiz,
    uint32_t text_cols
) {
    if (col < horiz) {
        return;
    }
    uint64_t rel = col - horiz;
    if (rel > text_cols) {
        return;
    }
    if (rel == text_cols) {
        rel -= 1U;
    }
    out->row = u16_from_u64((uint64_t)rect.y + y);
    out->col = u16_from_u64((uint64_t)rect.x + gutter + rel);
    out->visible = true;
}

static void begin_line(
    const LayoutEnv* env,
    const WalkCtx* ctx,
    uint64_t line_start,
    uint64_t horiz,
    WalkState* w
) {
    if (env->cfg.wrap) {
        walk_init(w, ctx, env->buf, line_start, 0, 0, false);
    } else {
        nowrap_seek(env, ctx, line_start, SEEK_COL, horiz, w);
    }
}

/* the columns of a line's leading blanks and whether anything but a line break follows them. */
static uint64_t leading_indent(const LayoutEnv* env, uint64_t line_start, bool* out_has_text) {
    uint8_t chunk[INDENT_SCAN_MAX];
    uint64_t total = buffer_total_bytes(env->buf);
    uint64_t want = min_u64(INDENT_SCAN_MAX, total - min_u64(line_start, total));
    *out_has_text = false;
    if (want == 0 || buffer_read(env->buf, line_start, want, chunk) != STATUS_OK) {
        return 0;
    }
    uint64_t tabstop = max_u32(env->cfg.tabstop, 1U);
    uint64_t col = 0;
    for (uint64_t i = 0; i < want; i += 1U) {
        if (chunk[i] == ' ') {
            col += 1U;
        } else if (chunk[i] == '\t') {
            col += tabstop - col % tabstop;
        } else {
            *out_has_text = chunk[i] != '\n' && chunk[i] != '\r';
            return col;
        }
    }
    *out_has_text = want == INDENT_SCAN_MAX;
    return col;
}

static bool is_blank_unit(const Unit* u) {
    if (u->kind == UNIT_TAB || u->kind == UNIT_SYNTH) {
        return true;
    }
    return u->kind == UNIT_GLYPH && u->glyph_len == 1 && u->glyph[0] == ' ';
}

static Unit guide_unit(const LayoutEnv* env) {
    ByteSlice glyph = slice_from_cstr(env->guide_ascii ? "|" : "\xE2\x94\x82");
    Unit u = { .kind = UNIT_GLYPH, .width = 1, .glyph_len = u8_from_u64(glyph.len) };
    core_memcpy(u.glyph, glyph.ptr, glyph.len);
    return u;
}

[[nodiscard]] ExecStatus layout_render_buffer_view(
    const LayoutEnv* env,
    CellGrid* grid,
    ViewRect rect,
    const ScrollAnchor* anchor,
    uint64_t cursor_byte,
    RenderCursor* out_cursor
) {
    return layout_render_buffer_view_styled(
        env, grid, rect, anchor, cursor_byte, nullptr, 0, out_cursor
    );
}

[[nodiscard]] ExecStatus layout_render_buffer_view_styled(
    const LayoutEnv* env,
    CellGrid* grid,
    ViewRect rect,
    const ScrollAnchor* anchor,
    uint64_t cursor_byte,
    const LayoutSpan* spans,
    uint64_t span_count,
    RenderCursor* out_cursor
) {
    return layout_render_buffer_view_marked(
        env, grid, rect, anchor, cursor_byte, spans, span_count, nullptr, 0, out_cursor
    );
}

static ExecStatus put_mark(
    CellGrid* grid,
    ViewRect rect,
    uint16_t gutter,
    uint16_t y,
    const LayoutMark* mark,
    CellColor bg
) {
    return cell_grid_put(
        grid, (CellPutSpec){
                  .row = u16_from_u64((uint64_t)rect.y + y),
                  .column = u16_from_u32((uint32_t)rect.x + (uint32_t)gutter - 1U),
                  .cluster = slice_from_parts(&mark->glyph, 1),
                  .width = 1,
                  .style = { .foreground = mark->fg, .background = bg, .attrs = 0U },
              }
    );
}

/* advances *cursor past marks before line_start and returns the winner inside the line. */
static const LayoutMark* mark_for_line(
    const LayoutEnv* env,
    const LayoutMark* marks,
    uint64_t count,
    uint64_t* cursor,
    uint64_t line_idx,
    uint64_t line_start
) {
    while (*cursor < count && marks[*cursor].byte < line_start) {
        *cursor += 1U;
    }
    uint64_t line_end = UINT64_MAX;
    if (line_idx + 1U < buffer_line_count(env->buf)
        && buffer_line_start(env->buf, line_idx + 1U, &line_end) != STATUS_OK) {
        return nullptr;
    }
    const LayoutMark* best = nullptr;
    for (uint64_t i = *cursor; i < count && marks[i].byte < line_end; i += 1U) {
        if (best == nullptr || marks[i].rank < best->rank) {
            best = &marks[i];
        }
    }
    return best;
}

/*
 * renders a buffer view with syntax spans, virtual text and ranked gutter marks.
 *
 * virtual units select their role-specific foreground without changing their layout geometry.
 * failure: returns the first grid or buffer access error.
 */
[[nodiscard]] ExecStatus layout_render_buffer_view_marked(
    const LayoutEnv* env,
    CellGrid* grid,
    ViewRect rect,
    const ScrollAnchor* anchor,
    uint64_t cursor_byte,
    const LayoutSpan* spans,
    uint64_t span_count,
    const LayoutMark* marks,
    uint64_t mark_count,
    RenderCursor* out_cursor
) {
    assert(grid != nullptr);
    assert(spans != nullptr || span_count == 0);
    assert(marks != nullptr || mark_count == 0);
    assert(anchor != nullptr);
    assert(out_cursor != nullptr);
    assert(rect.w >= 1 && rect.h >= 1);
    assert((uint32_t)rect.x + rect.w <= cell_grid_cols(grid));
    assert((uint32_t)rect.y + rect.h <= cell_grid_rows(grid));
    uint16_t gutter = layout_gutter_width(env->buf, &env->cfg, rect.w);
    assert(env->text_cols == (uint32_t)rect.w - gutter);

    *out_cursor = (RenderCursor){ 0 };
    ExecStatus st = fill_blank(grid, rect, env->fg, env->bg);
    if (st != STATUS_OK) {
        return st;
    }
    CellColor g_fg_base = color_is_default(env->gutter_fg) ? env->fg : env->gutter_fg;
    CellColor g_bg = color_is_default(env->gutter_bg) ? env->bg : env->gutter_bg;
    st = fill_gutter_bg(grid, rect, gutter, g_fg_base, env->gutter_bg);
    if (st != STATUS_OK) {
        return st;
    }
    WalkCtx ctx = ctx_make(env);
    uint64_t cursor_line = 0;
    uint64_t cursor_start = 0;
    st = line_of_byte(env, cursor_byte, &cursor_line, &cursor_start);
    if (st != STATUS_OK) {
        return st;
    }
    VisualPos cvp = layout_byte_to_visual(
        env, cursor_start, min_u64(cursor_byte, buffer_total_bytes(env->buf))
    );

    uint64_t line_idx = 0;
    uint64_t line_start = 0;
    st = line_of_byte(env, anchor->top_line_byte, &line_idx, &line_start);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t line_count = buffer_line_count(env->buf);
    uint64_t horiz = env->cfg.wrap ? 0U : anchor->horiz_col;

    SpanCursor sc = { .spans = spans, .count = span_count };
    uint64_t mark_cursor = 0;
    WalkState w = { 0 };
    if (env->cfg.wrap) {
        WalkState unused = { 0 };
        bool unused_end = false;
        seek_rows(
            env, &ctx, line_start, SEEK_ROW, anchor->top_visual_row, &w, &unused, &unused_end
        );
    } else {
        begin_line(env, &ctx, line_start, horiz, &w);
    }

    Unit guide = guide_unit(env);
    LayoutSpan guide_style = {
        .fg = env->guide_fg,
        .attrs = color_is_default(env->guide_fg) ? CELL_ATTR_DIM : 0U,
    };
    LayoutSpan virt_style = { .fg = env->virt_fg, .bg = env->virt_bg, .attrs = env->virt_attrs };
    LayoutSpan virt_type_style = {
        .fg = color_is_default(env->virt_type_fg) ? env->virt_fg : env->virt_type_fg,
        .bg = env->virt_bg,
        .attrs = env->virt_attrs,
    };
    LayoutSpan virt_parameter_style = {
        .fg = color_is_default(env->virt_parameter_fg) ? env->virt_fg : env->virt_parameter_fg,
        .bg = env->virt_bg,
        .attrs = env->virt_attrs,
    };
    uint64_t guide_cols = 0;

    for (uint16_t y = 0; y < rect.h; y += 1U) {
        bool at_line_top = !env->cfg.wrap || w.row == 0;
        uint64_t row_idx = w.row;
        WalkState next = w;
        bool line_end = true;
        if (env->cfg.wrap) {
            line_end = row_advance(&next, &ctx);
        }
        if (env->guide_width > 0) {
            bool has_text = false;
            guide_cols = at_line_top ? leading_indent(env, line_start, &has_text) : 0U;
            guide_cols = has_text ? guide_cols : 0U;
        }
        CellColor row_bg = env->bg;
        if (!color_is_default(env->cursorline_bg) && line_idx == cursor_line
            && (!env->cfg.wrap || cvp.row == row_idx)) {
            row_bg = env->cursorline_bg;
            st = fill_text_row(grid, rect, gutter, y, env->text_cols, env->fg, row_bg);
            if (st != STATUS_OK) {
                return st;
            }
        }
        if (gutter > 0 && at_line_top) {
            bool is_cursor = line_idx == cursor_line;
            uint64_t number = line_idx + 1U;
            if (env->cfg.relative_line_numbers && !is_cursor) {
                number = line_idx > cursor_line ? line_idx - cursor_line : cursor_line - line_idx;
            }
            uint8_t attrs = is_cursor ? env->gutter_active_attrs : CELL_ATTR_DIM;
            CellColor g_fg = is_cursor && !color_is_default(env->gutter_active_fg)
                                 ? env->gutter_active_fg
                                 : g_fg_base;
            st = put_line_number(grid, rect, gutter, y, number, g_fg, g_bg, attrs);
            if (st != STATUS_OK) {
                return st;
            }
            const LayoutMark* mark =
                mark_for_line(env, marks, mark_count, &mark_cursor, line_idx, line_start);
            if (mark != nullptr) {
                st = put_mark(grid, rect, gutter, y, mark, g_bg);
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
        while (env->cfg.wrap ? w.ord < next.ord
                             : (w.cur.kind != UNIT_EOL && w.col < horiz + env->text_cols)) {
            const Unit* unit = &w.cur;
            const LayoutSpan* style = nullptr;
            if (w.cur.kind == UNIT_VIRT) {
                switch (w.cur.virt_style) {
                case LAYOUT_VIRT_STYLE_DEFAULT:
                    style = &virt_style;
                    break;
                case LAYOUT_VIRT_STYLE_TYPE:
                    style = &virt_type_style;
                    break;
                case LAYOUT_VIRT_STYLE_PARAMETER:
                    style = &virt_parameter_style;
                    break;
                }
            } else {
                style = span_lookup(&sc, w.cur.byte, w.cur.kind == UNIT_EOL);
                bool plain_bg = style == nullptr || color_is_default(style->bg);
                if (w.col < guide_cols && w.col % env->guide_width == 0 && plain_bg
                    && is_blank_unit(&w.cur)) {
                    unit = &guide;
                    style = &guide_style;
                }
            }
            st = put_unit(
                grid, rect, gutter, y, unit, w.col, horiz, env->text_cols, env->fg, row_bg, style
            );
            if (st != STATUS_OK) {
                return st;
            }
            (void)place_current(&w, &ctx);
        }
        if (!env->cfg.wrap && w.cur.kind == UNIT_EOL) {
            const LayoutSpan* style = span_lookup(&sc, w.cur.byte, true);
            st = put_unit(
                grid, rect, gutter, y, &w.cur, w.col, horiz, env->text_cols, env->fg, row_bg, style
            );
            if (st != STATUS_OK) {
                return st;
            }
        }
        if (line_idx == cursor_line && (!env->cfg.wrap || cvp.row == row_idx)) {
            place_cursor(out_cursor, rect, gutter, y, cvp.col, horiz, env->text_cols);
        }
        if (!line_end) {
            w = next;
            continue;
        }
        line_idx += 1U;
        if (line_idx >= line_count) {
            break;
        }
        if (env->cfg.wrap) {
            line_start = w.consumed_end;
        } else if (w.cur.kind == UNIT_EOL) {
            line_start = w.cur.byte + w.cur.byte_len;
        } else {
            st = buffer_line_start(env->buf, line_idx, &line_start);
            if (st != STATUS_OK) {
                return st;
            }
        }
        begin_line(env, &ctx, line_start, horiz, &w);
    }
    return STATUS_OK;
}
