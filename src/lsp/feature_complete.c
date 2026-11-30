#include "lsp/feature.h"

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/complete.h"
#include "editor/editor.h"
#include "editor/workspace.h"
#include "lsp/feature_internal.h"
#include "lsp/json.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/ui.h"
#include "selection/selection.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>
#include <yyjson.h>

constexpr uint32_t SNIPPET_DEPTH_MAX = 32;
constexpr uint32_t TRIGGER_KIND_INVOKED = 1;
constexpr uint32_t TRIGGER_KIND_CHARACTER = 2;
constexpr uint32_t TRIGGER_KIND_INCOMPLETE = 3;
constexpr uint32_t COMP_KIND_MAX = 25;

static bool is_digit(uint8_t ch) {
    return ch >= '0' && ch <= '9';
}

static bool is_name_start(uint8_t ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}

static bool is_name_char(uint8_t ch) {
    return is_name_start(ch) || is_digit(ch);
}

static ExecStatus put(HeapBuf* out, uint8_t ch) {
    return heap_buf_append(out, &ch, 1);
}

/* Reads "${" followed by a tabstop or variable head; returns how many bytes it consumed. */
static uint64_t snippet_open_brace(ByteSlice in, uint64_t at, bool* out_has_default) {
    uint64_t i = at + 2U;
    *out_has_default = false;
    if (i < in.len && is_digit(in.ptr[i])) {
        while (i < in.len && is_digit(in.ptr[i])) {
            i += 1U;
        }
    } else {
        while (i < in.len && is_name_char(in.ptr[i])) {
            i += 1U;
        }
    }
    if (i < in.len && in.ptr[i] == ':') {
        *out_has_default = true;
        return i + 1U - at;
    }
    return i - at;
}

/*
 * Reduces an LSP snippet to the text it inserts when every tabstop is dropped: placeholders
 * keep their default, a choice keeps its first entry, variables and bare tabstops vanish.
 */
static ExecStatus snippet_to_plain(ByteSlice in, HeapBuf* out) {
    uint32_t depth = 0;
    uint64_t i = 0;
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && i < in.len) {
        uint8_t ch = in.ptr[i];
        if (ch == '\\' && i + 1U < in.len
            && (in.ptr[i + 1U] == '$' || in.ptr[i + 1U] == '}' || in.ptr[i + 1U] == '\\')) {
            st = put(out, in.ptr[i + 1U]);
            i += 2U;
        } else if (ch == '}' && depth > 0) {
            depth -= 1U;
            i += 1U;
        } else if (ch == '$' && i + 1U < in.len && in.ptr[i + 1U] == '{') {
            bool has_default = false;
            uint64_t used = snippet_open_brace(in, i, &has_default);
            if (has_default && depth < SNIPPET_DEPTH_MAX) {
                depth += 1U;
                i += used;
            } else if (i + used < in.len && in.ptr[i + used] == '|') {
                i += used + 1U;
                while (st == STATUS_OK && i < in.len && in.ptr[i] != ',' && in.ptr[i] != '|') {
                    st = put(out, in.ptr[i]);
                    i += 1U;
                }
                while (i + 1U < in.len && !(in.ptr[i] == '|' && in.ptr[i + 1U] == '}')) {
                    i += 1U;
                }
                i = i + 2U <= in.len ? i + 2U : in.len;
            } else {
                i += used;
                while (i < in.len && in.ptr[i] != '}') {
                    i += 1U;
                }
                i = i < in.len ? i + 1U : in.len;
            }
        } else if (ch == '$' && i + 1U < in.len && is_digit(in.ptr[i + 1U])) {
            i += 1U;
            while (i < in.len && is_digit(in.ptr[i])) {
                i += 1U;
            }
        } else if (ch == '$' && i + 1U < in.len && is_name_start(in.ptr[i + 1U])) {
            i += 1U;
            while (i < in.len && is_name_char(in.ptr[i])) {
                i += 1U;
            }
        } else {
            st = put(out, ch);
            i += 1U;
        }
    }
    return st;
}

static bool is_trigger(const HeapBuf* triggers, uint32_t scalar) {
    uint8_t enc[4];
    uint8_t len = utf8_encode(scalar, enc);
    uint64_t off = 0;
    while (off < triggers->len) {
        uint64_t n = triggers->data[off];
        ByteSlice entry = slice_from_parts(triggers->data + off + 1U, n);
        if (n == len && slice_eq(entry, slice_from_parts(enc, len))) {
            return true;
        }
        off += n + 1U;
    }
    return false;
}

static ExecStatus comp_store(
    LspCompletion* comp, ByteSlice text, bool snippet, uint32_t* off, uint32_t* len
) {
    if (comp->strings.len + text.len > LSP_COMPLETION_MAX_STRING_BYTES) {
        return STATUS_ERR_OVERFLOW;
    }
    *off = u32_from_u64(comp->strings.len);
    ExecStatus st = snippet ? snippet_to_plain(text, &comp->strings)
                            : heap_buf_append(&comp->strings, text.ptr, text.len);
    *len = u32_from_u64(comp->strings.len - *off);
    return st;
}

static void comp_clear(LspCompletion* comp) {
    comp->strings.len = 0;
    comp->items.len = 0;
    comp->extras.len = 0;
    comp->matches.len = 0;
    comp->selected = 0;
    comp->scroll = 0;
}

typedef struct {
    const LspDoc* doc;
    LspEncoding enc;
    uint64_t head;
    uint64_t line_start;
    uint64_t line_end;
} CompReq;

static bool range_on_request_line(
    const CompReq* rq, yyjson_val* range, uint64_t* out_s, uint64_t* out_e
) {
    LfRange r = { 0 };
    if (!lfeat_read_range(range, &r) || r.start.line != r.end.line
        || r.start.line >= lsp_mirror_line_count(&rq->doc->mirror)) {
        return false;
    }
    uint64_t s = lsp_mirror_byte_from_pos(&rq->doc->mirror, rq->enc, r.start);
    uint64_t e = lsp_mirror_byte_from_pos(&rq->doc->mirror, rq->enc, r.end);
    if (s < rq->line_start || e > rq->line_end || s > rq->head || e < rq->head) {
        return false;
    }
    *out_s = s;
    *out_e = e;
    return true;
}

static ExecStatus add_extras(
    LspCompletion* comp,
    LspCompItem* item,
    yyjson_val* edits,
    const CompReq* rq
) {
    item->extra_off = u32_from_u64(comp->extras.len / (uint64_t)sizeof(LspCompExtra));
    if (!yyjson_is_arr(edits)) {
        return STATUS_OK;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(edits);
    yyjson_val* e = nullptr;
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && item->extra_count < LSP_COMPLETION_EXTRA_MAX
           && (e = yyjson_arr_iter_next(&iter)) != nullptr) {
        LfRange r = { 0 };
        if (!lfeat_read_range(lsp_json_get(e, "range"), &r)) {
            continue;
        }
        (void)rq;
        LspCompExtra extra = { .start = r.start, .end = r.end };
        st = comp_store(
            comp, lsp_json_slice(lsp_json_get(e, "newText")), false, &extra.text_off,
            &extra.text_len
        );
        if (st == STATUS_OK) {
            st = heap_buf_append(&comp->extras, &extra, (uint64_t)sizeof(extra));
            item->extra_count += 1U;
        }
    }
    return st;
}

static ExecStatus add_item(
    LspCompletion* comp, yyjson_val* in, const CompReq* rq, uint32_t word_back
) {
    ByteSlice label = lsp_json_slice(lsp_json_get(in, "label"));
    if (label.len == 0) {
        return STATUS_OK;
    }
    LspCompItem item = { .back = word_back };
    uint32_t kind = 0;
    if (lsp_json_u32(lsp_json_get(in, "kind"), &kind) && kind <= COMP_KIND_MAX) {
        item.kind = (uint8_t)kind;
    }
    uint32_t format = 0;
    bool snippet = lsp_json_u32(lsp_json_get(in, "insertTextFormat"), &format) && format == 2U;
    ExecStatus st = comp_store(comp, label, false, &item.label_off, &item.label_len);
    ByteSlice filter = lsp_json_slice(lsp_json_get(in, "filterText"));
    if (st == STATUS_OK) {
        st = filter.len > 0 ? comp_store(comp, filter, false, &item.filter_off, &item.filter_len)
                            : STATUS_OK;
        if (filter.len == 0) {
            item.filter_off = item.label_off;
            item.filter_len = item.label_len;
        }
    }
    ByteSlice detail = lsp_json_slice(lsp_json_get(in, "detail"));
    if (st == STATUS_OK) {
        st = comp_store(comp, slice_take(detail, 80), false, &item.detail_off, &item.detail_len);
    }
    yyjson_val* te = lsp_json_get(in, "textEdit");
    ByteSlice text = lsp_json_slice(lsp_json_get(in, "insertText"));
    if (text.len == 0) {
        text = label;
    }
    if (yyjson_is_obj(te)) {
        yyjson_val* range = lsp_json_get(te, "range");
        if (range == nullptr) {
            range = lsp_json_get(te, "insert");
        }
        uint64_t s = 0;
        uint64_t e = 0;
        if (range_on_request_line(rq, range, &s, &e)) {
            item.back = u32_from_u64(rq->head - s);
            item.fwd = u32_from_u64(e - rq->head);
            text = lsp_json_slice(lsp_json_get(te, "newText"));
        }
    }
    if (st == STATUS_OK) {
        st = comp_store(comp, text, snippet, &item.text_off, &item.text_len);
    }
    if (st == STATUS_OK) {
        st = add_extras(comp, &item, lsp_json_get(in, "additionalTextEdits"), rq);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&comp->items, &item, (uint64_t)sizeof(item));
    }
    return st;
}

void lfeat_on_completion(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    if (ws->mode != MODE_INSERT || !lfeat_answer_in_place(ws, pending)) {
        return;
    }
    LspCompletion* comp = &ws->lspui.comp;
    EditCtx ed = editor_focus(ws);
    CompCursor cur = { 0 };
    if (comp_cursor(&ed, &cur) != STATUS_OK) {
        return;
    }
    const LspDoc* doc = &ws_buffer_const(ws, ed.view->buffer)->lsp;
    CompReq rq = {
        .doc = doc,
        .enc = ws->lsp.servers[srv_idx].enc,
        .head = cur.head,
        .line_start = cur.line_start,
        .line_end = cur.line_end,
    };
    yyjson_val* list = result;
    bool incomplete = false;
    if (yyjson_is_obj(result)) {
        list = lsp_json_get(result, "items");
        incomplete = yyjson_get_bool(lsp_json_get(result, "isIncomplete"));
    }
    comp_clear(comp);
    ExecStatus st = STATUS_OK;
    if (yyjson_is_arr(list)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(list);
        yyjson_val* item = nullptr;
        while (st == STATUS_OK
               && comp->items.len / (uint64_t)sizeof(LspCompItem) < LSP_COMPLETION_MAX_ITEMS
               && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
            st = add_item(comp, item, &rq, cur.word_back);
        }
    }
    if (st != STATUS_OK) {
        comp_clear(comp);
        lsp_ui_close_completion(&ws->lspui);
        ws_set_message(
            ws, st == STATUS_ERR_OVERFLOW ? "completion list too large" : "out of memory"
        );
        return;
    }
    comp->buffer = ed.view->buffer.raw;
    comp->line_start = cur.line_start;
    comp->req_col = cur.col;
    comp->word_back = cur.word_back;
    comp->incomplete = incomplete;
    comp->open = true;
    if (comp_refilter(ws) != STATUS_OK) {
        lsp_ui_close_completion(&ws->lspui);
        return;
    }
    if (!comp->open && lsp_comp_item_count(comp) == 0 && ws->lspui.comp_manual) {
        ws_set_message(ws, "no completions");
    }
}

static ExecStatus request_completion(Workspace* ws, uint32_t trigger_kind, uint32_t scalar) {
    LfCtx ctx = { 0 };
    if (!lfeat_context(ws, LSP_CAP_COMPLETION, "completion", &ctx)) {
        return STATUS_OK;
    }
    lfeat_supersede(ws, &ws->lspui.comp_req);
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    if (!lfeat_begin(
            ws, &ctx, LSP_REQ_COMPLETION, "textDocument/completion", ctx.head, &req, &params
        )) {
        return STATUS_OK;
    }
    yyjson_mut_val* context = yyjson_mut_obj_add_obj(req.json.doc, params, "context");
    bool ok = lfeat_add_position(&req, params, "position", &ctx, ctx.head) && context != nullptr
        && yyjson_mut_obj_add_uint(req.json.doc, context, "triggerKind", trigger_kind);
    if (ok && trigger_kind == TRIGGER_KIND_CHARACTER) {
        uint8_t enc[4];
        uint8_t len = utf8_encode(scalar, enc);
        ok = lsp_json_obj_add_str(
                 &req.json, context, "triggerCharacter", slice_from_parts(enc, len)
             )
            == STATUS_OK;
    }
    if (!ok) {
        lsp_request_abort(ws, &req);
        ws_set_message(ws, "cannot build the request");
        return STATUS_OK;
    }
    ws->lspui.comp_manual = trigger_kind == TRIGGER_KIND_INVOKED;
    return lfeat_send(ws, &ctx, &req, &ws->lspui.comp_req, LSP_REQ_COMPLETION);
}

[[nodiscard]] ExecStatus lfeat_complete(Workspace* ws, bool manual) {
    if (ws->mode != MODE_INSERT) {
        return STATUS_OK;
    }
    return request_completion(ws, manual ? TRIGGER_KIND_INVOKED : TRIGGER_KIND_CHARACTER, 0);
}

/* The UTF-16 unit offset of a label offset in the signature text, for labelOffsetSupport. */
static uint32_t utf8_from_utf16_off(ByteSlice text, uint32_t units) {
    uint64_t pos = 0;
    uint32_t seen = 0;
    while (pos < text.len && seen < units) {
        TextToken tok = { 0 };
        if (!utf8_decode_next(text, pos, &tok)) {
            break;
        }
        seen += tok.codepoint >= 0x10000U ? 2U : 1U;
        pos += tok.byte_len;
    }
    return u32_from_u64(pos);
}

static void sig_highlight(
    LspSignature* sig, yyjson_val* label_obj, yyjson_val* param, ByteSlice label
) {
    yyjson_val* pl = lsp_json_get(param, "label");
    sig->hl_start = 0;
    sig->hl_end = 0;
    if (yyjson_is_arr(pl) && yyjson_arr_size(pl) == 2U) {
        uint32_t a = 0;
        uint32_t b = 0;
        if (lsp_json_u32(yyjson_arr_get(pl, 0), &a) && lsp_json_u32(yyjson_arr_get(pl, 1), &b)
            && a <= b) {
            sig->hl_start = utf8_from_utf16_off(label, a);
            sig->hl_end = utf8_from_utf16_off(label, b);
        }
    } else if (yyjson_is_str(pl)) {
        ByteSlice needle = lsp_json_slice(pl);
        for (uint64_t i = 0; needle.len > 0 && i + needle.len <= label.len; i += 1U) {
            if (slice_eq(slice_sub(label, i, i + needle.len), needle)) {
                sig->hl_start = u32_from_u64(i);
                sig->hl_end = u32_from_u64(i + needle.len);
                break;
            }
        }
    }
    (void)label_obj;
}

void lfeat_on_signature(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    (void)srv_idx;
    if (ws->mode != MODE_INSERT || !lsp_response_current(ws, pending)) {
        return;
    }
    LspSignature* sig = &ws->lspui.sig;
    yyjson_val* sigs = lsp_json_get(result, "signatures");
    uint32_t active = 0;
    if (!yyjson_is_arr(sigs) || yyjson_arr_size(sigs) == 0) {
        lsp_ui_close_signature(&ws->lspui);
        return;
    }
    if (!lsp_json_u32(lsp_json_get(result, "activeSignature"), &active)
        || active >= yyjson_arr_size(sigs)) {
        active = 0;
    }
    yyjson_val* one = yyjson_arr_get(sigs, active);
    ByteSlice label =
        slice_take(lsp_json_slice(lsp_json_get(one, "label")), LSP_SIGNATURE_MAX_BYTES);
    uint32_t param_idx = 0;
    if (!lsp_json_u32(lsp_json_get(one, "activeParameter"), &param_idx)
        && !lsp_json_u32(lsp_json_get(result, "activeParameter"), &param_idx)) {
        param_idx = UINT32_MAX;
    }
    sig->text.len = 0;
    if (label.len == 0 || heap_buf_append(&sig->text, label.ptr, label.len) != STATUS_OK) {
        lsp_ui_close_signature(&ws->lspui);
        return;
    }
    yyjson_val* params = lsp_json_get(one, "parameters");
    sig->hl_start = 0;
    sig->hl_end = 0;
    if (yyjson_is_arr(params) && param_idx < yyjson_arr_size(params)) {
        sig_highlight(sig, one, yyjson_arr_get(params, param_idx), label);
    }
    sig->open = true;
}

[[nodiscard]] ExecStatus lfeat_signature(Workspace* ws) {
    LfCtx ctx = { 0 };
    if (ws->mode != MODE_INSERT || !lfeat_context(ws, LSP_CAP_SIGNATURE, "signature help", &ctx)) {
        return STATUS_OK;
    }
    lfeat_supersede(ws, &ws->lspui.sig_req);
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    if (!lfeat_begin(
            ws, &ctx, LSP_REQ_SIGNATURE, "textDocument/signatureHelp", ctx.head, &req, &params
        )) {
        return STATUS_OK;
    }
    if (!lfeat_add_position(&req, params, "position", &ctx, ctx.head)) {
        lsp_request_abort(ws, &req);
        return STATUS_OK;
    }
    return lfeat_send(ws, &ctx, &req, &ws->lspui.sig_req, LSP_REQ_SIGNATURE);
}

[[nodiscard]] ExecStatus lfeat_text_typed(Workspace* ws, uint32_t scalar) {
    LspUi* ui = &ws->lspui;
    lfeat_supersede(ws, &ui->comp_req);
    lfeat_supersede(ws, &ui->sig_req);
    BufferId id = ws_focused_view_const(ws)->buffer;
    const LspDoc* doc = &ws_buffer_const(ws, id)->lsp;
    if (doc->server == 0) {
        return STATUS_OK;
    }
    const LspServer* srv = &ws->lsp.servers[doc->server - 1U];
    bool word = scalar < 0x80U ? comp_is_word_byte((uint8_t)scalar) : true;
    ExecStatus st = STATUS_OK;
    if (ui->comp.open) {
        if (!word) {
            lsp_ui_close_completion(ui);
        } else {
            st = comp_refilter(ws);
            if (st == STATUS_OK && ui->comp.open && ui->comp.incomplete) {
                st = request_completion(ws, TRIGGER_KIND_INCOMPLETE, 0);
            }
        }
    }
    if (st == STATUS_OK && !ui->comp.open && is_trigger(&srv->completion_triggers, scalar)) {
        st = request_completion(ws, TRIGGER_KIND_CHARACTER, scalar);
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (scalar == ')') {
        lsp_ui_close_signature(ui);
    } else if (is_trigger(&srv->signature_triggers, scalar)) {
        st = lfeat_signature(ws);
    }
    return st;
}

[[nodiscard]] ExecStatus lfeat_text_deleted(Workspace* ws) {
    LspUi* ui = &ws->lspui;
    lfeat_supersede(ws, &ui->comp_req);
    lfeat_supersede(ws, &ui->sig_req);
    if (ui->comp.open) {
        return comp_refilter(ws);
    }
    return STATUS_OK;
}
