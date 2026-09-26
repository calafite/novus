#include "core/slice.h"
#include "core/types.h"
#include "core/tty.h"
#include "editor/app.h"

#include <stdio.h>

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
    if (argc > 2) {
        fputs("usage: novus [FILE]\n", stderr);
        return 2;
    }
    if (!tty_is_stdio_interactive()) {
        fputs("novus: stdin and stdout must be a terminal\n", stderr);
        return 1;
    }
    ByteSlice path = argc == 2 ? slice_from_cstr(argv[1]) : slice_empty();
    ExecStatus st = app_run(path);
    if (st != STATUS_OK) {
        fprintf(stderr, "novus: %s\n", status_text(st));
        return 1;
    }
    return 0;
}
