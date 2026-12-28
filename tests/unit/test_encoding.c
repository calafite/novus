/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/ex.h"
#include "workspace_internal.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    char dir[64];
} Tmp;

static void tmp_make(Tmp* t) {
    strcpy(t->dir, "/tmp/novus_enc_XXXXXX");
    TEST_ASSERT(mkdtemp(t->dir) != nullptr);
}

static void tmp_remove(const Tmp* t) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", t->dir);
    TEST_ASSERT(system(cmd) == 0);
}

static void put_file(const Tmp* t, const char* name, const uint8_t* bytes, uint64_t len) {
    char path[160];
    snprintf(path, sizeof(path), "%s/%s", t->dir, name);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    TEST_ASSERT(fwrite(bytes, 1, len, f) == len);
    fclose(f);
}

static uint64_t get_file(const Tmp* t, const char* name, uint8_t* out, uint64_t cap) {
    char path[160];
    snprintf(path, sizeof(path), "%s/%s", t->dir, name);
    FILE* f = fopen(path, "rb");
    TEST_ASSERT(f != nullptr);
    uint64_t n = fread(out, 1, cap, f);
    fclose(f);
    return n;
}

static ByteSlice path_of(const Tmp* t, const char* name, char* store, uint64_t cap) {
    int32_t n = snprintf(store, cap, "%s/%s", t->dir, name);
    TEST_ASSERT(n > 0);
    return slice_from_parts((const uint8_t*)store, (uint64_t)n);
}

static void text_is(const Buffer* buf, const char* expected) {
    uint64_t total = buffer_total_bytes(buf);
    TEST_ASSERT(total == strlen(expected));
    uint8_t got[512];
    TEST_ASSERT(total <= sizeof(got));
    if (total > 0) {
        TEST_ASSERT(buffer_read(buf, 0, total, got) == STATUS_OK);
        TEST_ASSERT(memcmp(got, expected, total) == 0);
    }
}

static void round_trip(
    const char* bytes,
    uint64_t len,
    const char* lf_text,
    bool bom,
    bool crlf,
    const char* after_edit_bytes,
    uint64_t after_len,
    bool in_place
) {
    Tmp t;
    tmp_make(&t);
    put_file(&t, "f.txt", (const uint8_t*)bytes, len);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    char store[160];
    ByteSlice path = path_of(&t, "f.txt", store, sizeof(store));
    if (in_place) {
        char hard[160];
        snprintf(hard, sizeof(hard), "%s/hard.txt", t.dir);
        TEST_ASSERT(link(store, hard) == 0);
    }
    Buffer* buf = nullptr;
    TEST_ASSERT(
        buffer_open_file(allocator_heap(), scratch, path, DEFAULT_MMAP_THRESHOLD, &buf) == STATUS_OK
    );
    TEST_ASSERT(buffer_has_bom(buf) == bom);
    TEST_ASSERT(buffer_is_crlf(buf) == crlf);
    text_is(buf, lf_text);
    TEST_ASSERT(!buffer_is_dirty(buf));
    TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), false) == STATUS_OK);
    uint8_t out[512];
    uint64_t n = get_file(&t, "f.txt", out, sizeof(out));
    if (after_edit_bytes == nullptr) {
        TEST_ASSERT(n == len && memcmp(out, bytes, len) == 0);
    } else {
        TEST_ASSERT(n == after_len && memcmp(out, after_edit_bytes, after_len) == 0);
    }
    buffer_destroy(buf);
    arena_destroy(scratch);
    tmp_remove(&t);
}

static void test_crlf_file_round_trips_exactly(void) {
    round_trip("a\r\nb\r\n\r\nc", 9, "a\nb\n\nc", false, true, nullptr, 0, false);
    round_trip("a\r\nb\r\n\r\nc", 9, "a\nb\n\nc", false, true, nullptr, 0, true);
}

static void test_bom_files_round_trip_exactly(void) {
    round_trip("\xEF\xBB\xBFhi\n", 6, "hi\n", true, false, nullptr, 0, false);
    round_trip("\xEF\xBB\xBFhi\r\nyo\r\n", 11, "hi\nyo\n", true, true, nullptr, 0, false);
    round_trip("\xEF\xBB\xBFhi\r\nyo\r\n", 11, "hi\nyo\n", true, true, nullptr, 0, true);
    round_trip("\xEF\xBB\xBF", 3, "", true, false, nullptr, 0, false);
}

static void test_empty_and_lf_files_are_untouched(void) {
    round_trip("", 0, "", false, false, nullptr, 0, false);
    round_trip("x\ny\n", 4, "x\ny\n", false, false, nullptr, 0, false);
    round_trip("x\r", 2, "x\r", false, false, nullptr, 0, false);
    round_trip("no newline", 10, "no newline", false, false, nullptr, 0, true);
}

static void test_mixed_endings_follow_the_majority(void) {
    round_trip("a\r\nb\r\nc\n", 8, "a\nb\nc\n", false, true, "a\r\nb\r\nc\r\n", 9, false);
    round_trip("a\nb\nc\r\n", 7, "a\nb\nc\r\n", false, false, nullptr, 0, false);
    round_trip("a\r\nb\n", 5, "a\nb\n", false, true, "a\r\nb\r\n", 6, false);
    round_trip("a\nb\r\n", 5, "a\nb\r\n", false, false, nullptr, 0, false);
}

static void test_edits_keep_the_ending_and_offsets_stay_lf(void) {
    Tmp t;
    tmp_make(&t);
    put_file(&t, "f.txt", (const uint8_t*)"one\r\ntwo\r\n", 10);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    char store[160];
    ByteSlice path = path_of(&t, "f.txt", store, sizeof(store));
    Buffer* buf = nullptr;
    TEST_ASSERT(
        buffer_open_file(allocator_heap(), scratch, path, DEFAULT_MMAP_THRESHOLD, &buf) == STATUS_OK
    );
    TEST_ASSERT(buffer_line_count(buf) == 3U);
    uint64_t start = 0;
    uint64_t end = 0;
    TEST_ASSERT(buffer_line_range(buf, 1, &start, &end) == STATUS_OK);
    TEST_ASSERT(start == 4U && end == 7U);
    TEST_ASSERT(
        buffer_apply_edit(
            buf, (BufferApplySpec){ .offset = 4, .text = slice_from_cstr("new\n") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_is_dirty(buf));
    TEST_ASSERT(buffer_save(buf, scratch, slice_empty(), false) == STATUS_OK);
    uint8_t out[64];
    uint64_t n = get_file(&t, "f.txt", out, sizeof(out));
    TEST_ASSERT(n == 15U && memcmp(out, "one\r\nnew\r\ntwo\r\n", 15) == 0);
    buffer_destroy(buf);
    arena_destroy(scratch);
    tmp_remove(&t);
}

static void test_set_fileformat_and_bom_convert_on_save(void) {
    Tmp t;
    tmp_make(&t);
    put_file(&t, "f.txt", (const uint8_t*)"a\nb\n", 4);
    Fx fx = { 0 };
    fx_init_sized(&fx, "", 12, 120);
    char store[160];
    ByteSlice path = path_of(&t, "f.txt", store, sizeof(store));
    BufferId id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fx.ws, fx.frame, path, &id) == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fx.ws, session_focus(fx.ws->session), id) == STATUS_OK);
    const Buffer* buf = ws_buffer_const(fx.ws, id)->buf;
    TEST_ASSERT(!buffer_is_crlf(buf) && !buffer_has_bom(buf));
    keys(&fx, ":set fileformat dos<CR>");
    TEST_ASSERT(buffer_is_crlf(buf));
    TEST_ASSERT(ws_buffer_dirty(fx.ws, id));
    keys(&fx, ":set bom<CR>");
    TEST_ASSERT(buffer_has_bom(buf));
    keys(&fx, ":set fileformat bogus<CR>");
    TEST_ASSERT(buffer_is_crlf(buf));
    fx_render(&fx);
    bool shown = false;
    for (uint16_t r = 0; r < cell_grid_rows(fx.grid) && !shown; r += 1U) {
        char line[512] = { 0 };
        uint64_t len = 0;
        for (uint16_t c = 0; c < cell_grid_cols(fx.grid); c += 1U) {
            ByteSlice b = cell_grid_cell_bytes(fx.grid, cell_grid_at(fx.grid, r, c));
            for (uint64_t i = 0; i < b.len && len + 1U < sizeof(line); i += 1U) {
                line[len++] = (char)b.ptr[i];
            }
        }
        shown = strstr(line, "BOM CRLF") != nullptr;
    }
    TEST_ASSERT(shown);
    keys(&fx, ":w<CR>");
    TEST_ASSERT(!ws_buffer_dirty(fx.ws, id));
    uint8_t out[64];
    uint64_t n = get_file(&t, "f.txt", out, sizeof(out));
    TEST_ASSERT(
        n == 9U
        && memcmp(
               out,
               "\xEF\xBB\xBF"
               "a\r\nb\r\n",
               9
           ) == 0
    );
    keys(&fx, ":set fileformat unix<CR>:set nobom<CR>:w<CR>");
    n = get_file(&t, "f.txt", out, sizeof(out));
    TEST_ASSERT(n == 4U && memcmp(out, "a\nb\n", 4) == 0);
    fx_destroy(&fx);
    tmp_remove(&t);
}

static void test_save_as_keeps_the_encoding(void) {
    Tmp t;
    tmp_make(&t);
    put_file(
        &t, "f.txt",
        (const uint8_t*)"\xEF\xBB\xBF"
                        "a\r\n",
        6
    );
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    char store[160];
    ByteSlice path = path_of(&t, "f.txt", store, sizeof(store));
    Buffer* buf = nullptr;
    TEST_ASSERT(
        buffer_open_file(allocator_heap(), scratch, path, DEFAULT_MMAP_THRESHOLD, &buf) == STATUS_OK
    );
    char other_store[160];
    ByteSlice other = path_of(&t, "g.txt", other_store, sizeof(other_store));
    TEST_ASSERT(buffer_save(buf, scratch, other, false) == STATUS_OK);
    uint8_t out[64];
    uint64_t n = get_file(&t, "g.txt", out, sizeof(out));
    TEST_ASSERT(
        n == 6U
        && memcmp(
               out,
               "\xEF\xBB\xBF"
               "a\r\n",
               6
           ) == 0
    );
    buffer_destroy(buf);
    arena_destroy(scratch);
    tmp_remove(&t);
}

int main(void) {
    const TestCase cases[] = {
        { "crlf_round_trip", test_crlf_file_round_trips_exactly },
        { "bom_round_trip", test_bom_files_round_trip_exactly },
        { "empty_and_lf", test_empty_and_lf_files_are_untouched },
        { "mixed_majority", test_mixed_endings_follow_the_majority },
        { "edits_keep_ending", test_edits_keep_the_ending_and_offsets_stay_lf },
        { "set_options_and_statusline", test_set_fileformat_and_bom_convert_on_save },
        { "save_as", test_save_as_keeps_the_encoding },
    };
    test_run_all(cases, (uint32_t)(sizeof(cases) / sizeof(cases[0])));
    return 0;
}
