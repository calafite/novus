/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-29
 */
#include "inspect.h"

#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex_internal.h"
#include "grammar/grammar.h"
#include "grammar/parse.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "overlay.h"
#include "script_bridge.h"
#include "snippet.h"
#include "session.h"
#include "syntax/lex.h"
#include "syntax/syntax.h"
#include "ws_bus.h"

#include <assert.h>

static constexpr u32 U64_MAX_DIGITS = 20U;
static const char INSPECT_TITLE[] = "*inspect*";
static const char INSPECT_USAGE[] =
    "usage: :inspect [all|buffers|commands|bus|overlays|lsp|grammars|plugins|snippets]";

typedef enum : u8 {
    INSPECT_ALL = 0,
    INSPECT_BUFFERS,
    INSPECT_COMMANDS,
    INSPECT_BUS,
    INSPECT_OVERLAYS,
    INSPECT_LSP,
    INSPECT_GRAMMARS,
    INSPECT_PLUGINS,
    INSPECT_SNIPPETS,
} InspectSection;

typedef struct {
    ByteBuffer* out;
    Arena* scratch;
    const Workspace* workspace;
    BufferId focused_buf;
    ViewId focused_view;
} InspectState;

/**
 * append a byte slice to the report buffer.
 *
 * @param out destination byte buffer.
 * @param text byte slice to append.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus put(ByteBuffer* out, ByteSlice text) {
    return byte_buffer_append(out, text);
}

/**
 * append a null-terminated C string to the report buffer.
 *
 * @param out destination byte buffer.
 * @param text null-terminated string to append.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus put_cstr(ByteBuffer* out, const char* text) {
    return put(out, slice_from_cstr(text));
}

/**
 * append an unsigned 64-bit integer formatted in base 10.
 *
 * @param out destination byte buffer.
 * @param value integer value to format.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus put_u64(ByteBuffer* out, u64 value) {
    u8 reversed[U64_MAX_DIGITS];
    u32 count = 0U;
    do {
        reversed[count] = u8_from_u64(static_cast(u64, '0') + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0U);
    u8 ordered[U64_MAX_DIGITS];
    for (u32 index = 0U; index < count; index += 1U) {
        ordered[index] = reversed[count - 1U - index];
    }
    return put(out, slice_from_parts(ordered, count));
}

/**
 * append a signed 32-bit integer formatted in base 10.
 *
 * @param out destination byte buffer.
 * @param value signed integer value to format.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus put_i32(ByteBuffer* out, i32 value) {
    i64 wide = static_cast(i64, value);
    if (wide < 0) {
        TRY(put_cstr(out, "-"));
        wide = -wide;
    }
    return put_u64(out, static_cast(u64, wide));
}

/**
 * compare two byte slices lexicographically for command name sorting.
 *
 * @param left first slice.
 * @param right second slice.
 * @return negative when left < right, zero when equal, positive otherwise.
 */
static i32 compare_slices(ByteSlice left, ByteSlice right) {
    u64 limit = min_u64(left.len, right.len);
    for (u64 index = 0U; index < limit; index += 1U) {
        if (left.ptr[index] < right.ptr[index]) {
            return -1;
        }
        if (left.ptr[index] > right.ptr[index]) {
            return 1;
        }
    }
    if (left.len < right.len) {
        return -1;
    }
    if (left.len > right.len) {
        return 1;
    }
    return 0;
}

/**
 * parse an optional :inspect section argument into its enum value.
 *
 * @param command parsed ex command.
 * @param out_section destination receiving the resolved section.
 * @return true when valid, false when the argument is unknown.
 */
static bool parse_section(const ExCommand* command, InspectSection* out_section) {
    if (command->arg_count == 0U) {
        *out_section = INSPECT_ALL;
        return true;
    }
    ByteSlice arg = command->args[0];
    if (slice_eq(arg, SLICE_LIT("all"))) {
        *out_section = INSPECT_ALL;
        return true;
    }
    if (slice_eq(arg, SLICE_LIT("buffers"))) {
        *out_section = INSPECT_BUFFERS;
        return true;
    }
    if (slice_eq(arg, SLICE_LIT("commands"))) {
        *out_section = INSPECT_COMMANDS;
        return true;
    }
    if (slice_eq(arg, SLICE_LIT("bus"))) {
        *out_section = INSPECT_BUS;
        return true;
    }
    if (slice_eq(arg, SLICE_LIT("overlays"))) {
        *out_section = INSPECT_OVERLAYS;
        return true;
    }
    if (slice_eq(arg, SLICE_LIT("lsp"))) {
        *out_section = INSPECT_LSP;
        return true;
    }
    if (slice_eq(arg, SLICE_LIT("grammars"))) {
        *out_section = INSPECT_GRAMMARS;
        return true;
    }
    if (slice_eq(arg, SLICE_LIT("plugins"))) {
        *out_section = INSPECT_PLUGINS;
        return true;
    }
    if (slice_eq(arg, SLICE_LIT("snippets"))) {
        *out_section = INSPECT_SNIPPETS;
        return true;
    }
    return false;
}

/**
 * append one formatted buffer entry line including syntax and grammar state.
 *
 * @param state snapshot state providing workspace and output buffer.
 * @param id live buffer identifier to format.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_buffer_row(const InspectState* state, BufferId id) {
    const Workspace* workspace = state->workspace;
    ByteBuffer* out = state->out;
    const BufferSlot* slot = ws_buffer_const(workspace, id);
    ByteSlice path = buffer_file_path(slot->buf);
    TRY(put_cstr(out, "  #"));
    TRY(put_u64(out, id.raw));
    TRY(put_cstr(out, " "));
    if (path.len > 0U) {
        TRY(put(out, path));
    } else {
        TRY(put_cstr(out, "[scratch]"));
    }
    if (ws_buffer_dirty(workspace, id)) {
        TRY(put_cstr(out, " dirty=yes bytes="));
    } else {
        TRY(put_cstr(out, " dirty=no bytes="));
    }
    TRY(put_u64(out, buffer_total_bytes(slot->buf)));
    TRY(put_cstr(out, " lines="));
    TRY(put_u64(out, buffer_line_count(slot->buf)));
    TRY(put_cstr(out, " syntax="));
    TRY(put(out, lexer_name(syntax_cache_kind(slot->syntax))));
    TRY(put_cstr(out, " grammar="));
    if (grammar_parse_is_active(slot->gparse)) {
        GrammarId gid = grammar_parse_lang(slot->gparse);
        TRY(put(out, grammar_lang_name(workspace->grammars, gid)));
    } else {
        TRY(put_cstr(out, "none"));
    }
    return put_cstr(out, "\n");
}

/**
 * format the buffers and views section into the report buffer.
 *
 * @param state snapshot state providing workspace, focus ids, and output buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_buffers(const InspectState* state) {
    const Workspace* workspace = state->workspace;
    ByteBuffer* out = state->out;
    TRY(put_cstr(out, "[buffers]\n"));
    TRY(put_cstr(out, "count: "));
    TRY(put_u64(out, ws_buffer_count(workspace)));
    TRY(put_cstr(out, "\nviews: "));
    TRY(put_u64(out, ws_view_count(workspace)));
    TRY(put_cstr(out, " (focused view: "));
    TRY(put_u64(out, state->focused_view.raw));
    TRY(put_cstr(out, ", buffer: "));
    TRY(put_u64(out, state->focused_buf.raw));
    TRY(put_cstr(out, ")\n"));
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        TRY(format_buffer_row(state, id));
    }
    return STATUS_OK;
}

/**
 * sort command registry indices lexicographically by primary command name.
 *
 * @param registry command registry handle.
 * @param order index array initialized with 0..count-1.
 * @param count number of entries in order.
 */
static void sort_cmd_order(const CommandRegistry* registry, u32* order, u32 count) {
    for (u32 index = 1U; index < count; index += 1U) {
        u32 key = order[index];
        ByteSlice key_name = cmd_reg_at(registry, key)->name;
        u32 pos = index;
        while (pos > 0U) {
            ByteSlice prev = cmd_reg_at(registry, order[pos - 1U])->name;
            if (compare_slices(prev, key_name) <= 0) {
                break;
            }
            order[pos] = order[pos - 1U];
            pos -= 1U;
        }
        order[pos] = key;
    }
}

/**
 * format one command registry entry line with optional alias and dynamic marker.
 *
 * @param out destination byte buffer.
 * @param view borrowed command snapshot.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_cmd_row(ByteBuffer* out, const CmdView* view) {
    TRY(put_cstr(out, "  "));
    TRY(put(out, view->name));
    if (view->alias.len > 0U) {
        TRY(put_cstr(out, " (alias: "));
        TRY(put(out, view->alias));
        TRY(put_cstr(out, ")"));
    }
    if (view->is_dynamic) {
        TRY(put_cstr(out, " [dynamic]"));
    }
    return put_cstr(out, "\n");
}

/**
 * format the registered commands section sorted by primary name.
 *
 * @param state snapshot state providing workspace, scratch arena, and output buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_commands(const InspectState* state) {
    const CommandRegistry* reg = ws_commands_const(state->workspace);
    ByteBuffer* out = state->out;
    u32 total = cmd_reg_count(reg);
    u32 dynamic = 0U;
    for (u32 index = 0U; index < total; index += 1U) {
        if (cmd_reg_at(reg, index)->is_dynamic) {
            dynamic += 1U;
        }
    }
    u32 builtins = total - dynamic;
    TRY(put_cstr(out, "[commands]\n"));
    TRY(put_cstr(out, "total: "));
    TRY(put_u64(out, total));
    TRY(put_cstr(out, " (builtin: "));
    TRY(put_u64(out, builtins));
    TRY(put_cstr(out, ", dynamic: "));
    TRY(put_u64(out, dynamic));
    TRY(put_cstr(out, ")\n"));
    if (total == 0U) {
        return STATUS_OK;
    }
    void* raw = nullptr;
    u64 bytes = static_cast(u64, total) * static_cast(u64, sizeof(u32));
    TRY(arena_alloc(state->scratch, bytes, static_cast(u64, alignof(u32)), &raw));
    u32* order = static_cast(u32*, raw);
    for (u32 index = 0U; index < total; index += 1U) {
        order[index] = index;
    }
    sort_cmd_order(reg, order, total);
    for (u32 index = 0U; index < total; index += 1U) {
        TRY(format_cmd_row(out, cmd_reg_at(reg, order[index])));
    }
    return STATUS_OK;
}

/**
 * format the workspace event bus subscriber section.
 *
 * @param state snapshot state providing workspace and output buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_bus(const InspectState* state) {
    const WsBus* bus = ws_bus_const(state->workspace);
    ByteBuffer* out = state->out;
    u32 count = ws_bus_count(bus);
    TRY(put_cstr(out, "[bus]\n"));
    TRY(put_cstr(out, "subscribers: "));
    TRY(put_u64(out, count));
    TRY(put_cstr(out, "\n"));
    for (u32 index = 0U; index < count; index += 1U) {
        const char* name = ws_bus_name_at(bus, index);
        TRY(put_cstr(out, "  "));
        if (name != nullptr && name[0] != '\0') {
            TRY(put_cstr(out, name));
        } else {
            TRY(put_cstr(out, "[unnamed]"));
        }
        TRY(put_cstr(out, "\n"));
    }
    return STATUS_OK;
}

/**
 * format the overlay stack section listing name, priority, and active status.
 *
 * @param state snapshot state providing workspace and output buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_overlays(const InspectState* state) {
    const OverlayStack* stack = ws_overlays_const(state->workspace);
    ByteBuffer* out = state->out;
    u32 count = overlay_stack_count(stack);
    TRY(put_cstr(out, "[overlays]\n"));
    TRY(put_cstr(out, "count: "));
    TRY(put_u64(out, count));
    TRY(put_cstr(out, "\n"));
    for (u32 index = 0U; index < count; index += 1U) {
        OverlayInfo info = overlay_stack_info_at(stack, index);
        TRY(put_cstr(out, "  "));
        if (info.name != nullptr) {
            TRY(put_cstr(out, info.name));
        } else {
            TRY(put_cstr(out, "[unnamed]"));
        }
        TRY(put_cstr(out, " priority="));
        TRY(put_i32(out, info.priority));
        if (info.active) {
            TRY(put_cstr(out, " status=active\n"));
        } else {
            TRY(put_cstr(out, " status=idle\n"));
        }
    }
    return STATUS_OK;
}

/**
 * map an LSP server lifecycle state to its display label.
 *
 * @param state server lifecycle state enum value.
 * @return static lowercase state label.
 */
static const char* server_state_name(LspServerState state) {
    switch (state) {
    case LSP_SRV_FREE:
        return "free";
    case LSP_SRV_STARTING:
        return "starting";
    case LSP_SRV_RUNNING:
        return "running";
    case LSP_SRV_STOPPING:
        return "stopping";
    }
    return "unknown";
}

/**
 * append configured LSP server rows and return the total configured count.
 *
 * @param lsp lsp coordinator handle.
 * @param out destination byte buffer.
 * @param out_count non-null output receiving configured server count.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_lsp_configs(
    const Lsp* lsp,
    ByteBuffer* out,
    u32* out_count
) {
    u32 count = 0U;
    for (u32 index = 0U; index < LSP_CONFIGS_MAX; index += 1U) {
        LspConfigInfo info = { 0 };
        if (lsp_config_info(lsp, index, &info)) {
            count += 1U;
        }
    }
    *out_count = count;
    TRY(put_cstr(out, "configured: "));
    TRY(put_u64(out, count));
    TRY(put_cstr(out, "\n"));
    for (u32 index = 0U; index < LSP_CONFIGS_MAX; index += 1U) {
        LspConfigInfo info = { 0 };
        if (!lsp_config_info(lsp, index, &info)) {
            continue;
        }
        TRY(put_cstr(out, "  "));
        TRY(put(out, info.lang));
        TRY(put_cstr(out, ": "));
        TRY(put(out, info.command));
        if (info.crashes > 0U) {
            TRY(put_cstr(out, " (crashes: "));
            TRY(put_u64(out, info.crashes));
            TRY(put_cstr(out, ")"));
        }
        TRY(put_cstr(out, "\n"));
    }
    return STATUS_OK;
}

/**
 * format the LSP configuration and live server section.
 *
 * @param state snapshot state providing workspace and output buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_lsp(const InspectState* state) {
    const Lsp* lsp = state->workspace->lsp;
    ByteBuffer* out = state->out;
    TRY(put_cstr(out, "[lsp]\n"));
    if (lsp_supported()) {
        TRY(put_cstr(out, "supported: yes\n"));
    } else {
        TRY(put_cstr(out, "supported: no\n"));
    }
    u32 cfg_count = 0U;
    TRY(format_lsp_configs(lsp, out, &cfg_count));
    static_cast(void, cfg_count);
    u32 srv_count = 0U;
    for (u32 index = 0U; index < LSP_SERVERS_MAX; index += 1U) {
        LspServerInfo info = { 0 };
        if (lsp_server_info(lsp, index, &info)) {
            srv_count += 1U;
        }
    }
    TRY(put_cstr(out, "running: "));
    TRY(put_u64(out, srv_count));
    TRY(put_cstr(out, "\n"));
    for (u32 index = 0U; index < LSP_SERVERS_MAX; index += 1U) {
        LspServerInfo info = { 0 };
        if (!lsp_server_info(lsp, index, &info)) {
            continue;
        }
        TRY(put_cstr(out, "  "));
        TRY(put(out, info.lang));
        TRY(put_cstr(out, ": "));
        TRY(put_cstr(out, server_state_name(info.state)));
        TRY(put_cstr(out, " (pending: "));
        TRY(put_u64(out, info.pending_count));
        TRY(put_cstr(out, ")\n"));
    }
    return STATUS_OK;
}

/**
 * format the declared and loaded tree-sitter grammars section.
 *
 * @param state snapshot state providing workspace and output buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_grammars(const InspectState* state) {
    const GrammarRegistry* grammars = state->workspace->grammars;
    ByteBuffer* out = state->out;
    u32 declared = grammar_registry_count(grammars);
    u32 loaded = 0U;
    for (GrammarId id = grammar_next_id(grammars, GRAMMAR_NULL); !grammar_id_is_null(id);
         id = grammar_next_id(grammars, id)) {
        if (grammar_lang_is_loaded(grammars, id)) {
            loaded += 1U;
        }
    }
    TRY(put_cstr(out, "[grammars]\n"));
    if (grammar_supported()) {
        TRY(put_cstr(out, "supported: yes\n"));
    } else {
        TRY(put_cstr(out, "supported: no\n"));
    }
    TRY(put_cstr(out, "declared: "));
    TRY(put_u64(out, declared));
    TRY(put_cstr(out, " (loaded: "));
    TRY(put_u64(out, loaded));
    TRY(put_cstr(out, ")\n"));
    for (GrammarId id = grammar_next_id(grammars, GRAMMAR_NULL); !grammar_id_is_null(id);
         id = grammar_next_id(grammars, id)) {
        TRY(put_cstr(out, "  "));
        TRY(put(out, grammar_lang_name(grammars, id)));
        if (grammar_lang_is_loaded(grammars, id)) {
            TRY(put_cstr(out, " loaded=yes"));
        } else {
            TRY(put_cstr(out, " loaded=no"));
        }
        if (grammar_lang_has_highlights(grammars, id)) {
            TRY(put_cstr(out, " highlights=yes\n"));
        } else {
            TRY(put_cstr(out, " highlights=no\n"));
        }
    }
    return STATUS_OK;
}

/**
 * format the Ruby plugins section into the report buffer.
 *
 * @param state snapshot state providing workspace and output buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_plugins(const InspectState* state) {
    return script_bridge_format_plugins(state->workspace, state->out);
}

/**
 * format every active snippet definition without exposing provider internals.
 *
 * @param state snapshot state providing workspace and output buffer.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_snippets(const InspectState* state) {
    TRY(put_cstr(state->out, "[snippets]\n"));
    u32 index = 0U;
    SnipView view = { 0 };
    while (snip_reg_next_any(state->workspace->snippets, &index, &view)) {
        TRY(put_cstr(state->out, "  "));
        TRY(put(state->out, view.name));
        if (view.lang.len == 0U) {
            TRY(put_cstr(state->out, " lang=all"));
        } else {
            TRY(put_cstr(state->out, " lang="));
            TRY(put(state->out, view.lang));
        }
        TRY(put_cstr(state->out, " owner="));
        TRY(put_u64(state->out, view.owner));
        TRY(put_cstr(state->out, " id="));
        TRY(put_u64(state->out, view.id));
        TRY(put_cstr(state->out, "\n"));
    }
    return STATUS_OK;
}

/**
 * render the requested section or all sections into state->out.
 *
 * @param state snapshot state providing workspace, scratch arena, and output buffer.
 * @param section selected inspector section.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_report(const InspectState* state, InspectSection section) {
    switch (section) {
    case INSPECT_ALL:
        TRY(format_buffers(state));
        TRY(put_cstr(state->out, "\n"));
        TRY(format_commands(state));
        TRY(put_cstr(state->out, "\n"));
        TRY(format_bus(state));
        TRY(put_cstr(state->out, "\n"));
        TRY(format_overlays(state));
        TRY(put_cstr(state->out, "\n"));
        TRY(format_lsp(state));
        TRY(put_cstr(state->out, "\n"));
        TRY(format_grammars(state));
        TRY(put_cstr(state->out, "\n"));
        TRY(format_plugins(state));
        TRY(put_cstr(state->out, "\n"));
        return format_snippets(state);
    case INSPECT_BUFFERS:
        return format_buffers(state);
    case INSPECT_COMMANDS:
        return format_commands(state);
    case INSPECT_BUS:
        return format_bus(state);
    case INSPECT_OVERLAYS:
        return format_overlays(state);
    case INSPECT_LSP:
        return format_lsp(state);
    case INSPECT_GRAMMARS:
        return format_grammars(state);
    case INSPECT_PLUGINS:
        return format_plugins(state);
    case INSPECT_SNIPPETS:
        return format_snippets(state);
    }
    return STATUS_OK;
}

/**
 * locate an existing *inspect* scratch buffer without colliding with disk files.
 *
 * @param workspace active editor workspace.
 * @return matching buffer identifier, or BUFFER_NULL when absent.
 */
static BufferId find_inspect_buf(const Workspace* workspace) {
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        if (byte_buffer_length(slot->real_path) != 0U) {
            continue;
        }
        if (slice_eq(buffer_file_path(slot->buf), slice_from_cstr(INSPECT_TITLE))) {
            return id;
        }
    }
    return BUFFER_NULL;
}

/**
 * create or reuse *inspect*, replace its contents, mark it saved, and show it.
 *
 * @param workspace active editor workspace.
 * @param content formatted inspector report text.
 * @return success status STATUS_OK, or a buffer allocation or switch error.
 */
[[nodiscard]] static ExecStatus show_inspect_buf(Workspace* workspace, ByteSlice content) {
    BufferId id = find_inspect_buf(workspace);
    bool created = false;
    if (buffer_id_is_null(id)) {
        TRY(ws_new_scratch(workspace, &id));
        created = true;
        ExecStatus path_status =
            buffer_set_path(ws_buffer(workspace, id)->buf, slice_from_cstr(INSPECT_TITLE));
        if (path_status != STATUS_OK) {
            static_cast(void, ws_close_buffer(workspace, id, true));
            return path_status;
        }
    }
    BufferSlot* slot = ws_buffer(workspace, id);
    BufferApplySpec spec = {
        .delete_length = buffer_total_bytes(slot->buf),
        .text = content,
    };
    ExecStatus status = buffer_apply_edit(slot->buf, spec, nullptr);
    if (status != STATUS_OK) {
        if (created) {
            static_cast(void, ws_close_buffer(workspace, id, true));
        }
        return status;
    }
    buffer_mark_saved(slot->buf);
    ViewId focus = session_focus(workspace->session);
    for (ViewId view_id = ws_next_view(workspace, VIEW_NULL); !view_id_is_null(view_id);
         view_id = ws_next_view(workspace, view_id)) {
        bool same_buf = buffer_id_eq(ws_view_const(workspace, view_id)->buffer, id);
        if (!view_id_eq(view_id, focus) && same_buf) {
            TRY(ws_bind_buffer(workspace, view_id, id));
        }
    }
    return ws_show_opened(workspace, focus, id);
}

/**
 * execute :inspect by snapshotting live runtime state into the *inspect* buffer.
 *
 * @param user_data workspace handle bound at registration time.
 * @param command active ex command execution context.
 * @return success status STATUS_OK, or an invalid-section or allocation error.
 */
static ExecStatus cmd_inspect(void* user_data, const ExCmdCtx* command) {
    Workspace* workspace = static_cast(Workspace*, user_data);
    InspectSection section = INSPECT_ALL;
    if (!parse_section(command->command, &section)) {
        ws_set_error(workspace, INSPECT_USAGE);
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* text = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0U, &text));
    const View* focused_view = ws_focused_view_const(workspace);
    InspectState state = {
        .out = text,
        .scratch = command->scratch,
        .workspace = workspace,
        .focused_buf = focused_view->buffer,
        .focused_view = session_focus(workspace->session),
    };
    ExecStatus status = format_report(&state, section);
    if (status == STATUS_OK) {
        status = show_inspect_buf(workspace, byte_buffer_slice(text));
    }
    byte_buffer_destroy(text);
    return status;
}

/**
 * register the :inspect command in registry with workspace as its bound context.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle bound to the command callback.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus inspect_register(CommandRegistry* registry, Workspace* workspace) {
    assert(registry != nullptr);
    assert(workspace != nullptr);
    CmdSpec spec = {
        .name = SLICE_LIT("inspect"),
        .min_args = 0U,
        .max_args = 1U,
        .flags = EX_CMD_CHECK_ARGC,
        .usage = slice_from_cstr(INSPECT_USAGE),
        .complete_kind = EX_ARG_NONE,
        .run = cmd_inspect,
        .context = workspace,
        .is_dynamic = true,
    };
    return cmd_reg_add(registry, &spec);
}
