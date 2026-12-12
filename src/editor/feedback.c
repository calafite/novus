/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-10
 */
#include "editor/feedback.h"

#include "buffer/buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t SIZE_UNIT = 1024;
constexpr uint32_t SIZE_UNIT_COUNT = 3;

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

    if (slot->buf.file_path.len == 0) {
        return slice_from_cstr("[No Name]");
    }
    return slice_from_parts(slot->buf.file_path.data, slot->buf.file_path.len);
}

/**
 * counts logical text lines in a buffer, discounting a trailing empty line
 * after a final newline byte.
 *
 * @param buffer buffer to inspect, must not be null.
 * @return line count suitable for file status summaries.
 */
[[nodiscard]] static uint64_t text_lines(const Buffer* buffer) {
    assert(buffer != nullptr);

    const uint64_t lines = buffer_line_count(buffer);
    const uint64_t total = buffer_total_bytes(buffer);
    uint8_t last = 0;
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
 * @param ws target workspace, must not be null.
 * @param prefix leading null-terminated label, must not be null.
 * @param args argument slices, required when argument count is nonzero.
 * @param arg_count number of argument slices to append.
 */
static void publish_words(
    Workspace* ws,
    const char* prefix,
    const ByteSlice* args,
    uint32_t arg_count
) {
    assert(ws != nullptr);
    assert(prefix != nullptr);
    assert(arg_count == 0 || args != nullptr);

    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr(prefix));
    for (uint32_t index = 0; index < arg_count; index += 1U) {
        msgbuf_append(&message, slice_from_cstr(" "));
        msgbuf_append(&message, args[index]);
    }
    msgbuf_publish(ws, &message);
}

/**
 * publishes an option name and optional assigned value for set commands.
 *
 * @param ws target workspace, must not be null.
 * @param args argument slices, required when argument count is nonzero.
 * @param arg_count number of argument slices.
 */
static void publish_setting(Workspace* ws, const ByteSlice* args, uint32_t arg_count) {
    assert(ws != nullptr);
    assert(arg_count == 0 || args != nullptr);

    MsgBuf message = { 0 };
    msgbuf_append(&message, arg_count > 0 ? args[0] : slice_empty());
    if (arg_count > 1U) {
        msgbuf_append(&message, slice_from_cstr(" = "));
        msgbuf_append(&message, args[1]);
    }
    msgbuf_publish(ws, &message);
}

/**
 * appends a byte count formatted with binary size units to a message buffer.
 *
 * @param msg destination message buffer, must not be null.
 * @param bytes byte count to format.
 */
void feedback_append_size(MsgBuf* msg, uint64_t bytes) {
    assert(msg != nullptr);

    static const char* const UNITS[SIZE_UNIT_COUNT] = { "KiB", "MiB", "GiB" };
    if (bytes < SIZE_UNIT) {
        msgbuf_append_u64(msg, bytes);
        msgbuf_append(msg, slice_from_cstr("B"));
        return;
    }

    uint64_t tenths = (bytes * 10U) / SIZE_UNIT;
    uint32_t unit_index = 0;
    while (tenths >= SIZE_UNIT * 10U && unit_index + 1U < SIZE_UNIT_COUNT) {
        tenths /= SIZE_UNIT;
        unit_index += 1U;
    }
    msgbuf_append_u64(msg, tenths / 10U);
    msgbuf_append(msg, slice_from_cstr("."));
    msgbuf_append_u64(msg, tenths % 10U);
    msgbuf_append(msg, slice_from_cstr(UNITS[unit_index]));
}

/**
 * publishes a file activity summary showing the path, line count, formatted
 * size, and action verb.
 *
 * @param ws target workspace, must not be null.
 * @param id buffer identifier to summarize.
 * @param verb null-terminated action label, must not be null.
 */
void feedback_file(Workspace* ws, BufferId id, const char* verb) {
    assert(ws != nullptr);
    assert(verb != nullptr);

    const BufferSlot* slot = ws_buffer_const(ws, id);
    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr("\""));
    msgbuf_append(&message, display_path(slot));
    msgbuf_append(&message, slice_from_cstr("\" "));
    msgbuf_append_u64(&message, text_lines(&slot->buf));
    msgbuf_append(&message, slice_from_cstr("L, "));
    feedback_append_size(&message, buffer_total_bytes(&slot->buf));
    msgbuf_append(&message, slice_from_cstr(" "));
    msgbuf_append(&message, slice_from_cstr(verb));
    msgbuf_publish(ws, &message);
}

/**
 * publishes the ordinal position, total buffer count, and path of the focused
 * buffer.
 *
 * @param ws target workspace, must not be null.
 */
void feedback_buffer_switched(Workspace* ws) {
    assert(ws != nullptr);

    const BufferId current = ws_focused_view_const(ws)->buffer;
    uint64_t ordinal = 0;
    uint64_t total = 0;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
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
    msgbuf_append(&message, display_path(ws_buffer_const(ws, current)));
    msgbuf_append(&message, slice_from_cstr("\""));
    msgbuf_publish(ws, &message);
}

/**
 * publishes a concise status message summarizing a successful ex command.
 *
 * @param ws target workspace, must not be null.
 * @param cmd command name slice.
 * @param args argument slices passed to the command, required when count is nonzero.
 * @param argc number of argument slices.
 */
void feedback_command_ok(Workspace* ws, ByteSlice cmd, const ByteSlice* args, uint32_t argc) {
    assert(ws != nullptr);
    assert(argc == 0 || args != nullptr);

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

    if (is_command(cmd, "set", nullptr)) {
        publish_setting(ws, args, argc);
        return;
    }

    const uint64_t echo_count = (uint64_t)(sizeof(ECHO_COMMANDS) / sizeof(ECHO_COMMANDS[0]));
    for (uint64_t index = 0; index < echo_count; index += 1U) {
        if (is_command(cmd, ECHO_COMMANDS[index].name, nullptr)) {
            publish_words(ws, ECHO_COMMANDS[index].prefix, args, argc);
            return;
        }
    }

    const bool buffer_switched = is_command(cmd, "b", "buffer") || is_command(cmd, "bn", "bnext")
                                 || is_command(cmd, "bp", "bprev");
    if (buffer_switched) {
        feedback_buffer_switched(ws);
        return;
    }

    const uint64_t reply_count = (uint64_t)(sizeof(REPLY_COMMANDS) / sizeof(REPLY_COMMANDS[0]));
    for (uint64_t index = 0; index < reply_count; index += 1U) {
        if (is_command(cmd, REPLY_COMMANDS[index].primary, REPLY_COMMANDS[index].alias)) {
            ws_set_message(ws, REPLY_COMMANDS[index].message);
            return;
        }
    }
}
