/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-27
 */
#include "config/toml_doc.h"
#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/app.h"
#include "grammar/grammar.h"
#include "term/tty.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint64_t ARGS_MIN_BLOCK = 4096;

static const char* status_text(ExecStatus st) {
    switch (st) {
    case STATUS_OK:
        return "ok";
    case STATUS_ERR_OOM:
        return "out of memory";
    case STATUS_ERR_IO:
        return "I/O error";
    case STATUS_ERR_INVALID:
        return "invalid argument or not a regular file";
    case STATUS_ERR_NOT_FOUND:
        return "not found";
    case STATUS_ERR_OVERFLOW:
        return "overflow";
    case STATUS_ERR_BUSY:
        return "busy";
    case STATUS_ERR_CONFLICT:
        return "conflict";
    }
    return "unknown error";
}

int main(int argc, char** argv) {
    if (!tty_is_stdio_interactive()) {
        fputs("novus: stdin and stdout must be a terminal\n", stderr);
        return 1;
    }
    grammar_runtime_init();
    toml_runtime_init();
    uint32_t max_paths = argc > 1 ? (uint32_t)(argc - 1) : 0U;
    uint64_t bytes = (uint64_t)max_paths * (uint64_t)sizeof(ByteSlice);
    Arena args = { 0 };
    void* raw = nullptr;
    if (arena_init(&args, ARGS_MIN_BLOCK + bytes) != STATUS_OK
        || arena_alloc(&args, bytes + 1U, 8, &raw) != STATUS_OK) {
        arena_destroy(&args);
        fputs("novus: out of memory\n", stderr);
        return 1;
    }
    ByteSlice* paths = raw;
    uint32_t path_count = 0;
    ByteSlice rc_path = slice_empty();
    ByteSlice languages_path = slice_empty();
    bool skip_rc = false;
    bool has_languages_flag = false;
    bool skip_languages_flag = false;
    bool end_of_flags = false;
    for (int i = 1; i < argc; i += 1) {
        if (!end_of_flags && strcmp(argv[i], "--") == 0) {
            end_of_flags = true;
            continue;
        }
        if (!end_of_flags && strcmp(argv[i], "-u") == 0) {
            if (i + 1 >= argc) {
                arena_destroy(&args);
                fputs("novus: -u requires an argument\n", stderr);
                return 1;
            }
            i += 1;
            if (strcmp(argv[i], "NONE") == 0) {
                skip_rc = true;
                rc_path = slice_empty();
            } else {
                skip_rc = false;
                rc_path = slice_from_cstr(argv[i]);
            }
            continue;
        }
        if (!end_of_flags && (strcmp(argv[i], "-L") == 0 || strcmp(argv[i], "--languages") == 0)) {
            if (i + 1 >= argc) {
                arena_destroy(&args);
                fputs("novus: -L requires an argument\n", stderr);
                return 1;
            }
            i += 1;
            has_languages_flag = true;
            if (strcmp(argv[i], "NONE") == 0) {
                skip_languages_flag = true;
                languages_path = slice_empty();
            } else {
                skip_languages_flag = false;
                languages_path = slice_from_cstr(argv[i]);
            }
            continue;
        }
        paths[path_count] = slice_from_cstr(argv[i]);
        path_count += 1U;
    }
    bool skip_languages = has_languages_flag ? skip_languages_flag : skip_rc;
    ExecStatus st =
        app_run_with_config(paths, path_count, rc_path, languages_path, skip_rc, skip_languages);
    arena_destroy(&args);
    if (st != STATUS_OK) {
        fprintf(stderr, "novus: %s\n", status_text(st));
        return 1;
    }
    return 0;
}
