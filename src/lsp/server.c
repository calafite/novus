/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "lsp/server.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/pages.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "lsp/frame.h"
#include "lsp/json.h"
#include "lsp/lsp.h"

#include <assert.h>
#include <stdint.h>
#include <yyjson.h>

constexpr uint64_t READ_BUDGET_BYTES = 4ULL * 1024ULL * 1024ULL;
constexpr uint64_t COMPACT_BYTES = 1024ULL * 1024ULL;
constexpr uint32_t STDERR_READ_BYTES = 4096;

static LspPending* pending_items(const LspServer* s) {
    return (LspPending*)s->pending.data;
}

uint64_t lsp_server_pending_count(const LspServer* s) {
    return s->pending.len / (uint64_t)sizeof(LspPending);
}

static ExecStatus server_init(LspServer* s) {
    *s = (LspServer){ 0 };
    heap_buf_init(&s->root);
    heap_buf_init(&s->command);
    heap_buf_init(&s->name);
    heap_buf_init(&s->settings);
    heap_buf_init(&s->log);
    heap_buf_init(&s->pending);
    heap_buf_init(&s->completion_triggers);
    heap_buf_init(&s->signature_triggers);
    s->proc = nullptr;
    ExecStatus st = page_list_create(allocator_heap(), &s->in);
    if (st == STATUS_OK) {
        st = page_list_create(allocator_heap(), &s->out);
    }
    return st;
}

static ExecStatus append_quoted(HeapBuf* buf, ByteSlice text) {
    ExecStatus st = heap_buf_append(buf, "'", 1);
    for (uint64_t i = 0; st == STATUS_OK && i < text.len; i += 1U) {
        if (text.ptr[i] == '\'') {
            st = heap_buf_append(buf, "'\\''", 4);
        } else {
            st = heap_buf_append(buf, &text.ptr[i], 1);
        }
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(buf, "'", 1);
    }
    return st;
}

[[nodiscard]] ExecStatus lsp_server_start(LspServer* s, ByteSlice command, ByteSlice root) {
    assert(s != nullptr);
    ExecStatus st = server_init(s);
    HeapBuf line = { 0 };
    heap_buf_init(&line);
    if (st == STATUS_OK) {
        st = heap_buf_append(&line, "cd ", 3);
    }
    if (st == STATUS_OK) {
        st = append_quoted(&line, root);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&line, " && ", 4);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&line, command.ptr, command.len);
    }
    if (st == STATUS_OK) {
        st = process_spawn(allocator_heap(), slice_from_parts(line.data, line.len), &s->proc);
    }
    heap_buf_destroy(&line);
    if (st != STATUS_OK) {
        lsp_server_release(s);
        return st;
    }
    s->state = LSP_SRV_STARTING;
    s->next_id = 1;
    return STATUS_OK;
}

void lsp_server_release(LspServer* s) {
    assert(s != nullptr);
    process_destroy(s->proc);
    s->proc = nullptr;
    heap_buf_destroy(&s->root);
    heap_buf_destroy(&s->command);
    heap_buf_destroy(&s->name);
    heap_buf_destroy(&s->settings);
    heap_buf_destroy(&s->log);
    heap_buf_destroy(&s->pending);
    heap_buf_destroy(&s->completion_triggers);
    heap_buf_destroy(&s->signature_triggers);
    page_list_destroy(s->in);
    page_list_destroy(s->out);
    *s = (LspServer){ 0 };
}

[[nodiscard]] ExecStatus lsp_server_send_body(LspServer* s, const PageList* body) {
    uint64_t body_len = page_list_length(body);
    if (page_list_length(s->out) + body_len > LSP_OUT_MAX_BYTES) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = lsp_frame_write_header(s->out, body_len);
    for (uint64_t off = 0; st == STATUS_OK && off < body_len;) {
        ByteSlice chunk = page_list_chunk(body, off);
        st = page_list_append(s->out, chunk);
        off += chunk.len;
    }
    return st;
}

[[nodiscard]] ExecStatus lsp_server_send(LspServer* s, const LspJson* msg) {
    PageList* body = nullptr;
    ExecStatus st = page_list_create(allocator_heap(), &body);
    if (st == STATUS_OK) {
        st = lsp_json_serialize(msg, body);
    }
    if (st == STATUS_OK) {
        st = lsp_server_send_body(s, body);
    }
    page_list_destroy(body);
    return st;
}

static void log_append(LspServer* s, const uint8_t* data, uint64_t len) {
    if (len >= LSP_STDERR_LOG_CAP) {
        s->log.len = 0;
        data += len - LSP_STDERR_LOG_CAP;
        len = LSP_STDERR_LOG_CAP;
    }
    if (s->log.len + len > LSP_STDERR_LOG_CAP) {
        uint64_t drop = s->log.len + len - LSP_STDERR_LOG_CAP;
        core_memmove(s->log.data, s->log.data + drop, s->log.len - drop);
        s->log.len -= drop;
    }
    if (heap_buf_append(&s->log, data, len) != STATUS_OK) {
        s->log.len = 0;
    }
}

void lsp_server_log(LspServer* s, ByteSlice text) {
    log_append(s, text.ptr, text.len);
}

static void pump_stderr(LspServer* s) {
    uint8_t chunk[STDERR_READ_BYTES];
    for (;;) {
        ProcIo io = process_read(s->proc, PROC_STDERR, chunk, sizeof(chunk));
        if (io.status == PROC_IO_OK) {
            log_append(s, chunk, io.count);
            continue;
        }
        if (io.status != PROC_IO_AGAIN) {
            process_close_stream(s->proc, PROC_STDERR);
        }
        return;
    }
}

static void pump_stdout(LspServer* s) {
    uint64_t budget = READ_BUDGET_BYTES;
    while (budget > 0 && process_stream_fd(s->proc, PROC_STDOUT) >= 0) {
        MutByteSlice room = { 0 };
        if (page_list_tail(s->in, &room) != STATUS_OK) {
            s->io_dead = true;
            return;
        }
        ProcIo io = process_read(s->proc, PROC_STDOUT, room.ptr, min_u64(room.len, budget));
        if (io.status == PROC_IO_OK) {
            page_list_commit(s->in, io.count);
            budget -= io.count;
            continue;
        }
        if (io.status != PROC_IO_AGAIN) {
            process_close_stream(s->proc, PROC_STDOUT);
            s->io_dead = true;
        }
        return;
    }
}

static void flush_out(LspServer* s) {
    uint64_t out_len = page_list_length(s->out);
    while (s->out_off < out_len && process_stream_fd(s->proc, PROC_STDIN) >= 0) {
        ByteSlice chunk = page_list_chunk(s->out, s->out_off);
        ProcIo io = process_write(s->proc, chunk);
        if (io.status == PROC_IO_AGAIN) {
            return;
        }
        if (io.status != PROC_IO_OK) {
            process_close_stream(s->proc, PROC_STDIN);
            s->io_dead = true;
            return;
        }
        s->out_off += io.count;
    }
    if (s->out_off >= out_len) {
        page_list_clear(s->out);
        s->out_off = 0;
    }
}

void lsp_server_pump(LspServer* s) {
    assert(s != nullptr);
    pump_stderr(s);
    pump_stdout(s);
    flush_out(s);
}

bool lsp_server_wants_write(const LspServer* s) {
    return s->out_off < page_list_length(s->out) && process_stream_fd(s->proc, PROC_STDIN) >= 0;
}

bool lsp_server_has_buffered(const LspServer* s) {
    return page_list_length(s->in) > s->in_off;
}

static void compact_in(LspServer* s) {
    uint64_t in_len = page_list_length(s->in);
    if (s->in_off >= in_len) {
        page_list_clear(s->in);
        s->in_off = 0;
        return;
    }
    if (s->in_off < COMPACT_BYTES) {
        return;
    }
    PageList* fresh = nullptr;
    ExecStatus st = page_list_create(allocator_heap(), &fresh);
    for (uint64_t off = s->in_off; st == STATUS_OK && off < in_len;) {
        ByteSlice chunk = page_list_chunk(s->in, off);
        st = page_list_append(fresh, chunk);
        off += chunk.len;
    }
    if (st != STATUS_OK) {
        page_list_destroy(fresh);
        return;
    }
    page_list_destroy(s->in);
    s->in = fresh;
    s->in_off = 0;
}

static LspNext fail_next(LspMessage* out, LspNext why) {
    lsp_message_free(out);
    return why;
}

LspNext lsp_server_next(LspServer* s, LspMessage* out) {
    assert(s != nullptr);
    assert(out != nullptr);
    *out = (LspMessage){ 0 };
    LspFrame frame = { 0 };
    LspFrameStatus fs = lsp_frame_parse(s->in, s->in_off, &frame);
    switch (fs) {
    case LSP_FRAME_NEED_MORE:
        return LSP_NEXT_NONE;
    case LSP_FRAME_ERR_HEADER:
        return LSP_NEXT_ERR_FRAME;
    case LSP_FRAME_ERR_TOO_LARGE:
        return LSP_NEXT_ERR_TOO_LARGE;
    case LSP_FRAME_READY:
        break;
    }
    heap_buf_init(&out->body);
    ExecStatus st = heap_buf_resize(&out->body, frame.body_len + YYJSON_PADDING_SIZE);
    if (st != STATUS_OK) {
        return fail_next(out, LSP_NEXT_ERR_OOM);
    }
    page_list_read(s->in, frame.body_off, out->body.data, frame.body_len);
    core_memset(out->body.data + frame.body_len, 0, YYJSON_PADDING_SIZE);
    s->in_off = frame.body_off + frame.body_len;
    yyjson_read_err err = { 0 };
    out->doc = yyjson_read_opts(
        (char*)out->body.data, (size_t)frame.body_len, YYJSON_READ_INSITU, lsp_json_alc(), &err
    );
    compact_in(s);
    if (out->doc == nullptr) {
        LspNext why =
            err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? LSP_NEXT_ERR_OOM : LSP_NEXT_ERR_JSON;
        return fail_next(out, why);
    }
    out->root = yyjson_doc_get_root(out->doc);
    return LSP_NEXT_MESSAGE;
}

void lsp_message_free(LspMessage* msg) {
    if (msg->doc != nullptr) {
        yyjson_doc_free(msg->doc);
    }
    heap_buf_destroy(&msg->body);
    *msg = (LspMessage){ 0 };
}

[[nodiscard]] ExecStatus lsp_server_add_pending(
    LspServer* s,
    LspReqKind kind,
    uint32_t buffer,
    uint32_t doc_version,
    uint64_t aux,
    uint64_t* out_id
) {
    if (lsp_server_pending_count(s) >= LSP_PENDING_MAX) {
        return STATUS_ERR_BUSY;
    }
    LspPending entry = {
        .id = s->next_id,
        .buffer = buffer,
        .doc_version = doc_version,
        .aux = aux,
        .kind = kind,
        .cancelled = false,
    };
    ExecStatus st = heap_buf_append(&s->pending, &entry, sizeof(entry));
    if (st == STATUS_OK) {
        s->next_id += 1U;
        *out_id = entry.id;
    }
    return st;
}

bool lsp_server_find_pending(const LspServer* s, uint64_t id, LspPending* out) {
    const LspPending* items = (const LspPending*)s->pending.data;
    uint64_t count = lsp_server_pending_count(s);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].id == id) {
            *out = items[i];
            return !items[i].cancelled;
        }
    }
    return false;
}

bool lsp_server_take_pending(LspServer* s, uint64_t id, LspPending* out) {
    LspPending* items = pending_items(s);
    uint64_t count = lsp_server_pending_count(s);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].id != id) {
            continue;
        }
        *out = items[i];
        core_memmove(&items[i], &items[i + 1U], (count - i - 1U) * (uint64_t)sizeof(LspPending));
        s->pending.len -= (uint64_t)sizeof(LspPending);
        return true;
    }
    return false;
}

[[nodiscard]] ExecStatus lsp_server_cancel(LspServer* s, uint64_t id) {
    LspPending* items = pending_items(s);
    uint64_t count = lsp_server_pending_count(s);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (items[i].id != id || items[i].cancelled) {
            continue;
        }
        items[i].cancelled = true;
        LspJson msg = { 0 };
        yyjson_mut_val* params = nullptr;
        ExecStatus st =
            lsp_json_begin_notification(&msg, slice_from_cstr("$/cancelRequest"), &params);
        if (st == STATUS_OK && !yyjson_mut_obj_add_uint(msg.doc, params, "id", id)) {
            st = STATUS_ERR_OOM;
        }
        if (st == STATUS_OK) {
            st = lsp_server_send(s, &msg);
        }
        lsp_json_free(&msg);
        return st;
    }
    return STATUS_ERR_NOT_FOUND;
}
