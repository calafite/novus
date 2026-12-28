/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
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
#include "feature_internal.h"
#include "lsp/host.h"
#include "lsp/json.h"
#include "lsp/lsp.h"
#include "lsp/markup.h"
#include "lsp/mirror.h"
#include "request.h"
#include "server.h"
#include "lsp/ui.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>
#include <yyjson.h>

constexpr uint32_t HOVER_ARENA_BYTES = 1U << 18;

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
        .head = sel_set_primary(view->sel).head,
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
    LspPendingData data,
    LspRequest* req,
    yyjson_mut_val** out_params
) {
    LspRequestSpec spec = {
        .buffer = ctx->buffer,
        .kind = kind,
        .method = slice_from_cstr(method),
        .data = data,
    };
    ExecStatus st = lsp_request_begin(ws, spec, req, out_params);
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
    if (slab_is_live(ws->buffers, buffer.raw)) {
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
    if (!lsp_response_current(ws, pending) || pending->data.kind != LSP_PENDING_CURSOR) {
        return false;
    }
    const View* view = ws_focused_view_const(ws);
    return view->buffer.raw == pending->buffer
           && sel_set_primary(view->sel).head == pending->data.value.cursor_offset;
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
        if (slots[i]->id != 0 && slab_is_live(ws->buffers, buffer.raw)
            && ws_buffer_const(ws, buffer)->lsp.server == srv_idx + 1U) {
            slots[i]->id = 0;
        }
    }
    comp_close(ws);
    lsp_ui_close_signature(ui);
    const FormatSave* save = &ws->fmtsave;
    BufferId waiting = { .raw = save->buffer };
    if (save->phase == FMTSAVE_WAITING && save->lsp_route && slab_is_live(ws->buffers, waiting.raw)
        && ws_buffer_const(ws, waiting)->lsp.server == srv_idx + 1U) {
        config_format_lsp_done(ws, save->buffer, false);
    }
}

/* separator bytes written between hover blocks and lines, and their plain styles. */
static const uint8_t HOVER_NEWLINES[] = { '\n', '\n' };
static const uint8_t HOVER_PLAIN[] = { 0, 0 };
static const uint8_t HOVER_MARKER[] = "[truncated]";
constexpr uint64_t HOVER_MARKER_LEN = sizeof(HOVER_MARKER) - 1U;
constexpr uint64_t HOVER_RESERVE = HOVER_MARKER_LEN + 2U;
constexpr uint64_t FENCE_TILDES_MIN = 3;

/*
 * appends bytes and their style bytes to the hover.
 *
 * text and styles must each hold len bytes. a zero len is a valid no-op.
 * failure: returns the allocation status and may leave the text and styles partly appended, so
 * the caller must drop the hover on failure.
 */
[[nodiscard]] static ExecStatus hover_push(
    LspHover* hover,
    const uint8_t* text,
    const uint8_t* styles,
    uint64_t len
) {
    if (len == 0) {
        return STATUS_OK;
    }
    ExecStatus st = heap_buf_append(&hover->text, text, len);
    if (st != STATUS_OK) {
        return st;
    }
    return heap_buf_append(&hover->styles, styles, len);
}

/*
 * appends the visible truncation marker as its own line, once per hover.
 *
 * the marker is italic so it reads as a note. room for it is always kept free by the callers.
 */
[[nodiscard]] static ExecStatus append_marker(LspHover* hover) {
    if (hover->truncated) {
        return STATUS_OK;
    }
    hover->truncated = true;
    uint8_t styles[sizeof(HOVER_MARKER)];
    for (uint64_t i = 0; i < HOVER_MARKER_LEN; i += 1U) {
        styles[i] = MARKUP_ITALIC;
    }
    uint64_t gap = hover->text.len > 0 ? 1U : 0U;
    ExecStatus st = hover_push(hover, HOVER_NEWLINES, HOVER_PLAIN, gap);
    if (st != STATUS_OK) {
        return st;
    }
    return hover_push(hover, HOVER_MARKER, styles, HOVER_MARKER_LEN);
}

/*
 * appends the lines of doc to the hover, joined by newlines.
 *
 * content that follows earlier content is set apart from it by one blank line. every byte, the
 * separators included, counts against the hover limit, and room for the truncation marker is
 * always kept. when a line does not fit or the doc was cut short the marker line is added and
 * the rest is dropped.
 * failure: returns the allocation status.
 */
[[nodiscard]] static ExecStatus append_doc(LspHover* hover, const MarkupDoc* doc) {
    ExecStatus st = STATUS_OK;
    bool cut = false;
    for (uint32_t i = 0; st == STATUS_OK && !cut && i < doc->count; i += 1U) {
        const MarkupLine* line = &doc->lines[i];
        uint64_t gap = 0;
        if (hover->text.len > 0) {
            gap = i == 0 ? 2U : 1U;
        }
        if (hover->text.len + gap + line->text.len + HOVER_RESERVE > LSP_HOVER_MAX_BYTES) {
            cut = true;
            break;
        }
        st = hover_push(hover, HOVER_NEWLINES, HOVER_PLAIN, gap);
        if (st == STATUS_OK) {
            st = hover_push(hover, line->text.ptr, line->styles.ptr, line->text.len);
        }
    }
    if (st == STATUS_OK && (cut || doc->truncated)) {
        st = append_marker(hover);
    }
    return st;
}

/*
 * renders one markdown or plain text value and appends it to the hover.
 *
 * the render budget leaves room for the truncation marker. once the hover is full, or already
 * marked, nothing more is added.
 */
[[nodiscard]] static ExecStatus append_markup(
    Arena* arena,
    LspHover* hover,
    ByteSlice text,
    bool literal
) {
    if (hover->truncated || text.len == 0) {
        return STATUS_OK;
    }
    if (hover->text.len + HOVER_RESERVE >= LSP_HOVER_MAX_BYTES) {
        return append_marker(hover);
    }
    ArenaMark mark = arena_mark(arena);
    MarkupOptions options = {
        .width = LSP_HOVER_WRAP_COLS,
        .max_lines = LSP_HOVER_MAX_LINES,
        .max_bytes = LSP_HOVER_MAX_BYTES - (uint32_t)hover->text.len - (uint32_t)HOVER_RESERVE,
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

/* length of the longest run of tildes in text. */
static uint64_t tilde_run(ByteSlice text) {
    uint64_t best = 0;
    uint64_t run = 0;
    for (uint64_t i = 0; i < text.len; i += 1U) {
        run = text.ptr[i] == '~' ? run + 1U : 0U;
        best = run > best ? run : best;
    }
    return best;
}

/*
 * renders a legacy MarkedString code value by putting it in a tilde fence that it cannot close.
 *
 * the fence is one tilde longer than the longest tilde run in the code, and at least three.
 * failure: returns the allocation status.
 */
[[nodiscard]] static ExecStatus append_code(Arena* arena, LspHover* hover, ByteSlice code) {
    uint64_t fence = tilde_run(code) + 1U;
    fence = fence < FENCE_TILDES_MIN ? FENCE_TILDES_MIN : fence;
    uint64_t total = (2U * fence) + 2U + code.len;
    ArenaMark mark = arena_mark(arena);
    void* mem = nullptr;
    ExecStatus st = arena_alloc(arena, total, 1, &mem);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* out = mem;
    uint64_t at = 0;
    for (uint64_t i = 0; i < fence; i += 1U) {
        out[at + i] = '~';
    }
    at += fence;
    out[at] = '\n';
    at += 1U;
    if (code.len > 0) {
        core_memcpy(out + at, code.ptr, code.len);
        at += code.len;
    }
    out[at] = '\n';
    at += 1U;
    for (uint64_t i = 0; i < fence; i += 1U) {
        out[at + i] = '~';
    }
    st = append_markup(arena, hover, slice_from_parts(out, total), false);
    arena_rewind(arena, mark);
    return st;
}

/*
 * appends one entry of a hover contents field: a markdown string, a legacy code object or a
 * markup content object. other values are ignored.
 * failure: returns the allocation status.
 */
[[nodiscard]] static ExecStatus append_content(Arena* arena, LspHover* hover, yyjson_val* val) {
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
[[nodiscard]] static ExecStatus build_hover(yyjson_val* contents, LspHover* hover) {
    Arena* arena = nullptr;
    ExecStatus st = arena_create(HOVER_ARENA_BYTES, &arena);
    if (st != STATUS_OK) {
        return st;
    }
    if (yyjson_is_arr(contents)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(contents);
        yyjson_val* item = nullptr;
        while (st == STATUS_OK && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
            st = append_content(arena, hover, item);
        }
    } else {
        st = append_content(arena, hover, contents);
    }
    arena_destroy(arena);
    return st;
}

/*
 * replaces the open popup with rendered owned tooltip text.
 *
 * the text is copied before rendering uses scratch arena memory. failure closes the old popup and
 * reports allocation failure; empty rendered content does not open a popup.
 */
[[nodiscard]] static ExecStatus show_tooltip(Workspace* ws, ByteSlice text, bool literal) {
    LspHover* hover = &ws->lspui.hover;
    hover->text.len = 0;
    hover->styles.len = 0;
    hover->truncated = false;
    Arena* arena = nullptr;
    ExecStatus st = arena_create(HOVER_ARENA_BYTES, &arena);
    if (st == STATUS_OK) {
        st = append_markup(arena, hover, text, literal);
    }
    arena_destroy(arena);
    if (st != STATUS_OK) {
        lsp_ui_close_hover(&ws->lspui);
        ws_set_message(ws, "out of memory");
        return st;
    }
    while (hover->text.len > 0 && hover->text.data[hover->text.len - 1U] == '\n') {
        hover->text.len -= 1U;
        hover->styles.len -= 1U;
    }
    if (hover->text.len == 0) {
        lsp_ui_close_hover(&ws->lspui);
        return STATUS_OK;
    }
    hover->scroll = 0;
    hover->open = true;
    return STATUS_OK;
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
    hover->truncated = false;
    ExecStatus st = build_hover(lsp_json_get(result, "contents"), hover);
    if (st != STATUS_OK) {
        lsp_ui_close_hover(&ws->lspui);
        ws_set_message(ws, "out of memory");
        return;
    }
    while (hover->text.len > 0 && hover->text.data[hover->text.len - 1U] == '\n') {
        hover->text.len -= 1U;
        hover->styles.len -= 1U;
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

/*
 * opens a tooltip at the exact cursor byte or sends the regular hover request.
 *
 * stored tooltip bytes belong to the current document response; a missing tooltip preserves the
 * existing server hover path. unsupported hover requests are reported without creating a request.
 */
[[nodiscard]] ExecStatus lfeat_hover(Workspace* ws) {
    LfCtx ctx = { 0 };
    if (!lfeat_context(ws, 0, "hover", &ctx)) {
        return STATUS_OK;
    }
    bool literal = false;
    ByteSlice tooltip = lsp_hint_tooltip_at(&ctx.doc->hints, ctx.head, &literal);
    if (tooltip.len > 0) {
        lfeat_supersede(ws, &ws->lspui.hover_req);
        return show_tooltip(ws, tooltip, literal);
    }
    if ((ctx.srv->caps & LSP_CAP_HOVER) == 0) {
        say_plain(ws, "hover", " is not supported by the server");
        return STATUS_OK;
    }
    lfeat_supersede(ws, &ws->lspui.hover_req);
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    if (!lfeat_begin(
            ws, &ctx, LSP_REQ_HOVER, "textDocument/hover", lsp_pending_cursor(ctx.head), &req,
            &params
        )) {
        return STATUS_OK;
    }
    if (!lfeat_add_position(&req, params, "position", &ctx, ctx.head)) {
        lsp_request_abort(ws, &req);
        ws_set_message(ws, "cursor has no position");
        return STATUS_OK;
    }
    return lfeat_send(ws, &ctx, &req, &ws->lspui.hover_req, LSP_REQ_HOVER);
}
