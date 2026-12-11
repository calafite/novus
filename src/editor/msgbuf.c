/*
 * author: Walter Linhares
 * created: 2026-11-12
 * modified: 2026-12-10
 */
#include "editor/msgbuf.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"

#include <assert.h>
#include <stdint.h>

constexpr uint32_t U64_MAX_DIGITS = 20;

/**
 * appends a byte slice to the message buffer, truncating at the workspace
 * message capacity.
 *
 * @param msg message buffer to append into, must not be null.
 * @param text byte slice to append; pointer must be valid when non-empty.
 */
void msgbuf_append(MsgBuf* msg, ByteSlice text) {
    assert(msg != nullptr);
    assert(msg->len <= EDITOR_MESSAGE_CAP);
    assert(text.len == 0 || text.ptr != nullptr);

    const uint64_t room = (uint64_t)EDITOR_MESSAGE_CAP - msg->len;
    const uint64_t take = min_u64(text.len, room);
    if (take > 0) {
        core_memcpy(msg->data + msg->len, text.ptr, take);
    }
    msg->len += u32_from_u64(take);
}

/**
 * formats an unsigned 64-bit integer in base 10 and appends it to the message
 * buffer.
 *
 * @param msg message buffer to append into, must not be null.
 * @param value unsigned integer value to format.
 */
void msgbuf_append_u64(MsgBuf* msg, uint64_t value) {
    assert(msg != nullptr);

    uint8_t reversed[U64_MAX_DIGITS];
    uint32_t count = 0;
    do {
        reversed[count] = u8_from_u64('0' + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0);

    uint8_t digits[U64_MAX_DIGITS];
    for (uint32_t index = 0; index < count; index += 1U) {
        digits[index] = reversed[count - 1U - index];
    }
    msgbuf_append(msg, slice_from_parts(digits, count));
}

/**
 * publishes the composed message bytes to the workspace status message slot.
 *
 * @param ws target workspace, must not be null.
 * @param msg completed message buffer to publish, must not be null.
 */
void msgbuf_publish(Workspace* ws, const MsgBuf* msg) {
    assert(ws != nullptr);
    assert(msg != nullptr);
    assert(msg->len <= EDITOR_MESSAGE_CAP);

    ws_set_message_bytes(ws, slice_from_parts(msg->data, msg->len));
}
