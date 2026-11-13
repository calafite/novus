#include "editor/msgbuf.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"

#include <stdint.h>

void msgbuf_append(MsgBuf* msg, ByteSlice text) {
    uint64_t room = (uint64_t)EDITOR_MESSAGE_CAP - msg->len;
    uint64_t take = min_u64(text.len, room);
    if (take > 0) {
        core_memcpy(msg->data + msg->len, text.ptr, take);
    }
    msg->len += u32_from_u64(take);
}

void msgbuf_append_u64(MsgBuf* msg, uint64_t value) {
    uint8_t rev[20];
    uint32_t n = 0;
    do {
        rev[n] = u8_from_u64('0' + value % 10U);
        n += 1U;
        value /= 10U;
    } while (value > 0);
    uint8_t digits[20];
    for (uint32_t i = 0; i < n; i += 1U) {
        digits[i] = rev[n - 1U - i];
    }
    msgbuf_append(msg, slice_from_parts(digits, n));
}

void msgbuf_publish(Workspace* ws, const MsgBuf* msg) {
    ws_set_message_bytes(ws, slice_from_parts(msg->data, msg->len));
}
