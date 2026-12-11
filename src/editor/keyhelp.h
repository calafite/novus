/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-10
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/keymap.h"
#include "editor/picker.h"

#include <stdint.h>

typedef struct Workspace Workspace;

/**
 * classifies what happens when the user accepts an entry in the key help
 * picker.
 */
typedef enum : uint8_t {
    KEYHELP_RUN_ACTION = 0,
    KEYHELP_RUN_COMMAND,
    KEYHELP_PREFILL_COMMAND,
    KEYHELP_INFO,
} KeyHelpKind;

/**
 * describes the action or command represented by a selected key help row.
 */
typedef struct {
    KeyHelpKind kind;
    Action action;
    ByteSlice command;
} KeyHelpAction;

/**
 * opens the interactive key and command help picker populated from the live
 * keymap, the ex command table, and the file tree key reference.
 *
 * @param workspace active workspace, must not be null.
 * @return success when the picker opens, or an allocation or picker error.
 */
[[nodiscard]] ExecStatus keyhelp_open(Workspace* workspace);

/**
 * extracts the execution behavior for a chosen key help picker item.
 *
 * @param picker active picker state holding string storage, must not be null.
 * @param item selected picker item, must not be null.
 * @return resolved help action descriptor for the item.
 */
[[nodiscard]] KeyHelpAction keyhelp_item_action(const PickerState* picker, const PickerItem* item);

/**
 * executes an accepted key help action by running a bound editor action or
 * command, prefilling the command prompt for an ex command, or doing nothing
 * for informational entries.
 *
 * @param workspace active workspace, must not be null.
 * @param frame per-frame scratch arena for temporary command copies, must not be null.
 * @param help_action resolved help action to perform, must not be null.
 * @return success on completion, or an allocation or dispatch error.
 */
[[nodiscard]] ExecStatus keyhelp_run(
    Workspace* workspace,
    Arena* frame,
    const KeyHelpAction* help_action
);

/**
 * returns the number of ex command entries in the static help table.
 *
 * @return count of documented ex commands.
 */
[[nodiscard]] uint32_t keyhelp_ex_count(void);

/**
 * returns the number of file tree key entries in the static help table.
 *
 * @return count of documented file tree bindings.
 */
[[nodiscard]] uint32_t keyhelp_tree_count(void);
