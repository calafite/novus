#include "core/arena.h"
#include "core/slice.h"
#include "core/tty.h"
#include "core/types.h"
#include "editor/app.h"

#include <stdint.h>
#include <stdio.h>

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
    uint32_t count = argc > 1 ? (uint32_t)(argc - 1) : 0U;
    uint64_t bytes = (uint64_t)count * (uint64_t)sizeof(ByteSlice);
    Arena args = { 0 };
    void* raw = nullptr;
    if (arena_init(&args, ARGS_MIN_BLOCK + bytes) != STATUS_OK
        || arena_alloc(&args, bytes + 1U, 8, &raw) != STATUS_OK) {
        arena_destroy(&args);
        fputs("novus: out of memory\n", stderr);
        return 1;
    }
    ByteSlice* paths = raw;
    for (uint32_t i = 0; i < count; i += 1U) {
        paths[i] = slice_from_cstr(argv[i + 1U]);
    }
    ExecStatus st = app_run(paths, count);
    arena_destroy(&args);
    if (st != STATUS_OK) {
        fprintf(stderr, "novus: %s\n", status_text(st));
        return 1;
    }
    return 0;
}
