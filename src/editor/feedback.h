/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-10
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"

#include <stdint.h>

/**
 * appends a byte count formatted with binary size units for status messages,
 * using whole bytes below one kibibyte and one decimal place above.
 *
 * @param msg destination message buffer, must not be null.
 * @param bytes byte count to format.
 */
void feedback_append_size(MsgBuf* msg, uint64_t bytes);

/**
 * publishes a file activity summary showing the buffer path, line count,
 * formatted byte size, and action verb.
 *
 * @param ws target workspace, must not be null.
 * @param id buffer identifier to summarize.
 * @param verb null-terminated action label such as written or reloaded, must not be null.
 */
void feedback_file(Workspace* ws, BufferId id, const char* verb);

/**
 * publishes a concise status message summarizing a successful ex command when
 * the command produced no output of its own.
 *
 * @param ws target workspace, must not be null.
 * @param cmd command name slice.
 * @param args argument slices passed to the command, required when count is nonzero.
 * @param argc number of argument slices.
 */
void feedback_command_ok(Workspace* ws, ByteSlice cmd, const ByteSlice* args, uint32_t argc);

/**
 * publishes the ordinal position, total buffer count, and path of the buffer
 * currently shown in the focused view.
 *
 * @param ws target workspace, must not be null.
 */
void feedback_buffer_switched(Workspace* ws);
