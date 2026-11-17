#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/types.h"
#include "syntax/lex.h"
#include "syntax/state_table.h"

#include <stdint.h>

constexpr uint64_t SYNTAX_CHECKPOINT_LINES = 64;
constexpr uint64_t SYNTAX_LOOKBACK_LINES = 512;
constexpr uint64_t SYNTAX_SHEBANG_MAX = 128;
constexpr uint64_t SYNTAX_CLEAN = UINT64_MAX;
constexpr uint64_t SYNTAX_LINES_UNLIMITED = UINT64_MAX;
constexpr uint32_t SYNTAX_CP_VERIFY = 1U << 0;

/*
 * The state at the start of the line beginning at byte. Checkpoints are sorted by byte and
 * always sit on line starts; byte 0 is implicit (state LINE_STATE_DEFAULT).
 */
typedef struct {
    uint64_t byte;
    LineState state;
    uint32_t flags;
} SyntaxCheckpoint;

static_assert(sizeof(SyntaxCheckpoint) == 16);

typedef struct {
    uint64_t start;
    uint64_t end;
    TokenKind kind;
} SyntaxSpan;

/*
 * max_lines caps the lines lexed anew in one advance (SYNTAX_LINES_UNLIMITED for no cap);
 * deadline_ns is a fs_monotonic_ns value after which the advance stops, 0 for none. At least
 * one new line is lexed per call, so repeated calls always make progress.
 */
typedef struct {
    uint64_t max_lines;
    uint64_t deadline_ns;
} SyntaxBudget;

/*
 * Per-buffer lexer cache, shared by every view of the buffer. Checkpoints with byte <= dirty
 * hold exact states; the rest are stale references kept only for convergence: each is the
 * state its line had before the edits since, and the text from it onward is unchanged, so
 * when a re-lex arrives at one with an equal state, every later checkpoint is exact again and
 * dirty becomes SYNTAX_CLEAN. dirty is always a line start (or SYNTAX_CLEAN). Lexing is lazy:
 * only lines starting before want are brought up to date. The scratch buffers live here so
 * lexing allocates nothing per line.
 */
typedef struct {
    LexerKind kind;
    StateTable states;
    HeapBuf checkpoints;
    HeapBuf collected;
    HeapBuf line_buf;
    HeapBuf span_buf;
    HeapBuf window;
    uint64_t dirty;
    uint64_t want;
    uint64_t lines_lexed;
} SyntaxCache;

void syntax_cache_init(SyntaxCache* cache, LexerKind kind);
void syntax_cache_destroy(SyntaxCache* cache);

/* Drops every state and checkpoint; the next lex starts from the top of the buffer. */
void syntax_cache_reset(SyntaxCache* cache);
void syntax_cache_set_kind(SyntaxCache* cache, LexerKind kind);

/* lexer_detect with the first line of buf (at most SYNTAX_SHEBANG_MAX bytes) as the shebang. */
LexerKind syntax_detect(const Buffer* buf, ByteSlice path);

/*
 * A change set, or a chain of undo steps, has been applied to the buffer that buf now shows.
 * Checkpoints inside the changed text are dropped, later ones shift and the dirty mark drops
 * to the first changed line.
 */
[[nodiscard]] ExecStatus syntax_on_changes(
    SyntaxCache* cache,
    const Buffer* buf,
    const ChangeSet* changes
);
[[nodiscard]] ExecStatus syntax_on_undo_steps(
    SyntaxCache* cache,
    const Buffer* buf,
    const UndoStep* steps,
    uint64_t count
);

/* Asks for every line starting before bound to be exact; never lowers the request. */
void syntax_want(SyntaxCache* cache, uint64_t bound);
void syntax_want_all(SyntaxCache* cache);
bool syntax_has_work(const SyntaxCache* cache);
bool syntax_is_clean(const SyntaxCache* cache);

/* One budgeted step of the re-lex: from the nearest exact checkpoint toward want. */
[[nodiscard]] ExecStatus syntax_advance(
    SyntaxCache* cache,
    const Buffer* buf,
    SyntaxBudget budget
);

/*
 * Styled spans of the lines starting in [top, bound), top being a line start. Lexing starts
 * at the nearest checkpoint at or before top, exact or stale, so a viewport renders even while
 * the re-lex is behind; when that checkpoint is more than SYNTAX_LOOKBACK_LINES away nothing
 * is styled. The spans stay valid until the next call that takes the cache.
 */
[[nodiscard]] ExecStatus syntax_collect(
    SyntaxCache* cache,
    const Buffer* buf,
    uint64_t top,
    uint64_t bound,
    const SyntaxSpan** out_spans,
    uint64_t* out_count
);
