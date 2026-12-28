/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "lsp/feature.h"

#include "buffer/buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "feature_internal.h"
#include "host_internal.h"
#include "json.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"
#include "lsp/ui.h"
#include "syntax/lex.h"

#include <assert.h>
#include <yyjson.h>

static constexpr u64 NS_PER_MS = 1000000ULL;
static constexpr u64 HINT_DEBOUNCE_MS = 150;
static constexpr u64 SYMBOL_DEBOUNCE_MS = 400;
static constexpr u64 SEM_DEBOUNCE_MS = 150;
static constexpr u32 SYMBOL_DEPTH_MAX = 16;
static constexpr u32 HINT_LABEL_CAP = LSP_HINT_TEXT_MAX + 8;

/**
 * resolve focused buffer server context silently when cap is supported.
 */
static bool overlay_ctx(Lsp* lsp, u32 capability, LspViewSnapshot* out_view, LfCtx* out) {
    if (!lsp->host.docs.focused_view(lsp->host.context, out_view)) {
        return false;
    }
    LspDoc* document = host_doc_of(lsp, out_view->buffer_id);
    LspServer* server = lsp_server_of(lsp, out_view->buffer_id);
    if (server == nullptr || document->state != LSP_DOC_OPEN) {
        return false;
    }
    if ((server->caps & capability) != capability) {
        return false;
    }
    *out = (LfCtx){
        .buffer_id = out_view->buffer_id,
        .doc = document,
        .srv = server,
        .srv_idx = static_cast(u32, document->server) - 1U,
        .head = 0,
    };
    return true;
}

/**
 * return whole milliseconds remaining until due relative to now.
 */
static u64 ms_until(u64 due, u64 now) {
    if (due > now) {
        return ((due - now) / NS_PER_MS) + 1U;
    }
    return 0;
}

/**
 * send a background overlay request without surfacing non-OOM failures.
 */
static ExecStatus send_quiet(LfSendSpec spec) {
    u64 id = spec.request->id;
    ExecStatus status = lsp_request_send(spec.lsp, spec.request);
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        return STATUS_OK;
    }
    *spec.slot = (LspInflight){
        .id = id,
        .buffer = spec.context->buffer_id,
        .kind = spec.kind,
    };
    return STATUS_OK;
}

/**
 * issue a textDocument/inlayHint request covering lines [lo, hi].
 */
static ExecStatus request_hints(Lsp* lsp, const LfCtx* context, u32 lo, u32 hi) {
    LspHints* hints = &context->doc->hints;
    LspUi* ui = host_ui(lsp);
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    lfeat_supersede(lsp, &ui->hint_req);
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = context,
        .kind = LSP_REQ_INLAY_HINT,
        .method = "textDocument/inlayHint",
        .data = lsp_pending_lines(lo, hi),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    yyjson_mut_doc* doc = request.json.doc;
    yyjson_mut_val* range = yyjson_mut_obj_add_obj(doc, params, "range");
    yyjson_mut_val* start = nullptr;
    yyjson_mut_val* end = nullptr;
    if (range != nullptr) {
        start = yyjson_mut_obj_add_obj(doc, range, "start");
        end = yyjson_mut_obj_add_obj(doc, range, "end");
    }
    if (start == nullptr || end == nullptr) {
        lsp_request_abort(lsp, &request);
        return STATUS_OK;
    }
    if (!yyjson_mut_obj_add_uint(doc, start, "line", lo)) {
        lsp_request_abort(lsp, &request);
        return STATUS_OK;
    }
    if (!yyjson_mut_obj_add_uint(doc, start, "character", 0)) {
        lsp_request_abort(lsp, &request);
        return STATUS_OK;
    }
    if (!yyjson_mut_obj_add_uint(doc, end, "line", hi)) {
        lsp_request_abort(lsp, &request);
        return STATUS_OK;
    }
    if (!yyjson_mut_obj_add_uint(doc, end, "character", 0)) {
        lsp_request_abort(lsp, &request);
        return STATUS_OK;
    }
    hints->stale = false;
    hints->have_range = true;
    hints->lo_line = lo;
    hints->hi_line = hi;
    LfSendSpec send = {
        .lsp = lsp,
        .context = context,
        .request = &request,
        .slot = &ui->hint_req,
        .kind = LSP_REQ_INLAY_HINT,
    };
    return send_quiet(send);
}

/**
 * arm or fire debounced inlay hint requests for the visible viewport.
 */
static ExecStatus tick_hints(Lsp* lsp, u64 now) {
    LspViewSnapshot view = { 0 };
    LfCtx context = { 0 };
    if (!overlay_ctx(lsp, LSP_CAP_INLAY_HINT, &view, &context)) {
        return STATUS_OK;
    }
    if (!view.show_inlay_hints) {
        return STATUS_OK;
    }
    const Buffer* backing = host_buf_of(lsp, context.buffer_id);
    u64 line = 0;
    u64 line_start = 0;
    if (buffer_line_at(backing, view.top_line_byte, &line, &line_start) != STATUS_OK) {
        return STATUS_OK;
    }
    u32 lo = narrow_u32(min_u64(line, UINT32_MAX - UINT16_MAX));
    u32 hi = lo + static_cast(u32, view.view_height) + 1U;
    LspHints* hints = &context.doc->hints;
    bool moved = !hints->have_range || hints->lo_line != lo;
    if (!moved && hints->hi_line != hi) {
        moved = true;
    }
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
    return request_hints(lsp, &context, lo, hi);
}

/**
 * arm or fire debounced document symbol requests for the focused buffer.
 */
static ExecStatus tick_symbols(Lsp* lsp, u64 now) {
    LspViewSnapshot view = { 0 };
    LfCtx context = { 0 };
    if (!overlay_ctx(lsp, LSP_CAP_DOCUMENT_SYMBOL, &view, &context)) {
        return STATUS_OK;
    }
    if (!view.show_powerline) {
        return STATUS_OK;
    }
    LspSymbols* symbols = &context.doc->symbols;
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
    LspUi* ui = host_ui(lsp);
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    lfeat_supersede(lsp, &ui->sym_req);
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = LSP_REQ_DOCUMENT_SYMBOL,
        .method = "textDocument/documentSymbol",
        .data = lsp_pending_none(),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    symbols->stale = false;
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = &ui->sym_req,
        .kind = LSP_REQ_DOCUMENT_SYMBOL,
    };
    return send_quiet(send);
}

/**
 * arm or fire debounced semantic token requests for the focused buffer.
 */
static ExecStatus tick_semantic_tokens(Lsp* lsp, u64 now) {
    LspViewSnapshot view = { 0 };
    LfCtx context = { 0 };
    if (!overlay_ctx(lsp, LSP_CAP_SEMANTIC_TOKENS, &view, &context)) {
        return STATUS_OK;
    }
    if (!view.show_semantic_tokens) {
        return STATUS_OK;
    }
    LspSemanticTokens* semantic = &context.doc->sem_tokens;
    if (!semantic->stale) {
        semantic->due_ns = 0;
        return STATUS_OK;
    }
    if (semantic->due_ns == 0) {
        semantic->due_ns = now + SEM_DEBOUNCE_MS * NS_PER_MS;
        return STATUS_OK;
    }
    if (now < semantic->due_ns) {
        return STATUS_OK;
    }
    semantic->due_ns = 0;
    LspUi* ui = host_ui(lsp);
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    lfeat_supersede(lsp, &ui->sem_req);
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = LSP_REQ_SEMANTIC_TOKENS,
        .method = "textDocument/semanticTokens/full",
        .data = lsp_pending_none(),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    semantic->stale = false;
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = &ui->sem_req,
        .kind = LSP_REQ_SEMANTIC_TOKENS,
    };
    return send_quiet(send);
}

/**
 * run debounced inlay hint, document symbol, and semantic token requests.
 */
ExecStatus lfeat_overlay_tick(Lsp* lsp) {
    assert(lsp != nullptr);
    u64 now = fs_monotonic_ns();
    TRY(tick_hints(lsp, now));
    TRY(tick_symbols(lsp, now));
    return tick_semantic_tokens(lsp, now);
}

/**
 * return milliseconds until the next overlay debounce expires, or -1 when idle.
 */
i32 lfeat_overlay_timeout_ms(const Lsp* lsp) {
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return -1;
    }
    const LspDoc* document = host_doc_of(lsp, view.buffer_id);
    u64 now = fs_monotonic_ns();
    u64 best = UINT64_MAX;
    if (document->hints.due_ns != 0) {
        best = min_u64(best, ms_until(document->hints.due_ns, now));
    }
    if (document->symbols.due_ns != 0) {
        best = min_u64(best, ms_until(document->symbols.due_ns, now));
    }
    if (document->sem_tokens.due_ns != 0) {
        best = min_u64(best, ms_until(document->sem_tokens.due_ns, now));
    }
    if (best == UINT64_MAX) {
        return -1;
    }
    return narrow_i32(min_u64(best, static_cast(u64, INT32_MAX)));
}

/**
 * append text bytes to a bounded inlay label buffer.
 */
static void label_append(u8* target, u32* length, ByteSlice text) {
    u32 room = HINT_LABEL_CAP - *length;
    u32 take = narrow_u32(min_u64(text.len, room));
    core_memcpy(target + *length, text.ptr, take);
    *length += take;
}

/**
 * map an LSP inlay hint kind integer to a layout virtual text style role.
 */
static LayoutVirtualStyle read_hint_style(yyjson_val* hint) {
    yyjson_val* value = lsp_json_get(hint, "kind");
    if (!yyjson_is_uint(value)) {
        return LAYOUT_VIRT_STYLE_DEFAULT;
    }
    u64 kind = yyjson_get_uint(value);
    if (kind == 1U) {
        return LAYOUT_VIRT_STYLE_TYPE;
    }
    if (kind == 2U) {
        return LAYOUT_VIRT_STYLE_PARAMETER;
    }
    return LAYOUT_VIRT_STYLE_DEFAULT;
}

/**
 * read an inlay hint label and any attached label-part locations.
 */
[[nodiscard]] static ExecStatus read_label(
    yyjson_val* hint,
    u64 byte_offset,
    LspHints* hints,
    u8* target,
    u32* out_length
) {
    u32 length = 0;
    if (yyjson_get_bool(lsp_json_get(hint, "paddingLeft"))) {
        label_append(target, &length, SLICE_LIT(" "));
    }
    yyjson_val* label = lsp_json_get(hint, "label");
    if (yyjson_is_str(label)) {
        label_append(target, &length, lsp_json_slice(label));
    } else if (yyjson_is_arr(label)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(label);
        yyjson_val* part = nullptr;
        while ((part = yyjson_arr_iter_next(&iter)) != nullptr) {
            label_append(target, &length, lsp_json_slice(lsp_json_get(part, "value")));
            yyjson_val* location = lsp_json_get(part, "location");
            yyjson_val* uri = lsp_json_get(location, "uri");
            LfRange range = { 0 };
            if (yyjson_is_str(uri) && lfeat_read_range(lsp_json_get(location, "range"), &range)) {
                TRY(lsp_hint_location_push(
                    hints, byte_offset, lsp_json_slice(uri), range.start.line, range.start.character
                ));
            }
        }
    }
    if (yyjson_get_bool(lsp_json_get(hint, "paddingRight"))) {
        label_append(target, &length, SLICE_LIT(" "));
    }
    *out_length = length;
    return STATUS_OK;
}

/**
 * extract a string or MarkupContent tooltip slice and literal flag from an inlay hint.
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
    *literal = slice_eq(kind, SLICE_LIT("plaintext"));
    return lsp_json_slice(value);
}

/**
 * append one decoded inlay hint item and its optional tooltip into document storage.
 */
static ExecStatus store_hint_item(LspDoc* document, LspEncoding encoding, yyjson_val* item) {
    LspPos point = { 0 };
    if (!lfeat_read_pos(lsp_json_get(item, "position"), &point)) {
        return STATUS_OK;
    }
    u64 byte_offset = lsp_mirror_byte_from_pos(&document->mirror, encoding, point);
    u8 label[HINT_LABEL_CAP];
    u32 length = 0;
    TRY(read_label(item, byte_offset, &document->hints, label, &length));
    if (length > 0) {
        TRY(lsp_hints_push_kind(
            &document->hints, byte_offset, slice_from_parts(label, length), read_hint_style(item)
        ));
    }
    bool literal = false;
    ByteSlice tooltip = read_tooltip(item, &literal);
    if (tooltip.len > 0) {
        TRY(lsp_hint_tooltip_push(&document->hints, byte_offset, tooltip, literal));
    }
    return STATUS_OK;
}

/**
 * replace cached inlay hints and tooltips for the response buffer.
 */
void lfeat_on_inlay_hints(
    Lsp* lsp,
    u32 server_index,
    const LspPending* pending,
    yyjson_val* result
) {
    static_cast(void, server_index);
    if (!host_is_live(lsp, pending->buffer)) {
        return;
    }
    LspDoc* document = host_doc_of(lsp, pending->buffer);
    LspServer* server = lsp_server_of(lsp, pending->buffer);
    if (server == nullptr) {
        return;
    }
    if (!lsp_response_current(lsp, pending)) {
        document->hints.stale = true;
        return;
    }
    lsp_hints_clear(&document->hints);
    document->hints.have_range = true;
    if (pending->data.kind != LSP_PENDING_LINE_RANGE) {
        return;
    }
    document->hints.lo_line = pending->data.value.lines.lo_line;
    document->hints.hi_line = pending->data.value.lines.hi_line;
    document->hints.stale = false;
    if (yyjson_is_arr(result)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(result);
        yyjson_val* item = nullptr;
        while (lsp_hints_count(&document->hints) < LSP_HINTS_MAX) {
            item = yyjson_arr_iter_next(&iter);
            if (item == nullptr) {
                break;
            }
            if (store_hint_item(document, server->enc, item) != STATUS_OK) {
                host_say(lsp, "out of memory");
                break;
            }
        }
    }
    lsp_hints_finish(&document->hints, &host_ui(lsp)->virt_epoch);
}

/**
 * replace cached document symbols for the response buffer.
 */
void lfeat_on_symbols(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result) {
    static_cast(void, server_index);
    if (!host_is_live(lsp, pending->buffer)) {
        return;
    }
    LspDoc* document = host_doc_of(lsp, pending->buffer);
    LspServer* server = lsp_server_of(lsp, pending->buffer);
    if (server == nullptr) {
        return;
    }
    if (!lsp_response_current(lsp, pending)) {
        document->symbols.stale = true;
        return;
    }
    lsp_symbols_clear(&document->symbols);
    document->symbols.stale = false;
    if (!yyjson_is_arr(result)) {
        return;
    }
    yyjson_arr_iter stack[SYMBOL_DEPTH_MAX];
    u32 top = 0;
    stack[0] = yyjson_arr_iter_with(result);
    while (lsp_symbols_count(&document->symbols) < LSP_SYMBOLS_MAX) {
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
        LfRange parsed = { 0 };
        ByteSlice name = lsp_json_slice(lsp_json_get(item, "name"));
        if (lfeat_read_range(range, &parsed) && name.len > 0) {
            u64 start = lsp_mirror_byte_from_pos(&document->mirror, server->enc, parsed.start);
            u64 end = lsp_mirror_byte_from_pos(&document->mirror, server->enc, parsed.end);
            if (lsp_symbols_push(&document->symbols, start, end, top, name) != STATUS_OK) {
                break;
            }
        }
        yyjson_val* kids = lsp_json_get(item, "children");
        if (yyjson_is_arr(kids) && yyjson_arr_size(kids) > 0) {
            if (top + 1U < SYMBOL_DEPTH_MAX) {
                top += 1U;
                stack[top] = yyjson_arr_iter_with(kids);
            }
        }
    }
}

/**
 * read the next 5-integer semantic token tuple from an array iterator.
 */
static bool next_sem_tuple(yyjson_arr_iter* iter, u32 values[4]) {
    yyjson_val* v0 = yyjson_arr_iter_next(iter);
    if (v0 == nullptr) {
        return false;
    }
    yyjson_val* v1 = yyjson_arr_iter_next(iter);
    yyjson_val* v2 = yyjson_arr_iter_next(iter);
    yyjson_val* v3 = yyjson_arr_iter_next(iter);
    yyjson_val* v4 = yyjson_arr_iter_next(iter);
    if (v1 == nullptr || v2 == nullptr) {
        return false;
    }
    if (v3 == nullptr || v4 == nullptr) {
        return false;
    }
    if (!lsp_json_u32(v0, &values[0]) || !lsp_json_u32(v1, &values[1])) {
        return false;
    }
    if (!lsp_json_u32(v2, &values[2]) || !lsp_json_u32(v3, &values[3])) {
        return false;
    }
    return yyjson_is_uint(v4);
}

/**
 * decode and replace cached semantic tokens for the response buffer.
 */
void lfeat_on_semantic_tokens(
    Lsp* lsp,
    u32 server_index,
    const LspPending* pending,
    yyjson_val* result
) {
    static_cast(void, server_index);
    if (!host_is_live(lsp, pending->buffer)) {
        return;
    }
    LspDoc* document = host_doc_of(lsp, pending->buffer);
    LspServer* server = lsp_server_of(lsp, pending->buffer);
    if (server == nullptr) {
        return;
    }
    if (!lsp_response_current(lsp, pending)) {
        document->sem_tokens.stale = true;
        return;
    }
    lsp_sem_clear(&document->sem_tokens);
    document->sem_tokens.stale = false;
    yyjson_val* data = lsp_json_get(result, "data");
    if (!yyjson_is_arr(data)) {
        return;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(data);
    u32 cur_line = 0;
    u32 cur_char = 0;
    u32 tuple[4];
    while (lsp_sem_count(&document->sem_tokens) < LSP_SEM_TOKENS_MAX) {
        if (!next_sem_tuple(&iter, tuple) || tuple[0] > UINT32_MAX - cur_line) {
            break;
        }
        cur_line += tuple[0];
        if (tuple[0] > 0) {
            cur_char = tuple[1];
        } else if (tuple[1] > UINT32_MAX - cur_char) {
            break;
        } else {
            cur_char += tuple[1];
        }
        if (tuple[2] == 0 || tuple[2] > UINT32_MAX - cur_char) {
            continue;
        }
        TokenKind kind = TOKEN_PLAIN;
        if (tuple[3] < server->sem_legend_len) {
            kind = static_cast(TokenKind, server->sem_legend[tuple[3]]);
        }
        if (kind == TOKEN_PLAIN) {
            continue;
        }
        LspPos start_pos = { .line = cur_line, .character = cur_char };
        LspPos end_pos = { .line = cur_line, .character = cur_char + tuple[2] };
        u64 start_byte = lsp_mirror_byte_from_pos(&document->mirror, server->enc, start_pos);
        u64 end_byte = lsp_mirror_byte_from_pos(&document->mirror, server->enc, end_pos);
        if (start_byte < end_byte) {
            if (lsp_sem_push(&document->sem_tokens, start_byte, end_byte, kind) != STATUS_OK) {
                break;
            }
        }
    }
}
