#pragma once

#include "buffer/piece_tree.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t REGEX_MAX_GROUPS = 10;
constexpr uint32_t REGEX_MAX_NEST = 64;
constexpr uint32_t REGEX_MAX_INSTS = 65536;
constexpr uint32_t REGEX_MAX_REPEAT = 1000;
constexpr uint32_t REGEX_PREFIX_MAX = 16;
constexpr uint64_t REGEX_MAX_PATTERN = 65536;
constexpr uint32_t REGEX_SLOT_COUNT = 2 * REGEX_MAX_GROUPS;
constexpr uint64_t REGEX_NO_POS = UINT64_MAX;

typedef enum : uint8_t {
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
    uint64_t offset;
} RegexError;

ByteSlice regex_error_message(RegexErrorKind kind);

typedef struct {
    HeapBuf fwd;
    HeapBuf rev;
    HeapBuf ranges;
    HeapBuf classes;
    uint32_t fwd_len;
    uint32_t rev_len;
    uint32_t group_count;
    uint8_t prefix[REGEX_PREFIX_MAX];
    uint8_t prefix_len;
} Regex;

typedef struct {
    uint64_t start;
    uint64_t end;
    bool set;
} RegexSpan;

typedef struct {
    RegexSpan group[REGEX_MAX_GROUPS];
} RegexMatch;

typedef struct {
    const PieceTree* tree;
    NodeId root;
} RegexText;

typedef struct {
    uint64_t max_bytes;
    uint64_t deadline_ns;
} RegexBudget;

constexpr RegexBudget REGEX_BUDGET_UNLIMITED = { .max_bytes = UINT64_MAX, .deadline_ns = 0 };

typedef enum : uint8_t {
    REGEX_STEP_MORE = 0,
    REGEX_STEP_FOUND,
    REGEX_STEP_NOT_FOUND,
} RegexStep;

typedef enum : uint8_t {
    REGEX_DIR_FORWARD = 0,
    REGEX_DIR_BACKWARD,
} RegexDir;

typedef enum : uint8_t {
    REGEX_PHASE_MAIN = 0,
    REGEX_PHASE_RECAPTURE,
    REGEX_PHASE_DONE,
} RegexPhase;

/*
 * Compiles `pattern` (UTF-8, invalid bytes match themselves literally). STATUS_ERR_INVALID
 * fills `err` with a byte offset into the pattern. `.` matches anything except LF, including
 * invalid bytes; explicit classes never match invalid bytes; `\xHH` with HH >= 0x80 matches
 * only an invalid byte token of that value. `^` and `$` match at LF boundaries and at the real
 * buffer edges, never at range edges.
 */
[[nodiscard]] ExecStatus regex_compile(Regex* re, ByteSlice pattern, RegexError* err);
void regex_destroy(Regex* re);

/*
 * Resumable search. The state is owned by the caller (view/buffer, never the frame arena) and
 * stores byte positions only, so the text handle is passed to every step and may change between
 * steps as long as the caller remaps `pos`-style fields itself.
 *
 * Forward: first (leftmost-first, Perl priority) match whose start lies in [from, bound] and
 * whose end is <= bound.
 * Backward: among matches that lie within [bound, from], the one with the greatest end; ties on
 * the end are resolved by the pattern's priority order read right to left. Captures are then
 * recovered by a forward re-match anchored at that start and required to end at the same end.
 *
 * Assertions (`^ $ \b \B`) see the real text beyond [from, bound].
 */
typedef struct {
    const Regex* re;
    HeapBuf pend;
    HeapBuf live;
    HeapBuf marks;
    HeapBuf stack;
    uint64_t best[REGEX_SLOT_COUNT];
    uint64_t scratch[REGEX_SLOT_COUNT];
    uint64_t pos;
    uint64_t bound;
    uint64_t must_end;
    uint64_t found_start;
    uint64_t found_end;
    uint32_t thread_cap;
    uint32_t slots;
    uint32_t stride;
    uint32_t pend_count;
    uint32_t gen;
    RegexDir dir;
    RegexPhase phase;
    bool matched;
    bool started;
    bool anchored;
    bool finished;
    RegexMatch result;
} RegexSearch;

[[nodiscard]] ExecStatus regex_search_init(
    RegexSearch* s,
    const Regex* re,
    RegexDir dir,
    uint64_t from,
    uint64_t bound
);
void regex_search_reset(RegexSearch* s, RegexDir dir, uint64_t from, uint64_t bound);
void regex_search_destroy(RegexSearch* s);
[[nodiscard]] RegexStep regex_search_step(RegexSearch* s, RegexText text, RegexBudget budget);
RegexMatch regex_search_match(const RegexSearch* s);

[[nodiscard]] ExecStatus regex_find_next(
    const Regex* re,
    RegexText text,
    uint64_t from,
    uint64_t end,
    RegexMatch* out
);
[[nodiscard]] ExecStatus regex_find_prev(
    const Regex* re,
    RegexText text,
    uint64_t from,
    uint64_t lo,
    RegexMatch* out
);

/*
 * All-matches iteration over [from, end]. An empty match directly after the previous match end
 * is skipped, and the search advances by one codepoint (or raw byte) after an empty match, so
 * `a*` terminates.
 */
typedef struct {
    RegexSearch search;
    uint64_t next_from;
    uint64_t end;
    uint64_t last_end;
    bool has_last;
    bool searching;
    bool done;
} RegexIter;

[[nodiscard]] ExecStatus regex_iter_init(
    RegexIter* it,
    const Regex* re,
    uint64_t from,
    uint64_t end
);
void regex_iter_destroy(RegexIter* it);
[[nodiscard]] RegexStep regex_iter_next(
    RegexIter* it,
    RegexText text,
    RegexBudget budget,
    RegexMatch* out
);

/*
 * Appends `tmpl` to `out`, replacing `$0`..`$9` with the matched bytes (unset groups expand to
 * nothing) and `$$` with a literal `$`. Any other `$` is literal.
 */
[[nodiscard]] ExecStatus regex_expand(
    HeapBuf* out,
    ByteSlice tmpl,
    const RegexMatch* match,
    RegexText text
);
