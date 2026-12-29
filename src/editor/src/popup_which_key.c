/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "popup_internal.h"

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "keymap.h"
#include "registers.h"
#include "lsp/ui.h"
#include "term/grid.h"
#include "term/input.h"
#include "text/utf8.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 WK_CHORD_MAX = 24;
static constexpr u32 WK_KEY_COLS_MAX = 14;
static constexpr u32 WK_DESC_COLS_MAX = 44;
static constexpr u32 WK_REG_PREVIEW_BYTES = 128;
static constexpr u32 WK_COLS_MAX = 3;

typedef struct {
    ByteSlice key;
    ByteSlice desc;
    KeyChord chord;
    Action action;
    bool combined;
} WhichKeyEntry;

typedef struct {
    WhichKeyEntry* entries;
    u32 count;
} PrefixList;

typedef struct {
    u16 row;
    u16 x;
    u32 width;
    const char* left;
    const char* right;
    CellColor foreground;
    CellColor background;
} BoxHLineSpec;

typedef struct {
    ByteSlice title;
    const WhichKeyEntry* entries;
    u32 count;
    ByteSlice empty_hint;
} WhichKeyContent;

typedef struct {
    u16 box_x;
    u16 box_y;
    u32 box_w;
    u32 box_h;
    u32 num_cols;
    u32 rows_n;
    u32 max_key;
    u32 col_w;
} WhichKeyLayout;

typedef struct {
    const Pen* pen;
    const WhichKeyLayout* layout;
    const WhichKeyContent* content;
    CellColor border_fg;
    CellColor key_fg;
} WhichKeyDrawCtx;

/**
 * draws text clipped to max_cols display columns, appending an ellipsis when truncated.
 *
 * stops early if spec->max_cols is zero or *status is non-OK.
 *
 * @param pen active drawing pen, must not be null.
 * @param spec placement, clipping limit, text, and style, must not be null.
 * @param status in/out grid write status, must not be null.
 * @return number of display columns written.
 */
static u32 put_text_ellipsis(const Pen* pen, const TextRunSpec* spec, ExecStatus* status) {
    if (spec->max_cols == 0 || *status != STATUS_OK) {
        return 0U;
    }
    if (popup_text_cols(pen, spec->text) <= spec->max_cols) {
        return popup_put_text(pen, spec, status);
    }
    ByteSlice dots = SLICE_LIT("\xE2\x80\xA6");
    CellStyle style = {
        .foreground = spec->foreground,
        .background = pen->background,
        .attrs = spec->attrs,
    };
    if (spec->max_cols == 1U) {
        CellPutSpec put = {
            .row = spec->row,
            .column = spec->column,
            .cluster = dots,
            .width = 1U,
            .style = style,
        };
        *status = cell_grid_put(pen->grid, put);
        return 1U;
    }
    TextRunSpec trimmed = *spec;
    trimmed.max_cols = spec->max_cols - 1U;
    u32 used = popup_put_text(pen, &trimmed, status);
    if (*status == STATUS_OK) {
        CellPutSpec put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->column) + used),
            .cluster = dots,
            .width = 1U,
            .style = style,
        };
        *status = cell_grid_put(pen->grid, put);
        used += 1U;
    }
    return used;
}

/**
 * maps a pending prefix state to its keymap identifier and popup title.
 *
 * @param kind pending input state.
 * @param out_map output receiving the matching keymap id, must not be null.
 * @param out_title output receiving the popup title slice, must not be null.
 * @return true when kind represents a which-key prefix map.
 */
[[nodiscard]] static bool which_key_prefix_info(
    PendingKind kind,
    KeymapId* out_map,
    ByteSlice* out_title
) {
    switch (kind) {
    case PENDING_GOTO:
        *out_map = KEYMAP_GOTO;
        *out_title = SLICE_LIT("goto");
        return true;
    case PENDING_MATCH:
        *out_map = KEYMAP_MATCH;
        *out_title = SLICE_LIT("match");
        return true;
    case PENDING_SPACE:
        *out_map = KEYMAP_SPACE;
        *out_title = SLICE_LIT("space");
        return true;
    case PENDING_WINDOW:
        *out_map = KEYMAP_WINDOW;
        *out_title = SLICE_LIT("window");
        return true;
    case PENDING_NEXT:
        *out_map = KEYMAP_NEXT;
        *out_title = SLICE_LIT("next");
        return true;
    case PENDING_PREV:
        *out_map = KEYMAP_PREV;
        *out_title = SLICE_LIT("prev");
        return true;
    case PENDING_GIT:
        *out_map = KEYMAP_GIT;
        *out_title = SLICE_LIT("git");
        return true;
    case PENDING_NONE:
    case PENDING_FIND_NEXT:
    case PENDING_TILL_NEXT:
    case PENDING_FIND_PREV:
    case PENDING_TILL_PREV:
    case PENDING_REPLACE:
    case PENDING_REGISTER:
    case PENDING_TEXTOBJ_INSIDE:
    case PENDING_TEXTOBJ_AROUND:
    case PENDING_SURROUND_ADD:
    case PENDING_SURROUND_DELETE:
    case PENDING_SURROUND_REPLACE_FROM:
    case PENDING_SURROUND_REPLACE_TO:
        return false;
    }
    return false;
}

/**
 * formats the description string for a key binding, prefixing ex commands with ':'.
 *
 * @param keymap keymap owning command strings, must not be null.
 * @param binding key binding to describe, must not be null.
 * @param scratch arena used when prepending ':', must not be null.
 * @param out output slice receiving the description, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_binding_desc(
    const Keymap* keymap,
    const KeyBinding* binding,
    Arena* scratch,
    ByteSlice* out
) {
    if (binding->action != ACT_EX_COMMAND) {
        *out = keymap_action_desc(binding->action);
        return STATUS_OK;
    }
    ByteSlice cmd = keymap_binding_command(keymap, binding);
    if (cmd.len > 0 && cmd.ptr[0] == ':') {
        *out = cmd;
        return STATUS_OK;
    }
    void* raw = nullptr;
    TRY(arena_alloc(scratch, cmd.len + 1U, 1U, &raw));
    u8* dst = raw;
    dst[0] = ':';
    if (cmd.len > 0) {
        core_memcpy(dst + 1U, cmd.ptr, cmd.len);
    }
    *out = slice_from_parts(dst, cmd.len + 1U);
    return STATUS_OK;
}

/**
 * formats a combined plain/ctrl key chord label such as "x/C-x" into the arena.
 *
 * @param plain unmodified key chord.
 * @param scratch arena receiving the formatted copy, must not be null.
 * @param out output slice receiving the label, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_chord_pair(KeyChord plain, Arena* scratch, ByteSlice* out) {
    u8 buf[WK_CHORD_MAX * 2U + 4U];
    u32 buf_cap = static_cast(u32, sizeof(buf));
    u32 len = keymap_format_chord(plain, buf, WK_CHORD_MAX);
    ByteSlice sep = SLICE_LIT("/C-");
    if (len + sep.len <= buf_cap) {
        core_memcpy(buf + len, sep.ptr, sep.len);
        len += narrow_u32(sep.len);
    }
    len += keymap_format_chord(plain, buf + len, buf_cap - len);
    return arena_copy_slice(scratch, slice_from_parts(buf, len), out);
}

/**
 * tests whether a binding targets the same action (and command text) as an entry.
 *
 * @param entry existing which-key entry, must not be null.
 * @param binding candidate key binding, must not be null.
 * @param desc formatted description of binding.
 * @return true when both resolve to the same target.
 */
[[nodiscard]] static bool same_binding_target(
    const WhichKeyEntry* entry,
    const KeyBinding* binding,
    ByteSlice desc
) {
    if (entry->action != binding->action) {
        return false;
    }
    if (binding->action == ACT_EX_COMMAND) {
        return slice_eq(entry->desc, desc);
    }
    return true;
}

/**
 * counts non-empty bindings belonging to the requested keymap.
 *
 * @param keymap source keymap, must not be null.
 * @param map target keymap identifier.
 * @return number of active bindings in map.
 */
[[nodiscard]] static u32 count_prefix_bindings(const Keymap* keymap, KeymapId map) {
    u64 total = keymap_count(keymap);
    u32 cap = 0U;
    for (u64 i = 0; i < total; i += 1U) {
        KeyBinding binding = { 0 };
        if (!keymap_binding_at(keymap, i, &binding)) {
            continue;
        }
        if (binding.map == map && binding.action != ACT_NONE) {
            cap += 1U;
        }
    }
    return cap;
}

/**
 * updates an existing which-key entry when a duplicate binding shares its target.
 *
 * combines plain and ctrl variants of the same codepoint into "k/C-k", and
 * prefers an unmodified chord over a modified chord.
 *
 * @param existing entry to update in place, must not be null.
 * @param binding duplicate key binding, must not be null.
 * @param scratch arena used for formatted key labels, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus merge_prefix_duplicate(
    WhichKeyEntry* existing,
    const KeyBinding* binding,
    Arena* scratch
) {
    if (existing->combined) {
        return STATUS_OK;
    }
    bool both_cp = existing->chord.code == KEY_CODEPOINT && binding->chord.code == KEY_CODEPOINT;
    bool same_cp = both_cp && existing->chord.codepoint == binding->chord.codepoint;
    if (same_cp) {
        if (existing->chord.mods == 0 && binding->chord.mods == KEY_MOD_CTRL) {
            TRY(format_chord_pair(existing->chord, scratch, &existing->key));
            existing->combined = true;
            return STATUS_OK;
        }
        if (existing->chord.mods == KEY_MOD_CTRL && binding->chord.mods == 0) {
            TRY(format_chord_pair(binding->chord, scratch, &existing->key));
            existing->chord = binding->chord;
            existing->combined = true;
            return STATUS_OK;
        }
    }
    if (existing->chord.mods != 0 && binding->chord.mods == 0) {
        u8 buf[WK_CHORD_MAX];
        u32 len = keymap_format_chord(binding->chord, buf, WK_CHORD_MAX);
        TRY(arena_copy_slice(scratch, slice_from_parts(buf, len), &existing->key));
        existing->chord = binding->chord;
    }
    return STATUS_OK;
}

/**
 * adds a prefix binding to the list, merging it with any matching target entry.
 *
 * @param keymap source keymap owning command strings, must not be null.
 * @param binding binding to insert or merge, must not be null.
 * @param scratch arena used for formatted strings, must not be null.
 * @param list output entry list with preallocated capacity, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus add_prefix_entry(
    const Keymap* keymap,
    const KeyBinding* binding,
    Arena* scratch,
    PrefixList* list
) {
    ByteSlice desc = slice_empty();
    TRY(format_binding_desc(keymap, binding, scratch, &desc));
    for (u32 j = 0; j < list->count; j += 1U) {
        if (same_binding_target(&list->entries[j], binding, desc)) {
            return merge_prefix_duplicate(&list->entries[j], binding, scratch);
        }
    }
    u8 buf[WK_CHORD_MAX];
    u32 len = keymap_format_chord(binding->chord, buf, WK_CHORD_MAX);
    ByteSlice key = slice_empty();
    TRY(arena_copy_slice(scratch, slice_from_parts(buf, len), &key));
    list->entries[list->count] = (WhichKeyEntry){
        .key = key,
        .desc = desc,
        .chord = binding->chord,
        .action = binding->action,
        .combined = false,
    };
    list->count += 1U;
    return STATUS_OK;
}

/**
 * collects deduplicated which-key entries for the specified prefix keymap.
 *
 * @param workspace active workspace, must not be null.
 * @param map prefix keymap identifier.
 * @param scratch arena holding allocated entries and labels, must not be null.
 * @param out_list output receiving entries pointer and count, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus collect_prefix_entries(
    const Workspace* workspace,
    KeymapId map,
    Arena* scratch,
    PrefixList* out_list
) {
    *out_list = (PrefixList){ .entries = nullptr, .count = 0U };
    u32 cap = count_prefix_bindings(&workspace->keymap, map);
    if (cap == 0U) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    u64 bytes = static_cast(u64, cap) * static_cast(u64, sizeof(WhichKeyEntry));
    TRY(arena_alloc(scratch, bytes, 8U, &raw));
    PrefixList list = { .entries = raw, .count = 0U };
    u64 total = keymap_count(&workspace->keymap);
    for (u64 i = 0; i < total; i += 1U) {
        KeyBinding binding = { 0 };
        if (!keymap_binding_at(&workspace->keymap, i, &binding)) {
            continue;
        }
        if (binding.map != map || binding.action == ACT_NONE) {
            continue;
        }
        TRY(add_prefix_entry(&workspace->keymap, &binding, scratch, &list));
    }
    *out_list = list;
    return STATUS_OK;
}

/**
 * returns the escape letter representing newline, tab, or carriage return.
 *
 * @param codepoint whitespace control codepoint ('\n', '\t', or '\r').
 * @return ASCII escape suffix byte ('n', 't', or 'r').
 */
[[nodiscard]] static u8 escape_letter(u32 codepoint) {
    if (codepoint == '\n') {
        return 'n';
    }
    if (codepoint == '\t') {
        return 't';
    }
    return 'r';
}

/**
 * escapes a register preview slice for single-line which-key display.
 *
 * @param raw raw preview bytes.
 * @param scratch arena receiving the escaped copy, must not be null.
 * @param out output slice receiving the escaped preview, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus escape_reg_preview(ByteSlice raw, Arena* scratch, ByteSlice* out) {
    u8 buf[WK_REG_PREVIEW_BYTES];
    u32 len = 0;
    u64 off = 0;
    while (off < raw.len && len < WK_REG_PREVIEW_BYTES) {
        TextToken token = { 0 };
        bool ok = utf8_decode_next(raw, off, &token);
        assert(ok);
        static_cast(void, ok);
        bool is_ws_ctrl = token.codepoint == '\n' || token.codepoint == '\t';
        bool is_escaped = is_ws_ctrl || token.codepoint == '\r';
        if (token.is_raw_byte) {
            is_escaped = false;
        }
        bool is_ctrl = token.codepoint < 0x20U || token.codepoint == 0x7FU;
        if (is_escaped) {
            if (len + 2U > WK_REG_PREVIEW_BYTES) {
                break;
            }
            buf[len] = '\\';
            buf[len + 1U] = escape_letter(token.codepoint);
            len += 2U;
        } else if (token.is_raw_byte || is_ctrl) {
            buf[len] = '?';
            len += 1U;
        } else {
            if (len + token.byte_len > WK_REG_PREVIEW_BYTES) {
                break;
            }
            core_memcpy(buf + len, raw.ptr + off, token.byte_len);
            len += token.byte_len;
        }
        off += token.byte_len;
    }
    return arena_copy_slice(scratch, slice_from_parts(buf, len), out);
}

/**
 * collects which-key entries for all currently populated registers.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch arena holding allocated entries and previews, must not be null.
 * @param out_list output receiving entries pointer and count, must not be null.
 * @return status ok on success, or an allocation error.
 */
[[nodiscard]] static ExecStatus collect_register_entries(
    const Workspace* workspace,
    Arena* scratch,
    PrefixList* out_list
) {
    *out_list = (PrefixList){ .entries = nullptr, .count = 0U };
    void* raw = nullptr;
    u64 bytes = static_cast(u64, REG_COUNT) * static_cast(u64, sizeof(WhichKeyEntry));
    TRY(arena_alloc(scratch, bytes, 8U, &raw));
    WhichKeyEntry* entries = raw;
    RegId order[REG_COUNT];
    order[0] = REG_DEFAULT;
    order[1] = REG_CLIPBOARD;
    order[2] = REG_SEARCH;
    for (u8 i = 1U; i <= 26U; i += 1U) {
        order[2U + i] = (RegId){ .raw = i };
    }
    u32 count = 0;
    for (u32 i = 0; i < REG_COUNT; i += 1U) {
        RegId id = order[i];
        if (!reg_is_populated(&workspace->regs, id)) {
            continue;
        }
        u8 ch = reg_to_char(id);
        ByteSlice key = slice_empty();
        TRY(arena_copy_slice(scratch, slice_from_parts(&ch, 1U), &key));
        ByteSlice desc = slice_empty();
        TRY(escape_reg_preview(reg_slot_preview(&workspace->regs, id), scratch, &desc));
        entries[count] = (WhichKeyEntry){ .key = key, .desc = desc };
        count += 1U;
    }
    *out_list = (PrefixList){ .entries = entries, .count = count };
    return STATUS_OK;
}

/**
 * draws a horizontal box border line with left and right corner glyphs.
 *
 * @param grid target cell grid, must not be null.
 * @param spec row, horizontal span, corner glyphs, and colors, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_box_hline(CellGrid* grid, const BoxHLineSpec* spec) {
    ByteSlice hbar = SLICE_LIT("\xE2\x94\x80");
    CellStyle style = {
        .foreground = spec->foreground,
        .background = spec->background,
        .attrs = 0U,
    };
    CellPutSpec left_put = {
        .row = spec->row,
        .column = spec->x,
        .cluster = slice_from_cstr(spec->left),
        .width = 1U,
        .style = style,
    };
    ExecStatus status = cell_grid_put(grid, left_put);
    for (u32 offset = 1U; status == STATUS_OK && offset + 1U < spec->width; offset += 1U) {
        CellPutSpec mid_put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->x) + offset),
            .cluster = hbar,
            .width = 1U,
            .style = style,
        };
        status = cell_grid_put(grid, mid_put);
    }
    if (status == STATUS_OK) {
        CellPutSpec right_put = {
            .row = spec->row,
            .column = narrow_u16(static_cast(u32, spec->x) + spec->width - 1U),
            .cluster = slice_from_cstr(spec->right),
            .width = 1U,
            .style = style,
        };
        status = cell_grid_put(grid, right_put);
    }
    return status;
}

/**
 * chooses the column count for a which-key box based on item count and space.
 *
 * @param count number of entries to lay out.
 * @param max_rows maximum interior rows available.
 * @param avail_w available box width in columns.
 * @return column count in the range 1 through WK_COLS_MAX.
 */
[[nodiscard]] static u32 choose_which_key_cols(u32 count, u32 max_rows, u32 avail_w) {
    u32 min_cols = 1U;
    if (count > max_rows) {
        min_cols = min_u32((count + max_rows - 1U) / max_rows, WK_COLS_MAX);
    }
    if (count > 12U && avail_w >= 86U) {
        return WK_COLS_MAX;
    }
    if (count > 6U && avail_w >= 54U) {
        if (min_cols < 2U) {
            return 2U;
        }
    }
    return min_cols;
}

/**
 * computes box geometry and column widths for a which-key popup.
 *
 * @param workspace active workspace providing chrome row bounds, must not be null.
 * @param pen active drawing pen, must not be null.
 * @param content title, entries, and empty hint, must not be null.
 * @param layout output geometry populated when visible, must not be null.
 * @return true when the popup has space and content to render.
 */
[[nodiscard]] static bool compute_which_key_layout(
    const Workspace* workspace,
    const Pen* pen,
    const WhichKeyContent* content,
    WhichKeyLayout* layout
) {
    u16 grid_rows = cell_grid_rows(pen->grid);
    u16 grid_cols = cell_grid_cols(pen->grid);
    u32 reserved = workspace->view_dims.reserved_rows;
    u32 bottom_limit = 0U;
    if (grid_rows > reserved + 1U) {
        bottom_limit = static_cast(u32, grid_rows) - reserved - 1U;
    }
    u32 top_limit = min_u32(static_cast(u32, workspace->view_dims.top_rows), bottom_limit);
    u32 avail_h = bottom_limit - top_limit;
    u32 margin_x = 0U;
    if (grid_cols >= 44U) {
        margin_x = 1U;
    }
    u32 avail_w = 0U;
    if (grid_cols > margin_x * 2U) {
        avail_w = static_cast(u32, grid_cols) - margin_x * 2U;
    }
    if (avail_h < 3U || avail_w < 10U) {
        return false;
    }
    if (content->count == 0 && content->empty_hint.len == 0) {
        return false;
    }
    u32 title_cols = popup_text_cols(pen, content->title);
    u32 min_box_w = min_u32(avail_w, max_u32(title_cols + 6U, 16U));
    u32 max_rows = avail_h - 2U;
    WhichKeyLayout geom = {
        .num_cols = 1U,
        .rows_n = 1U,
        .box_w = min_box_w,
    };
    if (content->count == 0) {
        u32 hint_cols = popup_text_cols(pen, content->empty_hint);
        geom.box_w = min_u32(avail_w, max_u32(min_box_w, hint_cols + 4U));
    } else {
        u32 max_desc = 0U;
        for (u32 i = 0; i < content->count; i += 1U) {
            u32 key_w = min_u32(popup_text_cols(pen, content->entries[i].key), WK_KEY_COLS_MAX);
            u32 desc_w = min_u32(popup_text_cols(pen, content->entries[i].desc), WK_DESC_COLS_MAX);
            geom.max_key = max_u32(geom.max_key, key_w);
            max_desc = max_u32(max_desc, desc_w);
        }
        geom.num_cols = choose_which_key_cols(content->count, max_rows, avail_w);
        geom.rows_n = min_u32((content->count + geom.num_cols - 1U) / geom.num_cols, max_rows);
        u32 overhead = 4U + (geom.num_cols - 1U) * 2U;
        u32 max_cw = 1U;
        if (avail_w > overhead) {
            max_cw = (avail_w - overhead) / geom.num_cols;
        }
        geom.col_w = min_u32(geom.max_key + 2U + max_desc, max_cw);
        geom.box_w = min_u32(avail_w, max_u32(min_box_w, overhead + geom.num_cols * geom.col_w));
    }
    geom.box_h = geom.rows_n + 2U;
    geom.box_y = narrow_u16(bottom_limit - geom.box_h);
    u16 right_edge = narrow_u16(static_cast(u32, grid_cols) - margin_x);
    if (right_edge >= geom.box_w) {
        geom.box_x = narrow_u16(static_cast(u32, right_edge) - geom.box_w);
    }
    *layout = geom;
    return true;
}

/**
 * draws the top border and padded title label of a which-key box.
 *
 * @param draw drawing context holding pen, layout, content, and colors, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_which_key_header(const WhichKeyDrawCtx* draw) {
    const Pen* pen = draw->pen;
    const WhichKeyLayout* layout = draw->layout;
    BoxHLineSpec top = {
        .row = layout->box_y,
        .x = layout->box_x,
        .width = layout->box_w,
        .left = "\xE2\x94\x8C",
        .right = "\xE2\x94\x90",
        .foreground = draw->border_fg,
        .background = pen->background,
    };
    ExecStatus status = draw_box_hline(pen->grid, &top);
    bool show_title = status == STATUS_OK && layout->box_w >= 6U;
    if (!show_title || draw->content->title.len == 0) {
        return status;
    }
    ByteSlice space = SLICE_LIT(" ");
    CellStyle key_style = {
        .foreground = draw->key_fg,
        .background = pen->background,
        .attrs = 0U,
    };
    CellPutSpec lead = {
        .row = layout->box_y,
        .column = narrow_u16(static_cast(u32, layout->box_x) + 2U),
        .cluster = space,
        .width = 1U,
        .style = key_style,
    };
    status = cell_grid_put(pen->grid, lead);
    TextRunSpec title_run = {
        .row = layout->box_y,
        .column = narrow_u16(static_cast(u32, layout->box_x) + 3U),
        .max_cols = layout->box_w - 6U,
        .text = draw->content->title,
        .foreground = draw->key_fg,
        .attrs = CELL_ATTR_BOLD,
    };
    u32 used = popup_put_text(pen, &title_run, &status);
    if (status == STATUS_OK && 3U + used + 1U < layout->box_w) {
        CellPutSpec trail = {
            .row = layout->box_y,
            .column = narrow_u16(static_cast(u32, layout->box_x) + 3U + used),
            .cluster = space,
            .width = 1U,
            .style = key_style,
        };
        status = cell_grid_put(pen->grid, trail);
    }
    return status;
}

/**
 * draws all entry columns belonging to one interior row of a which-key box.
 *
 * @param draw drawing context holding pen, layout, content, and colors, must not be null.
 * @param row grid row coordinate.
 * @param row_index zero-based interior row index.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_which_key_row_items(
    const WhichKeyDrawCtx* draw,
    u16 row,
    u32 row_index
) {
    const Pen* pen = draw->pen;
    const WhichKeyLayout* layout = draw->layout;
    const WhichKeyContent* content = draw->content;
    ExecStatus status = STATUS_OK;
    for (u32 col_idx = 0; status == STATUS_OK && col_idx < layout->num_cols; col_idx += 1U) {
        u32 idx = row_index * layout->num_cols + col_idx;
        if (idx >= content->count) {
            break;
        }
        u16 cx = narrow_u16(static_cast(u32, layout->box_x) + 2U + col_idx * (layout->col_w + 2U));
        TextRunSpec key_run = {
            .row = row,
            .column = cx,
            .max_cols = min_u32(layout->max_key, layout->col_w),
            .text = content->entries[idx].key,
            .foreground = draw->key_fg,
            .attrs = CELL_ATTR_BOLD,
        };
        static_cast(void, put_text_ellipsis(pen, &key_run, &status));
        u32 desc_off = layout->max_key + 2U;
        if (status == STATUS_OK && layout->col_w > desc_off) {
            TextRunSpec desc_run = {
                .row = row,
                .column = narrow_u16(static_cast(u32, cx) + desc_off),
                .max_cols = layout->col_w - desc_off,
                .text = content->entries[idx].desc,
                .foreground = pen->foreground,
                .attrs = 0U,
            };
            static_cast(void, put_text_ellipsis(pen, &desc_run, &status));
        }
    }
    return status;
}

/**
 * draws all interior rows, vertical borders, and entries of a which-key box.
 *
 * @param draw drawing context holding pen, layout, content, and colors, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus draw_which_key_rows(const WhichKeyDrawCtx* draw) {
    const Pen* pen = draw->pen;
    const WhichKeyLayout* layout = draw->layout;
    const WhichKeyContent* content = draw->content;
    ByteSlice vbar = SLICE_LIT("\xE2\x94\x82");
    CellStyle vbar_style = {
        .foreground = draw->border_fg,
        .background = pen->background,
        .attrs = 0U,
    };
    ExecStatus status = STATUS_OK;
    for (u32 row_index = 0; status == STATUS_OK && row_index < layout->rows_n; row_index += 1U) {
        u16 row = narrow_u16(static_cast(u32, layout->box_y) + 1U + row_index);
        CellPutSpec left_bar = {
            .row = row,
            .column = layout->box_x,
            .cluster = vbar,
            .width = 1U,
            .style = vbar_style,
        };
        status = cell_grid_put(pen->grid, left_bar);
        if (status == STATUS_OK) {
            u16 fill_col = narrow_u16(static_cast(u32, layout->box_x) + 1U);
            status = popup_fill_row(pen, row, fill_col, layout->box_w - 2U);
        }
        if (status == STATUS_OK && content->count == 0) {
            TextRunSpec hint_run = {
                .row = row,
                .column = narrow_u16(static_cast(u32, layout->box_x) + 2U),
                .max_cols = layout->box_w - 4U,
                .text = content->empty_hint,
                .foreground = pen->foreground,
                .attrs = CELL_ATTR_DIM,
            };
            static_cast(void, put_text_ellipsis(pen, &hint_run, &status));
        } else if (status == STATUS_OK) {
            status = draw_which_key_row_items(draw, row, row_index);
        }
        if (status == STATUS_OK) {
            CellPutSpec right_bar = {
                .row = row,
                .column = narrow_u16(static_cast(u32, layout->box_x) + layout->box_w - 1U),
                .cluster = vbar,
                .width = 1U,
                .style = vbar_style,
            };
            status = cell_grid_put(pen->grid, right_bar);
        }
    }
    return status;
}

/**
 * renders a framed which-key popup box anchored to the bottom-right corner.
 *
 * @param workspace active workspace providing theme and chrome bounds, must not be null.
 * @param pen base drawing pen, must not be null.
 * @param content title, entries, and optional empty hint, must not be null.
 * @return status ok on success, or a grid write error.
 */
[[nodiscard]] static ExecStatus render_which_key_box(
    const Workspace* workspace,
    const Pen* pen,
    const WhichKeyContent* content
) {
    WhichKeyLayout layout = { 0 };
    if (!compute_which_key_layout(workspace, pen, content, &layout)) {
        return STATUS_OK;
    }
    WhichKeyDrawCtx ctx = {
        .pen = pen,
        .layout = &layout,
        .content = content,
        .border_fg = theme_role_color(workspace->theme, THEME_ROLE_PICKER_BORDER_FG),
        .key_fg = theme_role_color(workspace->theme, THEME_ROLE_PICKER_MATCH_FG),
    };
    ExecStatus status = draw_which_key_header(&ctx);
    if (status == STATUS_OK) {
        status = draw_which_key_rows(&ctx);
    }
    if (status == STATUS_OK) {
        BoxHLineSpec bottom = {
            .row = narrow_u16(static_cast(u32, layout.box_y) + layout.box_h - 1U),
            .x = layout.box_x,
            .width = layout.box_w,
            .left = "\xE2\x94\x94",
            .right = "\xE2\x94\x98",
            .foreground = ctx.border_fg,
            .background = pen->background,
        };
        status = draw_box_hline(pen->grid, &bottom);
    }
    return status;
}

/**
 * report whether the which-key prefix or register preview popup is active.
 *
 * @param workspace active workspace, must not be null.
 * @return true when which-key should be rendered for the current state.
 */
[[nodiscard]] bool popup_which_key_active(const Workspace* workspace) {
    assert(workspace != nullptr);
    if (!workspace->options.ui.which_key || workspace->tree.focused) {
        return false;
    }
    if (lsp_ui_hover_open(workspace->lspui)) {
        return false;
    }
    if (workspace->modal.mode != MODE_NORMAL && workspace->modal.mode != MODE_SELECT) {
        return false;
    }
    if (workspace->modal.pending == PENDING_REGISTER) {
        return true;
    }
    KeymapId map = KEYMAP_NORMAL;
    ByteSlice title = slice_empty();
    return which_key_prefix_info(workspace->modal.pending, &map, &title);
}

/**
 * renders the which-key prefix or register preview popup when pending.
 *
 * @param workspace active workspace, must not be null.
 * @param grid target cell grid to draw into, must not be null.
 * @param scratch scratch arena rewound before returning, must not be null.
 * @return status ok on success, or an allocation or grid write error.
 */
[[nodiscard]] ExecStatus popup_render_which_key(
    const Workspace* workspace,
    CellGrid* grid,
    Arena* scratch
) {
    assert(workspace != nullptr);
    assert(grid != nullptr);
    assert(scratch != nullptr);
    if (!popup_which_key_active(workspace)) {
        return STATUS_OK;
    }
    const View* view = ws_focused_view_const(workspace);
    Pen pen = {
        .grid = grid,
        .foreground = theme_role_color(workspace->theme, THEME_ROLE_PICKER_FG),
        .background = theme_role_color(workspace->theme, THEME_ROLE_PICKER_BG),
        .width_mode = view->cfg.width_mode,
    };
    ArenaMark mark = arena_mark(scratch);
    PrefixList list = { .entries = nullptr, .count = 0U };
    ExecStatus status = STATUS_OK;
    if (workspace->modal.pending == PENDING_REGISTER) {
        status = collect_register_entries(workspace, scratch, &list);
        if (status == STATUS_OK) {
            WhichKeyContent content = {
                .title = SLICE_LIT("registers"),
                .entries = list.entries,
                .count = list.count,
                .empty_hint = SLICE_LIT("(no registers populated)"),
            };
            status = render_which_key_box(workspace, &pen, &content);
        }
        arena_rewind(scratch, mark);
        return status;
    }
    KeymapId map = KEYMAP_NORMAL;
    ByteSlice title = slice_empty();
    if (which_key_prefix_info(workspace->modal.pending, &map, &title)) {
        status = collect_prefix_entries(workspace, map, scratch, &list);
        if (status == STATUS_OK) {
            WhichKeyContent content = {
                .title = title,
                .entries = list.entries,
                .count = list.count,
                .empty_hint = slice_empty(),
            };
            status = render_which_key_box(workspace, &pen, &content);
        }
    }
    arena_rewind(scratch, mark);
    return status;
}
