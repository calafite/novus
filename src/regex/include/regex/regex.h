/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr u32 REGEX_MAX_GROUPS = 10;
constexpr u32 REGEX_MAX_NEST = 64;
constexpr u32 REGEX_MAX_INSTS = 65536;
constexpr u32 REGEX_MAX_REPEAT = 1000;
constexpr u32 REGEX_PREFIX_MAX = 16;
constexpr u64 REGEX_MAX_PATTERN = 65536;
constexpr u32 REGEX_SLOT_COUNT = 2 * REGEX_MAX_GROUPS;
constexpr u64 REGEX_NO_POS = UINT64_MAX;

typedef enum : u8 {
    REGEX_ERR_NONE = 0,
    REGEX_ERR_TOO_LONG,
    REGEX_ERR_NESTING,
    REGEX_ERR_UNCLOSED_GROUP,
    REGEX_ERR_UNMATCHED_PAREN,
    REGEX_ERR_UNCLOSED_CLASS,
    REGEX_ERR_BAD_RANGE,
    REGEX_ERR_NOTHING_TO_REPEAT,
    REGEX_ERR_BAD_REPEAT,
    REGEX_ERR_REPEAT_TOO_LARGE,
    REGEX_ERR_BAD_ESCAPE,
    REGEX_ERR_TRAILING_BACKSLASH,
    REGEX_ERR_TOO_MANY_GROUPS,
    REGEX_ERR_BAD_GROUP_SYNTAX,
    REGEX_ERR_RAW_IN_CLASS,
    REGEX_ERR_TOO_LARGE,
} RegexErrorKind;

typedef struct {
    RegexErrorKind kind;
    u64 offset;
} RegexError;

typedef struct Regex Regex;
typedef struct RegexSearch RegexSearch;
typedef struct RegexIter RegexIter;

typedef struct {
    u64 start;
    u64 end;
    bool set;
} RegexSpan;

typedef struct {
    RegexSpan group[REGEX_MAX_GROUPS];
} RegexMatch;

typedef struct {
    u64 max_bytes;
    u64 deadline_ns;
} RegexBudget;

constexpr RegexBudget REGEX_BUDGET_UNLIMITED = { .max_bytes = UINT64_MAX, .deadline_ns = 0 };

typedef enum : u8 {
    REGEX_STEP_MORE = 0,
    REGEX_STEP_FOUND,
    REGEX_STEP_NOT_FOUND,
} RegexStep;

typedef enum : u8 {
    REGEX_DIR_FORWARD = 0,
    REGEX_DIR_BACKWARD,
} RegexDir;

typedef enum : u8 {
    REGEX_PHASE_MAIN = 0,
    REGEX_PHASE_RECAPTURE,
    REGEX_PHASE_DONE,
} RegexPhase;

/**
 * return a static description for a regular expression compilation error kind.
 *
 * @param kind error classification returned during compilation
 * @return human-readable message slice
 */
[[nodiscard]] ByteSlice regex_error_message(RegexErrorKind kind);

/**
 * compile a UTF-8 regular expression pattern using the supplied allocator.
 *
 * invalid UTF-8 bytes match themselves literally. on STATUS_ERR_INVALID, out_error receives
 * the error kind and failing byte offset in pattern.
 *
 * @param allocator valid allocator owning the compiled handle and internal tables
 * @param pattern pattern bytes to compile
 * @param out_regex non-null output receiving the compiled handle, set to null on error
 * @param out_error non-null output receiving error details on invalid patterns
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus regex_compile(
    Allocator allocator,
    ByteSlice pattern,
    Regex** out_regex,
    RegexError* out_error
);

/**
 * release a compiled regular expression and all owned tables.
 *
 * safely ignores a null regex pointer.
 *
 * @param regex compiled handle to destroy, or null for a no-op
 */
void regex_destroy(Regex* regex);

/**
 * return the total capture group count including group zero.
 *
 * @param regex compiled handle, or null
 * @return number of capture groups, or zero when regex is null
 */
[[nodiscard]] u32 regex_group_count(const Regex* regex);

/**
 * return the literal leading byte prefix extracted from a compiled pattern.
 *
 * @param regex compiled handle, or null
 * @return slice over the literal prefix bytes, or empty when absent or null
 */
[[nodiscard]] ByteSlice regex_prefix(const Regex* regex);

/**
 * allocate a resumable search cursor over a compiled regular expression.
 *
 * forward searches find the leftmost-first match starting within [from_offset, bound_offset]
 * and ending at or before bound_offset. backward searches find the match within
 * [bound_offset, from_offset] with the greatest end, then recapture captures forward.
 *
 * @param allocator valid allocator owning the search handle and working buffers
 * @param regex non-null compiled regular expression that must outlive the search
 * @param direction forward or backward scan direction
 * @param from_offset starting byte offset
 * @param bound_offset inclusive search boundary offset
 * @param anchored true to restrict the match start to from_offset
 * @param out_search non-null output receiving the created search handle, set to null on error
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus regex_search_create(
    Allocator allocator,
    const Regex* regex,
    RegexDir direction,
    u64 from_offset,
    u64 bound_offset,
    bool anchored,
    RegexSearch** out_search
);

/**
 * reset a resumable search cursor for a fresh unanchored scan range.
 *
 * @param search non-null search handle to reset
 * @param direction forward or backward scan direction
 * @param from_offset starting byte offset
 * @param bound_offset inclusive search boundary offset
 */
void regex_search_reset(RegexSearch* search, RegexDir direction, u64 from_offset, u64 bound_offset);

/**
 * release a resumable search cursor and its working storage.
 *
 * safely ignores a null search pointer.
 *
 * @param search handle to destroy, or null for a no-op
 */
void regex_search_destroy(RegexSearch* search);

/**
 * advance a resumable search cursor within the provided text source and budget.
 *
 * @param search non-null search handle
 * @param source valid text source supplying bytes for this step
 * @param budget byte and monotonic deadline limits for this slice
 * @return step outcome indicating more work needed, match found, or no match
 */
[[nodiscard]] RegexStep regex_search_step(
    RegexSearch* search,
    TextSource source,
    RegexBudget budget
);

/**
 * return the match spans captured by the most recent successful search step.
 *
 * caller must invoke only after regex_search_step reports REGEX_STEP_FOUND.
 *
 * @param search non-null finished search handle with a match
 * @return captured group spans
 */
[[nodiscard]] RegexMatch regex_search_match(const RegexSearch* search);

/**
 * return the current scan byte offset of a resumable search cursor.
 *
 * @param search search handle, or null
 * @return current byte offset, or zero when search is null
 */
[[nodiscard]] u64 regex_search_pos(const RegexSearch* search);

/**
 * run a blocking forward search over [from_offset, end_offset].
 *
 * @param allocator valid allocator for temporary search storage
 * @param regex non-null compiled regular expression
 * @param source valid text source to scan
 * @param from_offset inclusive starting byte offset
 * @param end_offset inclusive ending byte offset
 * @param out_match non-null output receiving the captured match spans
 * @return STATUS_OK when found, STATUS_ERR_NOT_FOUND when absent, or an allocation error
 */
[[nodiscard]] ExecStatus regex_find_next(
    Allocator allocator,
    const Regex* regex,
    TextSource source,
    u64 from_offset,
    u64 end_offset,
    RegexMatch* out_match
);

/**
 * run a blocking backward search over [low_offset, from_offset].
 *
 * @param allocator valid allocator for temporary search storage
 * @param regex non-null compiled regular expression
 * @param source valid text source to scan
 * @param from_offset starting byte offset at the high end
 * @param low_offset inclusive lower boundary byte offset
 * @param out_match non-null output receiving the captured match spans
 * @return STATUS_OK when found, STATUS_ERR_NOT_FOUND when absent, or an allocation error
 */
[[nodiscard]] ExecStatus regex_find_prev(
    Allocator allocator,
    const Regex* regex,
    TextSource source,
    u64 from_offset,
    u64 low_offset,
    RegexMatch* out_match
);

/**
 * create a resumable iterator yielding all non-overlapping matches in [from_offset, end_offset].
 *
 * empty matches directly following the previous match end are skipped and advance by one
 * codepoint or raw byte so zero-width patterns always terminate.
 *
 * @param allocator valid allocator owning the iterator and inner search cursor
 * @param regex non-null compiled regular expression that must outlive the iterator
 * @param from_offset inclusive starting byte offset
 * @param end_offset inclusive ending byte offset
 * @param out_iter non-null output receiving the created iterator, set to null on error
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus regex_iter_create(
    Allocator allocator,
    const Regex* regex,
    u64 from_offset,
    u64 end_offset,
    RegexIter** out_iter
);

/**
 * release a match iterator and its owned search cursor.
 *
 * safely ignores a null iterator pointer.
 *
 * @param iter iterator handle to destroy, or null for a no-op
 */
void regex_iter_destroy(RegexIter* iter);

/**
 * advance a match iterator within the supplied text source and budget.
 *
 * @param iter non-null iterator handle
 * @param source valid text source to scan
 * @param budget byte and monotonic deadline limits for this slice
 * @param out_match non-null output receiving the next match when found
 * @return step outcome indicating more work needed, match found, or iteration complete
 */
[[nodiscard]] RegexStep regex_iter_next(
    RegexIter* iter,
    TextSource source,
    RegexBudget budget,
    RegexMatch* out_match
);

/**
 * return the current scan byte offset of the iterator's underlying search cursor.
 *
 * @param iter iterator handle, or null
 * @return current byte offset, or zero when iter is null
 */
[[nodiscard]] u64 regex_iter_pos(const RegexIter* iter);

/**
 * expand template_slice into output, replacing group references with matched text.
 *
 * replaces $0 through $9 with the corresponding captured slice (unset groups expand to empty)
 * and $$ with a literal $. any other $ is copied verbatim.
 *
 * @param output non-null destination byte buffer receiving expanded bytes
 * @param template_slice template bytes to expand
 * @param match non-null match providing capture spans
 * @param source valid text source supplying matched bytes
 * @return execution status; STATUS_OK on success or an allocation or overflow error
 */
[[nodiscard]] ExecStatus regex_expand(
    ByteBuffer* output,
    ByteSlice template_slice,
    const RegexMatch* match,
    TextSource source
);
