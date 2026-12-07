#include "editor/keyhelp.h"

#include "core/mem.h"
#include "core/slice.h"
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/keymap.h"
#include "editor/picker.h"
#include "editor/workspace.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t CHORD_TEXT_MAX = 24;
constexpr uint32_t ROW_TEXT_MAX = 256;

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
    { "append-output", "", " <cmd>", "Run a shell command and insert its output after the selection" },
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
    { "insert-output", "", " <cmd>", "Run a shell command and insert its output before the selection" },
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

uint32_t keyhelp_ex_count(void) {
    return (uint32_t)(sizeof(EX_HELP) / sizeof(EX_HELP[0]));
}

uint32_t keyhelp_tree_count(void) {
    return (uint32_t)(sizeof(TREE_HELP) / sizeof(TREE_HELP[0]));
}

typedef struct {
    uint8_t bytes[ROW_TEXT_MAX];
    uint32_t len;
} Row;

static void row_put(Row* row, ByteSlice text) {
    for (uint64_t i = 0; i < text.len && row->len < ROW_TEXT_MAX; i += 1U) {
        row->bytes[row->len] = text.ptr[i];
        row->len += 1U;
    }
}

static void row_cstr(Row* row, const char* text) {
    row_put(row, slice_from_cstr(text));
}

static void row_pad(Row* row, uint32_t width) {
    row_cstr(row, "  ");
    while (row->len < width) {
        row_cstr(row, " ");
    }
}

static const char* group_name(KeymapId map) {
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
    case KEYMAP_INSERT:
        return "Insert";
    }
    return "";
}

static const char* prefix_text(KeymapId map) {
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
    case KEYMAP_NORMAL:
    case KEYMAP_SELECT:
    case KEYMAP_INSERT:
        return "";
    }
    return "";
}

constexpr uint32_t GROUP_COUNT = 9;
static const KeymapId RANK_TO_MAP[GROUP_COUNT] = {
    KEYMAP_NORMAL, KEYMAP_SELECT, KEYMAP_INSERT, KEYMAP_GOTO, KEYMAP_MATCH,
    KEYMAP_SPACE,  KEYMAP_WINDOW, KEYMAP_NEXT,   KEYMAP_PREV,
};

static ExecStatus push_binding(Workspace* ws, HeapBuf* strings, HeapBuf* items, const KeyBinding* b) {
    uint8_t chord[CHORD_TEXT_MAX];
    uint32_t chord_len = keymap_format_chord(b->chord, chord, CHORD_TEXT_MAX);
    Row row = { 0 };
    row_cstr(&row, group_name(b->map));
    row_pad(&row, 9);
    row_cstr(&row, prefix_text(b->map));
    row_put(&row, slice_from_parts(chord, chord_len));
    row_pad(&row, 24);
    bool is_cmd = b->action == ACT_EX_COMMAND;
    ByteSlice command = keymap_binding_command(&ws->keymap, b);
    if (is_cmd) {
        row_cstr(&row, ":");
        row_put(&row, command);
    } else {
        row_put(&row, keymap_action_name(b->action));
    }
    row_pad(&row, 48);
    row_put(&row, keymap_action_desc(b->action));
    return picker_list_push(
        strings, items, slice_from_parts(row.bytes, row.len), is_cmd ? command : slice_empty(),
        is_cmd ? (uint32_t)KEYHELP_RUN_COMMAND : (uint32_t)KEYHELP_RUN_ACTION, (uint64_t)b->action
    );
}

static ExecStatus push_ex(HeapBuf* strings, HeapBuf* items, const ExHelp* h) {
    Row row = { 0 };
    row_cstr(&row, "Ex");
    row_pad(&row, 9);
    row_cstr(&row, ":");
    row_cstr(&row, h->name);
    row_cstr(&row, h->usage);
    row_pad(&row, 24);
    if (h->aliases[0] != 0) {
        row_cstr(&row, "alias :");
        row_cstr(&row, h->aliases);
    }
    row_pad(&row, 48);
    row_cstr(&row, h->desc);
    return picker_list_push(
        strings, items, slice_from_parts(row.bytes, row.len), slice_from_cstr(h->name),
        (uint32_t)KEYHELP_PREFILL_COMMAND, 0
    );
}

static ExecStatus push_tree(HeapBuf* strings, HeapBuf* items, const TreeHelp* h) {
    Row row = { 0 };
    row_cstr(&row, "Tree");
    row_pad(&row, 9);
    row_cstr(&row, h->chord);
    row_pad(&row, 48);
    row_cstr(&row, h->desc);
    return picker_list_push(
        strings, items, slice_from_parts(row.bytes, row.len), slice_empty(),
        (uint32_t)KEYHELP_INFO, 0
    );
}

[[nodiscard]] ExecStatus keyhelp_open(Workspace* ws) {
    assert(ws != nullptr);
    HeapBuf strings;
    HeapBuf items;
    heap_buf_init(&strings);
    heap_buf_init(&items);
    ExecStatus st = STATUS_OK;
    uint64_t count = keymap_count(&ws->keymap);
    for (uint32_t rank = 0; rank < GROUP_COUNT && st == STATUS_OK; rank += 1U) {
        for (uint64_t i = 0; i < count && st == STATUS_OK; i += 1U) {
            KeyBinding b = { 0 };
            if (keymap_binding_at(&ws->keymap, i, &b) && b.map == RANK_TO_MAP[rank]) {
                st = push_binding(ws, &strings, &items, &b);
            }
        }
    }
    for (uint32_t i = 0; i < keyhelp_ex_count() && st == STATUS_OK; i += 1U) {
        st = push_ex(&strings, &items, &EX_HELP[i]);
    }
    for (uint32_t i = 0; i < keyhelp_tree_count() && st == STATUS_OK; i += 1U) {
        st = push_tree(&strings, &items, &TREE_HELP[i]);
    }
    if (st == STATUS_OK) {
        st = picker_open_list(ws, PICKER_KEYHELP, &strings, &items);
    }
    heap_buf_destroy(&items);
    heap_buf_destroy(&strings);
    return st;
}

KeyHelpAction keyhelp_item_action(const PickerState* p, const PickerItem* item) {
    KeyHelpAction act = { .kind = KEYHELP_INFO, .action = ACT_NONE, .command = slice_empty() };
    switch (item->buffer_id) {
    case KEYHELP_RUN_ACTION:
        act.kind = KEYHELP_RUN_ACTION;
        act.action = (Action)item->pos;
        break;
    case KEYHELP_RUN_COMMAND:
        act.kind = KEYHELP_RUN_COMMAND;
        act.action = ACT_EX_COMMAND;
        act.command = picker_item_path(p, item);
        break;
    case KEYHELP_PREFILL_COMMAND:
        act.kind = KEYHELP_PREFILL_COMMAND;
        act.command = picker_item_path(p, item);
        break;
    default:
        break;
    }
    return act;
}

[[nodiscard]] ExecStatus keyhelp_run(Workspace* ws, Arena* frame, const KeyHelpAction* act) {
    assert(ws != nullptr);
    assert(act != nullptr);
    switch (act->kind) {
    case KEYHELP_RUN_ACTION:
    case KEYHELP_RUN_COMMAND: {
        ByteSlice command = slice_empty();
        ExecStatus st = arena_copy_slice(frame, act->command, &command);
        if (st != STATUS_OK) {
            return st;
        }
        return editor_run_action(ws, frame, act->action, command);
    }
    case KEYHELP_PREFILL_COMMAND: {
        ByteSlice text = slice_empty();
        ExecStatus st = arena_copy_slice(frame, act->command, &text);
        if (st != STATUS_OK) {
            return st;
        }
        return ex_prompt_prefill(ws, text);
    }
    case KEYHELP_INFO:
        return STATUS_OK;
    }
    return STATUS_OK;
}
