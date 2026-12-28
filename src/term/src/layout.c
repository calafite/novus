/*
 * author: Walter Linhares
 * created: 2026-09-22
 * modified: 2026-12-28
 */

#include "layout_internal.h"
#include "layout_cache_internal.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/grid.h"
#include "term/layout.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"

#include <assert.h>

static constexpr u64 CHECKPOINT_INTERVAL = 4096U;
static constexpr u64 CHECKPOINT_LIMIT = 65536U;
static constexpr u64 INVALIDATE_MARGIN = 256U;
static constexpr u64 INVALIDATE_BYTES_PER_COL = 4U;
static constexpr u8 RAW_TOKEN_CELLS = 4U;
static constexpr u64 UNBOUNDED_COLS = UINT64_MAX / 2U;
static constexpr u32 GUTTER_MIN_DIGITS = 3U;

typedef struct {
    u64 start;
    u32 byte_len;
    TextToken first;
    u8 glyph_len;
    u8 glyph[LAYOUT_GLYPH_CAP];
} Cluster;

typedef enum : u8 {
    LINE_DROP = 0,
    LINE_PREFIX,
    LINE_KEEP,
} LineFate;

typedef struct {
    const ChangeSet* changes;
    const Change* items;
    u64 count;
    u64 old_total;
    TextSource source;
} RemapCtx;

typedef struct {
    u64 anchor_line;
    u64 anchor_rows;
    u64 cursor_line;
    const ScrollAnchor* anchor;
} WrappedDistance;

/**
 * initialize a UTF-8 token stream over source starting at byte_pos.
 *
 * @param stream non-null token stream to initialize
 * @param source valid text source backing the stream
 * @param byte_pos starting byte offset, clamped to source length
 */
static void token_stream_init(TokenStream* stream, TextSource source, u64 byte_pos) {
    u64 total = text_source_total_bytes(source);
    u64 clamped = min_u64(byte_pos, total);
    *stream = (TokenStream){
        .source = source,
        .total_bytes = total,
        .fetch_pos = clamped,
        .chunk = slice_empty(),
        .pos = clamped,
        .eof = false,
    };
    utf8_stream_init(&stream->decoder);
}

/**
 * refill stream's contiguous chunk from its TextSource or mark EOF.
 *
 * @param stream non-null token stream with an empty current chunk
 */
static void token_stream_refill(TokenStream* stream) {
    if (stream->fetch_pos >= stream->total_bytes) {
        stream->eof = true;
        return;
    }
    ByteOffset chunk_start = byte_offset(0);
    ByteSlice full =
        text_source_chunk_at(stream->source, byte_offset(stream->fetch_pos), &chunk_start);
    if (full.len == 0) {
        stream->eof = true;
        return;
    }
    assert(chunk_start.raw <= stream->fetch_pos);
    u64 skip = stream->fetch_pos - chunk_start.raw;
    assert(skip < full.len);
    stream->chunk = slice_drop(full, skip);
    stream->fetch_pos += stream->chunk.len;
}

/**
 * decode the next UTF-8 token or raw invalid byte from stream.
 *
 * @param stream non-null initialized token stream
 * @param out_token non-null output receiving the decoded token
 * @param out_start non-null output receiving the token's starting byte offset
 * @return true when a token was produced, or false at EOF
 */
[[nodiscard]] static bool token_stream_next(
    TokenStream* stream,
    TextToken* out_token,
    u64* out_start
) {
    for (;;) {
        if (utf8_stream_next(&stream->decoder, &stream->chunk, stream->eof, out_token)) {
            *out_start = stream->pos;
            stream->pos += out_token->byte_len;
            return true;
        }
        if (stream->chunk.len == 0) {
            if (stream->eof) {
                return false;
            }
            token_stream_refill(stream);
        }
    }
}

/**
 * append the UTF-8 encoding or raw byte of token onto cluster up to LAYOUT_GLYPH_CAP.
 *
 * @param cluster non-null grapheme cluster accumulator
 * @param token decoded text token to append
 */
static void cluster_append(Cluster* cluster, TextToken token) {
    u8 encoded[4] = { 0 };
    u8 count = 1U;
    if (token.is_raw_byte) {
        encoded[0] = token.raw_byte;
    } else {
        count = utf8_encode(token.codepoint, encoded);
    }
    cluster->byte_len += token.byte_len;
    u32 next_len = static_cast(u32, cluster->glyph_len) + count;
    if (next_len <= LAYOUT_GLYPH_CAP) {
        core_memcpy(cluster->glyph + cluster->glyph_len, encoded, count);
        cluster->glyph_len = narrow_u8(next_len);
    }
}

/**
 * read the next extended grapheme cluster from reader.
 *
 * @param reader non-null initialized cluster reader
 * @param out_cluster non-null output receiving the cluster
 * @return true when a cluster was read, or false at EOF
 */
[[nodiscard]] static bool cluster_next(ClusterReader* reader, Cluster* out_cluster) {
    if (!reader->has_look) {
        if (!token_stream_next(&reader->stream, &reader->look, &reader->look_start)) {
            return false;
        }
        static_cast(void, grapheme_step(&reader->gs, reader->look));
        reader->has_look = true;
    }
    *out_cluster = (Cluster){ .start = reader->look_start, .first = reader->look };
    cluster_append(out_cluster, reader->look);
    for (;;) {
        TextToken next_token = { 0 };
        u64 next_start = 0;
        if (!token_stream_next(&reader->stream, &next_token, &next_start)) {
            reader->has_look = false;
            return true;
        }
        reader->look = next_token;
        reader->look_start = next_start;
        if (grapheme_step(&reader->gs, next_token)) {
            return true;
        }
        cluster_append(out_cluster, next_token);
    }
}

/**
 * emit the next synthetic space cell belonging to a tab expansion.
 *
 * @param state non-null walk state with remaining tab expansion cells
 */
static void gen_expansion(WalkState* state) {
    state->exp_idx = narrow_u8(static_cast(u32, state->exp_idx) + 1U);
    state->cur = (Unit){
        .byte = state->item_byte,
        .kind = UNIT_SYNTH,
        .width = 1U,
        .break_after = state->exp_idx == state->exp_total,
        .glyph_len = 1U,
    };
    state->cur.glyph[0] = ' ';
}

/**
 * set the current unit to a logical line terminator or EOF marker.
 *
 * @param state non-null walk state
 * @param byte_pos starting byte offset of the terminator
 * @param length byte length of the terminator (0 for EOF, 1 for LF, 2 for CRLF)
 */
static void set_eol(WalkState* state, u64 byte_pos, u32 length) {
    state->cur = (Unit){ .byte = byte_pos, .byte_len = length, .kind = UNIT_EOL, .lead = true };
}

/**
 * emit a dim multi-cell token unit or fall back to a space if wider than wrap_cols.
 *
 * @param state non-null walk state
 * @param context non-null walking context
 * @param cluster non-null source grapheme cluster
 * @param chars token ASCII characters
 * @param count number of cells in chars (1..RAW_TOKEN_CELLS)
 */
static void gen_token(
    WalkState* state,
    const WalkCtx* context,
    const Cluster* cluster,
    const u8* chars,
    u8 count
) {
    assert(count >= 1U && count <= RAW_TOKEN_CELLS);
    state->cur = (Unit){
        .byte = cluster->start,
        .byte_len = cluster->byte_len,
        .kind = UNIT_TOKEN,
        .width = count,
        .attrs = CELL_ATTR_DIM,
        .lead = true,
        .glyph_len = count,
    };
    if (static_cast(u64, count) > context->wrap_cols) {
        state->cur.kind = UNIT_GLYPH;
        state->cur.width = 1U;
        state->cur.attrs = 0U;
        state->cur.glyph_len = 1U;
        state->cur.glyph[0] = ' ';
        return;
    }
    core_memcpy(state->cur.glyph, chars, count);
}

/**
 * emit a visible representation of an ASCII or C1 control codepoint.
 *
 * @param state non-null walk state
 * @param context non-null walking context
 * @param cluster non-null source grapheme cluster
 * @param codepoint control codepoint value
 */
static void gen_control(
    WalkState* state,
    const WalkCtx* context,
    const Cluster* cluster,
    u32 codepoint
) {
    u8 chars[4] = { '^', 0, 0, 0 };
    if (codepoint == 0x7FU) {
        chars[1] = '?';
        gen_token(state, context, cluster, chars, 2U);
    } else if (codepoint < 0x20U) {
        chars[1] = narrow_u8(codepoint + 0x40U);
        gen_token(state, context, cluster, chars, 2U);
    } else {
        u8 hex[4] = { 0 };
        raw_byte_format_hex(narrow_u8(codepoint), hex);
        chars[0] = '[';
        chars[1] = hex[1];
        chars[2] = hex[2];
        chars[3] = ']';
        gen_token(state, context, cluster, chars, 4U);
    }
}

/**
 * emit a display glyph unit for a printable grapheme cluster.
 *
 * @param state non-null walk state
 * @param context non-null walking context
 * @param cluster non-null source grapheme cluster
 */
static void gen_glyph(WalkState* state, const WalkCtx* context, const Cluster* cluster) {
    u32 width =
        grapheme_width(slice_from_parts(cluster->glyph, cluster->glyph_len), context->width_mode);
    width = min_u32(width, 2U);
    state->cur = (Unit){
        .byte = cluster->start,
        .byte_len = cluster->byte_len,
        .kind = UNIT_GLYPH,
        .lead = true,
    };
    if (static_cast(u64, width) > context->wrap_cols) {
        state->cur.width = 1U;
        state->cur.glyph_len = 1U;
        state->cur.glyph[0] = ' ';
    } else {
        state->cur.width = narrow_u8(width);
        state->cur.glyph_len = cluster->glyph_len;
        core_memcpy(state->cur.glyph, cluster->glyph, cluster->glyph_len);
    }
    state->cur.break_after = state->cur.glyph_len == 1U && state->cur.glyph[0] == ' ';
}

/**
 * return the byte offset of the next unread source cluster or stream position.
 *
 * @param state non-null walk state
 * @return next source byte offset
 */
[[nodiscard]] static u64 next_cluster_start(const WalkState* state) {
    if (state->reader.has_look) {
        return state->reader.look_start;
    }
    return state->reader.stream.pos;
}

/**
 * emit the next virtual-text grapheme whose anchor byte has been reached.
 *
 * @param state non-null walk state
 * @param context non-null walking context
 * @return true when a virtual unit was emitted, or false otherwise
 */
[[nodiscard]] static bool gen_virtual(WalkState* state, const WalkCtx* context) {
    while (state->virt_idx < context->virt_count) {
        const LayoutVirtual* item = &context->virt[state->virt_idx];
        if (item->byte > next_cluster_start(state)) {
            return false;
        }
        ByteSlice text = slice_from_parts(context->virt_text + item->text_off, item->text_len);
        if (state->virt_off >= text.len) {
            state->virt_idx += 1U;
            state->virt_off = 0U;
            continue;
        }
        u64 next_off = grapheme_next_break(text, state->virt_off);
        ByteSlice cluster = slice_sub(text, state->virt_off, next_off);
        state->virt_off = next_off;
        u32 width = min_u32(grapheme_width(cluster, context->width_mode), 2U);
        state->cur = (Unit){
            .byte = item->byte,
            .kind = UNIT_VIRT,
            .virt_style = item->style,
            .width = narrow_u8(width),
            .glyph_len = narrow_u8(min_u64(cluster.len, LAYOUT_GLYPH_CAP)),
        };
        if (static_cast(u64, width) > context->wrap_cols) {
            state->cur.width = 1U;
            state->cur.glyph_len = 1U;
            state->cur.glyph[0] = ' ';
        } else {
            core_memcpy(state->cur.glyph, cluster.ptr, state->cur.glyph_len);
        }
        state->cur.break_after = state->cur.glyph_len == 1U && state->cur.glyph[0] == ' ';
        return true;
    }
    return false;
}

/**
 * populate state->cur with the next layout unit from expansion, virtual text, or source.
 *
 * @param state non-null walk state
 * @param context non-null walking context
 */
static void gen_next(WalkState* state, const WalkCtx* context) {
    if (state->exp_idx < state->exp_total) {
        gen_expansion(state);
        return;
    }
    if (gen_virtual(state, context)) {
        return;
    }
    Cluster cluster = { 0 };
    if (!cluster_next(&state->reader, &cluster)) {
        set_eol(state, state->reader.stream.pos, 0U);
        return;
    }
    if (cluster.first.is_raw_byte) {
        u8 hex[4] = { 0 };
        raw_byte_format_hex(cluster.first.raw_byte, hex);
        gen_token(state, context, &cluster, hex, RAW_TOKEN_CELLS);
        return;
    }
    u32 codepoint = cluster.first.codepoint;
    bool is_c1 = codepoint >= 0x7FU && codepoint <= 0x9FU;
    bool is_ctrl = codepoint < 0x20U || is_c1;
    if (codepoint == '\n') {
        set_eol(state, cluster.start, 1U);
    } else if (codepoint == '\r' && cluster.byte_len == 2U) {
        set_eol(state, cluster.start, 2U);
    } else if (codepoint == '\r') {
        const u8 chars[4] = { '^', 'M', 0, 0 };
        gen_token(state, context, &cluster, chars, 2U);
    } else if (codepoint == '\t') {
        state->cur = (Unit){
            .byte = cluster.start,
            .byte_len = cluster.byte_len,
            .kind = UNIT_TAB,
            .width = 1U,
            .lead = true,
            .glyph_len = 1U,
        };
        state->cur.glyph[0] = ' ';
    } else if (is_ctrl) {
        gen_control(state, context, &cluster, codepoint);
    } else {
        gen_glyph(state, context, &cluster);
    }
}

/**
 * binary-search the first virtual item at or after byte_pos.
 *
 * @param context non-null walking context
 * @param byte_pos target byte offset
 * @param after true to skip items strictly equal to byte_pos
 * @return index in 0..context->virt_count
 */
[[nodiscard]] static u64 virt_first_at(const WalkCtx* context, u64 byte_pos, bool after) {
    u64 low = 0;
    u64 high = context->virt_count;
    while (low < high) {
        u64 mid = low + (high - low) / 2U;
        bool before = context->virt[mid].byte < byte_pos;
        if (after) {
            before = context->virt[mid].byte <= byte_pos;
        }
        if (before) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    return low;
}

/**
 * test whether any virtual text item is anchored exactly at byte_pos.
 *
 * @param context non-null walking context
 * @param byte_pos target byte offset
 * @return true when a virtual item starts at byte_pos
 */
[[nodiscard]] static bool virt_at(const WalkCtx* context, u64 byte_pos) {
    u64 index = virt_first_at(context, byte_pos, false);
    return index < context->virt_count && context->virt[index].byte == byte_pos;
}

/**
 * initialize a walk state at an origin within source.
 *
 * @param state non-null walk state to initialize
 * @param context non-null walking context
 * @param source valid text source for the buffer
 * @param origin starting byte, visual coordinates, and checkpoint resume flag
 */
void layout_walk_init(
    WalkState* state,
    const WalkCtx* context,
    TextSource source,
    WalkOrigin origin
) {
    *state = (WalkState){
        .row = origin.visual_row,
        .col = origin.visual_col,
        .virt_idx = virt_first_at(context, origin.byte_pos, origin.resumed),
    };
    token_stream_init(&state->reader.stream, source, origin.byte_pos);
    grapheme_state_init(&state->reader.gs);
    state->consumed_end = state->reader.stream.pos;
    gen_next(state, context);
}

/**
 * advance state past its current unit and report whether a soft break is allowed after it.
 *
 * @param state non-null walk state
 * @param context non-null walking context
 * @return true when a word-wrap break opportunity follows the consumed unit
 */
[[nodiscard]] bool layout_walk_place_current(WalkState* state, const WalkCtx* context) {
    const Unit* unit = &state->cur;
    bool can_break = unit->break_after;
    if (unit->kind == UNIT_TAB) {
        u64 width = context->tabstop - (state->col % context->tabstop);
        state->exp_total = narrow_u8(width - 1U);
        state->exp_idx = 0U;
        state->item_byte = unit->byte;
        can_break = width == 1U;
    }
    state->col += unit->width;
    state->ord += 1U;
    state->consumed_end = max_u64(state->consumed_end, unit->byte + unit->byte_len);
    if (unit->kind == UNIT_EOL) {
        state->finished = true;
        return false;
    }
    gen_next(state, context);
    return can_break;
}

/**
 * advance state across one visual row and report whether the logical line ended.
 *
 * @param state non-null walk state positioned at the start of a visual row
 * @param context non-null walking context
 * @return true when the logical line ended within this row
 */
[[nodiscard]] bool layout_walk_row_advance(WalkState* state, const WalkCtx* context) {
    WalkState snap = { 0 };
    bool have_snap = false;
    for (;;) {
        const Unit* unit = &state->cur;
        if (unit->kind != UNIT_EOL && state->col + unit->width > context->wrap_cols) {
            if (context->wordwrap && have_snap) {
                *state = snap;
            }
            state->row += 1U;
            state->col = 0U;
            return false;
        }
        bool can_break = layout_walk_place_current(state, context);
        if (state->finished) {
            return true;
        }
        if (context->wordwrap && can_break) {
            snap = *state;
            have_snap = true;
        }
    }
}

/**
 * return the number of checkpoints currently stored in cache.
 *
 * @param cache non-null layout cache handle
 * @return stored checkpoint count
 */
[[nodiscard]] static u64 cache_checkpoint_count(const LayoutCache* cache) {
    assert(cache != nullptr);
    return byte_buffer_length(cache->checkpoints) / static_cast(u64, sizeof(LayoutCheckpoint));
}

/**
 * return read-only access to the checkpoint array stored in cache.
 *
 * @param cache non-null layout cache handle
 * @return pointer to checkpoint entries, or null when empty
 */
[[nodiscard]] static const LayoutCheckpoint* cache_items(const LayoutCache* cache) {
    assert(cache != nullptr);
    if (byte_buffer_length(cache->checkpoints) == 0) {
        return nullptr;
    }
    return reinterpret_cast(const LayoutCheckpoint*, byte_buffer_data(cache->checkpoints));
}

/**
 * return mutable access to the checkpoint array stored in cache.
 *
 * @param cache non-null layout cache handle
 * @return mutable pointer to checkpoint entries
 */
[[nodiscard]] static LayoutCheckpoint* cache_mutable_items(LayoutCache* cache) {
    return reinterpret_cast(LayoutCheckpoint*, byte_buffer_mutable_data(cache->checkpoints));
}

/**
 * binary-search the first checkpoint index at or after (line_start, byte_in_line).
 *
 * @param cache non-null layout cache handle
 * @param line_start logical line starting byte offset
 * @param byte_in_line offset inside the logical line
 * @return lower-bound index in 0..count
 */
[[nodiscard]] static u64 cache_lower_bound(
    const LayoutCache* cache,
    u64 line_start,
    u64 byte_in_line
) {
    const LayoutCheckpoint* items = cache_items(cache);
    u64 low = 0;
    u64 high = cache_checkpoint_count(cache);
    while (low < high) {
        u64 mid = low + (high - low) / 2U;
        bool before =
            items[mid].line_start < line_start
            || (items[mid].line_start == line_start && items[mid].byte_in_line < byte_in_line);
        if (before) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    return low;
}

/**
 * test whether checkpoint lies at or before target according to kind.
 *
 * @param entry non-null checkpoint entry
 * @param kind seek axis
 * @param target seek target on that axis
 * @return true when entry does not exceed target
 */
[[nodiscard]] static bool checkpoint_at_or_before(
    const LayoutCheckpoint* entry,
    SeekKind kind,
    u64 target
) {
    switch (kind) {
    case SEEK_ROW:
        return entry->visual_row <= target;
    case SEEK_BYTE:
        return entry->byte_in_line <= target;
    case SEEK_COL:
        return entry->visual_col <= target;
    case SEEK_END:
        return true;
    }
    return false;
}

/**
 * find the latest checkpoint for query.line_start that does not pass query.target.
 *
 * @param cache non-null layout cache handle
 * @param query seek query with relative target for SEEK_BYTE
 * @param out_checkpoint non-null output receiving the matching checkpoint
 * @return true when a checkpoint was found
 */
[[nodiscard]] static bool cache_find(
    const LayoutCache* cache,
    SeekQuery query,
    LayoutCheckpoint* out_checkpoint
) {
    const LayoutCheckpoint* items = cache_items(cache);
    u64 first = cache_lower_bound(cache, query.line_start, 0U);
    u64 low = first;
    u64 high = cache_lower_bound(cache, query.line_start + 1U, 0U);
    while (low < high) {
        u64 mid = low + (high - low) / 2U;
        if (checkpoint_at_or_before(&items[mid], query.kind, query.target)) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    if (low == first) {
        return false;
    }
    *out_checkpoint = items[low - 1U];
    return true;
}

/**
 * insert entry in sorted order into cache, clearing first if CHECKPOINT_LIMIT is reached.
 *
 * @param cache non-null layout cache handle
 * @param entry checkpoint entry to store
 */
static void cache_record(LayoutCache* cache, LayoutCheckpoint entry) {
    u64 count = cache_checkpoint_count(cache);
    if (count >= CHECKPOINT_LIMIT) {
        byte_buffer_clear(cache->checkpoints);
        count = 0;
    }
    u64 insert_at = cache_lower_bound(cache, entry.line_start, entry.byte_in_line);
    const LayoutCheckpoint* items = cache_items(cache);
    if (insert_at < count) {
        const bool same_line = items[insert_at].line_start == entry.line_start;
        if (same_line && items[insert_at].byte_in_line == entry.byte_in_line) {
            return;
        }
    }
    u64 entry_size = static_cast(u64, sizeof(LayoutCheckpoint));
    if (byte_buffer_resize(cache->checkpoints, (count + 1U) * entry_size) != STATUS_OK) {
        return;
    }
    LayoutCheckpoint* grown = cache_mutable_items(cache);
    core_memmove(grown + insert_at + 1U, grown + insert_at, (count - insert_at) * entry_size);
    grown[insert_at] = entry;
}

/**
 * report whether cached checkpoint keys match the active layout environment.
 *
 * @param cache non-null layout cache handle
 * @param env non-null layout environment
 * @param cols effective wrap column count, or zero when unwrapped
 * @return true when all layout key parameters match
 */
[[nodiscard]] static bool cache_key_matches(
    const LayoutCache* cache,
    const LayoutEnv* env,
    u64 cols
) {
    if (!cache->key_valid || cache->key_cols != cols) {
        return false;
    }
    if (cache->key_tabstop != env->cfg.tabstop || cache->key_width_mode != env->cfg.width_mode) {
        return false;
    }
    if (cache->key_virt_epoch != env->virt.epoch || cache->key_virt_count != env->virt.count) {
        return false;
    }
    return cache->key_wrap == env->cfg.wrap && cache->key_wordwrap == env->cfg.wordwrap;
}

/**
 * invalidate cached checkpoints if env layout parameters differ from the stored key.
 *
 * @param env non-null layout environment with non-null cache
 */
static void cache_sync(const LayoutEnv* env) {
    LayoutCache* cache = env->cache;
    u64 cols = 0U;
    if (env->cfg.wrap) {
        cols = static_cast(u64, env->text_cols);
    }
    if (cache_key_matches(cache, env, cols)) {
        return;
    }
    byte_buffer_clear(cache->checkpoints);
    cache->key_cols = cols;
    cache->key_virt_epoch = env->virt.epoch;
    cache->key_virt_count = env->virt.count;
    cache->key_tabstop = env->cfg.tabstop;
    cache->key_width_mode = env->cfg.width_mode;
    cache->key_wrap = env->cfg.wrap;
    cache->key_wordwrap = env->cfg.wordwrap;
    cache->key_valid = true;
}

/**
 * synchronize the cache key with env and build a walking context.
 *
 * @param env non-null layout environment with valid cache, buffer, and text_cols
 * @return initialized walking context
 */
[[nodiscard]] WalkCtx layout_walk_ctx_make(const LayoutEnv* env) {
    assert(env != nullptr);
    assert(env->cache != nullptr);
    assert(env->buf != nullptr);
    assert(env->text_cols >= 1U);
    cache_sync(env);
    u64 wrap_cols = UNBOUNDED_COLS;
    if (env->cfg.wrap) {
        wrap_cols = static_cast(u64, env->text_cols);
    }
    return (WalkCtx){
        .tabstop = max_u32(env->cfg.tabstop, 1U),
        .wrap_cols = wrap_cols,
        .width_mode = env->cfg.width_mode,
        .virt = env->virt.items,
        .virt_text = env->virt.text,
        .virt_count = env->virt.count,
        .wordwrap = env->cfg.wrap && env->cfg.wordwrap,
        .cursor_before_virt = env->virt.cursor_before,
    };
}

/**
 * seek in wrapped mode from cached checkpoints to the visual row satisfying query.
 *
 * @param env non-null layout environment
 * @param context non-null walking context
 * @param query seek parameters specifying line start, seek kind, and target
 * @param out_range non-null output receiving row start, row end, and line-end flag
 */
void layout_seek_rows(
    const LayoutEnv* env,
    const WalkCtx* context,
    SeekQuery query,
    SeekRange* out_range
) {
    SeekQuery rel_query = query;
    if (query.kind == SEEK_BYTE) {
        rel_query.target = query.target - query.line_start;
    }
    LayoutCheckpoint checkpoint = { 0 };
    bool found = cache_find(env->cache, rel_query, &checkpoint);
    u64 base = 0U;
    u64 start_row = 0U;
    if (found) {
        base = checkpoint.byte_in_line;
        start_row = checkpoint.visual_row;
    }
    WalkState state = { 0 };
    TextSource source = buffer_text_source(env->buf);
    WalkOrigin origin = {
        .byte_pos = query.line_start + base,
        .visual_row = start_row,
        .resumed = found,
    };
    layout_walk_init(&state, context, source, origin);
    u64 next_cp = base + CHECKPOINT_INTERVAL;
    for (;;) {
        WalkState next_state = state;
        bool line_end = layout_walk_row_advance(&next_state, context);
        bool row_done = query.kind == SEEK_ROW && state.row >= query.target;
        bool byte_done = query.kind == SEEK_BYTE && query.target < next_state.consumed_end;
        bool done = line_end || row_done;
        if (byte_done) {
            done = true;
        }
        if (done) {
            *out_range = (SeekRange){ .start = state, .next = next_state, .line_end = line_end };
            return;
        }
        state = next_state;
        if (state.cur.lead && state.cur.byte - query.line_start >= next_cp) {
            if (!virt_at(context, state.cur.byte)) {
                cache_record(
                    env->cache, (LayoutCheckpoint){
                                    .line_start = query.line_start,
                                    .byte_in_line = state.cur.byte - query.line_start,
                                    .visual_row = state.row,
                                    .visual_col = 0U,
                                }
                );
                next_cp = state.cur.byte - query.line_start + CHECKPOINT_INTERVAL;
            }
        }
    }
}

/**
 * seek in unwrapped mode from cached checkpoints to the byte or column satisfying query.
 *
 * @param env non-null layout environment
 * @param context non-null walking context
 * @param query seek parameters specifying line start, seek kind, and target
 * @param out_state non-null output receiving the positioned walk state
 */
void layout_nowrap_seek(
    const LayoutEnv* env,
    const WalkCtx* context,
    SeekQuery query,
    WalkState* out_state
) {
    assert(query.kind == SEEK_BYTE || query.kind == SEEK_COL);
    SeekQuery rel_query = query;
    if (query.kind == SEEK_BYTE) {
        rel_query.target = query.target - query.line_start;
    }
    LayoutCheckpoint checkpoint = { 0 };
    bool found = cache_find(env->cache, rel_query, &checkpoint);
    u64 base = 0U;
    u64 start_col = 0U;
    if (found) {
        base = checkpoint.byte_in_line;
        start_col = checkpoint.visual_col;
    }
    TextSource source = buffer_text_source(env->buf);
    WalkOrigin origin = {
        .byte_pos = query.line_start + base,
        .visual_col = start_col,
        .resumed = found,
    };
    layout_walk_init(out_state, context, source, origin);
    u64 next_cp = base + CHECKPOINT_INTERVAL;
    for (;;) {
        const Unit* unit = &out_state->cur;
        if (unit->kind == UNIT_EOL) {
            return;
        }
        bool stop = out_state->col + unit->width > query.target;
        if (query.kind == SEEK_BYTE) {
            stop = unit->byte + unit->byte_len > query.target;
        }
        if (stop) {
            return;
        }
        if (query.kind == SEEK_BYTE && context->cursor_before_virt) {
            if (unit->kind == UNIT_VIRT && unit->byte >= query.target) {
                return;
            }
        }
        static_cast(void, layout_walk_place_current(out_state, context));
        if (out_state->cur.lead && out_state->cur.byte - query.line_start >= next_cp) {
            if (!virt_at(context, out_state->cur.byte)) {
                cache_record(
                    env->cache, (LayoutCheckpoint){
                                    .line_start = query.line_start,
                                    .byte_in_line = out_state->cur.byte - query.line_start,
                                    .visual_row = 0U,
                                    .visual_col = out_state->col,
                                }
                );
                next_cp = out_state->cur.byte - query.line_start + CHECKPOINT_INTERVAL;
            }
        }
    }
}

/**
 * return default layout settings with wrapping, word wrap, and line numbers enabled.
 *
 * @return default layout configuration
 */
[[nodiscard]] LayoutConfig layout_config_default(void) {
    return (LayoutConfig){
        .tabstop = 4U,
        .width_mode = WIDTH_MODE_UNICODE,
        .wrap = true,
        .wordwrap = true,
        .show_line_numbers = true,
        .relative_line_numbers = false,
    };
}

/**
 * allocate an empty layout cache backed by allocator.
 *
 * @param allocator valid allocator owning the cache and checkpoint storage
 * @param out_cache non-null output receiving the created cache handle
 * @return execution status: status_ok on success, status_err_invalid for bad arguments, or
 * status_err_oom
 */
[[nodiscard]] ExecStatus layout_cache_create(Allocator allocator, LayoutCache** out_cache) {
    if (out_cache == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_cache = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    LayoutCache* cache = nullptr;
    TRY(allocator_new(allocator, LayoutCache, &cache));
    cache->allocator = allocator;
    ExecStatus status = byte_buffer_create(allocator, 0, &cache->checkpoints);
    TRY_CLEANUP(status);
    *out_cache = cache;
    return STATUS_OK;

cleanup:
    layout_cache_destroy(cache);
    return status;
}

/**
 * release a layout cache and its checkpoint storage.
 *
 * @param cache cache handle to destroy, or null for a no-op
 */
void layout_cache_destroy(LayoutCache* cache) {
    if (cache == nullptr) {
        return;
    }
    Allocator allocator = cache->allocator;
    byte_buffer_destroy(cache->checkpoints);
    allocator_delete(allocator, LayoutCache, cache);
}

/**
 * discard all cached layout checkpoints and mark the cache key invalid.
 *
 * @param cache non-null layout cache handle
 */
void layout_cache_invalidate_all(LayoutCache* cache) {
    assert(cache != nullptr);
    byte_buffer_clear(cache->checkpoints);
    cache->key_valid = false;
}

/**
 * binary-search the first change whose deleted range ends strictly after start_pos.
 *
 * @param items non-null change array
 * @param count number of entries in items
 * @param start_pos old byte offset to compare against
 * @return index in 0..count
 */
[[nodiscard]] static u64 first_ending_after(const Change* items, u64 count, u64 start_pos) {
    u64 low = 0;
    u64 high = count;
    while (low < high) {
        u64 mid = low + (high - low) / 2U;
        if (items[mid].pos + items[mid].deleted_len <= start_pos) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    return low;
}

/**
 * check whether an unedited old byte position still holds a line feed after changes.
 *
 * @param remap non-null remap context
 * @param old_pos byte offset in the pre-edit buffer
 * @return true when the mapped byte exists and equals LF
 */
[[nodiscard]] static bool old_byte_is_lf(const RemapCtx* remap, u64 old_pos) {
    u8 byte_val = 0;
    u64 mapped = change_map_pos(remap->changes, old_pos, ASSOC_AFTER);
    return text_source_read_bytes(remap->source, byte_offset(mapped), 1U, &byte_val) == STATUS_OK
           && byte_val == '\n';
}

/**
 * check whether the pre-edit bytes covering a line and its terminator were untouched.
 *
 * @param remap non-null remap context
 * @param start_pos old line start offset
 * @param first first change index ending after start_pos
 * @param length byte length of the post-edit line excluding LF
 * @return true when the line bytes and trailing LF are intact
 */
[[nodiscard]] static bool line_bytes_intact(
    const RemapCtx* remap,
    u64 start_pos,
    u64 first,
    u64 length
) {
    u64 end_pos = start_pos + length;
    if (end_pos > remap->old_total) {
        return false;
    }
    bool has_lf = end_pos < remap->old_total;
    u64 extent_end = end_pos;
    if (has_lf) {
        extent_end = end_pos + 1U;
    }
    for (u64 index = first; index < remap->count && remap->items[index].pos < extent_end;
         index += 1U) {
        if (remap->items[index].deleted_len > 0 || remap->items[index].pos < end_pos) {
            return false;
        }
    }
    return !has_lf || old_byte_is_lf(remap, end_pos);
}

/**
 * classify whether checkpoints on the line starting at start_pos are kept, trimmed, or dropped.
 *
 * @param remap non-null remap context
 * @param start_pos old line start offset
 * @param out_start non-null output receiving the mapped line start offset
 * @param out_limit non-null output receiving the first affected old offset
 * @return fate describing how to handle checkpoints on this line
 */
[[nodiscard]] static LineFate line_fate(
    const RemapCtx* remap,
    u64 start_pos,
    u64* out_start,
    u64* out_limit
) {
    u64 first = first_ending_after(remap->items, remap->count, start_pos);
    u64 mapped = change_map_pos(remap->changes, start_pos, ASSOC_AFTER);
    *out_start = mapped;
    *out_limit = start_pos;
    if (first < remap->count) {
        *out_limit = remap->items[first].pos;
    }
    if (first == remap->count) {
        const Change* last = &remap->items[remap->count - 1U];
        if (last->pos + last->deleted_len < start_pos) {
            return LINE_KEEP;
        }
    }
    if (*out_limit < start_pos) {
        return LINE_DROP;
    }
    if (mapped > text_source_total_bytes(remap->source)) {
        return LINE_DROP;
    }
    LineLookupResult lookup = text_source_line_at(remap->source, byte_offset(mapped));
    if (lookup.status != STATUS_OK || lookup.line_start.raw != mapped) {
        return LINE_DROP;
    }
    LineRangeResult range = text_source_line_range(remap->source, lookup.line);
    if (range.status != STATUS_OK) {
        return LINE_DROP;
    }
    if (line_bytes_intact(remap, start_pos, first, range.end.raw - mapped)) {
        return LINE_KEEP;
    }
    return LINE_PREFIX;
}

/**
 * remap or prune cached layout checkpoints after a batch of buffer edits.
 *
 * @param cache non-null layout cache handle
 * @param buffer non-null buffer holding post-edit contents
 * @param changes non-null change set describing the edits
 */
void layout_cache_on_changes(LayoutCache* cache, const Buffer* buffer, const ChangeSet* changes) {
    assert(cache != nullptr);
    assert(buffer != nullptr);
    assert(changes != nullptr);
    u64 count = change_set_count(changes);
    if (count == 0) {
        return;
    }
    TextSource source = buffer_text_source(buffer);
    RemapCtx remap = {
        .changes = changes,
        .items = change_set_items(changes),
        .count = count,
        .old_total = text_source_total_bytes(source),
        .source = source,
    };
    for (u64 index = 0; index < count; index += 1U) {
        remap.old_total += remap.items[index].deleted_len;
        remap.old_total -= remap.items[index].inserted_len;
    }
    u64 margin = INVALIDATE_MARGIN + cache->key_cols * INVALIDATE_BYTES_PER_COL;
    LayoutCheckpoint* entries = cache_mutable_items(cache);
    u64 total = cache_checkpoint_count(cache);
    u64 kept = 0;
    u64 group = 0;
    while (group < total) {
        u64 line_start = entries[group].line_start;
        u64 group_end = group;
        while (group_end < total && entries[group_end].line_start == line_start) {
            group_end += 1U;
        }
        u64 mapped_start = 0;
        u64 limit = 0;
        LineFate fate = line_fate(&remap, line_start, &mapped_start, &limit);
        for (u64 index = group; index < group_end && fate != LINE_DROP; index += 1U) {
            LayoutCheckpoint entry = entries[index];
            bool before = entry.line_start + entry.byte_in_line + margin < limit;
            if (fate == LINE_KEEP || before) {
                entry.line_start = mapped_start;
                entries[kept] = entry;
                kept += 1U;
            }
        }
        group = group_end;
    }
    static_cast(
        void,
        byte_buffer_resize(cache->checkpoints, kept * static_cast(u64, sizeof(LayoutCheckpoint)))
    );
}

/**
 * return the number of base-10 digits required to format value.
 *
 * @param value unsigned integer value to measure
 * @return digit count, always at least one
 */
[[nodiscard]] static u32 count_digits(u64 value) {
    u32 digits = 1U;
    while (value >= 10U) {
        value /= 10U;
        digits += 1U;
    }
    return digits;
}

/**
 * compute the gutter width in columns reserved for line numbers and separator.
 *
 * @param buffer non-null buffer supplying the line count
 * @param config non-null layout configuration
 * @param rect_w total view width in columns
 * @return gutter width in columns, or zero when disabled or too narrow
 */
[[nodiscard]] u16 layout_gutter_width(
    const Buffer* buffer,
    const LayoutConfig* config,
    u16 rect_w
) {
    assert(buffer != nullptr);
    assert(config != nullptr);
    if (!config->show_line_numbers) {
        return 0U;
    }
    u32 digits = max_u32(
        count_digits(text_source_line_count(buffer_text_source(buffer))), GUTTER_MIN_DIGITS
    );
    u32 width = digits + 1U;
    if (width >= static_cast(u32, rect_w)) {
        return 0U;
    }
    return narrow_u16(width);
}

/**
 * create a layout environment with default colors and derived text width.
 *
 * @param cache non-null layout cache handle
 * @param buffer non-null buffer being laid out
 * @param config non-null layout configuration
 * @param rect view rectangle with positive width
 * @return initialized layout environment ready for optional styling configuration
 */
[[nodiscard]] LayoutEnv layout_env_make(
    LayoutCache* cache,
    const Buffer* buffer,
    const LayoutConfig* config,
    ViewRect rect
) {
    assert(rect.w >= 1U);
    u16 gutter = layout_gutter_width(buffer, config, rect.w);
    return (LayoutEnv){
        .cache = cache,
        .buf = buffer,
        .cfg = *config,
        .text_cols = static_cast(u32, rect.w) - gutter,
        .colors = {
            .fg = color_default(),
            .bg = color_default(),
            .gutter_fg = color_default(),
            .gutter_bg = color_default(),
            .gutter_active_fg = color_default(),
            .gutter_active_attrs = 0U,
            .cursorline_bg = color_default(),
        },
        .guides = {
            .fg = color_default(),
            .width = 0U,
            .ascii = false,
        },
        .virt = {
            .fg = color_default(),
            .bg = color_default(),
            .type_fg = color_default(),
            .parameter_fg = color_default(),
        },
    };
}

/**
 * count the visual rows occupied by the logical line beginning at line_start.
 *
 * @param env non-null layout environment
 * @param line_start byte offset of the logical line start
 * @return number of visual rows, always at least one
 */
[[nodiscard]] u64 layout_visual_rows(const LayoutEnv* env, u64 line_start) {
    WalkCtx context = layout_walk_ctx_make(env);
    if (!env->cfg.wrap) {
        return 1U;
    }
    SeekRange range = { 0 };
    layout_seek_rows(
        env, &context, (SeekQuery){ .line_start = line_start, .kind = SEEK_END }, &range
    );
    return range.start.row + 1U;
}

/**
 * map a byte offset inside a logical line to its visual row, column, and cell width.
 *
 * @param env non-null layout environment
 * @param line_start byte offset of the logical line start
 * @param byte_pos target byte offset at or after line_start
 * @return visual row, column, and display width at byte_pos
 */
[[nodiscard]] VisualPos layout_to_visual(const LayoutEnv* env, u64 line_start, u64 byte_pos) {
    assert(byte_pos >= line_start);
    WalkCtx context = layout_walk_ctx_make(env);
    SeekQuery query = { .line_start = line_start, .kind = SEEK_BYTE, .target = byte_pos };
    if (!env->cfg.wrap) {
        WalkState state = { 0 };
        layout_nowrap_seek(env, &context, query, &state);
        return (VisualPos){ .row = 0U, .col = state.col, .width = state.cur.width };
    }
    SeekRange range = { 0 };
    layout_seek_rows(env, &context, query, &range);
    WalkState state = range.start;
    while (state.ord < range.next.ord) {
        if (state.cur.kind == UNIT_EOL || state.cur.byte + state.cur.byte_len > byte_pos) {
            break;
        }
        if (context.cursor_before_virt && state.cur.kind == UNIT_VIRT) {
            if (state.cur.byte >= byte_pos) {
                break;
            }
        }
        static_cast(void, layout_walk_place_current(&state, &context));
    }
    return (VisualPos){ .row = state.row, .col = state.col, .width = state.cur.width };
}

/**
 * map a visual row and column within a logical line back to a source byte offset.
 *
 * @param env non-null layout environment
 * @param line_start byte offset of the logical line start
 * @param visual_row zero-based visual row within the logical line
 * @param visual_col zero-based visual column within the row
 * @return resolved source byte offset
 */
[[nodiscard]] u64 layout_to_byte(
    const LayoutEnv* env,
    u64 line_start,
    u64 visual_row,
    u64 visual_col
) {
    WalkCtx context = layout_walk_ctx_make(env);
    if (!env->cfg.wrap) {
        WalkState state = { 0 };
        SeekQuery query = { .line_start = line_start, .kind = SEEK_COL, .target = visual_col };
        layout_nowrap_seek(env, &context, query, &state);
        return state.cur.byte;
    }
    SeekRange range = { 0 };
    SeekQuery query = { .line_start = line_start, .kind = SEEK_ROW, .target = visual_row };
    layout_seek_rows(env, &context, query, &range);
    WalkState state = range.start;
    u64 last_byte = range.start.cur.byte;
    while (state.ord < range.next.ord) {
        const Unit* unit = &state.cur;
        if (unit->kind == UNIT_EOL) {
            return unit->byte;
        }
        if (unit->width > 0U) {
            if (visual_col >= state.col && visual_col < state.col + unit->width) {
                return unit->byte;
            }
            last_byte = unit->byte;
        }
        static_cast(void, layout_walk_place_current(&state, &context));
    }
    return last_byte;
}

/**
 * resolve the containing zero-based line index and line start for byte_pos, clamping to EOF.
 *
 * @param source valid text source for the buffer
 * @param byte_pos target byte offset
 * @param out_idx non-null output receiving line index
 * @param out_start non-null output receiving line start offset
 * @return execution status: status_ok on success, or the lookup error
 */
[[nodiscard]] ExecStatus layout_line_of_byte(
    TextSource source,
    u64 byte_pos,
    u64* out_idx,
    u64* out_start
) {
    u64 clamped = min_u64(byte_pos, text_source_total_bytes(source));
    LineLookupResult lookup = text_source_line_at(source, byte_offset(clamped));
    if (lookup.status != STATUS_OK) {
        return lookup.status;
    }
    *out_idx = lookup.line.raw;
    *out_start = lookup.line_start.raw;
    return STATUS_OK;
}

/**
 * resolve a screen cell inside rect to its corresponding buffer byte offset.
 *
 * @param env non-null layout environment
 * @param rect view rectangle previously rendered, including gutter
 * @param anchor non-null scroll anchor matching the rendered view
 * @param cell screen cell coordinate inside rect
 * @param out_byte non-null output receiving the resolved byte offset
 * @return execution status: status_ok on success, or the first buffer lookup error
 */
[[nodiscard]] ExecStatus layout_hit_test(
    const LayoutEnv* env,
    ViewRect rect,
    const ScrollAnchor* anchor,
    LayoutCell cell,
    u64* out_byte
) {
    assert(anchor != nullptr);
    assert(out_byte != nullptr);
    assert(cell.column >= rect.x && cell.column < static_cast(u32, rect.x) + rect.w);
    assert(cell.row >= rect.y && cell.row < static_cast(u32, rect.y) + rect.h);
    TextSource source = buffer_text_source(env->buf);
    u16 gutter = layout_gutter_width(env->buf, &env->cfg, rect.w);
    u64 rel_col = static_cast(u64, cell.column) - rect.x;
    u64 visual_col = 0U;
    if (rel_col > gutter) {
        visual_col = rel_col - gutter;
    }
    if (!env->cfg.wrap) {
        visual_col += anchor->horiz_col;
    }
    u64 remaining = static_cast(u64, cell.row) - rect.y;
    u64 line_idx = 0;
    u64 line_start = 0;
    TRY(layout_line_of_byte(source, anchor->top_line_byte, &line_idx, &line_start));
    u64 line_count = text_source_line_count(source);
    u64 row_in_line = 0U;
    if (env->cfg.wrap) {
        row_in_line = anchor->top_visual_row;
    }
    for (;;) {
        u64 rows = 1U;
        if (env->cfg.wrap) {
            rows = layout_visual_rows(env, line_start);
        }
        u64 left = 1U;
        if (rows > row_in_line) {
            left = rows - row_in_line;
        }
        if (remaining < left) {
            *out_byte = layout_to_byte(env, line_start, row_in_line + remaining, visual_col);
            return STATUS_OK;
        }
        remaining -= left;
        row_in_line = 0U;
        line_idx += 1U;
        if (line_idx >= line_count) {
            *out_byte = text_source_total_bytes(source);
            return STATUS_OK;
        }
        ByteOffsetResult start_res = text_source_line_start(source, line_index(line_idx));
        TRY(start_res.status);
        line_start = start_res.offset.raw;
    }
}

/**
 * walk backward from the cursor row to place the viewport bottom on the cursor row.
 *
 * @param env non-null layout environment
 * @param view_rows positive viewport height in rows
 * @param cursor_line zero-based logical line holding the cursor
 * @param cursor_pos visual position of the cursor within cursor_line
 * @param anchor non-null scroll anchor updated in place
 * @return execution status: status_ok on success, or the first buffer lookup error
 */
[[nodiscard]] static ExecStatus scroll_up_to_fit(
    const LayoutEnv* env,
    u16 view_rows,
    u64 cursor_line,
    VisualPos cursor_pos,
    ScrollAnchor* anchor
) {
    TextSource source = buffer_text_source(env->buf);
    u64 remaining = static_cast(u64, view_rows) - 1U;
    if (cursor_pos.row >= remaining) {
        ByteOffsetResult start_res = text_source_line_start(source, line_index(cursor_line));
        TRY(start_res.status);
        anchor->top_line_byte = start_res.offset.raw;
        anchor->top_visual_row = cursor_pos.row - remaining;
        return STATUS_OK;
    }
    remaining -= cursor_pos.row;
    u64 line = cursor_line;
    while (remaining > 0U && line > 0U) {
        line -= 1U;
        ByteOffsetResult start_res = text_source_line_start(source, line_index(line));
        TRY(start_res.status);
        u64 rows = layout_visual_rows(env, start_res.offset.raw);
        if (rows >= remaining) {
            anchor->top_line_byte = start_res.offset.raw;
            anchor->top_visual_row = rows - remaining;
            return STATUS_OK;
        }
        remaining -= rows;
    }
    anchor->top_line_byte = 0U;
    anchor->top_visual_row = 0U;
    return STATUS_OK;
}

/**
 * update horizontal scroll offset so the cursor cell fits within text_cols when unwrapped.
 *
 * @param env non-null layout environment
 * @param cursor_pos visual position of the cursor
 * @param anchor non-null scroll anchor updated in place
 */
static void update_horiz_scroll(const LayoutEnv* env, VisualPos cursor_pos, ScrollAnchor* anchor) {
    if (env->cfg.wrap) {
        anchor->horiz_col = 0U;
        return;
    }
    u64 cell_w = max_u64(cursor_pos.width, 1U);
    if (cursor_pos.col < anchor->horiz_col) {
        anchor->horiz_col = cursor_pos.col;
    } else if (cursor_pos.col + cell_w > anchor->horiz_col + env->text_cols) {
        anchor->horiz_col = cursor_pos.col + cell_w - env->text_cols;
    }
}

/**
 * ensure the cursor line is visible in unwrapped mode.
 *
 * @param source valid text source for the buffer
 * @param view_rows positive viewport height in rows
 * @param anchor_line current top logical line index
 * @param cursor_line cursor logical line index
 * @param anchor non-null scroll anchor updated in place
 * @return execution status: status_ok on success, or the first buffer lookup error
 */
[[nodiscard]] static ExecStatus ensure_visible_nowrap(
    TextSource source,
    u16 view_rows,
    u64 anchor_line,
    u64 cursor_line,
    ScrollAnchor* anchor
) {
    anchor->top_visual_row = 0U;
    if (cursor_line < anchor_line) {
        ByteOffsetResult start_res = text_source_line_start(source, line_index(cursor_line));
        TRY(start_res.status);
        anchor->top_line_byte = start_res.offset.raw;
        return STATUS_OK;
    }
    if (cursor_line - anchor_line < view_rows) {
        return STATUS_OK;
    }
    u64 top_line = cursor_line - (static_cast(u64, view_rows) - 1U);
    ByteOffsetResult start_res = text_source_line_start(source, line_index(top_line));
    TRY(start_res.status);
    anchor->top_line_byte = start_res.offset.raw;
    return STATUS_OK;
}

/**
 * count visual rows between anchor and cursor, stopping once view_rows is reached.
 *
 * @param env non-null layout environment
 * @param anchor_line top logical line index
 * @param anchor_rows visual row count of anchor_line
 * @param cursor_line cursor logical line index
 * @param anchor non-null scroll anchor holding top_visual_row
 * @param cursor_row cursor visual row within cursor_line
 * @param view_rows viewport height bound
 * @param out_dist non-null output receiving bounded distance in visual rows
 * @return execution status: status_ok on success, or the first buffer lookup error
 */
[[nodiscard]] static ExecStatus wrapped_row_distance(
    const LayoutEnv* env,
    WrappedDistance distance,
    u64* out_dist
) {
    TextSource source = buffer_text_source(env->buf);
    u64 dist = distance.anchor_rows - distance.anchor->top_visual_row;
    for (u64 line = distance.anchor_line + 1U; line < distance.cursor_line; line += 1U) {
        ByteOffsetResult start_res = text_source_line_start(source, line_index(line));
        TRY(start_res.status);
        dist += layout_visual_rows(env, start_res.offset.raw);
        if (dist >= UINT32_MAX) {
            break;
        }
    }
    *out_dist = dist;
    return STATUS_OK;
}

/**
 * adjust anchor so cursor_byte falls within a viewport of view_rows rows.
 *
 * @param env non-null layout environment
 * @param view_rows positive viewport height in rows
 * @param anchor non-null scroll anchor updated in place
 * @param cursor_byte cursor byte offset to keep visible
 * @return execution status: status_ok on success, or the first buffer lookup error
 */
[[nodiscard]] ExecStatus layout_reveal_cursor(
    const LayoutEnv* env,
    u16 view_rows,
    ScrollAnchor* anchor,
    u64 cursor_byte
) {
    assert(anchor != nullptr);
    assert(view_rows >= 1U);
    TextSource source = buffer_text_source(env->buf);
    u64 cursor_line = 0;
    u64 cursor_start = 0;
    TRY(layout_line_of_byte(source, cursor_byte, &cursor_line, &cursor_start));
    u64 clamped_cursor = min_u64(cursor_byte, text_source_total_bytes(source));
    VisualPos cursor_pos = layout_to_visual(env, cursor_start, clamped_cursor);
    update_horiz_scroll(env, cursor_pos, anchor);

    u64 anchor_line = 0;
    u64 anchor_start = 0;
    TRY(layout_line_of_byte(source, anchor->top_line_byte, &anchor_line, &anchor_start));
    anchor->top_line_byte = anchor_start;

    if (!env->cfg.wrap) {
        return ensure_visible_nowrap(source, view_rows, anchor_line, cursor_line, anchor);
    }

    u64 anchor_rows = layout_visual_rows(env, anchor_start);
    anchor->top_visual_row = min_u64(anchor->top_visual_row, anchor_rows - 1U);
    bool above = cursor_line < anchor_line
                 || (cursor_line == anchor_line && cursor_pos.row < anchor->top_visual_row);
    if (above) {
        anchor->top_line_byte = cursor_start;
        anchor->top_visual_row = cursor_pos.row;
        return STATUS_OK;
    }

    u64 dist = 0;
    if (cursor_line == anchor_line) {
        dist = cursor_pos.row - anchor->top_visual_row;
    } else {
        WrappedDistance distance = {
            .anchor_line = anchor_line,
            .anchor_rows = anchor_rows,
            .cursor_line = cursor_line,
            .anchor = anchor,
        };
        TRY(wrapped_row_distance(env, distance, &dist));
        dist += cursor_pos.row;
    }
    if (dist < view_rows) {
        return STATUS_OK;
    }
    return scroll_up_to_fit(env, view_rows, cursor_line, cursor_pos, anchor);
}
