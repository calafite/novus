/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#include "lsp/feature.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "feature_internal.h"
#include "host_internal.h"
#include "json.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp/markup.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"
#include "lsp/ui.h"
#include "request.h"
#include "server.h"

#include <assert.h>
#include <yyjson.h>

static constexpr u32 HOVER_ARENA_BYTES = 1U << 18;

static const u8 HOVER_NEWLINES[] = { '\n', '\n' };
static const u8 HOVER_PLAIN[] = { 0, 0 };
static const u8 HOVER_MARKER[] = "[truncated]";
static constexpr u64 HOVER_MARKER_LEN = sizeof(HOVER_MARKER) - 1U;
static constexpr u64 HOVER_RESERVE = HOVER_MARKER_LEN + 2U;
static constexpr u64 FENCE_TILDES_MIN = 3;

/**
 * return the configured language name for server_index.
 */
ByteSlice lfeat_lang(const Lsp* lsp, u32 server_index) {
    const LspConfig* config = &lsp->configs[lsp->servers[server_index].config];
    return slice_from_parts(config->lang, config->lang_len);
}

/**
 * publish a language-prefixed status message for server_index.
 */
void lfeat_say(const Lsp* lsp, u32 server_index, const char* text) {
    HostMsgBuf message = { 0 };
    host_msg_append(&message, SLICE_LIT("lsp "));
    host_msg_append(&message, lfeat_lang(lsp, server_index));
    host_msg_append(&message, SLICE_LIT(": "));
    host_msg_append(&message, slice_from_cstr(text));
    host_msg_publish(lsp, &message);
}

/**
 * find an open buffer matching path verbatim or after symlink resolution.
 */
u32 lfeat_find_buffer(const Lsp* lsp, Arena* scratch, ByteSlice path) {
    return lsp->host.docs.find_buffer(lsp->host.context, scratch, path);
}

/**
 * publish a formatted JSON-RPC error message for server_index.
 */
void lfeat_report_error(const Lsp* lsp, u32 server_index, yyjson_val* error) {
    ByteSlice text = lsp_json_slice(lsp_json_get(error, "message"));
    u64 eol = text.len;
    static_cast(void, slice_find_byte(text, '\n', &eol));
    ByteSlice detail = SLICE_LIT("request failed");
    if (eol > 0) {
        detail = slice_take(text, eol);
    }
    HostMsgBuf message = { 0 };
    host_msg_append(&message, SLICE_LIT("lsp "));
    host_msg_append(&message, lfeat_lang(lsp, server_index));
    host_msg_append(&message, SLICE_LIT(" error: "));
    host_msg_append(&message, detail);
    host_msg_publish(lsp, &message);
}

/**
 * publish a message formed by concatenating head and tail.
 */
static void say_plain(const Lsp* lsp, const char* head, const char* tail) {
    HostMsgBuf message = { 0 };
    host_msg_append(&message, slice_from_cstr(head));
    host_msg_append(&message, slice_from_cstr(tail));
    host_msg_publish(lsp, &message);
}

/**
 * resolve the focused buffer's ready server and cursor offset, reporting why when unavailable.
 */
bool lfeat_context(Lsp* lsp, u32 caps, const char* what, LfCtx* out) {
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return false;
    }
    LspDoc* document = host_doc_of(lsp, view.buffer_id);
    LspServer* server = lsp_server_of(lsp, view.buffer_id);
    if (server == nullptr || document->state != LSP_DOC_OPEN) {
        if (document->server != 0) {
            host_say(lsp, "language server is not ready yet");
        } else {
            host_say(lsp, "no language server for this buffer");
        }
        return false;
    }
    if ((server->caps & caps) != caps) {
        say_plain(lsp, what, " is not supported by the server");
        return false;
    }
    *out = (LfCtx){
        .buffer_id = view.buffer_id,
        .doc = document,
        .srv = server,
        .srv_idx = static_cast(u32, document->server) - 1U,
        .head = view.cursor_offset,
    };
    return true;
}

/**
 * read a JSON {line, character} position object into out.
 */
bool lfeat_read_pos(yyjson_val* value, LspPos* out) {
    if (!yyjson_is_obj(value)) {
        return false;
    }
    if (!lsp_json_u32(lsp_json_get(value, "line"), &out->line)) {
        return false;
    }
    return lsp_json_u32(lsp_json_get(value, "character"), &out->character);
}

/**
 * read and order-check a JSON {start, end} range object into out.
 */
bool lfeat_read_range(yyjson_val* range, LfRange* out) {
    if (!yyjson_is_obj(range)) {
        return false;
    }
    if (!lfeat_read_pos(lsp_json_get(range, "start"), &out->start)) {
        return false;
    }
    if (!lfeat_read_pos(lsp_json_get(range, "end"), &out->end)) {
        return false;
    }
    if (out->start.line < out->end.line) {
        return true;
    }
    if (out->start.line > out->end.line) {
        return false;
    }
    return out->start.character <= out->end.character;
}

/**
 * encode a document byte offset as a JSON {line, character} object under key.
 */
[[nodiscard]] bool lfeat_add_position(
    LspRequest* request,
    yyjson_mut_val* object,
    const char* key,
    const LfCtx* context,
    u64 byte_offset
) {
    LspPos point = { 0 };
    if (!lsp_mirror_pos_from_byte(&context->doc->mirror, context->srv->enc, byte_offset, &point)) {
        return false;
    }
    yyjson_mut_val* entry = yyjson_mut_obj_add_obj(request->json.doc, object, key);
    if (entry == nullptr) {
        return false;
    }
    if (!yyjson_mut_obj_add_uint(request->json.doc, entry, "line", point.line)) {
        return false;
    }
    return yyjson_mut_obj_add_uint(request->json.doc, entry, "character", point.character);
}

/**
 * start a request with textDocument.uri populated, reporting any failure to the host.
 */
[[nodiscard]] bool lfeat_begin(LfBeginSpec spec, LspRequest* request, yyjson_mut_val** out_params) {
    LspRequestSpec req_spec = {
        .buffer_id = spec.context->buffer_id,
        .kind = spec.kind,
        .method = slice_from_cstr(spec.method),
        .data = spec.data,
    };
    ExecStatus status = lsp_request_begin(spec.lsp, req_spec, request, out_params);
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_BUSY) {
            host_say(spec.lsp, "language server has too many pending requests");
        } else {
            host_say(spec.lsp, "cannot send the request");
        }
        return false;
    }
    yyjson_mut_val* doc_obj =
        yyjson_mut_obj_add_obj(request->json.doc, *out_params, "textDocument");
    ByteSlice uri = byte_buffer_slice(spec.context->doc->uri);
    bool ok = false;
    if (doc_obj != nullptr) {
        ok = lsp_json_add_text(&request->json, doc_obj, "uri", uri) == STATUS_OK;
    }
    if (!ok) {
        lsp_request_abort(spec.lsp, request);
        host_say(spec.lsp, "out of memory");
        return false;
    }
    return true;
}

/**
 * queue a request and record it as the active inflight request when slot is non-null.
 */
[[nodiscard]] ExecStatus lfeat_send(LfSendSpec spec) {
    u64 id = spec.request->id;
    ExecStatus status = lsp_request_send(spec.lsp, spec.request);
    if (status != STATUS_OK) {
        host_say(spec.lsp, "cannot send the request");
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        return STATUS_OK;
    }
    if (spec.slot != nullptr) {
        *spec.slot = (LspInflight){
            .id = id,
            .buffer = spec.context->buffer_id,
            .kind = spec.kind,
        };
    }
    return STATUS_OK;
}

/**
 * cancel the request tracked by slot if still pending on its server, then clear slot.
 */
void lfeat_supersede(Lsp* lsp, LspInflight* slot) {
    if (slot->id == 0) {
        return;
    }
    if (host_is_live(lsp, slot->buffer)) {
        LspServer* server = lsp_server_of(lsp, slot->buffer);
        LspPending pending = { 0 };
        bool active = server != nullptr && lsp_server_find_pending(server, slot->id, &pending);
        if (active && pending.buffer == slot->buffer) {
            if (pending.kind == slot->kind) {
                static_cast(void, lsp_request_cancel(lsp, slot->buffer, slot->id));
            }
        }
    }
    slot->id = 0;
}

/**
 * return true when pending belongs to the focused buffer at its current cursor offset.
 */
bool lfeat_answer_in_place(const Lsp* lsp, const LspPending* pending) {
    if (!lsp_response_current(lsp, pending) || pending->data.kind != LSP_PENDING_CURSOR) {
        return false;
    }
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return false;
    }
    if (view.buffer_id != pending->buffer) {
        return false;
    }
    return view.cursor_offset == pending->data.value.cursor_offset;
}

/**
 * return true when the focused view displays buffer_id.
 */
bool lfeat_focus_is(const Lsp* lsp, u32 buffer_id) {
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return false;
    }
    return view.buffer_id == buffer_id;
}

/**
 * clear an inflight request slot when it matches the completed pending request.
 */
static void clear_slot(LspInflight* slot, const LspPending* pending) {
    if (slot->id == pending->id && slot->buffer == pending->buffer) {
        slot->id = 0;
    }
}

/**
 * return true when JSON-RPC errors for kind should not surface a status message.
 */
static bool is_quiet_error(LspReqKind kind) {
    switch (kind) {
    case LSP_REQ_COMPLETION:
    case LSP_REQ_SIGNATURE:
    case LSP_REQ_INLAY_HINT:
    case LSP_REQ_DOCUMENT_SYMBOL:
    case LSP_REQ_SEMANTIC_TOKENS:
        return true;
    case LSP_REQ_INITIALIZE:
    case LSP_REQ_SHUTDOWN:
    case LSP_REQ_HOVER:
    case LSP_REQ_DEFINITION:
    case LSP_REQ_DECLARATION:
    case LSP_REQ_TYPE_DEFINITION:
    case LSP_REQ_REFERENCES:
    case LSP_REQ_IMPLEMENTATION:
    case LSP_REQ_FORMATTING:
    case LSP_REQ_RENAME:
    case LSP_REQ_CODE_ACTION:
    case LSP_REQ_EXECUTE_COMMAND:
        return false;
    }
    return false;
}

/**
 * clear tracked slots and forward a response message to its matching feature handler.
 */
static bool dispatch_response(
    Lsp* lsp,
    u32 server_index,
    const LspPending* pending,
    yyjson_val* root
) {
    LspUi* ui = host_ui(lsp);
    clear_slot(&ui->hover_req, pending);
    clear_slot(&ui->nav_req, pending);
    clear_slot(&ui->comp_req, pending);
    clear_slot(&ui->sig_req, pending);
    clear_slot(&ui->hint_req, pending);
    clear_slot(&ui->sym_req, pending);
    clear_slot(&ui->sem_req, pending);
    yyjson_val* error = lsp_json_get(root, "error");
    if (error != nullptr) {
        if (!is_quiet_error(pending->kind)) {
            lfeat_report_error(lsp, server_index, error);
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
        lfeat_on_hover(lsp, server_index, pending, result);
        break;
    case LSP_REQ_DEFINITION:
    case LSP_REQ_DECLARATION:
    case LSP_REQ_TYPE_DEFINITION:
    case LSP_REQ_REFERENCES:
    case LSP_REQ_IMPLEMENTATION:
        lfeat_on_navigate(lsp, server_index, pending, result);
        break;
    case LSP_REQ_COMPLETION:
        lfeat_on_completion(lsp, server_index, pending, result);
        break;
    case LSP_REQ_SIGNATURE:
        lfeat_on_signature(lsp, server_index, pending, result);
        break;
    case LSP_REQ_FORMATTING:
        lfeat_on_format(lsp, server_index, pending, result);
        break;
    case LSP_REQ_RENAME:
        lfeat_on_rename(lsp, server_index, pending, result);
        break;
    case LSP_REQ_CODE_ACTION:
        lfeat_on_code_actions(lsp, server_index, pending, result);
        break;
    case LSP_REQ_EXECUTE_COMMAND:
        break;
    case LSP_REQ_INLAY_HINT:
        lfeat_on_inlay_hints(lsp, server_index, pending, result);
        break;
    case LSP_REQ_DOCUMENT_SYMBOL:
        lfeat_on_symbols(lsp, server_index, pending, result);
        break;
    case LSP_REQ_SEMANTIC_TOKENS:
        lfeat_on_semantic_tokens(lsp, server_index, pending, result);
        break;
    }
    return true;
}

/**
 * dispatch a JSON-RPC response message and notify format-on-save completion.
 */
void lfeat_on_response(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* root) {
    bool ok = dispatch_response(lsp, server_index, pending, root);
    if (pending->kind == LSP_REQ_FORMATTING) {
        ExecStatus status = STATUS_ERR_INVALID;
        if (ok) {
            status = STATUS_OK;
        }
        lsp->host.edits.on_format_done(lsp->host.context, pending->buffer, pending->id, status);
    }
}

/**
 * clear inflight feature state belonging to terminated server_index.
 */
void lfeat_server_gone(Lsp* lsp, u32 server_index) {
    LspUi* ui = host_ui(lsp);
    LspInflight* slots[] = {
        &ui->hover_req, &ui->nav_req, &ui->comp_req, &ui->sig_req,
        &ui->hint_req,  &ui->sym_req, &ui->sem_req,
    };
    u64 count = sizeof(slots) / sizeof(slots[0]);
    for (u64 index = 0; index < count; index += 1U) {
        if (slots[index]->id == 0 || !host_is_live(lsp, slots[index]->buffer)) {
            continue;
        }
        if (host_doc_of(lsp, slots[index]->buffer)->server == server_index + 1U) {
            slots[index]->id = 0;
        }
    }
    lsp_ui_close_signature(ui);
    lsp->host.ui.server_gone(lsp->host.context, server_index);
}

/**
 * append text bytes and matching style bytes into a hover accumulator.
 */
[[nodiscard]] static ExecStatus hover_push(
    LspHover* hover,
    const u8* text,
    const u8* styles,
    u64 length
) {
    if (length == 0) {
        return STATUS_OK;
    }
    TRY(byte_buffer_append(hover->text, slice_from_parts(text, length)));
    return byte_buffer_append(hover->styles, slice_from_parts(styles, length));
}

/**
 * append the italic truncation marker line once to a hover accumulator.
 */
[[nodiscard]] static ExecStatus append_marker(LspHover* hover) {
    if (hover->truncated) {
        return STATUS_OK;
    }
    hover->truncated = true;
    u8 styles[sizeof(HOVER_MARKER)];
    for (u64 index = 0; index < HOVER_MARKER_LEN; index += 1U) {
        styles[index] = MARKUP_ITALIC;
    }
    u64 gap = 0;
    if (byte_buffer_length(hover->text) > 0) {
        gap = 1U;
    }
    TRY(hover_push(hover, HOVER_NEWLINES, HOVER_PLAIN, gap));
    return hover_push(hover, HOVER_MARKER, styles, HOVER_MARKER_LEN);
}

/**
 * append rendered markup lines to hover, preserving space for the truncation marker.
 */
[[nodiscard]] static ExecStatus append_doc(LspHover* hover, const MarkupDoc* document) {
    ExecStatus status = STATUS_OK;
    bool cut = false;
    for (u32 index = 0; status == STATUS_OK && index < document->count; index += 1U) {
        const MarkupLine* line = &document->lines[index];
        u64 text_len = byte_buffer_length(hover->text);
        u64 gap = 0;
        if (text_len > 0) {
            gap = 1U;
            if (index == 0) {
                gap = 2U;
            }
        }
        if (text_len + gap + line->text.len + HOVER_RESERVE > LSP_HOVER_MAX_BYTES) {
            cut = true;
            break;
        }
        status = hover_push(hover, HOVER_NEWLINES, HOVER_PLAIN, gap);
        if (status == STATUS_OK) {
            status = hover_push(hover, line->text.ptr, line->styles.ptr, line->text.len);
        }
    }
    if (status == STATUS_OK) {
        if (cut || document->truncated) {
            status = append_marker(hover);
        }
    }
    return status;
}

/**
 * render one markdown or plaintext segment and append it to hover.
 */
[[nodiscard]] static ExecStatus append_markup(
    Allocator allocator,
    Arena* arena,
    LspHover* hover,
    ByteSlice text,
    bool literal
) {
    if (hover->truncated || text.len == 0) {
        return STATUS_OK;
    }
    u64 cur_len = byte_buffer_length(hover->text);
    if (cur_len + HOVER_RESERVE >= LSP_HOVER_MAX_BYTES) {
        return append_marker(hover);
    }
    ArenaMark mark = arena_mark(arena);
    MarkupOptions options = {
        .width = LSP_HOVER_WRAP_COLS,
        .max_lines = LSP_HOVER_MAX_LINES,
        .max_bytes = LSP_HOVER_MAX_BYTES - narrow_u32(cur_len) - narrow_u32(HOVER_RESERVE),
        .literal = literal,
    };
    MarkupDoc document = { 0 };
    ExecStatus status = markup_render(allocator, arena, text, options, &document);
    if (status == STATUS_OK) {
        status = append_doc(hover, &document);
    }
    arena_rewind(arena, mark);
    return status;
}

/**
 * return the length of the longest consecutive tilde run in text.
 */
static u64 tilde_run(ByteSlice text) {
    u64 best = 0;
    u64 run = 0;
    for (u64 index = 0; index < text.len; index += 1U) {
        if (text.ptr[index] == '~') {
            run += 1U;
        } else {
            run = 0;
        }
        if (run > best) {
            best = run;
        }
    }
    return best;
}

/**
 * wrap a legacy MarkedString code block in a tilde fence longer than any internal run.
 */
[[nodiscard]] static ExecStatus append_code(
    Allocator allocator,
    Arena* arena,
    LspHover* hover,
    ByteSlice code
) {
    u64 fence = max_u64(tilde_run(code) + 1U, FENCE_TILDES_MIN);
    u64 total = (2U * fence) + 2U + code.len;
    ArenaMark mark = arena_mark(arena);
    void* memory = nullptr;
    TRY(arena_alloc(arena, total, 1, &memory));
    u8* out = reinterpret_cast(u8*, memory);
    u64 cursor = 0;
    for (u64 index = 0; index < fence; index += 1U) {
        out[cursor + index] = '~';
    }
    cursor += fence;
    out[cursor] = '\n';
    cursor += 1U;
    if (code.len > 0) {
        core_memcpy(out + cursor, code.ptr, code.len);
        cursor += code.len;
    }
    out[cursor] = '\n';
    cursor += 1U;
    for (u64 index = 0; index < fence; index += 1U) {
        out[cursor + index] = '~';
    }
    ExecStatus status = append_markup(allocator, arena, hover, slice_from_parts(out, total), false);
    arena_rewind(arena, mark);
    return status;
}

/**
 * append one hover contents entry (string, legacy code object, or MarkupContent).
 */
[[nodiscard]] static ExecStatus append_content(
    Allocator allocator,
    Arena* arena,
    LspHover* hover,
    yyjson_val* value
) {
    if (yyjson_is_str(value)) {
        return append_markup(allocator, arena, hover, lsp_json_slice(value), false);
    }
    if (!yyjson_is_obj(value)) {
        return STATUS_OK;
    }
    ByteSlice text = lsp_json_slice(lsp_json_get(value, "value"));
    if (yyjson_is_str(lsp_json_get(value, "language"))) {
        return append_code(allocator, arena, hover, text);
    }
    ByteSlice kind = lsp_json_slice(lsp_json_get(value, "kind"));
    return append_markup(allocator, arena, hover, text, slice_eq(kind, SLICE_LIT("plaintext")));
}

/**
 * build styled hover text and styles from a hover response contents field.
 */
[[nodiscard]] static ExecStatus build_hover(
    Allocator allocator,
    yyjson_val* contents,
    LspHover* hover
) {
    Arena* arena = nullptr;
    TRY(arena_create(HOVER_ARENA_BYTES, &arena));
    ExecStatus status = STATUS_OK;
    if (yyjson_is_arr(contents)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(contents);
        yyjson_val* item = nullptr;
        while (status == STATUS_OK && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
            status = append_content(allocator, arena, hover, item);
        }
    } else {
        status = append_content(allocator, arena, hover, contents);
    }
    arena_destroy(arena);
    return status;
}

/**
 * publish a finished hover buffer through the host ui port and report empty results.
 */
static void present_hover(Lsp* lsp, LspHover* hover, ExecStatus status, const char* empty_msg) {
    if (status != STATUS_OK) {
        lsp->host.ui.show_hover(lsp->host.context, slice_empty(), slice_empty());
        host_say(lsp, "out of memory");
        return;
    }
    u64 len = byte_buffer_length(hover->text);
    const u8* data = byte_buffer_data(hover->text);
    while (len > 0 && data[len - 1U] == '\n') {
        len -= 1U;
    }
    if (hover->text != nullptr) {
        static_cast(void, byte_buffer_resize(hover->text, len));
        static_cast(void, byte_buffer_resize(hover->styles, len));
    }
    if (len == 0) {
        lsp->host.ui.show_hover(lsp->host.context, slice_empty(), slice_empty());
        if (empty_msg != nullptr) {
            host_say(lsp, empty_msg);
        }
        return;
    }
    lsp->host.ui.show_hover(
        lsp->host.context, byte_buffer_slice(hover->text), byte_buffer_slice(hover->styles)
    );
}

/**
 * render and display an inlay hint tooltip through the host hover popup.
 */
[[nodiscard]] static ExecStatus show_tooltip(Lsp* lsp, ByteSlice text, bool literal) {
    LspHover hover = { 0 };
    ExecStatus status = byte_buffer_create(lsp->allocator, 0, &hover.text);
    if (status == STATUS_OK) {
        status = byte_buffer_create(lsp->allocator, 0, &hover.styles);
    }
    Arena* arena = nullptr;
    if (status == STATUS_OK) {
        status = arena_create(HOVER_ARENA_BYTES, &arena);
    }
    if (status == STATUS_OK) {
        status = append_markup(lsp->allocator, arena, &hover, text, literal);
    }
    arena_destroy(arena);
    present_hover(lsp, &hover, status, nullptr);
    byte_buffer_destroy(hover.text);
    byte_buffer_destroy(hover.styles);
    return status;
}

/**
 * apply a hover response payload to the host hover popup.
 */
void lfeat_on_hover(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result) {
    static_cast(void, server_index);
    if (!lfeat_answer_in_place(lsp, pending)) {
        return;
    }
    LspHover hover = { 0 };
    ExecStatus status = byte_buffer_create(lsp->allocator, 0, &hover.text);
    if (status == STATUS_OK) {
        status = byte_buffer_create(lsp->allocator, 0, &hover.styles);
    }
    if (status == STATUS_OK) {
        status = build_hover(lsp->allocator, lsp_json_get(result, "contents"), &hover);
    }
    present_hover(lsp, &hover, status, "no hover information");
    byte_buffer_destroy(hover.text);
    byte_buffer_destroy(hover.styles);
}

/**
 * open an inlay tooltip at the cursor or send a textDocument/hover request.
 */
[[nodiscard]] ExecStatus lfeat_hover(Lsp* lsp) {
    LfCtx context = { 0 };
    if (!lfeat_context(lsp, 0, "hover", &context)) {
        return STATUS_OK;
    }
    LspUi* ui = host_ui(lsp);
    bool literal = false;
    ByteSlice tooltip = lsp_hint_tooltip_at(&context.doc->hints, context.head, &literal);
    if (tooltip.len > 0) {
        lfeat_supersede(lsp, &ui->hover_req);
        return show_tooltip(lsp, tooltip, literal);
    }
    if ((context.srv->caps & LSP_CAP_HOVER) == 0) {
        say_plain(lsp, "hover", " is not supported by the server");
        return STATUS_OK;
    }
    lfeat_supersede(lsp, &ui->hover_req);
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = LSP_REQ_HOVER,
        .method = "textDocument/hover",
        .data = lsp_pending_cursor(context.head),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    if (!lfeat_add_position(&request, params, "position", &context, context.head)) {
        lsp_request_abort(lsp, &request);
        host_say(lsp, "cursor has no position");
        return STATUS_OK;
    }
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = &ui->hover_req,
        .kind = LSP_REQ_HOVER,
    };
    return lfeat_send(send);
}
