#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint8_t KEY_MOD_SHIFT = 1U << 0;
constexpr uint8_t KEY_MOD_ALT = 1U << 1;
constexpr uint8_t KEY_MOD_CTRL = 1U << 2;
constexpr uint8_t KEY_MOD_SUPER = 1U << 3;

typedef enum : uint8_t {
    KEY_CODEPOINT = 0,
    KEY_ESC,
    KEY_ENTER,
    KEY_TAB,
    KEY_BACKSPACE,
    KEY_DELETE,
    KEY_INSERT,
    KEY_UP,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_HOME,
    KEY_END,
    KEY_PAGE_UP,
    KEY_PAGE_DOWN,
    KEY_F1,
    KEY_F2,
    KEY_F3,
    KEY_F4,
    KEY_F5,
    KEY_F6,
    KEY_F7,
    KEY_F8,
    KEY_F9,
    KEY_F10,
    KEY_F11,
    KEY_F12,
} KeyCode;

typedef enum : uint8_t {
    INPUT_EVENT_KEY = 0,
    INPUT_EVENT_PASTE_START,
    INPUT_EVENT_PASTE_CHUNK,
    INPUT_EVENT_PASTE_END,
    INPUT_EVENT_KITTY_CAPS,
    INPUT_EVENT_DA1,
    INPUT_EVENT_DEC_MODE_REPORT,
    INPUT_EVENT_CURSOR_POS,
    INPUT_EVENT_OSC52_CLIPBOARD,
    INPUT_EVENT_MOUSE,
} InputEventKind;

typedef enum : uint8_t {
    MOUSE_PRESS = 0,
    MOUSE_RELEASE,
    MOUSE_DRAG,
    MOUSE_MOVE,
    MOUSE_WHEEL_UP,
    MOUSE_WHEEL_DOWN,
    MOUSE_WHEEL_LEFT,
    MOUSE_WHEEL_RIGHT,
} MouseAction;

typedef enum : uint8_t {
    MOUSE_BUTTON_LEFT = 0,
    MOUSE_BUTTON_MIDDLE,
    MOUSE_BUTTON_RIGHT,
    MOUSE_BUTTON_NONE,
} MouseButton;

constexpr uint32_t MOUSE_COORD_MAX = 65535;

/*
 * A mouse event (SGR reporting, CSI < b ; x ; y M or m) carries its zero-based cell column in
 * param_a and row in param_b, both at most MOUSE_COORD_MAX, and its modifiers in mods. Reports
 * with a zero or oversized coordinate, or for a button this editor does not track, are dropped.
 */
typedef struct {
    InputEventKind kind;
    KeyCode code;
    uint8_t mods;
    uint8_t mode_value;
    MouseAction mouse_action;
    MouseButton mouse_button;
    uint32_t codepoint;
    uint32_t param_a;
    uint32_t param_b;
    ByteSlice data;
} InputEvent;

typedef struct InputParser {
    HeapBuf buf;
    HeapBuf payload;
    uint64_t pos;
    bool in_paste;
} InputParser;

void input_parser_init(InputParser* parser);
void input_parser_destroy(InputParser* parser);
[[nodiscard]] ExecStatus input_parser_push(InputParser* parser, ByteSlice bytes);
[[nodiscard]] ExecStatus input_parser_next(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
);
bool input_parser_has_pending_esc(const InputParser* parser);
[[nodiscard]] ExecStatus input_parser_flush_esc_timeout(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
);
