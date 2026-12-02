#include "editor/feedback.h"

#include "buffer/buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/msgbuf.h"
#include "editor/workspace.h"

#include <stdint.h>

constexpr uint64_t SIZE_UNIT = 1024;
constexpr uint32_t SIZE_UNIT_COUNT = 3;

void feedback_append_size(MsgBuf* msg, uint64_t bytes) {
    static const char* const UNITS[SIZE_UNIT_COUNT] = { "KiB", "MiB", "GiB" };
    if (bytes < SIZE_UNIT) {
        msgbuf_append_u64(msg, bytes);
        msgbuf_append(msg, slice_from_cstr("B"));
        return;
    }
    uint64_t tenths = bytes * 10U / SIZE_UNIT;
    uint32_t unit = 0;
    while (tenths >= SIZE_UNIT * 10U && unit + 1U < SIZE_UNIT_COUNT) {
        tenths /= SIZE_UNIT;
        unit += 1U;
    }
    msgbuf_append_u64(msg, tenths / 10U);
    msgbuf_append(msg, slice_from_cstr("."));
    msgbuf_append_u64(msg, tenths % 10U);
    msgbuf_append(msg, slice_from_cstr(UNITS[unit]));
}

static ByteSlice display_path(const BufferSlot* slot) {
    if (slot->buf.file_path.len == 0) {
        return slice_from_cstr("[No Name]");
    }
    return slice_from_parts(slot->buf.file_path.data, slot->buf.file_path.len);
}

static uint64_t text_lines(const Buffer* buf) {
    uint64_t lines = buffer_line_count(buf);
    uint64_t total = buffer_total_bytes(buf);
    uint8_t last = 0;
    if (lines > 1U && total > 0 && buffer_read(buf, total - 1U, 1, &last) == STATUS_OK
        && last == '\n') {
        return lines - 1U;
    }
    return lines;
}

void feedback_file(Workspace* ws, BufferId id, const char* verb) {
    const BufferSlot* slot = ws_buffer_const(ws, id);
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("\""));
    msgbuf_append(&msg, display_path(slot));
    msgbuf_append(&msg, slice_from_cstr("\" "));
    msgbuf_append_u64(&msg, text_lines(&slot->buf));
    msgbuf_append(&msg, slice_from_cstr("L, "));
    feedback_append_size(&msg, buffer_total_bytes(&slot->buf));
    msgbuf_append(&msg, slice_from_cstr(" "));
    msgbuf_append(&msg, slice_from_cstr(verb));
    msgbuf_publish(ws, &msg);
}

void feedback_buffer_switched(Workspace* ws) {
    BufferId cur = ws_focused_view_const(ws)->buffer;
    uint64_t ord = 0;
    uint64_t total = 0;
    for (BufferId id = ws_buffer_next_id(ws, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_buffer_next_id(ws, id)) {
        total += 1U;
        if (buffer_id_eq(id, cur)) {
            ord = total;
        }
    }
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("buffer "));
    msgbuf_append_u64(&msg, ord);
    msgbuf_append(&msg, slice_from_cstr("/"));
    msgbuf_append_u64(&msg, total);
    msgbuf_append(&msg, slice_from_cstr(": \""));
    msgbuf_append(&msg, display_path(ws_buffer_const(ws, cur)));
    msgbuf_append(&msg, slice_from_cstr("\""));
    msgbuf_publish(ws, &msg);
}

static bool is_cmd(ByteSlice cmd, const char* a, const char* b) {
    return slice_eq(cmd, slice_from_cstr(a)) || (b != nullptr && slice_eq(cmd, slice_from_cstr(b)));
}

static void say_words(Workspace* ws, const char* head, const ByteSlice* args, uint32_t argc) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr(head));
    for (uint32_t i = 0; i < argc; i += 1U) {
        msgbuf_append(&msg, slice_from_cstr(" "));
        msgbuf_append(&msg, args[i]);
    }
    msgbuf_publish(ws, &msg);
}

static void say_set(Workspace* ws, const ByteSlice* args, uint32_t argc) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, argc > 0 ? args[0] : slice_empty());
    if (argc > 1U) {
        msgbuf_append(&msg, slice_from_cstr(" = "));
        msgbuf_append(&msg, args[1]);
    }
    msgbuf_publish(ws, &msg);
}

void feedback_command_ok(Workspace* ws, ByteSlice cmd, const ByteSlice* args, uint32_t argc) {
    if (is_cmd(cmd, "set", nullptr)) {
        say_set(ws, args, argc);
    } else if (is_cmd(cmd, "map", nullptr)) {
        say_words(ws, "mapped", args, argc);
    } else if (is_cmd(cmd, "unmap", nullptr)) {
        say_words(ws, "unmapped", args, argc);
    } else if (is_cmd(cmd, "palette", nullptr)) {
        say_words(ws, "palette", args, argc);
    } else if (is_cmd(cmd, "theme", nullptr)) {
        say_words(ws, "theme", args, argc);
    } else if (is_cmd(cmd, "b", "buffer") || is_cmd(cmd, "bn", "bnext")
               || is_cmd(cmd, "bp", "bprev")) {
        feedback_buffer_switched(ws);
    } else if (is_cmd(cmd, "bd", "bdelete")) {
        ws_set_message(ws, "buffer closed");
    } else if (is_cmd(cmd, "vs", "vsplit") || is_cmd(cmd, "sp", "split")) {
        ws_set_message(ws, "window split");
    } else if (is_cmd(cmd, "only", nullptr)) {
        ws_set_message(ws, "other windows closed");
    } else if (is_cmd(cmd, "q", "quit")) {
        ws_set_message(ws, "window closed");
    } else if (is_cmd(cmd, "enew", nullptr)) {
        ws_set_message(ws, "new buffer");
    } else if (is_cmd(cmd, "config-reload", nullptr)) {
        ws_set_message(ws, "configuration reloaded");
    }
}
