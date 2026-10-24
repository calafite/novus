#include "editor/keymap.h"

#include "core/mem.h"
#include "core/types.h"
#include "term/input.h"

#include <assert.h>
#include <stdint.h>

static const KeyBinding DEFAULT_BINDINGS[] = {
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'h' }, ACT_MOVE_LEFT },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'j' }, ACT_MOVE_DOWN },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'k' }, ACT_MOVE_UP },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'l' }, ACT_MOVE_RIGHT },
    { KEYMAP_NORMAL, { KEY_LEFT, 0, 0 }, ACT_MOVE_LEFT },
    { KEYMAP_NORMAL, { KEY_DOWN, 0, 0 }, ACT_MOVE_DOWN },
    { KEYMAP_NORMAL, { KEY_UP, 0, 0 }, ACT_MOVE_UP },
    { KEYMAP_NORMAL, { KEY_RIGHT, 0, 0 }, ACT_MOVE_RIGHT },
    { KEYMAP_NORMAL, { KEY_PAGE_UP, 0, 0 }, ACT_PAGE_UP },
    { KEYMAP_NORMAL, { KEY_PAGE_DOWN, 0, 0 }, ACT_PAGE_DOWN },
    { KEYMAP_NORMAL, { KEY_HOME, 0, 0 }, ACT_GOTO_LINE_START },
    { KEYMAP_NORMAL, { KEY_END, 0, 0 }, ACT_GOTO_LINE_END },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'w' }, ACT_WORD_NEXT_START },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'e' }, ACT_WORD_NEXT_END },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'b' }, ACT_WORD_PREV_START },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'W' }, ACT_LONG_WORD_NEXT_START },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'E' }, ACT_LONG_WORD_NEXT_END },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'B' }, ACT_LONG_WORD_PREV_START },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'f' }, ACT_FIND_NEXT },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 't' }, ACT_TILL_NEXT },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'F' }, ACT_FIND_PREV },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'T' }, ACT_TILL_PREV },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'x' }, ACT_SELECT_LINE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '%' }, ACT_SELECT_ALL },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, ';' }, ACT_COLLAPSE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_ALT, ';' }, ACT_FLIP },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, ',' }, ACT_KEEP_PRIMARY },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'C' }, ACT_COPY_DOWN },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_ALT, 'C' }, ACT_COPY_UP },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'd' }, ACT_DELETE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'c' }, ACT_CHANGE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'y' }, ACT_YANK },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'p' }, ACT_PASTE_AFTER },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'P' }, ACT_PASTE_BEFORE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'u' }, ACT_UNDO },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'U' }, ACT_REDO },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'r' }, ACT_REPLACE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '>' }, ACT_INDENT },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '<' }, ACT_DEDENT },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'i' }, ACT_INSERT },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'a' }, ACT_APPEND },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'I' }, ACT_INSERT_LINE_START },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'A' }, ACT_APPEND_LINE_END },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'o' }, ACT_OPEN_BELOW },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'O' }, ACT_OPEN_ABOVE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'v' }, ACT_TOGGLE_SELECT },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'g' }, ACT_PREFIX_GOTO },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, 'm' }, ACT_PREFIX_MATCH },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, '"' }, ACT_SELECT_REGISTER },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, 0, ' ' }, ACT_PREFIX_SPACE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 'w' }, ACT_PREFIX_WINDOW },
    { KEYMAP_NORMAL, { KEY_ESC, 0, 0 }, ACT_ESCAPE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 's' }, ACT_SAVE },
    { KEYMAP_NORMAL, { KEY_CODEPOINT, KEY_MOD_CTRL, 'q' }, ACT_QUIT },
    { KEYMAP_NORMAL, { KEY_F2, 0, 0 }, ACT_TOGGLE_WRAP },

    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'g' }, ACT_GOTO_LINE },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'e' }, ACT_GOTO_LAST_LINE },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'h' }, ACT_GOTO_LINE_START },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'l' }, ACT_GOTO_LINE_END },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 's' }, ACT_GOTO_FIRST_NONBLANK },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'j' }, ACT_VISUAL_DOWN },
    { KEYMAP_GOTO, { KEY_CODEPOINT, 0, 'k' }, ACT_VISUAL_UP },

    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'm' }, ACT_MATCH_BRACKET },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'i' }, ACT_TEXTOBJ_INSIDE },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'a' }, ACT_TEXTOBJ_AROUND },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 's' }, ACT_SURROUND_ADD },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'd' }, ACT_SURROUND_DELETE },
    { KEYMAP_MATCH, { KEY_CODEPOINT, 0, 'r' }, ACT_SURROUND_REPLACE },

    { KEYMAP_SPACE, { KEY_CODEPOINT, 0, 'w' }, ACT_PREFIX_WINDOW },

    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'v' }, ACT_WIN_VSPLIT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'v' }, ACT_WIN_VSPLIT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 's' }, ACT_WIN_HSPLIT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 's' }, ACT_WIN_HSPLIT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'h' }, ACT_WIN_LEFT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'h' }, ACT_WIN_LEFT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'j' }, ACT_WIN_DOWN },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'j' }, ACT_WIN_DOWN },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'k' }, ACT_WIN_UP },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'k' }, ACT_WIN_UP },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'l' }, ACT_WIN_RIGHT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'l' }, ACT_WIN_RIGHT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'w' }, ACT_WIN_NEXT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'w' }, ACT_WIN_NEXT },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'q' }, ACT_WIN_CLOSE },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'q' }, ACT_WIN_CLOSE },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, 0, 'o' }, ACT_WIN_ONLY },
    { KEYMAP_WINDOW, { KEY_CODEPOINT, KEY_MOD_CTRL, 'o' }, ACT_WIN_ONLY },

    { KEYMAP_INSERT, { KEY_ESC, 0, 0 }, ACT_ESCAPE },
    { KEYMAP_INSERT, { KEY_ENTER, 0, 0 }, ACT_INSERT_NEWLINE },
    { KEYMAP_INSERT, { KEY_TAB, 0, 0 }, ACT_INSERT_TAB },
    { KEYMAP_INSERT, { KEY_BACKSPACE, 0, 0 }, ACT_DELETE_BACKWARD },
    { KEYMAP_INSERT, { KEY_DELETE, 0, 0 }, ACT_DELETE_FORWARD },
    { KEYMAP_INSERT, { KEY_LEFT, 0, 0 }, ACT_MOVE_LEFT },
    { KEYMAP_INSERT, { KEY_RIGHT, 0, 0 }, ACT_MOVE_RIGHT },
    { KEYMAP_INSERT, { KEY_UP, 0, 0 }, ACT_MOVE_UP },
    { KEYMAP_INSERT, { KEY_DOWN, 0, 0 }, ACT_MOVE_DOWN },
    { KEYMAP_INSERT, { KEY_HOME, 0, 0 }, ACT_GOTO_LINE_START },
    { KEYMAP_INSERT, { KEY_END, 0, 0 }, ACT_GOTO_LINE_END },
    { KEYMAP_INSERT, { KEY_CODEPOINT, KEY_MOD_CTRL, 's' }, ACT_SAVE },
    { KEYMAP_INSERT, { KEY_CODEPOINT, KEY_MOD_CTRL, 'q' }, ACT_QUIT },
    { KEYMAP_INSERT, { KEY_F2, 0, 0 }, ACT_TOGGLE_WRAP },
};

constexpr uint64_t DEFAULT_BINDING_COUNT = sizeof(DEFAULT_BINDINGS) / sizeof(DEFAULT_BINDINGS[0]);

static bool chord_eq(KeyChord a, KeyChord b) {
    return a.code == b.code && a.mods == b.mods && a.codepoint == b.codepoint;
}

static KeyBinding* bindings_mut(Keymap* km) {
    return (KeyBinding*)km->bindings.data;
}

uint64_t keymap_count(const Keymap* km) {
    assert(km != nullptr);
    return km->bindings.len / (uint64_t)sizeof(KeyBinding);
}

static const KeyBinding* find_binding(const Keymap* km, KeymapId map, KeyChord chord) {
    const KeyBinding* items = (const KeyBinding*)km->bindings.data;
    uint64_t count = keymap_count(km);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].map == map && chord_eq(items[i].chord, chord)) {
            return &items[i];
        }
    }
    return nullptr;
}

KeyChord keymap_chord_from_event(const InputEvent* ev) {
    assert(ev != nullptr);
    KeyChord chord = { .code = ev->code, .mods = ev->mods };
    if (ev->code != KEY_CODEPOINT) {
        return chord;
    }
    chord.codepoint = ev->codepoint;
    constexpr uint8_t OTHER_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    if ((chord.mods & OTHER_MODS) == 0 && ev->codepoint > ' ') {
        chord.mods = u8_from_u32((uint32_t)chord.mods & ~(uint32_t)KEY_MOD_SHIFT);
    }
    if ((chord.mods & KEY_MOD_CTRL) != 0 && chord.codepoint >= 'A' && chord.codepoint <= 'Z') {
        chord.codepoint += 'a' - 'A';
    }
    return chord;
}

[[nodiscard]] ExecStatus keymap_init_default(Keymap* km) {
    assert(km != nullptr);
    heap_buf_init(&km->bindings);
    ExecStatus st = heap_buf_append(
        &km->bindings, DEFAULT_BINDINGS, DEFAULT_BINDING_COUNT * (uint64_t)sizeof(KeyBinding)
    );
    if (st != STATUS_OK) {
        heap_buf_destroy(&km->bindings);
    }
    return st;
}

void keymap_destroy(Keymap* km) {
    assert(km != nullptr);
    heap_buf_destroy(&km->bindings);
}

[[nodiscard]] ExecStatus keymap_bind(Keymap* km, KeymapId map, KeyChord chord, Action action) {
    assert(km != nullptr);
    const KeyBinding* found = find_binding(km, map, chord);
    if (found != nullptr) {
        KeyBinding* items = bindings_mut(km);
        items[(uint64_t)(found - items)].action = action;
        return STATUS_OK;
    }
    KeyBinding binding = { .map = map, .chord = chord, .action = action };
    return heap_buf_append(&km->bindings, &binding, (uint64_t)sizeof(binding));
}

bool keymap_unbind(Keymap* km, KeymapId map, KeyChord chord) {
    assert(km != nullptr);
    const KeyBinding* found = find_binding(km, map, chord);
    if (found == nullptr) {
        return false;
    }
    KeyBinding* items = bindings_mut(km);
    uint64_t idx = (uint64_t)(found - items);
    uint64_t count = keymap_count(km);
    core_memmove(&items[idx], &items[idx + 1U], (count - idx - 1U) * (uint64_t)sizeof(KeyBinding));
    km->bindings.len -= (uint64_t)sizeof(KeyBinding);
    return true;
}

Action keymap_lookup(const Keymap* km, KeymapId map, KeyChord chord) {
    assert(km != nullptr);
    const KeyBinding* found = find_binding(km, map, chord);
    return found != nullptr ? found->action : ACT_NONE;
}
