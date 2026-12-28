/*
 * author: Walter Linhares
 * created: 2026-12-07
 * modified: 2026-12-28
 */
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "buffer/buffer.h"
#include "config/config.h"
#include "editor/config_bridge.h"
#include "editor/ex.h"
#include "editor/grammar_install.h"
#include "editor/picker.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "grammar/parse.h"
#include "syntax/lex.h"
#include "term/grid.h"
#include "term/input.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

constexpr uint64_t INSTALL_GUARD_NS = 30ULL * 1000000000ULL;

typedef struct {
    const char* parser_c;
    const char* highlights;
    const char* go_fixture;
} InstallArgs;

/**
 * checks whether the workspace prompt matches an expected message.
 *
 * compares the length-delimited prompt without creating a temporary string.
 *
 * params: fx is the editor fixture and expect is the expected text.
 * returns true when the prompt is identical.
 */
static bool prompt_is(const Fx* fx, const char* expect) {
    return slice_eq(byte_buffer_slice(fx->ws->prompt.text), slice_from_cstr(expect));
}

/**
 * checks whether a character is a lowercase hexadecimal digit.
 *
 * accepts decimal digits and lowercase letters from a through f.
 *
 * params: ch is the character to check.
 * returns true when ch is a lowercase hexadecimal digit.
 */
static bool is_lower_hex(char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

/**
 * runs a test shell command and asserts that it succeeds.
 *
 * the helper is limited to fixed test setup and cleanup commands.
 *
 * params: cmd is the command to execute.
 * failure: aborts the test when the command fails.
 */
static void run_shell_ok(const char* cmd) {
    int32_t rc = system(cmd);
    TEST_ASSERT(rc == 0);
}

/**
 * reads a file's sha-256 digest using the system utility.
 *
 * captures exactly 64 lowercase hexadecimal characters from sha256sum.
 *
 * params: path is the input file and out_hex receives the digest.
 * failure: aborts the test when the utility or output is invalid.
 */
static void compute_sha256(const char* path, char out_hex[65]) {
    char cmd[1024];
    int32_t n = snprintf(cmd, sizeof(cmd), "sha256sum '%s'", path);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(cmd));
    FILE* f = popen(cmd, "r");
    TEST_ASSERT(f != nullptr);
    size_t got = fread(out_hex, 1, 64, f);
    TEST_ASSERT(got == 64);
    out_hex[64] = '\0';
    TEST_ASSERT(pclose(f) == 0);
}

/**
 * polls an active installer until it exits.
 *
 * handles process output and bounds the wait with a monotonic timeout.
 *
 * params: fx is the editor fixture whose installer is being drained.
 * failure: aborts the test on timeout or a polling error.
 */
static void drain_install(Fx* fx) {
    uint64_t start = fs_monotonic_ns();
    while (ginst_has_active(fx->ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < INSTALL_GUARD_NS);
        PollEntry fds[GINST_POLL_CAP];
        uint32_t count = ginst_poll_fds(fx->ws, fds, GINST_POLL_CAP);
        int32_t timeout = ginst_poll_timeout_ms(fx->ws);
        bool expired = false;
        TEST_ASSERT(poll_wait(fds, count, timeout, &expired) == STATUS_OK);
        bool changed = false;
        arena_reset(fx->frame);
        TEST_ASSERT(ginst_handle_poll(fx->ws, fx->frame, &changed) == STATUS_OK);
    }
}

/**
 * creates a temporary directory and copies its path to a bounded buffer.
 *
 * uses the caller-owned arena for the filesystem helper's temporary result.
 *
 * params: scratch is the temporary arena, out is the destination, cap is its capacity.
 * failure: aborts the test when creation or copying fails.
 */
static void make_temp_dir(Arena* scratch, char* out, size_t cap) {
    ByteBuffer* dir = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, dir) == STATUS_OK);
    ByteSlice sl = byte_buffer_slice(dir);
    TEST_ASSERT(sl.len < cap);
    memcpy(out, sl.ptr, sl.len);
    out[sl.len] = '\0';
    byte_buffer_destroy(dir);
}

/**
 * removes a test directory tree.
 *
 * passes the bounded path to the system removal utility.
 *
 * params: dir is the temporary directory path.
 * failure: aborts the test when removal fails.
 */
static void remove_tree(const char* dir) {
    char cmd[1024];
    int32_t n = snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(cmd));
    run_shell_ok(cmd);
}

/**
 * packages a fixture parser and query into a local installer archive.
 *
 * creates the directory structure expected by the grammar installer and
 * computes a digest over the resulting archive.
 *
 * params: args supplies fixture paths; work_dir is the temporary root;
 * tgz_path and out_sha receive the archive path and digest.
 * failure: aborts the test when packaging or hashing fails.
 */
static void build_test_tarball(
    const InstallArgs* args,
    const char* work_dir,
    char* tgz_path,
    size_t tgz_cap,
    char out_sha[65]
) {
    char src_dir[512];
    int32_t n = snprintf(src_dir, sizeof(src_dir), "%s", args->parser_c);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(src_dir));
    char* slash = strrchr(src_dir, '/');
    TEST_ASSERT(slash != nullptr);
    *slash = '\0';

    n = snprintf(tgz_path, tgz_cap, "%s/json.tar.gz", work_dir);
    TEST_ASSERT(n > 0 && (size_t)n < tgz_cap);

    char cmd[2048];
    n = snprintf(
        cmd, sizeof(cmd),
        "mkdir -p '%s/pkg/tree-sitter-json/queries' && "
        "cp -R '%s' '%s/pkg/tree-sitter-json/src' && "
        "cp '%s' '%s/pkg/tree-sitter-json/queries/highlights.scm' && "
        "tar -czf '%s' -C '%s/pkg' tree-sitter-json",
        work_dir, src_dir, work_dir, args->highlights, work_dir, tgz_path, work_dir
    );
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(cmd));
    run_shell_ok(cmd);
    compute_sha256(tgz_path, out_sha);
}

/**
 * verifies catalog ordering and the required fields of each entry.
 *
 * walks the offline catalog without fetching or compiling grammars.
 *
 * params: args is unused because this test is deterministic and offline.
 * failure: reports an assertion when catalog metadata is invalid.
 */
static void test_catalog_entries(const InstallArgs* args) {
    (void)args;
    static const char* const EXPECTED[] = {
        "css",    "go",   "html", "java", "javascript", "lua",
        "python", "ruby", "rust", "tsx",  "typescript", "yaml",
    };
    uint32_t expected_count = (uint32_t)(sizeof(EXPECTED) / sizeof(EXPECTED[0]));
    TEST_ASSERT(grammar_catalog_count() == expected_count);

    for (uint32_t i = 0; i < expected_count; i += 1U) {
        const GrammarSpec* spec = grammar_catalog_at(i);
        TEST_ASSERT(spec != nullptr);
        TEST_ASSERT(strcmp(spec->name, EXPECTED[i]) == 0);
        if (i > 0) {
            TEST_ASSERT(strcmp(grammar_catalog_at(i - 1U)->name, spec->name) < 0);
        }
        TEST_ASSERT(grammar_name_valid(slice_from_cstr(spec->name)));
        TEST_ASSERT(spec->version != nullptr && spec->version[0] == 'v');
        TEST_ASSERT(spec->url != nullptr && strncmp(spec->url, "https://", 8) == 0);
        TEST_ASSERT(spec->sha256 != nullptr && strlen(spec->sha256) == 64U);
        for (uint32_t j = 0; j < 64U; j += 1U) {
            TEST_ASSERT(is_lower_hex(spec->sha256[j]));
        }
        TEST_ASSERT(spec->src_dir != nullptr && spec->src_dir[0] != '\0');
        TEST_ASSERT(spec->highlights_rel != nullptr && spec->highlights_rel[0] != '\0');
        TEST_ASSERT(spec->ext_count > 0 && spec->exts != nullptr);
        TEST_ASSERT(grammar_catalog_find(slice_from_cstr(spec->name)) == spec);
    }
    TEST_ASSERT(grammar_catalog_find(slice_from_cstr("unknown")) == nullptr);

    const GrammarSpec* java = grammar_catalog_find(slice_from_cstr("java"));
    TEST_ASSERT(java != nullptr);
    TEST_ASSERT(strcmp(java->version, "v0.23.5") == 0);
    TEST_ASSERT(
        strcmp(
            java->url, "https://github.com/tree-sitter/tree-sitter-java/archive/"
                       "94703d5a6bed02b98e438d7cad1136c01a60ba2c.tar.gz"
        )
        == 0
    );
    TEST_ASSERT(
        strcmp(java->sha256, "39dea56cc3bb5fb1658f79b195a92b6f08885886bca636adf2dc6243af641c47")
        == 0
    );
    TEST_ASSERT(!java->has_scanner);
    TEST_ASSERT(java->ext_count == 1U);
    TEST_ASSERT(strcmp(java->exts[0], "java") == 0);
    TEST_ASSERT(java->shebang_count == 0U);
    TEST_ASSERT(grammar_catalog_match(slice_from_cstr("Main.java"), slice_empty()) == java);

    const GrammarSpec* ruby = grammar_catalog_find(slice_from_cstr("ruby"));
    TEST_ASSERT(ruby != nullptr);
    TEST_ASSERT(strcmp(ruby->version, "v0.23.1") == 0);
    TEST_ASSERT(
        strcmp(
            ruby->url, "https://github.com/tree-sitter/tree-sitter-ruby/archive/"
                       "71bd32fb7607035768799732addba884a37a6210.tar.gz"
        )
        == 0
    );
    TEST_ASSERT(
        strcmp(ruby->sha256, "e520d4cda2805db82b5a44ec84ba048e30d91770851b4a173490e0d45e4cb555")
        == 0
    );
    TEST_ASSERT(ruby->has_scanner);
    TEST_ASSERT(ruby->ext_count == 1U);
    TEST_ASSERT(strcmp(ruby->exts[0], "rb") == 0);
    TEST_ASSERT(ruby->shebang_count == 1U);
    TEST_ASSERT(strcmp(ruby->shebangs[0], "ruby") == 0);
    TEST_ASSERT(grammar_catalog_match(slice_from_cstr("script.rb"), slice_empty()) == ruby);
    TEST_ASSERT(
        grammar_catalog_match(
            slice_from_cstr("script"), slice_from_cstr("#!/usr/bin/env ruby --disable-gems")
        )
        == ruby
    );
    TEST_ASSERT(
        grammar_catalog_match(slice_from_cstr("Main.java"), slice_from_cstr("#!/usr/bin/env ruby"))
        == java
    );
    TEST_ASSERT(
        grammar_catalog_match(slice_from_cstr("script.txt"), slice_from_cstr("#!/usr/bin/env perl"))
        == nullptr
    );
}

/**
 * checks whether a picker result label contains the requested text.
 *
 * scans the selected result's length-delimited label.
 *
 * params: fx is the editor fixture, match_idx is the result index, needle is the text.
 * returns true when the label contains the text.
 */
static bool picker_label_has(const Fx* fx, uint32_t match_idx, const char* needle) {
    const PickerState* p = &fx->ws->picker;
    const PickerItem* item = picker_item_at(p, picker_match_at(p, match_idx)->item_idx);
    ByteSlice label = picker_item_label(p, item);
    size_t nlen = strlen(needle);
    for (uint64_t i = 0; i + nlen <= label.len; i += 1U) {
        if (memcmp(label.ptr + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * checks the install command, picker, completion, and invalid arguments.
 *
 * uses isolated configuration storage and verifies observable editor state.
 *
 * params: args is unused because no archive is installed in this test.
 * failure: reports an assertion when command behavior differs.
 */
static void test_command_and_completion(const InstallArgs* args) {
    (void)args;
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    char xdg[256];
    make_temp_dir(scratch, xdg, sizeof(xdg));
    TEST_ASSERT(setenv("XDG_CONFIG_HOME", xdg, 1) == 0);

    Fx fx = { 0 };
    fx_init(&fx, "");

    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("grammar-install")) == STATUS_OK);
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws->picker.kind == PICKER_GRAMMARS);
    TEST_ASSERT(picker_item_count(&fx.ws->picker) == grammar_catalog_count());
    TEST_ASSERT(picker_label_has(&fx, 0, "css"));
    TEST_ASSERT(picker_label_has(&fx, 0, "available"));
    TEST_ASSERT(picker_label_has(&fx, 0, ".css"));
    fx_render(&fx);
    keys(&fx, "rust");
    TEST_ASSERT(picker_match_count(&fx.ws->picker) >= 1U);
    TEST_ASSERT(picker_label_has(&fx, 0, "rust"));
    TEST_ASSERT(picker_label_has(&fx, 0, ".rs"));
    keys(&fx, "<Esc>");
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);

    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("grammar-install unknown"))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx.ws->msg_log->message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "unknown grammar: run :grammar-install to list known grammars"));

    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("grammar-install css extra"))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx.ws->msg_log->message_is_error);

    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("grammar-install!")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx.ws->msg_log->message_is_error);

    keys(&fx, ":grammar-i<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar-install"));
    keys(&fx, " rust<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar-install rust"));
    keys(&fx, "<Esc>:grammar-install t<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar-install tsx"));
    keys(&fx, "<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar-install typescript"));
    keys(&fx, "<Esc>");

    fx_destroy(&fx);
    TEST_ASSERT(unsetenv("XDG_CONFIG_HOME") == 0);
    remove_tree(xdg);
    arena_destroy(scratch);
}

/*
 * purpose: verify the enabled-build language report and its lack of grammar-loading side effects.
 * invariants: catalog names occur once and the grammar registry count stays unchanged.
 * algorithm: execute the command, read its scratch report, and assert the advertised capabilities.
 * params: args supplies the fixture arguments required by the surrounding test runner.
 * returns: void; failed assertions terminate the unit test.
 */
static void test_languages_command(const InstallArgs* args) {
    (void)args;
    Fx fx = { 0 };
    fx_init(&fx, "hello\n");
    uint32_t buffers_before = ws_buffer_count(fx.ws);
    uint32_t languages_before = grammar_registry_count(fx.ws->grammars);
    TEST_ASSERT(grammar_supported());
    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("languages")) == STATUS_OK);
    TEST_ASSERT(ws_buffer_count(fx.ws) == buffers_before + 1U);
    TEST_ASSERT(grammar_registry_count(fx.ws->grammars) == languages_before);
    const Buffer* report = ws_buffer_const(fx.ws, ws_focused_view_const(fx.ws)->buffer)->buf;
    uint64_t report_len = buffer_total_bytes(report);
    TEST_ASSERT(report_len < 4096U);
    char report_text[4096];
    TEST_ASSERT(buffer_read(report, 0, report_len, (uint8_t*)report_text) == STATUS_OK);
    report_text[report_len] = '\0';
    TEST_ASSERT(strstr(report_text, "c - built-in lexer\n") != nullptr);
    TEST_ASSERT(strstr(report_text, "rust - built-in lexer fallback; ") != nullptr);
    TEST_ASSERT(
        strstr(report_text, "css - optional Tree-sitter grammar; run :grammar-install css")
        != nullptr
    );
    const char* rust_row = strstr(report_text, "rust - ");
    TEST_ASSERT(rust_row != nullptr);
    TEST_ASSERT(strstr(rust_row + strlen("rust - "), "rust - ") == nullptr);
    fx_destroy(&fx);
}

/**
 * verifies checksum failures and cancellation leave no installed grammar.
 *
 * runs the installer against a generated local archive in isolated storage.
 *
 * params: args provides parser and query fixtures.
 * failure: reports an assertion when an invalid or cancelled install persists.
 */
static void test_checksum_mismatch_and_cancel(const InstallArgs* args) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    char work_dir[256];
    char cfg_dir[256];
    make_temp_dir(scratch, work_dir, sizeof(work_dir));
    make_temp_dir(scratch, cfg_dir, sizeof(cfg_dir));

    char tgz_path[512];
    char real_sha[65];
    build_test_tarball(args, work_dir, tgz_path, sizeof(tgz_path), real_sha);

    char url[600];
    int32_t n = snprintf(url, sizeof(url), "file://%s", tgz_path);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(url));

    static const char* const EXTS[] = { "json" };
    GrammarSpec bad_spec = {
        .name = "json",
        .version = "v0.24.8",
        .url = url,
        .sha256 = "0000000000000000000000000000000000000000000000000000000000000000",
        .src_dir = "src",
        .has_scanner = false,
        .highlights_rel = "queries/highlights.scm",
        .exts = EXTS,
        .ext_count = 1,
    };

    Fx fx = { 0 };
    fx_init(&fx, "");
    TEST_ASSERT(ginst_start_spec(fx.ws, &bad_spec, slice_from_cstr(cfg_dir)) == STATUS_OK);
    TEST_ASSERT(ginst_has_active(fx.ws));
    TEST_ASSERT(
        ex_exec_line(fx.ws, fx.frame, slice_from_cstr("grammar-install rust")) == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx_message_is(&fx, "grammar install already running"));

    drain_install(&fx);
    TEST_ASSERT(!ginst_has_active(fx.ws));
    TEST_ASSERT(fx.ws->msg_log->message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "grammar-install json: checksum mismatch"));
    TEST_ASSERT(grammar_id_is_null(grammar_find(fx.ws->grammars, slice_from_cstr("json"))));

    char so_path[512];
    n = snprintf(so_path, sizeof(so_path), "%s/grammars/json.so", cfg_dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(so_path));
    FileStat fst = { 0 };
    TEST_ASSERT(fs_stat_path(scratch, slice_from_cstr(so_path), &fst) == STATUS_ERR_NOT_FOUND);

    bad_spec.sha256 = real_sha;
    TEST_ASSERT(ginst_start_spec(fx.ws, &bad_spec, slice_from_cstr(cfg_dir)) == STATUS_OK);
    TEST_ASSERT(ginst_has_active(fx.ws));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'c');
    TEST_ASSERT(!ginst_has_active(fx.ws));
    TEST_ASSERT(fx_message_is(&fx, "cancelled"));

    fx_destroy(&fx);
    remove_tree(cfg_dir);
    remove_tree(work_dir);
    arena_destroy(scratch);
}

/**
 * verifies that a valid install loads and highlights a matching file.
 *
 * installs a generated local grammar and checks parsing and captured styles.
 *
 * params: args provides parser and query fixtures.
 * failure: reports an assertion when installation or highlighting fails.
 */
static void test_valid_install_loads_redetects_and_highlights(const InstallArgs* args) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    char work_dir[256];
    char cfg_dir[256];
    make_temp_dir(scratch, work_dir, sizeof(work_dir));
    make_temp_dir(scratch, cfg_dir, sizeof(cfg_dir));

    char tgz_path[512];
    char sha[65];
    build_test_tarball(args, work_dir, tgz_path, sizeof(tgz_path), sha);

    char url[600];
    int32_t n = snprintf(url, sizeof(url), "file://%s", tgz_path);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(url));

    char json_file[512];
    n = snprintf(json_file, sizeof(json_file), "%s/sample.json", work_dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(json_file));
    FILE* f = fopen(json_file, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs("{\"a\": 42}\n", f) >= 0);
    TEST_ASSERT(fclose(f) == 0);

    static const char* const EXTS[] = { "json" };
    GrammarSpec spec = {
        .name = "json",
        .version = "v0.24.8",
        .url = url,
        .sha256 = sha,
        .src_dir = "src",
        .has_scanner = false,
        .highlights_rel = "queries/highlights.scm",
        .exts = EXTS,
        .ext_count = 1,
    };

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 8, 60);
    BufferId bid = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(json_file), &bid) == STATUS_OK);
    TEST_ASSERT(ws_show_opened(fx.ws, session_focus(fx.ws->session), bid) == STATUS_OK);
    TEST_ASSERT(!grammar_parse_is_active(ws_buffer(fx.ws, bid)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, bid)->syntax) == LEXER_JSON);

    TEST_ASSERT(ginst_start_spec(fx.ws, &spec, slice_from_cstr(cfg_dir)) == STATUS_OK);
    TEST_ASSERT(ginst_has_active(fx.ws));
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "installing json"));

    drain_install(&fx);
    TEST_ASSERT(!ginst_has_active(fx.ws));
    TEST_ASSERT(!fx.ws->msg_log->message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "grammar json installed"));

    char so_path[512];
    char hl_path[512];
    n = snprintf(so_path, sizeof(so_path), "%s/grammars/json.so", cfg_dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(so_path));
    n = snprintf(hl_path, sizeof(hl_path), "%s/queries/json/highlights.scm", cfg_dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(hl_path));
    FileStat fst = { 0 };
    TEST_ASSERT(fs_stat_path(scratch, slice_from_cstr(so_path), &fst) == STATUS_OK && fst.is_reg);
    TEST_ASSERT(fs_stat_path(scratch, slice_from_cstr(hl_path), &fst) == STATUS_OK && fst.is_reg);

    GrammarId gid = grammar_find(fx.ws->grammars, slice_from_cstr("json"));
    TEST_ASSERT(!grammar_id_is_null(gid));
    TEST_ASSERT(grammar_lang_is_loaded(fx.ws->grammars, gid));
    BufferSlot* slot = ws_buffer(fx.ws, bid);
    TEST_ASSERT(grammar_parse_is_active(slot->gparse));
    TEST_ASSERT(syntax_cache_kind(slot->syntax) == LEXER_PLAIN);

    fx.ws->timing.syntax_render_ns = UINT64_MAX;
    fx_render(&fx);
    const Theme* theme = fx.ws->theme;
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_PROPERTY))
    );
    TEST_ASSERT(
        color_eq(cell_grid_at(fx.grid, 0, 6)->fg, theme_role_color(theme, THEME_ROLE_SYN_NUMBER))
    );

    TEST_ASSERT(ginst_start_spec(fx.ws, &spec, slice_from_cstr(cfg_dir)) == STATUS_OK);
    drain_install(&fx);
    TEST_ASSERT(!fx.ws->msg_log->message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "grammar json installed (restart to reload)"));

    fx_destroy(&fx);
    remove_tree(cfg_dir);
    remove_tree(work_dir);
    arena_destroy(scratch);
}

/**
 * verifies startup loading of an already installed catalog grammar.
 *
 * seeds isolated config storage and checks the loaded registry entry.
 *
 * params: args provides parser and query fixtures.
 * failure: reports an assertion when startup does not load the grammar.
 */
static void test_autoload_installed_catalog_grammars(const InstallArgs* args) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    char xdg[256];
    make_temp_dir(scratch, xdg, sizeof(xdg));

    char cmd[2048];
    int32_t n = snprintf(
        cmd, sizeof(cmd),
        "mkdir -p '%s/novus/grammars' '%s/novus/queries/go' && "
        "cp '%s' '%s/novus/grammars/go.so' && "
        "cp '%s' '%s/novus/queries/go/highlights.scm'",
        xdg, xdg, args->go_fixture, xdg, args->highlights, xdg
    );
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(cmd));
    run_shell_ok(cmd);

    char go_file[512];
    n = snprintf(go_file, sizeof(go_file), "%s/main.go", xdg);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(go_file));
    FILE* f = fopen(go_file, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs("{\"k\": 9}\n", f) >= 0);
    TEST_ASSERT(fclose(f) == 0);

    char gosh_file[512];
    n = snprintf(gosh_file, sizeof(gosh_file), "%s/alt.gosh", xdg);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(gosh_file));
    f = fopen(gosh_file, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs("{\"x\": 7}\n", f) >= 0);
    TEST_ASSERT(fclose(f) == 0);

    char toml_file[512];
    n = snprintf(toml_file, sizeof(toml_file), "%s/custom.toml", xdg);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(toml_file));
    f = fopen(toml_file, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs("[[language]]\nname = \"go\"\nextensions = [\"go\", \"gosh\"]\n", f) >= 0);
    TEST_ASSERT(fclose(f) == 0);

    TEST_ASSERT(setenv("XDG_CONFIG_HOME", xdg, 1) == 0);

    {
        Fx fx = { 0 };
        fx_init_sized(&fx, "", 8, 60);
        ConfigLoadSpec spec = {
            .languages_path = slice_empty(),
            .rc_path = slice_empty(),
            .skip_rc = true,
            .skip_languages = true,
        };
        TEST_ASSERT(config_load(config_bridge_port(fx.ws), fx.frame, &spec) == STATUS_OK);
        TEST_ASSERT(grammar_id_is_null(grammar_find(fx.ws->grammars, slice_from_cstr("go"))));
        fx_destroy(&fx);
    }

    {
        Fx fx = { 0 };
        fx_init_sized(&fx, "", 8, 60);
        BufferId bid = BUFFER_NULL;
        TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(go_file), &bid) == STATUS_OK);
        TEST_ASSERT(ws_show_opened(fx.ws, session_focus(fx.ws->session), bid) == STATUS_OK);
        ConfigLoadSpec spec = {
            .languages_path = slice_empty(),
            .rc_path = slice_empty(),
            .skip_rc = false,
            .skip_languages = false,
        };
        TEST_ASSERT(config_load(config_bridge_port(fx.ws), fx.frame, &spec) == STATUS_OK);
        GrammarId gid = grammar_find(fx.ws->grammars, slice_from_cstr("go"));
        TEST_ASSERT(!grammar_id_is_null(gid));
        TEST_ASSERT(grammar_lang_is_loaded(fx.ws->grammars, gid));
        TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, bid)->gparse));
        fx.ws->timing.syntax_render_ns = UINT64_MAX;
        fx_render(&fx);
        const Theme* theme = fx.ws->theme;
        TEST_ASSERT(color_eq(
            cell_grid_at(fx.grid, 0, 1)->fg, theme_role_color(theme, THEME_ROLE_SYN_PROPERTY)
        ));
        TEST_ASSERT(color_eq(
            cell_grid_at(fx.grid, 0, 6)->fg, theme_role_color(theme, THEME_ROLE_SYN_NUMBER)
        ));

        keys(&fx, ":grammar-install<CR>");
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER && fx.ws->picker.kind == PICKER_GRAMMARS);
        keys(&fx, "go");
        TEST_ASSERT(picker_label_has(&fx, 0, "go"));
        TEST_ASSERT(picker_label_has(&fx, 0, "loaded"));
        keys(&fx, "<CR>");
        TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
        TEST_ASSERT(fx_message_is(&fx, "go: grammar already loaded"));

        fx_destroy(&fx);
    }

    {
        Fx fx = { 0 };
        fx_init_sized(&fx, "", 8, 60);
        keys(&fx, ":grammar-install<CR>");
        TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER && fx.ws->picker.kind == PICKER_GRAMMARS);
        keys(&fx, "go");
        TEST_ASSERT(picker_label_has(&fx, 0, "go"));
        TEST_ASSERT(picker_label_has(&fx, 0, "installed"));
        keys(&fx, "<Esc>");
        fx_destroy(&fx);
    }

    {
        Fx fx = { 0 };
        fx_init_sized(&fx, "", 8, 60);
        BufferId bid = BUFFER_NULL;
        TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(gosh_file), &bid) == STATUS_OK);
        TEST_ASSERT(ws_show_opened(fx.ws, session_focus(fx.ws->session), bid) == STATUS_OK);
        ConfigLoadSpec spec = {
            .languages_path = slice_from_cstr(toml_file),
            .rc_path = slice_empty(),
            .skip_rc = false,
            .skip_languages = false,
        };
        TEST_ASSERT(config_load(config_bridge_port(fx.ws), fx.frame, &spec) == STATUS_OK);
        GrammarId gid = grammar_find(fx.ws->grammars, slice_from_cstr("go"));
        TEST_ASSERT(!grammar_id_is_null(gid));
        TEST_ASSERT(grammar_lang_is_loaded(fx.ws->grammars, gid));
        TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, bid)->gparse));
        fx_destroy(&fx);
    }

    TEST_ASSERT(unsetenv("XDG_CONFIG_HOME") == 0);
    remove_tree(xdg);
    arena_destroy(scratch);
}

/**
 * writes a complete text fixture to a file.
 *
 * opens in binary mode to preserve the supplied bytes exactly.
 *
 * params: path is the destination and text is the file content.
 * failure: aborts the test when writing or closing fails.
 */
static void write_text_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fputs(text, f) >= 0);
    TEST_ASSERT(fclose(f) == 0);
}

/**
 * verifies grammar detection hints for files opened without an installed parser.
 *
 * covers known grammar extensions, shebang detection, and an installed fixture.
 *
 * params: args provides parser and query fixtures.
 * failure: reports an assertion when file detection or its hint is incorrect.
 */
static void test_open_file_grammar_onboarding_hint(const InstallArgs* args) {
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &scratch) == STATUS_OK);
    char work_dir[256];
    make_temp_dir(scratch, work_dir, sizeof(work_dir));

    char rs_path[512];
    char py_path[512];
    char txt_path[512];
    char c_path[512];
    char go_path[512];
    char rs2_path[512];
    TEST_ASSERT(snprintf(rs_path, sizeof(rs_path), "%s/main.css", work_dir) > 0);
    TEST_ASSERT(snprintf(py_path, sizeof(py_path), "%s/run_script", work_dir) > 0);
    TEST_ASSERT(snprintf(txt_path, sizeof(txt_path), "%s/notes.txt", work_dir) > 0);
    TEST_ASSERT(snprintf(c_path, sizeof(c_path), "%s/main.c", work_dir) > 0);
    TEST_ASSERT(snprintf(go_path, sizeof(go_path), "%s/main.go", work_dir) > 0);
    TEST_ASSERT(snprintf(rs2_path, sizeof(rs2_path), "%s/lib.html", work_dir) > 0);
    write_text_file(rs_path, "fn main() {}\n");
    write_text_file(py_path, "#!/usr/bin/env python3\nprint(1)\n");
    write_text_file(txt_path, "hello\n");
    write_text_file(c_path, "int main(void) { return 0; }\n");
    write_text_file(go_path, "{\"k\": 1}\n");
    write_text_file(rs2_path, "pub fn x() {}\n");

    Fx fx = { 0 };
    fx_init_sized(&fx, "", 8, 80);

    BufferId id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(txt_path), &id) == STATUS_OK);
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);

    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(c_path), &id) == STATUS_OK);
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);

    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(rs_path), &id) == STATUS_OK);
    TEST_ASSERT(!fx.ws->msg_log->message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "no grammar for css; run :grammar-install css"));

    fx.ws->msg_log->message_len = 0;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(py_path), &id) == STATUS_OK);
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, id)->syntax) == LEXER_PYTHON);
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);

    char cmd[600];
    TEST_ASSERT(snprintf(cmd, sizeof(cmd), ":e %s<CR>", rs2_path) > 0);
    keys(&fx, cmd);
    TEST_ASSERT(fx_message_is(&fx, "no grammar for html; run :grammar-install html"));

    TEST_ASSERT(ex_exec_line(fx.ws, fx.frame, slice_from_cstr("language go ext go")) == STATUS_OK);
    GrammarId go_id = grammar_find(fx.ws->grammars, slice_from_cstr("go"));
    TEST_ASSERT(!grammar_id_is_null(go_id));
    GrammarReport rep = { 0 };
    TEST_ASSERT(
        grammar_load_library(
            fx.ws->grammars, go_id, fx.frame, slice_from_cstr(args->go_fixture), &rep
        )
        == STATUS_OK
    );
    fx.ws->msg_log->message_len = 0;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, slice_from_cstr(go_path), &id) == STATUS_OK);
    TEST_ASSERT(grammar_parse_is_active(ws_buffer(fx.ws, id)->gparse));
    TEST_ASSERT(syntax_cache_kind(ws_buffer(fx.ws, id)->syntax) == LEXER_PLAIN);
    TEST_ASSERT(fx.ws->msg_log->message_len == 0);

    fx_destroy(&fx);
    remove_tree(work_dir);
    arena_destroy(scratch);
}

typedef void (*InstallCaseFn)(const InstallArgs*);

typedef struct {
    const char* name;
    InstallCaseFn fn;
} InstallCase;

static const InstallCase CASES[] = {
    { "catalog_entries", test_catalog_entries },
    { "command_and_completion", test_command_and_completion },
    { "languages_command", test_languages_command },
    { "checksum_mismatch_and_cancel", test_checksum_mismatch_and_cancel },
    { "valid_install_loads_redetects_and_highlights",
      test_valid_install_loads_redetects_and_highlights },
    { "autoload_installed_catalog_grammars", test_autoload_installed_catalog_grammars },
    { "open_file_grammar_onboarding_hint", test_open_file_grammar_onboarding_hint },
};

/**
 * runs each grammar installer test case using the supplied fixtures.
 *
 * initializes the runtime once, then reports each completed case.
 *
 * params: argc and argv contain the parser, query, and grammar fixture paths.
 * returns zero when every case succeeds, or a usage error for invalid arguments.
 */
int main(int argc, char** argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: test_grammar_install <parser.c> <highlights.scm> <go_fixture>\n");
        return 2;
    }
    grammar_runtime_init();
    InstallArgs args = {
        .parser_c = argv[1],
        .highlights = argv[2],
        .go_fixture = argv[3],
    };
    uint32_t count = (uint32_t)(sizeof(CASES) / sizeof(CASES[0]));
    for (uint32_t i = 0; i < count; i += 1U) {
        CASES[i].fn(&args);
        fprintf(stdout, "PASS %s\n", CASES[i].name);
    }
    fprintf(stdout, "Ran %u tests successfully.\n", count);
    return 0;
}
