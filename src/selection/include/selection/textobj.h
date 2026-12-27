/*
 * author: Walter Linhares
 * created: 2026-10-10
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/scan.h"
#include "selection/selection.h"

typedef enum : u8 {
    TEXTOBJ_WORD = 0,
    TEXTOBJ_LONG_WORD,
    TEXTOBJ_PARAGRAPH,
    TEXTOBJ_PAIR,
} TextObjKind;

typedef struct {
    TextObjKind kind;
    bool around;
    u32 count;
    u8 open;
    u8 close;
} TextObjSpec;

typedef struct {
    u8 open;
    u8 close;
    u64 cursor;
    u32 level;
} TextObjPairQuery;

typedef struct {
    u64 open;
    u64 close;
} TextObjPairSpan;

constexpr u64 TEXTOBJ_SCAN_LIMIT = 1ULL << 20;

/**
 * decode a text object selector character into a specification record.
 *
 * @param codepoint selector character such as w, W, p, or a pair delimiter
 * @param out_spec non-null output receiving the parsed specification
 * @return true when codepoint names a supported text object
 */
[[nodiscard]] bool textobj_spec_from_char(u32 codepoint, TextObjSpec* out_spec);

/**
 * map a delimiter selector character to its matching ASCII open and close bytes.
 *
 * supports bracket pairs, b/B aliases for parentheses and braces, and ASCII quotes.
 *
 * @param codepoint selector character to resolve
 * @param out_open non-null output receiving the opening byte
 * @param out_close non-null output receiving the closing byte
 * @return true when codepoint maps to a known ASCII delimiter pair
 */
[[nodiscard]] bool textobj_pair_for_char(u32 codepoint, u8* out_open, u8* out_close);

/**
 * locate the surrounding single-byte ASCII delimiter pair around cursor.
 *
 * a bracket directly under cursor selects its innermost pair; a quote directly under cursor is
 * ambiguous and returns false.
 *
 * @param scan non-null scanner state over the target buffer
 * @param query delimiter bytes, cursor offset, and nesting level (at least 1)
 * @param out_span non-null output receiving open and close delimiter offsets
 * @return true when a matching pair was found within TEXTOBJ_SCAN_LIMIT
 */
[[nodiscard]] bool textobj_find_pair(Scan* scan, TextObjPairQuery query, TextObjPairSpan* out_span);

/**
 * expand or replace each selection with its surrounding text object.
 *
 * selections without a matching object are left unchanged; empty inner pairs produce zero-width
 * selections.
 *
 * @param buffer non-null buffer to inspect
 * @param set non-null selection set updated and normalized in place
 * @param spec text object kind, around/inner flag, count, and pair bytes
 * @return execution status; STATUS_OK on success or read/normalization error
 */
[[nodiscard]] ExecStatus textobj_select(const Buffer* buffer, SelectionSet* set, TextObjSpec spec);

/**
 * jump or extend each selection sitting on a bracket to its matching partner.
 *
 * @param buffer non-null buffer to inspect
 * @param set non-null selection set updated and normalized in place
 * @param extend true to preserve anchor and extend to the partner bracket
 * @return execution status; STATUS_OK on success or read/normalization error
 */
[[nodiscard]] ExecStatus textobj_match_bracket(
    const Buffer* buffer,
    SelectionSet* set,
    bool extend
);
