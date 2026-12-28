/*
 * author: Walter Linhares
 * created: 2026-10-24
 * modified: 2026-12-27
 */
#include "editor/workspace.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "config/langconf.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/scheduler.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/complete.h"
#include "editor/filter.h"
#include "editor/gitsigns.h"
#include "editor/grammar_install.h"
#include "editor/job.h"
#include "editor/keymap.h"
#include "editor/lsp_bridge.h"
#include "editor/msgbuf.h"
#include "editor/picker.h"
#include "editor/registers.h"
#include "ui/theme.h"
#include "editor/tree.h"
#include "editor/words.h"
#include "grammar/catalog.h"
#include "lsp/host.h"
#include "selection/geometry.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "term/layout.h"
#include "text/width.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t WS_MMAP_THRESHOLD = 256ULL * 1024ULL;
constexpr uint32_t WS_INITIAL_POOL_CAP = 8;

static BufferSlot* slot_at(Workspace* ws, BufferId id) {
    return slab_get(ws->buffers, id.raw);
}

static const BufferSlot* slot_at_const(const Workspace* ws, BufferId id) {
    return slab_get_const(ws->buffers, id.raw);
}

static SplitNode* node_at(Workspace* ws, SplitId id) {
    return slab_get(ws->splits, id.raw);
}

static const SplitNode* node_at_const(const Workspace* ws, SplitId id) {
    return slab_get_const(ws->splits, id.raw);
}

BufferSlot* ws_buffer(Workspace* ws, BufferId id) {
    assert(ws != nullptr);
    return slot_at(ws, id);
}

const BufferSlot* ws_buffer_const(const Workspace* ws, BufferId id) {
    assert(ws != nullptr);
    return slot_at_const(ws, id);
}

View* ws_view(Workspace* ws, ViewId id) {
    assert(ws != nullptr);
    return slab_get(ws->views, id.raw);
}

const View* ws_view_const(const Workspace* ws, ViewId id) {
    assert(ws != nullptr);
    return slab_get_const(ws->views, id.raw);
}

SplitNode* ws_split_node(Workspace* ws, SplitId id) {
    assert(ws != nullptr);
    return node_at(ws, id);
}

const SplitNode* ws_split_node_const(const Workspace* ws, SplitId id) {
    assert(ws != nullptr);
    return node_at_const(ws, id);
}

View* ws_focused_view(Workspace* ws) {
    return ws_view(ws, ws->focus);
}

const View* ws_focused_view_const(const Workspace* ws) {
    return ws_view_const(ws, ws->focus);
}

BufferSlot* ws_focused_buffer(Workspace* ws) {
    return slot_at(ws, ws_focused_view(ws)->buffer);
}

const BufferSlot* ws_focused_buffer_const(const Workspace* ws) {
    return slot_at_const(ws, ws_focused_view_const(ws)->buffer);
}

static uint32_t pool_next_live(const SlabPool* pool, uint32_t after) {
    uint32_t limit = slab_capacity(pool);
    for (uint32_t i = after + 1U; i < limit; i += 1U) {
        if (slab_is_live(pool, i)) {
            return i;
        }
    }
    return 0;
}

static uint32_t pool_prev_live(const SlabPool* pool, uint32_t before) {
    for (uint32_t i = before; i > 1U; i -= 1U) {
        if (slab_is_live(pool, i - 1U)) {
            return i - 1U;
        }
    }
    return 0;
}

static uint32_t pool_last_live(const SlabPool* pool) {
    return pool_prev_live(pool, slab_capacity(pool));
}

static void record_message(Workspace* ws, ByteSlice text, bool is_error) {
    if (text.len == 0) {
        return;
    }
    uint64_t len = min_u64(text.len, (uint64_t)EDITOR_MESSAGE_CAP);
    uint32_t idx = (ws->msg_history_head + ws->msg_history_count) % EDITOR_MSG_HISTORY_CAP;
    if (ws->msg_history_count < EDITOR_MSG_HISTORY_CAP) {
        ws->msg_history_count += 1U;
    } else {
        idx = ws->msg_history_head;
        ws->msg_history_head = (ws->msg_history_head + 1U) % EDITOR_MSG_HISTORY_CAP;
    }
    MsgHistoryEntry* entry = &ws->msg_history[idx];
    core_memcpy(entry->text, text.ptr, len);
    entry->len = u16_from_u64(len);
    entry->is_error = is_error;
}

static void set_message_impl(Workspace* ws, ByteSlice text, bool is_error) {
    assert(ws != nullptr);
    uint64_t len = min_u64(text.len, (uint64_t)EDITOR_MESSAGE_CAP);
    if (len > 0) {
        core_memcpy(ws->message, text.ptr, len);
    }
    ws->message_len = u16_from_u64(len);
    ws->message_is_error = is_error;
    record_message(ws, slice_from_parts(ws->message, len), is_error);
}

void ws_set_message_bytes(Workspace* ws, ByteSlice text) {
    set_message_impl(ws, text, false);
}

void ws_set_error(Workspace* ws, const char* text) {
    ws_set_error_bytes(ws, slice_from_cstr(text));
}

void ws_set_error_bytes(Workspace* ws, ByteSlice text) {
    set_message_impl(ws, text, true);
}

void ws_set_message(Workspace* ws, const char* text) {
    ws_set_message_bytes(ws, slice_from_cstr(text));
}

void ws_reset_command_state(Workspace* ws) {
    ws->count = 0;
    ws->reg = REG_DEFAULT;
    ws->reg_char = 0;
    ws->pending = PENDING_NONE;
    ws->pending_len = 0;
}

ByteSlice ws_output(const Workspace* ws) {
    return slice_from_parts(ws->output.data, ws->output.len);
}

void ws_clear_output(Workspace* ws) {
    ws->output.len = 0;
}

static uint16_t clamp_u16(uint32_t value) {
    return u16_from_u32(min_u32(value, UINT16_MAX));
}

static ViewRect rect_zero_at(ViewRect rect) {
    return (ViewRect){ .x = rect.x, .y = rect.y, .w = 0, .h = 0 };
}

static SplitId first_leaf_from(const Workspace* ws, SplitId id) {
    SplitId cur = id;
    while (node_at_const(ws, cur)->kind != SPLIT_LEAF) {
        cur = node_at_const(ws, cur)->first;
    }
    return cur;
}

static SplitId preorder_next(const Workspace* ws, SplitId id) {
    const SplitNode* node = node_at_const(ws, id);
    if (node->kind != SPLIT_LEAF) {
        return node->first;
    }
    SplitId cur = id;
    while (!split_id_eq(cur, ws->root)) {
        SplitId parent = node_at_const(ws, cur)->parent;
        if (split_id_eq(node_at_const(ws, parent)->first, cur)) {
            return node_at_const(ws, parent)->second;
        }
        cur = parent;
    }
    return SPLIT_NULL;
}

static SplitId next_leaf(const Workspace* ws, SplitId id) {
    SplitId cur = preorder_next(ws, id);
    while (!split_id_is_null(cur) && node_at_const(ws, cur)->kind != SPLIT_LEAF) {
        cur = preorder_next(ws, cur);
    }
    return cur;
}

static SplitId last_leaf_from(const Workspace* ws, SplitId id) {
    SplitId cur = id;
    while (node_at_const(ws, cur)->kind != SPLIT_LEAF) {
        cur = node_at_const(ws, cur)->second;
    }
    return cur;
}

static SplitId prev_leaf(const Workspace* ws, SplitId id) {
    SplitId cur = id;
    while (!split_id_eq(cur, ws->root)) {
        SplitId parent = node_at_const(ws, cur)->parent;
        if (split_id_eq(node_at_const(ws, parent)->second, cur)) {
            return last_leaf_from(ws, node_at_const(ws, parent)->first);
        }
        cur = parent;
    }
    return SPLIT_NULL;
}

static void measure_node(Workspace* ws, SplitNode* node) {
    if (node->kind == SPLIT_LEAF) {
        node->min_w = WS_MIN_VIEW_COLS;
        node->min_h = WS_MIN_VIEW_ROWS;
        node->has_focus = view_id_eq(node->view, ws->focus);
        return;
    }
    const SplitNode* a = node_at_const(ws, node->first);
    const SplitNode* b = node_at_const(ws, node->second);
    node->has_focus = a->has_focus || b->has_focus;
    if (node->kind == SPLIT_VERTICAL) {
        node->min_w = clamp_u16((uint32_t)a->min_w + 1U + b->min_w);
        node->min_h = u16_from_u32(max_u32(a->min_h, b->min_h));
    } else {
        node->min_w = u16_from_u32(max_u32(a->min_w, b->min_w));
        node->min_h = clamp_u16((uint32_t)a->min_h + b->min_h);
    }
}

static void measure_tree(Workspace* ws) {
    SplitId cur = first_leaf_from(ws, ws->root);
    for (;;) {
        SplitNode* node = node_at(ws, cur);
        measure_node(ws, node);
        if (split_id_eq(cur, ws->root)) {
            return;
        }
        SplitId parent = node->parent;
        if (split_id_eq(node_at_const(ws, parent)->first, cur)) {
            cur = first_leaf_from(ws, node_at_const(ws, parent)->second);
        } else {
            cur = parent;
        }
    }
}

static void place_vertical(SplitNode* node, SplitNode* a, SplitNode* b) {
    ViewRect r = node->rect;
    node->has_border = false;
    if ((uint32_t)r.w >= (uint32_t)a->min_w + 1U + b->min_w) {
        uint32_t avail = (uint32_t)r.w - 1U;
        uint32_t first_w = (avail * node->ratio) / WS_RATIO_DEN;
        first_w = max_u32(first_w, a->min_w);
        first_w = min_u32(first_w, avail - b->min_w);
        a->rect = (ViewRect){ .x = r.x, .y = r.y, .w = u16_from_u32(first_w), .h = r.h };
        b->rect = (ViewRect){
            .x = u16_from_u32((uint32_t)r.x + first_w + 1U),
            .y = r.y,
            .w = u16_from_u32(avail - first_w),
            .h = r.h,
        };
        node->has_border = true;
        node->border_x = u16_from_u32((uint32_t)r.x + first_w);
        return;
    }
    bool second_wins = b->has_focus && !a->has_focus;
    a->rect = second_wins ? rect_zero_at(r) : r;
    b->rect = second_wins ? r : rect_zero_at(r);
}

static void place_horizontal(SplitNode* node, SplitNode* a, SplitNode* b) {
    ViewRect r = node->rect;
    node->has_border = false;
    if ((uint32_t)r.h >= (uint32_t)a->min_h + b->min_h) {
        uint32_t first_h = ((uint32_t)r.h * node->ratio) / WS_RATIO_DEN;
        first_h = max_u32(first_h, a->min_h);
        first_h = min_u32(first_h, (uint32_t)r.h - b->min_h);
        a->rect = (ViewRect){ .x = r.x, .y = r.y, .w = r.w, .h = u16_from_u32(first_h) };
        b->rect = (ViewRect){
            .x = r.x,
            .y = u16_from_u32((uint32_t)r.y + first_h),
            .w = r.w,
            .h = u16_from_u32((uint32_t)r.h - first_h),
        };
        return;
    }
    bool second_wins = b->has_focus && !a->has_focus;
    a->rect = second_wins ? rect_zero_at(r) : r;
    b->rect = second_wins ? r : rect_zero_at(r);
}

static void place_node(Workspace* ws, SplitNode* node) {
    if (node->kind == SPLIT_LEAF) {
        ws_view(ws, node->view)->rect = node->rect;
        return;
    }
    SplitNode* a = node_at(ws, node->first);
    SplitNode* b = node_at(ws, node->second);
    if (node->rect.w == 0 || node->rect.h == 0) {
        node->has_border = false;
        a->rect = rect_zero_at(node->rect);
        b->rect = rect_zero_at(node->rect);
        return;
    }
    if (node->kind == SPLIT_VERTICAL) {
        place_vertical(node, a, b);
    } else {
        place_horizontal(node, a, b);
    }
}

static uint16_t tabline_rows(const Workspace* ws) {
    uint32_t fixed = (uint32_t)ws->reserved_rows + 1U + WS_MIN_VIEW_ROWS;
    if (ws->rows < fixed) {
        return 0;
    }
    switch (ws->options.ui.tabline) {
    case TABLINE_ALWAYS:
        return 1;
    case TABLINE_NEVER:
        return 0;
    case TABLINE_MULTIPLE:
        return ws_buffer_count(ws) > 1U ? 1U : 0U;
    }
    return 0;
}

void ws_relayout(Workspace* ws) {
    assert(ws != nullptr);
    measure_tree(ws);
    ws->top_rows = tabline_rows(ws);
    uint32_t taken = (uint32_t)ws->reserved_rows + ws->top_rows;
    uint16_t area_h = ws->rows > taken ? u16_from_u32((uint32_t)ws->rows - taken) : 0U;
    ws->tree_cols = tree_effective_cols(ws);
    if (ws->tree_cols == 0) {
        ws->tree.focused = false;
    }
    uint16_t left = ws->tree_cols > 0 ? u16_from_u32((uint32_t)ws->tree_cols + 1U) : 0U;
    node_at(ws, ws->root)->rect = (ViewRect){
        .x = left,
        .y = ws->top_rows,
        .w = u16_from_u32((uint32_t)ws->cols - left),
        .h = area_h,
    };
    SplitId cur = ws->root;
    while (!split_id_is_null(cur)) {
        place_node(ws, node_at(ws, cur));
        cur = preorder_next(ws, cur);
    }
}

static void sync_tabline_rows(Workspace* ws) {
    if (!split_id_is_null(ws->root) && tabline_rows(ws) != ws->top_rows) {
        ws_relayout(ws);
    }
}

ViewRect ws_view_text_rect(const View* view) {
    assert(view != nullptr);
    return (ViewRect){
        .x = view->rect.x,
        .y = view->rect.y,
        .w = view->rect.w,
        .h = view->rect.h > 0 ? u16_from_u32((uint32_t)view->rect.h - 1U) : 0U,
    };
}

bool ws_view_visible(const View* view) {
    assert(view != nullptr);
    return view->rect.w > 0 && view->rect.h > 0;
}

static void invalidate_all_caches(Workspace* ws) {
    for (uint32_t i = pool_next_live(ws->views, 0); i != 0; i = pool_next_live(ws->views, i)) {
        View* view = slab_get(ws->views, i);
        layout_cache_invalidate_all(view->cache);
    }
}

void ws_resize(Workspace* ws, uint16_t rows, uint16_t cols) {
    assert(ws != nullptr);
    ws->rows = rows;
    ws->cols = cols;
    invalidate_all_caches(ws);
    ws_relayout(ws);
}

void ws_set_reserved_rows(Workspace* ws, uint16_t reserved_rows) {
    assert(ws != nullptr);
    ws->reserved_rows = reserved_rows;
    invalidate_all_caches(ws);
    ws_relayout(ws);
}

void ws_set_width_mode(Workspace* ws, WidthMode mode) {
    assert(ws != nullptr);
    ws->options.layout.width_mode = mode;
    for (uint32_t i = pool_next_live(ws->views, 0); i != 0; i = pool_next_live(ws->views, i)) {
        View* view = slab_get(ws->views, i);
        view->cfg.width_mode = mode;
        layout_cache_invalidate_all(view->cache);
    }
}

void ws_override_width_mode(Workspace* ws, WidthMode mode) {
    assert(ws != nullptr);
    ws->options.width_mode_overridden = true;
    ws_set_width_mode(ws, mode);
}

LayoutConfig ws_buffer_layout(const Workspace* ws, const BufferSlot* slot) {
    assert(ws != nullptr);
    LayoutConfig cfg = ws->options.layout;
    if (slot->indent.set) {
        cfg.tabstop = slot->indent.tab_width;
    }
    return cfg;
}

static void sync_view_cfgs(Workspace* ws, const BufferSlot* slot) {
    for (uint32_t i = pool_next_live(ws->views, 0); i != 0; i = pool_next_live(ws->views, i)) {
        View* view = slab_get(ws->views, i);
        if (slot_at(ws, view->buffer) == slot) {
            view->cfg.tabstop = ws_buffer_layout(ws, slot).tabstop;
            layout_cache_invalidate_all(view->cache);
        }
    }
}

static void apply_language_options(Workspace* ws, BufferSlot* slot) {
    ByteSlice name = slice_empty();
    const LangEntry* entry = nullptr;
    if (ws_buffer_language(ws, slot, &name)) {
        entry = langconf_find(ws->langconf, name);
    }
    LangIndent indent = entry != nullptr ? langconf_entry_indent(entry) : (LangIndent){ 0 };
    slot->indent = indent;
    slot->pairs = entry != nullptr ? langconf_entry_pairs(entry) : (LangPairs){ 0 };
    sync_view_cfgs(ws, slot);
}

void ws_refresh_language_options(Workspace* ws) {
    assert(ws != nullptr);
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        apply_language_options(ws, slot_at(ws, id));
    }
}

bool ws_buffer_expandtab(const Workspace* ws, const BufferSlot* slot) {
    assert(ws != nullptr);
    return slot->indent.set ? slot->indent.expandtab : ws->options.expandtab;
}

uint32_t ws_buffer_indent_width(const Workspace* ws, const BufferSlot* slot, uint32_t tabstop) {
    assert(ws != nullptr);
    (void)ws;
    if (slot->indent.set && slot->indent.expandtab) {
        return slot->indent.unit_len;
    }
    return tabstop;
}

[[nodiscard]] ExecStatus ws_set_buffer_language(
    Workspace* ws,
    BufferSlot* slot,
    GrammarId lang,
    LexerKind kind
) {
    assert(ws != nullptr);
    assert(slot != nullptr);
    if (grammar_id_is_null(lang)) {
        if (grammar_parse_is_active(slot->gparse)) {
            ExecStatus st = grammar_parse_attach(slot->gparse, ws->grammars, GRAMMAR_NULL);
            if (st != STATUS_OK) {
                return st;
            }
            syntax_cache_reset(slot->syntax);
        }
        if (kind != syntax_cache_kind(slot->syntax)) {
            syntax_cache_set_kind(slot->syntax, kind);
        }
        apply_language_options(ws, slot);
        return STATUS_OK;
    }
    if (!grammar_id_eq(grammar_parse_lang(slot->gparse), lang)) {
        ExecStatus st = grammar_parse_attach(slot->gparse, ws->grammars, lang);
        if (st != STATUS_OK) {
            return st;
        }
    }
    syntax_cache_set_kind(slot->syntax, LEXER_PLAIN);
    apply_language_options(ws, slot);
    return STATUS_OK;
}

static ByteSlice first_line_of(const Buffer* buf, uint8_t* head) {
    uint64_t len = min_u64(buffer_total_bytes(buf), GRAMMAR_SHEBANG_LINE_MAX);
    uint64_t end = 0;
    if (len > 0 && buffer_read(buf, 0, len, head) == STATUS_OK) {
        while (end < len && head[end] != '\n') {
            end += 1U;
        }
    }
    return slice_from_parts(head, end);
}

bool ws_buffer_language(const Workspace* ws, const BufferSlot* slot, ByteSlice* out_name) {
    assert(ws != nullptr);
    if (grammar_parse_is_active(slot->gparse)) {
        *out_name = grammar_lang_name(ws->grammars, grammar_parse_lang(slot->gparse));
        return true;
    }
    if (!slot->syntax_overridden && buffer_file_path(slot->buf).len > 0) {
        uint8_t head[GRAMMAR_SHEBANG_LINE_MAX];
        ByteSlice line = first_line_of(slot->buf, head);
        GrammarId id = grammar_detect_declared(ws->grammars, buffer_file_path(slot->buf), line);
        if (!grammar_id_is_null(id)) {
            *out_name = grammar_lang_name(ws->grammars, id);
            return true;
        }
    }
    if (syntax_cache_kind(slot->syntax) != LEXER_PLAIN) {
        *out_name = lexer_name(syntax_cache_kind(slot->syntax));
        return true;
    }
    return false;
}

static ExecStatus detect_syntax(Workspace* ws, BufferSlot* slot, ByteSlice path) {
    uint8_t head[GRAMMAR_SHEBANG_LINE_MAX];
    ByteSlice line = first_line_of(slot->buf, head);
    GrammarId lang = grammar_detect(ws->grammars, path, line);
    LexerKind kind = grammar_id_is_null(lang) ? syntax_detect(slot->buf, path) : LEXER_PLAIN;
    return ws_set_buffer_language(ws, slot, lang, kind);
}

[[nodiscard]] ExecStatus ws_redetect_syntax(Workspace* ws) {
    assert(ws != nullptr);
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        BufferSlot* slot = slot_at(ws, id);
        if (slot->syntax_overridden) {
            continue;
        }
        ExecStatus st = detect_syntax(ws, slot, buffer_file_path(slot->buf));
        if (st == STATUS_OK) {
            st = lsp_sync_buffer(&ws->lsp, id.raw);
        }
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (ws->message_len > 0 && !view_id_is_null(ws->focus)
        && slice_starts_with(
            slice_from_parts(ws->message, ws->message_len), slice_from_cstr("no grammar for ")
        )
        && grammar_parse_is_active(ws_focused_buffer_const(ws)->gparse)) {
        ws->message_len = 0;
        ws->message_is_error = false;
    }
    return STATUS_OK;
}

static ExecStatus slot_alloc(Workspace* ws, BufferId* out) {
    uint32_t idx = 0;
    ExecStatus st = slab_alloc(ws->buffers, &idx);
    if (st != STATUS_OK) {
        return st;
    }
    BufferSlot* slot = slot_at(ws, (BufferId){ .raw = idx });
    st = syntax_cache_create(allocator_heap(), LEXER_PLAIN, &slot->syntax);
    if (st != STATUS_OK) {
        slab_free(ws->buffers, idx);
        return st;
    }
    st = grammar_parse_create(allocator_heap(), &slot->gparse);
    if (st != STATUS_OK) {
        syntax_cache_destroy(slot->syntax);
        slot->syntax = nullptr;
        slab_free(ws->buffers, idx);
        return st;
    }
    heap_buf_init(&slot->real_path);
    lsp_doc_init(&slot->lsp);
    words_init(&slot->words);
    gsign_slot_init(&slot->signs);
    *out = (BufferId){ .raw = idx };
    return STATUS_OK;
}

static void slot_release_uninit(Workspace* ws, BufferId id) {
    BufferSlot* slot = slot_at(ws, id);
    heap_buf_destroy(&slot->real_path);
    syntax_cache_destroy(slot->syntax);
    slot->syntax = nullptr;
    grammar_parse_destroy(slot->gparse);
    slot->gparse = nullptr;
    lsp_doc_destroy(&slot->lsp);
    words_destroy(&slot->words);
    gsign_slot_destroy(&slot->signs);
    slab_free(ws->buffers, id.raw);
}

static void slot_destroy(Workspace* ws, BufferId id) {
    if (buffer_id_eq(ws->messages_buffer, id)) {
        ws->messages_buffer = BUFFER_NULL;
    }
    job_cancel_buffer(ws, id);
    filter_cancel_buffer(ws, id);
    gsigns_cancel_buffer(ws, id.raw);
    lsp_detach_buffer(&ws->lsp, id.raw);
    comp_close_popups(ws);
    jumps_forget(&ws->jumps, id.raw);
    BufferSlot* slot = slot_at(ws, id);
    buffer_destroy(slot->buf);
    slot->buf = nullptr;
    heap_buf_destroy(&slot->real_path);
    syntax_cache_destroy(slot->syntax);
    slot->syntax = nullptr;
    grammar_parse_destroy(slot->gparse);
    slot->gparse = nullptr;
    lsp_doc_destroy(&slot->lsp);
    words_destroy(&slot->words);
    gsign_slot_destroy(&slot->signs);
    slab_free(ws->buffers, id.raw);
}

static ExecStatus resolve_real_path(Arena* scratch, ByteSlice path, HeapBuf* out) {
    ExecStatus st = fs_resolve_target_path(scratch, path, out);
    if (st == STATUS_OK) {
        return st;
    }
    out->len = 0;
    return heap_buf_append(out, path.ptr, path.len);
}

[[nodiscard]] ExecStatus ws_new_scratch(Workspace* ws, BufferId* out) {
    assert(ws != nullptr);
    assert(out != nullptr);
    BufferId id = BUFFER_NULL;
    ExecStatus st = slot_alloc(ws, &id);
    if (st != STATUS_OK) {
        return st;
    }
    st = buffer_create_empty(allocator_heap(), &slot_at(ws, id)->buf);
    if (st != STATUS_OK) {
        slot_release_uninit(ws, id);
        return st;
    }
    if (ws->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        st = buffer_set_undo_limit(slot_at(ws, id)->buf, ws->options.undo_limit);
        if (st != STATUS_OK) {
            slot_destroy(ws, id);
            return st;
        }
    }
    *out = id;
    sync_tabline_rows(ws);
    return STATUS_OK;
}

uint32_t ws_buffer_count(const Workspace* ws) {
    assert(ws != nullptr);
    return slab_live_count(ws->buffers);
}

BufferId ws_buffer_next_id(const Workspace* ws, BufferId after) {
    assert(ws != nullptr);
    return (BufferId){ .raw = pool_next_live(ws->buffers, after.raw) };
}

BufferId ws_buffer_cycle(const Workspace* ws, BufferId from, bool forward) {
    assert(ws != nullptr);
    uint32_t next =
        forward ? pool_next_live(ws->buffers, from.raw) : pool_prev_live(ws->buffers, from.raw);
    if (next == 0) {
        next = forward ? pool_next_live(ws->buffers, 0) : pool_last_live(ws->buffers);
    }
    return (BufferId){ .raw = next };
}

BufferId ws_buffer_find_path(const Workspace* ws, ByteSlice real_path) {
    assert(ws != nullptr);
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        const HeapBuf* have = &slot_at_const(ws, id)->real_path;
        if (have->len > 0 && slice_eq(slice_from_parts(have->data, have->len), real_path)) {
            return id;
        }
    }
    return BUFFER_NULL;
}

bool ws_buffer_dirty(const Workspace* ws, BufferId id) {
    const BufferSlot* slot = slot_at_const(ws, id);
    if (slot->group_open && change_set_count(buffer_open_changes(slot->buf)) > 0) {
        return true;
    }
    return buffer_is_format_dirty(slot->buf)
           || !undo_id_eq(
               undo_tree_current(buffer_undo_tree(slot->buf)), buffer_saved_undo_id(slot->buf)
           );
}

bool ws_focused_dirty(const Workspace* ws) {
    return ws_buffer_dirty(ws, ws_focused_view_const(ws)->buffer);
}

uint32_t ws_dirty_count(const Workspace* ws) {
    uint32_t dirty = 0;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        if (ws_buffer_dirty(ws, id)) {
            dirty += 1U;
        }
    }
    return dirty;
}

static void hint_missing_grammar(Workspace* ws, const BufferSlot* slot, ByteSlice path) {
    if (!grammar_supported() || grammar_parse_is_active(slot->gparse)
        || syntax_cache_kind(slot->syntax) != LEXER_PLAIN) {
        return;
    }
    uint8_t head[GRAMMAR_SHEBANG_LINE_MAX];
    ByteSlice line = first_line_of(slot->buf, head);
    const GrammarSpec* spec = grammar_catalog_match(path, line);
    if (spec == nullptr) {
        return;
    }
    ByteSlice name = slice_from_cstr(spec->name);
    GrammarId gid = grammar_find(ws->grammars, name);
    if (!grammar_id_is_null(gid) && grammar_lang_is_loaded(ws->grammars, gid)) {
        return;
    }
    GrammarId declared = grammar_detect_declared(ws->grammars, path, line);
    if (!grammar_id_is_null(declared) && grammar_lang_is_loaded(ws->grammars, declared)) {
        return;
    }
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("no grammar for "));
    msgbuf_append(&msg, name);
    msgbuf_append(&msg, slice_from_cstr("; run :grammar-install "));
    msgbuf_append(&msg, name);
    msgbuf_publish(ws, &msg);
}

[[nodiscard]] ExecStatus ws_open_file(
    Workspace* ws,
    Arena* scratch,
    ByteSlice path,
    BufferId* out
) {
    assert(ws != nullptr);
    assert(out != nullptr);
    if (path.len == 0) {
        return STATUS_ERR_INVALID;
    }
    HeapBuf real = { 0 };
    heap_buf_init(&real);
    ExecStatus st = resolve_real_path(scratch, path, &real);
    if (st != STATUS_OK) {
        heap_buf_destroy(&real);
        return st;
    }
    BufferId found = ws_buffer_find_path(ws, slice_from_parts(real.data, real.len));
    if (!buffer_id_is_null(found)) {
        heap_buf_destroy(&real);
        *out = found;
        return STATUS_OK;
    }
    BufferId id = BUFFER_NULL;
    st = slot_alloc(ws, &id);
    if (st == STATUS_OK) {
        st = buffer_open_file(
            allocator_heap(), scratch, path, WS_MMAP_THRESHOLD, &slot_at(ws, id)->buf
        );
        if (st != STATUS_OK) {
            slot_release_uninit(ws, id);
        }
    }
    if (st != STATUS_OK) {
        heap_buf_destroy(&real);
        return st;
    }
    if (ws->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        st = buffer_set_undo_limit(slot_at(ws, id)->buf, ws->options.undo_limit);
        if (st != STATUS_OK) {
            slot_destroy(ws, id);
            heap_buf_destroy(&real);
            return st;
        }
    }
    heap_buf_destroy(&slot_at(ws, id)->real_path);
    slot_at(ws, id)->real_path = real;
    st = detect_syntax(ws, slot_at(ws, id), path);
    if (st == STATUS_OK) {
        st = lsp_sync_buffer(&ws->lsp, id.raw);
    }
    if (st != STATUS_OK) {
        slot_destroy(ws, id);
        return st;
    }
    hint_missing_grammar(ws, slot_at_const(ws, id), path);
    *out = id;
    sync_tabline_rows(ws);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ws_save_buffer(
    Workspace* ws,
    BufferId id,
    Arena* scratch,
    ByteSlice override_path,
    bool force
) {
    assert(ws != nullptr);
    BufferSlot* slot = slot_at(ws, id);
    ExecStatus st = buffer_save(slot->buf, scratch, override_path, force);
    if (st != STATUS_OK) {
        return st;
    }
    slot->git_fresh = false;
    gsign_slot_mark_stale(&slot->signs);
    if (override_path.len == 0) {
        lsp_on_saved(&ws->lsp, id.raw);
        return STATUS_OK;
    }
    lsp_detach_buffer(&ws->lsp, id.raw);
    if (!slot->syntax_overridden) {
        st = detect_syntax(ws, slot, override_path);
        if (st != STATUS_OK) {
            return st;
        }
    }
    st = resolve_real_path(scratch, override_path, &slot->real_path);
    if (st == STATUS_OK) {
        st = lsp_sync_buffer(&ws->lsp, id.raw);
    }
    return st;
}

[[nodiscard]] ExecStatus ws_reload_buffer(Workspace* ws, BufferId id, Arena* scratch, bool force) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    BufferSlot* slot = slot_at(ws, id);
    assert(!slot->group_open);
    if (buffer_file_path(slot->buf).len == 0) {
        return STATUS_ERR_INVALID;
    }
    if (!force && ws_buffer_dirty(ws, id)) {
        return STATUS_ERR_BUSY;
    }
    ByteSlice path_copy = slice_empty();
    ExecStatus st = arena_copy_slice(scratch, buffer_file_path(slot->buf), &path_copy);
    if (st != STATUS_OK) {
        return st;
    }
    Buffer* next = nullptr;
    st = buffer_open_file(allocator_heap(), scratch, path_copy, WS_MMAP_THRESHOLD, &next);
    if (st != STATUS_OK) {
        return st;
    }
    if (ws->options.undo_limit < UNDO_LIMIT_UNLIMITED) {
        st = buffer_set_undo_limit(next, ws->options.undo_limit);
        if (st != STATUS_OK) {
            buffer_destroy(next);
            return st;
        }
    }
    HeapBuf real = { 0 };
    heap_buf_init(&real);
    st = resolve_real_path(scratch, path_copy, &real);
    if (st != STATUS_OK) {
        heap_buf_destroy(&real);
        buffer_destroy(next);
        return st;
    }
    job_cancel_buffer(ws, id);
    filter_cancel_buffer(ws, id);
    lsp_detach_buffer(&ws->lsp, id.raw);
    buffer_destroy(slot->buf);
    heap_buf_destroy(&slot->real_path);
    slot->buf = next;
    slot->real_path = real;
    syntax_cache_reset(slot->syntax);
    gsign_slot_mark_stale(&slot->signs);
    grammar_parse_reset(slot->gparse);
    for (ViewId v = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(v);
         v = ws_view_next_id(ws, v)) {
        if (buffer_id_eq(ws_view_const(ws, v)->buffer, id)) {
            st = ws_set_view_buffer(ws, v, id);
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    return lsp_sync_buffer(&ws->lsp, id.raw);
}

static void view_teardown(View* view) {
    sel_set_destroy(view->sel);
    view->sel = nullptr;
    goal_cols_destroy(&view->goals);
    layout_cache_destroy(view->cache);
    view->cache = nullptr;
}

static ExecStatus fresh_selection(const Buffer* buf, SelectionSet** out) {
    SelectionSet* set = nullptr;
    ExecStatus st = sel_set_create(allocator_heap(), &set);
    if (st == STATUS_OK) {
        st = sel_set_push(set, sel_point(0));
    }
    if (st == STATUS_OK) {
        st = sel_collapse_to_cursor(buf, set);
    }
    if (st != STATUS_OK) {
        sel_set_destroy(set);
        return st;
    }
    *out = set;
    return STATUS_OK;
}

static ExecStatus view_init_fresh(Workspace* ws, View* view, BufferId buffer) {
    *view = (View){ .buffer = buffer, .cfg = ws_buffer_layout(ws, slot_at(ws, buffer)) };
    goal_cols_init(&view->goals);
    ExecStatus st = layout_cache_create(allocator_heap(), &view->cache);
    if (st == STATUS_OK) {
        st = fresh_selection(slot_at(ws, buffer)->buf, &view->sel);
    }
    if (st == STATUS_OK) {
        st = goal_cols_reset(&view->goals, 1);
    }
    if (st != STATUS_OK) {
        view_teardown(view);
    }
    return st;
}

static ExecStatus view_init_copy(View* view, const View* src) {
    *view = (View){ .buffer = src->buffer, .cfg = src->cfg, .anchor = src->anchor };
    goal_cols_init(&view->goals);
    ExecStatus st = layout_cache_create(allocator_heap(), &view->cache);
    if (st == STATUS_OK) {
        st = sel_set_clone(allocator_heap(), src->sel, &view->sel);
    }
    if (st == STATUS_OK) {
        st = goal_cols_reset(&view->goals, sel_set_count(view->sel));
    }
    if (st != STATUS_OK) {
        view_teardown(view);
    }
    return st;
}

uint32_t ws_view_count(const Workspace* ws) {
    assert(ws != nullptr);
    return slab_live_count(ws->views);
}

ViewId ws_view_next_id(const Workspace* ws, ViewId after) {
    assert(ws != nullptr);
    return (ViewId){ .raw = pool_next_live(ws->views, after.raw) };
}

ViewId ws_view_cycle(const Workspace* ws, ViewId from, bool forward) {
    assert(ws != nullptr);
    SplitId leaf = ws_view_const(ws, from)->leaf;
    SplitId next = forward ? next_leaf(ws, leaf) : prev_leaf(ws, leaf);
    if (split_id_is_null(next)) {
        next = forward ? first_leaf_from(ws, ws->root) : last_leaf_from(ws, ws->root);
    }
    return node_at_const(ws, next)->view;
}

[[nodiscard]] ExecStatus ws_set_view_buffer(Workspace* ws, ViewId view, BufferId buffer) {
    assert(ws != nullptr);
    assert(!slot_at(ws, ws_view(ws, view)->buffer)->group_open);
    SelectionSet* fresh = nullptr;
    GoalCols goals = { 0 };
    goal_cols_init(&goals);
    job_cancel_view(ws, view);
    filter_view_gone(ws, view);
    ExecStatus st = fresh_selection(slot_at(ws, buffer)->buf, &fresh);
    if (st == STATUS_OK) {
        st = goal_cols_reset(&goals, 1);
    }
    if (st != STATUS_OK) {
        sel_set_destroy(fresh);
        goal_cols_destroy(&goals);
        return st;
    }
    View* v = ws_view(ws, view);
    sel_set_destroy(v->sel);
    goal_cols_destroy(&v->goals);
    v->sel = fresh;
    v->goals = goals;
    v->buffer = buffer;
    slot_at(ws, buffer)->git_fresh = false;
    gsign_slot_mark_stale(&slot_at(ws, buffer)->signs);
    v->cfg.tabstop = ws_buffer_layout(ws, slot_at(ws, buffer)).tabstop;
    v->anchor = (ScrollAnchor){ 0 };
    layout_cache_invalidate_all(v->cache);
    if (view_id_eq(view, ws->focus)) {
        ws_reset_command_state(ws);
    }
    return STATUS_OK;
}

static bool pristine_scratch(const Workspace* ws, BufferId id) {
    const BufferSlot* slot = slot_at_const(ws, id);
    if (buffer_file_path(slot->buf).len > 0 || slot->group_open || ws_buffer_dirty(ws, id)
        || buffer_total_bytes(slot->buf) > 0) {
        return false;
    }
    for (ViewId v = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(v);
         v = ws_view_next_id(ws, v)) {
        if (buffer_id_eq(ws_view_const(ws, v)->buffer, id)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] ExecStatus ws_show_opened_buffer(Workspace* ws, ViewId view, BufferId buffer) {
    assert(ws != nullptr);
    BufferId old = ws_view_const(ws, view)->buffer;
    ExecStatus st = ws_set_view_buffer(ws, view, buffer);
    if (st != STATUS_OK || buffer_id_eq(old, buffer) || !pristine_scratch(ws, old)) {
        return st;
    }
    return ws_close_buffer(ws, old, false);
}

[[nodiscard]] ExecStatus ws_buffer_moved(
    Workspace* ws,
    BufferId id,
    Arena* scratch,
    ByteSlice new_path
) {
    assert(ws != nullptr);
    assert(new_path.len > 0);
    BufferSlot* slot = slot_at(ws, id);
    HeapBuf real = { 0 };
    heap_buf_init(&real);
    ExecStatus st = resolve_real_path(scratch, new_path, &real);
    if (st == STATUS_OK) {
        st = buffer_set_file_path(slot->buf, new_path);
    }
    if (st != STATUS_OK) {
        heap_buf_destroy(&real);
        return st;
    }
    heap_buf_destroy(&slot->real_path);
    slot->real_path = real;
    slot->git_fresh = false;
    gsign_slot_mark_stale(&slot->signs);
    lsp_detach_buffer(&ws->lsp, id.raw);
    if (!slot->syntax_overridden) {
        st = detect_syntax(ws, slot, new_path);
    }
    if (st == STATUS_OK) {
        st = lsp_sync_buffer(&ws->lsp, id.raw);
    }
    return st;
}

[[nodiscard]] ExecStatus ws_close_buffer(Workspace* ws, BufferId id, bool force) {
    assert(ws != nullptr);
    assert(!slot_at(ws, id)->group_open);
    if (!force && ws_buffer_dirty(ws, id)) {
        return STATUS_ERR_BUSY;
    }
    BufferId repl = ws_buffer_cycle(ws, id, true);
    if (buffer_id_eq(repl, id)) {
        ExecStatus st = ws_new_scratch(ws, &repl);
        if (st != STATUS_OK) {
            return st;
        }
    }
    for (ViewId v = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(v);
         v = ws_view_next_id(ws, v)) {
        if (buffer_id_eq(ws_view_const(ws, v)->buffer, id)) {
            ExecStatus st = ws_set_view_buffer(ws, v, repl);
            if (st != STATUS_OK) {
                return st;
            }
        }
    }
    slot_destroy(ws, id);
    sync_tabline_rows(ws);
    return STATUS_OK;
}

static ExecStatus alloc_node(Workspace* ws, SplitId* out) {
    uint32_t idx = 0;
    ExecStatus st = slab_alloc(ws->splits, &idx);
    if (st == STATUS_OK) {
        *out = (SplitId){ .raw = idx };
    }
    return st;
}

static void replace_child(Workspace* ws, SplitId parent, SplitId old_child, SplitId new_child) {
    if (split_id_is_null(parent)) {
        ws->root = new_child;
        return;
    }
    SplitNode* p = node_at(ws, parent);
    if (split_id_eq(p->first, old_child)) {
        p->first = new_child;
    } else {
        p->second = new_child;
    }
}

[[nodiscard]] ExecStatus ws_split(
    Workspace* ws,
    ViewId view,
    SplitKind kind,
    BufferId buffer,
    ViewId* out_view
) {
    assert(ws != nullptr);
    assert(kind != SPLIT_LEAF);
    uint32_t new_view_idx = 0;
    SplitId inner = SPLIT_NULL;
    SplitId leaf = SPLIT_NULL;
    ExecStatus st = slab_alloc(ws->views, &new_view_idx);
    if (st != STATUS_OK) {
        return st;
    }
    st = alloc_node(ws, &inner);
    if (st == STATUS_OK) {
        st = alloc_node(ws, &leaf);
        if (st != STATUS_OK) {
            slab_free(ws->splits, inner.raw);
        }
    }
    if (st != STATUS_OK) {
        slab_free(ws->views, new_view_idx);
        return st;
    }
    ViewId new_id = { .raw = new_view_idx };
    View* src = ws_view(ws, view);
    View* dst = ws_view(ws, new_id);
    if (buffer_id_is_null(buffer) || buffer_id_eq(buffer, src->buffer)) {
        st = view_init_copy(dst, src);
    } else {
        LayoutConfig cfg = src->cfg;
        st = view_init_fresh(ws, dst, buffer);
        if (st == STATUS_OK) {
            dst->cfg = cfg;
            dst->cfg.tabstop = ws_buffer_layout(ws, slot_at(ws, buffer)).tabstop;
        }
    }
    if (st != STATUS_OK) {
        slab_free(ws->views, new_view_idx);
        slab_free(ws->splits, inner.raw);
        slab_free(ws->splits, leaf.raw);
        return st;
    }
    SplitId old_leaf = src->leaf;
    SplitId parent = node_at(ws, old_leaf)->parent;
    *node_at(ws, inner) = (SplitNode){
        .kind = kind,
        .ratio = WS_RATIO_HALF,
        .parent = parent,
        .first = old_leaf,
        .second = leaf,
    };
    *node_at(ws, leaf) = (SplitNode){ .kind = SPLIT_LEAF, .parent = inner, .view = new_id };
    replace_child(ws, parent, old_leaf, inner);
    node_at(ws, old_leaf)->parent = inner;
    dst->leaf = leaf;
    if (out_view != nullptr) {
        *out_view = new_id;
    }
    ws->focus = new_id;
    ws_reset_command_state(ws);
    ws_relayout(ws);
    return STATUS_OK;
}

static void drop_view(Workspace* ws, ViewId view) {
    job_cancel_view(ws, view);
    filter_view_gone(ws, view);
    view_teardown(ws_view(ws, view));
    slab_free(ws->views, view.raw);
}

[[nodiscard]] ExecStatus ws_close_view(Workspace* ws, ViewId view) {
    assert(ws != nullptr);
    assert(!slot_at(ws, ws_view(ws, view)->buffer)->group_open);
    SplitId leaf = ws_view(ws, view)->leaf;
    SplitId parent = node_at(ws, leaf)->parent;
    if (split_id_is_null(parent)) {
        return STATUS_ERR_BUSY;
    }
    const SplitNode* p = node_at_const(ws, parent);
    SplitId sibling = split_id_eq(p->first, leaf) ? p->second : p->first;
    SplitId grand = p->parent;
    replace_child(ws, grand, parent, sibling);
    node_at(ws, sibling)->parent = grand;
    slab_free(ws->splits, leaf.raw);
    slab_free(ws->splits, parent.raw);
    drop_view(ws, view);
    if (view_id_eq(ws->focus, view)) {
        ws->focus = node_at_const(ws, first_leaf_from(ws, sibling))->view;
        ws_reset_command_state(ws);
    }
    ws_relayout(ws);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ws_only(Workspace* ws, ViewId keep) {
    assert(ws != nullptr);
    assert(!slot_at(ws, ws_focused_view(ws)->buffer)->group_open);
    SplitId keep_leaf = ws_view(ws, keep)->leaf;
    for (uint32_t i = pool_next_live(ws->views, 0); i != 0; i = pool_next_live(ws->views, i)) {
        if (i != keep.raw) {
            drop_view(ws, (ViewId){ .raw = i });
        }
    }
    for (uint32_t i = pool_next_live(ws->splits, 0); i != 0; i = pool_next_live(ws->splits, i)) {
        if (i != keep_leaf.raw) {
            slab_free(ws->splits, i);
        }
    }
    node_at(ws, keep_leaf)->parent = SPLIT_NULL;
    ws->root = keep_leaf;
    if (!view_id_eq(ws->focus, keep)) {
        ws->focus = keep;
        ws_reset_command_state(ws);
    }
    ws_relayout(ws);
    return STATUS_OK;
}

void ws_focus_view(Workspace* ws, ViewId view) {
    assert(ws != nullptr);
    assert(slab_is_live(ws->views, view.raw));
    assert(!slot_at(ws, ws_focused_view(ws)->buffer)->group_open);
    ws->focus = view;
    slot_at(ws, ws_view_const(ws, view)->buffer)->git_fresh = false;
    gsign_slot_mark_stale(&slot_at(ws, ws_view_const(ws, view)->buffer)->signs);
    ws_reset_command_state(ws);
    ws_relayout(ws);
}

void ws_focus_cycle(Workspace* ws, bool forward) {
    ws_focus_view(ws, ws_view_cycle(ws, ws->focus, forward));
}

static uint32_t span_overlap(uint32_t a_start, uint32_t a_len, uint32_t b_start, uint32_t b_len) {
    uint32_t lo = max_u32(a_start, b_start);
    uint32_t hi = min_u32(a_start + a_len, b_start + b_len);
    return hi > lo ? hi - lo : 0U;
}

typedef struct {
    bool beyond;
    uint32_t distance;
    uint32_t overlap;
    uint32_t position;
} Candidate;

static Candidate candidate_for(FocusDir dir, ViewRect from, ViewRect to) {
    uint32_t from_end_x = (uint32_t)from.x + from.w;
    uint32_t from_end_y = (uint32_t)from.y + from.h;
    uint32_t to_end_x = (uint32_t)to.x + to.w;
    uint32_t to_end_y = (uint32_t)to.y + to.h;
    switch (dir) {
    case FOCUS_LEFT:
        return (Candidate){
            .beyond = to_end_x <= from.x,
            .distance = to_end_x <= from.x ? from.x - to_end_x : 0U,
            .overlap = span_overlap(from.y, from.h, to.y, to.h),
            .position = to.y,
        };
    case FOCUS_RIGHT:
        return (Candidate){
            .beyond = to.x >= from_end_x,
            .distance = to.x >= from_end_x ? to.x - from_end_x : 0U,
            .overlap = span_overlap(from.y, from.h, to.y, to.h),
            .position = to.y,
        };
    case FOCUS_UP:
        return (Candidate){
            .beyond = to_end_y <= from.y,
            .distance = to_end_y <= from.y ? from.y - to_end_y : 0U,
            .overlap = span_overlap(from.x, from.w, to.x, to.w),
            .position = to.x,
        };
    case FOCUS_DOWN:
        return (Candidate){
            .beyond = to.y >= from_end_y,
            .distance = to.y >= from_end_y ? to.y - from_end_y : 0U,
            .overlap = span_overlap(from.x, from.w, to.x, to.w),
            .position = to.x,
        };
    }
    return (Candidate){ 0 };
}

static bool candidate_better(Candidate a, Candidate b) {
    if (a.distance != b.distance) {
        return a.distance < b.distance;
    }
    if (a.overlap != b.overlap) {
        return a.overlap > b.overlap;
    }
    return a.position < b.position;
}

bool ws_focus_direction(Workspace* ws, FocusDir dir) {
    assert(ws != nullptr);
    ViewRect from = ws_focused_view_const(ws)->rect;
    ViewId best = VIEW_NULL;
    Candidate best_cand = { 0 };
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        const View* v = ws_view_const(ws, id);
        if (view_id_eq(id, ws->focus) || !ws_view_visible(v)) {
            continue;
        }
        Candidate cand = candidate_for(dir, from, v->rect);
        if (!cand.beyond || cand.overlap == 0) {
            continue;
        }
        if (view_id_is_null(best) || candidate_better(cand, best_cand)) {
            best = id;
            best_cand = cand;
        }
    }
    if (view_id_is_null(best)) {
        return false;
    }
    ws_focus_view(ws, best);
    return true;
}

bool ws_try_quit(Workspace* ws, bool confirmed) {
    assert(ws != nullptr);
    if (confirmed || ws_dirty_count(ws) == 0) {
        ws->quit_requested = true;
        return true;
    }
    return false;
}

static ExecStatus remap_one(Workspace* ws, View* view, const ChangeSet* changes) {
    const Buffer* buf = slot_at(ws, view->buffer)->buf;
    ExecStatus st = sel_set_map(view->sel, changes, SEL_MAP_FORWARD, ASSOC_BEFORE);
    if (st != STATUS_OK) {
        return st;
    }
    layout_cache_on_changes(view->cache, buf, changes);
    view->anchor.top_line_byte = change_map_pos(changes, view->anchor.top_line_byte, ASSOC_BEFORE);
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

[[nodiscard]] ExecStatus ws_remap_views(
    Workspace* ws,
    BufferId buffer,
    ViewId skip,
    const ChangeSet* changes
) {
    assert(ws != nullptr);
    BufferSlot* slot = slot_at(ws, buffer);
    ExecStatus syntax_st = syntax_on_changes(slot->syntax, slot->buf, changes);
    if (syntax_st != STATUS_OK) {
        return syntax_st;
    }
    syntax_st = grammar_parse_on_changes(slot->gparse, slot->buf, changes);
    if (syntax_st != STATUS_OK) {
        return syntax_st;
    }
    syntax_st = lsp_on_changes(&ws->lsp, buffer.raw, changes);
    if (syntax_st != STATUS_OK) {
        return syntax_st;
    }
    syntax_st = words_on_changes(&slot->words, slot->buf, changes);
    if (syntax_st != STATUS_OK) {
        return syntax_st;
    }
    jumps_map(&ws->jumps, buffer.raw, changes);
    lsp_ui_close_hover(&ws->lspui);
    if (ws->comp.open && ws->comp.buffer == buffer.raw) {
        ws->comp.line_start = change_map_pos(changes, ws->comp.line_start, ASSOC_BEFORE);
    }
    ExecStatus job_st = job_remap_changes(ws, buffer, changes);
    if (job_st != STATUS_OK) {
        return job_st;
    }
    ExecStatus filter_st = filter_remap_changes(ws, buffer, changes);
    if (filter_st != STATUS_OK) {
        return filter_st;
    }
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        View* view = ws_view(ws, id);
        if (view_id_eq(id, skip) || !buffer_id_eq(view->buffer, buffer)) {
            continue;
        }
        ExecStatus st = remap_one(ws, view, changes);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static ExecStatus remap_one_steps(
    Workspace* ws,
    View* view,
    const UndoStep* steps,
    uint64_t count
) {
    const UndoTree* undo = buffer_undo_tree(slot_at(ws, view->buffer)->buf);
    for (uint64_t i = 0; i < count; i += 1U) {
        const UndoNode* node = undo_tree_get_const(undo, steps[i].node_id);
        SelMapDir dir = steps[i].is_inverse ? SEL_MAP_INVERSE : SEL_MAP_FORWARD;
        ExecStatus st = sel_set_map(view->sel, undo_node_changes(node), dir, ASSOC_BEFORE);
        if (st != STATUS_OK) {
            return st;
        }
    }
    view->anchor.top_line_byte =
        undo_steps_map_pos(undo, steps, count, view->anchor.top_line_byte, ASSOC_BEFORE);
    layout_cache_invalidate_all(view->cache);
    return goal_cols_reset(&view->goals, sel_set_count(view->sel));
}

[[nodiscard]] ExecStatus ws_remap_views_steps(
    Workspace* ws,
    BufferId buffer,
    ViewId skip,
    const UndoStep* steps,
    uint64_t count
) {
    assert(ws != nullptr);
    BufferSlot* slot = slot_at(ws, buffer);
    ExecStatus syntax_st = syntax_on_undo_steps(slot->syntax, slot->buf, steps, count);
    if (syntax_st != STATUS_OK) {
        return syntax_st;
    }
    syntax_st = grammar_parse_on_undo_steps(slot->gparse, slot->buf, steps, count);
    if (syntax_st != STATUS_OK) {
        return syntax_st;
    }
    syntax_st = lsp_on_undo_steps(&ws->lsp, buffer.raw, steps, count);
    if (syntax_st != STATUS_OK) {
        return syntax_st;
    }
    syntax_st = words_on_steps(&slot->words, slot->buf, steps, count);
    if (syntax_st != STATUS_OK) {
        return syntax_st;
    }
    jumps_map_steps(&ws->jumps, buffer.raw, buffer_undo_tree(slot->buf), steps, count);
    comp_close_popups(ws);
    ExecStatus job_st = job_remap_steps(ws, buffer, steps, count);
    if (job_st != STATUS_OK) {
        return job_st;
    }
    ExecStatus filter_st = filter_remap_steps(ws, buffer, steps, count);
    if (filter_st != STATUS_OK) {
        return filter_st;
    }
    for (ViewId id = ws_view_next_id(ws, VIEW_NULL); !view_id_is_null(id);
         id = ws_view_next_id(ws, id)) {
        View* view = ws_view(ws, id);
        if (view_id_eq(id, skip) || !buffer_id_eq(view->buffer, buffer)) {
            continue;
        }
        ExecStatus st = remap_one_steps(ws, view, steps, count);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

void ws_destroy(Workspace* ws) {
    assert(ws != nullptr);
    for (uint32_t i = pool_next_live(ws->views, 0); i != 0; i = pool_next_live(ws->views, i)) {
        view_teardown(slab_get(ws->views, i));
    }
    for (uint32_t i = pool_next_live(ws->buffers, 0); i != 0; i = pool_next_live(ws->buffers, i)) {
        BufferSlot* slot = slab_get(ws->buffers, i);
        buffer_destroy(slot->buf);
        slot->buf = nullptr;
        heap_buf_destroy(&slot->real_path);
        syntax_cache_destroy(slot->syntax);
        slot->syntax = nullptr;
        grammar_parse_destroy(slot->gparse);
        slot->gparse = nullptr;
        lsp_doc_destroy(&slot->lsp);
        words_destroy(&slot->words);
        gsign_slot_destroy(&slot->signs);
    }
    lsp_destroy(&ws->lsp);
    lsp_ui_destroy(&ws->lspui);
    comp_state_destroy(&ws->comp);
    langconf_destroy(ws->langconf);
    ws->langconf = nullptr;
    format_state_destroy(ws->fmtsave);
    ws->fmtsave = nullptr;
    jumps_destroy(&ws->jumps);
    grammar_registry_destroy(ws->grammars);
    ws->grammars = nullptr;
    job_cancel(ws);
    filter_destroy(ws);
    ginst_destroy(&ws->ginst);
    gsigns_destroy(&ws->gsigns);
    slab_destroy(ws->views);
    ws->views = nullptr;
    slab_destroy(ws->buffers);
    ws->buffers = nullptr;
    slab_destroy(ws->splits);
    ws->splits = nullptr;
    change_set_destroy(ws->changes);
    ws->changes = nullptr;
    picker_destroy(&ws->picker);
    tree_state_destroy(&ws->tree);
    mouse_state_destroy(&ws->mouse);
    theme_destroy(ws->theme);
    ws->theme = nullptr;
    heap_buf_destroy(&ws->job.search.hits);
    sel_set_destroy(ws->job.structural.src);
    ws->job.structural.src = nullptr;
    heap_buf_destroy(&ws->job.structural.hits);
    byte_buffer_destroy(ws->job.structural.text);
    ws->job.structural.text = nullptr;
    heap_buf_destroy(&ws->job.structural.tmpl);
    heap_buf_destroy(&ws->job.structural.slices);
    heap_buf_destroy(&ws->last_search.pattern);
    sel_set_destroy(ws->prompt.orig_sel);
    ws->prompt.orig_sel = nullptr;
    heap_buf_destroy(&ws->prompt.seed);
    heap_buf_destroy(&ws->prompt.cands);
    heap_buf_destroy(&ws->prompt.draft);
    heap_buf_destroy(&ws->prompt.text);
    for (uint32_t k = 0; k < PROMPT_HIST_COUNT; k += 1U) {
        for (uint32_t i = 0; i < PROMPT_HIST_CAP; i += 1U) {
            heap_buf_destroy(&ws->prompt_hist[k].entries[i]);
        }
    }
    heap_buf_destroy(&ws->scratch_buf);
    heap_buf_destroy(&ws->output);
    heap_buf_destroy(&ws->undo_steps);
    keymap_destroy(&ws->keymap);
    reg_destroy(&ws->regs);
}

static ExecStatus init_pools(Workspace* ws) {
    ExecStatus st = slab_create(
        allocator_heap(), (uint32_t)sizeof(BufferSlot), (uint32_t)alignof(BufferSlot),
        WS_INITIAL_POOL_CAP, &ws->buffers
    );
    if (st == STATUS_OK) {
        st = slab_create(
            allocator_heap(), (uint32_t)sizeof(View), (uint32_t)alignof(View), WS_INITIAL_POOL_CAP,
            &ws->views
        );
    }
    if (st == STATUS_OK) {
        st = slab_create(
            allocator_heap(), (uint32_t)sizeof(SplitNode), (uint32_t)alignof(SplitNode),
            WS_INITIAL_POOL_CAP, &ws->splits
        );
    }
    if (st != STATUS_OK) {
        slab_destroy(ws->views);
        ws->views = nullptr;
        slab_destroy(ws->buffers);
        ws->buffers = nullptr;
        slab_destroy(ws->splits);
        ws->splits = nullptr;
    }
    return st;
}

static ExecStatus open_first_view(Workspace* ws, BufferId buffer) {
    uint32_t view_idx = 0;
    SplitId leaf = SPLIT_NULL;
    ExecStatus st = slab_alloc(ws->views, &view_idx);
    if (st != STATUS_OK) {
        return st;
    }
    st = alloc_node(ws, &leaf);
    if (st != STATUS_OK) {
        slab_free(ws->views, view_idx);
        return st;
    }
    ViewId id = { .raw = view_idx };
    st = view_init_fresh(ws, ws_view(ws, id), buffer);
    if (st != STATUS_OK) {
        slab_free(ws->views, view_idx);
        slab_free(ws->splits, leaf.raw);
        return st;
    }
    ws_view(ws, id)->leaf = leaf;
    *node_at(ws, leaf) = (SplitNode){ .kind = SPLIT_LEAF, .view = id, .ratio = WS_RATIO_HALF };
    ws->root = leaf;
    ws->focus = id;
    return STATUS_OK;
}

WsOptions ws_options_default(void) {
    WsOptions options = {
        .layout = layout_config_default(),
        .ui = ui_options_default(),
        .undo_limit = UNDO_LIMIT_UNLIMITED,
        .filter_jobs = min_u32(proc_online_cpus(), FILTER_JOBS_MAX),
        .completion_delay_ms = 150,
        .completion_min_chars = 2,
        .expandtab = true,
        .auto_pairs = true,
        .auto_completion = true,
        .width_mode_overridden = false,
    };
    options.layout.relative_line_numbers = true;
    return options;
}

[[nodiscard]] ExecStatus ws_open(
    Workspace* ws,
    Arena* scratch,
    ByteSlice path,
    uint16_t rows,
    uint16_t cols
) {
    assert(ws != nullptr);
    *ws = (Workspace){ .rows = rows, .cols = cols };
    reg_init(&ws->regs);
    ws->grammars = nullptr;
    ginst_init(&ws->ginst);
    gsigns_init(&ws->gsigns);
    lsp_init(&ws->lsp);
    lsp_bridge_attach(ws);
    lsp_ui_init(&ws->lspui);
    comp_state_init(&ws->comp);
    ws->langconf = nullptr;
    ws->fmtsave = nullptr;
    jumps_init(&ws->jumps);
    heap_buf_init(&ws->undo_steps);
    heap_buf_init(&ws->output);
    heap_buf_init(&ws->scratch_buf);
    heap_buf_init(&ws->prompt.text);
    heap_buf_init(&ws->prompt.draft);
    ws->prompt.hist_cursor = -1;
    heap_buf_init(&ws->prompt.seed);
    heap_buf_init(&ws->prompt.cands);
    ws->prompt.orig_sel = nullptr;
    for (uint32_t k = 0; k < PROMPT_HIST_COUNT; k += 1U) {
        for (uint32_t i = 0; i < PROMPT_HIST_CAP; i += 1U) {
            heap_buf_init(&ws->prompt_hist[k].entries[i]);
        }
    }
    heap_buf_init(&ws->last_search.pattern);
    heap_buf_init(&ws->job.search.hits);
    ws->job.structural.src = nullptr;
    heap_buf_init(&ws->job.structural.hits);
    ws->job.structural.text = nullptr;
    heap_buf_init(&ws->job.structural.tmpl);
    heap_buf_init(&ws->job.structural.slices);
    ws->job_step_bytes = JOB_BYTES_UNLIMITED;
    ws->job_immediate_ns = DEFAULT_STEP_BUDGET_NS;
    ws->syntax_step_lines = SYNTAX_LINES_UNLIMITED;
    ws->syntax_render_ns = DEFAULT_STEP_BUDGET_NS / 2U;
    picker_init(&ws->picker);
    ws->tree = (TreeState){ 0 };
    ws->options = ws_options_default();
    ws->clock_minute = -1;
    ws->theme = nullptr;
    ws->reg = REG_DEFAULT;
    ExecStatus st = theme_create(allocator_heap(), &ws->theme);
    if (st == STATUS_OK) {
        st = tree_state_init(&ws->tree);
    }
    if (st == STATUS_OK) {
        st = mouse_state_init(&ws->mouse);
    }
    if (st == STATUS_OK) {
        st = change_set_create(allocator_heap(), &ws->changes);
    }
    if (st == STATUS_OK) {
        st = grammar_registry_create(allocator_heap(), &ws->grammars);
    }
    if (st == STATUS_OK) {
        st = langconf_create(allocator_heap(), &ws->langconf);
    }
    if (st == STATUS_OK) {
        st = format_state_create(allocator_heap(), &ws->fmtsave);
    }
    if (st == STATUS_OK) {
        st = byte_buffer_create(allocator_heap(), 0, &ws->job.structural.text);
    }
    if (st == STATUS_OK) {
        st = sel_set_create(allocator_heap(), &ws->prompt.orig_sel);
    }
    if (st == STATUS_OK) {
        st = sel_set_create(allocator_heap(), &ws->job.structural.src);
    }
    if (st == STATUS_OK) {
        st = keymap_init_default(&ws->keymap);
    }
    if (st == STATUS_OK) {
        st = init_pools(ws);
    }
    BufferId first = BUFFER_NULL;
    if (st == STATUS_OK) {
        st = path.len == 0 ? ws_new_scratch(ws, &first) : ws_open_file(ws, scratch, path, &first);
    }
    if (st == STATUS_OK) {
        st = open_first_view(ws, first);
    }
    if (st != STATUS_OK) {
        ws_destroy(ws);
        return st;
    }
    ws_relayout(ws);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ws_open_all(
    Workspace* ws,
    Arena* scratch,
    const ByteSlice* paths,
    uint32_t count,
    uint16_t rows,
    uint16_t cols
) {
    ExecStatus st = ws_open(ws, scratch, count > 0 ? paths[0] : slice_empty(), rows, cols);
    if (st != STATUS_OK) {
        return st;
    }
    for (uint32_t i = 1; i < count; i += 1U) {
        BufferId id = BUFFER_NULL;
        st = ws_open_file(ws, scratch, paths[i], &id);
        if (st != STATUS_OK) {
            ws_destroy(ws);
            return st;
        }
    }
    return STATUS_OK;
}
