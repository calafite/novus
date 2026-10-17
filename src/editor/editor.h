#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/keymap.h"
#include "editor/registers.h"
#include "editor/theme.h"
#include "selection/motion.h"
#include "selection/selection.h"
#include "term/input.h"
#include "term/layout.h"
#include "text/width.h"

#include <stdint.h>

constexpr uint32_t EDITOR_MESSAGE_CAP = 160;
constexpr uint32_t EDITOR_PENDING_CAP = 16;
constexpr uint32_t EDITOR_COUNT_MAX = 100000;
constexpr uint64_t EDITOR_IDLE_COMMIT_NS = 1000000000ULL;

typedef enum : uint8_t {
    MODE_NORMAL = 0,
    MODE_SELECT,
    MODE_INSERT,
} EditorMode;

typedef enum : uint8_t {
    PENDING_NONE = 0,
    PENDING_GOTO,
    PENDING_MATCH,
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
    Buffer buf;
    SelectionSet sel;
    GoalCols goals;
    Registers regs;
    Keymap keymap;
    Theme theme;
    LayoutCache cache;
    LayoutConfig cfg;
    ScrollAnchor anchor;
    HeapBuf undo_steps;
    ChangeSet changes;
    HeapBuf output;
    EditorMode mode;
    PendingKind pending;
    RegId reg;
    uint32_t count;
    uint32_t surround_from;
    uint64_t last_edit_ns;
    uint16_t rows;
    uint16_t cols;
    uint16_t message_len;
    uint8_t pending_len;
    uint8_t reg_char;
    bool expandtab;
    bool group_open;
    bool quit_armed;
    bool save_armed;
    bool quit_requested;
    uint8_t pending_keys[EDITOR_PENDING_CAP];
    uint8_t message[EDITOR_MESSAGE_CAP];
} Editor;

[[nodiscard]] ExecStatus editor_open(
    Editor* ed,
    Arena* scratch,
    ByteSlice path,
    uint16_t rows,
    uint16_t cols
);
void editor_destroy(Editor* ed);
void editor_resize(Editor* ed, uint16_t rows, uint16_t cols);
void editor_set_width_mode(Editor* ed, WidthMode mode);

/*
 * Pure state machine: no I/O. now_ns is any monotonic clock; it only measures insert idleness.
 * Terminal bytes the host must write (OSC 52 clipboard copies) accumulate in ed->output.
 */
[[nodiscard]] ExecStatus editor_handle_event(
    Editor* ed,
    const InputEvent* ev,
    uint64_t now_ns,
    Arena* frame
);

/* Commits the open insert group once the insert session has been idle for the threshold. */
[[nodiscard]] ExecStatus editor_tick(Editor* ed, uint64_t now_ns);

/* Milliseconds until editor_tick would commit, or -1 when no group is open. */
int32_t editor_idle_timeout_ms(const Editor* ed, uint64_t now_ns);

void editor_set_message(Editor* ed, const char* text);
bool editor_is_dirty(const Editor* ed);
ByteSlice editor_output(const Editor* ed);
void editor_clear_output(Editor* ed);
MotionCtx editor_motion_ctx(const Editor* ed);
uint16_t editor_view_rows(const Editor* ed);
ViewRect editor_view_rect(const Editor* ed);
LayoutEnv editor_layout_env(Editor* ed);
