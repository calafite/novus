/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#include "lsp/feature.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "feature_internal.h"
#include "host_internal.h"
#include "json.h"
#include "lsp/diag.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/ui.h"
#include "server.h"
#include "text/grapheme.h"
#include "uri.h"

#include <stdlib.h>
#include <yyjson.h>

static constexpr u32 EDIT_DOCS_MAX = 256;
static constexpr u64 EDIT_ARENA_BYTES = 1ULL << 16;
static constexpr u32 ACTION_TITLE_MAX = 200;
static constexpr u64 SPAN_PROBE_BYTES = 32;
static constexpr u64 RENAME_SCAN_BYTES = 256;

typedef struct {
    ByteBuffer* path;
    ByteBuffer* edits;
    u32 buffer_id;
    u64 total;
} EditDoc;

typedef struct {
    Lsp* lsp;
    u32 srv_idx;
    Arena* arena;
    ByteBuffer* docs;
    ByteBuffer* failure;
    LspMirror temp;
} EditState;

/**
 * return true when byte is an identifier byte.
 */
static bool is_word_byte(u8 byte) {
    if (byte >= 'a' && byte <= 'z') {
        return true;
    }
    if (byte >= 'A' && byte <= 'Z') {
        return true;
    }
    if (byte >= '0' && byte <= '9') {
        return true;
    }
    return byte == '_' || byte >= 0x80U;
}

/**
 * return a mutable pointer to the EditDoc array in storage.
 */
static EditDoc* docs_at(ByteBuffer* storage) {
    return reinterpret_cast(EditDoc*, reinterpret_cast(void*, byte_buffer_mutable_data(storage)));
}

/**
 * return the number of EditDoc entries in storage.
 */
static u64 docs_count(const ByteBuffer* storage) {
    return byte_buffer_length(storage) / static_cast(u64, sizeof(EditDoc));
}

/**
 * return the number of LspTextEdit entries in storage.
 */
static u64 edits_count(const ByteBuffer* storage) {
    return byte_buffer_length(storage) / static_cast(u64, sizeof(LspTextEdit));
}

/**
 * record a human-readable failure reason and return STATUS_ERR_INVALID.
 */
static ExecStatus fail_edit(EditState* state, const char* text) {
    byte_buffer_clear(state->failure);
    ExecStatus status = byte_buffer_append(state->failure, slice_from_cstr(text));
    if (status == STATUS_OK) {
        return STATUS_ERR_INVALID;
    }
    return status;
}

/**
 * order two LspTextEdit records by starting offset then deletion length.
 */
static int compare_edits(const void* left, const void* right) {
    const LspTextEdit* a = reinterpret_cast(const LspTextEdit*, left);
    const LspTextEdit* b = reinterpret_cast(const LspTextEdit*, right);
    if (a->byte_offset < b->byte_offset) {
        return -1;
    }
    if (a->byte_offset > b->byte_offset) {
        return 1;
    }
    if (a->delete_len < b->delete_len) {
        return -1;
    }
    if (a->delete_len > b->delete_len) {
        return 1;
    }
    return 0;
}

/**
 * sort and verify that all edits stay inside total_bytes without overlapping.
 */
static bool validate_edits(ByteBuffer* storage, u64 total_bytes) {
    u64 count = edits_count(storage);
    if (count == 0) {
        return true;
    }
    LspTextEdit* items =
        reinterpret_cast(LspTextEdit*, reinterpret_cast(void*, byte_buffer_mutable_data(storage)));
    if (count > 1U) {
        qsort(items, static_cast(usize, count), sizeof(LspTextEdit), compare_edits);
    }
    u64 prev_end = 0;
    for (u64 index = 0; index < count; index += 1U) {
        u64 start = items[index].byte_offset;
        u64 del = items[index].delete_len;
        if (start > total_bytes || del > total_bytes - start) {
            return false;
        }
        if (index > 0 && start < prev_end) {
            return false;
        }
        prev_end = start + del;
    }
    return true;
}

/**
 * parse a JSON TextEdit array against mirror into a ByteBuffer of LspTextEdit entries.
 */
[[nodiscard]] ExecStatus lfeat_parse_text_edits(
    yyjson_val* array,
    const LspMirror* mirror,
    LspEncoding encoding,
    ByteBuffer* out_edits
) {
    if (!yyjson_is_arr(array)) {
        return STATUS_ERR_INVALID;
    }
    u64 lines = lsp_mirror_line_count(mirror);
    yyjson_arr_iter iter = yyjson_arr_iter_with(array);
    yyjson_val* item = nullptr;
    while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
        LfRange range = { 0 };
        yyjson_val* text = lsp_json_get(item, "newText");
        if (!lfeat_read_range(lsp_json_get(item, "range"), &range)) {
            return STATUS_ERR_INVALID;
        }
        if (!yyjson_is_str(text) || range.end.line > lines) {
            return STATUS_ERR_INVALID;
        }
        u64 start = lsp_mirror_byte_from_pos(mirror, encoding, range.start);
        u64 end = lsp_mirror_byte_from_pos(mirror, encoding, range.end);
        if (end < start) {
            return STATUS_ERR_INVALID;
        }
        LspTextEdit edit = {
            .byte_offset = start,
            .delete_len = end - start,
            .insert_text = lsp_json_slice(text),
        };
        TRY(byte_buffer_append(
            out_edits,
            slice_from_parts(reinterpret_cast(const u8*, &edit), static_cast(u64, sizeof(edit)))
        ));
    }
    return STATUS_OK;
}

/**
 * release all resources owned by a workspace edit accumulation state.
 */
static void edit_state_destroy(EditState* state) {
    u64 count = docs_count(state->docs);
    for (u64 index = 0; index < count; index += 1U) {
        EditDoc* doc = &docs_at(state->docs)[index];
        byte_buffer_destroy(doc->path);
        byte_buffer_destroy(doc->edits);
    }
    byte_buffer_destroy(state->docs);
    lsp_mirror_deinit(&state->temp);
    arena_destroy(state->arena);
}

/**
 * find an existing EditDoc entry matching path, or null.
 */
static EditDoc* find_edit_doc(EditState* state, ByteSlice path) {
    u64 count = docs_count(state->docs);
    for (u64 index = 0; index < count; index += 1U) {
        EditDoc* doc = &docs_at(state->docs)[index];
        if (slice_eq(byte_buffer_slice(doc->path), path)) {
            return doc;
        }
    }
    return nullptr;
}

/**
 * load the mirror and total byte length for doc from its synced buffer or disk file.
 */
static ExecStatus doc_text(
    EditState* state,
    EditDoc* entry,
    ByteSlice path,
    const LspMirror** out_mirror
) {
    if (entry->buffer_id != 0) {
        const Buffer* backing = host_buf_of(state->lsp, entry->buffer_id);
        const LspDoc* lsp_doc = host_doc_of(state->lsp, entry->buffer_id);
        entry->total = buffer_total_bytes(backing);
        if (lsp_doc->state == LSP_DOC_OPEN && lsp_doc->server == state->srv_idx + 1U) {
            *out_mirror = &lsp_doc->mirror;
            return STATUS_OK;
        }
        ExecStatus status = lsp_mirror_load_buffer(&state->temp, backing);
        *out_mirror = &state->temp;
        return status;
    }
    ArenaMark mark = arena_mark(state->arena);
    ByteBuffer* data = nullptr;
    ExecStatus status = byte_buffer_create(state->lsp->allocator, 0, &data);
    if (status == STATUS_OK) {
        status = fs_read_file(state->arena, path, data);
    }
    if (status == STATUS_OK) {
        entry->total = byte_buffer_length(data);
        status = lsp_mirror_set_text(&state->temp, byte_buffer_slice(data));
        *out_mirror = &state->temp;
    } else if (status != STATUS_ERR_OOM) {
        status = fail_edit(state, "cannot read a file the edit changes");
    }
    byte_buffer_destroy(data);
    arena_rewind(state->arena, mark);
    return status;
}

/**
 * verify that an optional document version field matches a currently synced buffer.
 */
static ExecStatus check_doc_version(EditState* state, const EditDoc* entry, yyjson_val* version) {
    if (version == nullptr || yyjson_is_null(version)) {
        return STATUS_OK;
    }
    if (entry->buffer_id == 0) {
        return fail_edit(state, "the edit is for another version of a document");
    }
    const LspDoc* lsp_doc = host_doc_of(state->lsp, entry->buffer_id);
    if (lsp_doc->state != LSP_DOC_OPEN || lsp_doc->server != state->srv_idx + 1U) {
        return fail_edit(state, "the edit is for another version of a document");
    }
    u32 want = 0;
    if (!lsp_json_u32(version, &want) || lsp_doc->version != want) {
        return fail_edit(state, "the edit is for another version of a document");
    }
    return STATUS_OK;
}

/**
 * locate or create the EditDoc entry for path_slice.
 */
static ExecStatus ensure_edit_doc(EditState* state, ByteSlice path_slice, EditDoc** out_doc) {
    EditDoc* doc = find_edit_doc(state, path_slice);
    if (doc != nullptr) {
        *out_doc = doc;
        return STATUS_OK;
    }
    if (docs_count(state->docs) >= EDIT_DOCS_MAX) {
        return fail_edit(state, "the edit changes too many files");
    }
    EditDoc fresh = { .buffer_id = lfeat_find_buffer(state->lsp, state->arena, path_slice) };
    Allocator allocator = state->lsp->allocator;
    ExecStatus status = byte_buffer_create(allocator, 0, &fresh.path);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &fresh.edits);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(fresh.path, path_slice);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            state->docs,
            slice_from_parts(reinterpret_cast(const u8*, &fresh), static_cast(u64, sizeof(fresh)))
        );
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(fresh.path);
        byte_buffer_destroy(fresh.edits);
        return status;
    }
    *out_doc = &docs_at(state->docs)[docs_count(state->docs) - 1U];
    return STATUS_OK;
}

typedef struct {
    yyjson_val* uri;
    yyjson_val* version;
    yyjson_val* edits;
} DocEditJson;

/**
 * parse and append all TextEdits targeting one URI into state->docs.
 */
static ExecStatus gather_doc(EditState* state, DocEditJson spec) {
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(state->lsp->allocator, 0, &path));
    ExecStatus status = lsp_uri_to_path(lsp_json_slice(spec.uri), path);
    if (status == STATUS_ERR_INVALID) {
        byte_buffer_destroy(path);
        return fail_edit(state, "an edit names a file that is not local");
    }
    EditDoc* doc = nullptr;
    if (status == STATUS_OK) {
        status = ensure_edit_doc(state, byte_buffer_slice(path), &doc);
    }
    if (status == STATUS_OK && doc->buffer_id != 0) {
        LspDocMeta meta = { 0 };
        if (state->lsp->host.docs.get_meta(state->lsp->host.context, doc->buffer_id, &meta)) {
            if (meta.group_open) {
                status = fail_edit(state, "a file is being edited; leave insert mode first");
            }
        }
    }
    const LspMirror* mirror = nullptr;
    if (status == STATUS_OK) {
        status = doc_text(state, doc, byte_buffer_slice(doc->path), &mirror);
    }
    if (status == STATUS_OK) {
        status = check_doc_version(state, doc, spec.version);
    }
    if (status == STATUS_OK) {
        LspEncoding encoding = state->lsp->servers[state->srv_idx].enc;
        status = lfeat_parse_text_edits(spec.edits, mirror, encoding, doc->edits);
        if (status == STATUS_ERR_INVALID) {
            status = fail_edit(state, "the edit has an invalid range");
        }
    }
    byte_buffer_destroy(path);
    return status;
}

/**
 * collect edits from a WorkspaceEdit.changes map.
 */
static ExecStatus gather_changes(EditState* state, yyjson_val* changes) {
    yyjson_obj_iter iter = yyjson_obj_iter_with(changes);
    yyjson_val* key = nullptr;
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
        DocEditJson spec = {
            .uri = key,
            .version = nullptr,
            .edits = yyjson_obj_iter_get_val(key),
        };
        TRY(gather_doc(state, spec));
    }
    return STATUS_OK;
}

/**
 * collect edits from a WorkspaceEdit.documentChanges array.
 */
static ExecStatus gather_document_changes(EditState* state, yyjson_val* array) {
    yyjson_arr_iter iter = yyjson_arr_iter_with(array);
    yyjson_val* item = nullptr;
    while ((item = yyjson_arr_iter_next(&iter)) != nullptr) {
        yyjson_val* doc_obj = lsp_json_get(item, "textDocument");
        if (doc_obj == nullptr || lsp_json_get(item, "kind") != nullptr) {
            return fail_edit(state, "file operations (create, rename, delete) are not supported");
        }
        DocEditJson spec = {
            .uri = lsp_json_get(doc_obj, "uri"),
            .version = lsp_json_get(doc_obj, "version"),
            .edits = lsp_json_get(item, "edits"),
        };
        TRY(gather_doc(state, spec));
    }
    return STATUS_OK;
}

/**
 * apply validated EditDoc batches, opening closed files through the host document port.
 */
static ExecStatus commit_edit_docs(Lsp* lsp, EditState* state, LfEditStats* out_stats) {
    u64 count = docs_count(state->docs);
    for (u64 index = 0; index < count; index += 1U) {
        EditDoc* doc = &docs_at(state->docs)[index];
        if (!validate_edits(doc->edits, doc->total)) {
            return fail_edit(state, "the edit has overlapping or out-of-range edits");
        }
    }
    for (u64 index = 0; index < count; index += 1U) {
        EditDoc* doc = &docs_at(state->docs)[index];
        u32 edit_count = narrow_u32(edits_count(doc->edits));
        if (edit_count == 0) {
            continue;
        }
        if (doc->buffer_id == 0) {
            ExecStatus open_status = lsp->host.docs.open_file(
                lsp->host.context, state->arena, byte_buffer_slice(doc->path), &doc->buffer_id
            );
            if (open_status == STATUS_ERR_OOM) {
                return open_status;
            }
            if (open_status != STATUS_OK) {
                return fail_edit(state, "cannot open a file the edit changes");
            }
            out_stats->opened += 1U;
        }
        const LspTextEdit* items = reinterpret_cast(
            const LspTextEdit*, reinterpret_cast(const void*, byte_buffer_data(doc->edits))
        );
        ExecStatus apply_status =
            lsp->host.edits.apply_edits(lsp->host.context, doc->buffer_id, items, edit_count);
        if (apply_status == STATUS_ERR_INVALID) {
            return fail_edit(state, "an edit no longer fits its file");
        }
        if (apply_status != STATUS_OK) {
            return apply_status;
        }
        out_stats->files += 1U;
        out_stats->edits += edit_count;
    }
    return STATUS_OK;
}

/**
 * validate and atomically apply a WorkspaceEdit JSON object across all referenced documents.
 */
[[nodiscard]] ExecStatus lfeat_apply_workspace_edit(
    Lsp* lsp,
    u32 server_index,
    yyjson_val* edit,
    LfEditStats* out_stats,
    ByteBuffer* out_failure
) {
    *out_stats = (LfEditStats){ 0 };
    EditState state = { .lsp = lsp, .srv_idx = server_index, .failure = out_failure };
    lsp_mirror_init(&state.temp, lsp->allocator);
    ExecStatus status = byte_buffer_create(lsp->allocator, 0, &state.docs);
    if (status == STATUS_OK) {
        status = arena_create(EDIT_ARENA_BYTES, &state.arena);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(state.docs);
        lsp_mirror_deinit(&state.temp);
        return status;
    }
    yyjson_val* doc_changes = lsp_json_get(edit, "documentChanges");
    yyjson_val* changes = lsp_json_get(edit, "changes");
    if (!yyjson_is_obj(edit)) {
        status = fail_edit(&state, "the edit is malformed");
    } else if (yyjson_is_arr(doc_changes)) {
        status = gather_document_changes(&state, doc_changes);
    } else if (yyjson_is_obj(changes)) {
        status = gather_changes(&state, changes);
    }
    if (status == STATUS_OK) {
        status = commit_edit_docs(lsp, &state, out_stats);
    }
    edit_state_destroy(&state);
    return status;
}

/**
 * publish a summary message describing how many files and edits changed.
 */
static void report_edit(const Lsp* lsp, const char* what, const LfEditStats* stats) {
    HostMsgBuf message = { 0 };
    host_msg_append(&message, slice_from_cstr(what));
    host_msg_append(&message, SLICE_LIT(": "));
    host_msg_u64(&message, stats->files);
    if (stats->files == 1U) {
        host_msg_append(&message, SLICE_LIT(" file changed ("));
    } else {
        host_msg_append(&message, SLICE_LIT(" files changed ("));
    }
    host_msg_u64(&message, stats->edits);
    if (stats->edits == 1U) {
        host_msg_append(&message, SLICE_LIT(" edit)"));
    } else {
        host_msg_append(&message, SLICE_LIT(" edits)"));
    }
    if (stats->files > 0) {
        host_msg_append(&message, SLICE_LIT(", unsaved"));
    }
    host_msg_publish(lsp, &message);
}

/**
 * apply a WorkspaceEdit and report either the summary or abort reason.
 */
static ExecStatus apply_and_report(Lsp* lsp, u32 server_index, yyjson_val* edit, const char* what) {
    LfEditStats stats = { 0 };
    ByteBuffer* failure = nullptr;
    TRY(byte_buffer_create(lsp->allocator, 0, &failure));
    ExecStatus status = lfeat_apply_workspace_edit(lsp, server_index, edit, &stats, failure);
    if (status == STATUS_OK) {
        report_edit(lsp, what, &stats);
    } else if (status == STATUS_ERR_INVALID) {
        HostMsgBuf message = { 0 };
        host_msg_append(&message, slice_from_cstr(what));
        host_msg_append(&message, SLICE_LIT(" aborted: "));
        host_msg_append(&message, byte_buffer_slice(failure));
        host_msg_publish(lsp, &message);
        status = STATUS_OK;
    }
    byte_buffer_destroy(failure);
    return status;
}

/**
 * execute a server-initiated workspace/applyEdit request and report outcome.
 */
void lfeat_apply_edit_request(
    Lsp* lsp,
    u32 server_index,
    yyjson_val* params,
    bool* out_applied,
    ByteBuffer* reason
) {
    LfEditStats stats = { 0 };
    ExecStatus status =
        lfeat_apply_workspace_edit(lsp, server_index, lsp_json_get(params, "edit"), &stats, reason);
    *out_applied = status == STATUS_OK;
    if (status == STATUS_OK) {
        report_edit(lsp, "server edit", &stats);
    } else if (status == STATUS_ERR_OOM) {
        host_say(lsp, "out of memory");
    }
}

/**
 * return true when the selection span covers more than one grapheme cluster.
 */
static bool selection_spans_text(const Buffer* backing, u64 lo, u64 hi) {
    if (hi <= lo) {
        return false;
    }
    u8 bytes[SPAN_PROBE_BYTES];
    u64 take = min_u64(hi - lo, SPAN_PROBE_BYTES);
    if (buffer_read(backing, lo, take, bytes) != STATUS_OK) {
        return false;
    }
    return grapheme_next_break(slice_from_parts(bytes, take), 0) < hi - lo;
}

/**
 * return true when the focused buffer has a ready server offering formatting.
 */
bool lfeat_can_format(Lsp* lsp) {
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return false;
    }
    const LspServer* server = lsp_server_of(lsp, view.buffer_id);
    if (server == nullptr || host_doc_of(lsp, view.buffer_id)->state != LSP_DOC_OPEN) {
        return false;
    }
    return (server->caps & LSP_CAP_FORMATTING) != 0;
}

/**
 * cancel an inflight formatting request for buffer_id if still pending.
 */
void lfeat_format_cancel(Lsp* lsp, u32 buffer_id, u64 id) {
    LspServer* server = lsp_server_of(lsp, buffer_id);
    LspPending pending = { 0 };
    if (server != nullptr && lsp_server_find_pending(server, id, &pending)) {
        if (pending.kind == LSP_REQ_FORMATTING) {
            static_cast(void, lsp_request_cancel(lsp, buffer_id, id));
        }
    }
}

/**
 * request document or range formatting for the focused buffer.
 */
[[nodiscard]] ExecStatus lfeat_format(Lsp* lsp) {
    u64 id = 0;
    return lfeat_format_request(lsp, &id);
}

/**
 * populate formatting options and optional selection range onto request params.
 */
typedef struct {
    const LfCtx* context;
    const LspDocMeta* meta;
    const LspViewSnapshot* view;
    bool range;
} FormatSpec;

/**
 * populate formatting options and optional selection range onto request params.
 */
static bool populate_format_params(
    const FormatSpec* spec,
    LspRequest* request,
    yyjson_mut_val* params
) {
    yyjson_mut_val* options = yyjson_mut_obj_add_obj(request->json.doc, params, "options");
    if (options == nullptr) {
        return false;
    }
    if (!yyjson_mut_obj_add_uint(request->json.doc, options, "tabSize", spec->meta->tab_size)) {
        return false;
    }
    if (!yyjson_mut_obj_add_bool(
            request->json.doc, options, "insertSpaces", spec->meta->insert_spaces
        )) {
        return false;
    }
    if (!spec->range) {
        return true;
    }
    yyjson_mut_val* obj = yyjson_mut_obj_add_obj(request->json.doc, params, "range");
    if (obj == nullptr) {
        return false;
    }
    if (!lfeat_add_position(request, obj, "start", spec->context, spec->view->selection_start)) {
        return false;
    }
    return lfeat_add_position(request, obj, "end", spec->context, spec->view->selection_end);
}

/**
 * request formatting and store the sent request id, or 0 when none was sent.
 */
[[nodiscard]] ExecStatus lfeat_format_request(Lsp* lsp, u64* out_id) {
    *out_id = 0;
    LfCtx context = { 0 };
    if (!lfeat_context(lsp, LSP_CAP_FORMATTING, "formatting", &context)) {
        return STATUS_OK;
    }
    LspDocMeta meta = { 0 };
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.get_meta(lsp->host.context, context.buffer_id, &meta)) {
        return STATUS_OK;
    }
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return STATUS_OK;
    }
    if (meta.group_open) {
        host_say(lsp, "leave insert mode before formatting");
        return STATUS_OK;
    }
    const Buffer* backing = host_buf_of(lsp, context.buffer_id);
    bool range = (context.srv->caps & LSP_CAP_RANGE_FORMATTING) != 0;
    if (range) {
        range = selection_spans_text(backing, view.selection_start, view.selection_end);
    }
    const char* method = "textDocument/formatting";
    if (range) {
        method = "textDocument/rangeFormatting";
    }
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = LSP_REQ_FORMATTING,
        .method = method,
        .data = lsp_pending_none(),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    FormatSpec format_spec = {
        .context = &context,
        .meta = &meta,
        .view = &view,
        .range = range,
    };
    if (!populate_format_params(&format_spec, &request, params)) {
        lsp_request_abort(lsp, &request);
        host_say(lsp, "cannot build the request");
        return STATUS_OK;
    }
    u64 sent_id = request.id;
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = nullptr,
        .kind = LSP_REQ_FORMATTING,
    };
    ExecStatus sent = lfeat_send(send);
    LspPending pending = { 0 };
    if (sent == STATUS_OK && lsp_server_find_pending(context.srv, sent_id, &pending)) {
        *out_id = sent_id;
    }
    return sent;
}

/**
 * apply a document or range formatting response to the target buffer.
 */
void lfeat_on_format(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result) {
    if (!lsp_response_current(lsp, pending)) {
        host_say(lsp, "format discarded: the buffer changed meanwhile");
        return;
    }
    if (!yyjson_is_arr(result) || yyjson_arr_size(result) == 0) {
        host_say(lsp, "nothing to format");
        return;
    }
    LspDocMeta meta = { 0 };
    if (lsp->host.docs.get_meta(lsp->host.context, pending->buffer, &meta) && meta.group_open) {
        host_say(lsp, "format discarded: an edit is open");
        return;
    }
    const LspDoc* document = host_doc_of(lsp, pending->buffer);
    ByteBuffer* edits = nullptr;
    ExecStatus status = byte_buffer_create(lsp->allocator, 0, &edits);
    if (status == STATUS_OK) {
        status = lfeat_parse_text_edits(
            result, &document->mirror, lsp->servers[server_index].enc, edits
        );
    }
    u32 edit_count = narrow_u32(edits_count(edits));
    if (status == STATUS_OK && edit_count > 0) {
        const LspTextEdit* items = reinterpret_cast(
            const LspTextEdit*, reinterpret_cast(const void*, byte_buffer_data(edits))
        );
        status = lsp->host.edits.apply_edits(lsp->host.context, pending->buffer, items, edit_count);
    }
    if (status == STATUS_ERR_OOM) {
        host_say(lsp, "out of memory");
    } else if (status == STATUS_ERR_INVALID) {
        host_say(lsp, "format rejected: the edits overlap or are out of range");
    } else {
        HostMsgBuf message = { 0 };
        host_msg_append(&message, SLICE_LIT("formatted ("));
        host_msg_u64(&message, edit_count);
        host_msg_append(&message, SLICE_LIT(" edits)"));
        host_msg_publish(lsp, &message);
    }
    byte_buffer_destroy(edits);
}

/**
 * send a textDocument/rename request for new_name at the primary cursor.
 */
[[nodiscard]] ExecStatus lfeat_rename(Lsp* lsp, ByteSlice new_name) {
    LfCtx context = { 0 };
    if (!lfeat_context(lsp, LSP_CAP_RENAME, "rename", &context)) {
        return STATUS_OK;
    }
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = LSP_REQ_RENAME,
        .method = "textDocument/rename",
        .data = lsp_pending_cursor(context.head),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    bool ok = lfeat_add_position(&request, params, "position", &context, context.head);
    if (ok) {
        ok = lsp_json_add_text(&request.json, params, "newName", new_name) == STATUS_OK;
    }
    if (!ok) {
        lsp_request_abort(lsp, &request);
        host_say(lsp, "cannot build the request");
        return STATUS_OK;
    }
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = nullptr,
        .kind = LSP_REQ_RENAME,
    };
    return lfeat_send(send);
}

/**
 * apply a rename workspace edit response and report statistics.
 */
void lfeat_on_rename(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result) {
    if (!lsp_response_current(lsp, pending)) {
        host_say(lsp, "rename discarded: the buffer changed meanwhile");
        return;
    }
    if (!yyjson_is_obj(result)) {
        host_say(lsp, "rename: nothing to rename here");
        return;
    }
    if (apply_and_report(lsp, server_index, result, "rename") == STATUS_ERR_OOM) {
        host_say(lsp, "out of memory");
    }
}

/**
 * open the rename prompt prefilled with the identifier under the cursor.
 */
[[nodiscard]] ExecStatus lfeat_rename_prompt(Lsp* lsp) {
    LfCtx context = { 0 };
    if (!lfeat_context(lsp, LSP_CAP_RENAME, "rename", &context)) {
        return STATUS_OK;
    }
    const Buffer* backing = host_buf_of(lsp, context.buffer_id);
    u8 bytes[2U * RENAME_SCAN_BYTES];
    u64 total = buffer_total_bytes(backing);
    u64 from = 0;
    if (context.head > RENAME_SCAN_BYTES) {
        from = context.head - RENAME_SCAN_BYTES;
    }
    u64 to = min_u64(total, context.head + RENAME_SCAN_BYTES);
    TRY(buffer_read(backing, from, to - from, bytes));
    u64 cursor = context.head - from;
    u64 lo = cursor;
    u64 hi = cursor;
    while (lo > 0 && is_word_byte(bytes[lo - 1U])) {
        lo -= 1U;
    }
    while (hi < to - from && is_word_byte(bytes[hi])) {
        hi += 1U;
    }
    return lsp->host.ui.prompt_rename(lsp->host.context, slice_from_parts(bytes + lo, hi - lo));
}

/**
 * release memory allocated by yyjson_val_write_opts via the LSP JSON allocator.
 */
static void json_free(char* text) {
    const yyjson_alc* allocator = lsp_json_alc();
    allocator->free(allocator->ctx, text);
}

/**
 * serialize overlapping cached diagnostics into codeAction context JSON.
 */
static ExecStatus add_diagnostics(
    LfCtx* context,
    LspRequest* request,
    yyjson_mut_val* action_ctx,
    u64 lo,
    u64 hi
) {
    yyjson_mut_val* array = yyjson_mut_obj_add_arr(request->json.doc, action_ctx, "diagnostics");
    if (array == nullptr) {
        return STATUS_ERR_OOM;
    }
    const LspDiagSet* set = &context->doc->diags;
    const LspDiag* diags = lsp_diags_items(set);
    u64 count = lsp_diags_count(set);
    for (u64 index = 0; index < count; index += 1U) {
        const LspDiag* diag = &diags[index];
        if (diag->start > hi || lsp_diag_cover_end(diag) < lo) {
            continue;
        }
        yyjson_mut_val* obj = yyjson_mut_arr_add_obj(request->json.doc, array);
        yyjson_mut_val* range = nullptr;
        if (obj != nullptr) {
            range = yyjson_mut_obj_add_obj(request->json.doc, obj, "range");
        }
        if (range == nullptr) {
            return STATUS_ERR_INVALID;
        }
        if (!lfeat_add_position(request, range, "start", context, diag->start)) {
            return STATUS_ERR_INVALID;
        }
        if (!lfeat_add_position(request, range, "end", context, diag->end)) {
            return STATUS_ERR_INVALID;
        }
        if (!yyjson_mut_obj_add_uint(request->json.doc, obj, "severity", diag->severity)) {
            return STATUS_ERR_INVALID;
        }
        TRY(lsp_json_add_text(&request->json, obj, "message", lsp_diag_message(set, diag)));
    }
    return STATUS_OK;
}

/**
 * request code actions covering the primary selection.
 */
[[nodiscard]] ExecStatus lfeat_code_actions(Lsp* lsp) {
    LfCtx context = { 0 };
    if (!lfeat_context(lsp, LSP_CAP_CODE_ACTION, "code actions", &context)) {
        return STATUS_OK;
    }
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return STATUS_OK;
    }
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = LSP_REQ_CODE_ACTION,
        .method = "textDocument/codeAction",
        .data = lsp_pending_cursor(context.head),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    yyjson_mut_val* range = yyjson_mut_obj_add_obj(request.json.doc, params, "range");
    yyjson_mut_val* action_ctx = yyjson_mut_obj_add_obj(request.json.doc, params, "context");
    bool ok = range != nullptr && action_ctx != nullptr;
    if (ok) {
        ok = lfeat_add_position(&request, range, "start", &context, view.selection_start)
             && lfeat_add_position(&request, range, "end", &context, view.selection_end);
    }
    if (ok) {
        ok = add_diagnostics(
                 &context, &request, action_ctx, view.selection_start, view.selection_end
             )
             == STATUS_OK;
    }
    if (!ok) {
        lsp_request_abort(lsp, &request);
        host_say(lsp, "cannot build the request");
        return STATUS_OK;
    }
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = nullptr,
        .kind = LSP_REQ_CODE_ACTION,
    };
    return lfeat_send(send);
}

/**
 * serialize one enabled code action JSON value into actions storage.
 */
static ExecStatus keep_action(LspActions* actions, Allocator allocator, yyjson_val* action) {
    usize length = 0;
    char* text = yyjson_val_write_opts(action, 0, lsp_json_alc(), &length, nullptr);
    if (text == nullptr) {
        return STATUS_ERR_OOM;
    }
    ExecStatus status = STATUS_OK;
    if (actions->json == nullptr) {
        status = byte_buffer_create(allocator, 0, &actions->json);
    }
    if (status == STATUS_OK && actions->spans == nullptr) {
        status = byte_buffer_create(allocator, 0, &actions->spans);
    }
    if (status == STATUS_OK) {
        u32 span[2] = { narrow_u32(byte_buffer_length(actions->json)), narrow_u32(length) };
        status = byte_buffer_append(
            actions->json, slice_from_parts(reinterpret_cast(const u8*, text), length)
        );
        if (status == STATUS_OK) {
            status = byte_buffer_append(
                actions->spans,
                slice_from_parts(reinterpret_cast(const u8*, span), static_cast(u64, sizeof(span)))
            );
        }
    }
    json_free(text);
    return status;
}

/**
 * cache executable code actions and present them through the host action picker.
 */
void lfeat_on_code_actions(
    Lsp* lsp,
    u32 server_index,
    const LspPending* pending,
    yyjson_val* result
) {
    static_cast(void, server_index);
    if (!lsp_response_current(lsp, pending) || !lfeat_focus_is(lsp, pending->buffer)) {
        return;
    }
    LspUi* ui = host_ui(lsp);
    LspActions* actions = &ui->actions;
    actions->valid = false;
    byte_buffer_clear(actions->json);
    byte_buffer_clear(actions->spans);
    ByteBuffer* items = nullptr;
    ExecStatus status = byte_buffer_create(lsp->allocator, 0, &items);
    u32 kept = 0;
    yyjson_arr_iter iter = yyjson_arr_iter_with(result);
    while (status == STATUS_OK && yyjson_is_arr(result)) {
        if (kept >= LSP_ACTIONS_MAX) {
            break;
        }
        yyjson_val* one = yyjson_arr_iter_next(&iter);
        if (one == nullptr) {
            break;
        }
        ByteSlice title = lsp_json_slice(lsp_json_get(one, "title"));
        if (title.len == 0 || lsp_json_get(one, "disabled") != nullptr) {
            continue;
        }
        status = keep_action(actions, ui->allocator, one);
        if (status == STATUS_OK) {
            LspActionItem entry = {
                .title = slice_take(title, ACTION_TITLE_MAX),
                .index = kept,
            };
            status = byte_buffer_append(
                items, slice_from_parts(
                           reinterpret_cast(const u8*, &entry), static_cast(u64, sizeof(entry))
                       )
            );
            kept += 1U;
        }
    }
    if (status == STATUS_OK && kept == 0) {
        host_say(lsp, "no code actions");
    } else if (status == STATUS_OK) {
        actions->buffer = pending->buffer;
        actions->doc_version = pending->doc_version;
        actions->valid = true;
        const LspActionItem* list = reinterpret_cast(
            const LspActionItem*, reinterpret_cast(const void*, byte_buffer_data(items))
        );
        status = lsp->host.ui.show_actions(lsp->host.context, list, kept);
    }
    if (status != STATUS_OK) {
        actions->valid = false;
        host_say(lsp, "out of memory");
    }
    byte_buffer_destroy(items);
}

/**
 * send a workspace/executeCommand request for a code action command object.
 */
static ExecStatus run_command(Lsp* lsp, const LfCtx* context, yyjson_val* command) {
    ByteSlice name = lsp_json_slice(lsp_json_get(command, "command"));
    if (name.len == 0) {
        host_say(lsp, "code action has no command");
        return STATUS_OK;
    }
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    LspRequestSpec spec = {
        .buffer_id = context->buffer_id,
        .kind = LSP_REQ_EXECUTE_COMMAND,
        .method = SLICE_LIT("workspace/executeCommand"),
        .data = lsp_pending_none(),
    };
    ExecStatus status = lsp_request_begin(lsp, spec, &request, &params);
    if (status != STATUS_OK) {
        host_say(lsp, "cannot send the command");
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        return STATUS_OK;
    }
    status = lsp_json_add_text(&request.json, params, "command", name);
    yyjson_val* args = lsp_json_get(command, "arguments");
    if (status == STATUS_OK && yyjson_is_arr(args)) {
        yyjson_mut_val* copy = yyjson_val_mut_copy(request.json.doc, args);
        bool added = false;
        if (copy != nullptr) {
            added = yyjson_mut_obj_add_val(request.json.doc, params, "arguments", copy);
        }
        if (!added) {
            status = STATUS_ERR_OOM;
        }
    }
    if (status != STATUS_OK) {
        lsp_request_abort(lsp, &request);
        return status;
    }
    LfSendSpec send = {
        .lsp = lsp,
        .context = context,
        .request = &request,
        .slot = nullptr,
        .kind = LSP_REQ_EXECUTE_COMMAND,
    };
    return lfeat_send(send);
}

/**
 * accept and execute the cached code action at index.
 */
[[nodiscard]] ExecStatus lfeat_action_accept(Lsp* lsp, u64 index) {
    LspActions* actions = &host_ui(lsp)->actions;
    u64 count = byte_buffer_length(actions->spans) / (2U * sizeof(u32));
    LfCtx context = { 0 };
    if (!actions->valid || index >= count) {
        return STATUS_OK;
    }
    if (!lfeat_context(lsp, LSP_CAP_CODE_ACTION, "code actions", &context)) {
        return STATUS_OK;
    }
    if (context.buffer_id != actions->buffer || context.doc->version != actions->doc_version) {
        host_say(lsp, "code action discarded: the buffer changed meanwhile");
        return STATUS_OK;
    }
    const u32* span =
        reinterpret_cast(
            const u32*, reinterpret_cast(const void*, byte_buffer_data(actions->spans))
        )
        + (index * 2U);
    yyjson_read_err err = { 0 };
    char* copy = reinterpret_cast(char*, core_alloc(static_cast(u64, span[1]) + 1U));
    if (copy == nullptr) {
        return STATUS_ERR_OOM;
    }
    core_memcpy(copy, byte_buffer_data(actions->json) + span[0], span[1]);
    yyjson_doc* doc = yyjson_read_opts(copy, span[1], 0, lsp_json_alc(), &err);
    core_free(copy);
    if (doc == nullptr) {
        host_say(lsp, "code action is malformed");
        return STATUS_OK;
    }
    yyjson_val* action = yyjson_doc_get_root(doc);
    yyjson_val* edit = lsp_json_get(action, "edit");
    yyjson_val* command = lsp_json_get(action, "command");
    ExecStatus status = STATUS_OK;
    if (edit == nullptr && command == nullptr) {
        host_say(lsp, "code action needs resolving, which is not supported");
    }
    if (edit != nullptr) {
        status = apply_and_report(lsp, context.srv_idx, edit, "code action");
    }
    if (status == STATUS_OK && command != nullptr) {
        yyjson_val* target = command;
        if (yyjson_is_str(command)) {
            target = action;
        }
        status = run_command(lsp, &context, target);
    }
    yyjson_doc_free(doc);
    return status;
}
