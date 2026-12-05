#include "term/input.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/osc52.h"
#include "text/utf8.h"

#include <assert.h>

constexpr uint64_t INPUT_COMPACT_THRESHOLD = 4096ULL;
constexpr uint64_t INPUT_MAX_CSI_LEN = 256ULL;
constexpr uint64_t INPUT_MAX_OSC_LEN = 1048576ULL;
constexpr uint8_t PASTE_END_SEQ[6] = { 0x1BU, '[', '2', '0', '1', '~' };

typedef struct {
    uint8_t prefix;
    uint8_t intermediate;
    uint8_t final;
    uint8_t param_count;
    bool stray;
    uint8_t sub_count[8];
    uint32_t params[8][4];
} CsiSeq;

static void compact_if_needed(InputParser* parser) {
    if (parser->pos == parser->buf.len) {
        parser->pos = 0;
        parser->buf.len = 0;
        return;
    }
    if (parser->pos >= INPUT_COMPACT_THRESHOLD) {
        uint64_t rem = parser->buf.len - parser->pos;
        core_memmove(parser->buf.data, parser->buf.data + parser->pos, rem);
        parser->buf.len = rem;
        parser->pos = 0;
    }
}

static InputEvent make_key_event(KeyCode code, uint32_t cp, uint8_t mods) {
    return (InputEvent){
        .kind = INPUT_EVENT_KEY,
        .code = code,
        .mods = mods,
        .codepoint = cp,
    };
}

static uint8_t decode_csi_mods(uint32_t mods_raw) {
    if (mods_raw <= 1U) {
        return 0;
    }
    return u8_from_u32((mods_raw - 1U) & 0x0FU);
}

static bool is_valid_utf8_prefix_len(const uint8_t* p, uint64_t avail, uint8_t* out_need) {
    uint8_t b0 = p[0];
    uint8_t need = 0;
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        need = 2U;
    } else if (b0 >= 0xE0U && b0 <= 0xEFU) {
        need = 3U;
    } else if (b0 >= 0xF0U && b0 <= 0xF4U) {
        need = 4U;
    } else {
        return false;
    }
    *out_need = need;
    if (avail >= need) {
        return false;
    }
    if (avail >= 2ULL) {
        uint8_t b1 = p[1];
        if (b0 == 0xE0U && (b1 < 0xA0U || b1 > 0xBFU)) {
            return false;
        }
        if (b0 == 0xEDU && (b1 < 0x80U || b1 > 0x9FU)) {
            return false;
        }
        if (b0 == 0xF0U && (b1 < 0x90U || b1 > 0xBFU)) {
            return false;
        }
        if (b0 == 0xF4U && (b1 < 0x80U || b1 > 0x8FU)) {
            return false;
        }
        if ((b1 & 0xC0U) != 0x80U) {
            return false;
        }
    }
    if (avail >= 3ULL && (p[2] & 0xC0U) != 0x80U) {
        return false;
    }
    return true;
}

static bool decode_single_non_esc_key(
    const uint8_t* p,
    uint64_t avail,
    uint64_t* out_consumed,
    InputEvent* out_event,
    bool* out_valid,
    bool* out_need_more
) {
    *out_valid = false;
    *out_need_more = false;
    uint8_t b = p[0];
    if (b == 0x00U) {
        *out_consumed = 1ULL;
        *out_event = make_key_event(KEY_CODEPOINT, ' ', KEY_MOD_CTRL);
        *out_valid = true;
        return true;
    }
    if (b == 0x09U) {
        *out_consumed = 1ULL;
        *out_event = make_key_event(KEY_TAB, 0, 0);
        *out_valid = true;
        return true;
    }
    if (b == 0x0DU || b == 0x0AU) {
        *out_consumed = 1ULL;
        *out_event = make_key_event(KEY_ENTER, 0, 0);
        *out_valid = true;
        return true;
    }
    if (b == 0x7FU || b == 0x08U) {
        *out_consumed = 1ULL;
        *out_event = make_key_event(KEY_BACKSPACE, 0, 0);
        *out_valid = true;
        return true;
    }
    if (b >= 0x01U && b <= 0x1AU) {
        *out_consumed = 1ULL;
        *out_event = make_key_event(KEY_CODEPOINT, (uint32_t)('a' + (b - 1U)), KEY_MOD_CTRL);
        *out_valid = true;
        return true;
    }
    if (b >= 0x20U && b <= 0x7EU) {
        *out_consumed = 1ULL;
        *out_event = make_key_event(KEY_CODEPOINT, (uint32_t)b, 0);
        *out_valid = true;
        return true;
    }
    uint8_t need = 0;
    if (is_valid_utf8_prefix_len(p, avail, &need)) {
        *out_need_more = true;
        return false;
    }
    TextToken tok = { 0 };
    if (utf8_decode_next(slice_from_parts(p, avail), 0, &tok)) {
        *out_consumed = tok.byte_len;
        if (!tok.is_raw_byte) {
            *out_event = make_key_event(KEY_CODEPOINT, tok.codepoint, 0);
            *out_valid = true;
        }
        return true;
    }
    *out_consumed = 1ULL;
    return true;
}

static bool map_kitty_codepoint(uint32_t key, KeyCode* out_code) {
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
        *out_code = (KeyCode)(KEY_F1 + (key - 57364U));
        return true;
    }
    return false;
}

static bool map_tilde_code(uint32_t num, KeyCode* out_code) {
    switch (num) {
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

static bool map_csi_final_key(uint8_t final, KeyCode* out_code, uint8_t* out_extra_mods) {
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

static void parse_csi_fields(const uint8_t* body, uint64_t body_len, uint8_t final, CsiSeq* out) {
    *out = (CsiSeq){ .final = final };
    uint64_t i = 0;
    if (i < body_len && (body[i] >= '<' && body[i] <= '?')) {
        out->prefix = body[i];
        i += 1ULL;
    }
    uint64_t param_end = body_len;
    while (param_end > i && body[param_end - 1ULL] >= 0x20U && body[param_end - 1ULL] <= 0x2FU) {
        out->intermediate = body[param_end - 1ULL];
        param_end -= 1ULL;
    }
    if (i >= param_end) {
        return;
    }
    out->param_count = 1U;
    out->sub_count[0] = 1U;
    while (i < param_end) {
        uint8_t ch = body[i];
        if (ch >= '0' && ch <= '9') {
            uint8_t pi = u8_from_u32((uint32_t)out->param_count - 1U);
            uint8_t si = u8_from_u32((uint32_t)out->sub_count[pi] - 1U);
            uint32_t cur = out->params[pi][si];
            uint32_t digit = (uint32_t)(ch - '0');
            if (cur <= (UINT32_MAX - digit) / 10U) {
                out->params[pi][si] = cur * 10U + digit;
            }
        } else if (ch == ':') {
            uint8_t pi = u8_from_u32((uint32_t)out->param_count - 1U);
            if (out->sub_count[pi] < 4U) {
                out->sub_count[pi] += 1U;
            }
        } else if (ch == ';') {
            if (out->param_count < 8U) {
                out->param_count += 1U;
                out->sub_count[out->param_count - 1U] = 1U;
            }
        } else {
            out->stray = true;
        }
        i += 1ULL;
    }
}

constexpr uint32_t SGR_BUTTON_MASK = 3U;
constexpr uint32_t SGR_SHIFT = 4U;
constexpr uint32_t SGR_ALT = 8U;
constexpr uint32_t SGR_CTRL = 16U;
constexpr uint32_t SGR_MOTION = 32U;
constexpr uint32_t SGR_WHEEL = 64U;
constexpr uint32_t SGR_EXTRA_BUTTONS = 128U;
constexpr uint32_t SGR_KNOWN_BITS = 255U;

static bool decode_sgr_mouse(const CsiSeq* seq, InputEvent* out_event) {
    if (seq->stray || seq->param_count != 3U || seq->sub_count[0] != 1U || seq->sub_count[1] != 1U
        || seq->sub_count[2] != 1U || (seq->final != 'M' && seq->final != 'm')) {
        return false;
    }
    uint32_t code = seq->params[0][0];
    uint32_t col = seq->params[1][0];
    uint32_t row = seq->params[2][0];
    if (col < 1U || row < 1U || col > MOUSE_COORD_MAX + 1U || row > MOUSE_COORD_MAX + 1U
        || code > SGR_KNOWN_BITS || (code & SGR_EXTRA_BUTTONS) != 0) {
        return false;
    }
    uint8_t mods = 0;
    mods |= (code & SGR_SHIFT) != 0 ? KEY_MOD_SHIFT : 0U;
    mods |= (code & SGR_ALT) != 0 ? KEY_MOD_ALT : 0U;
    mods |= (code & SGR_CTRL) != 0 ? KEY_MOD_CTRL : 0U;
    InputEvent ev = {
        .kind = INPUT_EVENT_MOUSE,
        .mods = mods,
        .param_a = col - 1U,
        .param_b = row - 1U,
    };
    uint32_t low = code & SGR_BUTTON_MASK;
    if ((code & SGR_WHEEL) != 0) {
        if (seq->final == 'm') {
            return false;
        }
        static const MouseAction WHEEL[] = {
            MOUSE_WHEEL_UP, MOUSE_WHEEL_DOWN, MOUSE_WHEEL_LEFT, MOUSE_WHEEL_RIGHT,
        };
        ev.mouse_action = WHEEL[low];
        ev.mouse_button = MOUSE_BUTTON_NONE;
        *out_event = ev;
        return true;
    }
    ev.mouse_button = low == 3U ? MOUSE_BUTTON_NONE : (MouseButton)low;
    if ((code & SGR_MOTION) != 0) {
        ev.mouse_action = low == 3U ? MOUSE_MOVE : MOUSE_DRAG;
    } else if (seq->final == 'm') {
        ev.mouse_action = MOUSE_RELEASE;
    } else if (low == 3U) {
        return false;
    } else {
        ev.mouse_action = MOUSE_PRESS;
    }
    *out_event = ev;
    return true;
}

static bool dispatch_csi(
    InputParser* parser,
    const CsiSeq* seq,
    InputEvent* out_event
) {
    if (seq->prefix == '<' && seq->intermediate == 0) {
        return decode_sgr_mouse(seq, out_event);
    }
    if (seq->prefix == '?' && seq->intermediate == 0 && seq->final == 'u') {
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_KITTY_CAPS,
            .param_a = seq->param_count > 0 ? seq->params[0][0] : 0U,
        };
        return true;
    }
    if (seq->prefix == '?' && seq->intermediate == 0 && seq->final == 'c') {
        *out_event = (InputEvent){ .kind = INPUT_EVENT_DA1 };
        return true;
    }
    if (seq->prefix == '?' && seq->intermediate == '$' && seq->final == 'y') {
        uint32_t mode = seq->param_count > 0 ? seq->params[0][0] : 0U;
        uint32_t val = seq->param_count > 1 ? seq->params[1][0] : 0U;
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_DEC_MODE_REPORT,
            .mode_value = u8_from_u32(min_u32(val, 255U)),
            .param_a = mode,
        };
        return true;
    }
    if (seq->prefix != 0 || seq->intermediate != 0) {
        return false;
    }
    if (seq->final == 'R' && seq->param_count >= 2U) {
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_CURSOR_POS,
            .param_a = seq->params[0][0],
            .param_b = seq->params[1][0],
        };
        return true;
    }
    if (seq->final == 'u') {
        uint32_t key = seq->param_count > 0 ? seq->params[0][0] : 0U;
        uint32_t mods_raw = seq->param_count > 1 ? seq->params[1][0] : 1U;
        uint32_t ev_type = (seq->param_count > 1 && seq->sub_count[1] > 1)
            ? seq->params[1][1]
            : 1U;
        if (ev_type == 3U || key == 0U) {
            return false;
        }
        uint8_t mods = decode_csi_mods(mods_raw);
        KeyCode kc = KEY_CODEPOINT;
        if (map_kitty_codepoint(key, &kc)) {
            *out_event = make_key_event(kc, 0U, mods);
            return true;
        }
        *out_event = make_key_event(KEY_CODEPOINT, key, mods);
        return true;
    }
    if (seq->final == '~') {
        uint32_t num = seq->param_count > 0 ? seq->params[0][0] : 0U;
        if (num == 200U) {
            parser->in_paste = true;
            *out_event = (InputEvent){ .kind = INPUT_EVENT_PASTE_START };
            return true;
        }
        if (num == 201U) {
            return false;
        }
        uint32_t mods_raw = seq->param_count > 1 ? seq->params[1][0] : 1U;
        uint32_t ev_type = (seq->param_count > 1 && seq->sub_count[1] > 1)
            ? seq->params[1][1]
            : 1U;
        if (ev_type == 3U) {
            return false;
        }
        KeyCode kc = KEY_CODEPOINT;
        if (map_tilde_code(num, &kc)) {
            *out_event = make_key_event(kc, 0U, decode_csi_mods(mods_raw));
            return true;
        }
        return false;
    }
    KeyCode kc = KEY_CODEPOINT;
    uint8_t extra_mods = 0;
    if (map_csi_final_key(seq->final, &kc, &extra_mods)) {
        uint32_t mods_raw = seq->param_count > 1 ? seq->params[1][0] : 1U;
        uint32_t ev_type = (seq->param_count > 1 && seq->sub_count[1] > 1)
            ? seq->params[1][1]
            : 1U;
        if (ev_type == 3U) {
            return false;
        }
        *out_event = make_key_event(
            kc,
            0U,
            u8_from_u32((uint32_t)decode_csi_mods(mods_raw) | (uint32_t)extra_mods)
        );
        return true;
    }
    return false;
}

static bool handle_paste_next(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
) {
    uint64_t avail = parser->buf.len - parser->pos;
    if (avail == 0) {
        compact_if_needed(parser);
        *out_has_event = false;
        return true;
    }
    const uint8_t* p = parser->buf.data + parser->pos;
    ByteSlice rem = slice_from_parts(p, avail);
    uint64_t esc_idx = 0;
    if (!slice_find_byte(rem, 0x1BU, &esc_idx)) {
        parser->payload.len = 0;
        if (heap_buf_append(&parser->payload, p, avail) != STATUS_OK) {
            return false;
        }
        parser->pos += avail;
        compact_if_needed(parser);
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_PASTE_CHUNK,
            .data = slice_from_parts(parser->payload.data, parser->payload.len),
        };
        *out_has_event = true;
        return true;
    }
    if (esc_idx > 0) {
        parser->payload.len = 0;
        if (heap_buf_append(&parser->payload, p, esc_idx) != STATUS_OK) {
            return false;
        }
        parser->pos += esc_idx;
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_PASTE_CHUNK,
            .data = slice_from_parts(parser->payload.data, parser->payload.len),
        };
        *out_has_event = true;
        return true;
    }

    uint64_t match_len = min_u64(avail, 6ULL);
    bool prefix_matches = true;
    for (uint64_t i = 0; i < match_len; i += 1ULL) {
        if (p[i] != PASTE_END_SEQ[i]) {
            prefix_matches = false;
            break;
        }
    }
    if (prefix_matches) {
        if (avail < 6ULL) {
            *out_has_event = false;
            return true;
        }
        parser->pos += 6ULL;
        parser->in_paste = false;
        compact_if_needed(parser);
        *out_event = (InputEvent){ .kind = INPUT_EVENT_PASTE_END };
        *out_has_event = true;
        return true;
    }

    uint64_t chunk_len = 1ULL;
    while (chunk_len < avail && p[chunk_len] != 0x1BU) {
        chunk_len += 1ULL;
    }
    parser->payload.len = 0;
    if (heap_buf_append(&parser->payload, p, chunk_len) != STATUS_OK) {
        return false;
    }
    parser->pos += chunk_len;
    compact_if_needed(parser);
    *out_event = (InputEvent){
        .kind = INPUT_EVENT_PASTE_CHUNK,
        .data = slice_from_parts(parser->payload.data, parser->payload.len),
    };
    *out_has_event = true;
    return true;
}

static bool handle_osc(
    InputParser* parser,
    const uint8_t* p,
    uint64_t avail,
    uint64_t* out_consumed,
    InputEvent* out_event,
    bool* out_emit,
    bool* out_need_more
) {
    *out_emit = false;
    *out_need_more = false;
    uint64_t i = 2ULL;
    uint64_t term_len = 0;
    while (i < avail && i < INPUT_MAX_OSC_LEN) {
        if (p[i] == 0x07U) {
            term_len = 1ULL;
            break;
        }
        if (p[i] == 0x1BU) {
            if (i + 1ULL >= avail) {
                *out_need_more = true;
                return true;
            }
            if (p[i + 1ULL] == '\\') {
                term_len = 2ULL;
                break;
            }
            *out_consumed = i;
            return true;
        }
        i += 1ULL;
    }
    if (term_len == 0) {
        if (i >= INPUT_MAX_OSC_LEN) {
            *out_consumed = 2ULL;
            return true;
        }
        *out_need_more = true;
        return true;
    }
    *out_consumed = i + term_len;
    ByteSlice body = slice_from_parts(p + 2ULL, i - 2ULL);
    if (!slice_starts_with(body, slice_from_cstr("52;"))) {
        return true;
    }
    ByteSlice rest = slice_drop(body, 3ULL);
    uint64_t sep = 0;
    if (!slice_find_byte(rest, ';', &sep)) {
        return true;
    }
    ByteSlice b64 = slice_drop(rest, sep + 1ULL);
    if (slice_eq(b64, slice_from_cstr("?"))) {
        return true;
    }
    if (base64_decode(b64, &parser->payload) == STATUS_OK) {
        *out_event = (InputEvent){
            .kind = INPUT_EVENT_OSC52_CLIPBOARD,
            .data = slice_from_parts(parser->payload.data, parser->payload.len),
        };
        *out_emit = true;
    }
    return true;
}

void input_parser_init(InputParser* parser) {
    assert(parser != nullptr);
    heap_buf_init(&parser->buf);
    heap_buf_init(&parser->payload);
    parser->pos = 0;
    parser->in_paste = false;
}

void input_parser_destroy(InputParser* parser) {
    assert(parser != nullptr);
    heap_buf_destroy(&parser->payload);
    heap_buf_destroy(&parser->buf);
    *parser = (InputParser){ 0 };
}

[[nodiscard]] ExecStatus input_parser_push(InputParser* parser, ByteSlice bytes) {
    assert(parser != nullptr);
    assert(bytes.ptr != nullptr || bytes.len == 0);
    compact_if_needed(parser);
    return heap_buf_append(&parser->buf, bytes.ptr, bytes.len);
}

[[nodiscard]] ExecStatus input_parser_next(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
) {
    assert(parser != nullptr);
    assert(out_event != nullptr);
    assert(out_has_event != nullptr);
    *out_has_event = false;

    for (;;) {
        if (parser->in_paste) {
            if (!handle_paste_next(parser, out_event, out_has_event)) {
                return STATUS_ERR_OOM;
            }
            return STATUS_OK;
        }
        uint64_t avail = parser->buf.len - parser->pos;
        if (avail == 0) {
            compact_if_needed(parser);
            return STATUS_OK;
        }
        const uint8_t* p = parser->buf.data + parser->pos;
        if (p[0] != 0x1BU) {
            uint64_t consumed = 0;
            bool valid = false;
            bool need_more = false;
            (void)decode_single_non_esc_key(p, avail, &consumed, out_event, &valid, &need_more);
            if (need_more) {
                return STATUS_OK;
            }
            parser->pos += consumed;
            compact_if_needed(parser);
            if (valid) {
                *out_has_event = true;
                return STATUS_OK;
            }
            continue;
        }

        if (avail == 1ULL) {
            return STATUS_OK;
        }
        if (p[1] == '[') {
            uint64_t i = 2ULL;
            while (i < avail && i < INPUT_MAX_CSI_LEN) {
                if (p[i] >= 0x40U && p[i] <= 0x7EU) {
                    CsiSeq seq = { 0 };
                    parse_csi_fields(p + 2ULL, i - 2ULL, p[i], &seq);
                    parser->pos += i + 1ULL;
                    compact_if_needed(parser);
                    if (dispatch_csi(parser, &seq, out_event)) {
                        *out_has_event = true;
                        return STATUS_OK;
                    }
                    break;
                }
                if (p[i] < 0x20U || p[i] >= 0x7FU) {
                    parser->pos += i;
                    compact_if_needed(parser);
                    break;
                }
                i += 1ULL;
            }
            if (i >= INPUT_MAX_CSI_LEN) {
                parser->pos += 2ULL;
                compact_if_needed(parser);
                continue;
            }
            if (
                i >= avail
                && (avail < 3ULL || p[avail - 1ULL] < 0x40U || p[avail - 1ULL] > 0x7EU)
            ) {
                return STATUS_OK;
            }
            continue;
        }
        if (p[1] == 'O') {
            if (avail < 3ULL) {
                return STATUS_OK;
            }
            uint8_t final = p[2];
            parser->pos += 3ULL;
            compact_if_needed(parser);
            KeyCode kc = KEY_CODEPOINT;
            uint8_t extra = 0;
            if (map_csi_final_key(final, &kc, &extra) && final != 'Z') {
                *out_event = make_key_event(kc, 0U, extra);
                *out_has_event = true;
                return STATUS_OK;
            }
            continue;
        }
        if (p[1] == ']') {
            uint64_t consumed = 0;
            bool emit = false;
            bool need_more = false;
            if (!handle_osc(parser, p, avail, &consumed, out_event, &emit, &need_more)) {
                return STATUS_ERR_OOM;
            }
            if (need_more) {
                return STATUS_OK;
            }
            parser->pos += consumed;
            compact_if_needed(parser);
            if (emit) {
                *out_has_event = true;
                return STATUS_OK;
            }
            continue;
        }
        if (p[1] == 0x1BU) {
            parser->pos += 1ULL;
            compact_if_needed(parser);
            *out_event = make_key_event(KEY_ESC, 0U, 0U);
            *out_has_event = true;
            return STATUS_OK;
        }

        uint64_t consumed = 0;
        bool valid = false;
        bool need_more = false;
        (void)decode_single_non_esc_key(
            p + 1ULL, avail - 1ULL, &consumed, out_event, &valid, &need_more
        );
        if (need_more) {
            return STATUS_OK;
        }
        parser->pos += 1ULL + consumed;
        compact_if_needed(parser);
        if (valid) {
            out_event->mods |= KEY_MOD_ALT;
            *out_has_event = true;
            return STATUS_OK;
        }
    }
}

bool input_parser_has_pending_esc(const InputParser* parser) {
    assert(parser != nullptr);
    if (parser->in_paste) {
        return false;
    }
    return parser->buf.len - parser->pos == 1ULL && parser->buf.data[parser->pos] == 0x1BU;
}

[[nodiscard]] ExecStatus input_parser_flush_esc_timeout(
    InputParser* parser,
    InputEvent* out_event,
    bool* out_has_event
) {
    assert(parser != nullptr);
    assert(out_event != nullptr);
    assert(out_has_event != nullptr);
    *out_has_event = false;
    if (!input_parser_has_pending_esc(parser)) {
        return STATUS_OK;
    }
    parser->pos += 1ULL;
    compact_if_needed(parser);
    *out_event = make_key_event(KEY_ESC, 0U, 0U);
    *out_has_event = true;
    return STATUS_OK;
}
