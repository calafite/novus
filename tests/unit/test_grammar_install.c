#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "config/config.h"
#include "editor/ex.h"
#include "editor/grammar_install.h"
#include "editor/theme.h"
#include "editor/workspace.h"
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

static bool prompt_is(const Fx* fx, const char* expect) {
    return slice_eq(
        slice_from_parts(fx->ws.prompt.text.data, fx->ws.prompt.text.len),
        slice_from_cstr(expect)
    );
}

static bool is_lower_hex(char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

static void run_shell_ok(const char* cmd) {
    int32_t rc = system(cmd);
    TEST_ASSERT(rc == 0);
}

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

static void drain_install(Fx* fx) {
    uint64_t start = fs_monotonic_ns();
    while (ginst_has_active(&fx->ws)) {
        TEST_ASSERT(fs_monotonic_ns() - start < INSTALL_GUARD_NS);
        PollEntry fds[GINST_POLL_CAP];
        uint32_t count = ginst_poll_fds(&fx->ws, fds, GINST_POLL_CAP);
        int32_t timeout = ginst_poll_timeout_ms(&fx->ws);
        bool expired = false;
        TEST_ASSERT(poll_wait(fds, count, timeout, &expired) == STATUS_OK);
        bool changed = false;
        arena_reset(&fx->frame);
        TEST_ASSERT(ginst_handle_poll(&fx->ws, &fx->frame, &changed) == STATUS_OK);
    }
}

static void make_temp_dir(Arena* scratch, char* out, size_t cap) {
    HeapBuf dir = { 0 };
    heap_buf_init(&dir);
    TEST_ASSERT(fs_create_temp_dir(scratch, &dir) == STATUS_OK);
    TEST_ASSERT(dir.len < cap);
    memcpy(out, dir.data, dir.len);
    out[dir.len] = '\0';
    heap_buf_destroy(&dir);
}

static void remove_tree(const char* dir) {
    char cmd[1024];
    int32_t n = snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(cmd));
    run_shell_ok(cmd);
}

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
        cmd,
        sizeof(cmd),
        "mkdir -p '%s/pkg/tree-sitter-json/queries' && "
        "cp -R '%s' '%s/pkg/tree-sitter-json/src' && "
        "cp '%s' '%s/pkg/tree-sitter-json/queries/highlights.scm' && "
        "tar -czf '%s' -C '%s/pkg' tree-sitter-json",
        work_dir,
        src_dir,
        work_dir,
        args->highlights,
        work_dir,
        tgz_path,
        work_dir
    );
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(cmd));
    run_shell_ok(cmd);
    compute_sha256(tgz_path, out_sha);
}

static void test_catalog_entries(const InstallArgs* args) {
    (void)args;
    static const char* const EXPECTED[] = {
        "css", "go", "html", "javascript", "lua",
        "python", "rust", "tsx", "typescript", "yaml",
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
}

static void test_command_and_completion(const InstallArgs* args) {
    (void)args;
    Fx fx = { 0 };
    fx_init(&fx, "");

    TEST_ASSERT(
        ex_exec_line(&fx.ws, &fx.frame, slice_from_cstr("grammar-install")) == STATUS_OK
    );
    TEST_ASSERT(!fx.ws.message_is_error);
    TEST_ASSERT(
        fx_message_is(
            &fx,
            "known grammars: css, go, html, javascript, lua, python, rust, tsx, typescript, yaml"
        )
    );

    TEST_ASSERT(
        ex_exec_line(&fx.ws, &fx.frame, slice_from_cstr("grammar-install unknown"))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx.ws.message_is_error);
    TEST_ASSERT(
        fx_message_is(&fx, "unknown grammar: run :grammar-install to list known grammars")
    );

    TEST_ASSERT(
        ex_exec_line(&fx.ws, &fx.frame, slice_from_cstr("grammar-install css extra"))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx.ws.message_is_error);

    TEST_ASSERT(
        ex_exec_line(&fx.ws, &fx.frame, slice_from_cstr("grammar-install!"))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx.ws.message_is_error);

    keys(&fx, ":grammar-i<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar-install"));
    keys(&fx, " r<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar-install rust"));
    keys(&fx, "<Esc>:grammar-install t<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar-install tsx"));
    keys(&fx, "<Tab>");
    TEST_ASSERT(prompt_is(&fx, "grammar-install typescript"));
    keys(&fx, "<Esc>");

    fx_destroy(&fx);
}

static void test_checksum_mismatch_and_cancel(const InstallArgs* args) {
    Arena scratch = { 0 };
    TEST_ASSERT(arena_init(&scratch, 1U << 16) == STATUS_OK);
    char work_dir[256];
    char cfg_dir[256];
    make_temp_dir(&scratch, work_dir, sizeof(work_dir));
    make_temp_dir(&scratch, cfg_dir, sizeof(cfg_dir));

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
    TEST_ASSERT(
        ginst_start_spec(&fx.ws, &bad_spec, slice_from_cstr(cfg_dir)) == STATUS_OK
    );
    TEST_ASSERT(ginst_has_active(&fx.ws));
    TEST_ASSERT(
        ex_exec_line(&fx.ws, &fx.frame, slice_from_cstr("grammar-install rust"))
        == STATUS_ERR_INVALID
    );
    TEST_ASSERT(fx_message_is(&fx, "grammar install already running"));

    drain_install(&fx);
    TEST_ASSERT(!ginst_has_active(&fx.ws));
    TEST_ASSERT(fx.ws.message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "grammar-install json: checksum mismatch"));
    TEST_ASSERT(grammar_id_is_null(grammar_find(&fx.ws.grammars, slice_from_cstr("json"))));

    char so_path[512];
    n = snprintf(so_path, sizeof(so_path), "%s/grammars/json.so", cfg_dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(so_path));
    FileStat fst = { 0 };
    TEST_ASSERT(
        fs_stat_path(&scratch, slice_from_cstr(so_path), &fst) == STATUS_ERR_NOT_FOUND
    );

    bad_spec.sha256 = real_sha;
    TEST_ASSERT(
        ginst_start_spec(&fx.ws, &bad_spec, slice_from_cstr(cfg_dir)) == STATUS_OK
    );
    TEST_ASSERT(ginst_has_active(&fx.ws));
    fx_key(&fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'c');
    TEST_ASSERT(!ginst_has_active(&fx.ws));
    TEST_ASSERT(fx_message_is(&fx, "cancelled"));

    fx_destroy(&fx);
    remove_tree(cfg_dir);
    remove_tree(work_dir);
    arena_destroy(&scratch);
}

static void test_valid_install_loads_redetects_and_highlights(const InstallArgs* args) {
    Arena scratch = { 0 };
    TEST_ASSERT(arena_init(&scratch, 1U << 16) == STATUS_OK);
    char work_dir[256];
    char cfg_dir[256];
    make_temp_dir(&scratch, work_dir, sizeof(work_dir));
    make_temp_dir(&scratch, cfg_dir, sizeof(cfg_dir));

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
    TEST_ASSERT(
        ws_open_file(&fx.ws, &fx.frame, slice_from_cstr(json_file), &bid) == STATUS_OK
    );
    TEST_ASSERT(ws_show_opened_buffer(&fx.ws, fx.ws.focus, bid) == STATUS_OK);
    TEST_ASSERT(!gparse_active(&ws_buffer(&fx.ws, bid)->gparse));
    TEST_ASSERT(ws_buffer(&fx.ws, bid)->syntax.kind == LEXER_JSON);

    TEST_ASSERT(ginst_start_spec(&fx.ws, &spec, slice_from_cstr(cfg_dir)) == STATUS_OK);
    TEST_ASSERT(ginst_has_active(&fx.ws));
    fx_render(&fx);
    TEST_ASSERT(fx_status_contains(&fx, "installing json"));

    drain_install(&fx);
    TEST_ASSERT(!ginst_has_active(&fx.ws));
    TEST_ASSERT(!fx.ws.message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "grammar json installed"));

    char so_path[512];
    char hl_path[512];
    n = snprintf(so_path, sizeof(so_path), "%s/grammars/json.so", cfg_dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(so_path));
    n = snprintf(hl_path, sizeof(hl_path), "%s/queries/json/highlights.scm", cfg_dir);
    TEST_ASSERT(n > 0 && (size_t)n < sizeof(hl_path));
    FileStat fst = { 0 };
    TEST_ASSERT(fs_stat_path(&scratch, slice_from_cstr(so_path), &fst) == STATUS_OK && fst.is_reg);
    TEST_ASSERT(fs_stat_path(&scratch, slice_from_cstr(hl_path), &fst) == STATUS_OK && fst.is_reg);

    GrammarId gid = grammar_find(&fx.ws.grammars, slice_from_cstr("json"));
    TEST_ASSERT(!grammar_id_is_null(gid));
    TEST_ASSERT(grammar_lang(&fx.ws.grammars, gid)->loaded);
    BufferSlot* slot = ws_buffer(&fx.ws, bid);
    TEST_ASSERT(gparse_active(&slot->gparse));
    TEST_ASSERT(slot->syntax.kind == LEXER_PLAIN);

    fx.ws.syntax_render_ns = UINT64_MAX;
    fx_render(&fx);
    Theme theme = fx.ws.theme;
    TEST_ASSERT(color_eq(cell_grid_at(&fx.grid, 0, 1)->fg, theme.syn_property));
    TEST_ASSERT(color_eq(cell_grid_at(&fx.grid, 0, 6)->fg, theme.syn_number));

    TEST_ASSERT(ginst_start_spec(&fx.ws, &spec, slice_from_cstr(cfg_dir)) == STATUS_OK);
    drain_install(&fx);
    TEST_ASSERT(!fx.ws.message_is_error);
    TEST_ASSERT(fx_message_is(&fx, "grammar json installed (restart to reload)"));

    fx_destroy(&fx);
    remove_tree(cfg_dir);
    remove_tree(work_dir);
    arena_destroy(&scratch);
}

static void test_autoload_installed_catalog_grammars(const InstallArgs* args) {
    Arena scratch = { 0 };
    TEST_ASSERT(arena_init(&scratch, 1U << 16) == STATUS_OK);
    char xdg[256];
    make_temp_dir(&scratch, xdg, sizeof(xdg));

    char cmd[2048];
    int32_t n = snprintf(
        cmd,
        sizeof(cmd),
        "mkdir -p '%s/novus/grammars' '%s/novus/queries/go' && "
        "cp '%s' '%s/novus/grammars/go.so' && "
        "cp '%s' '%s/novus/queries/go/highlights.scm'",
        xdg,
        xdg,
        args->go_fixture,
        xdg,
        args->highlights,
        xdg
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
        TEST_ASSERT(
            config_load(&fx.ws, &fx.frame, slice_empty(), slice_empty(), true, true) == STATUS_OK
        );
        TEST_ASSERT(grammar_id_is_null(grammar_find(&fx.ws.grammars, slice_from_cstr("go"))));
        fx_destroy(&fx);
    }

    {
        Fx fx = { 0 };
        fx_init_sized(&fx, "", 8, 60);
        BufferId bid = BUFFER_NULL;
        TEST_ASSERT(
            ws_open_file(&fx.ws, &fx.frame, slice_from_cstr(go_file), &bid) == STATUS_OK
        );
        TEST_ASSERT(ws_show_opened_buffer(&fx.ws, fx.ws.focus, bid) == STATUS_OK);
        TEST_ASSERT(
            config_load(&fx.ws, &fx.frame, slice_empty(), slice_empty(), false, false)
            == STATUS_OK
        );
        GrammarId gid = grammar_find(&fx.ws.grammars, slice_from_cstr("go"));
        TEST_ASSERT(!grammar_id_is_null(gid));
        TEST_ASSERT(grammar_lang(&fx.ws.grammars, gid)->loaded);
        TEST_ASSERT(gparse_active(&ws_buffer(&fx.ws, bid)->gparse));
        fx.ws.syntax_render_ns = UINT64_MAX;
        fx_render(&fx);
        Theme theme = fx.ws.theme;
        TEST_ASSERT(color_eq(cell_grid_at(&fx.grid, 0, 1)->fg, theme.syn_property));
        TEST_ASSERT(color_eq(cell_grid_at(&fx.grid, 0, 6)->fg, theme.syn_number));
        fx_destroy(&fx);
    }

    {
        Fx fx = { 0 };
        fx_init_sized(&fx, "", 8, 60);
        BufferId bid = BUFFER_NULL;
        TEST_ASSERT(
            ws_open_file(&fx.ws, &fx.frame, slice_from_cstr(gosh_file), &bid) == STATUS_OK
        );
        TEST_ASSERT(ws_show_opened_buffer(&fx.ws, fx.ws.focus, bid) == STATUS_OK);
        TEST_ASSERT(
            config_load(
                &fx.ws, &fx.frame, slice_from_cstr(toml_file), slice_empty(), false, false
            ) == STATUS_OK
        );
        GrammarId gid = grammar_find(&fx.ws.grammars, slice_from_cstr("go"));
        TEST_ASSERT(!grammar_id_is_null(gid));
        TEST_ASSERT(grammar_lang(&fx.ws.grammars, gid)->loaded);
        TEST_ASSERT(gparse_active(&ws_buffer(&fx.ws, bid)->gparse));
        fx_destroy(&fx);
    }

    TEST_ASSERT(unsetenv("XDG_CONFIG_HOME") == 0);
    remove_tree(xdg);
    arena_destroy(&scratch);
}

typedef void (*InstallCaseFn)(const InstallArgs*);

typedef struct {
    const char* name;
    InstallCaseFn fn;
} InstallCase;

static const InstallCase CASES[] = {
    { "catalog_entries", test_catalog_entries },
    { "command_and_completion", test_command_and_completion },
    { "checksum_mismatch_and_cancel", test_checksum_mismatch_and_cancel },
    { "valid_install_loads_redetects_and_highlights",
      test_valid_install_loads_redetects_and_highlights },
    { "autoload_installed_catalog_grammars", test_autoload_installed_catalog_grammars },
};

int main(int argc, char** argv) {
    if (argc != 4) {
        fprintf(
            stderr,
            "usage: test_grammar_install <parser.c> <highlights.scm> <go_fixture>\n"
        );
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
