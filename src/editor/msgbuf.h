/*
 * author: Walter Linhares
 * created: 2026-11-12
 * modified: 2026-12-10
 */
#pragma once

#include "core/slice.h"
#include "editor/workspace.h"

#include <stdint.h>

/**
 * fixed-capacity scratch buffer for composing a single status line message
 * without heap allocation.
 */
typedef struct {
    uint8_t data[EDITOR_MESSAGE_CAP];
    uint32_t len;
} MsgBuf;

/**
 * appends a byte slice to the message buffer, truncating silently at the
 * workspace message capacity.
 *
 * @param msg message buffer to append into, must not be null.
 * @param text byte slice to append; pointer must be valid when non-empty.
 */
void msgbuf_append(MsgBuf* msg, ByteSlice text);

/**
 * formats an unsigned 64-bit integer in base 10 and appends it to the message
 * buffer, truncating at message capacity if needed.
 *
 * @param msg message buffer to append into, must not be null.
 * @param value unsigned integer value to format.
 */
void msgbuf_append_u64(MsgBuf* msg, uint64_t value);

/**
 * publishes the composed message bytes to the workspace status message slot.
 *
 * @param ws target workspace, must not be null.
 * @param msg completed message buffer to publish, must not be null.
 */
void msgbuf_publish(Workspace* ws, const MsgBuf* msg);
