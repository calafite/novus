/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */

#pragma once

#include "buffer/text_source.h"
#include "core/types.h"
#include "term/layout.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "text/width.h"

constexpr u32 LAYOUT_GLYPH_CAP = 48U;
constexpr u8 LAYOUT_SPACE_GLYPH[1] = { ' ' };

typedef enum : u8 {
    UNIT_GLYPH = 0,
    UNIT_TAB,
    UNIT_SYNTH,
    UNIT_TOKEN,
    UNIT_EOL,
    UNIT_VIRT,
} UnitKind;

typedef enum : u8 {
    SEEK_ROW = 0,
    SEEK_BYTE,
    SEEK_COL,
    SEEK_END,
} SeekKind;

typedef struct {
    u64 byte;
    u32 byte_len;
    UnitKind kind;
    LayoutVirtualStyle virt_style;
    u8 width;
    u8 attrs;
    bool lead;
    bool break_after;
    u8 glyph_len;
    u8 glyph[LAYOUT_GLYPH_CAP];
} Unit;

typedef struct {
    TextSource source;
    u64 total_bytes;
    u64 fetch_pos;
    Utf8StreamDecoder decoder;
    ByteSlice chunk;
    u64 pos;
    bool eof;
} TokenStream;

typedef struct {
    TokenStream stream;
    GraphemeState gs;
    TextToken look;
    u64 look_start;
    bool has_look;
} ClusterReader;

typedef struct {
    ClusterReader reader;
    Unit cur;
    u8 exp_total;
    u8 exp_idx;
    u64 item_byte;
    u64 row;
    u64 col;
    u64 ord;
    u64 consumed_end;
    u64 virt_idx;
    u64 virt_off;
    bool finished;
} WalkState;

typedef struct {
    u64 tabstop;
    u64 wrap_cols;
    WidthMode width_mode;
    const LayoutVirtual* virt;
    const u8* virt_text;
    u64 virt_count;
    bool wordwrap;
    bool cursor_before_virt;
} WalkCtx;

typedef struct {
    u64 byte_pos;
    u64 visual_row;
    u64 visual_col;
    bool resumed;
} WalkOrigin;

typedef struct {
    u64 line_start;
    SeekKind kind;
    u64 target;
} SeekQuery;

typedef struct {
    WalkState start;
    WalkState next;
    bool line_end;
} SeekRange;

/**
 * synchronize the cache key with env and build a walking context.
 *
 * @param env non-null layout environment with valid cache, buffer, and text_cols
 * @return initialized walking context
 */
[[nodiscard]] WalkCtx layout_walk_ctx_make(const LayoutEnv* env);

/**
 * initialize a walk state positioned at origin within source.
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
);

/**
 * advance state past its current unit and report whether a soft break is allowed after it.
 *
 * @param state non-null walk state
 * @param context non-null walking context
 * @return true when a word-wrap break opportunity follows the consumed unit
 */
[[nodiscard]] bool layout_walk_place_current(WalkState* state, const WalkCtx* context);

/**
 * advance state across one visual row and report whether the logical line ended.
 *
 * @param state non-null walk state positioned at the start of a visual row
 * @param context non-null walking context
 * @return true when the logical line ended within this row
 */
[[nodiscard]] bool layout_walk_row_advance(WalkState* state, const WalkCtx* context);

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
);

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
);

/**
 * resolve the containing zero-based line index and line start for byte_pos, clamping to EOF.
 *
 * @param source valid text source for the buffer
 * @param byte_pos target byte offset
 * @param out_idx non-null output receiving line index
 * @param out_start non-null output receiving line start offset
 * @return execution status; STATUS_OK on success, or the lookup error
 */
[[nodiscard]] ExecStatus layout_line_of_byte(
    TextSource source,
    u64 byte_pos,
    u64* out_idx,
    u64* out_start
);
