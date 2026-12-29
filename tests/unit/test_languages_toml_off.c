/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-29
 */
#include "config/config.h"
#include "config/langconf.h"
#include "config/toml_doc.h"
#include "config_bridge.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/**
 * write null-terminated text to a file path.
 *
 * @param path destination file path
 * @param text null-terminated contents to write
 */
static void write_file(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    static_cast(void, fputs(text, file));
    static_cast(void, fclose(file));
}

/**
 * verify loading languages.toml reports missing toml support while rc still applies.
 */
static void test_off_languages_toml(void) {
    TEST_ASSERT(!toml_supported());
    char dir[] = "/tmp/novus_toml_off_XXXXXX";
    TEST_ASSERT(mkdtemp(dir) != nullptr);
    char toml[300];
    char rc[300];
    test_fmt(toml, sizeof(toml), "%s/languages.toml", dir);
    test_fmt(rc, sizeof(rc), "%s/rc", dir);
    write_file(toml, "[[language]]\nname = \"zlang\"\n");
    write_file(rc, "set tabstop 6\n");
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace* ws = nullptr;
    TEST_ASSERT(
        ws_create(test_allocator(), frame, (WsOpenSpec){ .rows = 8, .cols = 40 }, &ws) == STATUS_OK
    );
    ConfigLoadSpec spec = {
        .languages_path = slice_from_cstr(toml),
        .rc_path = slice_from_cstr(rc),
        .skip_rc = false,
        .skip_languages = false,
    };
    TEST_ASSERT(config_load(config_bridge_port(ws), frame, &spec) == STATUS_OK);
    TEST_ASSERT(langconf_error_count(ws->langconf) == 1);
    TEST_ASSERT(langconf_entry_count(ws->langconf) == 0);
    TEST_ASSERT(ws->options.layout.tabstop == 6);
    ByteSlice errors = langconf_errors(ws->langconf);
    bool found = false;
    ByteSlice want = slice_from_cstr("toml support not built");
    for (u64 index = 0; index + want.len <= errors.len; index += 1U) {
        found = found || slice_eq(slice_sub(errors, index, index + want.len), want);
    }
    TEST_ASSERT(found);
    ws_destroy(ws);
    arena_destroy(frame);
    TEST_ASSERT(unlink(toml) == 0 && unlink(rc) == 0 && rmdir(dir) == 0);
}

/**
 * run the toml-disabled config loading test.
 *
 * @return zero when the test succeeds
 */
int main(void) {
    test_off_languages_toml();
    fprintf(stdout, "PASS languages_file_reports_missing_support\n");
    return 0;
}
