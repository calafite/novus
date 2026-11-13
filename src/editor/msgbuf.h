#pragma once

#include "core/slice.h"
#include "editor/workspace.h"

#include <stdint.h>

typedef struct {
    uint8_t data[EDITOR_MESSAGE_CAP];
    uint32_t len;
} MsgBuf;

void msgbuf_append(MsgBuf* msg, ByteSlice text);
void msgbuf_append_u64(MsgBuf* msg, uint64_t value);
void msgbuf_publish(Workspace* ws, const MsgBuf* msg);
