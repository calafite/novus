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
[[nodiscard]] ExecStatus picker_handle_key(
    Workspace* ws,
    Arena* frame,
    const InputEvent* ev
);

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
