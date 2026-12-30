/*
 * author: Walter Linhares
 * created: 2026-11-12
 * modified: 2026-12-30
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "workspace.h"

/**
 * fixed-capacity scratch buffer for composing a single status line message
 * without heap allocation.
 */
typedef struct {
    u8 data[EDITOR_MESSAGE_CAP];
    u32 len;
} MsgBuf;

/**
 * appends a byte slice to the message buffer, truncating silently at the
 * workspace message capacity.
 *
 * @param message message buffer to append into, must not be null.
 * @param text byte slice to append; pointer must be valid when non-empty.
 */
void msgbuf_append(MsgBuf* message, ByteSlice text);

/**
 * formats an unsigned 64-bit integer in base 10 and appends it to the message
 * buffer, truncating at message capacity if needed.
 *
 * @param message message buffer to append into, must not be null.
 * @param value unsigned integer value to format.
 */
void msgbuf_append_u64(MsgBuf* message, u64 value);

/**
 * publishes the composed message bytes to the workspace status message slot.
 *
 * @param workspace target workspace, must not be null.
 * @param message completed message buffer to publish, must not be null.
 */
void msgbuf_publish(Workspace* workspace, const MsgBuf* message);

/**
 * publish a composed status message with error styling.
 *
 * @param workspace target workspace, must not be null.
 * @param message completed message buffer, must not be null.
 */
void msgbuf_publish_error(Workspace* workspace, const MsgBuf* message);
