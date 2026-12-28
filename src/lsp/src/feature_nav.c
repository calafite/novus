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
#include "core/slice.h"
#include "core/types.h"
#include "feature_internal.h"
#include "host_internal.h"
#include "json.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/overlay.h"
#include "lsp/ui.h"
#include "uri.h"

#include <yyjson.h>

static constexpr u64 NAV_ARENA_BYTES = 1ULL << 16;
static constexpr u64 NAV_LABEL_TEXT_MAX = 120;

typedef struct {
    u32 uri_off;
    u32 uri_len;
    LspPos point;
} NavTarget;

typedef struct {
    Lsp* lsp;
    const LspServer* srv;
    u32 srv_idx;
    Arena* arena;
    ByteBuffer* path;
    LspMirror temp;
    const LspMirror* mirror;
    u32 buffer_id;
    bool loaded;
} NavText;

/**
 * return a read-only pointer to the NavTarget array stored in storage.
 */
static const NavTarget* targets_items(const ByteBuffer* storage) {
    return reinterpret_cast(
        const NavTarget*, reinterpret_cast(const void*, byte_buffer_data(storage))
    );
}

/**
 * return the number of NavTarget entries stored in storage.
 */
static u64 targets_count(const ByteBuffer* storage) {
    return byte_buffer_length(storage) / static_cast(u64, sizeof(NavTarget));
}

/**
 * parse one Location or LocationLink entry and append it to uris and targets.
 */
static ExecStatus push_target(ByteBuffer* uris, ByteBuffer* targets, yyjson_val* item) {
    yyjson_val* uri = lsp_json_get(item, "uri");
    yyjson_val* range = lsp_json_get(item, "range");
    if (uri == nullptr) {
        uri = lsp_json_get(item, "targetUri");
        range = lsp_json_get(item, "targetSelectionRange");
        if (range == nullptr) {
            range = lsp_json_get(item, "targetRange");
        }
    }
    ByteSlice text = lsp_json_slice(uri);
    LfRange parsed = { 0 };
    if (text.len == 0 || text.len > UINT32_MAX) {
        return STATUS_OK;
    }
    u64 uris_len = byte_buffer_length(uris);
    if (uris_len > UINT32_MAX - text.len || !lfeat_read_range(range, &parsed)) {
        return STATUS_OK;
    }
    NavTarget target = {
        .uri_off = narrow_u32(uris_len),
        .uri_len = narrow_u32(text.len),
        .point = parsed.start,
    };
    TRY(byte_buffer_append(uris, text));
    return byte_buffer_append(
        targets,
        slice_from_parts(reinterpret_cast(const u8*, &target), static_cast(u64, sizeof(target)))
    );
}

/**
 * gather Location or LocationLink targets from a navigation response value.
 */
static ExecStatus collect_targets(yyjson_val* result, ByteBuffer* uris, ByteBuffer* targets) {
    if (yyjson_is_obj(result)) {
        return push_target(uris, targets, result);
    }
    if (!yyjson_is_arr(result)) {
        return STATUS_OK;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(result);
    yyjson_val* item = nullptr;
    ExecStatus status = STATUS_OK;
    while (status == STATUS_OK && targets_count(targets) < LSP_NAV_MAX_TARGETS) {
        item = yyjson_arr_iter_next(&iter);
        if (item == nullptr) {
            break;
        }
        status = push_target(uris, targets, item);
    }
    return status;
}

/**
 * initialize a cached target-text loader bound to server_index.
 */
static ExecStatus nav_text_init(NavText* loader, Lsp* lsp, u32 server_index, Arena* arena) {
    *loader = (NavText){
        .lsp = lsp,
        .srv = &lsp->servers[server_index],
        .srv_idx = server_index,
        .arena = arena,
    };
    lsp_mirror_init(&loader->temp, lsp->allocator);
    return byte_buffer_create(lsp->allocator, 0, &loader->path);
}

/**
 * release buffers owned by a target-text loader.
 */
static void nav_text_destroy(NavText* loader) {
    byte_buffer_destroy(loader->path);
    loader->path = nullptr;
    lsp_mirror_deinit(&loader->temp);
}

/**
 * load text for path from its synced mirror, open buffer, or disk file.
 */
static ExecStatus nav_text_load(NavText* loader, ByteSlice path) {
    if (loader->loaded && slice_eq(byte_buffer_slice(loader->path), path)) {
        return STATUS_OK;
    }
    loader->loaded = false;
    loader->mirror = nullptr;
    loader->buffer_id = lfeat_find_buffer(loader->lsp, loader->arena, path);
    byte_buffer_clear(loader->path);
    TRY(byte_buffer_append(loader->path, path));
    ExecStatus status = STATUS_OK;
    if (loader->buffer_id != 0) {
        const LspDoc* document = host_doc_of(loader->lsp, loader->buffer_id);
        if (document->state == LSP_DOC_OPEN && document->server == loader->srv_idx + 1U) {
            loader->mirror = &document->mirror;
        } else {
            status =
                lsp_mirror_load_buffer(&loader->temp, host_buf_of(loader->lsp, loader->buffer_id));
            if (status == STATUS_OK) {
                loader->mirror = &loader->temp;
            }
        }
    } else {
        ArenaMark mark = arena_mark(loader->arena);
        ByteBuffer* data = nullptr;
        status = byte_buffer_create(loader->lsp->allocator, 0, &data);
        if (status == STATUS_OK) {
            status = fs_read_file(loader->arena, path, data);
        }
        if (status == STATUS_OK) {
            status = lsp_mirror_set_text(&loader->temp, byte_buffer_slice(data));
            if (status == STATUS_OK) {
                loader->mirror = &loader->temp;
            }
        }
        byte_buffer_destroy(data);
        arena_rewind(loader->arena, mark);
    }
    loader->loaded = loader->mirror != nullptr;
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    return STATUS_OK;
}

/**
 * strip the server root prefix from path when path resides beneath root.
 */
static ByteSlice display_path(const LspServer* server, ByteSlice path) {
    ByteSlice root = byte_buffer_slice(server->root);
    if (root.len == 0 || path.len <= root.len + 1U) {
        return path;
    }
    if (!slice_starts_with(path, root) || path.ptr[root.len] != '/') {
        return path;
    }
    return slice_drop(path, root.len + 1U);
}

/**
 * format a location label containing relative path, 1-based line, and trimmed preview text.
 */
static ExecStatus build_label(
    const NavText* loader,
    ByteSlice path,
    LspPos point,
    ByteBuffer* label
) {
    byte_buffer_clear(label);
    ByteSlice shown = display_path(loader->srv, path);
    TRY(byte_buffer_append(label, shown));
    TRY(byte_buffer_append(label, SLICE_LIT(":")));
    HostMsgBuf digits = { 0 };
    host_msg_u64(&digits, static_cast(u64, point.line) + 1U);
    TRY(byte_buffer_append(label, slice_from_parts(digits.data, digits.length)));
    TRY(byte_buffer_append(label, SLICE_LIT(": ")));
    ByteSlice line = lsp_mirror_line(loader->mirror, point.line);
    u64 skip = 0;
    while (skip < line.len) {
        if (line.ptr[skip] != ' ' && line.ptr[skip] != '\t') {
            break;
        }
        skip += 1U;
    }
    line = slice_take(slice_drop(line, skip), NAV_LABEL_TEXT_MAX);
    for (u64 index = 0; index < line.len; index += 1U) {
        u8 ch = line.ptr[index];
        if (ch == '\t') {
            ch = ' ';
        }
        TRY(byte_buffer_append(label, slice_from_parts(&ch, 1)));
    }
    return STATUS_OK;
}

/**
 * return true when point.line lies within mirror.
 */
static bool pos_in_text(const LspMirror* mirror, LspPos point) {
    return point.line < lsp_mirror_line_count(mirror);
}

/**
 * open path when closed and jump the focused view to point.
 */
[[nodiscard]] static ExecStatus jump_single(
    NavText* loader,
    ByteSlice path,
    LspPos point,
    bool notify,
    bool* jumped
) {
    *jumped = false;
    TRY(nav_text_load(loader, path));
    if (loader->buffer_id == 0) {
        u32 opened_id = 0;
        ExecStatus status = loader->lsp->host.docs.open_file(
            loader->lsp->host.context, loader->arena, path, &opened_id
        );
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        if (status != STATUS_OK) {
            if (notify) {
                lfeat_say(loader->lsp, loader->srv_idx, "cannot open the target file");
            }
            return STATUS_OK;
        }
        loader->loaded = false;
        TRY(nav_text_load(loader, path));
    }
    if (loader->mirror == nullptr || loader->buffer_id == 0) {
        if (notify) {
            lfeat_say(loader->lsp, loader->srv_idx, "target position is outside the file");
        }
        return STATUS_OK;
    }
    if (!pos_in_text(loader->mirror, point)) {
        if (notify) {
            lfeat_say(loader->lsp, loader->srv_idx, "target position is outside the file");
        }
        return STATUS_OK;
    }
    u64 offset = lsp_mirror_byte_from_pos(loader->mirror, loader->srv->enc, point);
    return loader->lsp->host.ui.jump_to(
        loader->lsp->host.context, loader->buffer_id, offset, notify, jumped
    );
}

/**
 * release owned label and path buffers accumulated for a location list.
 */
typedef struct {
    ByteBuffer* labels;
    ByteBuffer* paths;
    ByteBuffer* entries;
} LocationLists;

/**
 * release owned label and path buffers accumulated for a location list.
 */
static void free_locations(LocationLists* lists) {
    u64 count = byte_buffer_length(lists->labels) / static_cast(u64, sizeof(ByteBuffer*));
    ByteBuffer* const* label_items = reinterpret_cast(
        ByteBuffer* const*, reinterpret_cast(const void*, byte_buffer_data(lists->labels))
    );
    ByteBuffer* const* path_items = reinterpret_cast(
        ByteBuffer* const*, reinterpret_cast(const void*, byte_buffer_data(lists->paths))
    );
    for (u64 index = 0; index < count; index += 1U) {
        byte_buffer_destroy(label_items[index]);
        byte_buffer_destroy(path_items[index]);
    }
    byte_buffer_destroy(lists->labels);
    byte_buffer_destroy(lists->paths);
    byte_buffer_destroy(lists->entries);
}

/**
 * append one resolved location entry to parallel label, path, and DTO buffers.
 */
static ExecStatus push_location_entry(
    NavText* loader,
    ByteSlice local_path,
    const NavTarget* target,
    LocationLists* lists
) {
    ByteBuffer* label_copy = nullptr;
    ByteBuffer* path_copy = nullptr;
    ExecStatus status = byte_buffer_create(loader->lsp->allocator, 0, &label_copy);
    if (status == STATUS_OK) {
        status = byte_buffer_create(loader->lsp->allocator, 0, &path_copy);
    }
    if (status == STATUS_OK) {
        status = build_label(loader, local_path, target->point, label_copy);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(path_copy, local_path);
    }
    if (status == STATUS_OK) {
        u64 offset = lsp_mirror_byte_from_pos(loader->mirror, loader->srv->enc, target->point);
        LspLocation entry = {
            .file_path = byte_buffer_slice(path_copy),
            .buffer_id = loader->buffer_id,
            .byte_offset = offset,
            .line = target->point.line,
            .column = target->point.character,
            .label = byte_buffer_slice(label_copy),
        };
        status = byte_buffer_append(
            lists->entries,
            slice_from_parts(reinterpret_cast(const u8*, &entry), static_cast(u64, sizeof(entry)))
        );
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            lists->labels,
            slice_from_parts(
                reinterpret_cast(const u8*, &label_copy), static_cast(u64, sizeof(ByteBuffer*))
            )
        );
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            lists->paths,
            slice_from_parts(
                reinterpret_cast(const u8*, &path_copy), static_cast(u64, sizeof(ByteBuffer*))
            )
        );
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(label_copy);
        byte_buffer_destroy(path_copy);
    }
    return status;
}

/**
 * resolve collected navigation targets and open them in the host location picker.
 */
static ExecStatus list_targets(NavText* loader, const ByteBuffer* uris, const ByteBuffer* targets) {
    LocationLists lists = { 0 };
    ByteBuffer* path = nullptr;
    Allocator allocator = loader->lsp->allocator;
    ExecStatus status = byte_buffer_create(allocator, 0, &lists.labels);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &lists.paths);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &lists.entries);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &path);
    }
    u64 count = targets_count(targets);
    const u8* uri_bytes = byte_buffer_data(uris);
    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        const NavTarget* target = &targets_items(targets)[index];
        byte_buffer_clear(path);
        if (lsp_uri_to_path(slice_from_parts(uri_bytes + target->uri_off, target->uri_len), path)
            != STATUS_OK) {
            continue;
        }
        ByteSlice local_path = byte_buffer_slice(path);
        status = nav_text_load(loader, local_path);
        if (status != STATUS_OK || loader->mirror == nullptr) {
            continue;
        }
        if (!pos_in_text(loader->mirror, target->point)) {
            continue;
        }
        status = push_location_entry(loader, local_path, target, &lists);
    }
    u32 entry_count =
        narrow_u32(byte_buffer_length(lists.entries) / static_cast(u64, sizeof(LspLocation)));
    if (status == STATUS_OK && entry_count == 0) {
        lfeat_say(loader->lsp, loader->srv_idx, "no usable locations");
    } else if (status == STATUS_OK) {
        const LspLocation* items = reinterpret_cast(
            const LspLocation*, reinterpret_cast(const void*, byte_buffer_data(lists.entries))
        );
        status = loader->lsp->host.ui.show_locations(loader->lsp->host.context, items, entry_count);
    }
    byte_buffer_destroy(path);
    free_locations(&lists);
    return status;
}

/**
 * return the empty-result message matching a navigation request kind.
 */
static const char* none_message(LspReqKind kind) {
    switch (kind) {
    case LSP_REQ_DEFINITION:
        return "no definition found";
    case LSP_REQ_DECLARATION:
        return "no declaration found";
    case LSP_REQ_TYPE_DEFINITION:
        return "no type definition found";
    case LSP_REQ_REFERENCES:
        return "no references found";
    case LSP_REQ_IMPLEMENTATION:
        return "no implementation found";
    case LSP_REQ_INITIALIZE:
    case LSP_REQ_SHUTDOWN:
    case LSP_REQ_HOVER:
    case LSP_REQ_COMPLETION:
    case LSP_REQ_SIGNATURE:
    case LSP_REQ_FORMATTING:
    case LSP_REQ_RENAME:
    case LSP_REQ_CODE_ACTION:
    case LSP_REQ_EXECUTE_COMMAND:
    case LSP_REQ_INLAY_HINT:
    case LSP_REQ_DOCUMENT_SYMBOL:
    case LSP_REQ_SEMANTIC_TOKENS:
        break;
    }
    return "no results";
}

/**
 * open a single navigation target from its URI and position.
 */
static ExecStatus open_single_target(
    NavText* loader,
    const ByteBuffer* uris,
    const NavTarget* target
) {
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(loader->lsp->allocator, 0, &path));
    ExecStatus status = lsp_uri_to_path(
        slice_from_parts(byte_buffer_data(uris) + target->uri_off, target->uri_len), path
    );
    if (status == STATUS_OK) {
        bool did_jump = false;
        status = jump_single(loader, byte_buffer_slice(path), target->point, true, &did_jump);
        static_cast(void, did_jump);
    } else if (status == STATUS_ERR_INVALID) {
        lfeat_say(loader->lsp, loader->srv_idx, "target is not a local file");
        status = STATUS_OK;
    }
    byte_buffer_destroy(path);
    return status;
}

/**
 * apply a navigation response by jumping directly or opening a location picker.
 */
void lfeat_on_navigate(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result) {
    if (!lfeat_answer_in_place(lsp, pending)) {
        return;
    }
    ByteBuffer* uris = nullptr;
    ByteBuffer* targets = nullptr;
    Arena* arena = nullptr;
    NavText loader = { 0 };
    ExecStatus status = byte_buffer_create(lsp->allocator, 0, &uris);
    if (status == STATUS_OK) {
        status = byte_buffer_create(lsp->allocator, 0, &targets);
    }
    if (status == STATUS_OK) {
        status = arena_create(NAV_ARENA_BYTES, &arena);
    }
    if (status == STATUS_OK) {
        status = nav_text_init(&loader, lsp, server_index, arena);
    }
    if (status == STATUS_OK) {
        status = collect_targets(result, uris, targets);
    }
    u64 count = targets_count(targets);
    if (status == STATUS_OK && count == 0) {
        host_say(lsp, none_message(pending->kind));
    } else if (status == STATUS_OK && count == 1U) {
        status = open_single_target(&loader, uris, targets_items(targets));
    } else if (status == STATUS_OK) {
        status = list_targets(&loader, uris, targets);
    }
    if (status == STATUS_ERR_OOM) {
        host_say(lsp, "out of memory");
    }
    nav_text_destroy(&loader);
    arena_destroy(arena);
    byte_buffer_destroy(targets);
    byte_buffer_destroy(uris);
}

/**
 * map a navigation enum value to its request kind, LSP method, and capability bit.
 */
static LspReqKind req_kind_for(LfeatNav nav, const char** method, u32* capability) {
    switch (nav) {
    case LFEAT_NAV_DEFINITION:
        *method = "textDocument/definition";
        *capability = LSP_CAP_DEFINITION;
        return LSP_REQ_DEFINITION;
    case LFEAT_NAV_DECLARATION:
        *method = "textDocument/declaration";
        *capability = LSP_CAP_DECLARATION;
        return LSP_REQ_DECLARATION;
    case LFEAT_NAV_TYPE_DEFINITION:
        *method = "textDocument/typeDefinition";
        *capability = LSP_CAP_TYPE_DEFINITION;
        return LSP_REQ_TYPE_DEFINITION;
    case LFEAT_NAV_REFERENCES:
        *method = "textDocument/references";
        *capability = LSP_CAP_REFERENCES;
        return LSP_REQ_REFERENCES;
    case LFEAT_NAV_IMPLEMENTATION:
        *method = "textDocument/implementation";
        *capability = LSP_CAP_IMPLEMENTATION;
        return LSP_REQ_IMPLEMENTATION;
    }
    *method = "textDocument/definition";
    *capability = LSP_CAP_DEFINITION;
    return LSP_REQ_DEFINITION;
}

/**
 * return the user-facing name for a navigation request kind.
 */
static const char* nav_what(LfeatNav nav) {
    switch (nav) {
    case LFEAT_NAV_DEFINITION:
        return "go to definition";
    case LFEAT_NAV_DECLARATION:
        return "go to declaration";
    case LFEAT_NAV_TYPE_DEFINITION:
        return "go to type definition";
    case LFEAT_NAV_REFERENCES:
        return "references";
    case LFEAT_NAV_IMPLEMENTATION:
        return "go to implementation";
    }
    return "navigation";
}

/**
 * attempt to jump to one inlay hint location entry when it maps cleanly to the target text.
 */
static ExecStatus try_hint_target(
    NavText* loader,
    const LspHintLoc* target,
    ByteBuffer* path,
    bool* jumped
) {
    byte_buffer_clear(path);
    ExecStatus status = lsp_uri_to_path(target->uri, path);
    if (status == STATUS_ERR_INVALID) {
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    ByteSlice local_path = byte_buffer_slice(path);
    status = nav_text_load(loader, local_path);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    if (status != STATUS_OK || loader->mirror == nullptr) {
        return STATUS_OK;
    }
    if (target->line >= lsp_mirror_line_count(loader->mirror)) {
        return STATUS_OK;
    }
    LspPos requested = { .line = target->line, .character = target->character };
    u64 offset = lsp_mirror_byte_from_pos(loader->mirror, loader->srv->enc, requested);
    LspPos actual = { 0 };
    if (!lsp_mirror_pos_from_byte(loader->mirror, loader->srv->enc, offset, &actual)) {
        return STATUS_OK;
    }
    if (actual.line != requested.line || actual.character != requested.character) {
        return STATUS_OK;
    }
    return jump_single(loader, local_path, requested, false, jumped);
}

/**
 * try jumping to any inlay hint location anchored at the primary cursor.
 */
[[nodiscard]] static ExecStatus hint_definition(Lsp* lsp, const LfCtx* context, bool* jumped) {
    *jumped = false;
    LspHints* hints = &context->doc->hints;
    u64 count = lsp_hint_locations(hints, context->head);
    if (count == 0) {
        return STATUS_OK;
    }
    Arena* arena = nullptr;
    TRY(arena_create(NAV_ARENA_BYTES, &arena));
    NavText loader = { 0 };
    ExecStatus status = nav_text_init(&loader, lsp, context->srv_idx, arena);
    ByteBuffer* path = nullptr;
    if (status == STATUS_OK) {
        status = byte_buffer_create(lsp->allocator, 0, &path);
    }
    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        LspHintLoc target = { 0 };
        if (!lsp_hint_location_at(hints, context->head, index, &target)) {
            continue;
        }
        status = try_hint_target(&loader, &target, path, jumped);
        if (*jumped) {
            break;
        }
    }
    byte_buffer_destroy(path);
    nav_text_destroy(&loader);
    arena_destroy(arena);
    return status;
}

/**
 * navigate to a definition, declaration, type definition, references, or implementation.
 */
[[nodiscard]] ExecStatus lfeat_navigate(Lsp* lsp, LfeatNav nav) {
    const char* method = nullptr;
    u32 capability = 0;
    LspReqKind kind = req_kind_for(nav, &method, &capability);
    u32 required_cap = capability;
    if (nav == LFEAT_NAV_DEFINITION) {
        required_cap = 0;
    }
    LfCtx context = { 0 };
    if (!lfeat_context(lsp, required_cap, nav_what(nav), &context)) {
        return STATUS_OK;
    }
    LspUi* ui = host_ui(lsp);
    lfeat_supersede(lsp, &ui->nav_req);
    if (nav == LFEAT_NAV_DEFINITION) {
        bool jumped = false;
        ExecStatus status = hint_definition(lsp, &context, &jumped);
        if (status != STATUS_OK || jumped) {
            return status;
        }
        if ((context.srv->caps & capability) != capability) {
            host_say(lsp, "go to definition is not supported by the server");
            return STATUS_OK;
        }
    }
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = kind,
        .method = method,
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
    if (nav == LFEAT_NAV_REFERENCES) {
        yyjson_mut_val* ref_ctx = yyjson_mut_obj_add_obj(request.json.doc, params, "context");
        bool added = false;
        if (ref_ctx != nullptr) {
            added = yyjson_mut_obj_add_bool(request.json.doc, ref_ctx, "includeDeclaration", true);
        }
        if (!added) {
            lsp_request_abort(lsp, &request);
            host_say(lsp, "out of memory");
            return STATUS_ERR_OOM;
        }
    }
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = &ui->nav_req,
        .kind = kind,
    };
    return lfeat_send(send);
}
