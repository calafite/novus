#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t COMP_ROWS = 10;
constexpr uint32_t COMP_LSP_ITEMS_MAX = 2000;
constexpr uint32_t COMP_WORD_ITEMS_MAX = 4096;
constexpr uint32_t COMP_PATH_ITEMS_MAX = 2048;
constexpr uint32_t COMP_STRINGS_MAX = 4U * 1024U * 1024U;
constexpr uint32_t COMP_EXTRA_MAX = 32;
constexpr uint32_t COMP_DIR_CACHE_MAX = 1U << 20;

constexpr uint8_t COMP_FLAG_DIR = 1;
constexpr uint8_t COMP_FLAG_HIDDEN = 2;

/* The numeric order is the ranking priority: a lower source wins between equal scores. */
typedef enum : uint8_t {
    COMP_SRC_LSP = 0,
    COMP_SRC_PATH,
    COMP_SRC_WORD,
} CompSource;

/*
 * One completion candidate of any source. Strings live in CompState.strings. back and fwd are
 * the bytes before and after the cursor the item's edit replaces, measured on the line the
 * request was made on; text is what replaces them. extra_off and extra_count select entries of
 * CompState.extras. seq is the item's rank among equals: lower is more recent or closer.
 */
typedef struct {
    uint32_t label_off;
    uint32_t label_len;
    uint32_t detail_off;
    uint32_t detail_len;
    uint32_t filter_off;
    uint32_t filter_len;
    uint32_t text_off;
    uint32_t text_len;
    uint32_t back;
    uint32_t fwd;
    uint32_t extra_off;
    uint32_t extra_count;
    uint32_t seq;
    uint8_t kind;
    uint8_t flags;
    CompSource source;
} CompItem;

/* An additional text edit of an LSP item, in the server's positions. */
typedef struct {
    uint32_t start_line;
    uint32_t start_char;
    uint32_t end_line;
    uint32_t end_char;
    uint32_t text_off;
    uint32_t text_len;
} CompExtra;

typedef struct {
    uint32_t item;
    int32_t score;
} CompMatch;

/*
 * The popup's state. line_start is where the request's line began, kept current through every
 * change, and req_col the cursor's byte offset on it at request time, so the bytes typed since
 * are the cursor's column now minus req_col. word_back is how much text the candidates replace
 * lay before the cursor then: the identifier, or the last path component in path mode.
 * dirs caches directory listings for the session as records of key, names and entries.
 * want_local says whether words and paths join the server's items; lsp_items and lsp_strings
 * mark where the server's share of items and strings ends and gather_plen is the prefix length
 * the local words were filtered with. armed with armed_ns is the pending auto-open.
 */
typedef struct {
    HeapBuf strings;
    HeapBuf items;
    HeapBuf extras;
    HeapBuf matches;
    HeapBuf dirs;
    uint64_t line_start;
    uint64_t armed_ns;
    uint64_t lsp_items;
    uint64_t lsp_strings;
    uint32_t buffer;
    uint32_t req_col;
    uint32_t word_back;
    uint32_t selected;
    uint32_t scroll;
    uint32_t seq;
    uint32_t gather_plen;
    bool incomplete;
    bool open;
    bool manual;
    bool want_local;
    bool path_mode;
    bool armed;
} CompState;

void comp_state_init(CompState* comp);
void comp_state_destroy(CompState* comp);

/* Drops the candidates and closes the popup; the directory cache and auto-open stay. */
void comp_state_reset(CompState* comp);

uint64_t comp_item_count(const CompState* comp);
const CompItem* comp_items(const CompState* comp);
uint64_t comp_match_count(const CompState* comp);
const CompMatch* comp_matches(const CompState* comp);
ByteSlice comp_string(const CompState* comp, uint32_t off, uint32_t len);

/* Appends text to the string pool; STATUS_ERR_OVERFLOW once the pool is full. */
[[nodiscard]] ExecStatus comp_store(CompState* comp, ByteSlice text, uint32_t* off, uint32_t* len);
