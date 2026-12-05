#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/keymap.h"
#include "editor/picker.h"

#include <stdint.h>

typedef struct Workspace Workspace;

typedef enum : uint8_t {
    KEYHELP_RUN_ACTION = 0,
    KEYHELP_RUN_COMMAND,
    KEYHELP_PREFILL_COMMAND,
    KEYHELP_INFO,
} KeyHelpKind;

typedef struct {
    KeyHelpKind kind;
    Action action;
    ByteSlice command;
} KeyHelpAction;

/*
 * Opens the `:?` screen: a PICKER_KEYHELP list generated from the live keymap (so `:map` remaps
 * show), the ex command table and the file tree keys. Every row reads
 * "<group>  <chord>  <name>  <description>" and the picker's fuzzy filter matches the whole row.
 * Groups: Normal, Select, Insert, Goto (g), Match (m), Space, Window (Ctrl-w), Ex, Tree.
 */
[[nodiscard]] ExecStatus keyhelp_open(Workspace* ws);

/* What accepting the row does: key rows run their action, `:` rows run or prefill the prompt. */
KeyHelpAction keyhelp_item_action(const PickerState* p, const PickerItem* item);

/*
 * Enter on a row. An action row runs the action as if its key had been pressed. A row bound to a
 * `:` command runs that command. An ex command row opens the prompt with the command typed, so
 * its arguments can follow. Tree key rows only close the screen.
 */
[[nodiscard]] ExecStatus keyhelp_run(Workspace* ws, Arena* frame, const KeyHelpAction* act);

/* Number of ex commands and tree keys in the static tables (for tests). */
uint32_t keyhelp_ex_count(void);
uint32_t keyhelp_tree_count(void);
