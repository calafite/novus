/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "editor/feedback.h"

#include "buffer/buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "workspace_internal.h"

#include <assert.h>

constexpr u64 SIZE_UNIT = 1024;
constexpr u32 SIZE_UNIT_COUNT = 3;

typedef struct {
    const char* name;
    const char* prefix;
} EchoCommand;

typedef struct {
    const char* primary;
    const char* alias;
    const char* message;
} StaticReplyCommand;

/**
 * returns the buffer display path or a placeholder name for unnamed buffers.
 *
 * @param slot buffer slot to inspect, must not be null.
 * @return byte slice containing the file path or unnamed placeholder.
 */
[[nodiscard]] static ByteSlice display_path(const BufferSlot* slot) {
    assert(slot != nullptr);

    ByteSlice path = buffer_file_path(slot->buf);
    if (path.len == 0) {
        return slice_from_cstr("[No Name]");
    }
    return path;
}

/**
 * counts logical text lines in a buffer, discounting a trailing empty line
 * after a final newline byte.
 *
 * @param buffer buffer to inspect, must not be null.
 * @return line count suitable for file status summaries.
 */
[[nodiscard]] static u64 text_lines(const Buffer* buffer) {
    assert(buffer != nullptr);

    const u64 lines = buffer_line_count(buffer);
    const u64 total = buffer_total_bytes(buffer);
    u8 last = 0;
    const bool has_trailing_newline = lines > 1U && total > 0
                                      && buffer_read(buffer, total - 1U, 1, &last) == STATUS_OK
                                      && last == '\n';
    if (has_trailing_newline) {
        return lines - 1U;
    }
    return lines;
}

/**
 * reports whether a command slice matches a primary name or optional alias.
 *
 * @param command parsed command name slice.
 * @param primary primary null-terminated command name, must not be null.
 * @param alias optional alternate null-terminated command name, may be null.
 * @return true when the command matches either string.
 */
[[nodiscard]] static bool is_command(ByteSlice command, const char* primary, const char* alias) {
    assert(primary != nullptr);

    if (slice_eq(command, slice_from_cstr(primary))) {
        return true;
    }
    return alias != nullptr && slice_eq(command, slice_from_cstr(alias));
}

/**
 * publishes a prefix followed by space-separated command arguments.
 *
 * @param workspace target workspace, must not be null.
 * @param prefix leading null-terminated label, must not be null.
 * @param args argument slices, required when argument count is nonzero.
 * @param arg_count number of argument slices to append.
 */
static void publish_words(
    Workspace* workspace,
    const char* prefix,
    const ByteSlice* args,
    u32 arg_count
) {
    assert(workspace != nullptr);
    assert(prefix != nullptr);
    assert(arg_count == 0 || args != nullptr);

    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr(prefix));
    for (u32 index = 0; index < arg_count; index += 1U) {
        msgbuf_append(&message, slice_from_cstr(" "));
        msgbuf_append(&message, args[index]);
    }
    msgbuf_publish(workspace, &message);
}

/**
 * publishes an option name and optional assigned value for set commands.
 *
 * @param workspace target workspace, must not be null.
 * @param args argument slices, required when argument count is nonzero.
 * @param arg_count number of argument slices.
 */
static void publish_setting(Workspace* workspace, const ByteSlice* args, u32 arg_count) {
    assert(workspace != nullptr);
    assert(arg_count == 0 || args != nullptr);

    MsgBuf message = { 0 };
    ByteSlice name = slice_empty();
    if (arg_count > 0) {
        name = args[0];
    }
    msgbuf_append(&message, name);
    if (arg_count > 1U) {
        msgbuf_append(&message, slice_from_cstr(" = "));
        msgbuf_append(&message, args[1]);
    }
    msgbuf_publish(workspace, &message);
}

/**
 * appends a byte count formatted with binary size units to a message buffer.
 *
 * @param message destination message buffer, must not be null.
 * @param bytes byte count to format.
 */
void feedback_append_size(MsgBuf* message, u64 bytes) {
    assert(message != nullptr);

    static const char* const UNITS[SIZE_UNIT_COUNT] = { "KiB", "MiB", "GiB" };
    if (bytes < SIZE_UNIT) {
        msgbuf_append_u64(message, bytes);
        msgbuf_append(message, slice_from_cstr("B"));
        return;
    }

    u64 tenths = (bytes * 10U) / SIZE_UNIT;
    u32 unit_index = 0;
    while (tenths >= SIZE_UNIT * 10U && unit_index + 1U < SIZE_UNIT_COUNT) {
        tenths /= SIZE_UNIT;
        unit_index += 1U;
    }
    msgbuf_append_u64(message, tenths / 10U);
    msgbuf_append(message, slice_from_cstr("."));
    msgbuf_append_u64(message, tenths % 10U);
    msgbuf_append(message, slice_from_cstr(UNITS[unit_index]));
}

/**
 * publishes a file activity summary showing the path, line count, formatted
 * size, and action verb.
 *
 * @param workspace target workspace, must not be null.
 * @param id buffer identifier to summarize.
 * @param verb null-terminated action label, must not be null.
 */
void feedback_file(Workspace* workspace, BufferId id, const char* verb) {
    assert(workspace != nullptr);
    assert(verb != nullptr);

    const BufferSlot* slot = ws_buffer_const(workspace, id);
    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr("\""));
    msgbuf_append(&message, display_path(slot));
    msgbuf_append(&message, slice_from_cstr("\" "));
    msgbuf_append_u64(&message, text_lines(slot->buf));
    msgbuf_append(&message, slice_from_cstr("L, "));
    feedback_append_size(&message, buffer_total_bytes(slot->buf));
    msgbuf_append(&message, slice_from_cstr(" "));
    msgbuf_append(&message, slice_from_cstr(verb));
    msgbuf_publish(workspace, &message);
}

/**
 * publishes the ordinal position, total buffer count, and path of the focused
 * buffer.
 *
 * @param workspace target workspace, must not be null.
 */
void feedback_buffer_switched(Workspace* workspace) {
    assert(workspace != nullptr);

    const BufferId current = ws_focused_view_const(workspace)->buffer;
    u64 ordinal = 0;
    u64 total = 0;
    for (BufferId id = ws_buffer_next_id(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(workspace, id)) {
        total += 1U;
        if (buffer_id_eq(id, current)) {
            ordinal = total;
        }
    }

    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr("buffer "));
    msgbuf_append_u64(&message, ordinal);
    msgbuf_append(&message, slice_from_cstr("/"));
    msgbuf_append_u64(&message, total);
    msgbuf_append(&message, slice_from_cstr(": \""));
    msgbuf_append(&message, display_path(ws_buffer_const(workspace, current)));
    msgbuf_append(&message, slice_from_cstr("\""));
    msgbuf_publish(workspace, &message);
}

/**
 * publishes a concise status message summarizing a successful ex command.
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
) {
    assert(workspace != nullptr);
    assert(arg_count == 0 || args != nullptr);

    static const EchoCommand ECHO_COMMANDS[] = {
        { "map", "mapped" },
        { "unmap", "unmapped" },
        { "palette", "palette" },
        { "theme", "theme" },
    };
    static const StaticReplyCommand REPLY_COMMANDS[] = {
        { "bd", "bdelete", "buffer closed" }, { "vs", "vsplit", "window split" },
        { "sp", "split", "window split" },    { "only", nullptr, "other windows closed" },
        { "q", "quit", "window closed" },     { "enew", nullptr, "new buffer" },
    };

    if (is_command(command, "set", nullptr)) {
        publish_setting(workspace, args, arg_count);
        return;
    }

    const u64 echo_count = static_cast(u64, sizeof(ECHO_COMMANDS) / sizeof(ECHO_COMMANDS[0]));
    for (u64 index = 0; index < echo_count; index += 1U) {
        if (is_command(command, ECHO_COMMANDS[index].name, nullptr)) {
            publish_words(workspace, ECHO_COMMANDS[index].prefix, args, arg_count);
            return;
        }
    }

    const bool buffer_switched = is_command(command, "b", "buffer")
                                 || is_command(command, "bn", "bnext")
                                 || is_command(command, "bp", "bprev");
    if (buffer_switched) {
        feedback_buffer_switched(workspace);
        return;
    }

    const u64 reply_count = static_cast(u64, sizeof(REPLY_COMMANDS) / sizeof(REPLY_COMMANDS[0]));
    for (u64 index = 0; index < reply_count; index += 1U) {
        if (is_command(command, REPLY_COMMANDS[index].primary, REPLY_COMMANDS[index].alias)) {
            ws_set_message(workspace, REPLY_COMMANDS[index].message);
            return;
        }
    }
}
