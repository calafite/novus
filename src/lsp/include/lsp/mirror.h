/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/buffer.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/encoding.h"

constexpr u64 LSP_DOC_MAX_BYTES = 64ULL * 1024ULL * 1024ULL;

typedef struct {
    u32 line;
    u32 character;
} LspPos;

typedef struct {
    ByteBuffer* text;
    ByteBuffer* lines;
    ByteBuffer* text_next;
    ByteBuffer* lines_next;
    ByteBuffer* newlines;
} LspMirror;

typedef struct {
    u64 pos;
    u64 del_len;
    u64 ins_len;
    u64 new_pos;
} LspEdit;

typedef struct {
    LspEncoding encoding;
    bool incremental;
    const LspEdit* edits;
    u64 count;
    ByteSlice inserted;
} LspMirrorApply;

/**
 * initialize an empty document mirror and its scratch buffers.
 */
void lsp_mirror_init(LspMirror* mirror);

/**
 * release all heap buffers owned by a document mirror.
 */
void lsp_mirror_destroy(LspMirror* mirror);

/**
 * clear mirrored text and line index while retaining buffer capacities.
 */
void lsp_mirror_clear(LspMirror* mirror);

/**
 * replace mirrored text with a byte slice; fails with STATUS_ERR_OVERFLOW past LSP_DOC_MAX_BYTES.
 */
[[nodiscard]] ExecStatus lsp_mirror_set_text(LspMirror* mirror, ByteSlice text);

/**
 * replace mirrored text by streaming chunks from buffer via TextSource.
 */
[[nodiscard]] ExecStatus lsp_mirror_load_buffer(LspMirror* mirror, const Buffer* buffer);

/**
 * return the number of lines in the mirrored document, always at least one.
 */
u64 lsp_mirror_line_count(const LspMirror* mirror);

/**
 * return the line bytes excluding any trailing LF and preceding CR.
 */
ByteSlice lsp_mirror_line(const LspMirror* mirror, u64 line);

/**
 * map a byte offset into an LSP line and character position.
 *
 * returns false when byte falls between CR and LF or when line/column exceeds INT32_MAX.
 */
bool lsp_mirror_pos_from_byte(const LspMirror* mirror, LspEncoding encoding, u64 byte, LspPos* out);

/**
 * map an LSP position to a byte offset, clamping past line or document end.
 */
u64 lsp_mirror_byte_from_pos(const LspMirror* mirror, LspEncoding encoding, LspPos target);

/**
 * apply a sorted disjoint edit batch and optionally emit reverse-order content changes.
 *
 * sets out_need_full when any edit lacks a representable range. returns STATUS_ERR_CONFLICT
 * without mutating mirror when edits do not match the current text or inserted slice length.
 */
[[nodiscard]] ExecStatus lsp_mirror_apply(
    LspMirror* mirror,
    const LspMirrorApply* apply,
    PageList* out,
    bool* out_need_full
);

/**
 * append the full mirrored document text as a rangeless content change object.
 */
[[nodiscard]] ExecStatus lsp_mirror_emit_full(const LspMirror* mirror, PageList* out);
