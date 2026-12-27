/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-27
 */
#pragma once

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u8 KEY_MOD_SHIFT = 1U << 0;
constexpr u8 KEY_MOD_ALT = 1U << 1;
constexpr u8 KEY_MOD_CTRL = 1U << 2;
constexpr u8 KEY_MOD_SUPER = 1U << 3;

typedef enum : u8 {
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

typedef enum : u8 {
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

typedef enum : u8 {
    MOUSE_PRESS = 0,
    MOUSE_RELEASE,
    MOUSE_DRAG,
    MOUSE_MOVE,
    MOUSE_WHEEL_UP,
    MOUSE_WHEEL_DOWN,
    MOUSE_WHEEL_LEFT,
    MOUSE_WHEEL_RIGHT,
} MouseAction;

typedef enum : u8 {
    MOUSE_BUTTON_LEFT = 0,
    MOUSE_BUTTON_MIDDLE,
    MOUSE_BUTTON_RIGHT,
    MOUSE_BUTTON_NONE,
} MouseButton;

constexpr u32 MOUSE_COORD_MAX = 65535U;

typedef struct {
    KeyCode code;
    u8 mods;
    u32 codepoint;
} InputKeyEvent;

typedef struct {
    MouseAction action;
    MouseButton button;
    u8 mods;
    u32 column;
    u32 row;
} InputMouseEvent;

typedef struct {
    u32 mode_number;
    u8 mode_value;
} InputDecModeEvent;

typedef struct {
    u32 row;
    u32 column;
} InputCursorEvent;

typedef struct {
    u32 flags;
} InputKittyEvent;

typedef struct {
    ByteSlice bytes;
} InputBytesEvent;

/*
 * discriminated union carrying decoded terminal input and reply payloads. mouse events report
 * zero-based cell column and row at most MOUSE_COORD_MAX; invalid coordinates and untracked
 * buttons are dropped before emission.
 */
typedef struct {
    InputEventKind kind;
    union {
        InputKeyEvent key;
        InputMouseEvent mouse;
        InputDecModeEvent dec_mode;
        InputCursorEvent cursor;
        InputKittyEvent kitty;
        InputBytesEvent data;
    } as;
} InputEvent;

typedef struct InputParser InputParser;

/**
 * allocate an incremental terminal input parser backed by the given allocator.
 *
 * leaves out_parser set to null on error.
 *
 * @param allocator valid allocator owning the parser handle and its internal buffers
 * @param out_parser non-null output receiving the created parser handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus input_parser_create(Allocator allocator, InputParser** out_parser);

/**
 * release an input parser and its internal buffers.
 *
 * safely ignores a null parser pointer.
 *
 * @param parser parser handle to destroy, or null for a no-op
 */
void input_parser_destroy(InputParser* parser);

/**
 * append raw bytes read from the terminal into the parser buffer.
 *
 * @param parser non-null parser handle
 * @param bytes byte slice read from the terminal stream
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on length overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus input_parser_push(InputParser* parser, ByteSlice bytes);

/**
 * decode the next complete event from buffered input bytes.
 *
 * slices inside paste chunk and OSC 52 events remain valid until the next call to
 * input_parser_next or input_parser_destroy.
 *
 * @param parser non-null parser handle
 * @param out_event non-null output receiving the decoded event when out_has_event is true
 * @param out_has_event non-null flag set to true when an event was decoded
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for null arguments,
 * or STATUS_ERR_OOM on payload growth failure
 */
[[nodiscard]] ExecStatus input_parser_next(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
);

/**
 * report whether the parser holds a lone pending escape byte awaiting disambiguation.
 *
 * @param parser non-null parser handle
 * @return true when not inside bracketed paste and exactly one escape byte remains
 */
[[nodiscard]] bool input_parser_has_pending_esc(const InputParser* parser);

/**
 * emit a standalone escape key event when a lone escape byte has timed out.
 *
 * @param parser non-null parser handle
 * @param out_event non-null output receiving the escape key event when emitted
 * @param out_has_event non-null flag set to true when an escape key event was emitted
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID for null arguments
 */
[[nodiscard]] ExecStatus input_parser_flush_esc_timeout(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
);
