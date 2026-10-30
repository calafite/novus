#pragma once

#include "buffer/buffer.h"
#include "core/types.h"
#include "selection/scan.h"
#include "selection/selection.h"

#include <stdint.h>

typedef enum : uint8_t {
    TEXTOBJ_WORD = 0,
    TEXTOBJ_LONG_WORD,
    TEXTOBJ_PARAGRAPH,
    TEXTOBJ_PAIR,
} TextObjKind;

typedef struct {
    TextObjKind kind;
    bool around;
    uint32_t count;
    uint8_t open;
    uint8_t close;
} TextObjSpec;

constexpr uint64_t TEXTOBJ_SCAN_LIMIT = 1ULL << 20;

bool textobj_spec_from_char(uint32_t ch, TextObjSpec* out);
bool textobj_pair_for_char(uint32_t ch, uint8_t* open, uint8_t* close);

/*
 * Delimiters are single ASCII bytes; a bracket under cursor selects its innermost pair, while a
 * cursor on a quote (open == close) is ambiguous and finds nothing.
 */
bool textobj_find_pair(
    Scan* s,
    uint8_t open,
    uint8_t close,
    uint64_t cursor,
    uint32_t level,
    uint64_t* out_open,
    uint64_t* out_close
);

/* Leaves selections without a surrounding object unchanged; empty inside-pair is zero-width. */
[[nodiscard]] ExecStatus textobj_select(const Buffer* buf, SelectionSet* set, TextObjSpec spec);
[[nodiscard]] ExecStatus textobj_match_bracket(const Buffer* buf, SelectionSet* set, bool extend);
