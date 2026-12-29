/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "fault_allocator.h"
#include "keymap.h"
#include "script/script.h"
#include "script_bridge.h"
#include "selection/selection.h"
#include "term/input.h"
#include "test_harness.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <string.h>

#ifndef NOVUS_SOURCE_DIR
#define NOVUS_SOURCE_DIR ".."
#endif

static constexpr u64 ARENA_CAP = 64ULL * 1024ULL;

/**
 * return true when the workspace status message equals expected.
 *
 * @param workspace active workspace handle.
 * @param expected expected null-terminated message string.
 * @return true when message bytes match expected exactly.
 */
static bool msg_is(const Workspace* workspace, const char* expected) {
    ByteSlice actual =
        slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len);
    return slice_eq(actual, slice_from_cstr(expected));
}

/**
 * check whether haystack contains the literal C string needle.
 *
 * @param haystack byte slice to search.
 * @param needle null-terminated substring to locate.
 * @return true when needle appears inside haystack.
 */
static bool slice_has(ByteSlice haystack, const char* needle) {
    ByteSlice sub = slice_from_cstr(needle);
    if (sub.len == 0U) {
        return true;
    }
    if (sub.len > haystack.len) {
        return false;
    }
    u64 last = haystack.len - sub.len;
    for (u64 idx = 0U; idx <= last; idx += 1U) {
        if (memcmp(haystack.ptr + idx, sub.ptr, sub.len) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * read the focused buffer contents into out.
 *
 * @param workspace active workspace handle.
 * @param out destination byte buffer cleared before reading.
 */
static void read_focused(const Workspace* workspace, ByteBuffer* out) {
    const Buffer* buf = ws_focused_buffer_const(workspace)->buf;
    u64 total = buffer_total_bytes(buf);
    byte_buffer_clear(out);
    TEST_ASSERT(byte_buffer_resize(out, total) == STATUS_OK);
    if (total > 0U) {
        TEST_ASSERT(buffer_read(buf, 0U, total, byte_buffer_mutable_data(out)) == STATUS_OK);
    }
}

/**
 * join dir and leaf with a single slash into out.
 *
 * @param dir directory path buffer.
 * @param leaf child filename slice.
 * @param out output buffer receiving the joined path.
 */
static void join_path(const ByteBuffer* dir, const char* leaf, ByteBuffer* out) {
    byte_buffer_clear(out);
    TEST_ASSERT(byte_buffer_append(out, byte_buffer_slice(dir)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, SLICE_LIT("/")) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(out, slice_from_cstr(leaf)) == STATUS_OK);
}

/**
 * overwrite a file on disk with text.
 *
 * @param frame scratch arena for path null-termination.
 * @param path target file path.
 * @param text UTF-8 bytes written to the file.
 */
static void write_file(Arena* frame, ByteSlice path, const char* text) {
    i32 fd = -1;
    TEST_ASSERT(fs_open_inplace(frame, path, 0644U, &fd) == STATUS_OK);
    TEST_ASSERT(fs_truncate(fd, 0U) == STATUS_OK);
    TEST_ASSERT(fs_write_all(fd, slice_from_cstr(text)) == STATUS_OK);
    fs_close(fd);
}

/**
 * execute an ex command formed from prefix concatenated with arg.
 *
 * @param ws active workspace handle.
 * @param frame scratch arena for dispatch.
 * @param prefix command prefix such as "plugin-load ".
 * @param arg path or name argument.
 * @return execution status returned by ex_exec_line.
 */
static ExecStatus exec_with_arg(Workspace* ws, Arena* frame, const char* prefix, ByteSlice arg) {
    ByteBuffer* line = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &line) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(line, slice_from_cstr(prefix)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(line, arg) == STATUS_OK);
    ExecStatus status = ex_exec_line(ws, frame, byte_buffer_slice(line));
    byte_buffer_destroy(line);
    return status;
}

/**
 * dispatch a single normal-mode character key event.
 *
 * @param ws active workspace handle.
 * @param frame scratch arena for dispatch.
 * @param codepoint Unicode key codepoint.
 */
static void send_key(Workspace* ws, Arena* frame, u32 codepoint) {
    InputEvent ev = {
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = KEY_CODEPOINT,
            .mods = 0U,
            .codepoint = codepoint,
        },
    };
    TEST_ASSERT(editor_handle_event(ws, &ev, 0U, frame) == STATUS_OK);
}

/**
 * dispatch a special non-character key event such as KEY_ENTER or KEY_DOWN.
 *
 * @param ws active workspace handle.
 * @param frame scratch arena for dispatch.
 * @param code special key code.
 */
static void send_key_code(Workspace* ws, Arena* frame, KeyCode code) {
    InputEvent ev = {
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = code,
            .mods = 0U,
            .codepoint = 0U,
        },
    };
    TEST_ASSERT(editor_handle_event(ws, &ev, 0U, frame) == STATUS_OK);
}

/**
 * overwrite the focused buffer with text in a single edit.
 *
 * @param ws active workspace handle.
 * @param text UTF-8 bytes replacing all existing buffer content.
 */
static void set_focused_text(Workspace* ws, const char* text) {
    Buffer* buf = ws_focused_buffer(ws)->buf;
    BufferApplySpec spec = {
        .offset = 0U,
        .delete_length = buffer_total_bytes(buf),
        .text = slice_from_cstr(text),
    };
    TEST_ASSERT(buffer_apply_edit(buf, spec, nullptr) == STATUS_OK);
}

/**
 * verify multi-file require_relative, dedup, keyword metadata, and plugin options.
 */
static void test_multifile_and_options(void) {
    TEST_ASSERT(script_supported());
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    ByteBuffer* root = nullptr;
    ByteBuffer* pdir = nullptr;
    ByteBuffer* helper = nullptr;
    ByteBuffer* init_rb = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &pdir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &helper) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &init_rb) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, root) == STATUS_OK);
    join_path(root, "multi", pdir);
    TEST_ASSERT(fs_mkdir(frame, byte_buffer_slice(pdir), 0755U) == STATUS_OK);
    join_path(pdir, "helper.rb", helper);
    join_path(pdir, "init.rb", init_rb);

    write_file(frame, byte_buffer_slice(helper), "$helper_loads = ($helper_loads || 0) + 1\n");
    write_file(
        frame, byte_buffer_slice(init_rb),
        "Novus.plugin('multi', version: '1.2.3', description: 'demo') do |p|\n"
        "  p.require_relative('helper')\n"
        "  p.require_relative('helper.rb')\n"
        "  greet = p.option(:greeting, 'hi')\n"
        "  flag = p.option(:enabled, true)\n"
        "  p.command('multi-info') do\n"
        "    "
        "Novus.message(\"#{p.name}:#{p.version}:#{$helper_loads}:#{p.config(:greeting)}:#{flag}\")"
        "\n"
        "  end\n"
        "  p.command('multi-greet') { Novus.message(p.config(:greeting) || greet) }\n"
        "end\n"
    );

    TEST_ASSERT(exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(pdir)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("multi-info")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "multi:1.2.3:1:hi:true"));
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.plugin_option('multi', :greeting, 'hey')"))
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("multi-greet")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "hey"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(init_rb)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(helper)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(pdir)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(root)));
    byte_buffer_destroy(init_rb);
    byte_buffer_destroy(helper);
    byte_buffer_destroy(pdir);
    byte_buffer_destroy(root);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify sandbox rejects .. traversal and symlink escapes outside plugin root.
 */
static void test_sandbox_escapes(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);
    u32 base_cmds = cmd_reg_count(ws_commands(ws));
    u32 base_subs = ws_bus_count(ws_bus_const(ws));

    ByteBuffer* root = nullptr;
    ByteBuffer* pdir = nullptr;
    ByteBuffer* outside = nullptr;
    ByteBuffer* sym = nullptr;
    ByteBuffer* init_rb = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &pdir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &outside) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &sym) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &init_rb) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, root) == STATUS_OK);
    join_path(root, "sandboxed", pdir);
    TEST_ASSERT(fs_mkdir(frame, byte_buffer_slice(pdir), 0755U) == STATUS_OK);
    join_path(root, "outside.rb", outside);
    join_path(pdir, "escape_sym.rb", sym);
    join_path(pdir, "init.rb", init_rb);

    write_file(frame, byte_buffer_slice(outside), "$escaped = true\n");
    TEST_ASSERT(
        fs_create_symlink(frame, byte_buffer_slice(outside), byte_buffer_slice(sym)) == STATUS_OK
    );

    write_file(
        frame, byte_buffer_slice(init_rb),
        "Novus.plugin('esc1', '0.1.0') do |p|\n"
        "  p.command('esc1-cmd') { Novus.message('bad') }\n"
        "  p.require_relative('../outside.rb')\n"
        "end\n"
    );
    TEST_ASSERT(
        exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(pdir)) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("esc1-cmd")) == nullptr);
    TEST_ASSERT(cmd_reg_count(ws_commands(ws)) == base_cmds);
    TEST_ASSERT(ws_bus_count(ws_bus_const(ws)) == base_subs);

    write_file(
        frame, byte_buffer_slice(init_rb),
        "Novus.plugin('esc2', '0.1.0') do |p|\n"
        "  p.command('esc2-cmd') { Novus.message('bad') }\n"
        "  p.on(:buf_saved) { |_e| }\n"
        "  p.require_relative('escape_sym')\n"
        "end\n"
    );
    TEST_ASSERT(
        exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(pdir)) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("esc2-cmd")) == nullptr);
    TEST_ASSERT(cmd_reg_count(ws_commands(ws)) == base_cmds);
    TEST_ASSERT(ws_bus_count(ws_bus_const(ws)) == base_subs);

    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.message(($escaped == true).to_s)"))
        == STATUS_OK
    );
    TEST_ASSERT(msg_is(ws, "false"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(init_rb)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(sym)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(outside)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(pdir)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(root)));
    byte_buffer_destroy(init_rb);
    byte_buffer_destroy(sym);
    byte_buffer_destroy(outside);
    byte_buffer_destroy(pdir);
    byte_buffer_destroy(root);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify load, keymap, event hook, :plugins, :inspect plugins, hot-reload, and unload.
 */
static void test_lifecycle_reload_unload(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);
    u32 base_cmds = cmd_reg_count(ws_commands(ws));
    u32 base_subs = ws_bus_count(ws_bus_const(ws));

    ByteBuffer* root = nullptr;
    ByteBuffer* pfile = nullptr;
    ByteBuffer* out = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &pfile) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &out) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, root) == STATUS_OK);
    join_path(root, "life.rb", pfile);

    write_file(
        frame, byte_buffer_slice(pfile),
        "$saves = 0\n"
        "$unloaded = 0\n"
        "Novus.plugin('life', '1.0.0', 'lifecycle test') do |p|\n"
        "  p.command('life-say') { Novus.message('v1') }\n"
        "  p.map(:normal, '<Space>z', 'life-say')\n"
        "  p.on(:buf_saved) { |_e| $saves += 1 }\n"
        "  p.on_unload { $unloaded += 1 }\n"
        "end\n"
    );

    KeyChord space = { .code = KEY_CODEPOINT, .codepoint = ' ' };
    KeyChord zkey = { .code = KEY_CODEPOINT, .codepoint = 'z' };
    TEST_ASSERT(keymap_lookup_binding(&ws->keymap, KEYMAP_SPACE, zkey).action == ACT_NONE);
    TEST_ASSERT(exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(pfile)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("life-say")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "v1"));
    send_key(ws, frame, space.codepoint);
    send_key(ws, frame, zkey.codepoint);
    TEST_ASSERT(msg_is(ws, "v1"));

    WsEvent saved = { .kind = WS_EVT_BUF_SAVED, .buffer = BUFFER_NULL, .view = VIEW_NULL };
    ws_bus_emit(ws->bus, &saved);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("eval Novus.message($saves.to_s)")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "1"));

    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugins")) == STATUS_OK);
    TEST_ASSERT(
        slice_eq(buffer_file_path(ws_focused_buffer_const(ws)->buf), SLICE_LIT("*plugins*"))
    );
    read_focused(ws, out);
    TEST_ASSERT(slice_has(byte_buffer_slice(out), "life v1.0.0 [LOADED] cmds=1 hooks=1 maps=1"));

    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("inspect plugins")) == STATUS_OK);
    read_focused(ws, out);
    TEST_ASSERT(slice_has(byte_buffer_slice(out), "[plugins]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(out), "life v1.0.0 [LOADED]"));

    write_file(
        frame, byte_buffer_slice(pfile),
        "Novus.plugin('life', '2.0.0', 'reloaded') do |p|\n"
        "  p.command('life-say') { Novus.message('v2') }\n"
        "  p.map(:normal, '<Space>z', 'life-say')\n"
        "  p.on(:buf_saved) { |_e| $saves += 10 }\n"
        "  p.on_unload { $unloaded += 1 }\n"
        "end\n"
    );
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugin-reload life")) == STATUS_OK);
    TEST_ASSERT(ws_bus_count(ws_bus_const(ws)) == base_subs + 1U);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("life-say")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "v2"));
    ws_bus_emit(ws->bus, &saved);
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.message(\"#{$saves}:#{$unloaded}\")"))
        == STATUS_OK
    );
    TEST_ASSERT(msg_is(ws, "11:1"));

    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugin-unload life")) == STATUS_OK);
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("life-say")) == nullptr);
    TEST_ASSERT(cmd_reg_count(ws_commands(ws)) == base_cmds);
    TEST_ASSERT(ws_bus_count(ws_bus_const(ws)) == base_subs);
    TEST_ASSERT(keymap_lookup_binding(&ws->keymap, KEYMAP_SPACE, zkey).action == ACT_NONE);
    ws_bus_emit(ws->bus, &saved);
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.message(\"#{$saves}:#{$unloaded}\")"))
        == STATUS_OK
    );
    TEST_ASSERT(msg_is(ws, "11:2"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(pfile)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(root)));
    byte_buffer_destroy(out);
    byte_buffer_destroy(pfile);
    byte_buffer_destroy(root);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify partial-load failure rolls back commands, hooks, and keymaps atomically.
 */
static void test_atomic_rollback(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);
    u32 base_cmds = cmd_reg_count(ws_commands(ws));
    u32 base_subs = ws_bus_count(ws_bus_const(ws));

    ByteBuffer* root = nullptr;
    ByteBuffer* bad = nullptr;
    ByteBuffer* out = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &bad) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &out) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, root) == STATUS_OK);
    join_path(root, "broken.rb", bad);
    write_file(
        frame, byte_buffer_slice(bad),
        "Novus.plugin('broken', '0.5.0') do |p|\n"
        "  p.command('broken-cmd') { Novus.message('nope') }\n"
        "  p.on(:buf_saved) { |_e| }\n"
        "  p.map(:normal, '<Space>q', 'broken-cmd')\n"
        "  p.on_unload { raise 'must not run' }\n"
        "  raise 'boom_load'\n"
        "end\n"
    );

    TEST_ASSERT(
        exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(bad)) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("broken-cmd")) == nullptr);
    TEST_ASSERT(cmd_reg_count(ws_commands(ws)) == base_cmds);
    TEST_ASSERT(ws_bus_count(ws_bus_const(ws)) == base_subs);
    KeyChord qkey = { .code = KEY_CODEPOINT, .codepoint = 'q' };
    TEST_ASSERT(keymap_lookup_binding(&ws->keymap, KEYMAP_SPACE, qkey).action == ACT_NONE);

    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugins")) == STATUS_OK);
    read_focused(ws, out);
    TEST_ASSERT(slice_has(byte_buffer_slice(out), "broken v0.5.0 [ERROR] cmds=0 hooks=0 maps=0"));
    TEST_ASSERT(slice_has(byte_buffer_slice(out), "error: boom_load"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(bad)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(root)));
    byte_buffer_destroy(out);
    byte_buffer_destroy(bad);
    byte_buffer_destroy(root);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify lexicographic auto-discovery and lazy VM creation on empty directories.
 */
static void test_discover_order_and_lazy(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    ByteBuffer* pdir = nullptr;
    ByteBuffer* beta = nullptr;
    ByteBuffer* alpha = nullptr;
    ByteBuffer* beta_init = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &pdir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &beta) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &alpha) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &beta_init) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, pdir) == STATUS_OK);

    TEST_ASSERT(script_bridge_discover_dir(ws, frame, byte_buffer_slice(pdir)) == STATUS_OK);
    TEST_ASSERT(ws->script == nullptr);

    join_path(pdir, "alpha.rb", alpha);
    join_path(pdir, "beta", beta);
    TEST_ASSERT(fs_mkdir(frame, byte_buffer_slice(beta), 0755U) == STATUS_OK);
    join_path(beta, "init.rb", beta_init);
    write_file(
        frame, byte_buffer_slice(alpha),
        "$order = ($order || []) << 'alpha'\n"
        "Novus.plugin('alpha', '1.0') { |p| p.command('alpha-ok') { Novus.message('a') } }\n"
    );
    write_file(
        frame, byte_buffer_slice(beta_init),
        "$order = ($order || []) << 'beta'\n"
        "Novus.plugin('beta', '1.0') { |p| p.command('beta-ok') { Novus.message('b') } }\n"
    );

    TEST_ASSERT(script_bridge_discover_dir(ws, frame, byte_buffer_slice(pdir)) == STATUS_OK);
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.message($order.join(','))")) == STATUS_OK
    );
    TEST_ASSERT(msg_is(ws, "alpha,beta"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(beta_init)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(beta)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(alpha)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(pdir)));
    byte_buffer_destroy(beta_init);
    byte_buffer_destroy(alpha);
    byte_buffer_destroy(beta);
    byte_buffer_destroy(pdir);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify duplicate plugin names from distinct source paths are rejected.
 */
static void test_name_conflict(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    ByteBuffer* root = nullptr;
    ByteBuffer* first = nullptr;
    ByteBuffer* second = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &first) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &second) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, root) == STATUS_OK);
    join_path(root, "first.rb", first);
    join_path(root, "second.rb", second);
    write_file(
        frame, byte_buffer_slice(first),
        "Novus.plugin('dup', '1.0') { |p| p.command('dup-a') { Novus.message('a') } }\n"
    );
    write_file(
        frame, byte_buffer_slice(second),
        "Novus.plugin('dup', '2.0') { |p| p.command('dup-b') { Novus.message('b') } }\n"
    );

    TEST_ASSERT(exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(first)) == STATUS_OK);
    TEST_ASSERT(
        exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(second)) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("dup-a")) != nullptr);
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("dup-b")) == nullptr);

    static_cast(void, fs_unlink(frame, byte_buffer_slice(second)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(first)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(root)));
    byte_buffer_destroy(second);
    byte_buffer_destroy(first);
    byte_buffer_destroy(root);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify the example word_count and todo_picker plugins load, execute, and unload cleanly.
 */
static void test_example_plugins(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);
    u32 base_cmds = cmd_reg_count(ws_commands(ws));
    u32 base_subs = ws_bus_count(ws_bus_const(ws));

    ByteBuffer* out = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0U, &out) == STATUS_OK);

    const char* wc_path = NOVUS_SOURCE_DIR "/docs/examples/plugins/word_count.rb";
    const char* todo_path = NOVUS_SOURCE_DIR "/docs/examples/plugins/todo_picker.rb";
    TEST_ASSERT(exec_with_arg(ws, frame, "plugin-load ", slice_from_cstr(wc_path)) == STATUS_OK);
    TEST_ASSERT(exec_with_arg(ws, frame, "plugin-load ", slice_from_cstr(todo_path)) == STATUS_OK);

    const char* sample =
        "intro line\ncherry\napple\nbanana\n# TODO: finish docs\n# FIXME: edge case\n";
    set_focused_text(ws, sample);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("wc")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "7L 13W 70B"));

    BufferId focused_id = ws_focused_view_const(ws)->buffer;
    WsEvent saved = {
        .kind = WS_EVT_BUF_SAVED,
        .buffer = focused_id,
        .view = VIEW_NULL,
    };
    ws_post_message(ws, SLICE_LIT("clear"));
    ws_bus_emit(ws->bus, &saved);
    TEST_ASSERT(msg_is(ws, "clear"));

    TEST_ASSERT(
        ex_exec_line(
            ws, frame, SLICE_LIT("eval Novus.plugin_option('word_count', 'notify_on_save', 'true')")
        )
        == STATUS_OK
    );
    ws_bus_emit(ws->bus, &saved);
    TEST_ASSERT(msg_is(ws, "7L 13W 70B"));

    View* view = ws_focused_view(ws);
    TEST_ASSERT(
        sel_set_assign_single(view->sel, (Selection){ .anchor = 11U, .head = 31U }) == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("sort-selections")) == STATUS_OK);
    read_focused(ws, out);
    TEST_ASSERT(slice_eq(
        byte_buffer_slice(out),
        SLICE_LIT("intro line\napple\nbanana\ncherry\n# TODO: finish docs\n# FIXME: edge case\n")
    ));
    send_key(ws, frame, 'u');
    read_focused(ws, out);
    TEST_ASSERT(slice_eq(byte_buffer_slice(out), slice_from_cstr(sample)));

    send_key(ws, frame, ' ');
    send_key(ws, frame, 't');
    TEST_ASSERT(ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_match_count(&ws->picker) == 2U);
    send_key_code(ws, frame, KEY_DOWN);
    send_key_code(ws, frame, KEY_ENTER);
    TEST_ASSERT(ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(sel_set_primary(ws_focused_view_const(ws)->sel).head == 51U);
    TEST_ASSERT(msg_is(ws, "line 6"));

    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugin-unload todo_picker")) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugin-unload word_count")) == STATUS_OK);
    TEST_ASSERT(cmd_reg_count(ws_commands(ws)) == base_cmds);
    TEST_ASSERT(ws_bus_count(ws_bus_const(ws)) == base_subs);
    KeyChord tkey = { .code = KEY_CODEPOINT, .codepoint = 't' };
    TEST_ASSERT(keymap_lookup_binding(&ws->keymap, KEYMAP_SPACE, tkey).action == ACT_NONE);

    byte_buffer_destroy(out);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * run all Ruby plugin lifecycle unit tests.
 *
 * @return zero on success.
 */
int main(void) {
    const TestCase cases[] = {
        { "multifile_and_options", test_multifile_and_options },
        { "sandbox_escapes", test_sandbox_escapes },
        { "lifecycle_reload_unload", test_lifecycle_reload_unload },
        { "atomic_rollback", test_atomic_rollback },
        { "discover_order_and_lazy", test_discover_order_and_lazy },
        { "name_conflict", test_name_conflict },
        { "example_plugins", test_example_plugins },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
