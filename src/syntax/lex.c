#include "syntax/lex.h"

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex_c.h"
#include "syntax/state_table.h"

#include <assert.h>
#include <stdint.h>

typedef struct {
    const char* ext;
    LexerKind kind;
} ExtEntry;

static const ExtEntry EXTENSIONS[] = {
    { "c", LEXER_C },
    { "cc", LEXER_C },
    { "cpp", LEXER_C },
    { "cxx", LEXER_C },
    { "h", LEXER_C },
    { "hh", LEXER_C },
    { "hpp", LEXER_C },
    { "hxx", LEXER_C },
};

constexpr uint32_t EXTENSION_COUNT = (uint32_t)(sizeof(EXTENSIONS) / sizeof(EXTENSIONS[0]));

static const LexerKind SELECTABLE[] = { LEXER_PLAIN, LEXER_C };

constexpr uint32_t SELECTABLE_COUNT = (uint32_t)(sizeof(SELECTABLE) / sizeof(SELECTABLE[0]));

void lex_out_push(LexOut* out, uint32_t start, uint32_t end, TokenKind kind) {
    assert(out != nullptr);
    assert(start < end);
    if (out->count > 0) {
        TokenSpan* last = &out->spans[out->count - 1U];
        if (last->end == start && last->kind == kind) {
            last->end = end;
            return;
        }
    }
    if (out->count >= out->cap) {
        return;
    }
    out->spans[out->count] = (TokenSpan){ .start = start, .end = end, .kind = kind };
    out->count += 1U;
}

[[nodiscard]] ExecStatus lex_line(
    LexerKind kind,
    StateTable* table,
    LineState in,
    ByteSlice line,
    LexOut* out
) {
    assert(table != nullptr);
    assert(out != nullptr);
    assert(line.len <= LEX_LINE_MAX);
    out->count = 0;
    out->state = LINE_STATE_DEFAULT;
    switch (kind) {
    case LEXER_PLAIN:
        return STATUS_OK;
    case LEXER_C:
        return lex_c_line(table, in, line, out);
    case LEXER_SHELL:
    case LEXER_MARKDOWN:
    case LEXER_DIFF:
    case LEXER_DATA:
        return STATUS_OK;
    }
    return STATUS_OK;
}

LexerKind lexer_detect(ByteSlice path) {
    uint64_t base = 0;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    ByteSlice name = slice_drop(path, base);
    uint64_t dot = name.len;
    for (uint64_t i = 0; i < name.len; i += 1U) {
        if (name.ptr[i] == '.') {
            dot = i;
        }
    }
    if (dot == name.len || dot == 0) {
        return LEXER_PLAIN;
    }
    ByteSlice ext = slice_drop(name, dot + 1U);
    for (uint32_t i = 0; i < EXTENSION_COUNT; i += 1U) {
        if (slice_eq(ext, slice_from_cstr(EXTENSIONS[i].ext))) {
            return EXTENSIONS[i].kind;
        }
    }
    return LEXER_PLAIN;
}

ByteSlice lexer_name(LexerKind kind) {
    switch (kind) {
    case LEXER_PLAIN:
        return slice_from_cstr("plain");
    case LEXER_C:
        return slice_from_cstr("c");
    case LEXER_SHELL:
        return slice_from_cstr("shell");
    case LEXER_MARKDOWN:
        return slice_from_cstr("markdown");
    case LEXER_DIFF:
        return slice_from_cstr("diff");
    case LEXER_DATA:
        return slice_from_cstr("data");
    }
    return slice_from_cstr("plain");
}

uint32_t lexer_selectable_count(void) {
    return SELECTABLE_COUNT;
}

LexerKind lexer_selectable(uint32_t index) {
    assert(index < SELECTABLE_COUNT);
    return SELECTABLE[index];
}

bool lexer_from_name(ByteSlice name, LexerKind* out) {
    assert(out != nullptr);
    if (slice_eq(name, slice_from_cstr("cpp")) || slice_eq(name, slice_from_cstr("c++"))) {
        *out = LEXER_C;
        return true;
    }
    for (uint32_t i = 0; i < SELECTABLE_COUNT; i += 1U) {
        if (slice_eq(name, lexer_name(SELECTABLE[i]))) {
            *out = SELECTABLE[i];
            return true;
        }
    }
    return false;
}
