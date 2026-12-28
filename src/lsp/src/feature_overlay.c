/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */

#include "lsp/feature.h"

#include "buffer/buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "feature_internal.h"
#include "lsp/host.h"
#include "lsp/json.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"
#include "lsp/ui.h"

#include <assert.h>
#include <stdint.h>
#include <yyjson.h>

constexpr uint64_t NS_PER_MS = 1000000ULL;
constexpr uint64_t HINT_DEBOUNCE_MS = 150;
constexpr uint64_t SYMBOL_DEBOUNCE_MS = 400;
constexpr uint64_t SEM_DEBOUNCE_MS = 150;
constexpr uint32_t SYMBOL_DEPTH_MAX = 16;
constexpr uint32_t HINT_LABEL_CAP = LSP_HINT_TEXT_MAX + 8;

static bool overlay_ctx(Workspace* ws, uint32_t cap, LfCtx* out) {
    View* view = ws_focused_view(ws);
    BufferId id = view->buffer;
    LspDoc* doc = &ws_buffer(ws, id)->lsp;
    LspServer* srv = lsp_server_of(ws, id);
    if (srv == nullptr || doc->state != LSP_DOC_OPEN || (srv->caps & cap) != cap) {
        return false;
    }
    *out = (LfCtx){
        .buffer = id,
        .doc = doc,
        .srv = srv,
        .srv_idx = (uint32_t)(doc->server - 1U),
        .head = 0,
    };
    return true;
}

static uint64_t ms_until(uint64_t due, uint64_t now) {
    return due > now ? (due - now) / NS_PER_MS + 1U : 0U;
}

static ExecStatus send_quiet(
    Workspace* ws,
    const LfCtx* ctx,
    LspRequest* req,
    LspInflight* slot,
    LspReqKind kind
) {
    uint64_t id = req->id;
    ExecStatus st = lsp_request_send(ws, req);
    if (st != STATUS_OK) {
        return st == STATUS_ERR_OOM ? st : STATUS_OK;
    }
    *slot = (LspInflight){ .id = id, .buffer = ctx->buffer.raw, .kind = kind };
    return STATUS_OK;
}

static ExecStatus request_hints(Workspace* ws, const LfCtx* ctx, uint32_t lo, uint32_t hi) {
    LspHints* hints = &ctx->doc->hints;
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    LspPendingData data = lsp_pending_lines(lo, hi);
    lfeat_supersede(ws, &ws->lspui.hint_req);
    if (!lfeat_begin(ws, ctx, LSP_REQ_INLAY_HINT, "textDocument/inlayHint", data, &req, &params)) {
        return STATUS_OK;
    }
    yyjson_mut_doc* d = req.json.doc;
    yyjson_mut_val* range = yyjson_mut_obj_add_obj(d, params, "range");
    yyjson_mut_val* start = range == nullptr ? nullptr : yyjson_mut_obj_add_obj(d, range, "start");
    yyjson_mut_val* end = range == nullptr ? nullptr : yyjson_mut_obj_add_obj(d, range, "end");
    if (start == nullptr || end == nullptr || !yyjson_mut_obj_add_uint(d, start, "line", lo)
        || !yyjson_mut_obj_add_uint(d, start, "character", 0)
        || !yyjson_mut_obj_add_uint(d, end, "line", hi)
        || !yyjson_mut_obj_add_uint(d, end, "character", 0)) {
        lsp_request_abort(ws, &req);
        return STATUS_OK;
    }
    hints->stale = false;
    hints->have_range = true;
    hints->lo_line = lo;
    hints->hi_line = hi;
    return send_quiet(ws, ctx, &req, &ws->lspui.hint_req, LSP_REQ_INLAY_HINT);
}

static ExecStatus tick_hints(Workspace* ws, uint64_t now) {
    LfCtx ctx = { 0 };
    if (!ws->options.ui.inlay_hints || !overlay_ctx(ws, LSP_CAP_INLAY_HINT, &ctx)) {
        return STATUS_OK;
    }
    const View* view = ws_focused_view_const(ws);
    const Buffer* buf = ws_buffer_const(ws, ctx.buffer)->buf;
    uint64_t line = 0;
    uint64_t line_start = 0;
    if (buffer_byte_to_line(buf, view->anchor.top_line_byte, &line, &line_start) != STATUS_OK) {
        return STATUS_OK;
    }
    uint32_t lo = u32_from_u64(min_u64(line, UINT32_MAX - UINT16_MAX));
    uint32_t hi = lo + (uint32_t)view->rect.h + 1U;
    LspHints* hints = &ctx.doc->hints;
    bool moved = !hints->have_range || hints->lo_line != lo || hints->hi_line != hi;
    if (!hints->stale && !moved) {
        hints->due_ns = 0;
        return STATUS_OK;
    }
    if (hints->due_ns == 0) {
        hints->due_ns = now + HINT_DEBOUNCE_MS * NS_PER_MS;
        return STATUS_OK;
    }
    if (now < hints->due_ns) {
        return STATUS_OK;
    }
    hints->due_ns = 0;
    return request_hints(ws, &ctx, lo, hi);
}

static ExecStatus tick_symbols(Workspace* ws, uint64_t now) {
    LfCtx ctx = { 0 };
    if (!ws->options.ui.powerline || !overlay_ctx(ws, LSP_CAP_DOCUMENT_SYMBOL, &ctx)) {
        return STATUS_OK;
    }
    LspSymbols* symbols = &ctx.doc->symbols;
    if (!symbols->stale) {
        symbols->due_ns = 0;
        return STATUS_OK;
    }
    if (symbols->due_ns == 0) {
        symbols->due_ns = now + SYMBOL_DEBOUNCE_MS * NS_PER_MS;
        return STATUS_OK;
    }
    if (now < symbols->due_ns) {
        return STATUS_OK;
    }
    symbols->due_ns = 0;
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    lfeat_supersede(ws, &ws->lspui.sym_req);
    if (!lfeat_begin(
            ws, &ctx, LSP_REQ_DOCUMENT_SYMBOL, "textDocument/documentSymbol", lsp_pending_none(),
            &req, &params
        )) {
        return STATUS_OK;
    }
    symbols->stale = false;
    return send_quiet(ws, &ctx, &req, &ws->lspui.sym_req, LSP_REQ_DOCUMENT_SYMBOL);
}

static ExecStatus tick_semantic_tokens(Workspace* ws, uint64_t now) {
    LfCtx ctx = { 0 };
    if (!ws->options.ui.semantic_tokens || !overlay_ctx(ws, LSP_CAP_SEMANTIC_TOKENS, &ctx)) {
        return STATUS_OK;
    }
    LspSemanticTokens* sem = &ctx.doc->sem_tokens;
    if (!sem->stale) {
        sem->due_ns = 0;
        return STATUS_OK;
    }
    if (sem->due_ns == 0) {
        sem->due_ns = now + SEM_DEBOUNCE_MS * NS_PER_MS;
        return STATUS_OK;
    }
    if (now < sem->due_ns) {
        return STATUS_OK;
    }
    sem->due_ns = 0;
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    lfeat_supersede(ws, &ws->lspui.sem_req);
    if (!lfeat_begin(
            ws, &ctx, LSP_REQ_SEMANTIC_TOKENS, "textDocument/semanticTokens/full",
            lsp_pending_none(), &req, &params
        )) {
        return STATUS_OK;
    }
    sem->stale = false;
    return send_quiet(ws, &ctx, &req, &ws->lspui.sem_req, LSP_REQ_SEMANTIC_TOKENS);
}

ExecStatus lfeat_overlay_tick(Workspace* ws) {
    assert(ws != nullptr);
    uint64_t now = fs_monotonic_ns();
    ExecStatus st = tick_hints(ws, now);
    if (st == STATUS_OK) {
        st = tick_symbols(ws, now);
    }
    if (st == STATUS_OK) {
        st = tick_semantic_tokens(ws, now);
    }
    return st;
}

int32_t lfeat_overlay_timeout_ms(const Workspace* ws) {
    const View* view = ws_focused_view_const(ws);
    const LspDoc* doc = &ws_buffer_const(ws, view->buffer)->lsp;
    uint64_t now = fs_monotonic_ns();
    uint64_t best = UINT64_MAX;
    if (doc->hints.due_ns != 0) {
        best = min_u64(best, ms_until(doc->hints.due_ns, now));
    }
    if (doc->symbols.due_ns != 0) {
        best = min_u64(best, ms_until(doc->symbols.due_ns, now));
    }
    if (doc->sem_tokens.due_ns != 0) {
        best = min_u64(best, ms_until(doc->sem_tokens.due_ns, now));
    }
    return best == UINT64_MAX ? -1 : i32_from_u64(min_u64(best, (uint64_t)INT32_MAX));
}

static void label_append(uint8_t* buf, uint32_t* len, ByteSlice text) {
    uint32_t room = HINT_LABEL_CAP - *len;
    uint32_t take = u32_from_u64(min_u64(text.len, room));
    core_memcpy(buf + *len, text.ptr, take);
    *len += take;
}

/*
 * maps a protocol hint kind to a layout role without inspecting label contents.
 *
 * only the standardized type and parameter values receive semantic styling; all other values use
 * the existing inlay color.
 */
static LayoutVirtualStyle read_hint_style(yyjson_val* hint) {
    yyjson_val* value = lsp_json_get(hint, "kind");
    if (!yyjson_is_uint(value)) {
        return LAYOUT_VIRT_STYLE_DEFAULT;
    }
    uint64_t kind = yyjson_get_uint(value);
    if (kind == 1U) {
        return LAYOUT_VIRT_STYLE_TYPE;
    }
    if (kind == 2U) {
        return LAYOUT_VIRT_STYLE_PARAMETER;
    }
    return LAYOUT_VIRT_STYLE_DEFAULT;
}

/*
 * reads and stores the protocol's string or label-parts content.
 *
 * editor commands are never interpreted. malformed locations are ignored, and allocation failure
 * is returned to the response handler.
 */
[[nodiscard]] static ExecStatus read_label(
    yyjson_val* hint,
    uint64_t byte,
    LspHints* hints,
    uint8_t* buf,
    uint32_t* out_len
) {
    uint32_t len = 0;
    if (yyjson_get_bool(lsp_json_get(hint, "paddingLeft"))) {
        label_append(buf, &len, slice_from_cstr(" "));
    }
    yyjson_val* label = lsp_json_get(hint, "label");
    if (yyjson_is_str(label)) {
        label_append(buf, &len, lsp_json_slice(label));
    } else if (yyjson_is_arr(label)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(label);
        yyjson_val* part = nullptr;
        while ((part = yyjson_arr_iter_next(&iter)) != nullptr) {
            label_append(buf, &len, lsp_json_slice(lsp_json_get(part, "value")));
            yyjson_val* location = lsp_json_get(part, "location");
            yyjson_val* uri = lsp_json_get(location, "uri");
            LfRange range = { 0 };
            if (yyjson_is_str(uri) && lfeat_read_range(lsp_json_get(location, "range"), &range)) {
                ExecStatus st = lsp_hint_location_push(
                    hints, byte, lsp_json_slice(uri), range.start.line, range.start.character
                );
                if (st != STATUS_OK) {
                    return st;
                }
            }
        }
    }
    if (yyjson_get_bool(lsp_json_get(hint, "paddingRight"))) {
        label_append(buf, &len, slice_from_cstr(" "));
    }
    *out_len = len;
    return STATUS_OK;
}

/*
 * reads the protocol's string or markup-content tooltip.
 *
 * markup content is copied as text and preserves plaintext formatting as a literal flag. malformed
 * or unsupported values are ignored.
 */
static ByteSlice read_tooltip(yyjson_val* hint, bool* literal) {
    yyjson_val* tooltip = lsp_json_get(hint, "tooltip");
    *literal = false;
    if (yyjson_is_str(tooltip)) {
        return lsp_json_slice(tooltip);
    }
    if (!yyjson_is_obj(tooltip)) {
        return slice_empty();
    }
    yyjson_val* value = lsp_json_get(tooltip, "value");
    if (!yyjson_is_str(value)) {
        return slice_empty();
    }
    ByteSlice kind = lsp_json_slice(lsp_json_get(tooltip, "kind"));
    *literal = slice_eq(kind, slice_from_cstr("plaintext"));
    return lsp_json_slice(value);
}

/*
 * replaces stored hints and tooltips with one current protocol response.
 *
 * positions are converted against the synchronized mirror, and label roles and text are copied into
 * document-owned storage before response memory expires. stale responses are ignored, and
 * allocation failures are reported through workspace status.
 */
void lfeat_on_inlay_hints(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    (void)srv_idx;
    BufferId id = { .raw = pending->buffer };
    if (!slab_is_live(ws->buffers, id.raw)) {
        return;
    }
    LspDoc* doc = &ws_buffer(ws, id)->lsp;
    LspServer* srv = lsp_server_of(ws, id);
    if (srv == nullptr) {
        return;
    }
    if (!lsp_response_current(ws, pending)) {
        doc->hints.stale = true;
        return;
    }
    lsp_hints_clear(&doc->hints);
    doc->hints.have_range = true;
    if (pending->data.kind != LSP_PENDING_LINE_RANGE) {
        return;
    }
    doc->hints.lo_line = pending->data.value.lines.lo_line;
    doc->hints.hi_line = pending->data.value.lines.hi_line;
    doc->hints.stale = false;
    if (yyjson_is_arr(result)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(result);
        yyjson_val* item = nullptr;
        while ((item = yyjson_arr_iter_next(&iter)) != nullptr
               && lsp_hints_count(&doc->hints) < LSP_HINTS_MAX) {
            LspPos pos = { 0 };
            if (!lfeat_read_pos(lsp_json_get(item, "position"), &pos)) {
                continue;
            }
            uint64_t byte = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, pos);
            uint8_t label[HINT_LABEL_CAP];
            uint32_t len = 0;
            if (read_label(item, byte, &doc->hints, label, &len) != STATUS_OK) {
                ws_set_message(ws, "out of memory");
                break;
            }
            if (len > 0
                && lsp_hints_push_kind(
                       &doc->hints, byte, slice_from_parts(label, len), read_hint_style(item)
                   ) != STATUS_OK) {
                ws_set_message(ws, "out of memory");
                break;
            }
            bool literal = false;
            ByteSlice tooltip = read_tooltip(item, &literal);
            if (tooltip.len > 0
                && lsp_hint_tooltip_push(&doc->hints, byte, tooltip, literal) != STATUS_OK) {
                ws_set_message(ws, "out of memory");
                break;
            }
        }
    }
    lsp_hints_finish(&doc->hints, &ws->lspui.virt_epoch);
}

void lfeat_on_symbols(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    (void)srv_idx;
    BufferId id = { .raw = pending->buffer };
    if (!slab_is_live(ws->buffers, id.raw)) {
        return;
    }
    LspDoc* doc = &ws_buffer(ws, id)->lsp;
    LspServer* srv = lsp_server_of(ws, id);
    if (srv == nullptr) {
        return;
    }
    if (!lsp_response_current(ws, pending)) {
        doc->symbols.stale = true;
        return;
    }
    lsp_symbols_clear(&doc->symbols);
    doc->symbols.stale = false;
    if (!yyjson_is_arr(result)) {
        return;
    }
    yyjson_arr_iter stack[SYMBOL_DEPTH_MAX];
    uint32_t top = 0;
    stack[0] = yyjson_arr_iter_with(result);
    while (lsp_symbols_count(&doc->symbols) < LSP_SYMBOLS_MAX) {
        yyjson_val* item = yyjson_arr_iter_next(&stack[top]);
        if (item == nullptr) {
            if (top == 0) {
                break;
            }
            top -= 1U;
            continue;
        }
        yyjson_val* range = lsp_json_get(item, "range");
        if (range == nullptr) {
            range = lsp_json_get(lsp_json_get(item, "location"), "range");
        }
        LfRange r = { 0 };
        ByteSlice name = lsp_json_slice(lsp_json_get(item, "name"));
        if (lfeat_read_range(range, &r) && name.len > 0) {
            uint64_t start = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, r.start);
            uint64_t end = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, r.end);
            if (lsp_symbols_push(&doc->symbols, start, end, top, name) != STATUS_OK) {
                break;
            }
        }
        yyjson_val* kids = lsp_json_get(item, "children");
        if (yyjson_is_arr(kids) && yyjson_arr_size(kids) > 0 && top + 1U < SYMBOL_DEPTH_MAX) {
            top += 1U;
            stack[top] = yyjson_arr_iter_with(kids);
        }
    }
}

void lfeat_on_semantic_tokens(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    (void)srv_idx;
    BufferId id = { .raw = pending->buffer };
    if (!slab_is_live(ws->buffers, id.raw)) {
        return;
    }
    LspDoc* doc = &ws_buffer(ws, id)->lsp;
    LspServer* srv = lsp_server_of(ws, id);
    if (srv == nullptr) {
        return;
    }
    if (!lsp_response_current(ws, pending)) {
        doc->sem_tokens.stale = true;
        return;
    }
    lsp_sem_clear(&doc->sem_tokens);
    doc->sem_tokens.stale = false;
    yyjson_val* data = lsp_json_get(result, "data");
    if (!yyjson_is_arr(data)) {
        return;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(data);
    uint32_t cur_line = 0;
    uint32_t cur_char = 0;
    while (lsp_sem_count(&doc->sem_tokens) < LSP_SEM_TOKENS_MAX) {
        yyjson_val* v0 = yyjson_arr_iter_next(&iter);
        yyjson_val* v1 = v0 != nullptr ? yyjson_arr_iter_next(&iter) : nullptr;
        yyjson_val* v2 = v1 != nullptr ? yyjson_arr_iter_next(&iter) : nullptr;
        yyjson_val* v3 = v2 != nullptr ? yyjson_arr_iter_next(&iter) : nullptr;
        yyjson_val* v4 = v3 != nullptr ? yyjson_arr_iter_next(&iter) : nullptr;
        if (v4 == nullptr) {
            break;
        }
        uint32_t delta_line = 0;
        uint32_t delta_start = 0;
        uint32_t length = 0;
        uint32_t tok_type = 0;
        if (!lsp_json_u32(v0, &delta_line) || !lsp_json_u32(v1, &delta_start)
            || !lsp_json_u32(v2, &length) || !lsp_json_u32(v3, &tok_type) || !yyjson_is_uint(v4)) {
            break;
        }
        uint64_t tok_mods = yyjson_get_uint(v4);
        (void)tok_mods;
        if (delta_line > UINT32_MAX - cur_line) {
            break;
        }
        cur_line += delta_line;
        if (delta_line > 0) {
            cur_char = delta_start;
        } else {
            if (delta_start > UINT32_MAX - cur_char) {
                break;
            }
            cur_char += delta_start;
        }
        if (length == 0 || length > UINT32_MAX - cur_char) {
            continue;
        }
        TokenKind kind =
            tok_type < srv->sem_legend_len ? (TokenKind)srv->sem_legend[tok_type] : TOKEN_PLAIN;
        if (kind == TOKEN_PLAIN) {
            continue;
        }
        LspPos start_pos = { .line = cur_line, .character = cur_char };
        LspPos end_pos = { .line = cur_line, .character = cur_char + length };
        uint64_t start_byte = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, start_pos);
        uint64_t end_byte = lsp_mirror_byte_from_pos(&doc->mirror, srv->enc, end_pos);
        if (start_byte < end_byte) {
            if (lsp_sem_push(&doc->sem_tokens, start_byte, end_byte, kind) != STATUS_OK) {
                break;
            }
        }
    }
}
