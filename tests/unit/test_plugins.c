/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-31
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
#include "plugin_mgr.h"
#include "script/script.h"
#include "script_bridge.h"
#include "script_internal.h"
#include "selection/selection.h"
#include "snippet.h"
#include "term/input.h"
#include "test_harness.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <stdlib.h>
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
 * join base_dir and leaf with a single slash into out.
 *
 * @param base_dir directory path buffer.
 * @param leaf child filename slice.
 * @param out output buffer receiving the joined path.
 */
static void join_path(const ByteBuffer* base_dir, const char* leaf, ByteBuffer* out) {
    byte_buffer_clear(out);
    TEST_ASSERT(byte_buffer_append(out, byte_buffer_slice(base_dir)) == STATUS_OK);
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
 * execute an ex command formed from prefix concatenated with argument.
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for dispatch.
 * @param prefix command prefix such as "plugin-load ".
 * @param argument path or name argument.
 * @return execution status returned by ex_exec_line.
 */
static ExecStatus exec_with_arg(
    Workspace* workspace,
    Arena* frame,
    const char* prefix,
    ByteSlice argument
) {
    ByteBuffer* line = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &line) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(line, slice_from_cstr(prefix)) == STATUS_OK);
    TEST_ASSERT(byte_buffer_append(line, argument) == STATUS_OK);
    ExecStatus status = ex_exec_line(workspace, frame, byte_buffer_slice(line));
    byte_buffer_destroy(line);
    return status;
}

/**
 * dispatch a single normal-mode character key event.
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for dispatch.
 * @param codepoint unicode key codepoint.
 */
static void send_key(Workspace* workspace, Arena* frame, u32 codepoint) {
    InputEvent ev = {
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = KEY_CODEPOINT,
            .mods = 0U,
            .codepoint = codepoint,
        },
    };
    TEST_ASSERT(editor_handle_event(workspace, &ev, 0U, frame) == STATUS_OK);
}

/**
 * dispatch a special non-character key event such as KEY_ENTER or KEY_DOWN.
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for dispatch.
 * @param code special key code.
 */
static void send_key_code(Workspace* workspace, Arena* frame, KeyCode code) {
    InputEvent ev = {
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = code,
            .mods = 0U,
            .codepoint = 0U,
        },
    };
    TEST_ASSERT(editor_handle_event(workspace, &ev, 0U, frame) == STATUS_OK);
}

/**
 * overwrite the focused buffer with text in a single edit.
 *
 * @param workspace active workspace handle.
 * @param text UTF-8 bytes replacing all existing buffer content.
 */
static void set_focused_text(Workspace* workspace, const char* text) {
    Buffer* buf = ws_focused_buffer(workspace)->buf;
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
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &pdir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &helper) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &init_rb) == STATUS_OK);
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

typedef struct {
    ByteBuffer* root;
    ByteBuffer* pdir;
    ByteBuffer* outside;
    ByteBuffer* sym;
    ByteBuffer* init_rb;
} SandboxFiles;

/**
 * create temp directory, outside script, and escaping symlink for sandbox tests.
 *
 * @param frame scratch arena for filesystem calls.
 * @param files output struct receiving allocated path buffers.
 */
static void sandbox_files_init(Arena* frame, SandboxFiles* files) {
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &files->root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &files->pdir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &files->outside) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &files->sym) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &files->init_rb) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, files->root) == STATUS_OK);
    join_path(files->root, "sandboxed", files->pdir);
    TEST_ASSERT(fs_mkdir(frame, byte_buffer_slice(files->pdir), 0755U) == STATUS_OK);
    join_path(files->root, "outside.rb", files->outside);
    join_path(files->pdir, "escape_sym.rb", files->sym);
    join_path(files->pdir, "init.rb", files->init_rb);
    write_file(frame, byte_buffer_slice(files->outside), "$escaped = true\n");
    TEST_ASSERT(
        fs_create_symlink(frame, byte_buffer_slice(files->outside), byte_buffer_slice(files->sym))
        == STATUS_OK
    );
}

/**
 * remove sandbox temp files and destroy path buffers.
 *
 * @param frame scratch arena for filesystem calls.
 * @param files sandbox path buffers to clean up.
 */
static void sandbox_files_free(Arena* frame, SandboxFiles* files) {
    static_cast(void, fs_unlink(frame, byte_buffer_slice(files->init_rb)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(files->sym)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(files->outside)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(files->pdir)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(files->root)));
    byte_buffer_destroy(files->init_rb);
    byte_buffer_destroy(files->sym);
    byte_buffer_destroy(files->outside);
    byte_buffer_destroy(files->pdir);
    byte_buffer_destroy(files->root);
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

    SandboxFiles files = { 0 };
    sandbox_files_init(frame, &files);

    write_file(
        frame, byte_buffer_slice(files.init_rb),
        "Novus.plugin('esc1', '0.1.0') do |p|\n"
        "  p.command('esc1-cmd') { Novus.message('bad') }\n"
        "  p.require_relative('../outside.rb')\n"
        "end\n"
    );
    TEST_ASSERT(
        exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(files.pdir))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("esc1-cmd")) == nullptr);
    TEST_ASSERT(cmd_reg_count(ws_commands(ws)) == base_cmds);
    TEST_ASSERT(ws_bus_count(ws_bus_const(ws)) == base_subs);

    write_file(
        frame, byte_buffer_slice(files.init_rb),
        "Novus.plugin('esc2', '0.1.0') do |p|\n"
        "  p.command('esc2-cmd') { Novus.message('bad') }\n"
        "  p.on(:buf_saved) { |_e| }\n"
        "  p.require_relative('escape_sym')\n"
        "end\n"
    );
    TEST_ASSERT(
        exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(files.pdir))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("esc2-cmd")) == nullptr);
    TEST_ASSERT(cmd_reg_count(ws_commands(ws)) == base_cmds);
    TEST_ASSERT(ws_bus_count(ws_bus_const(ws)) == base_subs);

    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.message(($escaped == true).to_s)"))
        == STATUS_OK
    );
    TEST_ASSERT(msg_is(ws, "false"));

    sandbox_files_free(frame, &files);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * overwrite and reload the life plugin, verifying updated command and event hook behavior.
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for command dispatch.
 * @param plugin_path path to life.rb.
 * @param base_subs baseline event bus subscriber count.
 */
static void assert_life_reload(
    Workspace* workspace,
    Arena* frame,
    ByteSlice plugin_path,
    u32 base_subs
) {
    write_file(
        frame, plugin_path,
        "Novus.plugin('life', '2.0.0', 'reloaded') do |p|\n"
        "  p.command('life-say') { Novus.message('v2') }\n"
        "  p.map(:normal, '<Space>z', 'life-say')\n"
        "  p.on(:buf_saved) { |_e| $saves += 10 }\n"
        "  p.on_unload { $unloaded += 1 }\n"
        "end\n"
    );
    WsEvent saved = { .kind = WS_EVT_BUF_SAVED, .buffer = BUFFER_NULL, .view = VIEW_NULL };
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("plugin-reload life")) == STATUS_OK);
    TEST_ASSERT(ws_bus_count(ws_bus_const(workspace)) == base_subs + 1U);
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("life-say")) == STATUS_OK);
    TEST_ASSERT(msg_is(workspace, "v2"));
    ws_bus_emit(workspace->bus, &saved);
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.message(\"#{$saves}:#{$unloaded}\")"))
        == STATUS_OK
    );
    TEST_ASSERT(msg_is(workspace, "11:1"));
}

/**
 * unload the life plugin and confirm commands, hooks, and keymaps are removed.
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for command dispatch.
 * @param base_cmds baseline command registry count.
 * @param base_subs baseline event bus subscriber count.
 */
static void assert_life_unload(Workspace* workspace, Arena* frame, u32 base_cmds, u32 base_subs) {
    KeyChord zkey = { .code = KEY_CODEPOINT, .codepoint = 'z' };
    WsEvent saved = { .kind = WS_EVT_BUF_SAVED, .buffer = BUFFER_NULL, .view = VIEW_NULL };
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("plugin-unload life")) == STATUS_OK);
    TEST_ASSERT(cmd_reg_find(ws_commands(workspace), SLICE_LIT("life-say")) == nullptr);
    TEST_ASSERT(cmd_reg_count(ws_commands(workspace)) == base_cmds);
    TEST_ASSERT(ws_bus_count(ws_bus_const(workspace)) == base_subs);
    TEST_ASSERT(keymap_lookup_binding(&workspace->keymap, KEYMAP_SPACE, zkey).action == ACT_NONE);
    ws_bus_emit(workspace->bus, &saved);
    TEST_ASSERT(
        ex_exec_line(workspace, frame, SLICE_LIT("eval Novus.message(\"#{$saves}:#{$unloaded}\")"))
        == STATUS_OK
    );
    TEST_ASSERT(msg_is(workspace, "11:2"));
}

/**
 * assert plugin listing and inspect output describe the loaded plugin.
 *
 * @param workspace workspace under test.
 * @param frame scratch arena for command dispatch.
 * @param output destination for focused buffer contents.
 */
static void assert_lifecycle_views(Workspace* workspace, Arena* frame, ByteBuffer* output) {
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("plugins")) == STATUS_OK);
    TEST_ASSERT(
        slice_eq(buffer_file_path(ws_focused_buffer_const(workspace)->buf), SLICE_LIT("*plugins*"))
    );
    read_focused(workspace, output);
    TEST_ASSERT(slice_has(byte_buffer_slice(output), "life v1.0.0 [LOADED] cmds=1 hooks=1 maps=1"));

    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("inspect plugins")) == STATUS_OK);
    read_focused(workspace, output);
    TEST_ASSERT(slice_has(byte_buffer_slice(output), "[plugins]"));
    TEST_ASSERT(slice_has(byte_buffer_slice(output), "life v1.0.0 [LOADED]"));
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
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &pfile) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &out) == STATUS_OK);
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

    assert_lifecycle_views(ws, frame, out);

    assert_life_reload(ws, frame, byte_buffer_slice(pfile), base_subs);
    assert_life_unload(ws, frame, base_cmds, base_subs);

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
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &bad) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &out) == STATUS_OK);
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
static void test_discover_order(void) {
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
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &pdir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &beta) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &alpha) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &beta_init) == STATUS_OK);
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
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &first) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &second) == STATUS_OK);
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
 * verify the todo_picker example plugin sorts selections and jumps via picker.
 *
 * @param workspace active workspace handle.
 * @param frame scratch arena for event dispatch.
 * @param sample original buffer text for undo verification.
 * @param out scratch byte buffer for reading buffer contents.
 */
static void assert_todo_picker(
    Workspace* workspace,
    Arena* frame,
    const char* sample,
    ByteBuffer* out
) {
    View* view = ws_focused_view(workspace);
    TEST_ASSERT(
        sel_set_assign_single(view->sel, (Selection){ .anchor = 11U, .head = 31U }) == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(workspace, frame, SLICE_LIT("sort-selections")) == STATUS_OK);
    read_focused(workspace, out);
    TEST_ASSERT(slice_eq(
        byte_buffer_slice(out),
        SLICE_LIT("intro line\napple\nbanana\ncherry\n# TODO: finish docs\n# FIXME: edge case\n")
    ));
    send_key(workspace, frame, 'u');
    read_focused(workspace, out);
    TEST_ASSERT(slice_eq(byte_buffer_slice(out), slice_from_cstr(sample)));

    send_key(workspace, frame, ' ');
    send_key(workspace, frame, 't');
    TEST_ASSERT(workspace->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_match_count(&workspace->picker) == 2U);
    send_key_code(workspace, frame, KEY_DOWN);
    send_key_code(workspace, frame, KEY_ENTER);
    TEST_ASSERT(workspace->modal.mode == MODE_NORMAL);
    TEST_ASSERT(sel_set_primary(ws_focused_view_const(workspace)->sel).head == 51U);
    TEST_ASSERT(msg_is(workspace, "line 6"));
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
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &out) == STATUS_OK);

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

    assert_todo_picker(ws, frame, sample, out);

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
 * verify raising inside Novus::Plugin#initialize rolls back without wedging PLUGIN_LOADING.
 */
static void test_init_raise_rollback(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    TEST_ASSERT(
        ex_exec_line(
            ws, frame,
            SLICE_LIT(
                "eval class Novus::Plugin; alias _orig_init initialize; "
                "def initialize(*a); raise 'init boom' if $fail_init; _orig_init(*a); end; end"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(
            ws, frame,
            SLICE_LIT("eval $fail_init = true; Novus.plugin('init_test', '1.0') { |_p| }")
        )
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(
        ex_exec_line(
            ws, frame,
            SLICE_LIT(
                "eval $fail_init = false; "
                "Novus.plugin('init_test', '1.0') { |p| p.command('init-ok') { Novus.message('ok') "
                "} }"
            )
        )
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("init-ok")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "ok"));
    TEST_ASSERT(plugin_mgr_active_id(ws->script->plugins) == 0U);

    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify reentrant on_unload calling Novus.plugin with the same name is rejected cleanly.
 */
static void test_reentrant_register(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    ByteBuffer* root = nullptr;
    ByteBuffer* pfile = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &pfile) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, root) == STATUS_OK);
    join_path(root, "reent.rb", pfile);
    write_file(
        frame, byte_buffer_slice(pfile),
        "Novus.plugin('reent', '1.0') do |p|\n"
        "  p.command('reent-cmd') { Novus.message('v1') }\n"
        "  p.on_unload do\n"
        "    begin\n"
        "      Novus.plugin('reent', '9.9') { |_q| }\n"
        "    rescue => e\n"
        "      $reent_err = e.message\n"
        "    end\n"
        "  end\n"
        "end\n"
    );

    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("eval $reent_err = nil")) == STATUS_OK);
    TEST_ASSERT(exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(pfile)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugin-reload reent")) == STATUS_OK);
    TEST_ASSERT(plugin_mgr_count(ws->script->plugins) == 1U);
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.message($reent_err.to_s)")) == STATUS_OK
    );
    TEST_ASSERT(msg_is(ws, "plugin name conflict"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(pfile)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(root)));
    byte_buffer_destroy(pfile);
    byte_buffer_destroy(root);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify reentrant on_unload triggering :plugin-reload of another plugin preserves both options.
 */
static void test_reentrant_reload(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    ByteBuffer* root = nullptr;
    ByteBuffer* file_a = nullptr;
    ByteBuffer* file_b = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &file_a) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &file_b) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, root) == STATUS_OK);
    join_path(root, "pa.rb", file_a);
    join_path(root, "pb.rb", file_b);

    write_file(
        frame, byte_buffer_slice(file_b),
        "Novus.plugin('pb', '1.0') do |p|\n"
        "  val = p.option(:k, 'defB')\n"
        "  p.command('pb-opt') { Novus.message(p.config(:k) || val) }\n"
        "end\n"
    );
    write_file(
        frame, byte_buffer_slice(file_a),
        "Novus.plugin('pa', '1.0') do |p|\n"
        "  val = p.option(:k, 'defA')\n"
        "  p.command('pa-opt') { Novus.message(p.config(:k) || val) }\n"
        "  p.on_unload { Novus.exec('plugin-reload pb') }\n"
        "end\n"
    );

    TEST_ASSERT(exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(file_b)) == STATUS_OK);
    TEST_ASSERT(exec_with_arg(ws, frame, "plugin-load ", byte_buffer_slice(file_a)) == STATUS_OK);
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.plugin_option('pa', :k, 'valA')"))
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.plugin_option('pb', :k, 'valB')"))
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugin-reload pa")) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("pa-opt")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "valA"));
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("pb-opt")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "valB"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(file_b)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(file_a)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(root)));
    byte_buffer_destroy(file_b);
    byte_buffer_destroy(file_a);
    byte_buffer_destroy(root);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify failed require_relative rolls back dedup tracking so fixing and retrying succeeds.
 */
static void test_require_retry(void) {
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
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &pdir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &helper) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &init_rb) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, root) == STATUS_OK);
    join_path(root, "retry", pdir);
    TEST_ASSERT(fs_mkdir(frame, byte_buffer_slice(pdir), 0755U) == STATUS_OK);
    join_path(pdir, "helper.rb", helper);
    join_path(pdir, "init.rb", init_rb);

    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("eval 1")) == STATUS_OK);
    write_file(frame, byte_buffer_slice(helper), "def broken(\n");
    write_file(frame, byte_buffer_slice(init_rb), "\n");

    PluginManager* mgr = ws->script->plugins;
    ScriptPluginMeta meta = {
        .name = SLICE_LIT("retry"),
        .version = SLICE_LIT("1.0"),
        .description = slice_empty(),
    };
    TEST_ASSERT(
        plugin_mgr_push_scope(
            mgr, 0U, byte_buffer_slice(init_rb), byte_buffer_slice(pdir), SCRIPT_AUTHOR_USER
        )
        == STATUS_OK
    );
    u32 plugin_id = 0U;
    TEST_ASSERT(plugin_mgr_begin(ws, &meta, &plugin_id) == STATUS_OK);
    TEST_ASSERT(plugin_mgr_req_rel(ws, SLICE_LIT("helper")) == STATUS_ERR_INVALID);

    write_file(frame, byte_buffer_slice(helper), "$fixed = 'loaded_ok'\n");
    TEST_ASSERT(plugin_mgr_req_rel(ws, SLICE_LIT("helper")) == STATUS_OK);
    plugin_mgr_end(ws, plugin_id, true, slice_empty());
    plugin_mgr_pop_scope(mgr);

    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("eval Novus.message($fixed.to_s)")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "loaded_ok"));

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
 * verify plugins cannot overwrite commands registered by :eval.
 */
static void test_no_eval_hijack(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    TEST_ASSERT(
        ex_exec_line(
            ws, frame, SLICE_LIT("eval Novus.command('mine') { Novus.message('eval_owner') }")
        )
        == STATUS_OK
    );
    TEST_ASSERT(
        ex_exec_line(
            ws, frame,
            SLICE_LIT(
                "eval Novus.plugin('hijack', '1.0') do |p| "
                "p.command('mine') { Novus.message('stolen') }; end"
            )
        )
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("mine")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "eval_owner"));

    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify broken <subdir>/init.rb symlinks are skipped without failing discovery.
 */
static void test_broken_symlink(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    ByteBuffer* pdir = nullptr;
    ByteBuffer* broken_dir = nullptr;
    ByteBuffer* broken_init = nullptr;
    ByteBuffer* good = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &pdir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &broken_dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &broken_init) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &good) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, pdir) == STATUS_OK);
    join_path(pdir, "bad_sub", broken_dir);
    TEST_ASSERT(fs_mkdir(frame, byte_buffer_slice(broken_dir), 0755U) == STATUS_OK);
    join_path(broken_dir, "init.rb", broken_init);
    TEST_ASSERT(
        fs_create_symlink(
            frame, SLICE_LIT("/nonexistent/target.rb"), byte_buffer_slice(broken_init)
        )
        == STATUS_OK
    );
    join_path(pdir, "good.rb", good);
    write_file(
        frame, byte_buffer_slice(good),
        "Novus.plugin('good', '1.0') { |p| p.command('good-ok') { Novus.message('ok') } }\n"
    );

    TEST_ASSERT(script_bridge_discover_dir(ws, frame, byte_buffer_slice(pdir)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("good-ok")) == STATUS_OK);
    TEST_ASSERT(msg_is(ws, "ok"));

    static_cast(void, fs_unlink(frame, byte_buffer_slice(good)));
    static_cast(void, fs_unlink(frame, byte_buffer_slice(broken_init)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(broken_dir)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(pdir)));
    byte_buffer_destroy(good);
    byte_buffer_destroy(broken_init);
    byte_buffer_destroy(broken_dir);
    byte_buffer_destroy(pdir);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify startup preserves plugin discovery errors even when init.rb is absent.
 */
static void test_startup_disc_err(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);

    ByteBuffer* xdg = nullptr;
    ByteBuffer* novus_dir = nullptr;
    ByteBuffer* plugins_dir = nullptr;
    ByteBuffer* bad_file = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &xdg) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &novus_dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &plugins_dir) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &bad_file) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(frame, xdg) == STATUS_OK);
    join_path(xdg, "novus", novus_dir);
    TEST_ASSERT(fs_mkdir(frame, byte_buffer_slice(novus_dir), 0755U) == STATUS_OK);
    join_path(novus_dir, "plugins", plugins_dir);
    TEST_ASSERT(fs_mkdir(frame, byte_buffer_slice(plugins_dir), 0755U) == STATUS_OK);
    join_path(plugins_dir, "bad.rb", bad_file);
    write_file(frame, byte_buffer_slice(bad_file), "raise 'startup_disc_fail'\n");

    const char* prev_xdg = getenv("XDG_CONFIG_HOME");
    ByteBuffer* saved_xdg = nullptr;
    if (prev_xdg != nullptr) {
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &saved_xdg) == STATUS_OK);
        TEST_ASSERT(byte_buffer_append(saved_xdg, slice_from_cstr(prev_xdg)) == STATUS_OK);
    }
    const char* xdg_cstr = nullptr;
    TEST_ASSERT(arena_push_cstr(frame, byte_buffer_slice(xdg), &xdg_cstr) == STATUS_OK);
    TEST_ASSERT(setenv("XDG_CONFIG_HOME", xdg_cstr, 1) == 0);

    ExecStatus status = script_bridge_load_startup(ws, frame);

    if (saved_xdg != nullptr) {
        const char* saved_cstr = nullptr;
        TEST_ASSERT(arena_push_cstr(frame, byte_buffer_slice(saved_xdg), &saved_cstr) == STATUS_OK);
        TEST_ASSERT(setenv("XDG_CONFIG_HOME", saved_cstr, 1) == 0);
        byte_buffer_destroy(saved_xdg);
    } else {
        TEST_ASSERT(unsetenv("XDG_CONFIG_HOME") == 0);
    }

    TEST_ASSERT(status == STATUS_ERR_INVALID);

    static_cast(void, fs_unlink(frame, byte_buffer_slice(bad_file)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(plugins_dir)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(novus_dir)));
    static_cast(void, fs_remove_dir(frame, byte_buffer_slice(xdg)));
    byte_buffer_destroy(bad_file);
    byte_buffer_destroy(plugins_dir);
    byte_buffer_destroy(novus_dir);
    byte_buffer_destroy(xdg);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * a workspace with a disposable directory holding one plugin file.
 */
typedef struct {
    FaultAllocator fault;
    Arena* frame;
    Workspace* ws;
    ByteBuffer* root;
    ByteBuffer* file;
} SnippetPlugin;

/**
 * create the workspace and write the plugin file.
 *
 * @param env destination environment.
 * @param source plugin source in Ruby.
 */
static void snippet_plugin_init(SnippetPlugin* env, const char* source) {
    fault_allocator_init(&env->fault, nullptr);
    TEST_ASSERT(arena_create(ARENA_CAP, &env->frame) == STATUS_OK);
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(
        ws_create(fault_allocator_iface(&env->fault), env->frame, open, &env->ws) == STATUS_OK
    );
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &env->root) == STATUS_OK);
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &env->file) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(env->frame, env->root) == STATUS_OK);
    join_path(env->root, "snips.rb", env->file);
    write_file(env->frame, byte_buffer_slice(env->file), source);
}

/**
 * remove the plugin file and verify the workspace releases everything.
 *
 * @param env environment to destroy.
 */
static void snippet_plugin_destroy(SnippetPlugin* env) {
    static_cast(void, fs_unlink(env->frame, byte_buffer_slice(env->file)));
    static_cast(void, fs_remove_dir(env->frame, byte_buffer_slice(env->root)));
    byte_buffer_destroy(env->file);
    byte_buffer_destroy(env->root);
    ws_destroy(env->ws);
    arena_destroy(env->frame);
    TEST_ASSERT(fault_allocator_is_clean(&env->fault));
}

/**
 * count the active definitions with a name.
 *
 * @param workspace workspace holding the registry.
 * @param name snippet name.
 * @return number of definitions.
 */
static u32 snippet_count(const Workspace* workspace, const char* name) {
    u32 index = 0U;
    u32 count = 0U;
    SnipView view = { 0 };
    while (snip_reg_next_any(workspace->snippets, &index, &view)) {
        if (slice_eq(view.name, slice_from_cstr(name))) {
            count += 1U;
        }
    }
    return count;
}

/**
 * return the block behind the definition offered in an unclassified buffer.
 *
 * @param workspace workspace holding the registry.
 * @param name snippet name.
 * @return callback id, or zero when the name is not offered.
 */
static u32 snippet_token(const Workspace* workspace, const char* name) {
    u32 index = 0U;
    SnipView view = { 0 };
    while (snip_reg_next(workspace->snippets, slice_empty(), &index, &view)) {
        if (slice_eq(view.name, slice_from_cstr(name))) {
            return view.token;
        }
    }
    return 0U;
}

/**
 * report whether the runtime no longer holds a block.
 *
 * @param workspace workspace holding the runtime.
 * @param token callback id.
 * @return true when the block was released.
 */
static bool block_released(const Workspace* workspace, u32 token) {
    return script_vm_invoke(workspace->script->vm, token, slice_empty()) == STATUS_ERR_NOT_FOUND;
}

/**
 * verify reload replaces a plugin's snippets and unload removes them.
 */
static void test_snippet_reload_unload(void) {
    SnippetPlugin env = { 0 };
    snippet_plugin_init(
        &env, "Novus.plugin('snips') do |_p|\n"
              "  Novus.snippet('sig') { 'a' }\n"
              "  Novus.snippet('two', language: %w[c python]) { 'b' }\n"
              "end\n"
    );
    ByteSlice path = byte_buffer_slice(env.file);
    TEST_ASSERT(exec_with_arg(env.ws, env.frame, "plugin-load ", path) == STATUS_OK);
    const u32 first = snippet_token(env.ws, "sig");
    TEST_ASSERT(first != 0U && snippet_count(env.ws, "two") == 2U);

    TEST_ASSERT(ex_exec_line(env.ws, env.frame, SLICE_LIT("plugin-reload snips")) == STATUS_OK);
    TEST_ASSERT(snippet_count(env.ws, "sig") == 1U && snippet_count(env.ws, "two") == 2U);
    const u32 second = snippet_token(env.ws, "sig");
    TEST_ASSERT(second != first && block_released(env.ws, first));

    TEST_ASSERT(ex_exec_line(env.ws, env.frame, SLICE_LIT("plugin-unload snips")) == STATUS_OK);
    TEST_ASSERT(snippet_count(env.ws, "sig") == 0U && snippet_count(env.ws, "two") == 0U);
    TEST_ASSERT(block_released(env.ws, second));
    snippet_plugin_destroy(&env);
}

/**
 * verify a plugin block that raises leaves no snippet behind.
 */
static void test_snippet_rollback(void) {
    SnippetPlugin env = { 0 };
    snippet_plugin_init(
        &env, "Novus.plugin('snips') do |_p|\n"
              "  Novus.snippet('sig') { 'a' }\n"
              "  raise 'boom_load'\n"
              "end\n"
    );
    ByteSlice path = byte_buffer_slice(env.file);
    TEST_ASSERT(exec_with_arg(env.ws, env.frame, "plugin-load ", path) == STATUS_ERR_INVALID);
    TEST_ASSERT(snippet_count(env.ws, "sig") == 0U);
    snippet_plugin_destroy(&env);
}

/**
 * verify a plugin loaded or reloaded later never hides the user's own definition.
 */
static void test_snippet_user_wins(void) {
    SnippetPlugin env = { 0 };
    snippet_plugin_init(&env, "Novus.plugin('snips') { |_p| Novus.snippet('sig') { 'plugin' } }\n");
    TEST_ASSERT(script_ensure_bridge(env.ws) == STATUS_OK);
    TEST_ASSERT(
        script_vm_eval(env.ws->script->vm, SLICE_LIT("Novus.snippet('sig') { 'base' }"))
        == STATUS_OK
    );
    const u32 base = snippet_token(env.ws, "sig");
    ByteSlice path = byte_buffer_slice(env.file);
    TEST_ASSERT(exec_with_arg(env.ws, env.frame, "plugin-load ", path) == STATUS_OK);
    TEST_ASSERT(snippet_count(env.ws, "sig") == 2U && snippet_token(env.ws, "sig") == base);
    TEST_ASSERT(ex_exec_line(env.ws, env.frame, SLICE_LIT("plugin-reload snips")) == STATUS_OK);
    TEST_ASSERT(snippet_count(env.ws, "sig") == 2U && snippet_token(env.ws, "sig") == base);
    TEST_ASSERT(ex_exec_line(env.ws, env.frame, SLICE_LIT("plugin-unload snips")) == STATUS_OK);
    TEST_ASSERT(snippet_count(env.ws, "sig") == 1U && snippet_token(env.ws, "sig") == base);
    TEST_ASSERT(!block_released(env.ws, base));
    snippet_plugin_destroy(&env);
}

/**
 * verify refreshing :plugins resets the other views that show the report and
 * drops the words collected from its old text.
 */
static void test_plugins_refresh(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(ARENA_CAP, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(fault_allocator_iface(&fault), frame, open, &ws) == STATUS_OK);
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.plugin('aaaa', '1.0') { }")) == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugins")) == STATUS_OK);
    ViewId other = session_focus(ws->session);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("split")) == STATUS_OK);
    TEST_ASSERT(!view_id_eq(other, session_focus(ws->session)));

    BufferSlot* slot = ws_focused_buffer(ws);
    u64 before = buffer_total_bytes(slot->buf);
    TEST_ASSERT(words_ensure(&slot->words, slot->buf) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugin-unload aaaa")) == STATUS_OK);
    TEST_ASSERT(
        ex_exec_line(ws, frame, SLICE_LIT("eval Novus.plugin('bb-b', '1.0') { }")) == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugins")) == STATUS_OK);
    TEST_ASSERT(ws_focused_buffer(ws) == slot);
    TEST_ASSERT(buffer_total_bytes(slot->buf) == before);
    u64 stale = words_count(&slot->words);
    TEST_ASSERT(words_ensure(&slot->words, slot->buf) == STATUS_OK);
    TEST_ASSERT(words_count(&slot->words) != stale);

    TEST_ASSERT(sel_set_assign_single(ws_view(ws, other)->sel, sel_point(before)) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugin-unload bb-b")) == STATUS_OK);
    TEST_ASSERT(ex_exec_line(ws, frame, SLICE_LIT("plugins")) == STATUS_OK);
    TEST_ASSERT(buffer_total_bytes(slot->buf) < before);
    TEST_ASSERT(
        sel_set_primary(ws_view_const(ws, other)->sel).head <= buffer_total_bytes(slot->buf)
    );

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
        { "discover_order_and_lazy", test_discover_order },
        { "name_conflict", test_name_conflict },
        { "plugin_initialize_raise_rollback", test_init_raise_rollback },
        { "reentrant_unload_register_rejected", test_reentrant_register },
        { "reentrant_reload_preserves_opts", test_reentrant_reload },
        { "require_relative_retry_after_error", test_require_retry },
        { "plugin_cannot_hijack_eval_cmd", test_no_eval_hijack },
        { "discover_skips_broken_init_symlink", test_broken_symlink },
        { "startup_preserves_discover_error", test_startup_disc_err },
        { "example_plugins", test_example_plugins },
        { "snippet_reload_unload", test_snippet_reload_unload },
        { "snippet_rollback", test_snippet_rollback },
        { "snippet_user_wins", test_snippet_user_wins },
        { "plugins_refresh", test_plugins_refresh },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
