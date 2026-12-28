/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-28
 */
#include "config/config.h"
#include "config/langconf.h"
#include "config/toml_doc.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/config_bridge.h"
#include "workspace_internal.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    fputs(text, f);
    fclose(f);
}

static void test_languages_file_reports_missing_support(void) {
    TEST_ASSERT(!toml_supported());
    char dir[] = "/tmp/novus_toml_off_XXXXXX";
    TEST_ASSERT(mkdtemp(dir) != nullptr);
    char toml[300];
    char rc[300];
    snprintf(toml, sizeof(toml), "%s/languages.toml", dir);
    snprintf(rc, sizeof(rc), "%s/rc", dir);
    write_file(toml, "[[language]]\nname = \"zlang\"\n");
    write_file(rc, "set tabstop 6\n");
    Arena* frame = nullptr;
    TEST_ASSERT(arena_create(1U << 16, &frame) == STATUS_OK);
    Workspace ws = { 0 };
    TEST_ASSERT(
        ws_open_all(&ws, allocator_heap(), frame, (WsOpenSpec){ .rows = 8, .cols = 40 })
        == STATUS_OK
    );
    ConfigLoadSpec spec = {
        .languages_path = slice_from_cstr(toml),
        .rc_path = slice_from_cstr(rc),
        .skip_rc = false,
        .skip_languages = false,
    };
    TEST_ASSERT(config_load(config_bridge_port(&ws), frame, &spec) == STATUS_OK);
    TEST_ASSERT(langconf_error_count(ws.langconf) == 1);
    TEST_ASSERT(langconf_entry_count(ws.langconf) == 0);
    TEST_ASSERT(ws.options.layout.tabstop == 6);
    ByteSlice errors = langconf_errors(ws.langconf);
    bool found = false;
    ByteSlice want = slice_from_cstr("toml support not built");
    for (uint64_t i = 0; i + want.len <= errors.len; i += 1U) {
        found = found || slice_eq(slice_sub(errors, i, i + want.len), want);
    }
    TEST_ASSERT(found);
    ws_destroy(&ws);
    arena_destroy(frame);
    TEST_ASSERT(unlink(toml) == 0 && unlink(rc) == 0 && rmdir(dir) == 0);
}

int main(void) {
    test_languages_file_reports_missing_support();
    fprintf(stdout, "PASS languages_file_reports_missing_support\n");
    return 0;
}
