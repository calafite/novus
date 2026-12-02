#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"

#include <stdint.h>

/* Appends a byte count the way the message line shows file sizes: 512B, 3.4KiB, 12.0MiB. */
void feedback_append_size(MsgBuf* msg, uint64_t bytes);

/* Publishes "path" NL, SIZE verb for a buffer, such as written, reloaded or opened. */
void feedback_file(Workspace* ws, BufferId id, const char* verb);

/* Publishes the outcome of a successful ex command that said nothing itself. */
void feedback_command_ok(Workspace* ws, ByteSlice cmd, const ByteSlice* args, uint32_t argc);

/* Publishes buffer N/M: "path" after the focused view moved to another buffer. */
void feedback_buffer_switched(Workspace* ws);
