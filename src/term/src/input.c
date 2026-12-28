/*
 * author: Walter Linhares
 * created: 2026-09-17
 * modified: 2026-12-28
 */
#include "term/input.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/osc52.h"
#include "text/utf8.h"

#include <assert.h>

static constexpr u64 INPUT_COMPACT_THRESHOLD = 4096ULL;
static constexpr u64 INPUT_MAX_CSI_LEN = 256ULL;
static constexpr u64 INPUT_MAX_OSC_LEN = 1048576ULL;
static constexpr u8 PASTE_END_SEQ[6] = { 0x1BU, '[', '2', '0', '1', '~' };

static constexpr u32 SGR_BUTTON_MASK = 3U;
static constexpr u32 SGR_SHIFT = 4U;
static constexpr u32 SGR_ALT = 8U;
static constexpr u32 SGR_CTRL = 16U;
static constexpr u32 SGR_MOTION = 32U;
static constexpr u32 SGR_WHEEL = 64U;
static constexpr u32 SGR_EXTRA_BUTTONS = 128U;
static constexpr u32 SGR_KNOWN_BITS = 255U;

struct InputParser {
    Allocator allocator;
    ByteBuffer* buffer;
    ByteBuffer* payload;
    u64 position;
    bool in_paste;
};

typedef struct {
    u8 prefix;
    u8 intermediate;
    u8 final;
    u8 param_count;
    bool stray;
    u8 sub_count[8];
    u32 params[8][4];
} CsiSequence;

typedef struct {
    u64 consumed;
    InputEvent event;
    bool valid;
    bool need_more;
} DecodeResult;

/**
 * return a slice view over the unconsumed bytes currently buffered in parser.
 *
 * @param parser non-null input parser handle
 * @return slice covering remaining unread bytes
 */
[[nodiscard]] static ByteSlice unread_slice(const InputParser* parser) {
    u64 total = byte_buffer_length(parser->buffer);
    assert(parser->position <= total);
    return slice_from_parts(
        byte_buffer_data(parser->buffer) + parser->position, total - parser->position
    );
}

/**
 * compact or clear the parser buffer once consumed bytes exceed the threshold.
 *
 * @param parser non-null input parser handle
 */
static void compact_if_needed(InputParser* parser) {
    u64 total = byte_buffer_length(parser->buffer);
    if (parser->position == total) {
        parser->position = 0;
        byte_buffer_clear(parser->buffer);
        return;
    }
    if (parser->position >= INPUT_COMPACT_THRESHOLD) {
        u64 remaining = total - parser->position;
        u8* data = byte_buffer_mutable_data(parser->buffer);
        core_memmove(data, data + parser->position, remaining);
        ExecStatus ignored = byte_buffer_resize(parser->buffer, remaining);
        assert(ignored == STATUS_OK);
        static_cast(void, ignored);
        parser->position = 0;
    }
}

/**
 * construct a tagged key input event from code, codepoint, and modifiers.
 *
 * @param code logical key code
 * @param codepoint scalar value for KEY_CODEPOINT, or zero otherwise
 * @param mods bitmask of KEY_MOD_* modifiers
 * @return populated InputEvent with kind INPUT_EVENT_KEY
 */
[[nodiscard]] static InputEvent make_key_event(KeyCode code, u32 codepoint, u8 mods) {
    return (InputEvent){
        .kind = INPUT_EVENT_KEY,
        .as.key = {
            .code = code,
            .mods = mods,
            .codepoint = codepoint,
        },
    };
}

/**
 * decode a CSI modifier parameter into KEY_MOD_* flags.
 *
 * @param raw_mods raw CSI modifier integer where 1 means no modifiers
 * @return bitmask of decoded modifier flags
 */
[[nodiscard]] static u8 decode_csi_mods(u32 raw_mods) {
    if (raw_mods <= 1U) {
        return 0U;
    }
    return narrow_u8((raw_mods - 1U) & 0x0FU);
}

/**
 * validate the second byte of a multi-byte UTF-8 sequence against its lead byte.
 *
 * @param first UTF-8 lead byte
 * @param second following byte to validate
 * @return true when second can legally follow first
 */
[[nodiscard]] static bool utf8_second_byte_valid(u8 first, u8 second) {
    if ((second & 0xC0U) != 0x80U) {
        return false;
    }
    switch (first) {
    case 0xE0U:
        return second >= 0xA0U && second <= 0xBFU;
    case 0xEDU:
        return second >= 0x80U && second <= 0x9FU;
    case 0xF0U:
        return second >= 0x90U && second <= 0xBFU;
    case 0xF4U:
        return second >= 0x80U && second <= 0x8FU;
    default:
        return true;
    }
}

/**
 * check whether a short byte sequence starts a valid incomplete UTF-8 character.
 *
 * @param bytes pointer to remaining input bytes
 * @param available number of readable bytes at bytes
 * @return true when more bytes could complete a valid UTF-8 scalar value
 */
[[nodiscard]] static bool is_incomplete_utf8_prefix(const u8* bytes, u64 available) {
    u8 first = bytes[0];
    u8 needed = 0;
    if (first >= 0xC2U && first <= 0xDFU) {
        needed = 2U;
    } else if (first >= 0xE0U && first <= 0xEFU) {
        needed = 3U;
    } else if (first >= 0xF0U && first <= 0xF4U) {
        needed = 4U;
    } else {
        return false;
    }
    if (available >= needed) {
        return false;
    }
    if (available >= 2ULL && !utf8_second_byte_valid(first, bytes[1])) {
        return false;
    }
    if (available >= 3ULL && (bytes[2] & 0xC0U) != 0x80U) {
        return false;
    }
    return true;
}

/**
 * map single-byte control navigation keys to their KeyCode when applicable.
 *
 * @param first raw input byte
 * @param out_code non-null output receiving the matched key code
 * @return true when first maps to Tab, Enter, or Backspace
 */
[[nodiscard]] static bool map_single_ctrl_key(u8 first, KeyCode* out_code) {
    switch (first) {
    case 0x09U:
        *out_code = KEY_TAB;
        return true;
    case 0x0DU:
    case 0x0AU:
        *out_code = KEY_ENTER;
        return true;
    case 0x7FU:
    case 0x08U:
        *out_code = KEY_BACKSPACE;
        return true;
    default:
        return false;
    }
}

/**
 * decode one non-escape byte or UTF-8 scalar value into a key event result.
 *
 * @param bytes remaining input slice starting at a non-escape byte
 * @param out_result non-null output describing consumed length and decoded key event
 */
static void decode_non_esc_key(ByteSlice bytes, DecodeResult* out_result) {
    *out_result = (DecodeResult){ 0 };
    u8 first = bytes.ptr[0];
    if (first == 0x00U) {
        *out_result = (DecodeResult){
            .consumed = 1ULL,
            .event = make_key_event(KEY_CODEPOINT, ' ', KEY_MOD_CTRL),
            .valid = true,
        };
        return;
    }
    KeyCode special = KEY_CODEPOINT;
    if (map_single_ctrl_key(first, &special)) {
        *out_result = (DecodeResult){
            .consumed = 1ULL,
            .event = make_key_event(special, 0U, 0U),
            .valid = true,
        };
        return;
    }
    if (first >= 0x01U && first <= 0x1AU) {
        *out_result = (DecodeResult){
            .consumed = 1ULL,
            .event =
                make_key_event(KEY_CODEPOINT, static_cast(u32, 'a' + (first - 1U)), KEY_MOD_CTRL),
            .valid = true,
        };
        return;
    }
    if (first >= 0x20U && first <= 0x7EU) {
        *out_result = (DecodeResult){
            .consumed = 1ULL,
            .event = make_key_event(KEY_CODEPOINT, static_cast(u32, first), 0U),
            .valid = true,
        };
        return;
    }
    if (is_incomplete_utf8_prefix(bytes.ptr, bytes.len)) {
        out_result->need_more = true;
        return;
    }
    TextToken token = { 0 };
    if (utf8_decode_next(bytes, 0, &token)) {
        out_result->consumed = token.byte_len;
        if (!token.is_raw_byte) {
            out_result->event = make_key_event(KEY_CODEPOINT, token.codepoint, 0U);
            out_result->valid = true;
        }
        return;
    }
    out_result->consumed = 1ULL;
}

/**
 * map a kitty keyboard protocol codepoint to a special KeyCode when applicable.
 *
 * @param key raw kitty codepoint parameter
 * @param out_code non-null output receiving the mapped key code
 * @return true when key mapped to a non-codepoint special key
 */
[[nodiscard]] static bool map_kitty_codepoint(u32 key, KeyCode* out_code) {
    switch (key) {
    case 27U:
    case 57344U:
        *out_code = KEY_ESC;
        return true;
    case 13U:
    case 57345U:
        *out_code = KEY_ENTER;
        return true;
    case 9U:
    case 57346U:
        *out_code = KEY_TAB;
        return true;
    case 127U:
    case 57347U:
        *out_code = KEY_BACKSPACE;
        return true;
    case 57348U:
        *out_code = KEY_INSERT;
        return true;
    case 57349U:
        *out_code = KEY_DELETE;
        return true;
    case 57350U:
        *out_code = KEY_LEFT;
        return true;
    case 57351U:
        *out_code = KEY_RIGHT;
        return true;
    case 57352U:
        *out_code = KEY_UP;
        return true;
    case 57353U:
        *out_code = KEY_DOWN;
        return true;
    case 57354U:
        *out_code = KEY_PAGE_UP;
        return true;
    case 57355U:
        *out_code = KEY_PAGE_DOWN;
        return true;
    case 57356U:
        *out_code = KEY_HOME;
        return true;
    case 57357U:
        *out_code = KEY_END;
        return true;
    default:
        break;
    }
    if (key >= 57364U && key <= 57375U) {
        *out_code = static_cast(KeyCode, KEY_F1 + (key - 57364U));
        return true;
    }
    return false;
}

/**
 * map a tilde-terminated CSI parameter number to its special KeyCode.
 *
 * @param number first CSI numeric parameter
 * @param out_code non-null output receiving the mapped key code
 * @return true when number corresponds to a known key
 */
[[nodiscard]] static bool map_tilde_code(u32 number, KeyCode* out_code) {
    switch (number) {
    case 1U:
    case 7U:
        *out_code = KEY_HOME;
        return true;
    case 2U:
        *out_code = KEY_INSERT;
        return true;
    case 3U:
        *out_code = KEY_DELETE;
        return true;
    case 4U:
    case 8U:
        *out_code = KEY_END;
        return true;
    case 5U:
        *out_code = KEY_PAGE_UP;
        return true;
    case 6U:
        *out_code = KEY_PAGE_DOWN;
        return true;
    case 11U:
        *out_code = KEY_F1;
        return true;
    case 12U:
        *out_code = KEY_F2;
        return true;
    case 13U:
        *out_code = KEY_F3;
        return true;
    case 14U:
        *out_code = KEY_F4;
        return true;
    case 15U:
        *out_code = KEY_F5;
        return true;
    case 17U:
        *out_code = KEY_F6;
        return true;
    case 18U:
        *out_code = KEY_F7;
        return true;
    case 19U:
        *out_code = KEY_F8;
        return true;
    case 20U:
        *out_code = KEY_F9;
        return true;
    case 21U:
        *out_code = KEY_F10;
        return true;
    case 23U:
        *out_code = KEY_F11;
        return true;
    case 24U:
        *out_code = KEY_F12;
        return true;
    default:
        return false;
    }
}

/**
 * map a CSI or SS3 final byte to a special KeyCode and any implied modifiers.
 *
 * @param final terminating ASCII byte of the escape sequence
 * @param out_code non-null output receiving the mapped key code
 * @param out_extra_mods non-null output receiving implied modifier flags
 * @return true when final mapped to a known key
 */
[[nodiscard]] static bool map_csi_final_key(u8 final, KeyCode* out_code, u8* out_extra_mods) {
    *out_extra_mods = 0;
    switch (final) {
    case 'A':
        *out_code = KEY_UP;
        return true;
    case 'B':
        *out_code = KEY_DOWN;
        return true;
    case 'C':
        *out_code = KEY_RIGHT;
        return true;
    case 'D':
        *out_code = KEY_LEFT;
        return true;
    case 'H':
        *out_code = KEY_HOME;
        return true;
    case 'F':
        *out_code = KEY_END;
        return true;
    case 'P':
        *out_code = KEY_F1;
        return true;
    case 'Q':
        *out_code = KEY_F2;
        return true;
    case 'R':
        *out_code = KEY_F3;
        return true;
    case 'S':
        *out_code = KEY_F4;
        return true;
    case 'Z':
        *out_code = KEY_TAB;
        *out_extra_mods = KEY_MOD_SHIFT;
        return true;
    default:
        return false;
    }
}

/**
 * parse CSI prefix, intermediates, parameters, and sub-parameters into a CsiSequence.
 *
 * @param body bytes strictly between ESC [ and the final byte
 * @param final terminating CSI byte
 * @param out non-null output sequence structure
 */
static void parse_csi_fields(ByteSlice body, u8 final, CsiSequence* out) {
    *out = (CsiSequence){ .final = final };
    u64 index = 0;
    if (index < body.len) {
        u8 prefix = body.ptr[index];
        if (prefix >= '<' && prefix <= '?') {
            out->prefix = prefix;
            index += 1ULL;
        }
    }
    u64 param_end = body.len;
    while (param_end > index) {
        u8 ch = body.ptr[param_end - 1ULL];
        if (ch < 0x20U || ch > 0x2FU) {
            break;
        }
        out->intermediate = ch;
        param_end -= 1ULL;
    }
    if (index >= param_end) {
        return;
    }
    out->param_count = 1U;
    out->sub_count[0] = 1U;
    while (index < param_end) {
        u8 ch = body.ptr[index];
        if (ch >= '0' && ch <= '9') {
            u8 param_idx = narrow_u8(static_cast(u32, out->param_count) - 1U);
            u8 sub_idx = narrow_u8(static_cast(u32, out->sub_count[param_idx]) - 1U);
            u32 current = out->params[param_idx][sub_idx];
            u32 digit = static_cast(u32, ch - '0');
            if (current <= (UINT32_MAX - digit) / 10U) {
                out->params[param_idx][sub_idx] = current * 10U + digit;
            }
        } else if (ch == ':') {
            u8 param_idx = narrow_u8(static_cast(u32, out->param_count) - 1U);
            if (out->sub_count[param_idx] < 4U) {
                out->sub_count[param_idx] += 1U;
            }
        } else if (ch == ';') {
            if (out->param_count < 8U) {
                out->param_count += 1U;
                out->sub_count[out->param_count - 1U] = 1U;
            }
        } else {
            out->stray = true;
        }
        index += 1ULL;
    }
}

/**
 * extract the event type sub-parameter from a CSI key sequence, defaulting to press.
 *
 * @param sequence parsed CSI sequence
 * @return kitty event type (1 press, 2 repeat, 3 release)
 */
[[nodiscard]] static u32 csi_event_type(const CsiSequence* sequence) {
    if (sequence->param_count > 1U && sequence->sub_count[1] > 1U) {
        return sequence->params[1][1];
    }
    return 1U;
}

/**
 * validate the shape and final byte of a parsed SGR mouse CSI sequence.
 *
 * @param sequence parsed CSI sequence with prefix '<'
 * @return true when parameter counts and final byte match SGR mouse syntax
 */
[[nodiscard]] static bool sgr_header_valid(const CsiSequence* sequence) {
    if (sequence->stray || sequence->param_count != 3U) {
        return false;
    }
    if (sequence->sub_count[0] != 1U || sequence->sub_count[1] != 1U) {
        return false;
    }
    if (sequence->sub_count[2] != 1U) {
        return false;
    }
    return sequence->final == 'M' || sequence->final == 'm';
}

/**
 * validate the numeric code and 1-based coordinates of an SGR mouse event.
 *
 * @param code raw SGR button and modifier bitfield
 * @param column 1-based mouse column coordinate
 * @param row 1-based mouse row coordinate
 * @return true when code and coordinates lie within supported bounds
 */
[[nodiscard]] static bool sgr_coords_valid(u32 code, u32 column, u32 row) {
    if (column < 1U || row < 1U) {
        return false;
    }
    if (column > MOUSE_COORD_MAX + 1U || row > MOUSE_COORD_MAX + 1U) {
        return false;
    }
    if (code > SGR_KNOWN_BITS) {
        return false;
    }
    return (code & SGR_EXTRA_BUTTONS) == 0U;
}

/**
 * decode an SGR mouse report (CSI < button ; column ; row M/m) into an InputEvent.
 *
 * @param sequence parsed CSI sequence with prefix '<'
 * @param out_event non-null output receiving the decoded mouse event
 * @return true when the report is valid and tracked, false to drop it
 */
[[nodiscard]] static bool decode_sgr_mouse(const CsiSequence* sequence, InputEvent* out_event) {
    if (!sgr_header_valid(sequence)) {
        return false;
    }
    u32 code = sequence->params[0][0];
    u32 column = sequence->params[1][0];
    u32 row = sequence->params[2][0];
    if (!sgr_coords_valid(code, column, row)) {
        return false;
    }
    u8 mods = 0U;
    if ((code & SGR_SHIFT) != 0U) {
        mods |= KEY_MOD_SHIFT;
    }
    if ((code & SGR_ALT) != 0U) {
        mods |= KEY_MOD_ALT;
    }
    if ((code & SGR_CTRL) != 0U) {
        mods |= KEY_MOD_CTRL;
    }
    InputMouseEvent mouse = {
        .mods = mods,
        .column = column - 1U,
        .row = row - 1U,
    };
    u32 low = code & SGR_BUTTON_MASK;
    if ((code & SGR_WHEEL) != 0U) {
        if (sequence->final == 'm') {
            return false;
        }
        static const MouseAction WHEEL_ACTIONS[4] = {
            MOUSE_WHEEL_UP,
            MOUSE_WHEEL_DOWN,
            MOUSE_WHEEL_LEFT,
            MOUSE_WHEEL_RIGHT,
        };
        mouse.action = WHEEL_ACTIONS[low];
        mouse.button = MOUSE_BUTTON_NONE;
        *out_event = (InputEvent){ .kind = INPUT_EVENT_MOUSE, .as.mouse = mouse };
        return true;
    }
    mouse.button = static_cast(MouseButton, low);
    if (low == 3U) {
        mouse.button = MOUSE_BUTTON_NONE;
    }
    if ((code & SGR_MOTION) != 0U) {
        mouse.action = MOUSE_DRAG;
        if (low == 3U) {
            mouse.action = MOUSE_MOVE;
        }
    } else if (sequence->final == 'm') {
        mouse.action = MOUSE_RELEASE;
    } else if (low == 3U) {
        return false;
    } else {
        mouse.action = MOUSE_PRESS;
    }
    *out_event = (InputEvent){ .kind = INPUT_EVENT_MOUSE, .as.mouse = mouse };
    return true;
}

/**
 * dispatch private CSI terminal replies (kitty caps, DA1, DEC mode report).
 *
 * @param sequence parsed CSI sequence with non-zero prefix or intermediate
 * @param out_event non-null output receiving any emitted reply event
 * @return true when an event was emitted
 */
[[nodiscard]] static bool dispatch_private_csi(const CsiSequence* sequence, InputEvent* out_event) {
    if (sequence->prefix == '<' && sequence->intermediate == 0U) {
        return decode_sgr_mouse(sequence, out_event);
    }
    if (sequence->prefix != '?') {
        return false;
    }
    if (sequence->intermediate == 0U && sequence->final == 'u') {
        u32 flags = 0U;
        if (sequence->param_count > 0U) {
            flags = sequence->params[0][0];
        }
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_KITTY_CAPS,
            .as.kitty = { .flags = flags },
        };
        return true;
    }
    if (sequence->intermediate == 0U && sequence->final == 'c') {
        *out_event = (InputEvent){ .kind = INPUT_EVENT_DA1 };
        return true;
    }
    if (sequence->intermediate == '$' && sequence->final == 'y') {
        u32 mode_number = 0U;
        if (sequence->param_count > 0U) {
            mode_number = sequence->params[0][0];
        }
        u32 value = 0U;
        if (sequence->param_count > 1U) {
            value = sequence->params[1][0];
        }
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_DEC_MODE_REPORT,
            .as.dec_mode = {
                .mode_number = mode_number,
                .mode_value = narrow_u8(min_u32(value, 255U)),
            },
        };
        return true;
    }
    return false;
}

/**
 * dispatch a parsed CSI sequence to key, mouse, paste, or reply event decoders.
 *
 * @param parser non-null input parser handle
 * @param sequence parsed CSI sequence
 * @param out_event non-null output receiving any emitted event
 * @return true when an event was emitted
 */
[[nodiscard]] static bool dispatch_csi(
    InputParser* parser,
    const CsiSequence* sequence,
    InputEvent* out_event
) {
    if (sequence->prefix != 0U || sequence->intermediate != 0U) {
        return dispatch_private_csi(sequence, out_event);
    }
    if (sequence->final == 'R' && sequence->param_count >= 2U) {
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_CURSOR_POS,
            .as.cursor = {
                .row = sequence->params[0][0],
                .column = sequence->params[1][0],
            },
        };
        return true;
    }
    u32 raw_mods = 1U;
    if (sequence->param_count > 1U) {
        raw_mods = sequence->params[1][0];
    }
    if (csi_event_type(sequence) == 3U && sequence->final != '~') {
        return false;
    }
    if (sequence->final == 'u') {
        u32 key = 0U;
        if (sequence->param_count > 0U) {
            key = sequence->params[0][0];
        }
        if (key == 0U) {
            return false;
        }
        KeyCode code = KEY_CODEPOINT;
        if (map_kitty_codepoint(key, &code)) {
            *out_event = make_key_event(code, 0U, decode_csi_mods(raw_mods));
            return true;
        }
        *out_event = make_key_event(KEY_CODEPOINT, key, decode_csi_mods(raw_mods));
        return true;
    }
    if (sequence->final == '~') {
        u32 number = 0U;
        if (sequence->param_count > 0U) {
            number = sequence->params[0][0];
        }
        if (number == 200U) {
            parser->in_paste = true;
            *out_event = (InputEvent){ .kind = INPUT_EVENT_PASTE_START };
            return true;
        }
        if (number == 201U || csi_event_type(sequence) == 3U) {
            return false;
        }
        KeyCode code = KEY_CODEPOINT;
        if (map_tilde_code(number, &code)) {
            *out_event = make_key_event(code, 0U, decode_csi_mods(raw_mods));
            return true;
        }
        return false;
    }
    KeyCode code = KEY_CODEPOINT;
    u8 extra_mods = 0U;
    if (map_csi_final_key(sequence->final, &code, &extra_mods)) {
        u8 combined_mods =
            narrow_u8(static_cast(u32, decode_csi_mods(raw_mods)) | static_cast(u32, extra_mods));
        *out_event = make_key_event(code, 0U, combined_mods);
        return true;
    }
    return false;
}

/**
 * copy a paste chunk into the parser payload buffer and build its event.
 *
 * @param parser non-null input parser handle
 * @param chunk byte slice to emit as a paste chunk
 * @param out_event non-null output receiving the paste chunk event
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] static ExecStatus emit_paste_chunk(
    InputParser* parser,
    ByteSlice chunk,
    InputEvent* out_event
) {
    byte_buffer_clear(parser->payload);
    TRY(byte_buffer_append(parser->payload, chunk));
    parser->position += chunk.len;
    compact_if_needed(parser);
    *out_event = (InputEvent){
        .kind = INPUT_EVENT_PASTE_CHUNK,
        .as.data = { .bytes = byte_buffer_slice(parser->payload) },
    };
    return STATUS_OK;
}

/**
 * consume buffered bytes while inside bracketed paste mode.
 *
 * @param parser non-null input parser handle
 * @param out_event non-null output receiving paste chunk or paste end event
 * @param out_has_event non-null flag set when an event was produced
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on payload failure
 */
[[nodiscard]] static ExecStatus handle_paste_next(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
) {
    ByteSlice remaining = unread_slice(parser);
    if (remaining.len == 0) {
        compact_if_needed(parser);
        *out_has_event = false;
        return STATUS_OK;
    }
    u64 esc_index = 0;
    if (!slice_find_byte(remaining, 0x1BU, &esc_index)) {
        TRY(emit_paste_chunk(parser, remaining, out_event));
        *out_has_event = true;
        return STATUS_OK;
    }
    if (esc_index > 0) {
        TRY(emit_paste_chunk(parser, slice_take(remaining, esc_index), out_event));
        *out_has_event = true;
        return STATUS_OK;
    }
    u64 match_len = min_u64(remaining.len, 6ULL);
    bool prefix_matches = true;
    for (u64 index = 0; index < match_len; index += 1ULL) {
        if (remaining.ptr[index] != PASTE_END_SEQ[index]) {
            prefix_matches = false;
            break;
        }
    }
    if (prefix_matches) {
        if (remaining.len < 6ULL) {
            *out_has_event = false;
            return STATUS_OK;
        }
        parser->position += 6ULL;
        parser->in_paste = false;
        compact_if_needed(parser);
        *out_event = (InputEvent){ .kind = INPUT_EVENT_PASTE_END };
        *out_has_event = true;
        return STATUS_OK;
    }
    u64 chunk_len = 1ULL;
    while (chunk_len < remaining.len && remaining.ptr[chunk_len] != 0x1BU) {
        chunk_len += 1ULL;
    }
    TRY(emit_paste_chunk(parser, slice_take(remaining, chunk_len), out_event));
    *out_has_event = true;
    return STATUS_OK;
}

/**
 * find the end offset and terminator length of an OSC sequence starting with ESC ].
 *
 * @param remaining unread bytes starting at ESC ]
 * @param out_body_end non-null output receiving the index of the terminator byte
 * @param out_term_len non-null output receiving terminator length (1 for BEL, 2 for ST)
 * @param out_need_more non-null flag set when the terminator has not yet arrived
 * @return true when a complete or abortable sequence was located
 */
[[nodiscard]] static bool scan_osc_terminator(
    ByteSlice remaining,
    u64* out_body_end,
    u64* out_term_len,
    bool* out_need_more
) {
    *out_term_len = 0;
    *out_need_more = false;
    u64 index = 2ULL;
    while (index < remaining.len && index < INPUT_MAX_OSC_LEN) {
        if (remaining.ptr[index] == 0x07U) {
            *out_body_end = index;
            *out_term_len = 1ULL;
            return true;
        }
        if (remaining.ptr[index] == 0x1BU) {
            if (index + 1ULL >= remaining.len) {
                *out_need_more = true;
                return false;
            }
            *out_body_end = index;
            *out_term_len = 0ULL;
            if (remaining.ptr[index + 1ULL] == '\\') {
                *out_term_len = 2ULL;
            }
            return true;
        }
        index += 1ULL;
    }
    if (index >= INPUT_MAX_OSC_LEN) {
        *out_body_end = 2ULL;
        *out_term_len = 0ULL;
        return true;
    }
    *out_need_more = true;
    return false;
}

/**
 * parse an OSC sequence starting at the parser position and decode OSC 52 payloads.
 *
 * @param parser non-null input parser handle
 * @param remaining unread bytes starting at ESC ]
 * @param out_result non-null output describing consumed length and any emitted event
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on payload growth failure
 */
[[nodiscard]] static ExecStatus handle_osc_sequence(
    InputParser* parser,
    ByteSlice remaining,
    DecodeResult* out_result
) {
    *out_result = (DecodeResult){ 0 };
    u64 body_end = 0;
    u64 term_len = 0;
    bool need_more = false;
    if (!scan_osc_terminator(remaining, &body_end, &term_len, &need_more)) {
        out_result->need_more = need_more;
        return STATUS_OK;
    }
    out_result->consumed = body_end + term_len;
    if (term_len == 0) {
        return STATUS_OK;
    }
    ByteSlice body = slice_from_parts(remaining.ptr + 2ULL, body_end - 2ULL);
    if (!slice_starts_with(body, SLICE_LIT("52;"))) {
        return STATUS_OK;
    }
    ByteSlice rest = slice_drop(body, 3ULL);
    u64 separator = 0;
    if (!slice_find_byte(rest, ';', &separator)) {
        return STATUS_OK;
    }
    ByteSlice encoded = slice_drop(rest, separator + 1ULL);
    if (slice_eq(encoded, SLICE_LIT("?"))) {
        return STATUS_OK;
    }
    ExecStatus status = base64_decode(encoded, parser->payload);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    if (status == STATUS_OK) {
        out_result->event = (InputEvent){
            .kind = INPUT_EVENT_OSC52_CLIPBOARD,
            .as.data = { .bytes = byte_buffer_slice(parser->payload) },
        };
        out_result->valid = true;
    }
    return STATUS_OK;
}

/**
 * parse a CSI sequence starting at ESC [ and optionally emit an event.
 *
 * @param parser non-null input parser handle
 * @param remaining unread bytes starting at ESC [
 * @param out_result non-null output describing completion and emitted event
 */
static void handle_csi_sequence(
    InputParser* parser,
    ByteSlice remaining,
    DecodeResult* out_result
) {
    *out_result = (DecodeResult){ 0 };
    u64 index = 2ULL;
    while (index < remaining.len && index < INPUT_MAX_CSI_LEN) {
        u8 ch = remaining.ptr[index];
        if (ch >= 0x40U && ch <= 0x7EU) {
            CsiSequence sequence = { 0 };
            parse_csi_fields(slice_from_parts(remaining.ptr + 2ULL, index - 2ULL), ch, &sequence);
            parser->position += index + 1ULL;
            compact_if_needed(parser);
            out_result->valid = dispatch_csi(parser, &sequence, &out_result->event);
            return;
        }
        if (ch < 0x20U || ch >= 0x7FU) {
            parser->position += index;
            compact_if_needed(parser);
            return;
        }
        index += 1ULL;
    }
    if (index >= INPUT_MAX_CSI_LEN) {
        parser->position += 2ULL;
        compact_if_needed(parser);
        return;
    }
    out_result->need_more = true;
}

/**
 * parse one escape-prefixed input sequence (CSI, SS3, OSC, double ESC, or Alt key).
 *
 * @param parser non-null input parser handle
 * @param remaining unread bytes starting with ESC
 * @param out_result non-null output describing progress and any emitted event
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on payload failure
 */
[[nodiscard]] static ExecStatus handle_escape_sequence(
    InputParser* parser,
    ByteSlice remaining,
    DecodeResult* out_result
) {
    *out_result = (DecodeResult){ 0 };
    if (remaining.len == 1ULL) {
        out_result->need_more = true;
        return STATUS_OK;
    }
    if (remaining.ptr[1] == '[') {
        handle_csi_sequence(parser, remaining, out_result);
        return STATUS_OK;
    }
    if (remaining.ptr[1] == 'O') {
        if (remaining.len < 3ULL) {
            out_result->need_more = true;
            return STATUS_OK;
        }
        u8 final = remaining.ptr[2];
        parser->position += 3ULL;
        compact_if_needed(parser);
        KeyCode code = KEY_CODEPOINT;
        u8 extra_mods = 0U;
        if (map_csi_final_key(final, &code, &extra_mods) && final != 'Z') {
            out_result->event = make_key_event(code, 0U, extra_mods);
            out_result->valid = true;
        }
        return STATUS_OK;
    }
    if (remaining.ptr[1] == ']') {
        TRY(handle_osc_sequence(parser, remaining, out_result));
        if (!out_result->need_more) {
            parser->position += out_result->consumed;
            compact_if_needed(parser);
        }
        return STATUS_OK;
    }
    if (remaining.ptr[1] == 0x1BU) {
        parser->position += 1ULL;
        compact_if_needed(parser);
        out_result->event = make_key_event(KEY_ESC, 0U, 0U);
        out_result->valid = true;
        return STATUS_OK;
    }
    decode_non_esc_key(slice_drop(remaining, 1ULL), out_result);
    if (out_result->need_more) {
        return STATUS_OK;
    }
    parser->position += 1ULL + out_result->consumed;
    compact_if_needed(parser);
    if (out_result->valid) {
        out_result->event.as.key.mods |= KEY_MOD_ALT;
    }
    return STATUS_OK;
}

/**
 * allocate an incremental terminal input parser backed by the given allocator.
 *
 * @param allocator valid allocator owning the parser handle and its internal buffers
 * @param out_parser non-null output receiving the created parser handle
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * or STATUS_ERR_OOM on allocation failure
 */
[[nodiscard]] ExecStatus input_parser_create(Allocator allocator, InputParser** out_parser) {
    if (out_parser == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_parser = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }

    InputParser* parser = nullptr;
    TRY(allocator_new(allocator, InputParser, &parser));
    parser->allocator = allocator;

    ExecStatus status = byte_buffer_create(allocator, 0, &parser->buffer);
    TRY_CLEANUP(status);
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &parser->payload));

    *out_parser = parser;
    return STATUS_OK;

cleanup:
    input_parser_destroy(parser);
    return status;
}

/**
 * release an input parser and its internal buffers.
 *
 * @param parser parser handle to destroy, or null for a no-op
 */
void input_parser_destroy(InputParser* parser) {
    if (parser == nullptr) {
        return;
    }
    Allocator allocator = parser->allocator;
    byte_buffer_destroy(parser->payload);
    byte_buffer_destroy(parser->buffer);
    allocator_delete(allocator, InputParser, parser);
}

/**
 * append raw bytes read from the terminal into the parser buffer.
 *
 * @param parser non-null parser handle
 * @param bytes byte slice read from the terminal stream
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad arguments,
 * STATUS_ERR_OVERFLOW on length overflow, or STATUS_ERR_OOM on growth failure
 */
[[nodiscard]] ExecStatus input_parser_push(InputParser* parser, ByteSlice bytes) {
    if (parser == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (bytes.ptr == nullptr && bytes.len != 0) {
        return STATUS_ERR_INVALID;
    }
    compact_if_needed(parser);
    return byte_buffer_append(parser->buffer, bytes);
}

/**
 * decode the next complete event from buffered input bytes.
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
) {
    if (parser == nullptr || out_event == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (out_has_event == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_has_event = false;

    for (;;) {
        if (parser->in_paste) {
            return handle_paste_next(parser, out_event, out_has_event);
        }
        ByteSlice remaining = unread_slice(parser);
        if (remaining.len == 0) {
            compact_if_needed(parser);
            return STATUS_OK;
        }
        DecodeResult result = { 0 };
        if (remaining.ptr[0] != 0x1BU) {
            decode_non_esc_key(remaining, &result);
            if (result.need_more) {
                return STATUS_OK;
            }
            parser->position += result.consumed;
            compact_if_needed(parser);
        } else {
            TRY(handle_escape_sequence(parser, remaining, &result));
            if (result.need_more) {
                return STATUS_OK;
            }
        }
        if (result.valid) {
            *out_event = result.event;
            *out_has_event = true;
            return STATUS_OK;
        }
    }
}

/**
 * report whether the parser holds a lone pending escape byte awaiting disambiguation.
 *
 * @param parser non-null parser handle
 * @return true when not inside bracketed paste and exactly one escape byte remains
 */
[[nodiscard]] bool input_parser_pending_esc(const InputParser* parser) {
    assert(parser != nullptr);
    if (parser->in_paste) {
        return false;
    }
    ByteSlice remaining = unread_slice(parser);
    return remaining.len == 1ULL && remaining.ptr[0] == 0x1BU;
}

/**
 * emit a standalone escape key event when a lone escape byte has timed out.
 *
 * @param parser non-null parser handle
 * @param out_event non-null output receiving the escape key event when emitted
 * @param out_has_event non-null flag set to true when an escape key event was emitted
 * @return execution status; STATUS_OK on success or STATUS_ERR_INVALID for null arguments
 */
[[nodiscard]] ExecStatus input_parser_flush_esc(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
) {
    if (parser == nullptr || out_event == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (out_has_event == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_has_event = false;
    if (!input_parser_pending_esc(parser)) {
        return STATUS_OK;
    }
    parser->position += 1ULL;
    compact_if_needed(parser);
    *out_event = make_key_event(KEY_ESC, 0U, 0U);
    *out_has_event = true;
    return STATUS_OK;
}
