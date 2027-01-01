/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2027-01-01
 */
#pragma once

#include "config/format.h"
#include "config/langconf.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/proc.h"
#include "comp_types.h"
#include "gitsigns.h"
#include "grammar_install.h"
#include "snippet.h"
#include "keymap.h"
#include "mouse.h"
#include "picker.h"
#include "registers.h"
#include "tree.h"
#include "workspace.h"
#include "lsp/lsp.h"
#include "lsp/ui.h"
#include "regex/regex.h"
#include "session.h"
#include "ui/theme.h"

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
 * heap-allocated status message buffer and bounded ring history.
 */
typedef struct {
    u8 message[EDITOR_MESSAGE_CAP];
    u16 message_len;
    bool message_is_error;
    BufferId messages_buffer;
    u32 history_head;
    u32 history_count;
    MsgHistoryEntry history[EDITOR_MSG_HISTORY_CAP];
} MsgLog;

/**
 * editor mode, pending operator sequence, count, register, and quit confirmation state.
 */
typedef struct {
    EditorMode mode;
    PendingKind pending;
    u8 pending_len;
    u8 pending_keys[EDITOR_PENDING_CAP];
    RegId reg;
    u8 reg_char;
    u32 count;
    u32 surround_from;
    bool insert_from_select;
    bool quit_armed;
    bool save_armed;
    bool quit_requested;
} ModalState;

/**
 * cooperative scheduling budgets, last-edit timestamp, and cached status clock minute.
 */
typedef struct {
    u64 last_edit_ns;
    u64 job_step_bytes;
    u64 job_immediate_ns;
    u64 syntax_step_lines;
    u64 syntax_render_ns;
    i32 clock_minute;
} FrameTiming;

/**
 * terminal dimensions and chrome row/column reservations used during split relayout.
 */
typedef struct {
    u16 rows;
    u16 cols;
    u16 reserved_rows;
    u16 top_rows;
    u16 tree_cols;
} ViewportDims;

/**
 * subscription identifiers for built-in workspace lifecycle observers.
 */
typedef struct {
    u32 gsigns;
    u32 tree;
    u32 words;
    u32 complete;
} WsSubs;

struct ScriptBridge;
struct GrepJob;
struct GitHunkUi;

/**
 * internal workspace definition owning opaque session, message log, modal state, jobs, and UI.
 */
struct Workspace {
    Allocator allocator;
    WsBus* bus;
    CommandRegistry* commands;
    SnipRegistry* snippets;
    OverlayStack* overlays;
    struct ScriptBridge* script;
    struct GrepJob* grep;
    struct GitHunkUi* githunk;
    WsSubs subs;
    Session* session;
    MsgLog* msg_log;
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
    WsOptions options;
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
    ModalState modal;
    FrameTiming timing;
    ViewportDims view_dims;
    RenderCursor overlay_cursor;
};

/**
 * return a mutable buffer slot pointer from the workspace session.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return pointer to the buffer slot.
 */
static inline BufferSlot* ws_slot_mut(Workspace* workspace, BufferId id) {
    return session_buffer_mut(workspace->session, id);
}

/**
 * return a read-only buffer slot pointer from the workspace session.
 *
 * @param workspace non-null workspace handle.
 * @param id live buffer identifier.
 * @return read-only pointer to the buffer slot.
 */
static inline const BufferSlot* ws_slot_ref(const Workspace* workspace, BufferId id) {
    return session_buffer_ref(workspace->session, id);
}

/**
 * return a mutable split node pointer from the workspace session.
 *
 * @param workspace non-null workspace handle.
 * @param id live split node identifier.
 * @return pointer to the split node.
 */
static inline SplitNode* ws_node_mut(Workspace* workspace, SplitId id) {
    return session_split_mut(workspace->session, id);
}

/**
 * return a read-only split node pointer from the workspace session.
 *
 * @param workspace non-null workspace handle.
 * @param id live split node identifier.
 * @return read-only pointer to the split node.
 */
static inline const SplitNode* ws_node_ref(const Workspace* workspace, SplitId id) {
    return session_split_ref(workspace->session, id);
}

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

/**
 * detect and apply a file language and loaded grammar to one buffer slot.
 *
 * @param workspace active workspace with language registries.
 * @param slot target buffer slot.
 * @param path file path used by detection rules.
 * @return success status or a grammar attach error.
 */
[[nodiscard]] ExecStatus ws_detect_syntax(Workspace* workspace, BufferSlot* slot, ByteSlice path);

/**
 * create a new unnamed empty scratch buffer without reporting it on the workspace bus.
 *
 * @param workspace non-null workspace handle.
 * @param out_id non-null output receiving the new buffer identifier.
 * @return success status STATUS_OK, or an error status on failure.
 */
[[nodiscard]] ExecStatus ws_make_scratch(Workspace* workspace, BufferId* out_id);

/**
 * report an opened buffer on the workspace bus.
 *
 * @param workspace non-null workspace handle, whose state must be settled.
 * @param id live buffer identifier.
 * @param path resolved file path that outlives the event, or empty.
 * @return success status STATUS_OK, or STATUS_ERR_NOT_FOUND when a hook closed the buffer.
 */
[[nodiscard]] ExecStatus ws_emit_opened(Workspace* workspace, BufferId id, ByteSlice path);

/**
 * report whether a buffer survived an event, whose hooks may close it and reuse its identifier.
 *
 * @param workspace non-null workspace handle.
 * @param id buffer identifier to inspect.
 * @param identity slot identity recorded before the event.
 * @return true when id is live and still has that identity.
 */
[[nodiscard]] bool ws_buffer_is(const Workspace* workspace, BufferId id, u64 identity);

/**
 * bind a buffer to a view and reset selection and scroll anchor, without reporting a focus change.
 * the view keeps its storage, which always holds at least one cursor, so this needs no memory.
 *
 * @param workspace non-null workspace handle.
 * @param view target view identifier.
 * @param buffer live buffer identifier to bind.
 * @return success status STATUS_OK, or an error reading the text, which leaves the cursor at zero.
 */
[[nodiscard]] ExecStatus ws_rebind_view(Workspace* workspace, ViewId view, BufferId buffer);

/**
 * report the focused view and its buffer on the workspace bus.
 *
 * @param workspace non-null workspace handle, whose state must be settled.
 */
void ws_emit_focus(Workspace* workspace);

/**
 * detach buffer services and destroy a live slot owned by the workspace.
 *
 * @param workspace active workspace that owns the slot.
 * @param id live buffer identifier to destroy.
 */
void ws_slot_destroy(Workspace* workspace, BufferId id);

/**
 * close a live view or request exit when it is the last view.
 *
 * @param workspace active workspace.
 * @param view live view to close.
 * @param bang true to ignore unsaved changes when exiting.
 * @return success or an error if closing the view or workspace fails.
 */
[[nodiscard]] ExecStatus ws_quit_view(Workspace* workspace, ViewId view, bool bang);

/**
 * register the built-in observers on the initialized workspace event bus.
 *
 * @param workspace active workspace with an initialized bus.
 * @return success or an allocation error.
 */
[[nodiscard]] ExecStatus ws_attach_bus(Workspace* workspace);

/**
 * resolve a path, or copy the original path when resolution fails.
 *
 * @param allocator allocator for temporary and destination buffers.
 * @param scratch scratch arena for filesystem resolution.
 * @param path path to resolve.
 * @param out_path receives the path, allocating storage when needed.
 * @return success or an allocation error.
 */
[[nodiscard]] ExecStatus ws_resolve_path(
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    ByteBuffer** out_path
);

/**
 * read the first line, up to the shebang byte limit, into caller-owned storage.
 *
 * @param buffer buffer to inspect.
 * @param scratch storage of at least the shebang byte limit.
 * @return borrowed first-line bytes without the newline.
 */
ByteSlice ws_first_line(const Buffer* buffer, u8* scratch);
