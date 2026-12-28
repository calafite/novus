/*
 * author: Walter Linhares
 * created: 2026-11-06
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"

#include <stdint.h>

typedef struct Workspace Workspace;

typedef enum : uint8_t {
    PICKER_FILES = 0,
    PICKER_BUFFERS,
    PICKER_DIAGNOSTICS,
    PICKER_LOCATIONS,
    PICKER_ACTIONS,
    PICKER_KEYHELP,
    PICKER_GRAMMARS,
} PickerKind;

typedef struct {
    uint32_t label_off;
    uint32_t label_len;
    uint32_t path_off;
    uint32_t path_len;
    uint32_t buffer_id;
    uint64_t pos;
} PickerItem;

typedef struct {
    uint32_t item_idx;
    int32_t score;
} PickerMatch;

typedef struct {
    PickerKind kind;
    HeapBuf query;
    uint32_t cursor;
    HeapBuf strings;
    HeapBuf items;
    HeapBuf matches;
    uint32_t selected;
    uint32_t scroll_top;
} PickerState;

void picker_init(PickerState* p);
void picker_destroy(PickerState* p);
void picker_close(Workspace* ws);

[[nodiscard]] ExecStatus picker_open_files(Workspace* ws, Arena* scratch, ByteSlice root_dir);
[[nodiscard]] ExecStatus picker_open_buffers(Workspace* ws);

/* The focused buffer's diagnostics; accepting one moves the cursor there. */
[[nodiscard]] ExecStatus picker_open_diagnostics(Workspace* ws);
[[nodiscard]] ExecStatus picker_open_grammars(Workspace* ws, Arena* scratch);

/*
 * Opens a picker over a list built by the caller, which hands over both buffers: the label and
 * path bytes of every item, and the PickerItems that index them. A LOCATIONS item names a file
 * by path and a byte offset in it; an ACTIONS item carries its index in pos.
 */
[[nodiscard]] ExecStatus picker_open_list(
    Workspace* ws,
    PickerKind kind,
    HeapBuf* strings,
    HeapBuf* items
);

/* Appends one item; label and path are copied into strings. */
[[nodiscard]] ExecStatus picker_list_push(
    HeapBuf* strings,
    HeapBuf* items,
    ByteSlice label,
    ByteSlice path,
    uint32_t buffer_id,
    uint64_t pos
);

/* The picker's fuzzy score of query against label; false when query does not match. */
bool picker_fuzzy_score(ByteSlice label, ByteSlice query, int32_t* out_score);
[[nodiscard]] ExecStatus picker_handle_key(Workspace* ws, Arena* frame, const InputEvent* ev);

/*
 * A click on the match at index: selects it, and accepts it like Enter when accept is set. An
 * index past the last match is ignored.
 */
[[nodiscard]] ExecStatus picker_click(Workspace* ws, Arena* frame, uint32_t index, bool accept);

/* The wheel: moves the selection by one match. */
void picker_wheel(Workspace* ws, bool down);

uint32_t picker_item_count(const PickerState* p);
uint32_t picker_match_count(const PickerState* p);
const PickerItem* picker_item_at(const PickerState* p, uint32_t index);
const PickerMatch* picker_match_at(const PickerState* p, uint32_t index);
ByteSlice picker_item_label(const PickerState* p, const PickerItem* item);
ByteSlice picker_item_path(const PickerState* p, const PickerItem* item);
uint32_t picker_visible_list_rows(uint16_t term_rows, uint16_t term_cols);

uint32_t picker_match_positions(
    ByteSlice label,
    ByteSlice query,
    uint32_t* out_positions,
    uint32_t cap
);
