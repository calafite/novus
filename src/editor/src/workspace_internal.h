/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/observer.h"
#include "config/format.h"
#include "config/langconf.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slab.h"
#include "editor/comp_types.h"
#include "editor/gitsigns.h"
#include "editor/grammar_install.h"
#include "editor/jump.h"
#include "editor/keymap.h"
#include "editor/mouse.h"
#include "editor/picker.h"
#include "editor/registers.h"
#include "editor/tree.h"
#include "editor/words.h"
#include "editor/workspace.h"
#include "grammar/parse.h"
#include "lsp/lsp.h"
#include "lsp/ui.h"
#include "regex/regex.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "syntax/syntax.h"
#include "ui/githead.h"
#include "ui/theme.h"

/**
 * per-buffer state owned by the workspace slab pool.
 *
 * observers are attached when buf is created or reloaded and must be detached
 * before destroying buf, syntax, or gparse.
 */
struct BufferSlot {
    Buffer* buf;
    ByteBuffer* real_path;
    SyntaxCache* syntax;
    GrammarParse* gparse;
    BufferObserver syntax_obs;
    BufferObserver grammar_obs;
    bool syntax_attached;
    bool grammar_attached;
    LspDoc* lsp;
    LangIndent indent;
    LangPairs pairs;
    WordIndex words;
    GitHead git;
    bool git_fresh;
    GitSignSlot signs;
    bool syntax_overridden;
    bool group_open;
};

/**
 * per-view selection, scroll, and layout state; rect includes the status row.
 */
struct View {
    BufferId buffer;
    SelectionSet* sel;
    GoalCols goals;
    LayoutCache* cache;
    LayoutConfig cfg;
    ScrollAnchor anchor;
    ViewRect rect;
    SplitId leaf;
};

/**
 * binary split-tree node storing either a leaf view or two child subtrees.
 *
 * SPLIT_VERTICAL separates children with a one-column border; SPLIT_HORIZONTAL
 * stacks them without an extra divider row because the upper status row divides them.
 */
struct SplitNode {
    SplitKind kind;
    bool has_focus;
    bool has_border;
    u16 ratio;
    u16 min_w;
    u16 min_h;
    u16 border_x;
    ViewRect rect;
    SplitId parent;
    SplitId first;
    SplitId second;
    ViewId view;
};

typedef struct {
    ByteBuffer* entries[PROMPT_HIST_CAP];
    u32 head;
    u32 count;
} PromptHistory;

struct CommandPrompt {
    ByteBuffer* text;
    u32 cursor;
    ByteBuffer* draft;
    i32 hist_cursor;
    ByteBuffer* seed;
    u32 match_idx;
    bool completing;
    PromptKind kind;
    EditorMode return_mode;
    u32 count;
    u32 edit_gen;
    ByteBuffer* cands;
    u32 cand_count;
    u32 cand_token;
    bool popup_hidden;
    bool filled;
    SelectionSet* orig_sel;
    ScrollAnchor orig_anchor;
};

typedef struct {
    ByteBuffer* pattern;
    RegexDir dir;
    bool has_pattern;
} LastSearch;

struct SearchJob {
    Allocator allocator;
    Regex* re;
    RegexSearch* search;
    ByteBuffer* hits;
    u64 origin;
    u64 skip_empty_at;
    u64 pass_len;
    u32 remaining;
    RegexDir dir;
    SearchPurpose purpose;
    bool extend;
    bool pass2;
    bool wrapped;
};

typedef struct {
    u64 start;
    u64 end;
    u64 text_off;
    u64 text_len;
} SubstEdit;

struct StructJob {
    Allocator allocator;
    Regex* re;
    RegexIter* iter;
    SelectionSet* src;
    ByteBuffer* hits;
    ByteBuffer* text;
    ByteBuffer* tmpl;
    ByteBuffer* slices;
    u64 cur;
    u64 piece_from;
    u64 done_bytes;
    u64 total_bytes;
    u64 primary_hit;
    u64 match_total;
    StructOp op;
    StructPurpose purpose;
    bool global;
};

typedef struct {
    JobKind kind;
    BufferId buffer;
    ViewId view;
    SearchJob search;
    StructJob structural;
} Job;

struct FilterTarget {
    u64 start;
    u64 end;
    u64 input_off;
    u64 input_len;
    u64 input_sent;
    ChildProcess* proc;
    PageList* out;
    ByteBuffer* err;
    FilterTargetState state;
};

typedef struct {
    FilterPhase phase;
    FilterKind kind;
    BufferId buffer;
    ViewId view;
    ByteBuffer* targets;
    ByteBuffer* input;
    ByteBuffer* command;
    u64 next;
    u64 live;
    u64 finished;
    u64 dropped;
    u64 out_bytes;
    u64 primary;
    bool stale;
    bool format_ok;
} FilterBatch;

typedef struct {
    u8 text[EDITOR_MESSAGE_CAP];
    u16 len;
    bool is_error;
} MsgHistoryEntry;

/**
 * internal workspace definition owning slab pools, modal state, jobs, and UI state.
 */
struct Workspace {
    Allocator allocator;
    SlabPool* buffers;
    SlabPool* views;
    SlabPool* splits;
    SplitId root;
    ViewId focus;
    Registers regs;
    Keymap keymap;
    Theme* theme;
    GrammarRegistry* grammars;
    GrammarInstall ginst;
    GitSigns gsigns;
    Lsp* lsp;
    LspUi* lspui;
    CompState comp;
    LangConf* langconf;
    FormatState* fmtsave;
    JumpList jumps;
    WsOptions options;
    ByteBuffer* undo_steps;
    ChangeSet* changes;
    ByteBuffer* output;
    ByteBuffer* scratch_buf;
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
    u32 count;
    u32 surround_from;
    u64 last_edit_ns;
    u64 job_step_bytes;
    u64 job_immediate_ns;
    u64 syntax_step_lines;
    u64 syntax_render_ns;
    i32 clock_minute;
    u16 rows;
    u16 cols;
    u16 reserved_rows;
    u16 top_rows;
    u16 tree_cols;
    u16 message_len;
    u8 pending_len;
    u8 reg_char;
    bool insert_from_select;
    bool quit_armed;
    bool save_armed;
    bool quit_requested;
    bool message_is_error;
    u8 pending_keys[EDITOR_PENDING_CAP];
    u8 message[EDITOR_MESSAGE_CAP];
    BufferId messages_buffer;
    u32 msg_history_head;
    u32 msg_history_count;
    MsgHistoryEntry msg_history[EDITOR_MSG_HISTORY_CAP];
};

/**
 * find the next live slot index strictly greater than after.
 *
 * @param pool non-null slab pool to scan.
 * @param after starting slot index, or zero to find the first live slot.
 * @return next live slot index, or zero when none exists.
 */
static inline u32 ws_pool_next(const SlabPool* pool, u32 after) {
    u32 limit = slab_capacity(pool);
    for (u32 slot = after + 1U; slot < limit; slot += 1U) {
        if (slab_is_live(pool, slot)) {
            return slot;
        }
    }
    return 0;
}

/**
 * find the previous live slot index strictly smaller than before.
 *
 * @param pool non-null slab pool to scan.
 * @param before exclusive upper slot index bound.
 * @return previous live slot index, or zero when none exists.
 */
static inline u32 ws_pool_prev(const SlabPool* pool, u32 before) {
    for (u32 slot = before; slot > 1U; slot -= 1U) {
        if (slab_is_live(pool, slot - 1U)) {
            return slot - 1U;
        }
    }
    return 0;
}

/**
 * find the highest live slot index in a slab pool.
 *
 * @param pool non-null slab pool to scan.
 * @return highest live slot index, or zero when the pool is empty.
 */
static inline u32 ws_pool_last(const SlabPool* pool) {
    return ws_pool_prev(pool, slab_capacity(pool));
}

/**
 * return a mutable buffer slot pointer without public-boundary overhead.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return pointer to the buffer slot.
 */
static inline BufferSlot* ws_slot_mut(Workspace* workspace, BufferId id) {
    return slab_get(workspace->buffers, id.raw);
}

/**
 * return a read-only buffer slot pointer without public-boundary overhead.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return read-only pointer to the buffer slot.
 */
static inline const BufferSlot* ws_slot_ref(const Workspace* workspace, BufferId id) {
    return slab_get_const(workspace->buffers, id.raw);
}

/**
 * return a mutable split node pointer from the workspace split pool.
 *
 * @param workspace non-null workspace handle.
 * @param id live split node identifier.
 * @return pointer to the split node.
 */
static inline SplitNode* ws_node_mut(Workspace* workspace, SplitId id) {
    return slab_get(workspace->splits, id.raw);
}

/**
 * return a read-only split node pointer from the workspace split pool.
 *
 * @param workspace non-null workspace handle.
 * @param id live split node identifier.
 * @return read-only pointer to the split node.
 */
static inline const SplitNode* ws_node_ref(const Workspace* workspace, SplitId id) {
    return slab_get_const(workspace->splits, id.raw);
}

/**
 * release selection, goal column, and layout cache resources owned by a view.
 *
 * @param view non-null view to tear down.
 */
void ws_view_teardown(View* view);

/**
 * initialize a view displaying buffer with a fresh collapsed selection at byte zero.
 *
 * @param workspace non-null workspace handle.
 * @param view non-null view storage to initialize.
 * @param buffer live buffer identifier to display.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_view_fresh(Workspace* workspace, View* view, BufferId buffer);

/**
 * initialize a view by cloning buffer, config, anchor, and selections from source.
 *
 * @param view non-null destination view storage.
 * @param source non-null source view to clone.
 * @param allocator allocator used for view resources.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_view_copy(View* view, const View* source, Allocator allocator);

/**
 * cancel view-scoped work, tear down view resources, and return its slab slot.
 *
 * @param workspace non-null workspace handle.
 * @param view live view identifier to release.
 */
void ws_drop_view(Workspace* workspace, ViewId view);

/**
 * allocate the initial root leaf and focused view when opening a workspace.
 *
 * @param workspace non-null workspace handle.
 * @param buffer live initial buffer identifier.
 * @return success status STATUS_OK, or an allocation error.
 */
[[nodiscard]] ExecStatus ws_first_view(Workspace* workspace, BufferId buffer);

/**
 * recompute layout if the tabline row visibility changed after buffer pool mutations.
 *
 * @param workspace non-null workspace handle.
 */
void ws_sync_tabline(Workspace* workspace);
