/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-29
 */
#include "lsp/feature.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "feature_internal.h"
#include "host_internal.h"
#include "json.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp/mirror.h"
#include "lsp/ui.h"
#include "text/utf8.h"

#include <yyjson.h>

static constexpr u32 SNIPPET_DEPTH_MAX = 32;
static constexpr u32 TRIGGER_KIND_INVOKED = 1;
static constexpr u32 TRIGGER_KIND_CHARACTER = 2;
static constexpr u32 TRIGGER_KIND_INCOMPLETE = 3;
static constexpr u32 COMP_KIND_MAX = 25;
static constexpr u32 LFEAT_COMP_ITEMS_MAX = 2000;
static constexpr u32 LFEAT_COMP_EXTRA_MAX = 32;
static constexpr u32 LFEAT_COMP_STRINGS_MAX = 4U * 1024U * 1024U;

typedef struct {
    u32 offset;
    u32 length;
} TextSpan;

typedef struct {
    u32 start_line;
    u32 start_char;
    u32 end_line;
    u32 end_char;
    TextSpan text;
} RawExtra;

typedef struct {
    TextSpan label;
    TextSpan filter;
    TextSpan detail;
    TextSpan insert_text;
    u32 back;
    u32 fwd;
    u32 extra_offset;
    u32 extra_count;
    u8 kind;
} RawItem;

typedef struct {
    ByteBuffer* strings;
    ByteBuffer* items;
    ByteBuffer* extras;
    const LspDoc* doc;
    LspEncoding enc;
    LspCompletionCursor cursor;
} CompBuild;

/**
 * return true when ch is an ASCII decimal digit.
 */
static bool is_digit(u8 byte) {
    return byte >= '0' && byte <= '9';
}

/**
 * return true when byte is an ASCII letter or underscore.
 */
static bool is_name_start(u8 byte) {
    if (byte >= 'a' && byte <= 'z') {
        return true;
    }
    if (byte >= 'A' && byte <= 'Z') {
        return true;
    }
    return byte == '_';
}

/**
 * return true when byte is an identifier character.
 */
static bool is_name_char(u8 byte) {
    return is_name_start(byte) || is_digit(byte);
}

/**
 * return true when scalar represents a word character for completion retriggering.
 */
static bool is_word_scalar(u32 scalar) {
    if (scalar >= 0x80U) {
        return true;
    }
    return is_name_char(narrow_u8(scalar));
}

/**
 * append a single byte to out.
 */
static ExecStatus put_byte(ByteBuffer* out, u8 byte) {
    return byte_buffer_append(out, slice_from_parts(&byte, 1));
}

/**
 * consume "${" followed by a tabstop or variable header and report whether a default exists.
 */
static u64 snippet_open_brace(ByteSlice input, u64 start, bool* out_has_default) {
    u64 index = start + 2U;
    *out_has_default = false;
    if (index < input.len && is_digit(input.ptr[index])) {
        while (index < input.len && is_digit(input.ptr[index])) {
            index += 1U;
        }
    } else {
        while (index < input.len && is_name_char(input.ptr[index])) {
            index += 1U;
        }
    }
    if (index < input.len && input.ptr[index] == ':') {
        *out_has_default = true;
        return (index + 1U) - start;
    }
    return index - start;
}

/**
 * consume a snippet choice expression, appending its first entry to out.
 */
static ExecStatus consume_choice(ByteSlice input, u64* io_index, ByteBuffer* out) {
    u64 index = *io_index + 1U;
    while (index < input.len) {
        u8 ch = input.ptr[index];
        if (ch == ',' || ch == '|') {
            break;
        }
        TRY(put_byte(out, ch));
        index += 1U;
    }
    while (index + 1U < input.len) {
        if (input.ptr[index] == '|' && input.ptr[index + 1U] == '}') {
            break;
        }
        index += 1U;
    }
    if (index + 2U <= input.len) {
        *io_index = index + 2U;
    } else {
        *io_index = input.len;
    }
    return STATUS_OK;
}

/**
 * consume a snippet escape sequence at index when pointing to an escapable character.
 */
static bool is_snippet_escape(ByteSlice input, u64 index) {
    if (index + 1U >= input.len || input.ptr[index] != '\\') {
        return false;
    }
    u8 next = input.ptr[index + 1U];
    if (next == '$' || next == '}') {
        return true;
    }
    return next == '\\';
}

/**
 * handle a "${...}" snippet placeholder, choice, or variable expression.
 */
static ExecStatus consume_brace(ByteSlice input, u64* io_index, u32* io_depth, ByteBuffer* out) {
    bool has_default = false;
    u64 used = snippet_open_brace(input, *io_index, &has_default);
    if (has_default && *io_depth < SNIPPET_DEPTH_MAX) {
        *io_depth += 1U;
        *io_index += used;
        return STATUS_OK;
    }
    if (*io_index + used < input.len && input.ptr[*io_index + used] == '|') {
        *io_index += used;
        return consume_choice(input, io_index, out);
    }
    u64 index = *io_index + used;
    while (index < input.len && input.ptr[index] != '}') {
        index += 1U;
    }
    if (index < input.len) {
        *io_index = index + 1U;
    } else {
        *io_index = input.len;
    }
    return STATUS_OK;
}

/**
 * flatten an LSP snippet string into plain inserted text.
 */
static bool is_dollar_next(ByteSlice input, u64 index, u8 expected) {
    if (index + 1U >= input.len || input.ptr[index] != '$') {
        return false;
    }
    return input.ptr[index + 1U] == expected;
}

/**
 * return true when index starts a numeric tabstop token.
 */
static bool is_dollar_digit(ByteSlice input, u64 index) {
    if (index + 1U >= input.len || input.ptr[index] != '$') {
        return false;
    }
    return is_digit(input.ptr[index + 1U]);
}

/**
 * return true when index starts a named snippet variable token.
 */
static bool is_dollar_name(ByteSlice input, u64 index) {
    if (index + 1U >= input.len || input.ptr[index] != '$') {
        return false;
    }
    return is_name_start(input.ptr[index + 1U]);
}

/**
 * flatten an LSP snippet string into plain inserted text.
 */
static ExecStatus snippet_to_plain(ByteSlice input, ByteBuffer* out) {
    u32 depth = 0;
    u64 index = 0;
    while (index < input.len) {
        u8 byte = input.ptr[index];
        if (is_snippet_escape(input, index)) {
            TRY(put_byte(out, input.ptr[index + 1U]));
            index += 2U;
        } else if (byte == '}' && depth > 0) {
            depth -= 1U;
            index += 1U;
        } else if (is_dollar_next(input, index, '{')) {
            TRY(consume_brace(input, &index, &depth, out));
        } else if (is_dollar_digit(input, index)) {
            index += 1U;
            while (index < input.len && is_digit(input.ptr[index])) {
                index += 1U;
            }
        } else if (is_dollar_name(input, index)) {
            index += 1U;
            while (index < input.len && is_name_char(input.ptr[index])) {
                index += 1U;
            }
        } else {
            TRY(put_byte(out, byte));
            index += 1U;
        }
    }
    return STATUS_OK;
}

/**
 * return true when scalar matches any length-prefixed UTF-8 trigger entry.
 */
static bool is_trigger(const ByteBuffer* triggers, u32 scalar) {
    u8 encoded[4];
    u8 length = utf8_encode(scalar, encoded);
    ByteSlice bytes = byte_buffer_slice(triggers);
    u64 offset = 0;
    while (offset < bytes.len) {
        u64 entry_len = bytes.ptr[offset];
        ByteSlice entry = slice_from_parts(bytes.ptr + offset + 1U, entry_len);
        if (entry_len == length && slice_eq(entry, slice_from_parts(encoded, length))) {
            return true;
        }
        offset += entry_len + 1U;
    }
    return false;
}

/**
 * copy text (or flattened snippet text) into build->strings and return its byte span.
 */
static ExecStatus store_text(CompBuild* build, ByteSlice text, bool snippet, TextSpan* out) {
    u64 cur_len = byte_buffer_length(build->strings);
    if (cur_len + text.len > LFEAT_COMP_STRINGS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 offset = narrow_u32(cur_len);
    ExecStatus status = STATUS_OK;
    if (snippet) {
        status = snippet_to_plain(text, build->strings);
    } else {
        status = byte_buffer_append(build->strings, text);
    }
    if (status == STATUS_OK) {
        *out = (TextSpan){
            .offset = offset,
            .length = narrow_u32(byte_buffer_length(build->strings) - offset),
        };
    }
    return status;
}

/**
 * return true when range stays on the request line and covers the request cursor.
 */
static bool range_on_request_line(
    const CompBuild* build,
    yyjson_val* range,
    u64* out_start,
    u64* out_end
) {
    LfRange parsed = { 0 };
    if (!lfeat_read_range(range, &parsed)) {
        return false;
    }
    if (parsed.start.line != parsed.end.line) {
        return false;
    }
    if (parsed.start.line >= lsp_mirror_line_count(&build->doc->mirror)) {
        return false;
    }
    u64 start = lsp_mirror_to_byte(&build->doc->mirror, build->enc, parsed.start);
    u64 end = lsp_mirror_to_byte(&build->doc->mirror, build->enc, parsed.end);
    if (start < build->cursor.line_start || end > build->cursor.line_end) {
        return false;
    }
    if (start > build->cursor.head || end < build->cursor.head) {
        return false;
    }
    *out_start = start;
    *out_end = end;
    return true;
}

/**
 * parse additionalTextEdits for one completion item into build->extras.
 */
static ExecStatus add_extras(CompBuild* build, RawItem* item, yyjson_val* edits) {
    item->extra_offset =
        narrow_u32(byte_buffer_length(build->extras) / static_cast(u64, sizeof(RawExtra)));
    if (!yyjson_is_arr(edits)) {
        return STATUS_OK;
    }
    yyjson_arr_iter iter = yyjson_arr_iter_with(edits);
    yyjson_val* entry = nullptr;
    while (item->extra_count < LFEAT_COMP_EXTRA_MAX) {
        entry = yyjson_arr_iter_next(&iter);
        if (entry == nullptr) {
            break;
        }
        LfRange parsed = { 0 };
        if (!lfeat_read_range(lsp_json_get(entry, "range"), &parsed)) {
            continue;
        }
        RawExtra extra = {
            .start_line = parsed.start.line,
            .start_char = parsed.start.character,
            .end_line = parsed.end.line,
            .end_char = parsed.end.character,
        };
        TRY(store_text(build, lsp_json_slice(lsp_json_get(entry, "newText")), false, &extra.text));
        TRY(byte_buffer_append(
            build->extras,
            slice_from_parts(reinterpret_cast(const u8*, &extra), static_cast(u64, sizeof(extra)))
        ));
        item->extra_count += 1U;
    }
    return STATUS_OK;
}

/**
 * apply a textEdit range override onto item when it fits the request line.
 */
static void apply_text_edit(
    const CompBuild* build,
    yyjson_val* entry,
    RawItem* item,
    ByteSlice* io_text
) {
    if (!yyjson_is_obj(entry)) {
        return;
    }
    yyjson_val* range = lsp_json_get(entry, "range");
    if (range == nullptr) {
        range = lsp_json_get(entry, "insert");
    }
    u64 start = 0;
    u64 end = 0;
    if (range_on_request_line(build, range, &start, &end)) {
        item->back = narrow_u32(build->cursor.head - start);
        item->fwd = narrow_u32(end - build->cursor.head);
        *io_text = lsp_json_slice(lsp_json_get(entry, "newText"));
    }
}

/**
 * parse one JSON CompletionItem into build->items and build->strings.
 */
static ExecStatus add_item(CompBuild* build, yyjson_val* value) {
    ByteSlice label = lsp_json_slice(lsp_json_get(value, "label"));
    if (label.len == 0) {
        return STATUS_OK;
    }
    RawItem item = { .back = build->cursor.word_back };
    u32 kind = 0;
    if (lsp_json_u32(lsp_json_get(value, "kind"), &kind) && kind <= COMP_KIND_MAX) {
        item.kind = narrow_u8(kind);
    }
    u32 format = 0;
    bool snippet = lsp_json_u32(lsp_json_get(value, "insertTextFormat"), &format) && format == 2U;
    TRY(store_text(build, label, false, &item.label));
    ByteSlice filter = lsp_json_slice(lsp_json_get(value, "filterText"));
    if (filter.len > 0) {
        TRY(store_text(build, filter, false, &item.filter));
    } else {
        item.filter = item.label;
    }
    ByteSlice detail = slice_take(lsp_json_slice(lsp_json_get(value, "detail")), 80);
    TRY(store_text(build, detail, false, &item.detail));
    ByteSlice text = lsp_json_slice(lsp_json_get(value, "insertText"));
    if (text.len == 0) {
        text = label;
    }
    apply_text_edit(build, lsp_json_get(value, "textEdit"), &item, &text);
    TRY(store_text(build, text, snippet, &item.insert_text));
    TRY(add_extras(build, &item, lsp_json_get(value, "additionalTextEdits")));
    return byte_buffer_append(
        build->items,
        slice_from_parts(reinterpret_cast(const u8*, &item), static_cast(u64, sizeof(item)))
    );
}

/**
 * resolve a TextSpan inside build->strings into a ByteSlice.
 */
static ByteSlice span_slice(const CompBuild* build, TextSpan span) {
    return slice_from_parts(byte_buffer_data(build->strings) + span.offset, span.length);
}

/**
 * materialize DTO arrays and deliver a completed completion batch through the host ui port.
 */
static ExecStatus deliver_build(Lsp* lsp, const CompBuild* build, bool incomplete) {
    u32 item_count =
        narrow_u32(byte_buffer_length(build->items) / static_cast(u64, sizeof(RawItem)));
    u32 extra_count =
        narrow_u32(byte_buffer_length(build->extras) / static_cast(u64, sizeof(RawExtra)));
    ByteBuffer* dto_items = nullptr;
    ByteBuffer* dto_extras = nullptr;
    ExecStatus status = byte_buffer_create(lsp->allocator, 0, &dto_items);
    if (status == STATUS_OK) {
        status = byte_buffer_create(lsp->allocator, 0, &dto_extras);
    }
    const RawItem* raw_items = reinterpret_cast(
        const RawItem*, reinterpret_cast(const void*, byte_buffer_data(build->items))
    );
    const RawExtra* raw_extras = reinterpret_cast(
        const RawExtra*, reinterpret_cast(const void*, byte_buffer_data(build->extras))
    );
    for (u32 index = 0; status == STATUS_OK && index < extra_count; index += 1U) {
        LspCompletionExtra entry = {
            .start_line = raw_extras[index].start_line,
            .start_char = raw_extras[index].start_char,
            .end_line = raw_extras[index].end_line,
            .end_char = raw_extras[index].end_char,
            .text = span_slice(build, raw_extras[index].text),
        };
        status = byte_buffer_append(
            dto_extras,
            slice_from_parts(reinterpret_cast(const u8*, &entry), static_cast(u64, sizeof(entry)))
        );
    }
    for (u32 index = 0; status == STATUS_OK && index < item_count; index += 1U) {
        LspCompletionItem entry = {
            .label = span_slice(build, raw_items[index].label),
            .filter = span_slice(build, raw_items[index].filter),
            .detail = span_slice(build, raw_items[index].detail),
            .insert_text = span_slice(build, raw_items[index].insert_text),
            .back = raw_items[index].back,
            .fwd = raw_items[index].fwd,
            .extra_offset = raw_items[index].extra_offset,
            .extra_count = raw_items[index].extra_count,
            .kind = raw_items[index].kind,
        };
        status = byte_buffer_append(
            dto_items,
            slice_from_parts(reinterpret_cast(const u8*, &entry), static_cast(u64, sizeof(entry)))
        );
    }
    if (status == STATUS_OK) {
        LspCompletionBatch batch = {
            .items = reinterpret_cast(
                const LspCompletionItem*, reinterpret_cast(const void*, byte_buffer_data(dto_items))
            ),
            .count = item_count,
            .extras = reinterpret_cast(
                const LspCompletionExtra*,
                reinterpret_cast(const void*, byte_buffer_data(dto_extras))
            ),
            .extra_count = extra_count,
            .incomplete = incomplete,
        };
        status = lsp->host.ui.deliver_completions(lsp->host.context, &batch);
    }
    byte_buffer_destroy(dto_extras);
    byte_buffer_destroy(dto_items);
    return status;
}

/**
 * release temporary buffers accumulated while parsing a completion response.
 */
static void build_destroy(CompBuild* build) {
    byte_buffer_destroy(build->extras);
    byte_buffer_destroy(build->items);
    byte_buffer_destroy(build->strings);
}

/**
 * parse a completion response and deliver it to the host completion popup.
 */
void lfeat_on_completion(
    Lsp* lsp,
    u32 server_index,
    const LspPending* pending,
    yyjson_val* result
) {
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view) || !view.in_insert) {
        return;
    }
    if (!lfeat_answer_in_place(lsp, pending)) {
        return;
    }
    LspCompletionCursor cursor = { 0 };
    if (!lsp->host.docs.completion_cursor(lsp->host.context, &cursor)) {
        return;
    }
    CompBuild build = {
        .doc = host_doc_of(lsp, view.buffer_id),
        .enc = lsp->servers[server_index].enc,
        .cursor = cursor,
    };
    Allocator allocator = lsp->allocator;
    ExecStatus status = byte_buffer_create(allocator, 0, &build.strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &build.items);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &build.extras);
    }
    yyjson_val* list = result;
    bool incomplete = false;
    if (yyjson_is_obj(result)) {
        list = lsp_json_get(result, "items");
        incomplete = yyjson_get_bool(lsp_json_get(result, "isIncomplete"));
    }
    if (status == STATUS_OK && yyjson_is_arr(list)) {
        yyjson_arr_iter iter = yyjson_arr_iter_with(list);
        yyjson_val* item = nullptr;
        while (status == STATUS_OK) {
            u64 count = byte_buffer_length(build.items) / static_cast(u64, sizeof(RawItem));
            if (count >= LFEAT_COMP_ITEMS_MAX) {
                break;
            }
            item = yyjson_arr_iter_next(&iter);
            if (item == nullptr) {
                break;
            }
            status = add_item(&build, item);
        }
    }
    if (status == STATUS_OK) {
        status = deliver_build(lsp, &build, incomplete);
    }
    build_destroy(&build);
    if (status == STATUS_ERR_OVERFLOW) {
        host_say(lsp, "completion list too large");
    } else if (status != STATUS_OK) {
        host_say(lsp, "out of memory");
    }
}

/**
 * return true when the focused buffer has a ready server offering completion.
 */
[[nodiscard]] bool lfeat_can_complete(Lsp* lsp) {
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return false;
    }
    const LspDoc* document = host_doc_of(lsp, view.buffer_id);
    const LspServer* server = lsp_server_of(lsp, view.buffer_id);
    if (server == nullptr || document->state != LSP_DOC_OPEN) {
        return false;
    }
    return (server->caps & LSP_CAP_COMPLETION) == LSP_CAP_COMPLETION;
}

/**
 * send a textDocument/completion request with triggerKind and optional trigger character.
 */
static ExecStatus request_completion(Lsp* lsp, u32 trigger_kind, u32 scalar) {
    LfCtx context = { 0 };
    if (!lfeat_context(lsp, LSP_CAP_COMPLETION, "completion", &context)) {
        return STATUS_OK;
    }
    LspUi* ui = host_ui(lsp);
    lfeat_supersede(lsp, &ui->comp_req);
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = LSP_REQ_COMPLETION,
        .method = "textDocument/completion",
        .data = lsp_pending_cursor(context.head),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    yyjson_mut_val* req_ctx = yyjson_mut_obj_add_obj(request.json.doc, params, "context");
    bool ok = lfeat_add_position(&request, params, "position", &context, context.head);
    if (ok) {
        ok = req_ctx != nullptr
             && yyjson_mut_obj_add_uint(request.json.doc, req_ctx, "triggerKind", trigger_kind);
    }
    if (ok && trigger_kind == TRIGGER_KIND_CHARACTER) {
        u8 encoded[4];
        u8 length = utf8_encode(scalar, encoded);
        ok = lsp_json_add_text(
                 &request.json, req_ctx, "triggerCharacter", slice_from_parts(encoded, length)
             )
             == STATUS_OK;
    }
    if (!ok) {
        lsp_request_abort(lsp, &request);
        host_say(lsp, "cannot build the request");
        return STATUS_OK;
    }
    if (trigger_kind == TRIGGER_KIND_CHARACTER) {
        LspCompletionBatch update = { .clear_manual = true };
        static_cast(void, lsp->host.ui.update_completions(lsp->host.context, &update));
    }
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = &ui->comp_req,
        .kind = LSP_REQ_COMPLETION,
    };
    return lfeat_send(send);
}

/**
 * request completion at the primary cursor while in insert mode.
 */
[[nodiscard]] ExecStatus lfeat_complete(Lsp* lsp) {
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view) || !view.in_insert) {
        return STATUS_OK;
    }
    return request_completion(lsp, TRIGGER_KIND_INVOKED, 0);
}

/**
 * convert a UTF-16 code-unit offset inside text into a UTF-8 byte offset.
 */
static u32 utf8_from_utf16_off(ByteSlice text, u32 units) {
    u64 offset = 0;
    u32 seen = 0;
    while (offset < text.len && seen < units) {
        TextToken token = { 0 };
        if (!utf8_decode_next(text, offset, &token)) {
            break;
        }
        if (token.codepoint >= 0x10000U) {
            seen += 2U;
        } else {
            seen += 1U;
        }
        offset += token.byte_len;
    }
    return narrow_u32(offset);
}

/**
 * compute the active parameter highlight byte span inside label.
 */
static void sig_highlight(yyjson_val* param, ByteSlice label, u32* out_start, u32* out_end) {
    yyjson_val* plabel = lsp_json_get(param, "label");
    *out_start = 0;
    *out_end = 0;
    if (yyjson_is_arr(plabel) && yyjson_arr_size(plabel) == 2U) {
        u32 start_u16 = 0;
        u32 end_u16 = 0;
        bool ok = lsp_json_u32(yyjson_arr_get(plabel, 0), &start_u16);
        if (ok) {
            ok = lsp_json_u32(yyjson_arr_get(plabel, 1), &end_u16);
        }
        if (ok && start_u16 <= end_u16) {
            *out_start = utf8_from_utf16_off(label, start_u16);
            *out_end = utf8_from_utf16_off(label, end_u16);
        }
        return;
    }
    if (!yyjson_is_str(plabel)) {
        return;
    }
    ByteSlice needle = lsp_json_slice(plabel);
    if (needle.len == 0) {
        return;
    }
    for (u64 index = 0; index + needle.len <= label.len; index += 1U) {
        if (slice_eq(slice_sub(label, index, index + needle.len), needle)) {
            *out_start = narrow_u32(index);
            *out_end = narrow_u32(index + needle.len);
            return;
        }
    }
}

/**
 * parse a signature help response and display it through the host ui port.
 */
void lfeat_on_signature(Lsp* lsp, u32 server_index, const LspPending* pending, yyjson_val* result) {
    static_cast(void, server_index);
    if (!lsp_response_current(lsp, pending) || !lfeat_focus_is(lsp, pending->buffer)) {
        return;
    }
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view) || !view.in_editor_mode) {
        return;
    }
    yyjson_val* sigs = lsp_json_get(result, "signatures");
    if (!yyjson_is_arr(sigs) || yyjson_arr_size(sigs) == 0) {
        lsp->host.ui.show_signature(lsp->host.context, slice_empty(), 0, 0);
        return;
    }
    u32 active = 0;
    bool has_active = lsp_json_u32(lsp_json_get(result, "activeSignature"), &active);
    if (!has_active || active >= yyjson_arr_size(sigs)) {
        active = 0;
    }
    yyjson_val* one = yyjson_arr_get(sigs, active);
    ByteSlice label =
        slice_take(lsp_json_slice(lsp_json_get(one, "label")), LSP_SIGNATURE_MAX_BYTES);
    if (label.len == 0) {
        lsp->host.ui.show_signature(lsp->host.context, slice_empty(), 0, 0);
        return;
    }
    u32 param_idx = UINT32_MAX;
    if (!lsp_json_u32(lsp_json_get(one, "activeParameter"), &param_idx)) {
        if (!lsp_json_u32(lsp_json_get(result, "activeParameter"), &param_idx)) {
            param_idx = UINT32_MAX;
        }
    }
    yyjson_val* params = lsp_json_get(one, "parameters");
    u32 hl_start = 0;
    u32 hl_end = 0;
    if (yyjson_is_arr(params) && param_idx < yyjson_arr_size(params)) {
        sig_highlight(yyjson_arr_get(params, param_idx), label, &hl_start, &hl_end);
    }
    lsp->host.ui.show_signature(lsp->host.context, label, hl_start, hl_end);
}

/**
 * request signature help at the primary cursor.
 */
[[nodiscard]] ExecStatus lfeat_signature(Lsp* lsp) {
    LfCtx context = { 0 };
    if (!lfeat_context(lsp, LSP_CAP_SIGNATURE, "signature help", &context)) {
        return STATUS_OK;
    }
    LspUi* ui = host_ui(lsp);
    lfeat_supersede(lsp, &ui->sig_req);
    LspRequest request = { 0 };
    yyjson_mut_val* params = nullptr;
    LfBeginSpec begin = {
        .lsp = lsp,
        .context = &context,
        .kind = LSP_REQ_SIGNATURE,
        .method = "textDocument/signatureHelp",
        .data = lsp_pending_cursor(context.head),
    };
    if (!lfeat_begin(begin, &request, &params)) {
        return STATUS_OK;
    }
    if (!lfeat_add_position(&request, params, "position", &context, context.head)) {
        lsp_request_abort(lsp, &request);
        return STATUS_OK;
    }
    LfSendSpec send = {
        .lsp = lsp,
        .context = &context,
        .request = &request,
        .slot = &ui->sig_req,
        .kind = LSP_REQ_SIGNATURE,
    };
    return lfeat_send(send);
}

/**
 * cancel superseded requests and fire trigger-character requests after typing scalar.
 */
[[nodiscard]] ExecStatus lfeat_text_typed(Lsp* lsp, u32 scalar) {
    LspUi* ui = host_ui(lsp);
    lfeat_supersede(lsp, &ui->comp_req);
    lfeat_supersede(lsp, &ui->sig_req);
    LspViewSnapshot view = { 0 };
    if (!lsp->host.docs.focused_view(lsp->host.context, &view)) {
        return STATUS_OK;
    }
    const LspDoc* document = host_doc_of(lsp, view.buffer_id);
    if (document->server == 0) {
        return STATUS_OK;
    }
    const LspServer* server = &lsp->servers[static_cast(u32, document->server) - 1U];
    bool word = is_word_scalar(scalar);
    bool retrigger = view.comp_open && view.comp_incomplete;
    const bool can_request = !view.comp_open || view.comp_shareable;
    if (retrigger && !view.comp_path_mode) {
        if (word) {
            TRY(request_completion(lsp, TRIGGER_KIND_INCOMPLETE, 0));
        }
    } else if (can_request && is_trigger(server->completion_triggers, scalar)) {
        TRY(request_completion(lsp, TRIGGER_KIND_CHARACTER, scalar));
    }
    if (scalar == ')') {
        lsp->host.ui.show_signature(lsp->host.context, slice_empty(), 0, 0);
        return STATUS_OK;
    }
    if (is_trigger(server->signature_triggers, scalar)) {
        return lfeat_signature(lsp);
    }
    return STATUS_OK;
}

/**
 * cancel superseded completion and signature requests after deleting text.
 */
[[nodiscard]] ExecStatus lfeat_text_deleted(Lsp* lsp) {
    LspUi* ui = host_ui(lsp);
    lfeat_supersede(lsp, &ui->comp_req);
    lfeat_supersede(lsp, &ui->sig_req);
    return STATUS_OK;
}
