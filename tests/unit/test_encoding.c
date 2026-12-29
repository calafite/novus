/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor_test_util.h"
#include "ex.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    char dir[64];
} Tmp;

typedef struct {
    const char* bytes;
    u64 length;
    const char* lf_text;
    bool bom;
    bool crlf;
    const char* after_edit_bytes;
    u64 after_len;
    bool in_place;
} RoundTripCase;

/**
 * create a fresh temporary directory for encoding round-trip tests.
 *
 * @param temp output struct receiving the created directory path
 */
static void tmp_make(Tmp* temp) {
    strcpy(temp->dir, "/tmp/novus_enc_XXXXXX");
    TEST_ASSERT(mkdtemp(temp->dir) != nullptr);
}

/**
 * remove a temporary directory and all files inside it.
 *
 * @param temp temporary directory handle to delete
 */
static void tmp_remove(const Tmp* temp) {
    char command[128];
    snprintf(command, sizeof(command), "rm -rf %s", temp->dir);
    TEST_ASSERT(system(command) == 0);
}

/**
 * write raw bytes to a file inside the temporary directory.
 *
 * @param temp temporary directory handle
 * @param name file name inside the directory
 * @param bytes source byte array to write
 * @param length number of bytes to write
 */
static void put_file(const Tmp* temp, const char* name, const u8* bytes, u64 length) {
    char path[160];
    snprintf(path, sizeof(path), "%s/%s", temp->dir, name);
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    TEST_ASSERT(fwrite(bytes, 1, length, file) == length);
    fclose(file);
}

/**
 * read raw bytes from a file inside the temporary directory.
 *
 * @param temp temporary directory handle
 * @param name file name inside the directory
 * @param out destination byte buffer
 * @param capacity maximum number of bytes to read
 * @return number of bytes actually read
 */
static u64 get_file(const Tmp* temp, const char* name, u8* out, u64 capacity) {
    char path[160];
    snprintf(path, sizeof(path), "%s/%s", temp->dir, name);
    FILE* file = fopen(path, "rb");
    TEST_ASSERT(file != nullptr);
    u64 count = fread(out, 1, capacity, file);
    fclose(file);
    return count;
}

/**
 * format a file path inside temp into store and return it as a byte slice.
 *
 * @param temp temporary directory handle
 * @param name file name inside the directory
 * @param store caller-owned output buffer
 * @param capacity capacity of store in bytes
 * @return slice pointing to the formatted path inside store
 */
static ByteSlice path_of(const Tmp* temp, const char* name, char* store, u64 capacity) {
    i32 count = snprintf(store, capacity, "%s/%s", temp->dir, name);
    TEST_ASSERT(count > 0);
    return slice_from_parts(reinterpret_cast(const u8*, store), static_cast(u64, count));
}

/**
 * assert that a buffer's exact byte content matches expected.
 *
 * @param buffer buffer to read
 * @param expected null-terminated expected text
 */
static void text_is(const Buffer* buffer, const char* expected) {
    u64 total = buffer_total_bytes(buffer);
    TEST_ASSERT(total == strlen(expected));
    u8 got[512];
    TEST_ASSERT(total <= sizeof(got));
    if (total > 0) {
        TEST_ASSERT(buffer_read(buffer, 0, total, got) == STATUS_OK);
        TEST_ASSERT(memcmp(got, expected, total) == 0);
    }
}

/**
 * open a fixture file, assert detected encoding and normalized text, save, and verify output bytes.
 *
 * @param spec round-trip expectation descriptor
 */
static void round_trip(RoundTripCase spec) {
    Tmp temp;
    tmp_make(&temp);
    put_file(&temp, "f.txt", reinterpret_cast(const u8*, spec.bytes), spec.length);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    char store[160];
    ByteSlice path = path_of(&temp, "f.txt", store, sizeof(store));
    if (spec.in_place) {
        char hard[160];
        snprintf(hard, sizeof(hard), "%s/hard.txt", temp.dir);
        TEST_ASSERT(link(store, hard) == 0);
    }
    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, path, DEFAULT_MMAP_THRESHOLD, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_has_bom(buffer) == spec.bom);
    TEST_ASSERT(buffer_is_crlf(buffer) == spec.crlf);
    text_is(buffer, spec.lf_text);
    TEST_ASSERT(!buffer_is_dirty(buffer));
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_OK);
    u8 out[512];
    u64 count = get_file(&temp, "f.txt", out, sizeof(out));
    if (spec.after_edit_bytes == nullptr) {
        TEST_ASSERT(count == spec.length && memcmp(out, spec.bytes, spec.length) == 0);
    } else {
        TEST_ASSERT(
            count == spec.after_len && memcmp(out, spec.after_edit_bytes, spec.after_len) == 0
        );
    }
    buffer_destroy(buffer);
    arena_destroy(scratch);
    tmp_remove(&temp);
}

/**
 * verify that CRLF files round-trip identically in both rename and in-place save modes.
 */
static void test_crlf_round_trip(void) {
    round_trip((RoundTripCase){
        .bytes = "a\r\nb\r\n\r\nc",
        .length = 9,
        .lf_text = "a\nb\n\nc",
        .bom = false,
        .crlf = true,
        .in_place = false,
    });
    round_trip((RoundTripCase){
        .bytes = "a\r\nb\r\n\r\nc",
        .length = 9,
        .lf_text = "a\nb\n\nc",
        .bom = false,
        .crlf = true,
        .in_place = true,
    });
}

/**
 * verify that UTF-8 BOM files round-trip identically with LF and CRLF line endings.
 */
static void test_bom_round_trip(void) {
    round_trip((RoundTripCase){
        .bytes = "\xEF\xBB\xBFhi\n",
        .length = 6,
        .lf_text = "hi\n",
        .bom = true,
        .crlf = false,
        .in_place = false,
    });
    round_trip((RoundTripCase){
        .bytes = "\xEF\xBB\xBFhi\r\nyo\r\n",
        .length = 11,
        .lf_text = "hi\nyo\n",
        .bom = true,
        .crlf = true,
        .in_place = false,
    });
    round_trip((RoundTripCase){
        .bytes = "\xEF\xBB\xBFhi\r\nyo\r\n",
        .length = 11,
        .lf_text = "hi\nyo\n",
        .bom = true,
        .crlf = true,
        .in_place = true,
    });
    round_trip((RoundTripCase){
        .bytes = "\xEF\xBB\xBF",
        .length = 3,
        .lf_text = "",
        .bom = true,
        .crlf = false,
        .in_place = false,
    });
}

/**
 * verify that empty, LF, bare CR, and no-newline files remain untouched on save.
 */
static void test_empty_and_lf(void) {
    round_trip((RoundTripCase){ .bytes = "", .length = 0, .lf_text = "" });
    round_trip((RoundTripCase){ .bytes = "x\ny\n", .length = 4, .lf_text = "x\ny\n" });
    round_trip((RoundTripCase){ .bytes = "x\r", .length = 2, .lf_text = "x\r" });
    round_trip((RoundTripCase){
        .bytes = "no newline",
        .length = 10,
        .lf_text = "no newline",
        .in_place = true,
    });
}

/**
 * verify that mixed line endings adopt the majority ending on save.
 */
static void test_mixed_majority(void) {
    round_trip((RoundTripCase){
        .bytes = "a\r\nb\r\nc\n",
        .length = 8,
        .lf_text = "a\nb\nc\n",
        .crlf = true,
        .after_edit_bytes = "a\r\nb\r\nc\r\n",
        .after_len = 9,
    });
    round_trip((RoundTripCase){
        .bytes = "a\nb\nc\r\n",
        .length = 7,
        .lf_text = "a\nb\nc\r\n",
        .crlf = false,
    });
    round_trip((RoundTripCase){
        .bytes = "a\r\nb\n",
        .length = 5,
        .lf_text = "a\nb\n",
        .crlf = true,
        .after_edit_bytes = "a\r\nb\r\n",
        .after_len = 6,
    });
    round_trip((RoundTripCase){
        .bytes = "a\nb\r\n",
        .length = 5,
        .lf_text = "a\nb\r\n",
        .crlf = false,
    });
}

/**
 * verify that edits preserve CRLF output while keeping in-memory line offsets in LF space.
 */
static void test_edits_keep_ending(void) {
    Tmp temp;
    tmp_make(&temp);
    put_file(&temp, "f.txt", reinterpret_cast(const u8*, "one\r\ntwo\r\n"), 10);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    char store[160];
    ByteSlice path = path_of(&temp, "f.txt", store, sizeof(store));
    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, path, DEFAULT_MMAP_THRESHOLD, &buffer)
        == STATUS_OK
    );
    TEST_ASSERT(buffer_line_count(buffer) == 3U);
    u64 start = 0;
    u64 end = 0;
    TEST_ASSERT(buffer_line_range(buffer, 1, &start, &end) == STATUS_OK);
    TEST_ASSERT(start == 4U && end == 7U);
    TEST_ASSERT(
        buffer_apply_edit(
            buffer, (BufferApplySpec){ .offset = 4, .text = slice_from_cstr("new\n") }, nullptr
        )
        == STATUS_OK
    );
    TEST_ASSERT(buffer_is_dirty(buffer));
    TEST_ASSERT(buffer_save(buffer, scratch, slice_empty(), false) == STATUS_OK);
    u8 out[64];
    u64 count = get_file(&temp, "f.txt", out, sizeof(out));
    TEST_ASSERT(count == 15U && memcmp(out, "one\r\nnew\r\ntwo\r\n", 15) == 0);
    buffer_destroy(buffer);
    arena_destroy(scratch);
    tmp_remove(&temp);
}

/**
 * verify that :set fileformat and :set bom update the statusline and convert bytes on save.
 */
static void test_set_encoding_options(void) {
    Tmp temp;
    tmp_make(&temp);
    put_file(&temp, "f.txt", reinterpret_cast(const u8*, "a\nb\n"), 4);
    Fx fixture = { 0 };
    fx_init_sized(&fixture, "", 12, 120);
    char store[160];
    ByteSlice path = path_of(&temp, "f.txt", store, sizeof(store));
    BufferId id = BUFFER_NULL;
    TEST_ASSERT(ws_open_file(fixture.ws, fixture.frame, path, &id) == STATUS_OK);
    TEST_ASSERT(ws_bind_buffer(fixture.ws, session_focus(fixture.ws->session), id) == STATUS_OK);
    const Buffer* buffer = ws_buffer_const(fixture.ws, id)->buf;
    TEST_ASSERT(!buffer_is_crlf(buffer) && !buffer_has_bom(buffer));
    keys(&fixture, ":set fileformat dos<CR>");
    TEST_ASSERT(buffer_is_crlf(buffer));
    TEST_ASSERT(ws_buffer_dirty(fixture.ws, id));
    keys(&fixture, ":set bom<CR>");
    TEST_ASSERT(buffer_has_bom(buffer));
    keys(&fixture, ":set fileformat bogus<CR>");
    TEST_ASSERT(buffer_is_crlf(buffer));
    fx_render(&fixture);
    bool shown = false;
    for (u16 row = 0; row < cell_grid_rows(fixture.grid) && !shown; row += 1U) {
        char line[512] = { 0 };
        u64 length = 0;
        for (u16 column = 0; column < cell_grid_cols(fixture.grid); column += 1U) {
            ByteSlice bytes =
                cell_grid_cell_bytes(fixture.grid, cell_grid_at(fixture.grid, row, column));
            for (u64 index = 0; index < bytes.len && length + 1U < sizeof(line); index += 1U) {
                line[length++] = static_cast(char, bytes.ptr[index]);
            }
        }
        shown = strstr(line, "BOM CRLF") != nullptr;
    }
    TEST_ASSERT(shown);
    keys(&fixture, ":w<CR>");
    TEST_ASSERT(!ws_buffer_dirty(fixture.ws, id));
    u8 out[64];
    u64 count = get_file(&temp, "f.txt", out, sizeof(out));
    TEST_ASSERT(
        count == 9U
        && memcmp(
               out,
               "\xEF\xBB\xBF"
               "a\r\nb\r\n",
               9
           ) == 0
    );
    keys(&fixture, ":set fileformat unix<CR>:set nobom<CR>:w<CR>");
    count = get_file(&temp, "f.txt", out, sizeof(out));
    TEST_ASSERT(count == 4U && memcmp(out, "a\nb\n", 4) == 0);
    fx_destroy(&fixture);
    tmp_remove(&temp);
}

/**
 * verify that saving a buffer under a new path preserves its BOM and CRLF encoding.
 */
static void test_save_as_encoding(void) {
    Tmp temp;
    tmp_make(&temp);
    put_file(
        &temp, "f.txt",
        reinterpret_cast(
            const u8*, "\xEF\xBB\xBF"
                       "a\r\n"
        ),
        6
    );
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(4096, &scratch) == STATUS_OK);
    char store[160];
    ByteSlice path = path_of(&temp, "f.txt", store, sizeof(store));
    Buffer* buffer = nullptr;
    TEST_ASSERT(
        buffer_open_file(test_allocator(), scratch, path, DEFAULT_MMAP_THRESHOLD, &buffer)
        == STATUS_OK
    );
    char other_store[160];
    ByteSlice other = path_of(&temp, "g.txt", other_store, sizeof(other_store));
    TEST_ASSERT(buffer_save(buffer, scratch, other, false) == STATUS_OK);
    u8 out[64];
    u64 count = get_file(&temp, "g.txt", out, sizeof(out));
    TEST_ASSERT(
        count == 6U
        && memcmp(
               out,
               "\xEF\xBB\xBF"
               "a\r\n",
               6
           ) == 0
    );
    buffer_destroy(buffer);
    arena_destroy(scratch);
    tmp_remove(&temp);
}

/**
 * run all encoding unit tests.
 *
 * @return zero on success
 */
int main(void) {
    const TestCase cases[] = {
        { "crlf_round_trip", test_crlf_round_trip },
        { "bom_round_trip", test_bom_round_trip },
        { "empty_and_lf", test_empty_and_lf },
        { "mixed_majority", test_mixed_majority },
        { "edits_keep_ending", test_edits_keep_ending },
        { "set_options_and_statusline", test_set_encoding_options },
        { "save_as", test_save_as_encoding },
    };
    test_run_all(cases, static_cast(u32, sizeof(cases) / sizeof(cases[0])));
    return 0;
}
