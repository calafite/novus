/*
 * author: Walter Linhares
 * created: 2026-12-05
 * modified: 2026-12-28
 */
#include "keyhelp.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "ex.h"
#include "keymap.h"
#include "picker.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 CHORD_TEXT_MAX = 24;
static constexpr u32 ROW_TEXT_MAX = 256;
static constexpr u32 GROUP_COLUMN_WIDTH = 9;
static constexpr u32 NAME_COLUMN_WIDTH = 24;
static constexpr u32 DESC_COLUMN_WIDTH = 48;

typedef struct {
    const char* name;
    const char* aliases;
    const char* usage;
    const char* desc;
} ExHelp;

typedef struct {
    const char* chord;
    const char* desc;
} TreeHelp;

static const ExHelp EX_HELP[] = {
    { "?", "", "", "Show this key and command help" },
    { "append-output", "", " <cmd>",
      "Run a shell command and insert its output after the selection" },
    { "b", "buffer", " [target]", "Switch to a buffer by number or name" },
    { "bd", "bdelete", "[!] [target]", "Close a buffer" },
    { "bn", "bnext", "", "Go to the next buffer" },
    { "bp", "bprev", "", "Go to the previous buffer" },
    { "buffers", "ls", "", "List the open buffers" },
    { "config-errors", "", "", "Show the config errors" },
    { "config-reload", "", "", "Reload the config file" },
    { "e", "edit", "[!] [path]", "Open a file, or reload the current one" },
    { "enew", "", "", "Open an empty buffer" },
    { "files", "", " [dir]", "Open the file picker" },
    { "fmt", "format", "", "Format the buffer" },
    { "grammar", "", " <lang> <path>", "Register a tree-sitter grammar library" },
    { "grammar-install", "", " [lang]", "Install a grammar from the built-in catalog" },
    { "highlights", "", " <lang> <path>", "Register a highlight query" },
    { "insert-output", "", " <cmd>",
      "Run a shell command and insert its output before the selection" },
    { "language", "", " <name> ext <ext...>", "Register a language" },
    { "lsp", "", " <lang> <cmd...>", "Register a language server" },
    { "lsp-info", "", "", "Show the language server state" },
    { "lsp-restart", "", " [language]", "Restart a language server" },
    { "lsp-stop", "", " [language]", "Stop a language server" },
    { "lsp_root", "", " <lang> <marker...>", "Set the root markers of a language server" },
    { "map", "", " <mode> <lhs> <rhs>", "Bind a key" },
    { "messages", "", "", "Show recent status and error messages" },
    { "only", "", "", "Close every other window" },
    { "palette", "", " <slot> <color>", "Set a theme color or load a preset" },
    { "pipe", "", " <cmd>", "Replace the selection with a shell command's output" },
    { "q", "quit", "[!]", "Close the window, or quit" },
    { "qa", "qall", "[!]", "Quit, discarding nothing unless forced" },
    { "s", "substitute", " /re/text/", "Substitute within the selection" },
    { "set", "", " <option> [value]", "Set an option" },
    { "sp", "split", " [path]", "Split the window horizontally" },
    { "theme", "", " <preset>", "Switch the theme" },
    { "toggle-comment", "", "", "Toggle line comments in selected lines" },
    { "tree", "", " [dir]", "Open the file tree" },
    { "tree-focus", "", "", "Focus the file tree" },
    { "tree-refresh", "", "", "Rescan the file tree" },
    { "tree-toggle", "", "", "Show or hide the file tree" },
    { "unmap", "", " <mode> <lhs>", "Remove a key binding" },
    { "vs", "vsplit", " [path]", "Split the window vertically" },
    { "w", "write", "[!] [path]", "Save the buffer" },
    { "wa", "wall", "[!]", "Save every buffer" },
    { "wq", "x", "[!] [path]", "Save and close the window" },
    { "wqa", "xa", "[!]", "Save every buffer and quit" },
};

static const TreeHelp TREE_HELP[] = {
    { "j / Down", "Move the selection down" },
    { "k / Up", "Move the selection up" },
    { "l / Enter / Right", "Open the file or expand the directory" },
    { "h / Left", "Collapse the directory or go to its parent" },
    { "g g / Home", "Select the first entry" },
    { "G / End", "Select the last entry" },
    { "a", "Add a file or directory (a trailing / makes a directory)" },
    { "r", "Rename the selected entry" },
    { "d", "Delete the selected entry" },
    { "R", "Rescan the tree" },
    { ":", "Open the command prompt" },
    { "Space", "Open the space menu" },
    { "Esc", "Return focus to the editor" },
};

static constexpr u32 GROUP_COUNT = 10;
static const KeymapId RANK_TO_MAP[GROUP_COUNT] = {
    KEYMAP_NORMAL, KEYMAP_SELECT, KEYMAP_INSERT, KEYMAP_GOTO, KEYMAP_MATCH,
    KEYMAP_SPACE,  KEYMAP_GIT,    KEYMAP_WINDOW, KEYMAP_NEXT, KEYMAP_PREV,
};

typedef struct {
    u8 bytes[ROW_TEXT_MAX];
    u32 len;
} Row;

/**
 * appends a byte slice to a fixed-capacity help row, truncating at the row
 * buffer limit.
 *
 * @param row target row buffer, must not be null.
 * @param text source text slice to append.
 */
static void row_put(Row* row, ByteSlice text) {
    assert(row != nullptr);
    assert(text.len == 0 || text.ptr != nullptr);

    for (u64 index = 0; index < text.len && row->len < ROW_TEXT_MAX; index += 1U) {
        row->bytes[row->len] = text.ptr[index];
        row->len += 1U;
    }
}

/**
 * appends a zero-terminated string literal to a help row.
 *
 * @param row target row buffer, must not be null.
 * @param text zero-terminated string literal, must not be null.
 */
static void row_cstr(Row* row, const char* text) {
    assert(row != nullptr);
    assert(text != nullptr);

    row_put(row, slice_from_cstr(text));
}

/**
 * writes at least a two-space separator and pads the help row with spaces up to
 * the target column width.
 *
 * @param row target row buffer, must not be null.
 * @param width target column width before the next field starts.
 */
static void row_pad(Row* row, u32 width) {
    assert(row != nullptr);

    row_cstr(row, "  ");
    while (row->len < width) {
        row_cstr(row, " ");
    }
}

/**
 * returns the display group label for a keymap table.
 *
 * @param map keymap identifier to label.
 * @return static display name for the keymap group.
 */
[[nodiscard]] static const char* group_name(KeymapId map) {
    switch (map) {
    case KEYMAP_NORMAL:
        return "Normal";
    case KEYMAP_SELECT:
        return "Select";
    case KEYMAP_GOTO:
        return "Goto";
    case KEYMAP_MATCH:
        return "Match";
    case KEYMAP_SPACE:
        return "Space";
    case KEYMAP_WINDOW:
        return "Window";
    case KEYMAP_NEXT:
        return "Next";
    case KEYMAP_PREV:
        return "Prev";
    case KEYMAP_GIT:
        return "Git";
    case KEYMAP_INSERT:
        return "Insert";
    }
    return "";
}

/**
 * returns the leading key prefix notation shown before chords belonging to a
 * submenu keymap.
 *
 * @param map keymap identifier to inspect.
 * @return static prefix string, or an empty string for top-level keymaps.
 */
[[nodiscard]] static const char* prefix_text(KeymapId map) {
    switch (map) {
    case KEYMAP_GOTO:
        return "g ";
    case KEYMAP_MATCH:
        return "m ";
    case KEYMAP_SPACE:
        return "Space ";
    case KEYMAP_WINDOW:
        return "Ctrl-w ";
    case KEYMAP_NEXT:
        return "] ";
    case KEYMAP_PREV:
        return "[ ";
    case KEYMAP_GIT:
        return "Space g ";
    case KEYMAP_NORMAL:
    case KEYMAP_SELECT:
    case KEYMAP_INSERT:
        return "";
    }
    return "";
}

/**
 * formats and appends a single keymap binding row into the picker item buffers.
 *
 * @param keymap live keymap providing bound ex command strings, must not be null.
 * @param strings destination string storage for picker labels and paths, must not be null.
 * @param items destination picker item array, must not be null.
 * @param binding key binding entry to format, must not be null.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus push_binding(
    const Keymap* keymap,
    ByteBuffer* strings,
    ByteBuffer* items,
    const KeyBinding* binding
) {
    assert(keymap != nullptr);
    assert(strings != nullptr);
    assert(items != nullptr);
    assert(binding != nullptr);

    u8 chord[CHORD_TEXT_MAX];
    const u32 chord_len = keymap_format_chord(binding->chord, chord, CHORD_TEXT_MAX);
    Row row = { 0 };
    row_cstr(&row, group_name(binding->map));
    row_pad(&row, GROUP_COLUMN_WIDTH);
    row_cstr(&row, prefix_text(binding->map));
    row_put(&row, slice_from_parts(chord, chord_len));
    row_pad(&row, NAME_COLUMN_WIDTH);

    const bool is_command = binding->action == ACT_EX_COMMAND;
    const ByteSlice command = keymap_binding_command(keymap, binding);
    if (is_command) {
        row_cstr(&row, ":");
        row_put(&row, command);
    } else {
        row_put(&row, keymap_action_name(binding->action));
    }
    row_pad(&row, DESC_COLUMN_WIDTH);
    row_put(&row, keymap_action_desc(binding->action));

    u32 action_kind = static_cast(u32, KEYHELP_RUN_ACTION);
    ByteSlice item_path = slice_empty();
    if (is_command) {
        action_kind = static_cast(u32, KEYHELP_RUN_COMMAND);
        item_path = command;
    }
    return picker_list_push(
        strings, items, slice_from_parts(row.bytes, row.len), item_path, action_kind,
        static_cast(u64, binding->action)
    );
}

/**
 * formats and appends a single ex command reference row into the picker item
 * buffers.
 *
 * @param strings destination string storage for picker labels and paths, must not be null.
 * @param items destination picker item array, must not be null.
 * @param entry ex help entry to format, must not be null.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus push_ex(
    ByteBuffer* strings,
    ByteBuffer* items,
    const ExHelp* entry
) {
    assert(strings != nullptr);
    assert(items != nullptr);
    assert(entry != nullptr);

    Row row = { 0 };
    row_cstr(&row, "Ex");
    row_pad(&row, GROUP_COLUMN_WIDTH);
    row_cstr(&row, ":");
    row_cstr(&row, entry->name);
    row_cstr(&row, entry->usage);
    row_pad(&row, NAME_COLUMN_WIDTH);
    if (entry->aliases[0] != 0) {
        row_cstr(&row, "alias :");
        row_cstr(&row, entry->aliases);
    }
    row_pad(&row, DESC_COLUMN_WIDTH);
    row_cstr(&row, entry->desc);
    return picker_list_push(
        strings, items, slice_from_parts(row.bytes, row.len), slice_from_cstr(entry->name),
        static_cast(u32, KEYHELP_PREFILL_COMMAND), 0
    );
}

/**
 * formats and appends a single file tree key reference row into the picker item
 * buffers.
 *
 * @param strings destination string storage for picker labels and paths, must not be null.
 * @param items destination picker item array, must not be null.
 * @param entry tree help entry to format, must not be null.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus push_tree(
    ByteBuffer* strings,
    ByteBuffer* items,
    const TreeHelp* entry
) {
    assert(strings != nullptr);
    assert(items != nullptr);
    assert(entry != nullptr);

    Row row = { 0 };
    row_cstr(&row, "Tree");
    row_pad(&row, GROUP_COLUMN_WIDTH);
    row_cstr(&row, entry->chord);
    row_pad(&row, DESC_COLUMN_WIDTH);
    row_cstr(&row, entry->desc);
    return picker_list_push(
        strings, items, slice_from_parts(row.bytes, row.len), slice_empty(),
        static_cast(u32, KEYHELP_INFO), 0
    );
}

/**
 * appends all live keymap bindings ordered by display group rank into the
 * picker item buffers.
 *
 * @param keymap live keymap to enumerate, must not be null.
 * @param strings destination string storage, must not be null.
 * @param items destination picker item array, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus populate_bindings(
    const Keymap* keymap,
    ByteBuffer* strings,
    ByteBuffer* items
) {
    assert(keymap != nullptr);
    assert(strings != nullptr);
    assert(items != nullptr);

    const u64 count = keymap_count(keymap);
    for (u32 rank = 0; rank < GROUP_COUNT; rank += 1U) {
        const KeymapId target_map = RANK_TO_MAP[rank];
        for (u64 index = 0; index < count; index += 1U) {
            KeyBinding binding = { 0 };
            if (keymap_binding_at(keymap, index, &binding) && binding.map == target_map) {
                const ExecStatus status = push_binding(keymap, strings, items, &binding);
                if (status != STATUS_OK) {
                    return status;
                }
            }
        }
    }
    return STATUS_OK;
}

/**
 * appends all built-in ex command entries and file tree key entries into the
 * picker item buffers.
 *
 * @param workspace active workspace owning the live keymap, must not be null.
 * @param strings destination string storage, must not be null.
 * @param items destination picker item array, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus populate_items(
    const Workspace* workspace,
    ByteBuffer* strings,
    ByteBuffer* items
) {
    assert(workspace != nullptr);
    assert(strings != nullptr);
    assert(items != nullptr);

    ExecStatus status = populate_bindings(&workspace->keymap, strings, items);
    if (status != STATUS_OK) {
        return status;
    }

    const u32 ex_count = keyhelp_ex_count();
    for (u32 index = 0; index < ex_count; index += 1U) {
        status = push_ex(strings, items, &EX_HELP[index]);
        if (status != STATUS_OK) {
            return status;
        }
    }

    const u32 tree_count = keyhelp_tree_count();
    for (u32 index = 0; index < tree_count; index += 1U) {
        status = push_tree(strings, items, &TREE_HELP[index]);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * returns the number of ex command entries in the static help table.
 *
 * @return count of documented ex commands.
 */
[[nodiscard]] u32 keyhelp_ex_count(void) {
    return static_cast(u32, sizeof(EX_HELP) / sizeof(EX_HELP[0]));
}

/**
 * returns the number of file tree key entries in the static help table.
 *
 * @return count of documented file tree bindings.
 */
[[nodiscard]] u32 keyhelp_tree_count(void) {
    return static_cast(u32, sizeof(TREE_HELP) / sizeof(TREE_HELP[0]));
}

/**
 * opens the interactive key and command help picker populated from the live
 * keymap, the ex command table, and the file tree key reference.
 *
 * @param workspace active workspace, must not be null.
 * @return success when the picker opens, or an allocation or picker error.
 */
[[nodiscard]] ExecStatus keyhelp_open(Workspace* workspace) {
    assert(workspace != nullptr);

    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &items);
    }
    if (status == STATUS_OK) {
        status = populate_items(workspace, strings, items);
    }
    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_KEYHELP, &strings, &items);
    }

    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * extracts the execution behavior for a chosen key help picker item.
 *
 * @param picker active picker state holding string storage, must not be null.
 * @param item selected picker item, must not be null.
 * @return resolved help action descriptor for the item.
 */
[[nodiscard]] KeyHelpAction keyhelp_item_action(const PickerState* picker, const PickerItem* item) {
    assert(picker != nullptr);
    assert(item != nullptr);

    KeyHelpAction help_action = {
        .kind = KEYHELP_INFO,
        .action = ACT_NONE,
        .command = slice_empty(),
    };
    if (item->buffer_id > KEYHELP_INFO) {
        return help_action;
    }
    switch (static_cast(KeyHelpKind, item->buffer_id)) {
    case KEYHELP_RUN_ACTION:
        help_action.kind = KEYHELP_RUN_ACTION;
        help_action.action = static_cast(Action, item->pos);
        break;
    case KEYHELP_RUN_COMMAND:
        help_action.kind = KEYHELP_RUN_COMMAND;
        help_action.action = ACT_EX_COMMAND;
        help_action.command = picker_item_path(picker, item);
        break;
    case KEYHELP_PREFILL_COMMAND:
        help_action.kind = KEYHELP_PREFILL_COMMAND;
        help_action.command = picker_item_path(picker, item);
        break;
    case KEYHELP_INFO:
        break;
    }
    return help_action;
}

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
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);
    assert(help_action != nullptr);

    switch (help_action->kind) {
    case KEYHELP_RUN_ACTION:
    case KEYHELP_RUN_COMMAND: {
        ByteSlice command = slice_empty();
        const ExecStatus status = arena_copy_slice(frame, help_action->command, &command);
        if (status != STATUS_OK) {
            return status;
        }
        return editor_run_action(workspace, frame, help_action->action, command);
    }
    case KEYHELP_PREFILL_COMMAND: {
        ByteSlice text = slice_empty();
        const ExecStatus status = arena_copy_slice(frame, help_action->command, &text);
        if (status != STATUS_OK) {
            return status;
        }
        return ex_prompt_prefill(workspace, text);
    }
    case KEYHELP_INFO:
        return STATUS_OK;
    }
    return STATUS_OK;
}
