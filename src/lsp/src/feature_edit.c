/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#include "lsp/feature.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "editor/msgbuf.h"
#include "editor/picker.h"
#include "editor/textedit.h"
#include "editor/words.h"
#include "editor/workspace.h"
#include "lsp/diag.h"
#include "feature_internal.h"
#include "lsp/json.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "server.h"
#include "lsp/ui.h"
#include "lsp/uri.h"
#include "selection/selection.h"
#include "text/grapheme.h"

#include <assert.h>
#include <stdint.h>
#include <yyjson.h>

constexpr uint32_t EDIT_DOCS_MAX = 256;
constexpr uint64_t EDIT_ARENA_BYTES = 1ULL << 16;
constexpr uint32_t ACTION_TITLE_MAX = 200;
constexpr uint64_t SPAN_PROBE_BYTES = 32;

typedef struct {
    HeapBuf path;
    BufferId buffer;
    uint64_t total;
    TextEditList list;
} EditDoc;

typedef struct {
    Workspace* ws;
    uint32_t srv_idx;
    Arena* arena;
    HeapBuf docs;
    HeapBuf* failure;
    LspMirror temp;
} EditCtx_;

static EditDoc* docs_at(const HeapBuf* docs) {
    return (EditDoc*)docs->data;
}

static uint64_t docs_count(const HeapBuf* docs) {
    return docs->len / (uint64_t)sizeof(EditDoc);
}

static ExecStatus fail(EditCtx_* ctx, const char* text) {
    ctx->failure->len = 0;
    ExecStatus st = heap_buf_append(ctx->failure, text, slice_from_cstr(text).len);
    return st == STATUS_OK ? STATUS_ERR_INVALID : st;
}

[[nodiscard]] ExecStatus lfeat_parse_text_edits(
    yyjson_val* array,
    const LspMirror* mirror,
    LspEncoding enc,
    TextEditList* out
) {
    if (!yyjson_is_arr(array)) {
        return STATUS_ERR_INVALID;
    }
    uint64_t lines = lsp_mirror_line_count(mirror);
    yyjson_arr_iter iter = yyjson_arr_iter_with(array);
    yyjson_val* item = nullptr;
    while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
        LfRange range = { 0 };
        yyjson_val* text = lsp_json_get(item, "newText");
        if (!lfeat_read_range(lsp_json_get(item, "range"), &range) || !yyjson_is_str(text)
            || range.end.line > lines) {
            return STATUS_ERR_INVALID;
        }
        uint64_t start = lsp_mirror_byte_from_pos(mirror, enc, range.start);
        uint64_t end = lsp_mirror_byte_from_pos(mirror, enc, range.end);
        ExecStatus st = tedit_push(out, start, end, lsp_json_slice(text), 0);
        if (st != STATUS_OK) {
            return st == STATUS_ERR_OOM ? st : STATUS_ERR_INVALID;
        }
    }
    return STATUS_OK;
}

static void edit_ctx_destroy(EditCtx_* ctx) {
    for (uint64_t i = 0; i < docs_count(&ctx->docs); i += 1U) {
        EditDoc* doc = &docs_at(&ctx->docs)[i];
        heap_buf_destroy(&doc->path);
        tedit_destroy(&doc->list);
    }
    heap_buf_destroy(&ctx->docs);
    lsp_mirror_destroy(&ctx->temp);
    arena_destroy(ctx->arena);
}

static EditDoc* find_edit_doc(EditCtx_* ctx, ByteSlice path) {
    for (uint64_t i = 0; i < docs_count(&ctx->docs); i += 1U) {
        EditDoc* doc = &docs_at(&ctx->docs)[i];
        if (slice_eq(slice_from_parts(doc->path.data, doc->path.len), path)) {
            return doc;
        }
    }
    return nullptr;
}

/*
 * The document text a server's ranges refer to, and the byte length of the text on disk or in
 * the buffer. The mirror is the server's own copy for a synced document, else a snapshot.
 */
static ExecStatus doc_text(EditCtx_* ctx, EditDoc* doc, ByteSlice path, const LspMirror** out) {
    if (!buffer_id_is_null(doc->buffer)) {
        const BufferSlot* slot = ws_buffer_const(ctx->ws, doc->buffer);
        doc->total = buffer_total_bytes(slot->buf);
        if (slot->lsp.state == LSP_DOC_OPEN && slot->lsp.server == ctx->srv_idx + 1U) {
            *out = &slot->lsp.mirror;
            return STATUS_OK;
        }
        ExecStatus st = lsp_mirror_load_buffer(&ctx->temp, slot->buf);
        *out = &ctx->temp;
        return st;
    }
    ArenaMark mark = arena_mark(ctx->arena);
    HeapBuf data = { 0 };
    heap_buf_init(&data);
    ExecStatus st = fs_read_file(ctx->arena, path, &data);
    if (st == STATUS_OK) {
        doc->total = data.len;
        st = lsp_mirror_set_text(&ctx->temp, slice_from_parts(data.data, data.len));
        *out = &ctx->temp;
    } else if (st != STATUS_ERR_OOM) {
        st = fail(ctx, "cannot read a file the edit changes");
    }
    heap_buf_destroy(&data);
    arena_rewind(ctx->arena, mark);
    return st;
}

static ExecStatus gather_doc(
    EditCtx_* ctx,
    yyjson_val* uri,
    yyjson_val* version,
    yyjson_val* edits
) {
    HeapBuf path = { 0 };
    heap_buf_init(&path);
    ExecStatus st = lsp_uri_to_path(lsp_json_slice(uri), &path);
    if (st == STATUS_ERR_INVALID) {
        heap_buf_destroy(&path);
        return fail(ctx, "an edit names a file that is not local");
    }
    ByteSlice path_slice = slice_from_parts(path.data, path.len);
    EditDoc* doc = st == STATUS_OK ? find_edit_doc(ctx, path_slice) : nullptr;
    if (st == STATUS_OK && doc == nullptr) {
        if (docs_count(&ctx->docs) >= EDIT_DOCS_MAX) {
            heap_buf_destroy(&path);
            return fail(ctx, "the edit changes too many files");
        }
        EditDoc fresh = { .buffer = lfeat_find_buffer(ctx->ws, ctx->arena, path_slice) };
        heap_buf_init(&fresh.path);
        tedit_init(&fresh.list);
        st = heap_buf_append(&fresh.path, path.data, path.len);
        if (st == STATUS_OK) {
            st = heap_buf_append(&ctx->docs, &fresh, (uint64_t)sizeof(fresh));
        }
        if (st != STATUS_OK) {
            heap_buf_destroy(&fresh.path);
            tedit_destroy(&fresh.list);
        } else {
            doc = &docs_at(&ctx->docs)[docs_count(&ctx->docs) - 1U];
        }
    }
    const LspMirror* mirror = nullptr;
    if (st == STATUS_OK && !buffer_id_is_null(doc->buffer)
        && ws_buffer_const(ctx->ws, doc->buffer)->group_open) {
        st = fail(ctx, "a file is being edited; leave insert mode first");
    }
    if (st == STATUS_OK) {
        st = doc_text(ctx, doc, slice_from_parts(doc->path.data, doc->path.len), &mirror);
    }
    uint32_t want = 0;
    if (st == STATUS_OK && version != nullptr && !yyjson_is_null(version)) {
        const LspDoc* ld = nullptr;
        if (!buffer_id_is_null(doc->buffer)) {
            ld = &ws_buffer_const(ctx->ws, doc->buffer)->lsp;
        }
        bool synced = ld != nullptr && ld->state == LSP_DOC_OPEN && ld->server == ctx->srv_idx + 1U;
        if (!lsp_json_u32(version, &want) || !synced || ld->version != want) {
            st = fail(ctx, "the edit is for another version of a document");
        }
    }
    if (st == STATUS_OK) {
        LspEncoding enc = ctx->ws->lsp.servers[ctx->srv_idx].enc;
        st = lfeat_parse_text_edits(edits, mirror, enc, &doc->list);
        if (st == STATUS_ERR_INVALID) {
            st = fail(ctx, "the edit has an invalid range");
        }
    }
    heap_buf_destroy(&path);
    return st;
}

static ExecStatus gather_changes(EditCtx_* ctx, yyjson_val* changes) {
    yyjson_obj_iter iter = yyjson_obj_iter_with(changes);
    yyjson_val* key = nullptr;
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && (key = yyjson_obj_iter_next(&iter)) != nullptr) {
        st = gather_doc(ctx, key, nullptr, yyjson_obj_iter_get_val(key));
    }
    return st;
}

static ExecStatus gather_document_changes(EditCtx_* ctx, yyjson_val* array) {
    yyjson_arr_iter iter = yyjson_arr_iter_with(array);
    yyjson_val* item = nullptr;
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
        yyjson_val* td = lsp_json_get(item, "textDocument");
        if (td == nullptr || lsp_json_get(item, "kind") != nullptr) {
            st = fail(ctx, "file operations (create, rename, delete) are not supported");
        } else {
            st = gather_doc(
                ctx, lsp_json_get(td, "uri"), lsp_json_get(td, "version"),
                lsp_json_get(item, "edits")
            );
        }
    }
    return st;
}

[[nodiscard]] ExecStatus lfeat_apply_workspace_edit(
    Workspace* ws,
    uint32_t srv_idx,
    yyjson_val* edit,
    LfEditStats* out_stats,
    HeapBuf* out_failure
) {
    *out_stats = (LfEditStats){ 0 };
    EditCtx_ ctx = { .ws = ws, .srv_idx = srv_idx, .failure = out_failure };
    heap_buf_init(&ctx.docs);
    lsp_mirror_init(&ctx.temp);
    ExecStatus st = arena_create(EDIT_ARENA_BYTES, &ctx.arena);
    if (st != STATUS_OK) {
        heap_buf_destroy(&ctx.docs);
        lsp_mirror_destroy(&ctx.temp);
        return st;
    }
    yyjson_val* doc_changes = lsp_json_get(edit, "documentChanges");
    yyjson_val* changes = lsp_json_get(edit, "changes");
    if (!yyjson_is_obj(edit)) {
        st = fail(&ctx, "the edit is malformed");
    } else if (yyjson_is_arr(doc_changes)) {
        st = gather_document_changes(&ctx, doc_changes);
    } else if (yyjson_is_obj(changes)) {
        st = gather_changes(&ctx, changes);
    }
    for (uint64_t i = 0; st == STATUS_OK && i < docs_count(&ctx.docs); i += 1U) {
        EditDoc* doc = &docs_at(&ctx.docs)[i];
        st = tedit_prepare(&doc->list, doc->total, true);
        if (st == STATUS_ERR_INVALID) {
            st = fail(&ctx, "the edit has overlapping or out-of-range edits");
        }
    }
    for (uint64_t i = 0; st == STATUS_OK && i < docs_count(&ctx.docs); i += 1U) {
        EditDoc* doc = &docs_at(&ctx.docs)[i];
        if (tedit_count(&doc->list) == 0) {
            continue;
        }
        if (buffer_id_is_null(doc->buffer)) {
            st = ws_open_file(
                ws, ctx.arena, slice_from_parts(doc->path.data, doc->path.len), &doc->buffer
            );
            if (st == STATUS_OK) {
                out_stats->opened += 1U;
            } else if (st != STATUS_ERR_OOM) {
                st = fail(&ctx, "cannot open a file the edit changes");
            }
        }
        if (st == STATUS_OK) {
            st = tedit_apply(ws, doc->buffer, &doc->list);
        }
        if (st == STATUS_OK) {
            out_stats->files += 1U;
            out_stats->edits += u32_from_u64(tedit_count(&doc->list));
        } else if (st == STATUS_ERR_INVALID) {
            st = fail(&ctx, "an edit no longer fits its file");
        }
    }
    edit_ctx_destroy(&ctx);
    return st;
}

static void report_edit(Workspace* ws, const char* what, const LfEditStats* stats) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr(what));
    msgbuf_append(&msg, slice_from_cstr(": "));
    msgbuf_append_u64(&msg, stats->files);
    msgbuf_append(&msg, slice_from_cstr(stats->files == 1U ? " file changed" : " files changed"));
    msgbuf_append(&msg, slice_from_cstr(" ("));
    msgbuf_append_u64(&msg, stats->edits);
    msgbuf_append(&msg, slice_from_cstr(stats->edits == 1U ? " edit)" : " edits)"));
    if (stats->files > 0) {
        msgbuf_append(&msg, slice_from_cstr(", unsaved"));
    }
    msgbuf_publish(ws, &msg);
}

static ExecStatus apply_and_report(
    Workspace* ws,
    uint32_t srv_idx,
    yyjson_val* edit,
    const char* what
) {
    LfEditStats stats = { 0 };
    HeapBuf failure = { 0 };
    heap_buf_init(&failure);
    ExecStatus st = lfeat_apply_workspace_edit(ws, srv_idx, edit, &stats, &failure);
    if (st == STATUS_OK) {
        report_edit(ws, what, &stats);
    } else if (st == STATUS_ERR_INVALID) {
        MsgBuf msg = { 0 };
        msgbuf_append(&msg, slice_from_cstr(what));
        msgbuf_append(&msg, slice_from_cstr(" aborted: "));
        msgbuf_append(&msg, slice_from_parts(failure.data, failure.len));
        msgbuf_publish(ws, &msg);
        st = STATUS_OK;
    }
    heap_buf_destroy(&failure);
    return st;
}

void lfeat_apply_edit_request(
    Workspace* ws,
    uint32_t srv_idx,
    yyjson_val* params,
    bool* out_applied,
    HeapBuf* reason
) {
    LfEditStats stats = { 0 };
    ExecStatus st =
        lfeat_apply_workspace_edit(ws, srv_idx, lsp_json_get(params, "edit"), &stats, reason);
    *out_applied = st == STATUS_OK;
    if (st == STATUS_OK) {
        report_edit(ws, "server edit", &stats);
    } else if (st == STATUS_ERR_OOM) {
        ws_set_message(ws, "out of memory");
    }
}

/* More than the single grapheme every cursor selects in normal mode. */
static bool selection_spans_text(const BufferSlot* slot, Selection sel) {
    uint64_t lo = min_u64(sel.head, sel.anchor);
    uint64_t hi = max_u64(sel.head, sel.anchor);
    uint8_t bytes[SPAN_PROBE_BYTES];
    uint64_t take = min_u64(hi - lo, SPAN_PROBE_BYTES);
    if (take == 0 || buffer_read(slot->buf, lo, take, bytes) != STATUS_OK) {
        return false;
    }
    return grapheme_next_break(slice_from_parts(bytes, take), 0) < hi - lo;
}

bool lfeat_can_format(Workspace* ws) {
    const LspServer* srv = lsp_server_of(ws, ws_focused_view_const(ws)->buffer);
    return srv != nullptr && ws_focused_buffer_const(ws)->lsp.state == LSP_DOC_OPEN
           && (srv->caps & LSP_CAP_FORMATTING) != 0;
}

void lfeat_format_cancel(Workspace* ws, BufferId buffer, uint64_t id) {
    LspServer* srv = lsp_server_of(ws, buffer);
    LspPending pending = { 0 };
    if (srv != nullptr && lsp_server_find_pending(srv, id, &pending)
        && pending.kind == LSP_REQ_FORMATTING) {
        (void)lsp_request_cancel(ws, buffer, id);
    }
}

[[nodiscard]] ExecStatus lfeat_format(Workspace* ws) {
    uint64_t id = 0;
    return lfeat_format_request(ws, &id);
}

[[nodiscard]] ExecStatus lfeat_format_request(Workspace* ws, uint64_t* out_id) {
    *out_id = 0;
    LfCtx ctx = { 0 };
    if (!lfeat_context(ws, LSP_CAP_FORMATTING, "formatting", &ctx)) {
        return STATUS_OK;
    }
    if (ws_focused_buffer(ws)->group_open) {
        ws_set_message(ws, "leave insert mode before formatting");
        return STATUS_OK;
    }
    const View* view = ws_focused_view_const(ws);
    Selection primary = sel_set_primary(view->sel);
    bool range = (ctx.srv->caps & LSP_CAP_RANGE_FORMATTING) != 0
                 && selection_spans_text(ws_buffer_const(ws, ctx.buffer), primary);
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    const char* method = range ? "textDocument/rangeFormatting" : "textDocument/formatting";
    if (!lfeat_begin(ws, &ctx, LSP_REQ_FORMATTING, method, lsp_pending_none(), &req, &params)) {
        return STATUS_OK;
    }
    const BufferSlot* fmt_slot = ws_buffer_const(ws, ctx.buffer);
    yyjson_mut_val* options = yyjson_mut_obj_add_obj(req.json.doc, params, "options");
    bool ok = options != nullptr
              && yyjson_mut_obj_add_uint(
                  req.json.doc, options, "tabSize",
                  ws_buffer_indent_width(ws, fmt_slot, ws_buffer_layout(ws, fmt_slot).tabstop)
              )
              && yyjson_mut_obj_add_bool(
                  req.json.doc, options, "insertSpaces", ws_buffer_expandtab(ws, fmt_slot)
              );
    if (ok && range) {
        yyjson_mut_val* r = yyjson_mut_obj_add_obj(req.json.doc, params, "range");
        ok = r != nullptr
             && lfeat_add_position(&req, r, "start", &ctx, min_u64(primary.head, primary.anchor))
             && lfeat_add_position(&req, r, "end", &ctx, max_u64(primary.head, primary.anchor));
    }
    if (!ok) {
        lsp_request_abort(ws, &req);
        ws_set_message(ws, "cannot build the request");
        return STATUS_OK;
    }
    uint64_t sent_id = req.id;
    ExecStatus sent = lfeat_send(ws, &ctx, &req, nullptr, LSP_REQ_FORMATTING);
    LspPending pending = { 0 };
    if (sent == STATUS_OK && lsp_server_find_pending(ctx.srv, sent_id, &pending)) {
        *out_id = sent_id;
    }
    return sent;
}

void lfeat_on_format(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    if (!lsp_response_current(ws, pending)) {
        ws_set_message(ws, "format discarded: the buffer changed meanwhile");
        return;
    }
    BufferId buffer = { .raw = pending->buffer };
    if (!yyjson_is_arr(result) || yyjson_arr_size(result) == 0) {
        ws_set_message(ws, "nothing to format");
        return;
    }
    const BufferSlot* slot = ws_buffer_const(ws, buffer);
    if (slot->group_open) {
        ws_set_message(ws, "format discarded: an edit is open");
        return;
    }
    TextEditList list = { 0 };
    tedit_init(&list);
    ExecStatus st =
        lfeat_parse_text_edits(result, &slot->lsp.mirror, ws->lsp.servers[srv_idx].enc, &list);
    if (st == STATUS_OK) {
        st = tedit_apply(ws, buffer, &list);
    }
    if (st == STATUS_ERR_OOM) {
        ws_set_message(ws, "out of memory");
    } else if (st == STATUS_ERR_INVALID) {
        ws_set_message(ws, "format rejected: the edits overlap or are out of range");
    } else {
        MsgBuf msg = { 0 };
        msgbuf_append(&msg, slice_from_cstr("formatted ("));
        msgbuf_append_u64(&msg, tedit_count(&list));
        msgbuf_append(&msg, slice_from_cstr(" edits)"));
        msgbuf_publish(ws, &msg);
    }
    tedit_destroy(&list);
}

[[nodiscard]] ExecStatus lfeat_rename(Workspace* ws, ByteSlice new_name) {
    LfCtx ctx = { 0 };
    if (!lfeat_context(ws, LSP_CAP_RENAME, "rename", &ctx)) {
        return STATUS_OK;
    }
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    if (!lfeat_begin(
            ws, &ctx, LSP_REQ_RENAME, "textDocument/rename", lsp_pending_cursor(ctx.head), &req,
            &params
        )) {
        return STATUS_OK;
    }
    if (!lfeat_add_position(&req, params, "position", &ctx, ctx.head)
        || lsp_json_obj_add_str(&req.json, params, "newName", new_name) != STATUS_OK) {
        lsp_request_abort(ws, &req);
        ws_set_message(ws, "cannot build the request");
        return STATUS_OK;
    }
    return lfeat_send(ws, &ctx, &req, nullptr, LSP_REQ_RENAME);
}

void lfeat_on_rename(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    if (!lsp_response_current(ws, pending)) {
        ws_set_message(ws, "rename discarded: the buffer changed meanwhile");
        return;
    }
    if (!yyjson_is_obj(result)) {
        ws_set_message(ws, "rename: nothing to rename here");
        return;
    }
    if (apply_and_report(ws, srv_idx, result, "rename") == STATUS_ERR_OOM) {
        ws_set_message(ws, "out of memory");
    }
}

[[nodiscard]] ExecStatus lfeat_rename_prompt(Workspace* ws) {
    LfCtx ctx = { 0 };
    if (!lfeat_context(ws, LSP_CAP_RENAME, "rename", &ctx)) {
        return STATUS_OK;
    }
    const BufferSlot* slot = ws_buffer_const(ws, ctx.buffer);
    uint8_t bytes[2U * 256U];
    uint64_t total = buffer_total_bytes(slot->buf);
    uint64_t from = ctx.head > 256U ? ctx.head - 256U : 0;
    uint64_t to = min_u64(total, ctx.head + 256U);
    ExecStatus st = buffer_read(slot->buf, from, to - from, bytes);
    if (st != STATUS_OK) {
        return st;
    }
    uint64_t at = ctx.head - from;
    uint64_t lo = at;
    uint64_t hi = at;
    while (lo > 0 && word_is_byte(bytes[lo - 1U])) {
        lo -= 1U;
    }
    while (hi < to - from && word_is_byte(bytes[hi])) {
        hi += 1U;
    }
    st = ex_prompt_open(ws, PROMPT_RENAME);
    if (st == STATUS_OK) {
        st = heap_buf_append(&ws->prompt.text, bytes + lo, hi - lo);
        ws->prompt.cursor = u32_from_u64(ws->prompt.text.len);
    }
    return st;
}

static void json_free(char* text) {
    const yyjson_alc* alc = lsp_json_alc();
    alc->free(alc->ctx, text);
}

static ExecStatus add_diagnostics(
    LfCtx* ctx,
    LspRequest* req,
    yyjson_mut_val* context,
    uint64_t lo,
    uint64_t hi
) {
    yyjson_mut_val* arr = yyjson_mut_obj_add_arr(req->json.doc, context, "diagnostics");
    const LspDiagSet* set = &ctx->doc->diags;
    const LspDiag* diags = lsp_diags_items(set);
    uint64_t count = lsp_diags_count(set);
    for (uint64_t i = 0; arr != nullptr && i < count; i += 1U) {
        const LspDiag* d = &diags[i];
        if (d->start > hi || lsp_diag_cover_end(d) < lo) {
            continue;
        }
        yyjson_mut_val* obj = yyjson_mut_arr_add_obj(req->json.doc, arr);
        yyjson_mut_val* range =
            obj == nullptr ? nullptr : yyjson_mut_obj_add_obj(req->json.doc, obj, "range");
        if (range == nullptr || !lfeat_add_position(req, range, "start", ctx, d->start)
            || !lfeat_add_position(req, range, "end", ctx, d->end)
            || !yyjson_mut_obj_add_uint(req->json.doc, obj, "severity", d->severity)) {
            return STATUS_ERR_INVALID;
        }
        ExecStatus st = lsp_json_obj_add_str(&req->json, obj, "message", lsp_diag_message(set, d));
        if (st != STATUS_OK) {
            return st;
        }
    }
    return arr == nullptr ? STATUS_ERR_OOM : STATUS_OK;
}

[[nodiscard]] ExecStatus lfeat_code_actions(Workspace* ws) {
    LfCtx ctx = { 0 };
    if (!lfeat_context(ws, LSP_CAP_CODE_ACTION, "code actions", &ctx)) {
        return STATUS_OK;
    }
    const View* view = ws_focused_view_const(ws);
    Selection primary = sel_set_primary(view->sel);
    uint64_t lo = min_u64(primary.head, primary.anchor);
    uint64_t hi = max_u64(primary.head, primary.anchor);
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    if (!lfeat_begin(
            ws, &ctx, LSP_REQ_CODE_ACTION, "textDocument/codeAction", lsp_pending_cursor(ctx.head),
            &req, &params
        )) {
        return STATUS_OK;
    }
    yyjson_mut_val* range = yyjson_mut_obj_add_obj(req.json.doc, params, "range");
    yyjson_mut_val* context = yyjson_mut_obj_add_obj(req.json.doc, params, "context");
    bool ok = range != nullptr && context != nullptr
              && lfeat_add_position(&req, range, "start", &ctx, lo)
              && lfeat_add_position(&req, range, "end", &ctx, hi)
              && add_diagnostics(&ctx, &req, context, lo, hi) == STATUS_OK;
    if (!ok) {
        lsp_request_abort(ws, &req);
        ws_set_message(ws, "cannot build the request");
        return STATUS_OK;
    }
    return lfeat_send(ws, &ctx, &req, nullptr, LSP_REQ_CODE_ACTION);
}

static ExecStatus keep_action(LspActions* acts, yyjson_val* action) {
    size_t len = 0;
    char* text = yyjson_val_write_opts(action, 0, lsp_json_alc(), &len, nullptr);
    if (text == nullptr) {
        return STATUS_ERR_OOM;
    }
    uint32_t span[2] = { u32_from_u64(acts->json.len), u32_from_u64(len) };
    ExecStatus st = heap_buf_append(&acts->json, text, len);
    if (st == STATUS_OK) {
        st = heap_buf_append(&acts->spans, span, (uint64_t)sizeof(span));
    }
    json_free(text);
    return st;
}

void lfeat_on_code_actions(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    (void)srv_idx;
    if (!lsp_response_current(ws, pending) || !lfeat_focus_is(ws, pending->buffer)) {
        return;
    }
    LspActions* acts = &ws->lspui.actions;
    acts->valid = false;
    acts->json.len = 0;
    acts->spans.len = 0;
    HeapBuf strings = { 0 };
    HeapBuf items = { 0 };
    heap_buf_init(&strings);
    heap_buf_init(&items);
    ExecStatus st = STATUS_OK;
    uint32_t kept = 0;
    yyjson_val* one = nullptr;
    yyjson_arr_iter iter = yyjson_arr_iter_with(result);
    while (st == STATUS_OK && yyjson_is_arr(result) && kept < LSP_ACTIONS_MAX
           && (one = yyjson_arr_iter_next(&iter)) != nullptr) {
        ByteSlice title = lsp_json_slice(lsp_json_get(one, "title"));
        if (title.len == 0 || lsp_json_get(one, "disabled") != nullptr) {
            continue;
        }
        st = keep_action(acts, one);
        if (st == STATUS_OK) {
            st = picker_list_push(
                &strings, &items, slice_take(title, ACTION_TITLE_MAX), slice_empty(), 0, kept
            );
            kept += 1U;
        }
    }
    if (st == STATUS_OK && kept == 0) {
        ws_set_message(ws, "no code actions");
    } else if (st == STATUS_OK) {
        acts->buffer = pending->buffer;
        acts->doc_version = pending->doc_version;
        acts->valid = true;
        st = picker_open_list(ws, PICKER_ACTIONS, &strings, &items);
    }
    if (st != STATUS_OK) {
        acts->valid = false;
        ws_set_message(ws, "out of memory");
    }
    heap_buf_destroy(&items);
    heap_buf_destroy(&strings);
}

static ExecStatus run_command(Workspace* ws, const LfCtx* ctx, yyjson_val* cmd) {
    ByteSlice name = lsp_json_slice(lsp_json_get(cmd, "command"));
    if (name.len == 0) {
        ws_set_message(ws, "code action has no command");
        return STATUS_OK;
    }
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    LspRequestSpec spec = {
        .buffer = ctx->buffer,
        .kind = LSP_REQ_EXECUTE_COMMAND,
        .method = SLICE_LIT("workspace/executeCommand"),
        .data = lsp_pending_none(),
    };
    ExecStatus st = lsp_request_begin(ws, spec, &req, &params);
    if (st != STATUS_OK) {
        ws_set_message(ws, "cannot send the command");
        return st == STATUS_ERR_OOM ? st : STATUS_OK;
    }
    st = lsp_json_obj_add_str(&req.json, params, "command", name);
    yyjson_val* args = lsp_json_get(cmd, "arguments");
    if (st == STATUS_OK && yyjson_is_arr(args)) {
        yyjson_mut_val* copy = yyjson_val_mut_copy(req.json.doc, args);
        st = copy != nullptr && yyjson_mut_obj_add_val(req.json.doc, params, "arguments", copy)
                 ? STATUS_OK
                 : STATUS_ERR_OOM;
    }
    if (st != STATUS_OK) {
        lsp_request_abort(ws, &req);
        return st;
    }
    return lfeat_send(ws, ctx, &req, nullptr, LSP_REQ_EXECUTE_COMMAND);
}

[[nodiscard]] ExecStatus lfeat_action_accept(Workspace* ws, uint64_t index) {
    LspActions* acts = &ws->lspui.actions;
    uint64_t count = acts->spans.len / (2U * sizeof(uint32_t));
    LfCtx ctx = { 0 };
    if (!acts->valid || index >= count
        || !lfeat_context(ws, LSP_CAP_CODE_ACTION, "code actions", &ctx)) {
        return STATUS_OK;
    }
    if (ctx.buffer.raw != acts->buffer || ctx.doc->version != acts->doc_version) {
        ws_set_message(ws, "code action discarded: the buffer changed meanwhile");
        return STATUS_OK;
    }
    const uint32_t* span = (const uint32_t*)acts->spans.data + (index * 2U);
    yyjson_read_err err = { 0 };
    char* copy = core_alloc(span[1] + 1U);
    if (copy == nullptr) {
        return STATUS_ERR_OOM;
    }
    core_memcpy(copy, acts->json.data + span[0], span[1]);
    yyjson_doc* doc = yyjson_read_opts(copy, span[1], 0, lsp_json_alc(), &err);
    core_free(copy);
    if (doc == nullptr) {
        ws_set_message(ws, "code action is malformed");
        return STATUS_OK;
    }
    yyjson_val* action = yyjson_doc_get_root(doc);
    yyjson_val* edit = lsp_json_get(action, "edit");
    yyjson_val* command = lsp_json_get(action, "command");
    ExecStatus st = STATUS_OK;
    if (edit == nullptr && command == nullptr) {
        ws_set_message(ws, "code action needs resolving, which is not supported");
    }
    if (edit != nullptr) {
        st = apply_and_report(ws, ctx.srv_idx, edit, "code action");
    }
    if (st == STATUS_OK && command != nullptr) {
        yyjson_val* cmd = yyjson_is_str(command) ? action : command;
        st = run_command(ws, &ctx, cmd);
    }
    yyjson_doc_free(doc);
    return st;
}
