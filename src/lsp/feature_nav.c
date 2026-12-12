/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-12
 */

#include "lsp/feature.h"

#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/lsp_cmd.h"
#include "editor/msgbuf.h"
#include "editor/picker.h"
#include "editor/workspace.h"
#include "lsp/feature_internal.h"
#include "lsp/json.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/ui.h"
#include "lsp/uri.h"

#include <assert.h>
#include <stdint.h>
#include <yyjson.h>

constexpr uint64_t NAV_ARENA_BYTES = 1ULL << 16;
constexpr uint64_t NAV_LABEL_TEXT_MAX = 120;

typedef struct {
    uint32_t uri_off;
    uint32_t uri_len;
    LspPos pos;
} NavTarget;

typedef struct {
    NavTarget* items;
    uint64_t count;
} NavTargets;

static NavTarget* targets_items(const HeapBuf* buf) {
    return (NavTarget*)buf->data;
}

static uint64_t targets_count(const HeapBuf* buf) {
    return buf->len / (uint64_t)sizeof(NavTarget);
}

static ExecStatus push_target(HeapBuf* uris, HeapBuf* targets, yyjson_val* item) {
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
    if (text.len == 0 || text.len > UINT32_MAX || uris->len > UINT32_MAX - text.len
        || !lfeat_read_range(range, &parsed)) {
        return STATUS_OK;
    }
    NavTarget target = {
        .uri_off = u32_from_u64(uris->len),
        .uri_len = u32_from_u64(text.len),
        .pos = parsed.start,
    };
    ExecStatus st = heap_buf_append(uris, text.ptr, text.len);
    if (st == STATUS_OK) {
        st = heap_buf_append(targets, &target, (uint64_t)sizeof(target));
    }
    return st;
}

static ExecStatus collect_targets(yyjson_val* result, HeapBuf* uris, HeapBuf* targets) {
    if (yyjson_is_obj(result)) {
        return push_target(uris, targets, result);
    }
    if (!yyjson_is_arr(result)) {
        return STATUS_OK;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(result);
    yyjson_val* item = nullptr;
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && targets_count(targets) < LSP_NAV_MAX_TARGETS
           && (item = yyjson_arr_iter_next(&iter)) != nullptr) {
        st = push_target(uris, targets, item);
    }
    return st;
}

/*
 * the text a target's positions refer to: the server's own copy when the file is open and
 * synced with it, else the buffer's text or the file's content on disk.
 */
typedef struct {
    Workspace* ws;
    const LspServer* srv;
    uint32_t srv_idx;
    Arena* arena;
    HeapBuf path;
    LspMirror temp;
    const LspMirror* mirror;
    BufferId buffer;
    bool loaded;
} NavText;

static void nav_text_init(NavText* nt, Workspace* ws, uint32_t srv_idx, Arena* arena) {
    *nt = (NavText){
        .ws = ws,
        .srv = &ws->lsp.servers[srv_idx],
        .srv_idx = srv_idx,
        .arena = arena,
    };
    heap_buf_init(&nt->path);
    lsp_mirror_init(&nt->temp);
}

static void nav_text_destroy(NavText* nt) {
    heap_buf_destroy(&nt->path);
    lsp_mirror_destroy(&nt->temp);
}

static ExecStatus nav_text_load(NavText* nt, ByteSlice path) {
    ByteSlice cached = slice_from_parts(nt->path.data, nt->path.len);
    if (nt->loaded && slice_eq(cached, path)) {
        return STATUS_OK;
    }
    nt->loaded = false;
    nt->mirror = nullptr;
    nt->buffer = lfeat_find_buffer(nt->ws, nt->arena, path);
    nt->path.len = 0;
    ExecStatus st = heap_buf_append(&nt->path, path.ptr, path.len);
    if (st != STATUS_OK) {
        return st;
    }
    if (!buffer_id_is_null(nt->buffer)) {
        const BufferSlot* slot = ws_buffer_const(nt->ws, nt->buffer);
        if (slot->lsp.state == LSP_DOC_OPEN && slot->lsp.server == nt->srv_idx + 1U) {
            nt->mirror = &slot->lsp.mirror;
        } else {
            st = lsp_mirror_load_buffer(&nt->temp, &slot->buf);
            nt->mirror = st == STATUS_OK ? &nt->temp : nullptr;
        }
    } else {
        ArenaMark mark = arena_mark(nt->arena);
        HeapBuf data = { 0 };
        heap_buf_init(&data);
        st = fs_read_file(nt->arena, path, &data);
        if (st == STATUS_OK) {
            st = lsp_mirror_set_text(&nt->temp, slice_from_parts(data.data, data.len));
            nt->mirror = st == STATUS_OK ? &nt->temp : nullptr;
        }
        heap_buf_destroy(&data);
        arena_rewind(nt->arena, mark);
        st = st == STATUS_ERR_OOM ? st : STATUS_OK;
    }
    nt->loaded = nt->mirror != nullptr;
    return st == STATUS_ERR_OOM ? st : STATUS_OK;
}

static ByteSlice display_path(const LspServer* srv, ByteSlice path) {
    ByteSlice root = slice_from_parts(srv->root.data, srv->root.len);
    if (root.len > 0 && path.len > root.len + 1U && slice_starts_with(path, root)
        && path.ptr[root.len] == '/') {
        return slice_drop(path, root.len + 1U);
    }
    return path;
}

static ExecStatus append_number(HeapBuf* out, uint64_t value) {
    MsgBuf digits = { 0 };
    msgbuf_append_u64(&digits, value);
    return heap_buf_append(out, digits.data, digits.len);
}

static ExecStatus build_label(const NavText* nt, ByteSlice path, LspPos pos, HeapBuf* label) {
    label->len = 0;
    ByteSlice shown = display_path(nt->srv, path);
    ExecStatus st = heap_buf_append(label, shown.ptr, shown.len);
    if (st == STATUS_OK) {
        st = heap_buf_append(label, ":", 1);
    }
    if (st == STATUS_OK) {
        st = append_number(label, (uint64_t)pos.line + 1U);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(label, ": ", 2);
    }
    ByteSlice line = lsp_mirror_line(nt->mirror, pos.line);
    uint64_t skip = 0;
    while (skip < line.len && (line.ptr[skip] == ' ' || line.ptr[skip] == '\t')) {
        skip += 1U;
    }
    line = slice_take(slice_drop(line, skip), NAV_LABEL_TEXT_MAX);
    for (uint64_t i = 0; st == STATUS_OK && i < line.len; i += 1U) {
        uint8_t ch = line.ptr[i] == '\t' ? ' ' : line.ptr[i];
        st = heap_buf_append(label, &ch, 1);
    }
    return st;
}

static bool pos_in_text(const LspMirror* m, LspPos pos) {
    return pos.line < lsp_mirror_line_count(m);
}

/*
 * opens a target when needed and moves the cursor to its encoded position.
 *
 * the jump flag is set only after the editor accepts the cursor move. recoverable open and position
 * failures remain handled statuses; callers choose whether to show their diagnostics.
 * failure returns an allocation or navigation status.
 */
[[nodiscard]] static ExecStatus jump_single(
    Workspace* ws,
    uint32_t srv_idx,
    Arena* arena,
    NavText* nt,
    ByteSlice path,
    LspPos pos,
    bool notify,
    bool* jumped
) {
    *jumped = false;
    ExecStatus st = nav_text_load(nt, path);
    if (st != STATUS_OK) {
        return st;
    }
    if (buffer_id_is_null(nt->buffer)) {
        BufferId id = BUFFER_NULL;
        st = ws_open_file(ws, arena, path, &id);
        if (st == STATUS_ERR_OOM) {
            return st;
        }
        if (st != STATUS_OK) {
            if (notify) {
                lfeat_say(ws, srv_idx, "cannot open the target file");
            }
            return STATUS_OK;
        }
        nt->loaded = false;
        st = nav_text_load(nt, path);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (nt->mirror == nullptr || !pos_in_text(nt->mirror, pos) || buffer_id_is_null(nt->buffer)) {
        if (notify) {
            lfeat_say(ws, srv_idx, "target position is outside the file");
        }
        return STATUS_OK;
    }
    uint64_t byte = lsp_mirror_byte_from_pos(nt->mirror, nt->srv->enc, pos);
    st = lcmd_jump_buffer(ws, nt->buffer, byte);
    *jumped = st == STATUS_OK;
    return st;
}

static ExecStatus list_targets(
    Workspace* ws,
    uint32_t srv_idx,
    Arena* arena,
    NavText* nt,
    const HeapBuf* uris,
    const HeapBuf* targets
) {
    HeapBuf strings = { 0 };
    HeapBuf items = { 0 };
    HeapBuf label = { 0 };
    HeapBuf path = { 0 };
    heap_buf_init(&strings);
    heap_buf_init(&items);
    heap_buf_init(&label);
    heap_buf_init(&path);
    ExecStatus st = STATUS_OK;
    uint64_t count = targets_count(targets);
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        const NavTarget* t = &targets_items(targets)[i];
        if (lsp_uri_to_path(slice_from_parts(uris->data + t->uri_off, t->uri_len), &path)
            != STATUS_OK) {
            continue;
        }
        ByteSlice path_slice = slice_from_parts(path.data, path.len);
        st = nav_text_load(nt, path_slice);
        if (st != STATUS_OK || nt->mirror == nullptr || !pos_in_text(nt->mirror, t->pos)) {
            continue;
        }
        uint64_t byte = lsp_mirror_byte_from_pos(nt->mirror, nt->srv->enc, t->pos);
        st = build_label(nt, path_slice, t->pos, &label);
        if (st == STATUS_OK) {
            st = picker_list_push(
                &strings, &items, slice_from_parts(label.data, label.len), path_slice,
                nt->buffer.raw, byte
            );
        }
    }
    if (st == STATUS_OK && items.len == 0) {
        lfeat_say(ws, srv_idx, "no usable locations");
    } else if (st == STATUS_OK) {
        st = picker_open_list(ws, PICKER_LOCATIONS, &strings, &items);
    }
    (void)arena;
    heap_buf_destroy(&path);
    heap_buf_destroy(&label);
    heap_buf_destroy(&items);
    heap_buf_destroy(&strings);
    return st;
}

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

void lfeat_on_navigate(
    Workspace* ws,
    uint32_t srv_idx,
    const LspPending* pending,
    yyjson_val* result
) {
    if (!lfeat_answer_in_place(ws, pending)) {
        return;
    }
    HeapBuf uris = { 0 };
    HeapBuf targets = { 0 };
    heap_buf_init(&uris);
    heap_buf_init(&targets);
    bool arena_ready = false;
    uint64_t count = 0;
    Arena arena = { 0 };
    NavText nt = { 0 };
    nav_text_init(&nt, ws, srv_idx, &arena);
    ExecStatus st = arena_init(&arena, NAV_ARENA_BYTES);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    arena_ready = true;
    st = collect_targets(result, &uris, &targets);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    count = targets_count(&targets);
    if (count == 0) {
        ws_set_message(ws, none_message(pending->kind));
    } else if (count == 1U) {
        const NavTarget* t = targets_items(&targets);
        HeapBuf path = { 0 };
        heap_buf_init(&path);
        st = lsp_uri_to_path(slice_from_parts(uris.data + t->uri_off, t->uri_len), &path);
        if (st == STATUS_OK) {
            bool did_jump = false;
            st = jump_single(
                ws, srv_idx, &arena, &nt, slice_from_parts(path.data, path.len), t->pos, true,
                &did_jump
            );
            (void)did_jump;
        } else if (st == STATUS_ERR_INVALID) {
            lfeat_say(ws, srv_idx, "target is not a local file");
            st = STATUS_OK;
        }
        heap_buf_destroy(&path);
    } else {
        st = list_targets(ws, srv_idx, &arena, &nt, &uris, &targets);
    }

cleanup:
    if (st == STATUS_ERR_OOM) {
        ws_set_message(ws, "out of memory");
    }
    nav_text_destroy(&nt);
    if (arena_ready) {
        arena_destroy(&arena);
    }
    heap_buf_destroy(&targets);
    heap_buf_destroy(&uris);
}

static LspReqKind req_kind_for(LfeatNav nav, const char** method, uint32_t* cap) {
    switch (nav) {
    case LFEAT_NAV_DEFINITION:
        *method = "textDocument/definition";
        *cap = LSP_CAP_DEFINITION;
        return LSP_REQ_DEFINITION;
    case LFEAT_NAV_DECLARATION:
        *method = "textDocument/declaration";
        *cap = LSP_CAP_DECLARATION;
        return LSP_REQ_DECLARATION;
    case LFEAT_NAV_TYPE_DEFINITION:
        *method = "textDocument/typeDefinition";
        *cap = LSP_CAP_TYPE_DEFINITION;
        return LSP_REQ_TYPE_DEFINITION;
    case LFEAT_NAV_REFERENCES:
        *method = "textDocument/references";
        *cap = LSP_CAP_REFERENCES;
        return LSP_REQ_REFERENCES;
    case LFEAT_NAV_IMPLEMENTATION:
        *method = "textDocument/implementation";
        *cap = LSP_CAP_IMPLEMENTATION;
        return LSP_REQ_IMPLEMENTATION;
    }
    *method = "textDocument/definition";
    *cap = LSP_CAP_DEFINITION;
    return LSP_REQ_DEFINITION;
}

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

/*
 * jumps to the first usable label-part location at the current exact anchor.
 *
 * locations are checked in display order against validated local file uris, loaded text and the
 * negotiated encoding. unusable entries are skipped so ordinary definition navigation can run.
 * failure returns an allocation or jump status; jumped reports whether a target was used.
 */
[[nodiscard]] static ExecStatus hint_definition(Workspace* ws, const LfCtx* ctx, bool* jumped) {
    *jumped = false;
    LspHints* hints = &ctx->doc->hints;
    uint64_t count = lsp_hint_location_count_at(hints, ctx->head);
    if (count == 0) {
        return STATUS_OK;
    }
    Arena arena = { 0 };
    ExecStatus st = arena_init(&arena, NAV_ARENA_BYTES);
    if (st != STATUS_OK) {
        return st;
    }
    NavText nt = { 0 };
    nav_text_init(&nt, ws, ctx->srv_idx, &arena);
    HeapBuf path = { 0 };
    heap_buf_init(&path);
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        ByteSlice uri = slice_empty();
        uint32_t line = 0;
        uint32_t character = 0;
        if (!lsp_hint_location_at(hints, ctx->head, i, &uri, &line, &character)) {
            continue;
        }
        path.len = 0;
        st = lsp_uri_to_path(uri, &path);
        if (st == STATUS_ERR_INVALID) {
            st = STATUS_OK;
            continue;
        }
        if (st != STATUS_OK) {
            break;
        }
        ByteSlice local_path = slice_from_parts(path.data, path.len);
        st = nav_text_load(&nt, local_path);
        if (st == STATUS_ERR_OOM) {
            break;
        }
        if (st != STATUS_OK || nt.mirror == nullptr || line >= lsp_mirror_line_count(nt.mirror)) {
            st = STATUS_OK;
            continue;
        }
        LspPos requested = { .line = line, .character = character };
        uint64_t byte = lsp_mirror_byte_from_pos(nt.mirror, nt.srv->enc, requested);
        LspPos actual = { 0 };
        if (!lsp_mirror_pos_from_byte(nt.mirror, nt.srv->enc, byte, &actual)
            || actual.line != requested.line || actual.character != requested.character) {
            continue;
        }
        bool did_jump = false;
        st = jump_single(ws, ctx->srv_idx, &arena, &nt, local_path, requested, false, &did_jump);
        if (st != STATUS_OK) {
            break;
        }
        if (did_jump) {
            *jumped = true;
            break;
        }
        st = STATUS_OK;
    }
    heap_buf_destroy(&path);
    nav_text_destroy(&nt);
    arena_destroy(&arena);
    return st;
}

/*
 * navigates to the requested language-server result.
 *
 * explicit definition navigation first tries exact-anchor inlay locations; all other navigation
 * kinds retain their regular request path. unsupported definition falls back to its existing
 * server-capability message.
 * failure returns the request or jump status.
 */
[[nodiscard]] ExecStatus lfeat_navigate(Workspace* ws, LfeatNav nav) {
    const char* method = nullptr;
    uint32_t cap = 0;
    LspReqKind kind = req_kind_for(nav, &method, &cap);
    LfCtx ctx = { 0 };
    if (!lfeat_context(ws, nav == LFEAT_NAV_DEFINITION ? 0U : cap, nav_what(nav), &ctx)) {
        return STATUS_OK;
    }
    if (nav == LFEAT_NAV_DEFINITION) {
        lfeat_supersede(ws, &ws->lspui.nav_req);
        bool jumped = false;
        ExecStatus st = hint_definition(ws, &ctx, &jumped);
        if (st != STATUS_OK || jumped) {
            return st;
        }
        if ((ctx.srv->caps & cap) != cap) {
            ws_set_message(ws, "go to definition is not supported by the server");
            return STATUS_OK;
        }
    }
    lfeat_supersede(ws, &ws->lspui.nav_req);
    LspRequest req = { 0 };
    yyjson_mut_val* params = nullptr;
    if (!lfeat_begin(ws, &ctx, kind, method, ctx.head, &req, &params)) {
        return STATUS_OK;
    }
    if (!lfeat_add_position(&req, params, "position", &ctx, ctx.head)) {
        lsp_request_abort(ws, &req);
        ws_set_message(ws, "cursor has no position");
        return STATUS_OK;
    }
    if (nav == LFEAT_NAV_REFERENCES) {
        yyjson_mut_val* context = yyjson_mut_obj_add_obj(req.json.doc, params, "context");
        if (context == nullptr
            || !yyjson_mut_obj_add_bool(req.json.doc, context, "includeDeclaration", true)) {
            lsp_request_abort(ws, &req);
            ws_set_message(ws, "out of memory");
            return STATUS_ERR_OOM;
        }
    }
    return lfeat_send(ws, &ctx, &req, &ws->lspui.nav_req, kind);
}
