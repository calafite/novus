/*
 * author: Walter Linhares
 * created: 2026-10-24
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "config/format.h"
#include "config/langconf.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slab.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"
#include "editor/gitsigns.h"
#include "editor/grammar_install.h"
#include "editor/jump.h"
#include "editor/keymap.h"
#include "editor/mouse.h"
#include "editor/picker.h"
#include "editor/registers.h"
#include "editor/theme.h"
#include "editor/tree.h"
#include "editor/words.h"
#include "grammar/grammar.h"
#include "grammar/parse.h"
#include "lsp/lsp.h"
#include "lsp/ui.h"
#include "regex/regex.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "syntax/syntax.h"
#include "term/layout.h"
#include "text/width.h"
#include "ui/githead.h"
#include "ui/ui_options.h"

#include <stdint.h>

constexpr uint32_t EDITOR_MESSAGE_CAP = 160;
constexpr uint32_t EDITOR_MSG_HISTORY_CAP = 64;
constexpr uint32_t EDITOR_PENDING_CAP = 16;
constexpr uint32_t EDITOR_COUNT_MAX = 100000;
constexpr uint64_t EDITOR_IDLE_COMMIT_NS = 1000000000ULL;

constexpr uint64_t JOB_BYTES_UNLIMITED = UINT64_MAX;

constexpr uint16_t WS_MIN_VIEW_COLS = 4;
constexpr uint16_t WS_MIN_VIEW_ROWS = 2;
constexpr uint32_t WS_RATIO_DEN = 65536;
constexpr uint16_t WS_RATIO_HALF = 32768;

typedef enum : uint8_t {
    MODE_NORMAL = 0,
    MODE_SELECT,
    MODE_INSERT,
    MODE_COMMAND,
    MODE_PICKER,
} EditorMode;

typedef enum : uint8_t {
    PENDING_NONE = 0,
    PENDING_GOTO,
    PENDING_MATCH,
    PENDING_SPACE,
    PENDING_WINDOW,
    PENDING_NEXT,
    PENDING_PREV,
    PENDING_FIND_NEXT,
    PENDING_TILL_NEXT,
    PENDING_FIND_PREV,
    PENDING_TILL_PREV,
    PENDING_REPLACE,
    PENDING_REGISTER,
    PENDING_TEXTOBJ_INSIDE,
    PENDING_TEXTOBJ_AROUND,
    PENDING_SURROUND_ADD,
    PENDING_SURROUND_DELETE,
    PENDING_SURROUND_REPLACE_FROM,
    PENDING_SURROUND_REPLACE_TO,
} PendingKind;

typedef struct {
    uint32_t raw;
} BufferId;

typedef struct {
    uint32_t raw;
} ViewId;

typedef struct {
    uint32_t raw;
} SplitId;

constexpr BufferId BUFFER_NULL = { .raw = 0 };
constexpr ViewId VIEW_NULL = { .raw = 0 };
constexpr SplitId SPLIT_NULL = { .raw = 0 };

static inline bool buffer_id_eq(BufferId a, BufferId b) {
    return a.raw == b.raw;
}

static inline bool view_id_eq(ViewId a, ViewId b) {
    return a.raw == b.raw;
}

static inline bool split_id_eq(SplitId a, SplitId b) {
    return a.raw == b.raw;
}

static inline bool buffer_id_is_null(BufferId id) {
    return id.raw == 0;
}

static inline bool view_id_is_null(ViewId id) {
    return id.raw == 0;
}

static inline bool split_id_is_null(SplitId id) {
    return id.raw == 0;
}

/*
 * real_path is the symlink-resolved absolute path used to recognize one file opened twice.
 * syntax is the lexer cache every view of the buffer shares; syntax_overridden stops a rename
 * from re-detecting the lexer after :set syntax picked one. gparse is the tree-sitter state of a
 * buffer whose language is a user grammar; such a buffer keeps its lexer cache at LEXER_PLAIN
 * and is highlighted from the tree instead. lsp is the buffer's language server state. indent is
 * what the buffer's language asks for (see LangIndent) and overrides the global tabstop and
 * expandtab for this buffer. pairs is its language's auto-pair list (see LangPairs) and words the
 * index of its words that completion draws on. git is the repository HEAD read for the statusline;
 * it is stale (git_fresh false) after the buffer gained focus, was saved or reloaded, and the
 * renderer reads it again then. the diff signs hold the changed regions found by the last git diff
 * of the file, drawn in the gutter. they are refreshed in the background whenever the head above
 * goes stale.
 */
typedef struct {
    Buffer* buf;
    HeapBuf real_path;
    SyntaxCache* syntax;
    GrammarParse* gparse;
    LspDoc lsp;
    LangIndent indent;
    LangPairs pairs;
    WordIndex words;
    GitHead git;
    bool git_fresh;
    GitSignSlot signs;
    bool syntax_overridden;
    bool group_open;
} BufferSlot;

/* rect includes the view's status row, which is the last row of the rectangle. */
typedef struct {
    BufferId buffer;
    SelectionSet* sel;
    GoalCols goals;
    LayoutCache* cache;
    LayoutConfig cfg;
    ScrollAnchor anchor;
    ViewRect rect;
    SplitId leaf;
} View;

typedef enum : uint8_t {
    SPLIT_LEAF = 0,
    SPLIT_VERTICAL,
    SPLIT_HORIZONTAL,
} SplitKind;

/*
 * SPLIT_VERTICAL places first and second side by side with a one-column border; SPLIT_HORIZONTAL
 * stacks them with no border row because the upper view's status row separates them. ratio is
 * the share of the first child in 1/WS_RATIO_DEN. everything after view is recomputed by
 * ws_relayout.
 */
typedef struct {
    SplitKind kind;
    bool has_focus;
    bool has_border;
    uint16_t ratio;
    uint16_t min_w;
    uint16_t min_h;
    uint16_t border_x;
    ViewRect rect;
    SplitId parent;
    SplitId first;
    SplitId second;
    ViewId view;
} SplitNode;

typedef enum : uint8_t {
    FOCUS_LEFT = 0,
    FOCUS_DOWN,
    FOCUS_UP,
    FOCUS_RIGHT,
} FocusDir;

typedef struct {
    LayoutConfig layout;
    UiOptions ui;
    uint32_t undo_limit;
    uint32_t filter_jobs;
    uint32_t completion_delay_ms;
    uint32_t completion_min_chars;
    bool expandtab;
    bool auto_pairs;
    bool auto_completion;
    bool width_mode_overridden;
} WsOptions;

typedef enum : uint8_t {
    PROMPT_COMMAND = 0,
    PROMPT_SEARCH_FWD,
    PROMPT_SEARCH_BWD,
    PROMPT_SELECT,
    PROMPT_SPLIT,
    PROMPT_KEEP,
    PROMPT_REMOVE,
    PROMPT_PIPE,
    PROMPT_INSERT_OUTPUT,
    PROMPT_APPEND_OUTPUT,
    PROMPT_RENAME,
    PROMPT_TREE_ADD,
    PROMPT_TREE_RENAME,
    PROMPT_TREE_DELETE,
} PromptKind;

static inline bool prompt_kind_is_filter(PromptKind kind) {
    switch (kind) {
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
        return true;
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
    case PROMPT_COMMAND:
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        return false;
    }
    return false;
}

/*
 * the kinds that hold plain text and keep no restore state: the filter kinds, rename and the
 * file tree prompts.
 */
static inline bool prompt_kind_is_text(PromptKind kind) {
    return kind == PROMPT_RENAME || kind == PROMPT_TREE_ADD || kind == PROMPT_TREE_RENAME
           || kind == PROMPT_TREE_DELETE || prompt_kind_is_filter(kind);
}

/*
 * the filter kinds take a shell command and keep no restore state. every other kind but
 * PROMPT_COMMAND is a pattern prompt and keeps the state a cancel must restore:
 * the selections and scroll anchor of the view the prompt was opened from, and the mode to
 * return to. edit_gen counts text mutations so the operation can re-run only when the pattern
 * changed. the command prompt's completion popup lists cands, cand_count entries, each a uint32_t
 * length followed by that many bytes, for the token of text that starts at cand_token; match_idx
 * marks the highlighted one while completing, filled says its text is already in the prompt, and
 * popup_hidden is an esc that hid the popup until the text changes.
 */
constexpr uint32_t PROMPT_HIST_CAP = 32;

typedef enum : uint8_t {
    PROMPT_HIST_COMMAND = 0,
    PROMPT_HIST_SEARCH,
    PROMPT_HIST_FILTER,
    PROMPT_HIST_COUNT,
} PromptHistKind;

typedef struct {
    HeapBuf entries[PROMPT_HIST_CAP];
    uint32_t head;
    uint32_t count;
} PromptHistory;

typedef struct {
    HeapBuf text;
    uint32_t cursor;
    HeapBuf draft;
    int32_t hist_cursor;
    HeapBuf seed;
    uint32_t match_idx;
    bool completing;
    PromptKind kind;
    EditorMode return_mode;
    uint32_t count;
    uint32_t edit_gen;
    HeapBuf cands;
    uint32_t cand_count;
    uint32_t cand_token;
    bool popup_hidden;
    bool filled;
    SelectionSet* orig_sel;
    ScrollAnchor orig_anchor;
} CommandPrompt;

typedef struct {
    HeapBuf pattern;
    RegexDir dir;
    bool has_pattern;
} LastSearch;

typedef enum : uint8_t {
    JOB_NONE = 0,
    JOB_SEARCH,
    JOB_STRUCTURAL,
} JobKind;

typedef enum : uint8_t {
    SEARCH_PREVIEW = 0,
    SEARCH_CONFIRM,
    SEARCH_REPEAT,
} SearchPurpose;

/*
 * resumable state of a search for `remaining` more matches. hits holds the matches found so far
 * as selections. origin is where pass one of the current match began; the second pass (wrap)
 * covers the whole buffer. skip_empty_at rejects an empty match at that position so a repeated
 * search always advances.
 */
typedef struct {
    Regex* re;
    RegexSearch* search;
    HeapBuf hits;
    uint64_t origin;
    uint64_t skip_empty_at;
    uint64_t pass_len;
    uint32_t remaining;
    RegexDir dir;
    SearchPurpose purpose;
    bool extend;
    bool pass2;
    bool wrapped;
} SearchJob;

typedef enum : uint8_t {
    STRUCT_SELECT = 0,
    STRUCT_SPLIT,
    STRUCT_KEEP,
    STRUCT_REMOVE,
    STRUCT_SUBSTITUTE,
} StructOp;

typedef enum : uint8_t {
    STRUCT_PREVIEW = 0,
    STRUCT_CONFIRM,
} StructPurpose;

/* one replacement of the bytes [start, end) by text[text_off, text_off + text_len). */
typedef struct {
    uint64_t start;
    uint64_t end;
    uint64_t text_off;
    uint64_t text_len;
} SubstEdit;

/*
 * resumable state of a regex operation over a snapshot of selections (src). sources are scanned
 * in order; hits collects the result, selections for the selection operations and SubstEdits
 * (with their expanded replacement text in text) for STRUCT_SUBSTITUTE, which is applied as one
 * edit group once every source is scanned. primary_hit is the number of hits produced before
 * the primary source, which becomes the primary index of the result. any change committed to
 * the buffer maps src and restarts the scan, so no collected position can go stale.
 */
typedef struct {
    Regex* re;
    RegexIter* iter;
    SelectionSet* src;
    HeapBuf hits;
    ByteBuffer* text;
    HeapBuf tmpl;
    HeapBuf slices;
    uint64_t cur;
    uint64_t piece_from;
    uint64_t done_bytes;
    uint64_t total_bytes;
    uint64_t primary_hit;
    uint64_t match_total;
    StructOp op;
    StructPurpose purpose;
    bool global;
} StructJob;

/*
 * at most one long-running operation exists. it names the buffer and view it belongs to, which
 * cancel it when closed, and every change set committed to the buffer remaps it.
 */
typedef struct {
    JobKind kind;
    BufferId buffer;
    ViewId view;
    SearchJob search;
    StructJob structural;
} Job;

typedef enum : uint8_t {
    FILTER_IDLE = 0,
    FILTER_RUNNING,
    FILTER_READY,
} FilterPhase;

typedef enum : uint8_t {
    FILTER_PIPE = 0,
    FILTER_INSERT_OUTPUT,
    FILTER_APPEND_OUTPUT,
    FILTER_FORMAT,
} FilterKind;

typedef enum : uint8_t {
    FILTER_TARGET_QUEUED = 0,
    FILTER_TARGET_RUNNING,
    FILTER_TARGET_DONE,
    FILTER_TARGET_DROPPED,
} FilterTargetState;

/*
 * one selection of a filter batch. [start, end) is its range in the buffer, remapped through
 * every change committed since the batch began. the bytes the child reads were copied out of
 * the buffer when the batch began: input_len bytes at input_off in the batch's input, of which
 * input_sent were written. out collects stdout; err keeps only the first bytes of stderr. A
 * dropped target may still own a child that has not been reaped yet.
 */
typedef struct {
    uint64_t start;
    uint64_t end;
    uint64_t input_off;
    uint64_t input_len;
    uint64_t input_sent;
    ChildProcess* proc;
    PageList* out;
    HeapBuf err;
    FilterTargetState state;
} FilterTarget;

/*
 * at most one filter batch exists. it names the buffer it edits and the view that issued it
 * (VIEW_NULL once that view is closed or shows another buffer) and, like jobs, is remapped by
 * every change committed to that buffer. targets start in selection order, at most
 * options.filter_jobs live children at a time; `next` is the first target not yet started and
 * `live` counts children not yet reaped. FILTER_READY means every child exited successfully and
 * only the application of the outputs is pending, which waits while an insert group is open on
 * the buffer. primary is the index of the target that came from the primary selection.
 *
 * FILTER_FORMAT is the formatter run: one target covering the whole buffer, applied as the
 * minimal replacement between the common prefix and suffix of the old and new text. any change
 * committed meanwhile marks it stale and the result is discarded.
 */
typedef struct {
    FilterPhase phase;
    FilterKind kind;
    BufferId buffer;
    ViewId view;
    HeapBuf targets;
    HeapBuf input;
    HeapBuf command;
    uint64_t next;
    uint64_t live;
    uint64_t finished;
    uint64_t dropped;
    uint64_t out_bytes;
    uint64_t primary;
    bool stale;
    bool format_ok;
} FilterBatch;

typedef struct {
    uint8_t text[EDITOR_MESSAGE_CAP];
    uint16_t len;
    bool is_error;
} MsgHistoryEntry;

/*
 * owns every buffer, view and split node in 32-bit slab pools; ids stay valid until the object
 * is closed, pointers returned by the lookup functions only until the next call that opens or
 * closes buffers, views or splits. there is always at least one buffer, one view and a root.
 * modal state (mode, pending prefix, count, register) is global because only the focused view
 * receives keys; every focus change clears the pending prefix and count. job_step_bytes caps
 * the bytes one job slice scans (JOB_BYTES_UNLIMITED for no cap) and job_immediate_ns is the
 * time budget of the first slice that runs inside the keypress starting a job (UINT64_MAX for
 * none); both exist so tests can make slice boundaries deterministic. the same holds for
 * syntax_step_lines, the cap on lines one re-lex step lexes anew, and syntax_render_ns, the time
 * the render of one view may spend catching its lexer cache up (UINT64_MAX for none).
 * insert_from_select says the insert session began in select mode, so its selections are ranges
 * the user chose and an opener typed over them surrounds them.
 */
typedef struct Workspace {
    SlabPool* buffers;
    SlabPool* views;
    SlabPool* splits;
    SplitId root;
    ViewId focus;
    Registers regs;
    Keymap keymap;
    Theme theme;
    GrammarRegistry* grammars;
    GrammarInstall ginst;
    GitSigns gsigns;
    Lsp lsp;
    LspUi lspui;
    CompState comp;
    LangConf langconf;
    FormatSave fmtsave;
    JumpList jumps;
    WsOptions options;
    HeapBuf undo_steps;
    ChangeSet* changes;
    HeapBuf output;
    HeapBuf scratch_buf;
    CommandPrompt prompt;
    PromptHistory prompt_hist[PROMPT_HIST_COUNT];
    LastSearch last_search;
    Job job;
    FilterBatch filter;
    PickerState picker;
    TreeState tree;
    MouseState mouse;
    EditorMode mode;
    PendingKind pending;
    RegId reg;
    uint32_t count;
    uint32_t surround_from;
    uint64_t last_edit_ns;
    uint64_t job_step_bytes;
    uint64_t job_immediate_ns;
    uint64_t syntax_step_lines;
    uint64_t syntax_render_ns;
    int32_t clock_minute;
    uint16_t rows;
    uint16_t cols;
    uint16_t reserved_rows;
    uint16_t top_rows;
    uint16_t tree_cols;
    uint16_t message_len;
    uint8_t pending_len;
    uint8_t reg_char;
    bool insert_from_select;
    bool quit_armed;
    bool save_armed;
    bool quit_requested;
    bool message_is_error;
    uint8_t pending_keys[EDITOR_PENDING_CAP];
    uint8_t message[EDITOR_MESSAGE_CAP];
    BufferId messages_buffer;
    uint32_t msg_history_head;
    uint32_t msg_history_count;
    MsgHistoryEntry msg_history[EDITOR_MSG_HISTORY_CAP];
} Workspace;

/* the options a fresh workspace starts with, and a configuration reload returns to. */
WsOptions ws_options_default(void);

[[nodiscard]] ExecStatus ws_open(
    Workspace* ws,
    Arena* scratch,
    ByteSlice path,
    uint16_t rows,
    uint16_t cols
);

/* on failure nothing is left to destroy; duplicate real paths share one buffer. */
[[nodiscard]] ExecStatus ws_open_all(
    Workspace* ws,
    Arena* scratch,
    const ByteSlice* paths,
    uint32_t count,
    uint16_t rows,
    uint16_t cols
);
void ws_destroy(Workspace* ws);

/* terminal size in cells. reserved_rows at the bottom are kept out of the split tree. */
void ws_resize(Workspace* ws, uint16_t rows, uint16_t cols);
void ws_set_reserved_rows(Workspace* ws, uint16_t reserved_rows);
void ws_set_width_mode(Workspace* ws, WidthMode mode);
void ws_override_width_mode(Workspace* ws, WidthMode mode);

void ws_relayout(Workspace* ws);

void ws_set_message(Workspace* ws, const char* text);
void ws_set_message_bytes(Workspace* ws, ByteSlice text);

/* like ws_set_message, drawn in the message_error face until the next message replaces it. */
void ws_set_error(Workspace* ws, const char* text);
void ws_set_error_bytes(Workspace* ws, ByteSlice text);
void ws_reset_command_state(Workspace* ws);
ByteSlice ws_output(const Workspace* ws);
void ws_clear_output(Workspace* ws);

BufferSlot* ws_buffer(Workspace* ws, BufferId id);
const BufferSlot* ws_buffer_const(const Workspace* ws, BufferId id);
View* ws_view(Workspace* ws, ViewId id);
const View* ws_view_const(const Workspace* ws, ViewId id);
SplitNode* ws_split_node(Workspace* ws, SplitId id);
const SplitNode* ws_split_node_const(const Workspace* ws, SplitId id);
View* ws_focused_view(Workspace* ws);
const View* ws_focused_view_const(const Workspace* ws);
BufferSlot* ws_focused_buffer(Workspace* ws);
const BufferSlot* ws_focused_buffer_const(const Workspace* ws);

/*
 * buffers. ws_buffer_next_id walks live buffers in open order: BUFFER_NULL yields the first
 * and the last one yields BUFFER_NULL. ws_buffer_cycle wraps around and returns from itself
 * when it is the only buffer.
 */
uint32_t ws_buffer_count(const Workspace* ws);
BufferId ws_buffer_next_id(const Workspace* ws, BufferId after);
BufferId ws_buffer_cycle(const Workspace* ws, BufferId from, bool forward);
BufferId ws_buffer_find_path(const Workspace* ws, ByteSlice real_path);
bool ws_buffer_dirty(const Workspace* ws, BufferId id);
bool ws_focused_dirty(const Workspace* ws);
uint32_t ws_dirty_count(const Workspace* ws);

[[nodiscard]] ExecStatus ws_open_file(Workspace* ws, Arena* scratch, ByteSlice path, BufferId* out);
[[nodiscard]] ExecStatus ws_new_scratch(Workspace* ws, BufferId* out);

/*
 * shows a buffer that was just opened from a file in a view. the buffer the view showed is
 * closed when it is an unnamed, unmodified, empty scratch buffer no other view shows, which is
 * how the buffer a session starts with gives way to the first file. no edit group open.
 */
[[nodiscard]] ExecStatus ws_show_opened_buffer(Workspace* ws, ViewId view, BufferId buffer);

/* points a buffer at the path its file moved to; the buffer's text and history stay. */
[[nodiscard]] ExecStatus ws_buffer_moved(
    Workspace* ws,
    BufferId id,
    Arena* scratch,
    ByteSlice new_path
);

/*
 * closes a buffer. A dirty buffer yields STATUS_ERR_BUSY unless force is set. views showing it
 * switch to the next buffer, or to a fresh scratch buffer when it was the only one. no edit
 * group may be open.
 */
[[nodiscard]] ExecStatus ws_close_buffer(Workspace* ws, BufferId id, bool force);

/*
 * saves through buffer_save: an external modification yields STATUS_ERR_CONFLICT unless force.
 * A non-empty override_path renames the buffer on success.
 */
[[nodiscard]] ExecStatus ws_save_buffer(
    Workspace* ws,
    BufferId id,
    Arena* scratch,
    ByteSlice override_path,
    bool force
);
[[nodiscard]] ExecStatus ws_reload_buffer(Workspace* ws, BufferId id, Arena* scratch, bool force);

/*
 * views. ws_view_next_id walks live views in creation order like ws_buffer_next_id;
 * ws_view_cycle walks them in split-tree order (left to right, top to bottom) and wraps.
 */
uint32_t ws_view_count(const Workspace* ws);
ViewId ws_view_next_id(const Workspace* ws, ViewId after);
ViewId ws_view_cycle(const Workspace* ws, ViewId from, bool forward);
bool ws_view_visible(const View* view);
ViewRect ws_view_text_rect(const View* view);

/* shows another buffer in the view with a fresh selection at its start. no edit group open. */
[[nodiscard]] ExecStatus ws_set_view_buffer(Workspace* ws, ViewId view, BufferId buffer);

[[nodiscard]] ExecStatus ws_split(
    Workspace* ws,
    ViewId view,
    SplitKind kind,
    BufferId buffer,
    ViewId* out_view
);

/* the last view cannot be closed (STATUS_ERR_BUSY); the caller takes the quit path instead. */
[[nodiscard]] ExecStatus ws_close_view(Workspace* ws, ViewId view);
[[nodiscard]] ExecStatus ws_only(Workspace* ws, ViewId keep);

void ws_focus_view(Workspace* ws, ViewId view);
bool ws_focus_direction(Workspace* ws, FocusDir dir);
void ws_focus_cycle(Workspace* ws, bool forward);

bool ws_try_quit(Workspace* ws, bool confirmed);

/*
 * re-runs filetype detection on every buffer that was not given :set syntax, after the set of
 * user languages changed. A user language with a loaded grammar wins over the built-in lexers.
 */
[[nodiscard]] ExecStatus ws_redetect_syntax(Workspace* ws);

/* sets the buffer's highlighting to a user language, or to a built-in lexer when lang is null. */
[[nodiscard]] ExecStatus ws_set_buffer_language(
    Workspace* ws,
    BufferSlot* slot,
    GrammarId lang,
    LexerKind kind
);

/*
 * the name the buffer's language goes by in the configuration: a user grammar's name, else the
 * name of the built-in lexer, else a declared language whose rules match the file. false for
 * plain text.
 */
bool ws_buffer_language(const Workspace* ws, const BufferSlot* slot, ByteSlice* out_name);

/*
 * re-reads the indentation of every buffer from the language configuration and applies it to
 * the views showing them. called after the configuration changed.
 */
void ws_refresh_language_options(Workspace* ws);

/* the layout, expandtab and tab width in effect for a buffer: its language's indent first. */
LayoutConfig ws_buffer_layout(const Workspace* ws, const BufferSlot* slot);
bool ws_buffer_expandtab(const Workspace* ws, const BufferSlot* slot);
uint32_t ws_buffer_indent_width(const Workspace* ws, const BufferSlot* slot, uint32_t tabstop);

[[nodiscard]] ExecStatus ws_remap_views(
    Workspace* ws,
    BufferId buffer,
    ViewId skip,
    const ChangeSet* changes
);
[[nodiscard]] ExecStatus ws_remap_views_steps(
    Workspace* ws,
    BufferId buffer,
    ViewId skip,
    const UndoStep* steps,
    uint64_t count
);
