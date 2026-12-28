/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"

/**
 * appends a byte count formatted with binary size units for status messages,
 * using whole bytes below one kibibyte and one decimal place above.
 *
 * @param message destination message buffer, must not be null.
 * @param bytes byte count to format.
 */
void feedback_append_size(MsgBuf* message, u64 bytes);

/**
 * publishes a file activity summary showing the buffer path, line count,
 * formatted byte size, and action verb.
 *
 * @param workspace target workspace, must not be null.
 * @param id buffer identifier to summarize.
 * @param verb null-terminated action label such as written or reloaded, must not be null.
 */
void feedback_file(Workspace* workspace, BufferId id, const char* verb);

/**
 * publishes a concise status message summarizing a successful ex command when
 * the command produced no output of its own.
 *
 * @param workspace target workspace, must not be null.
 * @param command command name slice.
 * @param args argument slices passed to the command, required when count is nonzero.
 * @param arg_count number of argument slices.
 */
void feedback_command_ok(
    Workspace* workspace,
    ByteSlice command,
    const ByteSlice* args,
    u32 arg_count
);

/**
 * publishes the ordinal position, total buffer count, and path of the buffer
 * currently shown in the focused view.
 *
 * @param workspace target workspace, must not be null.
 */
void feedback_buffer_switched(Workspace* workspace);
