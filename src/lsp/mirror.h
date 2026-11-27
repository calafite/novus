#pragma once

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/encoding.h"

#include <stdint.h>

/* The server holds no more than this much text of one document. */
constexpr uint64_t LSP_DOC_MAX_BYTES = 64ULL * 1024ULL * 1024ULL;

typedef struct {
    uint32_t line;
    uint32_t character;
} LspPos;

/*
 * A copy of the text the server believes it holds, with the start offset of every line after
 * the first. Content changes are expressed against it, because the buffer has already moved on
 * by the time a change set is committed and the deleted text is gone. Lines end at LF; a CR
 * directly before it belongs to the line break, as the protocol defines. A lone CR is
 * ordinary text here, although the protocol also ends a line at it.
 */
typedef struct {
    HeapBuf text;
    HeapBuf lines;
    HeapBuf text_next;
    HeapBuf lines_next;
    HeapBuf newlines;
} LspMirror;

/*
 * One replacement in coordinates of the text before the step: [pos, pos + del_len) becomes
 * ins_len bytes, which sit at new_pos in the text after it. Edits are sorted and disjoint.
 */
typedef struct {
    uint64_t pos;
    uint64_t del_len;
    uint64_t ins_len;
    uint64_t new_pos;
} LspEdit;

void lsp_mirror_init(LspMirror* m);
void lsp_mirror_destroy(LspMirror* m);
void lsp_mirror_clear(LspMirror* m);

[[nodiscard]] ExecStatus lsp_mirror_set_text(LspMirror* m, ByteSlice text);

/* Replaces the content with the buffer's text; STATUS_ERR_OVERFLOW above LSP_DOC_MAX_BYTES. */
[[nodiscard]] ExecStatus lsp_mirror_load_buffer(LspMirror* m, const Buffer* buf);

uint64_t lsp_mirror_line_count(const LspMirror* m);

/* The line's bytes without its LF, and without a CR before it. */
ByteSlice lsp_mirror_line(const LspMirror* m, uint64_t line);

/*
 * False when byte lies between the CR and LF of a line break, which has no position. Offsets
 * past the end clamp to the end.
 */
bool lsp_mirror_pos_from_byte(const LspMirror* m, LspEncoding enc, uint64_t byte, LspPos* out);

/* Positions past the line or document end clamp to it. */
uint64_t lsp_mirror_byte_from_pos(const LspMirror* m, LspEncoding enc, LspPos pos);

/*
 * Applies edits to the text and appends one content change per edit to out, last edit first,
 * so each range holds when the changes are applied in order. ins holds the inserted bytes of
 * every edit back to back. A comma precedes an entry when out is not empty. incremental false
 * skips the entries. *out_need_full is set when some edit has no representable range (an
 * endpoint inside a CRLF, a position beyond 32 bits), in which case the entries are unusable.
 * STATUS_ERR_CONFLICT means the edits do not fit the text and nothing changed.
 */
[[nodiscard]] ExecStatus lsp_mirror_apply(
    LspMirror* m,
    LspEncoding enc,
    bool incremental,
    const LspEdit* edits,
    uint64_t count,
    ByteSlice ins,
    PageList* out,
    bool* out_need_full
);

/* Appends the whole text as a rangeless content change. */
[[nodiscard]] ExecStatus lsp_mirror_emit_full(const LspMirror* m, PageList* out);
