/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-10
 */

#include "lsp/feature.h"

#include "config/config.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/complete.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"
#include "lsp/feature_internal.h"
#include "lsp/host.h"
#include "lsp/json.h"
#include "lsp/lsp.h"
#include "lsp/markup.h"
#include "lsp/mirror.h"
#include "lsp/request.h"
#include "lsp/server.h"
#include "lsp/ui.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>
#include <yyjson.h>

constexpr uint32_t HOVER_ARENA_BYTES = 1U << 16;

ByteSlice lfeat_lang(const Workspace* ws, uint32_t srv_idx) {
    const LspConfig* cfg = &ws->lsp.configs[ws->lsp.servers[srv_idx].config];
    return slice_from_parts(cfg->lang, cfg->lang_len);
}

void lfeat_say(Workspace* ws, uint32_t srv_idx, const char* text) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("lsp "));
    msgbuf_append(&msg, lfeat_lang(ws, srv_idx));
    msgbuf_append(&msg, slice_from_cstr(": "));
    msgbuf_append(&msg, slice_from_cstr(text));
    msgbuf_publish(ws, &msg);
}

BufferId lfeat_find_buffer(Workspace* ws, Arena* scratch, ByteSlice path) {
    BufferId found = ws_buffer_find_path(ws, path);
    if (!buffer_id_is_null(found)) {
        return found;
    }
    HeapBuf real = { 0 };
    heap_buf_init(&real);
    if (fs_resolve_target_path(scratch, path, &real) == STATUS_OK) {
        found = ws_buffer_find_path(ws, slice_from_parts(real.data, real.len));
    }
    heap_buf_destroy(&real);
    return found;
}

void lfeat_report_error(Workspace* ws, uint32_t srv_idx, yyjson_val* error) {
    ByteSlice text = lsp_json_slice(lsp_json_get(error, "message"));
    uint64_t eol = text.len;
    (void)slice_find_byte(text, '\n', &eol);
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("lsp "));
    msgbuf_append(&msg, lfeat_lang(ws, srv_idx));
    msgbuf_append(&msg, slice_from_cstr(" error: "));
    msgbuf_append(&msg, eol > 0 ? slice_take(text, eol) : slice_from_cstr("request failed"));
    msgbuf_publish(ws, &msg);
}

static void say_plain(Workspace* ws, const char* head, const char* tail) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr(head));
    msgbuf_append(&msg, slice_from_cstr(tail));
    msgbuf_publish(ws, &msg);
}

bool lfeat_context(Workspace* ws, uint32_t caps, const char* what, LfCtx* out) {
    View* view = ws_focused_view(ws);
    BufferId id = view->buffer;
    LspDoc* doc = &ws_buffer(ws, id)->lsp;
    LspServer* srv = lsp_server_of(ws, id);
    if (srv == nullptr || doc->state != LSP_DOC_OPEN) {
        ws_set_message(
            ws, doc->server != 0 ? "language server is not ready yet"
                                 : "no language server for this buffer"
        );
        return false;
    }
    if ((srv->caps & caps) != caps) {
        say_plain(ws, what, " is not supported by the server");
        return false;
    }
    *out = (LfCtx){
        .buffer = id,
        .doc = doc,
        .srv = srv,
        .srv_idx = (uint32_t)(doc->server - 1U),
        .head = sel_set_primary(&view->sel).head,
    };
    return true;
}

bool lfeat_read_pos(yyjson_val* pos, LspPos* out) {
    return yyjson_is_obj(pos) && lsp_json_u32(lsp_json_get(pos, "line"), &out->line)
           && lsp_json_u32(lsp_json_get(pos, "character"), &out->character);
}

bool lfeat_read_range(yyjson_val* range, LfRange* out) {
    if (!yyjson_is_obj(range) || !lfeat_read_pos(lsp_json_get(range, "start"), &out->start)
        || !lfeat_read_pos(lsp_json_get(range, "end"), &out->end)) {
        return false;
    }
    return out->start.line < out->end.line
           || (out->start.line == out->end.line && out->start.character <= out->end.character);
}

bool lfeat_add_position(
    LspRequest* req,
    yyjson_mut_val* obj,
    const char* key,
    const LfCtx* ctx,
    uint64_t byte
) {
    LspPos pos = { 0 };
    if (!lsp_mirror_pos_from_byte(&ctx->doc->mirror, ctx->srv->enc, byte, &pos)) {
        return false;
    }
    yyjson_mut_val* p = yyjson_mut_obj_add_obj(req->json.doc, obj, key);
    return p != nullptr && yyjson_mut_obj_add_uint(req->json.doc, p, "line", pos.line)
           && yyjson_mut_obj_add_uint(req->json.doc, p, "character", pos.character);
}

[[nodiscard]] bool lfeat_begin(
    Workspace* ws,
    const LfCtx* ctx,
    LspReqKind kind,
    const char* method,
    uint64_t aux,
    LspRequest* req,
    yyjson_mut_val** out_params
) {
    ExecStatus st =
        lsp_request_begin(ws, ctx->buffer, kind, slice_from_cstr(method), aux, req, out_params);
    if (st != STATUS_OK) {
        ws_set_message(
            ws, st == STATUS_ERR_BUSY ? "language server has too many pending requests"
                                      : "cannot send the request"
        );
        return false;
    }
    yyjson_mut_val* td = yyjson_mut_obj_add_obj(req->json.doc, *out_params, "textDocument");
    if (td == nullptr
        || lsp_json_obj_add_str(
               &req->json, td, "uri", slice_from_parts(ctx->doc->uri.data, ctx->doc->uri.len)
           ) != STATUS_OK) {
        lsp_request_abort(ws, req);
        ws_set_message(ws, "out of memory");
        return false;
    }
    return true;
}

[[nodiscard]] ExecStatus lfeat_send(
    Workspace* ws,
    const LfCtx* ctx,
    LspRequest* req,
    LspInflight* slot,
    LspReqKind kind
) {
    uint64_t id = req->id;
    ExecStatus st = lsp_request_send(ws, req);
    if (st != STATUS_OK) {
        ws_set_message(ws, "cannot send the request");
        return st == STATUS_ERR_OOM ? st : STATUS_OK;
    }
    if (slot != nullptr) {
        *slot = (LspInflight){ .id = id, .buffer = ctx->buffer.raw, .kind = kind };
    }
    return STATUS_OK;
}

void lfeat_supersede(Workspace* ws, LspInflight* slot) {
    if (slot->id == 0) {
        return;
    }
    BufferId buffer = { .raw = slot->buffer };
    if (slab_is_live(&ws->buffers, buffer.raw)) {
        LspServer* srv = lsp_server_of(ws, buffer);
        LspPending pending = { 0 };
        if (srv != nullptr && lsp_server_find_pending(srv, slot->id, &pending)
            && pending.buffer == slot->buffer && pending.kind == slot->kind) {
            (void)lsp_request_cancel(ws, buffer, slot->id);
        }
    }
    slot->id = 0;
}

bool lfeat_answer_in_place(const Workspace* ws, const LspPending* pending) {
    if (!lsp_response_current(ws, pending)) {
        return false;
    }
    const View* view = ws_focused_view_const(ws);
    return view->buffer.raw == pending->buffer && sel_set_primary(&view->sel).head == pending->aux;
}

bool lfeat_focus_is(const Workspace* ws, uint32_t buffer) {
    return ws_focused_view_const(ws)->buffer.raw == buffer;
}

static void clear_slot(LspInflight* slot, const LspPending* pending) {
    if (slot->id == pending->id && slot->buffer == pending->buffer) {
        slot->id = 0;
    }
}

static bool dispatch_response(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* root
) {
    LspUi* ui = &ws->lspui;
    clear_slot(&ui->hover_req, pending);
    clear_slot(&ui->nav_req, pending);
    clear_slot(&ui->comp_req, pending);
    clear_slot(&ui->sig_req, pending);
    clear_slot(&ui->hint_req, pending);
    clear_slot(&ui->sym_req, pending);
    clear_slot(&ui->sem_req, pending);
    yyjson_val* error = lsp_json_get(root, "error");
    if (error != nullptr) {
        bool quiet = pending->kind == LSP_REQ_COMPLETION || pending->kind == LSP_REQ_SIGNATURE
                     || pending->kind == LSP_REQ_INLAY_HINT
                     || pending->kind == LSP_REQ_DOCUMENT_SYMBOL
                     || pending->kind == LSP_REQ_SEMANTIC_TOKENS;
        if (!quiet) {
            lfeat_report_error(ws, srv_idx, error);
        }
        return false;
    }
    yyjson_val* result = lsp_json_get(root, "result");
    switch (pending->kind) {
    case LSP_REQ_INITIALIZE:
    case LSP_REQ_SHUTDOWN:
        assert(false);
        break;
    case LSP_REQ_HOVER:
        lfeat_on_hover(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_DEFINITION:
    case LSP_REQ_DECLARATION:
    case LSP_REQ_TYPE_DEFINITION:
    case LSP_REQ_REFERENCES:
    case LSP_REQ_IMPLEMENTATION:
        lfeat_on_navigate(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_COMPLETION:
        lfeat_on_completion(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_SIGNATURE:
        lfeat_on_signature(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_FORMATTING:
        lfeat_on_format(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_RENAME:
        lfeat_on_rename(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_CODE_ACTION:
        lfeat_on_code_actions(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_EXECUTE_COMMAND:
        break;
    case LSP_REQ_INLAY_HINT:
        lfeat_on_inlay_hints(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_DOCUMENT_SYMBOL:
        lfeat_on_symbols(ws, srv_idx, pending, result);
        break;
    case LSP_REQ_SEMANTIC_TOKENS:
        lfeat_on_semantic_tokens(ws, srv_idx, pending, result);
        break;
    }
    return true;
}

void lfeat_on_response(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* root
) {
    bool ok = dispatch_response(ws, srv_idx, pending, root);
    if (pending->kind == LSP_REQ_FORMATTING) {
        config_format_lsp_done(ws, pending->buffer, ok);
    }
}

void lfeat_server_gone(Workspace* ws, uint32_t srv_idx) {
    LspUi* ui = &ws->lspui;
    LspInflight* slots[] = {
        &ui->hover_req, &ui->nav_req, &ui->comp_req, &ui->sig_req,
        &ui->hint_req,  &ui->sym_req, &ui->sem_req,
    };
    for (uint32_t i = 0; i < sizeof(slots) / sizeof(slots[0]); i += 1U) {
        BufferId buffer = { .raw = slots[i]->buffer };
        if (slots[i]->id != 0 && slab_is_live(&ws->buffers, buffer.raw)
            && ws_buffer_const(ws, buffer)->lsp.server == srv_idx + 1U) {
            slots[i]->id = 0;
        }
    }
    comp_close(ws);
    lsp_ui_close_signature(ui);
    const FormatSave* save = &ws->fmtsave;
    BufferId waiting = { .raw = save->buffer };
    if (save->phase == FMTSAVE_WAITING && save->lsp_route && slab_is_live(&ws->buffers, waiting.raw)
        && ws_buffer_const(ws, waiting)->lsp.server == srv_idx + 1U) {
        config_format_lsp_done(ws, save->buffer, false);
    }
}

/* appends bytes and their style bytes to the hover. text and styles must have len bytes. */
static ExecStatus hover_push(
    LspHover* hover,
    const uint8_t* text,
    const uint8_t* styles,
    uint64_t len
) {
    ExecStatus st = heap_buf_append(&hover->text, text, len);
    if (st != STATUS_OK) {
        return st;
    }
    return heap_buf_append(&hover->styles, styles, len);
}

/*
 * appends the lines of doc to the hover, joined by newlines. content that follows earlier
 * content is set apart from it by one blank line.
 */
static ExecStatus append_doc(LspHover* hover, const MarkupDoc* doc) {
    static const uint8_t NEWLINES[] = { '\n', '\n' };
    static const uint8_t PLAIN[] = { 0, 0 };
    ExecStatus st = STATUS_OK;
    for (uint32_t i = 0; st == STATUS_OK && i < doc->count; i += 1U) {
        const MarkupLine* line = &doc->lines[i];
        if (hover->text.len > 0) {
            st = hover_push(hover, NEWLINES, PLAIN, i == 0 ? 2U : 1U);
        }
        if (st == STATUS_OK) {
            st = hover_push(hover, line->text.ptr, line->styles.ptr, line->text.len);
        }
    }
    return st;
}

/* renders one markdown or plain text value and appends it to the hover. */
static ExecStatus append_markup(Arena* arena, LspHover* hover, ByteSlice text, bool literal) {
    if (hover->text.len >= LSP_HOVER_MAX_BYTES) {
        return STATUS_OK;
    }
    ArenaMark mark = arena_mark(arena);
    MarkupOptions options = {
        .width = LSP_HOVER_WRAP_COLS,
        .max_lines = LSP_HOVER_MAX_LINES,
        .max_bytes = LSP_HOVER_MAX_BYTES - (uint32_t)hover->text.len,
        .literal = literal,
    };
    MarkupDoc doc = { 0 };
    ExecStatus st = markup_render(arena, text, options, &doc);
    if (st == STATUS_OK) {
        st = append_doc(hover, &doc);
    }
    arena_rewind(arena, mark);
    return st;
}

/* renders a legacy MarkedString code value by putting it in a fence that it cannot close. */
static ExecStatus append_code(Arena* arena, LspHover* hover, ByteSlice code) {
    static const uint8_t FENCE[] = "~~~~~~~~~~\n";
    constexpr uint64_t FENCE_LEN = sizeof(FENCE) - 1U;
    ArenaMark mark = arena_mark(arena);
    void* mem = nullptr;
    ExecStatus st = arena_alloc(arena, code.len + 2U * FENCE_LEN + 1U, 1, &mem);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* out = mem;
    core_memcpy(out, FENCE, FENCE_LEN);
    core_memcpy(out + FENCE_LEN, code.ptr, code.len);
    out[FENCE_LEN + code.len] = '\n';
    core_memcpy(out + FENCE_LEN + code.len + 1U, FENCE, FENCE_LEN);
    st = append_markup(arena, hover, slice_from_parts(out, code.len + 2U * FENCE_LEN + 1U), false);
    arena_rewind(arena, mark);
    return st;
}

static ExecStatus append_content(Arena* arena, LspHover* hover, yyjson_val* val) {
    if (yyjson_is_str(val)) {
        return append_markup(arena, hover, lsp_json_slice(val), false);
    }
    if (!yyjson_is_obj(val)) {
        return STATUS_OK;
    }
    ByteSlice value = lsp_json_slice(lsp_json_get(val, "value"));
    if (yyjson_is_str(lsp_json_get(val, "language"))) {
        return append_code(arena, hover, value);
    }
    ByteSlice kind = lsp_json_slice(lsp_json_get(val, "kind"));
    return append_markup(arena, hover, value, slice_eq(kind, slice_from_cstr("plaintext")));
}

/* builds the styled hover lines from the contents field of a hover result. */
static ExecStatus build_hover(yyjson_val* contents, LspHover* hover) {
    Arena arena = { 0 };
    ExecStatus st = arena_init(&arena, HOVER_ARENA_BYTES);
    if (st != STATUS_OK) {
        return st;
    }
    if (yyjson_is_arr(contents)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(contents);
        yyjson_val* item = nullptr;
        while (st == STATUS_OK && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
            st = append_content(&arena, hover, item);
        }
    } else {
        st = append_content(&arena, hover, contents);
    }
    arena_destroy(&arena);
    return st;
}

void lfeat_on_hover(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    if (!lfeat_answer_in_place(ws, pending)) {
        return;
    }
    LspHover* hover = &ws->lspui.hover;
    hover->text.len = 0;
    hover->styles.len = 0;
    ExecStatus st = build_hover(lsp_json_get(result, "contents"), hover);
    while (hover->text.len > 0 && hover->text.data[hover->text.len - 1U] == '\n') {
        hover->text.len -= 1U;
        hover->styles.len -= 1U;
    }
    if (st != STATUS_OK) {
        lsp_ui_close_hover(&ws->lspui);
        ws_set_message(ws, "out of memory");
        return;
    }
    if (hover->text.len == 0) {
        lsp_ui_close_hover(&ws->lspui);
        ws_set_message(ws, "no hover information");
        return;
    }
    hover->scroll = 0;
    hover->open = true;
    (void)srv_idx;
}

[[nodiscard]] ExecStatus lfeat_hover(Workspace* ws) {
    LfCtx ctx = { 0 };
    if (!lfeat_context(ws, LSP_CAP_HOVER, "hover", &ctx)) {
        return STATUS_OK;
    }
    lfeat_supersede(ws, &ws->lspui.hover_req);
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    if (!lfeat_begin(ws, &ctx, LSP_REQ_HOVER, "textDocument/hover", ctx.head, &req, &params)) {
        return STATUS_OK;
    }
    if (!lfeat_add_position(&req, params, "position", &ctx, ctx.head)) {
        lsp_request_abort(ws, &req);
        ws_set_message(ws, "cursor has no position");
        return STATUS_OK;
    }
    return lfeat_send(ws, &ctx, &req, &ws->lspui.hover_req, LSP_REQ_HOVER);
}
