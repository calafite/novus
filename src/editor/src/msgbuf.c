/*
 * author: Walter Linhares
 * created: 2026-11-12
 * modified: 2026-12-30
 */
#include "msgbuf.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

static constexpr u32 U64_MAX_DIGITS = 20;

/**
 * appends a byte slice to the message buffer, truncating at the workspace
 * message capacity.
 *
 * @param message message buffer to append into, must not be null.
 * @param text byte slice to append; pointer must be valid when non-empty.
 */
void msgbuf_append(MsgBuf* message, ByteSlice text) {
    assert(message != nullptr);
    assert(message->len <= EDITOR_MESSAGE_CAP);
    assert(text.len == 0 || text.ptr != nullptr);

    const u64 room = static_cast(u64, EDITOR_MESSAGE_CAP) - message->len;
    const u64 take = min_u64(text.len, room);
    if (take > 0) {
        core_memcpy(message->data + message->len, text.ptr, take);
    }
    message->len += u32_from_u64(take);
}

/**
 * formats an unsigned 64-bit integer in base 10 and appends it to the message
 * buffer.
 *
 * @param message message buffer to append into, must not be null.
 * @param value unsigned integer value to format.
 */
void msgbuf_append_u64(MsgBuf* message, u64 value) {
    assert(message != nullptr);

    u8 reversed[U64_MAX_DIGITS];
    u32 count = 0;
    do {
        reversed[count] = u8_from_u64('0' + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0);

    u8 digits[U64_MAX_DIGITS];
    for (u32 index = 0; index < count; index += 1U) {
        digits[index] = reversed[count - 1U - index];
    }
    msgbuf_append(message, slice_from_parts(digits, count));
}

/**
 * publishes the composed message bytes to the workspace status message slot.
 *
 * @param workspace target workspace, must not be null.
 * @param message completed message buffer to publish, must not be null.
 */
void msgbuf_publish(Workspace* workspace, const MsgBuf* message) {
    assert(workspace != nullptr);
    assert(message != nullptr);
    assert(message->len <= EDITOR_MESSAGE_CAP);

    ws_post_message(workspace, slice_from_parts(message->data, message->len));
}

/**
 * publish a composed status message with error styling.
 *
 * @param workspace target workspace, must not be null.
 * @param message completed message buffer, must not be null.
 */
void msgbuf_publish_error(Workspace* workspace, const MsgBuf* message) {
    assert(workspace != nullptr);
    assert(message != nullptr);
    assert(message->len <= EDITOR_MESSAGE_CAP);
    ws_post_error(workspace, slice_from_parts(message->data, message->len));
}
