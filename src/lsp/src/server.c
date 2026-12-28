/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#include "server.h"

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
#include <yyjson.h>

constexpr u64 READ_BUDGET_BYTES = 4ULL * 1024ULL * 1024ULL;
constexpr u64 COMPACT_BYTES = 1024ULL * 1024ULL;
constexpr u32 STDERR_READ_BYTES = 4096;

/**
 * return a mutable pointer to the pending request array stored inside server.
 */
static LspPending* pending_items(const LspServer* server) {
    return reinterpret_cast(LspPending*, server->pending.data);
}

/**
 * return the number of pending request entries currently tracked by server.
 */
u64 lsp_server_pending_count(const LspServer* server) {
    return server->pending.len / static_cast(u64, sizeof(LspPending));
}

/**
 * reset all buffers and page lists owned by a fresh server slot.
 */
static ExecStatus server_init(LspServer* server) {
    *server = (LspServer){ 0 };
    heap_buf_init(&server->root);
    heap_buf_init(&server->command);
    heap_buf_init(&server->name);
    heap_buf_init(&server->settings);
    heap_buf_init(&server->log);
    heap_buf_init(&server->pending);
    heap_buf_init(&server->completion_triggers);
    heap_buf_init(&server->signature_triggers);
    server->proc = nullptr;
    TRY(page_list_create(allocator_heap(), &server->in));
    return page_list_create(allocator_heap(), &server->out);
}

/**
 * append text wrapped in POSIX single quotes, escaping embedded single quotes.
 */
static ExecStatus append_quoted(HeapBuf* target, ByteSlice text) {
    TRY(heap_buf_append(target, "'", 1));
    for (u64 index = 0; index < text.len; index += 1U) {
        if (text.ptr[index] == '\'') {
            TRY(heap_buf_append(target, "'\\''", 4));
        } else {
            TRY(heap_buf_append(target, &text.ptr[index], 1));
        }
    }
    return heap_buf_append(target, "'", 1);
}

/**
 * build the shell command line changing into root before executing command.
 */
static ExecStatus build_launch_line(HeapBuf* line, ByteSlice command, ByteSlice root) {
    TRY(heap_buf_append(line, "cd ", 3));
    TRY(append_quoted(line, root));
    TRY(heap_buf_append(line, " && ", 4));
    return heap_buf_append(line, command.ptr, command.len);
}

/**
 * spawn command in directory root with piped stdio streams and enter starting state.
 */
[[nodiscard]] ExecStatus lsp_server_start(LspServer* server, ByteSlice command, ByteSlice root) {
    assert(server != nullptr);
    ExecStatus status = server_init(server);
    HeapBuf line = { 0 };
    heap_buf_init(&line);
    if (status == STATUS_OK) {
        status = build_launch_line(&line, command, root);
    }
    if (status == STATUS_OK) {
        status =
            process_spawn(allocator_heap(), slice_from_parts(line.data, line.len), &server->proc);
    }
    heap_buf_destroy(&line);
    if (status != STATUS_OK) {
        lsp_server_release(server);
        return status;
    }
    status = lsp_server_transition(&server->state, LSP_SRV_EVT_START);
    if (status != STATUS_OK) {
        lsp_server_release(server);
        return status;
    }
    server->next_id = 1;
    return STATUS_OK;
}

/**
 * kill and reap the child process if live and release every owned buffer.
 */
void lsp_server_release(LspServer* server) {
    assert(server != nullptr);
    static_cast(void, lsp_server_transition(&server->state, LSP_SRV_EVT_RESET));
    process_destroy(server->proc);
    server->proc = nullptr;
    heap_buf_destroy(&server->root);
    heap_buf_destroy(&server->command);
    heap_buf_destroy(&server->name);
    heap_buf_destroy(&server->settings);
    heap_buf_destroy(&server->log);
    heap_buf_destroy(&server->pending);
    heap_buf_destroy(&server->completion_triggers);
    heap_buf_destroy(&server->signature_triggers);
    page_list_destroy(server->in);
    page_list_destroy(server->out);
    *server = (LspServer){ 0 };
}

/**
 * frame a pre-serialized JSON body and append it to the outbound queue.
 */
[[nodiscard]] ExecStatus lsp_server_send_body(LspServer* server, const PageList* body) {
    u64 body_len = page_list_length(body);
    if (page_list_length(server->out) + body_len > LSP_OUT_MAX_BYTES) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(lsp_frame_write_header(server->out, body_len));
    for (u64 offset = 0; offset < body_len;) {
        ByteSlice chunk = page_list_chunk(body, offset);
        TRY(page_list_append(server->out, chunk));
        offset += chunk.len;
    }
    return STATUS_OK;
}

/**
 * serialize a JSON message and append its framed bytes to the outbound queue.
 */
[[nodiscard]] ExecStatus lsp_server_send(LspServer* server, const LspJson* message) {
    PageList* body = nullptr;
    TRY(page_list_create(allocator_heap(), &body));
    ExecStatus status = lsp_json_serialize(message, body);
    if (status == STATUS_OK) {
        status = lsp_server_send_body(server, body);
    }
    page_list_destroy(body);
    return status;
}

/**
 * append bytes to the capped diagnostic log, dropping oldest bytes when full.
 */
static void log_append(LspServer* server, const u8* data, u64 length) {
    if (length >= LSP_STDERR_LOG_CAP) {
        server->log.len = 0;
        data += length - LSP_STDERR_LOG_CAP;
        length = LSP_STDERR_LOG_CAP;
    }
    if (server->log.len + length > LSP_STDERR_LOG_CAP) {
        u64 drop = server->log.len + length - LSP_STDERR_LOG_CAP;
        core_memmove(server->log.data, server->log.data + drop, server->log.len - drop);
        server->log.len -= drop;
    }
    if (heap_buf_append(&server->log, data, length) != STATUS_OK) {
        server->log.len = 0;
    }
}

/**
 * append text to the server's capped diagnostic log buffer.
 */
void lsp_server_log(LspServer* server, ByteSlice text) {
    log_append(server, text.ptr, text.len);
}

/**
 * drain available stderr bytes from the child process into the capped log.
 */
static void pump_stderr(LspServer* server) {
    u8 chunk[STDERR_READ_BYTES];
    for (;;) {
        ProcIo result = process_read(server->proc, PROC_STDERR, chunk, sizeof(chunk));
        if (result.status == PROC_IO_OK) {
            log_append(server, chunk, result.count);
            continue;
        }
        if (result.status != PROC_IO_AGAIN) {
            process_close_stream(server->proc, PROC_STDERR);
        }
        return;
    }
}

/**
 * drain up to READ_BUDGET_BYTES from child stdout into the inbound page list.
 */
static void pump_stdout(LspServer* server) {
    u64 budget = READ_BUDGET_BYTES;
    while (budget > 0 && process_stream_fd(server->proc, PROC_STDOUT) >= 0) {
        MutByteSlice room = { 0 };
        if (page_list_tail(server->in, &room) != STATUS_OK) {
            server->io_dead = true;
            return;
        }
        ProcIo result =
            process_read(server->proc, PROC_STDOUT, room.ptr, min_u64(room.len, budget));
        if (result.status == PROC_IO_OK) {
            page_list_commit(server->in, result.count);
            budget -= result.count;
            continue;
        }
        if (result.status != PROC_IO_AGAIN) {
            process_close_stream(server->proc, PROC_STDOUT);
            server->io_dead = true;
        }
        return;
    }
}

/**
 * write as many queued outbound bytes as the child stdin pipe currently accepts.
 */
static void flush_out(LspServer* server) {
    u64 out_len = page_list_length(server->out);
    while (server->out_off < out_len && process_stream_fd(server->proc, PROC_STDIN) >= 0) {
        ByteSlice chunk = page_list_chunk(server->out, server->out_off);
        ProcIo result = process_write(server->proc, chunk);
        if (result.status == PROC_IO_AGAIN) {
            return;
        }
        if (result.status != PROC_IO_OK) {
            process_close_stream(server->proc, PROC_STDIN);
            server->io_dead = true;
            return;
        }
        server->out_off += result.count;
    }
    if (server->out_off >= out_len) {
        page_list_clear(server->out);
        server->out_off = 0;
    }
}

/**
 * perform non-blocking stderr, stdout, and stdin pipe transfers for a server.
 */
void lsp_server_pump(LspServer* server) {
    assert(server != nullptr);
    pump_stderr(server);
    pump_stdout(server);
    flush_out(server);
}

/**
 * return true when outbound bytes are queued and stdin remains writable.
 */
bool lsp_server_wants_write(const LspServer* server) {
    return server->out_off < page_list_length(server->out)
           && process_stream_fd(server->proc, PROC_STDIN) >= 0;
}

/**
 * return true when unread bytes remain buffered in the inbound page list.
 */
bool lsp_server_has_buffered(const LspServer* server) {
    return page_list_length(server->in) > server->in_off;
}

/**
 * discard consumed inbound pages once fully drained or past the compaction threshold.
 */
static void compact_in(LspServer* server) {
    u64 in_len = page_list_length(server->in);
    if (server->in_off >= in_len) {
        page_list_clear(server->in);
        server->in_off = 0;
        return;
    }
    if (server->in_off < COMPACT_BYTES) {
        return;
    }
    PageList* fresh = nullptr;
    ExecStatus status = page_list_create(allocator_heap(), &fresh);
    for (u64 offset = server->in_off; status == STATUS_OK && offset < in_len;) {
        ByteSlice chunk = page_list_chunk(server->in, offset);
        status = page_list_append(fresh, chunk);
        offset += chunk.len;
    }
    if (status != STATUS_OK) {
        page_list_destroy(fresh);
        return;
    }
    page_list_destroy(server->in);
    server->in = fresh;
    server->in_off = 0;
}

/**
 * release partial message state and return the given failure code.
 */
static LspNext fail_next(LspMessage* out, LspNext reason) {
    lsp_message_free(out);
    return reason;
}

/**
 * parse the next complete inbound JSON-RPC message; caller frees it with lsp_message_free.
 */
LspNext lsp_server_next(LspServer* server, LspMessage* out) {
    assert(server != nullptr);
    assert(out != nullptr);
    *out = (LspMessage){ 0 };
    LspFrame frame = { 0 };
    LspFrameStatus frame_status = lsp_frame_parse(server->in, server->in_off, &frame);
    switch (frame_status) {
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
    if (heap_buf_resize(&out->body, frame.body_len + YYJSON_PADDING_SIZE) != STATUS_OK) {
        return fail_next(out, LSP_NEXT_ERR_OOM);
    }
    page_list_read(server->in, frame.body_off, out->body.data, frame.body_len);
    core_memset(out->body.data + frame.body_len, 0, YYJSON_PADDING_SIZE);
    server->in_off = frame.body_off + frame.body_len;
    yyjson_read_err read_err = { 0 };
    out->doc = yyjson_read_opts(
        reinterpret_cast(char*, out->body.data), static_cast(usize, frame.body_len),
        YYJSON_READ_INSITU, lsp_json_alc(), &read_err
    );
    compact_in(server);
    if (out->doc == nullptr) {
        if (read_err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION) {
            return fail_next(out, LSP_NEXT_ERR_OOM);
        }
        return fail_next(out, LSP_NEXT_ERR_JSON);
    }
    out->root = yyjson_doc_get_root(out->doc);
    return LSP_NEXT_MESSAGE;
}

/**
 * release memory owned by a decoded inbound message.
 */
void lsp_message_free(LspMessage* message) {
    if (message->doc != nullptr) {
        yyjson_doc_free(message->doc);
    }
    heap_buf_destroy(&message->body);
    *message = (LspMessage){ 0 };
}

/**
 * record a pending outbound request and assign its monotonically increasing identifier.
 */
[[nodiscard]] ExecStatus lsp_server_add_pending(
    LspServer* server,
    LspPendingSpec spec,
    u64* out_id
) {
    if (lsp_server_pending_count(server) >= LSP_PENDING_MAX) {
        return STATUS_ERR_BUSY;
    }
    LspPending entry = {
        .id = server->next_id,
        .data = spec.data,
        .buffer = spec.buffer,
        .doc_version = spec.doc_version,
        .kind = spec.kind,
        .cancelled = false,
    };
    TRY(heap_buf_append(&server->pending, &entry, sizeof(entry)));
    server->next_id += 1U;
    *out_id = entry.id;
    return STATUS_OK;
}

/**
 * copy a pending request entry by id; return false when absent or cancelled.
 */
bool lsp_server_find_pending(const LspServer* server, u64 id, LspPending* out) {
    const LspPending* items = reinterpret_cast(const LspPending*, server->pending.data);
    u64 count = lsp_server_pending_count(server);
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].id == id) {
            *out = items[index];
            return !items[index].cancelled;
        }
    }
    return false;
}

/**
 * remove and return a pending request entry by id; return false when absent.
 */
bool lsp_server_take_pending(LspServer* server, u64 id, LspPending* out) {
    LspPending* items = pending_items(server);
    u64 count = lsp_server_pending_count(server);
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].id != id) {
            continue;
        }
        *out = items[index];
        core_memmove(
            &items[index], &items[index + 1U],
            (count - index - 1U) * static_cast(u64, sizeof(LspPending))
        );
        server->pending.len -= static_cast(u64, sizeof(LspPending));
        return true;
    }
    return false;
}

/**
 * send a cancel notification and mark the pending entry so late replies are dropped.
 */
[[nodiscard]] ExecStatus lsp_server_cancel(LspServer* server, u64 id) {
    LspPending* items = pending_items(server);
    u64 count = lsp_server_pending_count(server);
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index].id != id || items[index].cancelled) {
            continue;
        }
        items[index].cancelled = true;
        LspJson message = { 0 };
        yyjson_mut_val* params = nullptr;
        ExecStatus status =
            lsp_json_begin_notification(&message, SLICE_LIT("$/cancelRequest"), &params);
        if (status == STATUS_OK && !yyjson_mut_obj_add_uint(message.doc, params, "id", id)) {
            status = STATUS_ERR_OOM;
        }
        if (status == STATUS_OK) {
            status = lsp_server_send(server, &message);
        }
        lsp_json_free(&message);
        return status;
    }
    return STATUS_ERR_NOT_FOUND;
}
