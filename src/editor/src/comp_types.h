/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-29
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 COMP_ROWS = 10;
constexpr u32 COMP_LSP_ITEMS_MAX = 2000;
constexpr u32 COMP_WORD_ITEMS_MAX = 4096;
constexpr u32 COMP_PATH_ITEMS_MAX = 2048;
constexpr u32 COMP_STRINGS_MAX = 4U * 1024U * 1024U;
constexpr u32 COMP_EXTRA_MAX = 32;
constexpr u32 COMP_DIR_CACHE_MAX = 1U << 20;

constexpr u8 COMP_FLAG_DIR = 1;
constexpr u8 COMP_FLAG_HIDDEN = 2;

/**
 * origin of a completion candidate; numeric order defines ranking priority
 * so a lower source wins ties between equal scores.
 */
typedef enum : u8 {
    COMP_SRC_SNIPPET = 0,
    COMP_SRC_LSP,
    COMP_SRC_PATH,
    COMP_SRC_WORD,
} CompSource;

/**
 * one completion candidate of any source. strings live in the owning state
 * string pool. back and fwd measure bytes before and after the cursor on the
 * request line replaced by text; extra_off and extra_count select additional
 * edits; seq breaks ties so lower values are closer or more recent.
 */
typedef struct {
    u32 label_off;
    u32 label_len;
    u32 detail_off;
    u32 detail_len;
    u32 filter_off;
    u32 filter_len;
    u32 text_off;
    u32 text_len;
    u32 back;
    u32 fwd;
    u32 extra_off;
    u32 extra_count;
    u32 seq;
    u32 ref;
    u8 kind;
    u8 flags;
    CompSource source;
} CompItem;

/**
 * additional text edit supplied by an LSP completion item in server coords.
 */
typedef struct {
    u32 start_line;
    u32 start_char;
    u32 end_line;
    u32 end_char;
    u32 text_off;
    u32 text_len;
} CompExtra;

/**
 * ranked index into the candidate list paired with its match score.
 */
typedef struct {
    u32 item;
    i32 score;
} CompMatch;

/**
 * completion popup state, candidate pools, directory listing cache, and
 * pending auto-open scheduling metadata.
 */
typedef struct {
    Allocator allocator;
    ByteBuffer* strings;
    ByteBuffer* items;
    ByteBuffer* extras;
    ByteBuffer* matches;
    ByteBuffer* dirs;
    u64 line_start;
    u64 armed_ns;
    u64 lsp_items;
    u64 lsp_strings;
    u32 buffer;
    u32 req_col;
    u32 word_back;
    u32 selected;
    u32 scroll;
    u32 seq;
    u32 gather_plen;
    bool incomplete;
    bool open;
    bool manual;
    bool want_local;
    bool path_mode;
    bool armed;
} CompState;

/**
 * initializes an empty completion state and all owned buffers.
 *
 * @param comp completion state to initialize, must not be null.
 * @param allocator allocator used for completion buffers.
 */
void comp_state_init(CompState* comp, Allocator allocator);

/**
 * releases all heap buffers owned by a completion state.
 *
 * @param comp completion state to destroy, must not be null.
 */
void comp_state_destroy(CompState* comp);

/**
 * drops candidates and closes the popup while keeping the directory cache
 * and pending auto-open flag intact.
 *
 * @param comp completion state to reset, must not be null.
 */
void comp_state_reset(CompState* comp);

/**
 * returns the number of candidates stored in the completion state.
 *
 * @param comp completion state to inspect, must not be null.
 * @return stored candidate count.
 */
[[nodiscard]] u64 comp_item_count(const CompState* comp);

/**
 * returns a read-only pointer to the contiguous candidate array.
 *
 * @param comp completion state to inspect, must not be null.
 * @return pointer to stored completion items, or null when empty.
 */
[[nodiscard]] const CompItem* comp_items(const CompState* comp);

/**
 * returns the number of ranked match entries in the completion state.
 *
 * @param comp completion state to inspect, must not be null.
 * @return stored match count.
 */
[[nodiscard]] u64 comp_match_count(const CompState* comp);

/**
 * returns a read-only pointer to the contiguous ranked match array.
 *
 * @param comp completion state to inspect, must not be null.
 * @return pointer to stored match entries, or null when empty.
 */
[[nodiscard]] const CompMatch* comp_matches(const CompState* comp);

/**
 * returns a byte slice into the completion string pool.
 *
 * @param comp completion state owning the string pool, must not be null.
 * @param offset byte offset within the string pool.
 * @param length byte length of the requested slice.
 * @return borrowed byte slice from the string pool.
 */
[[nodiscard]] ByteSlice comp_string(const CompState* comp, u32 offset, u32 length);

/**
 * appends text to the completion string pool and writes its offset and length.
 *
 * @param comp completion state owning the string pool, must not be null.
 * @param text byte slice to copy into the pool.
 * @param offset destination for the appended byte offset, must not be null.
 * @param length destination for the appended byte length, must not be null.
 * @return success, overflow when the pool cap is exceeded, or out-of-memory.
 */
[[nodiscard]] ExecStatus comp_store(CompState* comp, ByteSlice text, u32* offset, u32* length);
