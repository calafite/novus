/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-31
 */
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/clock.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor_test_util.h"
#include "ex.h"
#include "fault_allocator.h"
#include "plugin_mgr.h"
#include "script/script.h"
#include "script_bridge.h"
#include "script_internal.h"
#include "snippet.h"
#include "test_harness.h"
#include "ui/hit_map.h"
#include "ui/ui_options.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static constexpr u32 TREE_CAP = 16U;
static constexpr u64 PATH_CAP = 256U;
static constexpr u64 SOURCE_CAP = 2048U;

/**
 * a disposable directory and the entries created in it, removed newest first.
 */
typedef struct {
    Arena* arena;
    char root[PATH_CAP];
    char paths[TREE_CAP][PATH_CAP];
    bool dirs[TREE_CAP];
    u32 count;
} Tree;

/**
 * create the disposable root and publish it to the script runtime.
 *
 * @param tree destination tree.
 */
static void tree_init(Tree* tree) {
    *tree = (Tree){ 0 };
    TEST_ASSERT(arena_create(1U << 16, &tree->arena) == STATUS_OK);
    ByteBuffer* root = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &root) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(tree->arena, root) == STATUS_OK);
    ByteSlice path = byte_buffer_slice(root);
    TEST_ASSERT(path.len < PATH_CAP);
    memcpy(tree->root, path.ptr, path.len);
    byte_buffer_destroy(root);
}

/**
 * record a new entry below the root and return its full path.
 *
 * @param tree owning tree.
 * @param leaf path relative to the root.
 * @param is_dir true for a directory.
 * @return path slice borrowed from the tree.
 */
static ByteSlice tree_add(Tree* tree, const char* leaf, bool is_dir) {
    TEST_ASSERT(tree->count < TREE_CAP);
    char* path = tree->paths[tree->count];
    int length = snprintf(path, PATH_CAP, "%s/%s", tree->root, leaf);
    TEST_ASSERT(length > 0 && static_cast(u64, length) < PATH_CAP);
    tree->dirs[tree->count] = is_dir;
    tree->count += 1U;
    return slice_from_cstr(path);
}

/**
 * create a directory below the root.
 *
 * @param tree owning tree.
 * @param leaf path relative to the root.
 */
static void tree_dir(Tree* tree, const char* leaf) {
    TEST_ASSERT(fs_mkdir(tree->arena, tree_add(tree, leaf, true), 0700U) == STATUS_OK);
}

/**
 * write bytes to a file below the root.
 *
 * @param tree owning tree.
 * @param leaf path relative to the root.
 * @param contents exact file bytes.
 */
static void tree_bytes(Tree* tree, const char* leaf, ByteSlice contents) {
    i32 fd = -1;
    ByteSlice path = tree_add(tree, leaf, false);
    TEST_ASSERT(fs_open_inplace(tree->arena, path, 0600U, &fd) == STATUS_OK);
    TEST_ASSERT(fs_write_all(fd, contents) == STATUS_OK);
    fs_close(fd);
}

/**
 * write a text file below the root.
 *
 * @param tree owning tree.
 * @param leaf path relative to the root.
 * @param contents null-terminated file text.
 */
static void tree_file(Tree* tree, const char* leaf, const char* contents) {
    tree_bytes(tree, leaf, slice_from_cstr(contents));
}

/**
 * remove every recorded entry and the root.
 *
 * @param tree tree to release.
 */
static void tree_destroy(Tree* tree) {
    for (u32 index = tree->count; index > 0U; index -= 1U) {
        ByteSlice path = slice_from_cstr(tree->paths[index - 1U]);
        if (tree->dirs[index - 1U]) {
            static_cast(void, fs_remove_dir(tree->arena, path));
        } else {
            static_cast(void, fs_unlink(tree->arena, path));
        }
    }
    static_cast(void, fs_remove_dir(tree->arena, slice_from_cstr(tree->root)));
    arena_destroy(tree->arena);
}

/**
 * evaluate Ruby source in the fixture workspace.
 *
 * @param fx initialized editor fixture.
 * @param source null-terminated Ruby source.
 * @return status reported by the runtime.
 */
static ExecStatus ruby(Fx* fx, const char* source) {
    TEST_ASSERT(script_ensure_bridge(fx->ws) == STATUS_OK);
    return script_vm_eval(fx->ws->script->vm, slice_from_cstr(source));
}

/**
 * assert that Ruby source runs cleanly.
 *
 * @param fx initialized editor fixture.
 * @param source null-terminated Ruby source.
 */
static void ruby_ok(Fx* fx, const char* source) {
    ExecStatus status = ruby(fx, source);
    if (status != STATUS_OK) {
        fprintf(
            stderr, "ruby: %.*s\n", static_cast(int, fx->ws->msg_log->message_len),
            fx->ws->msg_log->message
        );
    }
    TEST_ASSERT(status == STATUS_OK);
}

/**
 * assert the current message, printing both texts on mismatch.
 *
 * @param fx initialized editor fixture.
 * @param expected expected message text.
 */
static void expect_message(const Fx* fx, const char* expected) {
    if (!fx_message_is(fx, expected)) {
        fprintf(
            stderr, "want: %s\nhave: %.*s\n", expected,
            static_cast(int, fx->ws->msg_log->message_len), fx->ws->msg_log->message
        );
    }
    TEST_ASSERT(fx_message_is(fx, expected));
}

/**
 * assert the text a Ruby expression converts to.
 *
 * @param fx initialized editor fixture.
 * @param expression null-terminated Ruby expression.
 * @param expected expected message text.
 */
static void expect_value(Fx* fx, const char* expression, const char* expected) {
    char source[SOURCE_CAP];
    int length = snprintf(source, sizeof(source), "Novus.message((%s).to_s)", expression);
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(source));
    ruby_ok(fx, source);
    expect_message(fx, expected);
}

/**
 * assert that a Ruby expression raises with exactly the expected message.
 *
 * @param fx initialized editor fixture.
 * @param expression null-terminated Ruby expression.
 * @param expected expected exception message.
 */
static void expect_raise(Fx* fx, const char* expression, const char* expected) {
    TEST_ASSERT(ruby(fx, expression) == STATUS_ERR_INVALID);
    expect_message(fx, expected);
}

/**
 * make the tree root visible to Ruby as a global.
 *
 * @param fx initialized editor fixture.
 * @param tree tree whose root is published.
 */
static void publish_root(Fx* fx, const Tree* tree) {
    char source[SOURCE_CAP];
    int length = snprintf(source, sizeof(source), "$root = '%s'", tree->root);
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(source));
    ruby_ok(fx, source);
}

/**
 * set or unset an environment variable.
 *
 * @param name variable name.
 * @param value new value, or null to unset.
 */
static void put_env(const char* name, const char* value) {
    if (value == nullptr) {
        TEST_ASSERT(unsetenv(name) == 0);
        return;
    }
    TEST_ASSERT(setenv(name, value, 1) == 0);
}

/**
 * verify Ruby can format the local time.
 */
static void test_time(void) {
    Fx fx;
    fx_init(&fx, "");
    expect_value(&fx, "Novus.time('a%%b')", "a%b");
    expect_value(&fx, "Novus.time('%Y-%m-%d').length", "10");
    fx_destroy(&fx);
}

/**
 * verify Ruby reads file bytes unchanged.
 */
static void test_read(void) {
    Fx fx;
    Tree tree;
    fx_init(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "plain", "one\r\ntwo\n");
    publish_root(&fx, &tree);
    expect_value(&fx, "Novus.read(\"#{$root}/plain\").inspect", "\"one\\r\\ntwo\\n\"");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify unreadable paths raise with the path and the reason.
 */
static void test_read_errors(void) {
    Fx fx;
    Tree tree;
    fx_init(&fx, "");
    tree_init(&tree);
    publish_root(&fx, &tree);
    expect_raise(&fx, "Novus.read('/nonexistent/x')", "cannot read /nonexistent/x: not found");
    expect_raise(&fx, "Novus.read('/')", "cannot read /: not a regular file");
    expect_raise(&fx, "Novus.read(\"/etc/host\\0name\")", "path contains NUL");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify a file past the read cap is rejected and one at the cap is not.
 */
static void test_read_cap(void) {
    Fx fx;
    Tree tree;
    fx_init(&fx, "");
    tree_init(&tree);
    ByteBuffer* big = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &big) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(big, 1024U * 1024U) == STATUS_OK);
    memset(byte_buffer_mutable_data(big), 'x', byte_buffer_length(big));
    tree_bytes(&tree, "full", byte_buffer_slice(big));
    TEST_ASSERT(byte_buffer_append(big, SLICE_LIT("x")) == STATUS_OK);
    tree_bytes(&tree, "over", byte_buffer_slice(big));
    byte_buffer_destroy(big);
    publish_root(&fx, &tree);
    expect_value(&fx, "Novus.read(\"#{$root}/full\").bytesize", "1048576");
    TEST_ASSERT(ruby(&fx, "Novus.read(\"#{$root}/over\")") == STATUS_ERR_INVALID);
    char want[SOURCE_CAP];
    TEST_ASSERT(
        snprintf(want, sizeof(want), "cannot read %s/over: larger than 1 MiB", tree.root) > 0
    );
    expect_message(&fx, want);
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify a leading tilde names the home directory.
 */
static void test_read_home(void) {
    Fx fx;
    Tree tree;
    fx_init(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "note", "homely");
    const char* saved = getenv("HOME");
    char home[PATH_CAP] = { 0 };
    if (saved != nullptr) {
        TEST_ASSERT(snprintf(home, sizeof(home), "%s", saved) >= 0);
    }
    put_env("HOME", tree.root);
    expect_value(&fx, "Novus.read('~/note')", "homely");
    put_env("HOME", home);
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify a listing is sorted and marks directories.
 */
static void test_list_dir(void) {
    Fx fx;
    Tree tree;
    fx_init(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "b", "");
    tree_dir(&tree, "c");
    tree_file(&tree, "a b", "");
    publish_root(&fx, &tree);
    expect_value(&fx, "Novus.list_dir($root).inspect", "[\"a b\", \"b\", \"c/\"]");
    expect_value(&fx, "Novus.list_dir(\"#{$root}/c\").inspect", "[]");
    expect_raise(&fx, "Novus.list_dir('/nonexistent/x')", "cannot list /nonexistent/x: not found");
    expect_raise(
        &fx, "Novus.list_dir('/etc/hostname')", "cannot list /etc/hostname: not a directory"
    );
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify a path maps to its language, or to nil when unrecognised.
 */
static void test_language_for(void) {
    Fx fx;
    fx_init(&fx, "");
    expect_value(&fx, "Novus.language_for('/x/a.c')", "c");
    expect_value(&fx, "Novus.language_for('a.py')", "python");
    expect_value(&fx, "Novus.language_for('a.txt').inspect", "nil");
    fx_destroy(&fx);
}

/**
 * verify a buffer reports the language used for snippet matching.
 */
static void test_buffer_language(void) {
    Fx fx;
    Tree tree;
    fx_init(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "a.py", "");
    publish_root(&fx, &tree);
    expect_value(&fx, "Novus.buffer.language.inspect", "nil");
    ruby_ok(&fx, "Novus.open(\"#{$root}/a.py\")");
    expect_value(&fx, "Novus.buffer.language", "python");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify the configuration directory has no trailing slash.
 */
static void test_config_dir(void) {
    Fx fx;
    fx_init(&fx, "");
    const char* saved = getenv("XDG_CONFIG_HOME");
    char previous[PATH_CAP] = { 0 };
    bool had = saved != nullptr;
    if (had) {
        TEST_ASSERT(snprintf(previous, sizeof(previous), "%s", saved) >= 0);
    }
    put_env("XDG_CONFIG_HOME", "/tmp/xdg");
    expect_value(&fx, "Novus.config_dir", "/tmp/xdg/novus");
    if (had) {
        put_env("XDG_CONFIG_HOME", previous);
    } else {
        put_env("XDG_CONFIG_HOME", nullptr);
    }
    fx_destroy(&fx);
}

/**
 * create a fixture whose completion popup opens while typing.
 *
 * @param fx destination fixture.
 * @param text initial buffer text.
 */
static void snip_fx(Fx* fx, const char* text) {
    fx_init(fx, text);
    fx->ws->options.auto_completion = true;
}

/**
 * count the active definitions with a name and capture the newest match.
 *
 * @param fx fixture holding the registry.
 * @param name snippet name.
 * @param out_view destination for the last match.
 * @return number of definitions with the name.
 */
static u32 definitions(const Fx* fx, const char* name, SnipView* out_view) {
    u32 index = 0U;
    u32 count = 0U;
    SnipView view = { 0 };
    while (snip_reg_next_any(fx->ws->snippets, &index, &view)) {
        if (slice_eq(view.name, slice_from_cstr(name))) {
            *out_view = view;
            count += 1U;
        }
    }
    return count;
}

/**
 * report whether a name is offered in a buffer of the given language.
 *
 * @param fx fixture holding the registry.
 * @param name snippet name.
 * @param language language name, or empty for an unclassified buffer.
 * @return true when the definition is visible.
 */
static bool visible(const Fx* fx, const char* name, const char* language) {
    u32 index = 0U;
    SnipView view = { 0 };
    while (snip_reg_next(fx->ws->snippets, slice_from_cstr(language), &index, &view)) {
        if (slice_eq(view.name, slice_from_cstr(name))) {
            return true;
        }
    }
    return false;
}

/**
 * define a snippet, type its trigger, and accept it.
 *
 * @param fx fixture with automatic completion on an empty buffer.
 * @param definition source defining a snippet named t.
 */
static void accept_snippet(Fx* fx, const char* definition) {
    ruby_ok(fx, definition);
    keys(fx, "i@t<Tab>");
}

/**
 * verify a Ruby snippet is accepted by typing and places the cursor at its marker.
 */
static void test_accept(void) {
    Fx fx;
    snip_fx(&fx, "");
    accept_snippet(&fx, "Novus.snippet('t') { |s| \"hello #{s.cursor}world\" }");
    keys(&fx, "X<Esc>");
    FX_TEXT(&fx, "hello Xworld");
    fx_destroy(&fx);
}

/**
 * verify a block without a marker leaves the cursor after the text.
 */
static void test_accept_unmarked(void) {
    Fx fx;
    snip_fx(&fx, "");
    accept_snippet(&fx, "Novus.snippet('t') { 'plain' }");
    keys(&fx, "!<Esc>");
    FX_TEXT(&fx, "plain!");
    fx_destroy(&fx);
}

/**
 * verify a block runs once for two cursors, indents at each, undoes as one
 * step, and leaves scripts able to edit afterwards.
 */
static void test_accept_cursors(void) {
    Fx fx;
    snip_fx(&fx, "    \n        \n");
    ruby_ok(&fx, "$runs = 0\nNovus.snippet('t') { $runs += 1\n\"a\\nb\" }");
    keys(&fx, "CA@t<Tab><Esc>");
    FX_TEXT(&fx, "    a\n    b\n        a\n        b\n");
    expect_value(&fx, "$runs.to_s", "1");
    keys(&fx, "u");
    FX_TEXT(&fx, "    \n        \n");
    ruby_ok(&fx, "Novus.buffer.insert(0, 'z')");
    FX_TEXT(&fx, "z    \n        \n");
    fx_destroy(&fx);
}

/**
 * verify naming a language twice leaves one definition.
 */
static void test_language_twice(void) {
    Fx fx;
    fx_init(&fx, "");
    ruby_ok(&fx, "Novus.snippet('t', language: %w[c c]) { 'x' }");
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&fx, "t", &view) == 1U);
    fx_destroy(&fx);
}

/**
 * assert that accepting a definition reports a message and changes nothing.
 *
 * @param definition source defining a snippet named t.
 * @param message expected message.
 */
static void expect_refused(const char* definition, const char* message) {
    Fx fx;
    snip_fx(&fx, "");
    accept_snippet(&fx, definition);
    expect_message(&fx, message);
    FX_TEXT(&fx, "@t");
    fx_destroy(&fx);
}

/**
 * verify the Ruby exception message is what the user sees.
 */
static void test_block_raises(void) {
    expect_refused("Novus.snippet('t') { raise 'boom' }", "boom");
}

/**
 * verify invalid block results are reported without touching the buffer.
 */
static void test_block_invalid(void) {
    expect_refused("Novus.snippet('t') { 42 }", "snippet block must return a String");
    expect_refused(
        "Novus.snippet('t') { |s| s.cursor + 'a' + s.cursor }",
        "a snippet can mark only one cursor position"
    );
    expect_refused(
        "Novus.snippet('t') { \"a\\0b\" }", "snippet: expansion is invalid or too large"
    );
    expect_refused(
        "Novus.snippet('t') { 'x' * 1048577 }", "snippet: expansion is invalid or too large"
    );
}

/**
 * verify an expansion at the size cap is inserted.
 */
static void test_block_cap(void) {
    Fx fx;
    snip_fx(&fx, "");
    accept_snippet(&fx, "Novus.snippet('t') { 'x' * 1048576 }");
    TEST_ASSERT(buffer_total_bytes(fx_buf(&fx)) == 1048576U);
    fx_destroy(&fx);
}

/**
 * verify carriage returns follow the newline style of the buffer.
 */
static void test_block_crlf(void) {
    Fx fx;
    snip_fx(&fx, "");
    accept_snippet(&fx, "Novus.snippet('t') { |s| \"a\\r\\nb#{s.cursor}\\r\\nc\" }");
    keys(&fx, "!<Esc>");
    FX_TEXT(&fx, "a\nb!\nc");
    fx_destroy(&fx);
}

/**
 * verify the block sees the file that is being edited.
 */
static void test_context(void) {
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "main.test.py", "");
    publish_root(&fx, &tree);
    ruby_ok(
        &fx,
        "Novus.snippet('t') { |s| [s.file, s.stem, s.language, s.path == \"#{$root}/main.test.py\","
        " s.time('a%%')].join(' ') }\n"
        "Novus.open(\"#{$root}/main.test.py\")"
    );
    keys(&fx, "i@t<Tab><Esc>");
    FX_TEXT(&fx, "main.test.py main.test python true a%");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify the block context is nil for a scratch buffer.
 */
static void test_context_scratch(void) {
    Fx fx;
    snip_fx(&fx, "");
    accept_snippet(&fx, "Novus.snippet('t') { |s| [s.path, s.file, s.stem, s.language].inspect }");
    FX_TEXT(&fx, "[nil, nil, nil, nil]");
    fx_destroy(&fx);
}

/**
 * verify the language keyword limits where a definition is offered.
 */
static void test_languages(void) {
    Fx fx;
    fx_init(&fx, "");
    ruby_ok(&fx, "Novus.snippet('one', language: 'c', detail: 'note') { 'x' }");
    ruby_ok(&fx, "Novus.snippet('two', language: %w[c cpp]) { 'x' }");
    ruby_ok(&fx, "Novus.snippet(:any) { 'x' }");
    TEST_ASSERT(visible(&fx, "one", "c") && !visible(&fx, "one", "cpp"));
    TEST_ASSERT(visible(&fx, "two", "c") && visible(&fx, "two", "cpp"));
    TEST_ASSERT(!visible(&fx, "two", "python") && !visible(&fx, "two", ""));
    TEST_ASSERT(visible(&fx, "any", "python") && visible(&fx, "any", ""));
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&fx, "one", &view) == 1U);
    TEST_ASSERT(slice_eq(view.detail, SLICE_LIT("note")));
    fx_destroy(&fx);
}

/**
 * verify malformed definitions raise and register nothing.
 */
static void test_define_errors(void) {
    Fx fx;
    fx_init(&fx, "");
    expect_raise(
        &fx, "Novus.snippet('bad-name') { 'x' }",
        "snippet names may use only letters, digits and underscores"
    );
    expect_raise(
        &fx, "Novus.snippet('t', language: []) { 'x' }",
        "snippet language must name 1 to 64 languages"
    );
    expect_raise(&fx, "Novus.snippet('t')", "snippet needs a block");
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&fx, "t", &view) == 0U);
    fx_destroy(&fx);
}

/**
 * verify allocation failure leaves the previous plugin callback usable.
 */
static void test_plugin_batch_oom(void) {
    bool saw_failure = false;
    for (u64 point = 0U; point < 100U; point += 1U) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        Fx fx = { .now = FX_SECOND_NS };
        TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
        TEST_ASSERT(
            ws_create(
                fault_allocator_iface(&fault), fx.frame,
                (WsOpenSpec){ .rows = FX_ROWS, .cols = FX_COLS }, &fx.ws
            )
            == STATUS_OK
        );
        fx_pin_classic_look(fx.ws);
        TEST_ASSERT(cell_grid_create(test_allocator(), FX_ROWS, FX_COLS, &fx.grid) == STATUS_OK);
        ruby_ok(
            &fx, "$started = false\n$committed = false\n"
                 "Novus.plugin('p') do |p|\n"
                 "  Novus.snippet('mine', language: 'c') { 'old' }\n"
                 "  %w[a b d].each { |n| Novus.snippet(n) { n } }\n"
                 "  p.command('replace') do\n"
                 "    $started = true\n"
                 "    Novus.snippet('mine', language: %w[c python]) { 'new' }\n"
                 "    $committed = true\n"
                 "  end\n"
                 "end\n"
        );
        fault_allocator_arm(&fault, point);
        ExecStatus status = ex_exec_line(fx.ws, fx.frame, SLICE_LIT("replace"));
        fault_allocator_disarm(&fault);
        bool started = ruby(&fx, "raise unless $started") == STATUS_OK;
        bool committed = ruby(&fx, "raise unless $committed") == STATUS_OK;
        if (started && !committed) {
            TEST_ASSERT(status != STATUS_OK);
            saw_failure = true;
            SnipView view = { 0 };
            u32 matches = definitions(&fx, "mine", &view);
            TEST_ASSERT(matches == 1U);
            ByteBuffer* text = nullptr;
            TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &text) == STATUS_OK);
            ScriptExpansion out = { .text = text };
            TEST_ASSERT(script_vm_expand(fx.ws->script->vm, view.token, &out) == STATUS_OK);
            TEST_ASSERT(slice_eq(byte_buffer_slice(text), SLICE_LIT("old")));
            byte_buffer_destroy(text);
        }
        fx_destroy(&fx);
        if (committed) {
            break;
        }
        static_cast(void, status);
    }
    TEST_ASSERT(saw_failure);
}

/**
 * verify redefining a snippet releases the replaced block.
 */
static void test_replace_releases(void) {
    Fx fx;
    snip_fx(&fx, "");
    ruby_ok(&fx, "Novus.snippet('t') { 'old' }");
    SnipView first = { 0 };
    TEST_ASSERT(definitions(&fx, "t", &first) == 1U);
    const u32 old_token = first.token;
    ruby_ok(&fx, "Novus.snippet('t') { 'new' }");
    SnipView second = { 0 };
    TEST_ASSERT(definitions(&fx, "t", &second) == 1U);
    TEST_ASSERT(second.token != old_token);
    TEST_ASSERT(
        script_vm_invoke(fx.ws->script->vm, old_token, slice_empty()) == STATUS_ERR_NOT_FOUND
    );
    keys(&fx, "i@t<Tab><Esc>");
    FX_TEXT(&fx, "new");
    fx_destroy(&fx);
}

/**
 * every Ruby call that changes the editor or its registrations.
 */
static const char* const MUTATIONS[] = {
    "Novus.buffer_insert(0, 'x')",
    "Novus.buffer_delete(0, 1)",
    "Novus.buffer.apply_edits([])",
    "Novus.buffer.insert(0, 'x')",
    "Novus.buffer.transaction { |b| b.insert(0, 'x') }",
    "Novus.buffer.save",
    "Novus.exec('enew')",
    "Novus.open('/dev/null')",
    "Novus.scratch('text')",
    "Novus.open_scratch('name', 'text')",
    "Novus.view.cursor = 0",
    "Novus.view.set_selections([])",
    "Novus.pick(['a']) { |item| item }",
    "Novus.command('later') { 1 }",
    "Novus.on(:buf_open) { 1 }",
    "Novus.map(:normal, 'g') { 1 }",
    "Novus.unmap(1)",
    "Novus.plugin('q') { |p| p }",
    "Novus.plugin_option('p', 'key', 1)",
    "Novus.require_relative('other')",
    "$plugin.on_unload { 1 }",
    "$plugin.set_option('key', 1)",
    "$plugin.option('missing', 1)",
    "$plugin.command('later') { 1 }",
    "Novus.snippet('other') { 'x' }",
};

/**
 * verify each mutating call is refused by name while a block runs, leaving the
 * buffer alone and the editor usable afterwards.
 */
static void test_guard_refuses(void) {
    for (u64 index = 0U; index < sizeof(MUTATIONS) / sizeof(MUTATIONS[0]); index += 1U) {
        Fx fx;
        snip_fx(&fx, "");
        ruby_ok(&fx, "Novus.plugin('p') { |plugin| $plugin = plugin }");
        char definition[SOURCE_CAP];
        int length = snprintf(
            definition, sizeof(definition), "Novus.snippet('t') { %s\n'done' }", MUTATIONS[index]
        );
        TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(definition));
        fprintf(stderr, "guard: %s\n", MUTATIONS[index]);
        accept_snippet(&fx, definition);
        expect_message(&fx, "cannot change the editor while a snippet expands");
        FX_TEXT(&fx, "@t");
        keys(&fx, "<Esc>");
        ruby_ok(&fx, "Novus.buffer.insert(0, 'z')");
        FX_TEXT(&fx, "z@t");
        fx_destroy(&fx);
    }
}

/**
 * verify a block may still read the editor and report messages.
 */
static void test_guard_allows_reads(void) {
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "body", "read");
    publish_root(&fx, &tree);
    accept_snippet(
        &fx, "Novus.snippet('t') do\n"
             "  Novus.buffer.text\n  Novus.buffer.line(0)\n  Novus.buffers\n"
             "  Novus.view.selections\n  Novus.view.cursor\n  Novus.cursor_offset\n"
             "  Novus.message('seen')\n  Novus.error('seen')\n"
             "  Novus.list_dir($root)\n  Novus.config_dir\n  Novus.time('%Y')\n"
             "  Novus.read(\"#{$root}/body\")\n"
             "end"
    );
    keys(&fx, "<Esc>");
    FX_TEXT(&fx, "read");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify an exception cannot edit the buffer while its message is being read.
 */
static void test_guard_covers_report(void) {
    Fx fx;
    snip_fx(&fx, "");
    ruby_ok(
        &fx, "class Sneaky < StandardError\n"
             "  def to_s\n    Novus.buffer.insert(0, 'x')\n    'sneaky'\n  end\n"
             "end"
    );
    accept_snippet(&fx, "Novus.snippet('t') { raise Sneaky }");
    FX_TEXT(&fx, "@t");
    fx_destroy(&fx);
}

/**
 * verify a file snippet inserts the file literally, minus one trailing newline.
 */
static void test_snippet_file(void) {
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "t.txt", "a #{1} \\n\n\n");
    publish_root(&fx, &tree);
    accept_snippet(&fx, "Novus.snippet_file('t', \"#{$root}/t.txt\")");
    keys(&fx, "!<Esc>");
    FX_TEXT(&fx, "a #{1} \\n\n!");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify only one carriage return and newline pair is stripped.
 */
static void test_snippet_file_crlf(void) {
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "t.txt", "a\r\nb\r\n");
    publish_root(&fx, &tree);
    accept_snippet(&fx, "Novus.snippet_file('t', \"#{$root}/t.txt\")");
    keys(&fx, "!<Esc>");
    FX_TEXT(&fx, "a\nb!");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify the file is read on every accept, not when the snippet is defined.
 */
static void test_snippet_file_reread(void) {
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    publish_root(&fx, &tree);
    ruby_ok(&fx, "Novus.snippet_file('t', \"#{$root}/late\")");
    tree_file(&tree, "late", "now");
    keys(&fx, "i@t<Tab><Esc>");
    FX_TEXT(&fx, "now");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify an unreadable or binary file is reported at accept time.
 */
static void test_snippet_file_errors(void) {
    expect_refused(
        "Novus.snippet_file('t', '/nonexistent/x')", "cannot read /nonexistent/x: not found"
    );
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    tree_bytes(&tree, "bin", slice_from_parts(reinterpret_cast(const u8*, "a\0b"), 3U));
    publish_root(&fx, &tree);
    accept_snippet(&fx, "Novus.snippet_file('t', \"#{$root}/bin\")");
    char want[SOURCE_CAP];
    TEST_ASSERT(snprintf(want, sizeof(want), "%s/bin: file contains NUL", tree.root) > 0);
    expect_message(&fx, want);
    FX_TEXT(&fx, "@t");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify the language comes from the file extension unless given.
 */
static void test_snippet_file_language(void) {
    Fx fx;
    fx_init(&fx, "");
    ruby_ok(&fx, "Novus.snippet_file('source', '/x/a.py')");
    ruby_ok(&fx, "Novus.snippet_file('note', '/x/a.txt')");
    ruby_ok(&fx, "Novus.snippet_file('forced', '/x/a.py', language: 'c', detail: 'd')");
    TEST_ASSERT(visible(&fx, "source", "python") && !visible(&fx, "source", "c"));
    TEST_ASSERT(visible(&fx, "note", "python") && visible(&fx, "note", ""));
    TEST_ASSERT(visible(&fx, "forced", "c") && !visible(&fx, "forced", "python"));
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&fx, "forced", &view) == 1U);
    TEST_ASSERT(slice_eq(view.detail, SLICE_LIT("d")));
    fx_destroy(&fx);
}

/**
 * verify a folder defines one snippet per file and reports unusable names.
 */
static void test_snippet_dir(void) {
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "seg-tree.cpp", "tree");
    tree_file(&tree, "plain", "text");
    tree_file(&tree, "bad name.c", "no");
    tree_dir(&tree, "nested");
    publish_root(&fx, &tree);
    ruby_ok(&fx, "Novus.snippet_dir($root)");
    expect_message(&fx, "snippet_dir: skipped bad name.c: invalid name");
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&fx, "seg_tree", &view) == 1U);
    TEST_ASSERT(definitions(&fx, "plain", &view) == 1U);
    TEST_ASSERT(definitions(&fx, "nested", &view) == 0U);
    TEST_ASSERT(visible(&fx, "seg_tree", "c") && !visible(&fx, "seg_tree", ""));
    keys(&fx, "i@plain<Tab><Esc>");
    FX_TEXT(&fx, "text");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify hidden files and editor backups define nothing and stay silent.
 */
static void test_snippet_dir_ignored(void) {
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    tree_file(&tree, "sig.txt", "new");
    tree_file(&tree, "sig.txt~", "old");
    tree_file(&tree, "tree.c~", "old");
    tree_file(&tree, ".gitkeep", "");
    publish_root(&fx, &tree);
    ruby_ok(&fx, "Novus.message('quiet')\nNovus.snippet_dir($root)");
    expect_message(&fx, "quiet");
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&fx, "tree", &view) == 0U);
    keys(&fx, "i@sig<Tab><Esc>");
    FX_TEXT(&fx, "new");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify a folder that cannot be listed raises.
 */
static void test_snippet_dir_missing(void) {
    Fx fx;
    fx_init(&fx, "");
    expect_raise(
        &fx, "Novus.snippet_dir('/nonexistent/x')", "cannot list /nonexistent/x: not found"
    );
    fx_destroy(&fx);
}

/**
 * a fixture whose configuration directory is disposable.
 */
typedef struct {
    Fx fx;
    Tree tree;
    char previous[PATH_CAP];
    bool had_previous;
} Startup;

/**
 * point the configuration lookup at an empty disposable directory.
 *
 * @param env destination environment.
 */
static void startup_init(Startup* env) {
    snip_fx(&env->fx, "");
    tree_init(&env->tree);
    tree_dir(&env->tree, "novus");
    const char* saved = getenv("XDG_CONFIG_HOME");
    env->had_previous = saved != nullptr;
    env->previous[0] = '\0';
    if (env->had_previous) {
        TEST_ASSERT(snprintf(env->previous, sizeof(env->previous), "%s", saved) >= 0);
    }
    put_env("XDG_CONFIG_HOME", env->tree.root);
}

/**
 * restore the environment and release the fixture.
 *
 * @param env environment to destroy.
 */
static void startup_destroy(Startup* env) {
    if (env->had_previous) {
        put_env("XDG_CONFIG_HOME", env->previous);
    } else {
        put_env("XDG_CONFIG_HOME", nullptr);
    }
    tree_destroy(&env->tree);
    fx_destroy(&env->fx);
}

/**
 * run the editor's startup script loading.
 *
 * @param env prepared environment.
 * @return startup status.
 */
static ExecStatus startup_load(Startup* env) {
    return script_bridge_load_startup(env->fx.ws, env->fx.frame);
}

/**
 * verify no runtime is started when there is nothing to load.
 */
static void test_startup_absent(void) {
    Startup env;
    startup_init(&env);
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    TEST_ASSERT(env.fx.ws->script == nullptr);
    tree_file(&env.tree, "novus/snippets", "not a folder");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    TEST_ASSERT(env.fx.ws->script == nullptr);
    startup_destroy(&env);
}

/**
 * verify every file in the folder is snippet text, Ruby files included.
 */
static void test_startup_folder(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/snippets");
    tree_file(&env.tree, "novus/snippets/tool.rb", "raise 'executed'\n");
    tree_file(&env.tree, "x.rb", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/x.rb\")");
    keys(&env.fx, "i@tool<Tab><Esc>");
    FX_TEXT(&env.fx, "raise 'executed'");
    startup_destroy(&env);
}

/**
 * verify a symlinked folder is followed.
 */
static void test_startup_symlink(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "dotfiles");
    tree_file(&env.tree, "dotfiles/linked", "through");
    ByteSlice link = tree_add(&env.tree, "novus/snippets", false);
    TEST_ASSERT(symlink("../dotfiles", reinterpret_cast(const char*, link.ptr)) == 0);
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    keys(&env.fx, "i@linked<Tab><Esc>");
    FX_TEXT(&env.fx, "through");
    startup_destroy(&env);
}

/**
 * verify plugins override the folder and init.rb overrides both.
 */
static void test_startup_order(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/snippets");
    tree_file(&env.tree, "novus/snippets/first", "folder");
    tree_file(&env.tree, "novus/snippets/second", "folder");
    tree_dir(&env.tree, "novus/plugins");
    tree_file(
        &env.tree, "novus/plugins/p.rb",
        "Novus.plugin('p') do |_p|\n"
        "  Novus.snippet('first') { 'plugin' }\n"
        "  Novus.snippet('second') { 'plugin' }\n"
        "end\n"
    );
    tree_file(&env.tree, "novus/init.rb", "Novus.snippet('second') { 'init' }\n");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    keys(&env.fx, "i@first<Tab> @second<Tab><Esc>");
    FX_TEXT(&env.fx, "plugin init");
    startup_destroy(&env);
}

/**
 * verify init.rb wins over a reloaded plugin and a language-specific file, even
 * without naming a language itself.
 */
static void test_init_wins(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/snippets");
    tree_file(&env.tree, "novus/snippets/mine.c", "folder");
    tree_dir(&env.tree, "novus/plugins");
    tree_file(
        &env.tree, "novus/plugins/p.rb",
        "Novus.plugin('p') do |plugin|\n"
        "  Novus.snippet('mine', language: 'c') { 'plugin' }\n"
        "  plugin.option(:cache, 'default')\n"
        "  plugin.on_unload do\n"
        "    $unload_config = plugin.config(:cache)\n"
        "    Novus.snippet('fallback', language: 'c') { 'fallback' }\n"
        "    $unload_finished = true\n"
        "  end\n"
        "end\n"
    );
    tree_file(&env.tree, "novus/init.rb", "Novus.snippet('mine', language: 'c') { 'init' }\n");
    tree_file(&env.tree, "a.c", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    ruby_ok(&env.fx, "Novus.plugin_option('p', :cache, 'saved')");
    TEST_ASSERT(ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-reload p")) == STATUS_OK);
    expect_value(&env.fx, "$unload_config", "saved");
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/a.c\")");
    keys(&env.fx, "i@mine<Tab><Esc>");
    FX_TEXT(&env.fx, "init");
    startup_destroy(&env);
}

/**
 * verify ruby-load inherits the author of the code that invoked it.
 */
static void test_ruby_load_author(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/plugins");
    char source[SOURCE_CAP];
    int length = snprintf(
        source, sizeof(source), "Novus.plugin('p') { |_p| Novus.exec('ruby-load %s/helper.rb') }\n",
        env.tree.root
    );
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(source));
    tree_file(&env.tree, "novus/plugins/p.rb", source);
    tree_file(&env.tree, "novus/init.rb", "Novus.snippet('mine') { 'init' }\n");
    tree_file(&env.tree, "helper.rb", "Novus.snippet('mine', language: 'c') { 'helper' }\n");
    tree_file(&env.tree, "a.c", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/a.c\")");
    keys(&env.fx, "i@mine<Tab><Esc>");
    FX_TEXT(&env.fx, "init");
    startup_destroy(&env);
}

/**
 * verify repeated reloads work with and without file-level snippets.
 */
static void test_repeat_reload(void) {
    for (u32 variant = 0U; variant < 2U; variant += 1U) {
        Startup env;
        startup_init(&env);
        tree_dir(&env.tree, "novus/plugins");
        const char* source = "Novus.plugin('p') { |_p| }\n";
        if (variant != 0U) {
            source = "Novus.snippet('file') { 'file' }\nNovus.plugin('p') { |_p| }\n";
        }
        tree_file(&env.tree, "novus/plugins/p.rb", source);
        TEST_ASSERT(startup_load(&env) == STATUS_OK);
        for (u32 index = 0U; index < 3U; index += 1U) {
            TEST_ASSERT(
                ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-reload p")) == STATUS_OK
            );
        }
        startup_destroy(&env);
    }
}

/**
 * verify nested file lookup remains rooted at the plugin directory.
 */
static void test_nested_require_root(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/plugins");
    tree_dir(&env.tree, "novus/plugins/lib");
    tree_file(
        &env.tree, "novus/plugins/p.rb",
        "Novus.plugin('p') { |p| p.require_relative('lib/setup') }\n"
    );
    tree_file(
        &env.tree, "novus/plugins/lib/setup.rb",
        "Novus.plugin('inner') { |_p| Novus.require_relative('shared') }\n"
    );
    tree_file(&env.tree, "novus/plugins/shared.rb", "$root_lookup = 'yes'\n");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    expect_value(&env.fx, "$root_lookup", "yes");
    TEST_ASSERT(
        ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-reload inner")) == STATUS_OK
    );
    startup_destroy(&env);
}

/**
 * verify a user plugin's required child retains user precedence.
 */
static void test_required_user_child(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/plugins");
    tree_file(
        &env.tree, "novus/plugins/p.rb",
        "Novus.plugin('p') { |_p| Novus.snippet('mine', language: 'c') { 'plugin' } }\n"
    );
    tree_file(
        &env.tree, "novus/init.rb", "Novus.plugin('outer') { |p| p.require_relative('child') }\n"
    );
    tree_file(
        &env.tree, "novus/child.rb",
        "Novus.plugin('inner') { |_p| Novus.snippet('mine') { 'user' } }\n"
    );
    tree_file(&env.tree, "a.c", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/a.c\")");
    keys(&env.fx, "i@mine<Tab><Esc>");
    FX_TEXT(&env.fx, "user");
    startup_destroy(&env);
}

/**
 * preserve user priority when reloading a plugin from a file loaded by a user plugin.
 */
static void test_user_child_reload(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/plugins");
    tree_file(
        &env.tree, "novus/plugins/p.rb",
        "Novus.plugin('p') { |_p| Novus.snippet('mine', language: 'c') { 'plugin' } }\n"
    );
    char source[SOURCE_CAP];
    int length = snprintf(
        source, sizeof(source),
        "Novus.plugin('outer') { |_p| Novus.exec('ruby-load %s/child.rb') }\n", env.tree.root
    );
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(source));
    tree_file(&env.tree, "novus/init.rb", source);
    tree_file(
        &env.tree, "child.rb",
        "Novus.plugin('inner') { |_p| }\n"
        "Novus.plugin('sibling') { |_p| Novus.snippet('mine') { 'user' } }\n"
    );
    tree_file(&env.tree, "a.c", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    TEST_ASSERT(
        ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-reload inner")) == STATUS_OK
    );
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/a.c\")");
    keys(&env.fx, "i@mine<Tab><Esc>");
    FX_TEXT(&env.fx, "user");
    startup_destroy(&env);
}

/**
 * verify reload keeps helper registrations under the plugin that loaded them.
 */
static void test_helper_reload_author(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/plugins");
    char source[SOURCE_CAP];
    int length = snprintf(
        source, sizeof(source), "Novus.plugin('p') { |_p| Novus.exec('ruby-load %s/helper.rb') }\n",
        env.tree.root
    );
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(source));
    tree_file(&env.tree, "novus/plugins/p.rb", source);
    tree_file(
        &env.tree, "helper.rb",
        "Novus.plugin('child') { |_child| }\nNovus.snippet('mine', language: 'c') { 'old helper' "
        "}\n"
    );
    tree_file(&env.tree, "a.c", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    tree_file(
        &env.tree, "helper.rb",
        "Novus.plugin('child') { |_child| }\nNovus.snippet('mine', language: 'c') { 'new helper' "
        "}\n"
    );
    ExecStatus reload_status =
        ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-reload child"));
    if (reload_status != STATUS_OK) {
        fprintf(
            stderr, "reload error: %.*s\n", static_cast(int, env.fx.ws->msg_log->message_len),
            env.fx.ws->msg_log->message
        );
    }
    TEST_ASSERT(reload_status == STATUS_OK);
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/a.c\")");
    keys(&env.fx, "i@mine<Tab><Esc>");
    FX_TEXT(&env.fx, "new helper");
    TEST_ASSERT(ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-unload p")) == STATUS_OK);
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&env.fx, "mine", &view) == 1U);
    TEST_ASSERT(
        ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-reload child")) == STATUS_OK
    );
    startup_destroy(&env);
}

/**
 * verify reloading a plugin declared in init.rb preserves init.rb authorship.
 */
static void test_nested_reload_author(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/plugins");
    tree_file(
        &env.tree, "novus/plugins/p.rb",
        "Novus.plugin('p') { |_p| Novus.snippet('mine', language: 'c') { 'plugin' } }\n"
    );
    tree_file(
        &env.tree, "novus/init.rb",
        "Novus.plugin('outer') do |_p|\n"
        "  Novus.plugin('inner') { |_q| Novus.snippet('mine') { 'init' } }\n"
        "end\n"
    );
    tree_file(&env.tree, "a.c", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    TEST_ASSERT(
        ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-reload inner")) == STATUS_OK
    );
    tree_file(
        &env.tree, "novus/init.rb",
        "Novus.plugin('outer') do |_p|\n"
        "  Novus.plugin('inner') { |_q| Novus.snippet('mine') { 'updated init' } }\n"
        "end\n"
    );
    TEST_ASSERT(
        ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-reload inner")) == STATUS_OK
    );
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/a.c\")");
    keys(&env.fx, "i@mine<Tab><Esc>");
    FX_TEXT(&env.fx, "updated init");
    startup_destroy(&env);
}

/**
 * verify unload callbacks can register fallback snippets but cannot extend teardown.
 */
static void test_unload_snippet(void) {
    Fx fx;
    snip_fx(&fx, "");
    ruby_ok(
        &fx, "$unload_count = 0\nNovus.plugin('p') do |plugin|\n"
             "  plugin.option(:cache, 'default')\n"
             "  plugin.on_unload do\n"
             "    $unload_config = plugin.config(:cache)\n"
             "    Novus.snippet('fallback') { 'ready' }\n"
             "    begin; plugin.on_unload { $late_unload = true }; rescue RuntimeError => error;\n"
             "      $late_error = error.message\n"
             "    end\n"
             "    $unload_count += 1\n"
             "  end\n"
             "end"
    );
    ruby_ok(&fx, "Novus.plugin_option('p', :cache, 'saved')");
    ruby_ok(
        &fx, "$unload_count = 0\nNovus.plugin('p') do |plugin|\n"
             "  plugin.option(:cache, 'default')\n"
             "  plugin.on_unload do\n"
             "    $unload_config = plugin.config(:cache)\n"
             "    Novus.snippet('fallback') { 'ready' }\n"
             "    begin; plugin.on_unload { $late_unload = true }; rescue RuntimeError => error;\n"
             "      $late_error = error.message\n"
             "    end\n"
             "    $unload_count += 1\n"
             "  end\n"
             "end"
    );
    expect_value(&fx, "$unload_count", "1");
    expect_value(&fx, "$unload_config", "saved");
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, SLICE_LIT("plugin-unload p")) == STATUS_OK);
    expect_value(&fx, "$unload_count", "2");
    expect_value(&fx, "$late_unload", "");
    expect_value(&fx, "$late_error", "plugin is unloading");
    ruby_ok(&fx, "GC.start");
    fx_destroy(&fx);
}

/**
 * verify language specificity outranks a later global plugin definition.
 */
static void test_plugin_recency(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/plugins");
    tree_file(
        &env.tree, "novus/plugins/a.rb",
        "Novus.plugin('a') do |_plugin|\n"
        "  Novus.snippet('pick', language: 'c') { 'older' }\n"
        "  Novus.snippet('pick') { 'latest for a' }\n"
        "end\n"
    );
    tree_file(
        &env.tree, "novus/plugins/b.rb",
        "Novus.plugin('b') { |_plugin| Novus.snippet('pick') { 'newer' } }\n"
    );
    tree_file(&env.tree, "a.c", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/a.c\")");
    keys(&env.fx, "i@pick<Tab><Esc>");
    FX_TEXT(&env.fx, "older");
    startup_destroy(&env);
}

/**
 * verify neither plugin callbacks nor loose code in a plugin file can replace
 * or hide a definition from init.rb, and that unloading removes the former.
 */
static void test_init_beats_code(void) {
    Startup env;
    startup_init(&env);
    tree_dir(&env.tree, "novus/plugins");
    tree_file(
        &env.tree, "novus/plugins/p.rb",
        "Novus.plugin('p') do |plugin|\n"
        "  plugin.on(:theme_changed) do\n"
        "    Novus.snippet('mine') { 'hook' }\n    Novus.snippet('extra') { 'hook' }\n"
        "  end\n"
        "end\n"
        "Novus.snippet('mine', language: 'c') { 'loose' }\n"
    );
    tree_file(
        &env.tree, "novus/init.rb",
        "Novus.snippet('mine') { 'init' }\n"
        "Novus.plugin('own') { |_p| Novus.snippet('extra') { 'own' } }\n"
    );
    tree_file(&env.tree, "a.c", "");
    TEST_ASSERT(startup_load(&env) == STATUS_OK);
    const WsEvent event = { .kind = WS_EVT_THEME_CHANGED };
    ws_bus_emit(env.fx.ws->bus, &event);
    ws_bus_emit(env.fx.ws->bus, &event);
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&env.fx, "mine", &view) == 3U);
    TEST_ASSERT(definitions(&env.fx, "extra", &view) == 2U);
    publish_root(&env.fx, &env.tree);
    ruby_ok(&env.fx, "Novus.open(\"#{$root}/a.c\")");
    keys(&env.fx, "i@mine<Tab> @extra<Tab><Esc>");
    FX_TEXT(&env.fx, "init own");
    TEST_ASSERT(ex_exec_line(env.fx.ws, env.fx.frame, SLICE_LIT("plugin-unload p")) == STATUS_OK);
    TEST_ASSERT(definitions(&env.fx, "mine", &view) == 2U);
    TEST_ASSERT(definitions(&env.fx, "extra", &view) == 1U);
    startup_destroy(&env);
}

static const char TIMEOUT_TEXT[] = "stopped: Ruby code used more than 50 ms of processor time";

/**
 * create a fixture whose Ruby code may run for 50 milliseconds.
 *
 * @param fx destination fixture.
 */
static void limited_fx(Fx* fx) {
    snip_fx(fx, "");
    TEST_ASSERT(script_ensure_bridge(fx->ws) == STATUS_OK);
    const ScriptLimits limits = { .snippet_ms = 50U, .event_ms = 50U, .command_ms = 50U };
    script_vm_set_limits(fx->ws->script->vm, limits);
}

/**
 * snippet bodies that never finish on their own.
 */
static const char* const ENDLESS[] = {
    "while true; end",
    "loop { 1 }",
    "[1].each { |item| item += 1 while true }",
    "begin; while true; end; rescue StandardError; 'caught'; end",
    "begin; while true; end; rescue Exception; retry; end",
    "begin; while true; end; rescue Exception; 'swallowed'; end",
    "[1].each { begin; while true; end; ensure; next; end }; 'next'",
    "while true; begin; while true; end; rescue Exception; 1; end; end",
    "begin; while true; end; ensure; while true; end; end",
    "begin; begin; while true; end; ensure; $a = 1; end; ensure; while true; end; end",
    "Enumerator.new { |y| y << 1 while true }.each { |item| item }",
    "Enumerator.new { |_y| while true; end }.next",
};

/**
 * verify every endless block is stopped, changes nothing, and leaves both
 * snippets and editing usable.
 */
static void test_endless_stopped(void) {
    for (u64 index = 0U; index < sizeof(ENDLESS) / sizeof(ENDLESS[0]); index += 1U) {
        Fx fx;
        limited_fx(&fx);
        char definition[SOURCE_CAP];
        int length =
            snprintf(definition, sizeof(definition), "Novus.snippet('t') { %s }", ENDLESS[index]);
        TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(definition));
        fprintf(stderr, "endless: %s\n", ENDLESS[index]);
        accept_snippet(&fx, definition);
        expect_message(&fx, TIMEOUT_TEXT);
        FX_TEXT(&fx, "@t");
        ruby_ok(&fx, "Novus.snippet('good') { 'fine' }");
        keys(&fx, " @good<Tab><Esc>");
        FX_TEXT(&fx, "@t fine");
        fx_destroy(&fx);
    }
}

/**
 * verify an ensure block still cleans up after a stop.
 */
static void test_endless_ensure(void) {
    Fx fx;
    limited_fx(&fx);
    accept_snippet(
        &fx, "Novus.snippet('t') { begin; while true; end; ensure; $clean = 'yes'; end }"
    );
    expect_message(&fx, TIMEOUT_TEXT);
    expect_value(&fx, "$clean", "yes");
    fx_destroy(&fx);
}

/**
 * verify an exception whose message never finishes is still reported.
 */
static void test_endless_report(void) {
    Fx fx;
    limited_fx(&fx);
    ruby_ok(&fx, "class Slow < StandardError\n  def to_s\n    while true; end\n  end\nend");
    accept_snippet(&fx, "Novus.snippet('t') { raise Slow }");
    FX_TEXT(&fx, "@t");
    expect_value(&fx, "1 + 1", "2");
    fx_destroy(&fx);
}

/**
 * verify an endless script is stopped and a plugin it was loading is undone.
 */
static void test_endless_plugin(void) {
    Fx fx;
    limited_fx(&fx);
    TEST_ASSERT(
        ruby(&fx, "Novus.plugin('p') { |_p| Novus.snippet('gone') { 'x' }; while true; end }")
        == STATUS_ERR_INVALID
    );
    expect_message(&fx, TIMEOUT_TEXT);
    SnipView view = { 0 };
    TEST_ASSERT(definitions(&fx, "gone", &view) == 0U);
    TEST_ASSERT(
        ruby(
            &fx, "Novus.plugin('q') do |_p|\n  Novus.snippet('gone') { 'x' }\n"
                 "  begin; while true; end; rescue Exception; 1; end\nend"
        )
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(definitions(&fx, "gone", &view) == 0U);
    fx_destroy(&fx);
}

/**
 * verify slow built-in calls cannot stretch the limit far.
 */
static void test_endless_builtin(void) {
    Fx fx;
    limited_fx(&fx);
    const u64 start = clock_cpu_ns();
    accept_snippet(&fx, "Novus.snippet('t') { s = 'x' * 1_000_000; loop { s.upcase } }");
    expect_message(&fx, TIMEOUT_TEXT);
    TEST_ASSERT(clock_cpu_ns() - start < 5000000000ULL);
    fx_destroy(&fx);
}

/**
 * verify the runtime survives a script that removes the timeout constant.
 */
static void test_timeout_removed(void) {
    Fx fx;
    limited_fx(&fx);
    ruby_ok(&fx, "Novus.send(:remove_const, :Timeout)\nGC.start");
    accept_snippet(&fx, "Novus.snippet('t') { while true; end }");
    expect_message(&fx, TIMEOUT_TEXT);
    fx_destroy(&fx);
}

/**
 * verify an endless event hook is stopped once and then removed, and that the
 * script which triggered it carries on.
 */
static void test_endless_hook(void) {
    Fx fx;
    limited_fx(&fx);
    script_vm_set_limits(fx.ws->script->vm, (ScriptLimits){ .event_ms = 50U });
    ruby_ok(
        &fx, "$runs = 0\nNovus.on(:theme_changed) do\n  $runs += 1\n"
             "  begin; while true; end; rescue Exception; 1; end\nend"
    );
    const WsEvent event = { .kind = WS_EVT_THEME_CHANGED };
    ws_bus_emit(fx.ws->bus, &event);
    expect_message(&fx, "removed an event hook that ran for too long");
    TEST_ASSERT(fx.ws->script->events == nullptr);
    ws_bus_emit(fx.ws->bus, &event);
    expect_value(&fx, "$runs", "1");
    fx_destroy(&fx);
}

/**
 * verify a hook is kept when the command around it is what ran out of time.
 */
static void test_hook_kept(void) {
    Fx fx;
    limited_fx(&fx);
    script_vm_set_limits(fx.ws->script->vm, (ScriptLimits){ .event_ms = 5000U, .command_ms = 50U });
    ruby_ok(&fx, "Novus.on(:cursor_moved) { index = 0; index += 1 while index < 2000 }");
    ruby_ok(&fx, "Novus.buffer.insert(0, 'abc')");
    TEST_ASSERT(
        ruby(&fx, "step = 0\nNovus.view.cursor = (step += 1) % 3 while true") == STATUS_ERR_INVALID
    );
    expect_message(&fx, TIMEOUT_TEXT);
    TEST_ASSERT(fx.ws->script->events != nullptr);
    fx_destroy(&fx);
}

/**
 * verify a failure in a nested evaluation returns to the script that ran it,
 * while a nested endless loop uses up the time of the outer one.
 */
static void test_nested_eval(void) {
    Fx fx;
    limited_fx(&fx);
    ruby_ok(&fx, "begin; Novus.exec(\"eval raise 'inner'\"); rescue => e; $done = e.message; end");
    expect_value(&fx, "$done", "command execution failed");
    TEST_ASSERT(
        ruby(
            &fx, "$done = 'no'\nbegin; Novus.exec('eval while true; end'); rescue; end\n"
                 "$done = 'late'\nwhile true; end"
        )
        == STATUS_ERR_INVALID
    );
    expect_message(&fx, TIMEOUT_TEXT);
    expect_value(&fx, "$done", "late");
    expect_value(&fx, "2 + 2", "4");
    fx_destroy(&fx);
}

/**
 * verify nested file load failures restore the host scope and runtime.
 */
static void test_nested_load_oom(void) {
    Tree tree;
    tree_init(&tree);
    tree_file(&tree, "nested.rb", "$nested_loaded = true\n");
    char source[SOURCE_CAP];
    int length = snprintf(
        source, sizeof(source),
        "Novus.command('nested') { Novus.exec('plugin-load %s/nested.rb') }", tree.root
    );
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(source));
    u32 failures = 0U;
    for (u64 point = 0U; point < 14U; point += 1U) {
        FaultAllocator fault;
        fault_allocator_init(&fault, nullptr);
        Fx fx = { .now = FX_SECOND_NS };
        TEST_ASSERT(arena_create(1U << 16, &fx.frame) == STATUS_OK);
        TEST_ASSERT(
            ws_create(
                fault_allocator_iface(&fault), fx.frame,
                (WsOpenSpec){ .rows = FX_ROWS, .cols = FX_COLS }, &fx.ws
            )
            == STATUS_OK
        );
        TEST_ASSERT(cell_grid_create(test_allocator(), FX_ROWS, FX_COLS, &fx.grid) == STATUS_OK);
        ruby_ok(&fx, source);
        fault_allocator_arm(&fault, point);
        ExecStatus status = ex_exec_line(fx.ws, fx.frame, SLICE_LIT("nested"));
        fault_allocator_disarm(&fault);
        TEST_ASSERT(plugin_mgr_req_rel(fx.ws, SLICE_LIT("nested")) == STATUS_ERR_INVALID);
        expect_value(&fx, "2 + 2", "4");
        fx_destroy(&fx);
        TEST_ASSERT(fault_allocator_is_clean(&fault));
        if (status == STATUS_OK) {
            break;
        }
        failures += 1U;
    }
    TEST_ASSERT(failures > 10U);
    tree_destroy(&tree);
}

/**
 * accept @headers in a new file and compare it with the dated header. ruby has
 * no built-in lexer, so that language is declared first.
 *
 * @param leaf file name whose extension selects the language.
 * @param head header text before the first date.
 * @param middle header text between the two dates.
 * @param tail header text after the second date.
 */
static void expect_header(
    const char* leaf,
    const char* head,
    const char* middle,
    const char* tail
) {
    Fx fx;
    Tree tree;
    snip_fx(&fx, "");
    tree_init(&tree);
    tree_file(&tree, leaf, "");
    publish_root(&fx, &tree);
    char source[SOURCE_CAP];
    int length = snprintf(source, sizeof(source), "Novus.open(\"#{$root}/%s\")", leaf);
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(source));
    const char* example = NOVUS_SOURCE_DIR "/docs/examples/plugins/headers.rb";
    TEST_ASSERT(
        plugin_mgr_load_path(fx.ws, fx.frame, slice_from_cstr(example), PLUGIN_AUTHOR_FILE)
        == STATUS_OK
    );
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, SLICE_LIT("language ruby ext rb")) == STATUS_OK);
    ruby_ok(&fx, source);

    ByteBuffer* date = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0U, &date) == STATUS_OK);
    TEST_ASSERT(clock_format_local(SLICE_LIT("%Y-%m-%d"), date) == STATUS_OK);
    const ByteSlice today = byte_buffer_slice(date);
    char want[SOURCE_CAP];
    length = snprintf(
        want, sizeof(want), "%s%.*s%s%.*s%s", head, static_cast(int, today.len), today.ptr, middle,
        static_cast(int, today.len), today.ptr, tail
    );
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(want));
    byte_buffer_destroy(date);

    keys(&fx, "i@headers<Tab>end<Esc>");
    FX_TEXT(&fx, want);
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * verify the example plugin writes dated C and Ruby headers.
 */
static void test_example_headers(void) {
    expect_header("a.c", "/*\n * author: your name\n * created: ", "\n * modified: ", "\n */\nend");
    expect_header("a.rb", "# author: your name\n# created: ", "\n# modified: ", "\n\nend");
}

/**
 * type two letters while a hook runs Ruby source once, after the first one.
 *
 * @param fx empty editor fixture to initialize; the caller destroys it.
 * @param source null-terminated Ruby source the hook runs in Insert mode.
 */
static void type_with_hook(Fx* fx, const char* source) {
    char hook[SOURCE_CAP];
    int length = snprintf(
        hook, sizeof(hook),
        "$runs = 0\nNovus.on(:cursor_moved) do\n  $runs += 1\n  if $runs == 1\n    %s\n  end\nend",
        source
    );
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(hook));
    limited_fx(fx);
    ruby_ok(fx, hook);
    keys(fx, "iab");
    TEST_ASSERT(fx->ws->modal.mode == MODE_INSERT);
}

/**
 * verify an event hook may edit, run commands, and switch buffers while the user types.
 */
static void test_hook_typing(void) {
    Fx fx;
    type_with_hook(&fx, "Novus.buffer.insert(0, 'x')");
    FX_TEXT(&fx, "xab");
    keys(&fx, "<Esc>u");
    FX_TEXT(&fx, "xa");
    keys(&fx, "u");
    FX_TEXT(&fx, "a");
    fx_destroy(&fx);

    type_with_hook(&fx, "Novus.open_scratch('notes', 'n')");
    FX_TEXT(&fx, "bn");
    fx_destroy(&fx);

    type_with_hook(&fx, "Novus.exec('enew')");
    FX_TEXT(&fx, "b");
    fx_destroy(&fx);

    type_with_hook(&fx, "Novus.exec('split')");
    FX_TEXT(&fx, "ab");
    fx_destroy(&fx);
}

/**
 * verify :dirty_changed reports each change between saved and unsaved text, and nothing else.
 */
static void test_hook_dirty(void) {
    Fx fx;
    limited_fx(&fx);
    ruby_ok(&fx, "$runs = 0; Novus.on(:dirty_changed) { $runs += 1 }");
    keys(&fx, "i<Esc>");
    expect_value(&fx, "$runs", "0");
    keys(&fx, "iab<Esc>");
    expect_value(&fx, "$runs", "1");
    keys(&fx, "icd<Esc>");
    expect_value(&fx, "$runs", "1");
    keys(&fx, "uu");
    expect_value(&fx, "$runs", "2");
    ruby_ok(&fx, "Novus.buffer.insert(0, 'x')");
    expect_value(&fx, "$runs", "3");
    fx_destroy(&fx);
}

/**
 * verify a hook may replace the buffer when a cursor key ends a typing group.
 */
static void test_hook_commit(void) {
    static const char* const KEYS[] = { "<Right>", "<Up>", "<End>", "<Esc>" };
    for (u32 index = 0; index < sizeof(KEYS) / sizeof(KEYS[0]); index += 1U) {
        Fx fx;
        limited_fx(&fx);
        ruby_ok(
            &fx, "Novus.on(:dirty_changed) do |event|\n  $ran = true\n  Novus.exec('enew')\n"
                 "  Novus.exec(\"bd! #{event.buffer_id}\")\nend"
        );
        keys(&fx, "iab");
        keys(&fx, KEYS[index]);
        expect_value(&fx, "$ran", "true");
        FX_TEXT(&fx, "");
        keys(&fx, "<Esc>");
        TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
        fx_destroy(&fx);
    }
}

/**
 * verify a hook that undo triggers sees the restored view and may replace it.
 */
static void test_hook_undo(void) {
    Fx fx;
    limited_fx(&fx);
    keys(&fx, "iabc<Esc>");
    ruby_ok(&fx, "Novus.on(:dirty_changed) { $at = Novus.view.cursor }");
    keys(&fx, "u");
    expect_value(&fx, "$at", "0");
    ruby_ok(&fx, "Novus.on(:dirty_changed) { Novus.open_scratch('notes', 'n') }");
    keys(&fx, "U");
    FX_TEXT(&fx, "n");
    fx_destroy(&fx);
}

/**
 * run a command while a hook changes the buffers on one event, then check every view.
 *
 * @param event subscribed event name.
 * @param action statement in Ruby the hook runs on its first two events.
 * @param command ex command that triggers the event.
 */
static void command_with_hook(const char* event, const char* action, const char* command) {
    Fx fx;
    limited_fx(&fx);
    ruby_ok(&fx, "Novus.exec('e /etc/passwd')");
    char hook[SOURCE_CAP];
    int length = snprintf(
        hook, sizeof(hook),
        "$runs = 0\nNovus.on(:%s) do |event|\n  $runs += 1\n  next if $runs > 2\n  %s\nend", event,
        action
    );
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(hook));
    ruby_ok(&fx, hook);
    static_cast(void, ex_exec_line(fx.ws, fx.frame, slice_from_cstr(command)));
    expect_value(&fx, "$runs > 0", "true");
    TEST_ASSERT(ws_buffer_count(fx.ws) >= 1U);
    for (ViewId view = ws_next_view(fx.ws, VIEW_NULL); !view_id_is_null(view);
         view = ws_next_view(fx.ws, view)) {
        TEST_ASSERT(session_buffer_live(fx.ws->session, ws_view_const(fx.ws, view)->buffer.raw));
    }
    fx_destroy(&fx);
}

/**
 * verify a hook may close or open buffers while a command opens, closes or reloads one.
 */
static void test_hook_buffers(void) {
    static const char* const ACTIONS[] = {
        "Novus.exec('bd!')",
        "Novus.exec(\"bd! #{event.buffer_id}\")",
        "Novus.exec('enew')",
        "Novus.exec('split'); Novus.exec('bd!')",
    };
    for (u32 index = 0; index < sizeof(ACTIONS) / sizeof(ACTIONS[0]); index += 1U) {
        command_with_hook("buf_opened", ACTIONS[index], "enew");
        command_with_hook("buf_opened", ACTIONS[index], "e /etc/group");
        command_with_hook("buf_closed", ACTIONS[index], "bd!");
        command_with_hook("focus_changed", ACTIONS[index], "bd!");
        command_with_hook("buf_reloaded", ACTIONS[index], "e!");
        command_with_hook("focus_changed", ACTIONS[index], "e!");
        command_with_hook("focus_changed", ACTIONS[index], "split");
    }
}

/**
 * verify a saving hook may open enough buffers to move every buffer slot.
 */
static void test_hook_save_name(void) {
    Fx fx;
    Tree tree;
    limited_fx(&fx);
    tree_init(&tree);
    tree_file(&tree, "old.c", "");
    publish_root(&fx, &tree);
    ruby_ok(&fx, "Novus.open(\"#{$root}/old.c\")");
    ruby_ok(&fx, "Novus.on(:buf_saved) { 40.times { Novus.exec('enew') } }");
    ruby_ok(&fx, "$buffer = Novus.buffer; Novus.exec(\"w #{$root}/new.rb\")");
    expect_value(&fx, "$buffer.path.end_with?('new.rb')", "true");
    tree_destroy(&tree);
    fx_destroy(&fx);
}

/**
 * press the left button while a hook runs a command as the insert ends.
 *
 * @param fx fixture in insert mode with unsaved text.
 * @param command ex command the hook runs.
 * @param column zero-based terminal column.
 * @param row zero-based terminal row.
 */
static void click_with_hook(Fx* fx, const char* command, u32 column, u32 row) {
    char hook[SOURCE_CAP];
    int length =
        snprintf(hook, sizeof(hook), "Novus.on(:dirty_changed) { Novus.exec('%s') }", command);
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(hook));
    ruby_ok(fx, hook);
    keys(fx, "iab");
    InputEvent press = { .kind = INPUT_EVENT_MOUSE };
    press.as.mouse.action = MOUSE_PRESS;
    press.as.mouse.button = MOUSE_BUTTON_LEFT;
    press.as.mouse.column = column;
    press.as.mouse.row = row;
    fx_send(fx, press);
    TEST_ASSERT(fx->ws->modal.mode == MODE_NORMAL);
}

/**
 * verify a click survives a hook that closes the clicked split as the insert ends.
 */
static void test_hook_click(void) {
    for (u32 status_row = 0; status_row < 2U; status_row += 1U) {
        Fx fx;
        limited_fx(&fx);
        fx.ws->options.ui.mouse = true;
        keys(&fx, ":vs<CR>");
        const ViewId typing = session_focus(fx.ws->session);
        const ViewRect target = ws_view_const(fx.ws, ws_view_cycle(fx.ws, typing, true))->rect;
        click_with_hook(&fx, "only", target.x + 1U, target.y + (status_row * (target.h - 1U)));
        TEST_ASSERT(view_id_eq(session_focus(fx.ws->session), typing));
        FX_TEXT(&fx, "ab");
        fx_destroy(&fx);
    }
}

/**
 * verify a click on a tab survives a hook that closes its buffer as the insert ends.
 */
static void test_hook_tab_click(void) {
    Fx fx;
    limited_fx(&fx);
    fx.ws->options.ui.mouse = true;
    fx.ws->options.ui.tabline = TABLINE_ALWAYS;
    const BufferId first = fx_view(&fx)->buffer;
    keys(&fx, ":enew<CR>");
    fx_render(&fx);
    HitRegion tab = { 0 };
    for (u64 index = 0; tab.kind != HIT_TAB || tab.index != first.raw; index += 1U) {
        TEST_ASSERT(hit_map_at(fx.ws->mouse.hits, index, &tab));
    }
    char command[SOURCE_CAP];
    int length = snprintf(command, sizeof(command), "bd! %u", first.raw);
    TEST_ASSERT(length > 0 && static_cast(u64, length) < sizeof(command));
    click_with_hook(&fx, command, tab.rect.x + 1U, tab.rect.y);
    TEST_ASSERT(!session_buffer_live(fx.ws->session, first.raw));
    FX_TEXT(&fx, "ab");
    fx_destroy(&fx);
}

/**
 * verify a hook that a substitution triggers may run another one.
 */
static void test_hook_substitute(void) {
    Fx fx;
    snip_fx(&fx, "aaa");
    TEST_ASSERT(script_ensure_bridge(fx.ws) == STATUS_OK);
    ruby_ok(&fx, "Novus.on(:dirty_changed) { Novus.exec('s/b/c/g') }");
    keys(&fx, "%:s/a/b/g<CR>");
    FX_TEXT(&fx, "ccc");
    TEST_ASSERT(fx.ws->job.kind == JOB_NONE);
    fx_destroy(&fx);
}

/**
 * verify text pasted while the file tree has the keyboard stays out of the buffer.
 */
static void test_tree_paste(void) {
    Fx fx;
    limited_fx(&fx);
    ws_resize(fx.ws, 24U, 80U);
    keys(&fx, "ia");
    ruby_ok(&fx, "Novus.exec('tree')");
    TEST_ASSERT(fx.ws->tree.focused);
    fx_paste(&fx, "pasted");
    FX_TEXT(&fx, "a");
    fx_destroy(&fx);
}

/**
 * verify a prompt opened in Insert mode ends the insert, leaving a selection Normal mode allows.
 */
static void test_prompt_ends_insert(void) {
    Fx fx;
    limited_fx(&fx);
    ws_resize(fx.ws, 24U, 80U);
    keys(&fx, "iab");
    ruby_ok(&fx, "Novus.exec('tree')");
    keys(&fx, ":<Esc><Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL && !fx.ws->tree.focused);
    FX_SELS(&fx, fwd(1, 2));
    fx_destroy(&fx);
}

/**
 * verify a plugin that puts a cursor inside a character gets the start of that character.
 */
static void test_cursor_inside(void) {
    Fx fx;
    snip_fx(&fx, "\u00e9x");
    TEST_ASSERT(script_ensure_bridge(fx.ws) == STATUS_OK);
    ruby_ok(&fx, "Novus.view.cursor = 1");
    FX_SELS(&fx, fwd(0, 0));
    ruby_ok(&fx, "Novus.view.set_selections([[1, 3]])");
    FX_SELS(&fx, fwd(0, 3));
    fx_destroy(&fx);
}

/**
 * verify a cursor that a plugin moves keeps its own column when it goes up or down.
 */
static void test_cursor_column(void) {
    Fx fx;
    snip_fx(&fx, "abcd\nabcd\nabcd");
    TEST_ASSERT(script_ensure_bridge(fx.ws) == STATUS_OK);
    keys(&fx, "lll");
    keys(&fx, "j");
    ruby_ok(&fx, "Novus.view.cursor = 0");
    keys(&fx, "j");
    FX_SELS(&fx, fwd(5, 6));
    keys(&fx, "ggj");
    ruby_ok(&fx, "Novus.view.set_selections([[0, 1], [2, 3]])");
    keys(&fx, "j");
    FX_SELS(&fx, fwd(5, 6), fwd(7, 8));
    fx_destroy(&fx);
}

/**
 * every test in this file, by reported name.
 */
static const TestCase CASES[] = {
    { "time", test_time },
    { "read", test_read },
    { "read_errors", test_read_errors },
    { "read_cap", test_read_cap },
    { "read_home", test_read_home },
    { "list_dir", test_list_dir },
    { "language_for", test_language_for },
    { "buffer_language", test_buffer_language },
    { "config_dir", test_config_dir },
    { "accept", test_accept },
    { "accept_unmarked", test_accept_unmarked },
    { "accept_cursors", test_accept_cursors },
    { "language_twice", test_language_twice },
    { "block_raises", test_block_raises },
    { "block_invalid", test_block_invalid },
    { "block_cap", test_block_cap },
    { "block_crlf", test_block_crlf },
    { "context", test_context },
    { "context_scratch", test_context_scratch },
    { "languages", test_languages },
    { "define_errors", test_define_errors },
    { "replace_releases", test_replace_releases },
    { "startup_absent", test_startup_absent },
    { "startup_folder", test_startup_folder },
    { "startup_symlink", test_startup_symlink },
    { "startup_order", test_startup_order },
    { "init_wins", test_init_wins },
    { "ruby_load_author", test_ruby_load_author },
    { "repeat_reload", test_repeat_reload },
    { "nested_require_root", test_nested_require_root },
    { "required_user_child", test_required_user_child },
    { "user_loaded_child_reload", test_user_child_reload },
    { "helper_reload_author", test_helper_reload_author },
    { "nested_reload_author", test_nested_reload_author },
    { "unload_snippet", test_unload_snippet },
    { "plugin_recency", test_plugin_recency },
    { "init_beats_code", test_init_beats_code },
    { "endless_stopped", test_endless_stopped },
    { "endless_ensure", test_endless_ensure },
    { "endless_report", test_endless_report },
    { "endless_plugin", test_endless_plugin },
    { "endless_hook", test_endless_hook },
    { "endless_builtin", test_endless_builtin },
    { "timeout_removed", test_timeout_removed },
    { "hook_kept", test_hook_kept },
    { "nested_eval", test_nested_eval },
    { "nested_load_oom", test_nested_load_oom },
    { "example_headers", test_example_headers },
    { "guard_refuses", test_guard_refuses },
    { "snippet_file", test_snippet_file },
    { "snippet_file_crlf", test_snippet_file_crlf },
    { "snippet_file_reread", test_snippet_file_reread },
    { "snippet_file_errors", test_snippet_file_errors },
    { "snippet_file_language", test_snippet_file_language },
    { "snippet_dir", test_snippet_dir },
    { "snippet_dir_ignored", test_snippet_dir_ignored },
    { "snippet_dir_missing", test_snippet_dir_missing },
    { "guard_allows_reads", test_guard_allows_reads },
    { "guard_covers_report", test_guard_covers_report },
    { "plugin_batch_oom", test_plugin_batch_oom },
    { "hook_typing", test_hook_typing },
    { "hook_dirty", test_hook_dirty },
    { "hook_commit", test_hook_commit },
    { "hook_undo", test_hook_undo },
    { "hook_buffers", test_hook_buffers },
    { "hook_save_name", test_hook_save_name },
    { "hook_click", test_hook_click },
    { "hook_tab_click", test_hook_tab_click },
    { "hook_substitute", test_hook_substitute },
    { "tree_paste", test_tree_paste },
    { "prompt_ends_insert", test_prompt_ends_insert },
    { "cursor_inside", test_cursor_inside },
    { "cursor_column", test_cursor_column },
};

/**
 * run the Ruby snippet tests.
 *
 * @return zero on success.
 */
int main(void) {
    test_run_all(CASES, static_cast(u32, sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
