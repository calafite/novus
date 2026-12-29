/*
 * author: Walter Linhares
 * created: 2026-11-27
 * modified: 2026-12-29
 */
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "unit/test_harness.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>

typedef struct {
    i32 line;
    i32 column;
} Pos;

typedef struct {
    u64 due_ns;
    ByteBuffer* body;
    bool used;
} Delayed;

static ByteBuffer* g_in;
static ByteBuffer* g_doc;
static ByteBuffer* g_queued;
static ByteBuffer* g_hold;
static char g_uri[4096];
static u32 g_version;
static bool g_utf16 = true;
static bool g_sync_none;
static bool g_incremental = true;
static bool g_sync_number;
static bool g_ignore_shutdown;
static bool g_split_next;
static bool g_coalesce_next;
static const char* g_enc = "utf-16";
static const char* g_log;
static const char* g_docpath;
static const char* g_ctl;
static u32 g_init_delay_ms;
static u32 g_diag_count;
static const char* g_caps;
static const char* g_trigger;
static const char* g_sigtrigger;
static const char* g_resp;
static Delayed g_delayed[16];

/**
 * allocate memory through core_alloc for yyjson.
 *
 * @param context unused allocator context
 * @param size requested byte count
 * @return allocated pointer, or null on failure
 */
static void* yy_alloc_cb(void* context, usize size) {
    static_cast(void, context);
    return core_alloc(static_cast(u64, size));
}

/**
 * resize memory through core_realloc for yyjson.
 *
 * @param context unused allocator context
 * @param memory existing allocation pointer
 * @param old_size previous byte count
 * @param size requested byte count
 * @return resized pointer, or null on failure
 */
static void* yy_realloc_cb(void* context, void* memory, usize old_size, usize size) {
    static_cast(void, context);
    static_cast(void, old_size);
    return core_realloc(memory, static_cast(u64, size));
}

/**
 * release memory through core_free for yyjson.
 *
 * @param context unused allocator context
 * @param memory allocation pointer to free
 */
static void yy_free_cb(void* context, void* memory) {
    static_cast(void, context);
    core_free(memory);
}

/**
 * return the shared yyjson allocator backed by core memory primitives.
 *
 * @return pointer to static yyjson allocator vtable
 */
static const yyjson_alc* json_alc(void) {
    static const yyjson_alc ALC = {
        .malloc = yy_alloc_cb,
        .realloc = yy_realloc_cb,
        .free = yy_free_cb,
        .ctx = nullptr,
    };
    return &ALC;
}

/**
 * allocate a new empty byte buffer backed by the process heap allocator.
 *
 * @return newly allocated byte buffer handle
 */
static ByteBuffer* bytes_new(void) {
    ByteBuffer* buffer = nullptr;
    if (byte_buffer_create(test_allocator(), 0U, &buffer) != STATUS_OK) {
        exit(70);
    }
    return buffer;
}

/**
 * append raw bytes to a byte buffer and maintain a trailing null byte past logical length.
 *
 * @param buffer target dynamic byte buffer
 * @param data source bytes to append
 * @param length byte count to append
 */
static void bytes_add(ByteBuffer* buffer, const void* data, u64 length) {
    if (length > 0U) {
        ByteSlice slice = slice_from_parts(reinterpret_cast(const u8*, data), length);
        if (byte_buffer_append(buffer, slice) != STATUS_OK) {
            exit(70);
        }
    }
    u64 current = byte_buffer_length(buffer);
    if (byte_buffer_reserve(buffer, current + 1U) != STATUS_OK) {
        exit(70);
    }
    byte_buffer_mutable_data(buffer)[current] = 0U;
}

/**
 * append a null-terminated C string to a byte buffer.
 *
 * @param buffer target dynamic byte buffer
 * @param text null-terminated string to append
 */
static void bytes_add_cstr(ByteBuffer* buffer, const char* text) {
    bytes_add(buffer, text, static_cast(u64, strlen(text)));
}

/**
 * return a mutable null-terminated view over a byte buffer's contents.
 *
 * @param buffer target dynamic byte buffer
 * @return mutable C string pointer, or empty string literal when unallocated
 */
static char* bytes_cstr(ByteBuffer* buffer) {
    u64 length = byte_buffer_length(buffer);
    if (byte_buffer_reserve(buffer, length + 1U) != STATUS_OK) {
        exit(70);
    }
    u8* raw = byte_buffer_mutable_data(buffer);
    raw[length] = 0U;
    return reinterpret_cast(char*, raw);
}

/**
 * return a read-only character pointer to a byte buffer's storage.
 *
 * @param buffer target dynamic byte buffer
 * @return read-only pointer, or null when unallocated
 */
static const char* bytes_chars(const ByteBuffer* buffer) {
    return reinterpret_cast(const char*, byte_buffer_data(buffer));
}

/**
 * write all bytes to stdout, exiting cleanly on broken pipe.
 *
 * @param data source character buffer
 * @param length number of bytes to write
 */
static void write_all(const char* data, usize length) {
    while (length > 0U) {
        isize written = write(STDOUT_FILENO, data, length);
        if (written <= 0) {
            exit(0);
        }
        data += written;
        length -= static_cast(usize, written);
    }
}

/**
 * sleep for the requested duration in milliseconds.
 *
 * @param milliseconds sleep duration in milliseconds
 */
static void sleep_ms(u32 milliseconds) {
    struct timespec delay = {
        .tv_sec = static_cast(time_t, milliseconds / 1000U),
        .tv_nsec = static_cast(long, milliseconds % 1000U) * 1000000L,
    };
    nanosleep(&delay, nullptr);
}

/**
 * frame and transmit a JSON-RPC body, honoring scripted split and coalesce modes.
 *
 * @param body JSON payload bytes
 * @param length payload byte count
 */
static void send_body(const char* body, usize length) {
    char header[64];
    int header_len = snprintf(header, sizeof(header), "Content-Length: %zu\r\n\r\n", length);
    ByteBuffer* frame = bytes_new();
    bytes_add(frame, header, static_cast(u64, header_len));
    bytes_add(frame, body, static_cast(u64, length));
    const char* frame_data = bytes_chars(frame);
    usize frame_len = static_cast(usize, byte_buffer_length(frame));
    if (g_split_next) {
        g_split_next = false;
        usize cut = static_cast(usize, header_len) + length / 2U;
        write_all(frame_data, cut);
        sleep_ms(60U);
        write_all(frame_data + cut, frame_len - cut);
    } else if (g_coalesce_next) {
        bytes_add(g_hold, frame_data, static_cast(u64, frame_len));
        if (byte_buffer_length(g_hold) > static_cast(u64, frame_len)) {
            write_all(bytes_chars(g_hold), static_cast(usize, byte_buffer_length(g_hold)));
            byte_buffer_clear(g_hold);
            g_coalesce_next = false;
        }
    } else {
        write_all(frame_data, frame_len);
    }
    byte_buffer_destroy(frame);
}

/**
 * serialize a mutable yyjson document, transmit it as a framed message, and free it.
 *
 * @param json_doc mutable document to send and release
 */
static void send_json(yyjson_mut_doc* json_doc) {
    usize length = 0U;
    char* body = yyjson_mut_write_opts(json_doc, 0, json_alc(), &length, nullptr);
    send_body(body, length);
    core_free(body);
    yyjson_mut_doc_free(json_doc);
}

/**
 * append a received JSON-RPC body as a single line to the configured log file.
 *
 * @param body received payload bytes
 * @param length payload byte count
 */
static void log_line(const char* body, usize length) {
    if (g_log == nullptr) {
        return;
    }
    FILE* file = fopen(g_log, "ab");
    if (file != nullptr) {
        fwrite(body, 1U, length, file);
        fputc('\n', file);
        fclose(file);
    }
}

/**
 * atomically write the reconstructed document buffer to the configured path.
 */
static void write_doc(void) {
    if (g_docpath == nullptr) {
        return;
    }
    char temp_path[4200];
    snprintf(temp_path, sizeof(temp_path), "%s.tmp", g_docpath);
    FILE* file = fopen(temp_path, "wb");
    if (file == nullptr) {
        return;
    }
    usize length = static_cast(usize, byte_buffer_length(g_doc));
    if (length > 0U) {
        fwrite(bytes_chars(g_doc), 1U, length, file);
    }
    fclose(file);
    rename(temp_path, g_docpath);
}

/**
 * return the starting byte offset of a zero-based line in the reconstructed document.
 *
 * @param line zero-based target line index
 * @return byte offset at line start, or document length past EOF
 */
static usize line_start(i32 line) {
    const char* text = bytes_chars(g_doc);
    usize total = static_cast(usize, byte_buffer_length(g_doc));
    usize offset = 0U;
    for (i32 index = 0; index < line; index += 1) {
        const char* newline = memchr(text + offset, '\n', total - offset);
        if (newline == nullptr) {
            return total;
        }
        offset = static_cast(usize, newline - text) + 1U;
    }
    return offset;
}

/**
 * compute UTF-8 sequence byte width from its leading byte.
 *
 * @param lead leading byte of the sequence
 * @return byte width from 1 to 4
 */
static usize utf8_step(u8 lead) {
    if (lead < 0x80U) {
        return 1U;
    }
    if (lead < 0xE0U) {
        return 2U;
    }
    if (lead < 0xF0U) {
        return 3U;
    }
    return 4U;
}

/**
 * convert an LSP line and column position to a byte offset in the reconstructed document.
 *
 * @param position LSP line and character offset pair
 * @return corresponding byte offset clamped to the line end
 */
static usize pos_to_byte(Pos position) {
    const char* text = bytes_chars(g_doc);
    usize total = static_cast(usize, byte_buffer_length(g_doc));
    usize start = line_start(position.line);
    usize end = start;
    while (end < total && text[end] != '\n') {
        end += 1U;
    }
    bool has_cr = end > start && end < total;
    if (has_cr && text[end - 1U] == '\r') {
        end -= 1U;
    }
    usize offset = start;
    i32 units = 0;
    while (offset < end && units < position.column) {
        u8 lead = static_cast(u8, text[offset]);
        usize width = utf8_step(lead);
        i32 delta = static_cast(i32, width);
        if (g_utf16) {
            delta = 1;
            if (width == 4U) {
                delta = 2;
            }
        }
        units += delta;
        offset += width;
    }
    if (offset < end) {
        return offset;
    }
    return end;
}

/**
 * apply a full or incremental LSP content change object to the reconstructed document.
 *
 * @param change yyjson object representing one contentChanges entry
 */
static void apply_change(yyjson_val* change) {
    yyjson_val* text = yyjson_obj_get(change, "text");
    const char* replacement = yyjson_get_str(text);
    usize repl_len = yyjson_get_len(text);
    yyjson_val* range = yyjson_obj_get(change, "range");
    if (range == nullptr) {
        byte_buffer_clear(g_doc);
        bytes_add(g_doc, replacement, static_cast(u64, repl_len));
        return;
    }
    yyjson_val* start_obj = yyjson_obj_get(range, "start");
    yyjson_val* end_obj = yyjson_obj_get(range, "end");
    Pos start_pos = {
        .line = static_cast(i32, yyjson_get_sint(yyjson_obj_get(start_obj, "line"))),
        .column = static_cast(i32, yyjson_get_sint(yyjson_obj_get(start_obj, "character"))),
    };
    Pos end_pos = {
        .line = static_cast(i32, yyjson_get_sint(yyjson_obj_get(end_obj, "line"))),
        .column = static_cast(i32, yyjson_get_sint(yyjson_obj_get(end_obj, "character"))),
    };
    usize from = pos_to_byte(start_pos);
    usize to = pos_to_byte(end_pos);
    usize total = static_cast(usize, byte_buffer_length(g_doc));
    const char* current = bytes_chars(g_doc);
    ByteBuffer* next = bytes_new();
    bytes_add(next, current, static_cast(u64, from));
    bytes_add(next, replacement, static_cast(u64, repl_len));
    bytes_add(next, current + to, static_cast(u64, total - to));
    byte_buffer_destroy(g_doc);
    g_doc = next;
}

/**
 * reply to a JSON-RPC request with a generated result value or null.
 *
 * @param id request identifier JSON value
 * @param fill optional callback constructing the result value
 */
static void reply_result(yyjson_val* id, yyjson_mut_val* (*fill)(yyjson_mut_doc*)) {
    yyjson_mut_doc* json_doc = yyjson_mut_doc_new(json_alc());
    yyjson_mut_val* root = yyjson_mut_obj(json_doc);
    yyjson_mut_doc_set_root(json_doc, root);
    yyjson_mut_obj_add_str(json_doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(json_doc, root, "id", yyjson_val_mut_copy(json_doc, id));
    yyjson_mut_val* result = yyjson_mut_null(json_doc);
    if (fill != nullptr) {
        result = fill(json_doc);
    }
    yyjson_mut_obj_add_val(json_doc, root, "result", result);
    send_json(json_doc);
}

/**
 * check whether a named capability is enabled in the configured capability list.
 *
 * @param name capability token to query
 * @return true when advertised, false otherwise
 */
static bool has_cap(const char* name) {
    if (g_caps == nullptr) {
        return strcmp(name, "hover") == 0;
    }
    if (strcmp(g_caps, "all") == 0) {
        return true;
    }
    usize target_len = strlen(name);
    for (const char* cursor = g_caps; *cursor != 0;) {
        const char* end = strchr(cursor, ',');
        usize part_len = strlen(cursor);
        if (end != nullptr) {
            part_len = static_cast(usize, end - cursor);
        }
        if (part_len == target_len && strncmp(cursor, name, target_len) == 0) {
            return true;
        }
        if (end != nullptr) {
            cursor = end + 1;
        } else {
            cursor += part_len;
        }
    }
    return false;
}

/**
 * build a JSON array containing one single-character string per byte of chars.
 *
 * @param json_doc owning mutable yyjson document
 * @param chars null-terminated character sequence
 * @return mutable array value containing trigger strings
 */
static yyjson_mut_val* chars_array(yyjson_mut_doc* json_doc, const char* chars) {
    yyjson_mut_val* array = yyjson_mut_arr(json_doc);
    for (const char* cursor = chars; *cursor != 0; cursor += 1) {
        char single[2] = { *cursor, 0 };
        yyjson_mut_arr_add_strcpy(json_doc, array, single);
    }
    return array;
}

/**
 * populate advertised LSP feature capability fields on the initialize capabilities object.
 *
 * @param json_doc owning mutable yyjson document
 * @param caps mutable capabilities object
 */
static void add_feature_caps(yyjson_mut_doc* json_doc, yyjson_mut_val* caps) {
    static const struct {
        const char* name;
        const char* key;
    } PLAIN[] = {
        { "hover", "hoverProvider" },
        { "definition", "definitionProvider" },
        { "declaration", "declarationProvider" },
        { "typedef", "typeDefinitionProvider" },
        { "impl", "implementationProvider" },
        { "references", "referencesProvider" },
        { "format", "documentFormattingProvider" },
        { "rangeformat", "documentRangeFormattingProvider" },
        { "rename", "renameProvider" },
        { "codeaction", "codeActionProvider" },
        { "inlay", "inlayHintProvider" },
        { "symbol", "documentSymbolProvider" },
    };
    for (usize index = 0U; index < sizeof(PLAIN) / sizeof(PLAIN[0]); index += 1U) {
        if (has_cap(PLAIN[index].name)) {
            yyjson_mut_obj_add_bool(json_doc, caps, PLAIN[index].key, true);
        }
    }
    if (has_cap("completion")) {
        yyjson_mut_val* comp = yyjson_mut_obj_add_obj(json_doc, caps, "completionProvider");
        if (g_trigger != nullptr) {
            yyjson_mut_obj_add_val(
                json_doc, comp, "triggerCharacters", chars_array(json_doc, g_trigger)
            );
        }
    }
    if (has_cap("signature")) {
        yyjson_mut_val* sig = yyjson_mut_obj_add_obj(json_doc, caps, "signatureHelpProvider");
        if (g_sigtrigger != nullptr) {
            yyjson_mut_obj_add_val(
                json_doc, sig, "triggerCharacters", chars_array(json_doc, g_sigtrigger)
            );
        }
    }
    if (has_cap("semantictokens")) {
        yyjson_mut_val* sem = yyjson_mut_obj_add_obj(json_doc, caps, "semanticTokensProvider");
        yyjson_mut_val* legend = yyjson_mut_obj_add_obj(json_doc, sem, "legend");
        yyjson_mut_val* types = yyjson_mut_arr(json_doc);
        yyjson_mut_obj_add_val(json_doc, legend, "tokenTypes", types);
        static const char* const SEM_TYPES[] = {
            "keyword", "function", "variable", "string", "number", "comment", "type", "unknownType",
        };
        for (usize index = 0U; index < sizeof(SEM_TYPES) / sizeof(SEM_TYPES[0]); index += 1U) {
            yyjson_mut_arr_add_str(json_doc, types, SEM_TYPES[index]);
        }
        yyjson_mut_obj_add_arr(json_doc, legend, "tokenModifiers");
        yyjson_mut_obj_add_bool(json_doc, sem, "full", true);
    }
}

/**
 * build the initialize response result object matching configured CLI flags.
 *
 * @param json_doc owning mutable yyjson document
 * @return mutable result object
 */
static yyjson_mut_val* init_result(yyjson_mut_doc* json_doc) {
    yyjson_mut_val* result = yyjson_mut_obj(json_doc);
    yyjson_mut_val* caps = yyjson_mut_obj_add_obj(json_doc, result, "capabilities");
    if (strcmp(g_enc, "none") != 0) {
        yyjson_mut_obj_add_str(json_doc, caps, "positionEncoding", g_enc);
    }
    i64 kind = 1;
    if (g_sync_none) {
        kind = 0;
    } else if (g_incremental) {
        kind = 2;
    }
    if (g_sync_number) {
        yyjson_mut_obj_add_sint(json_doc, caps, "textDocumentSync", kind);
    } else {
        yyjson_mut_val* sync = yyjson_mut_obj_add_obj(json_doc, caps, "textDocumentSync");
        yyjson_mut_obj_add_bool(json_doc, sync, "openClose", true);
        yyjson_mut_obj_add_sint(json_doc, sync, "change", kind);
        yyjson_mut_val* save = yyjson_mut_obj_add_obj(json_doc, sync, "save");
        yyjson_mut_obj_add_bool(json_doc, save, "includeText", false);
    }
    add_feature_caps(json_doc, caps);
    yyjson_mut_val* info = yyjson_mut_obj_add_obj(json_doc, result, "serverInfo");
    yyjson_mut_obj_add_str(json_doc, info, "name", "fake-lsp");
    return result;
}

/**
 * return the current monotonic clock timestamp in nanoseconds.
 *
 * @return monotonic timestamp in nanoseconds
 */
static u64 now_ns(void) {
    struct timespec stamp = { 0 };
    clock_gettime(CLOCK_MONOTONIC, &stamp);
    return static_cast(u64, stamp.tv_sec) * 1000000000ULL + static_cast(u64, stamp.tv_nsec);
}

/**
 * copy text into out while substituting @URI@ placeholders with the open document URI.
 *
 * @param output destination byte buffer
 * @param text null-terminated template string
 */
static void replace_uri(ByteBuffer* output, const char* text) {
    for (const char* cursor = text; *cursor != 0;) {
        if (strncmp(cursor, "@URI@", 5U) == 0) {
            bytes_add_cstr(output, g_uri);
            cursor += 5;
        } else {
            bytes_add(output, cursor, 1U);
            cursor += 1;
        }
    }
}

/**
 * schedule a response body to be transmitted after milliseconds have elapsed.
 *
 * @param milliseconds delay before sending
 * @param body JSON payload bytes
 * @param length payload byte count
 */
static void queue_delayed(u32 milliseconds, const char* body, usize length) {
    for (usize index = 0U; index < sizeof(g_delayed) / sizeof(g_delayed[0]); index += 1U) {
        if (!g_delayed[index].used) {
            g_delayed[index].used = true;
            g_delayed[index].due_ns = now_ns() + static_cast(u64, milliseconds) * 1000000ULL;
            byte_buffer_clear(g_delayed[index].body);
            bytes_add(g_delayed[index].body, body, static_cast(u64, length));
            return;
        }
    }
}

/**
 * transmit any queued delayed responses whose deadline has arrived.
 */
static void flush_delayed(void) {
    u64 now = now_ns();
    for (usize index = 0U; index < sizeof(g_delayed) / sizeof(g_delayed[0]); index += 1U) {
        if (g_delayed[index].used && g_delayed[index].due_ns <= now) {
            g_delayed[index].used = false;
            send_body(
                bytes_chars(g_delayed[index].body),
                static_cast(usize, byte_buffer_length(g_delayed[index].body))
            );
        }
    }
}

/**
 * parse directive headers from a scripted response file into delay, error, and result JSON.
 *
 * @param raw mutable null-terminated file contents
 * @param out_delay output receiving parsed delay in milliseconds
 * @param error_buf output receiving parsed error message text
 * @param result output receiving URI-substituted result JSON
 */
static void parse_script_body(
    char* raw,
    u32* out_delay,
    ByteBuffer* error_buf,
    ByteBuffer* result
) {
    char* cursor = raw;
    while (*cursor == '#') {
        char* newline = strchr(cursor, '\n');
        if (newline != nullptr) {
            *newline = 0;
        }
        if (strncmp(cursor, "#delay ", 7U) == 0) {
            *out_delay = static_cast(u32, strtoul(cursor + 7, nullptr, 10));
        } else if (strncmp(cursor, "#error ", 7U) == 0) {
            byte_buffer_clear(error_buf);
            bytes_add_cstr(error_buf, cursor + 7);
        }
        if (newline != nullptr) {
            cursor = newline + 1;
        } else {
            cursor += strlen(cursor);
        }
    }
    replace_uri(result, cursor);
}

/**
 * load a scripted response file for the named LSP method when configured.
 *
 * @param method LSP method name
 * @param out_delay output receiving parsed delay in milliseconds
 * @param error_buf output receiving optional error message
 * @param result output receiving optional result JSON
 */
static void load_script_resp(
    const char* method,
    u32* out_delay,
    ByteBuffer* error_buf,
    ByteBuffer* result
) {
    if (g_resp == nullptr) {
        return;
    }
    char path[4200];
    int prefix_len = snprintf(path, sizeof(path), "%s/", g_resp);
    usize index = static_cast(usize, prefix_len);
    for (const char* cursor = method; *cursor != 0 && index < sizeof(path) - 2U; cursor += 1) {
        if (*cursor == '/') {
            path[index] = '_';
        } else {
            path[index] = *cursor;
        }
        index += 1U;
    }
    path[index] = 0;
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        return;
    }
    ByteBuffer* raw = bytes_new();
    char chunk[4096];
    usize got = fread(chunk, 1U, sizeof(chunk), file);
    while (got > 0U) {
        bytes_add(raw, chunk, static_cast(u64, got));
        got = fread(chunk, 1U, sizeof(chunk), file);
    }
    fclose(file);
    if (byte_buffer_length(raw) > 0U) {
        parse_script_body(bytes_cstr(raw), out_delay, error_buf, result);
    } else {
        replace_uri(result, "");
    }
    byte_buffer_destroy(raw);
}

/**
 * answer an LSP request using scripted response files under the configured response directory.
 *
 * @param method LSP method name
 * @param id request identifier JSON value
 */
static void reply_scripted(const char* method, yyjson_val* id) {
    ByteBuffer* result = bytes_new();
    ByteBuffer* error_buf = bytes_new();
    u32 delay_ms = 0U;
    load_script_resp(method, &delay_ms, error_buf, result);

    ByteBuffer* body = bytes_new();
    char* id_text = yyjson_val_write_opts(id, 0, json_alc(), nullptr, nullptr);
    bytes_add_cstr(body, "{\"jsonrpc\":\"2.0\",\"id\":");
    bytes_add_cstr(body, id_text);
    core_free(id_text);
    if (byte_buffer_length(error_buf) > 0U) {
        bytes_add_cstr(body, ",\"error\":{\"code\":-32803,\"message\":\"");
        bytes_add_cstr(body, bytes_cstr(error_buf));
        bytes_add_cstr(body, "\"}}");
    } else {
        bytes_add_cstr(body, ",\"result\":");
        if (byte_buffer_length(result) == 0U) {
            bytes_add_cstr(body, "null");
        } else {
            bytes_add(body, bytes_chars(result), byte_buffer_length(result));
        }
        bytes_add_cstr(body, "}");
    }
    if (delay_ms > 0U) {
        queue_delayed(delay_ms, bytes_chars(body), static_cast(usize, byte_buffer_length(body)));
    } else {
        send_body(bytes_chars(body), static_cast(usize, byte_buffer_length(body)));
    }
    byte_buffer_destroy(body);
    byte_buffer_destroy(error_buf);
    byte_buffer_destroy(result);
}

/**
 * dispatch one complete framed JSON-RPC request or notification body.
 *
 * @param body JSON payload bytes
 * @param length payload byte count
 */
static void handle_message(const char* body, usize length) {
    log_line(body, length);
    yyjson_doc* json_doc =
        yyjson_read_opts(const_cast(char*, body), length, 0, json_alc(), nullptr);
    if (json_doc == nullptr) {
        return;
    }
    yyjson_val* root = yyjson_doc_get_root(json_doc);
    const char* method = yyjson_get_str(yyjson_obj_get(root, "method"));
    yyjson_val* id = yyjson_obj_get(root, "id");
    yyjson_val* params = yyjson_obj_get(root, "params");
    if (method == nullptr) {
        yyjson_doc_free(json_doc);
        return;
    }
    if (strcmp(method, "initialize") == 0) {
        sleep_ms(g_init_delay_ms);
        reply_result(id, init_result);
    } else if (strcmp(method, "shutdown") == 0) {
        if (!g_ignore_shutdown) {
            reply_result(id, nullptr);
        }
    } else if (strcmp(method, "exit") == 0) {
        exit(0);
    } else if (strcmp(method, "textDocument/didOpen") == 0) {
        yyjson_val* td = yyjson_obj_get(params, "textDocument");
        const char* uri = yyjson_get_str(yyjson_obj_get(td, "uri"));
        const char* safe_uri = "";
        if (uri != nullptr) {
            safe_uri = uri;
        }
        snprintf(g_uri, sizeof(g_uri), "%s", safe_uri);
        g_version = static_cast(u32, yyjson_get_uint(yyjson_obj_get(td, "version")));
        yyjson_val* text = yyjson_obj_get(td, "text");
        byte_buffer_clear(g_doc);
        bytes_add(g_doc, yyjson_get_str(text), static_cast(u64, yyjson_get_len(text)));
        write_doc();
    } else if (strcmp(method, "textDocument/didChange") == 0) {
        yyjson_val* td = yyjson_obj_get(params, "textDocument");
        g_version = static_cast(u32, yyjson_get_uint(yyjson_obj_get(td, "version")));
        yyjson_val* changes = yyjson_obj_get(params, "contentChanges");
        usize index = 0U;
        usize max_items = 0U;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(changes, index, max_items, item) {
            apply_change(item);
        }
        write_doc();
    } else if (strcmp(method, "textDocument/didClose") == 0) {
        g_uri[0] = 0;
    } else if (id != nullptr) {
        reply_scripted(method, id);
    }
    yyjson_doc_free(json_doc);
}

/**
 * parse and dispatch all complete Content-Length framed messages currently buffered.
 */
static void drain_input(void) {
    for (;;) {
        if (byte_buffer_length(g_in) == 0U) {
            return;
        }
        char* input = bytes_cstr(g_in);
        usize total = static_cast(usize, byte_buffer_length(g_in));
        char* separator = strstr(input, "\r\n\r\n");
        if (separator == nullptr) {
            return;
        }
        const char* header = strstr(input, "Content-Length:");
        if (header == nullptr) {
            exit(71);
        }
        usize want = static_cast(usize, strtoull(header + 15, nullptr, 10));
        usize head_len = static_cast(usize, separator - input) + 4U;
        if (total < head_len + want) {
            return;
        }
        handle_message(input + head_len, want);
        usize remaining = total - head_len - want;
        input = bytes_cstr(g_in);
        memmove(input, input + head_len + want, remaining);
        if (byte_buffer_resize(g_in, static_cast(u64, remaining)) != STATUS_OK) {
            exit(70);
        }
        bytes_cstr(g_in);
    }
}

/**
 * publish queued diagnostics to the client with the requested version policy.
 *
 * @param version version string ("cur", "none", or decimal integer)
 */
static void send_diagnostics(const char* version) {
    yyjson_mut_doc* json_doc = yyjson_mut_doc_new(json_alc());
    yyjson_mut_val* root = yyjson_mut_obj(json_doc);
    yyjson_mut_doc_set_root(json_doc, root);
    yyjson_mut_obj_add_str(json_doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_str(json_doc, root, "method", "textDocument/publishDiagnostics");
    yyjson_mut_val* params = yyjson_mut_obj_add_obj(json_doc, root, "params");
    yyjson_mut_obj_add_str(json_doc, params, "uri", g_uri);
    if (strcmp(version, "cur") == 0) {
        yyjson_mut_obj_add_uint(json_doc, params, "version", g_version);
    } else if (strcmp(version, "none") != 0) {
        yyjson_mut_obj_add_uint(json_doc, params, "version", strtoull(version, nullptr, 10));
    }
    const char* queued_json = "[]";
    usize queued_len = 2U;
    if (byte_buffer_length(g_queued) > 0U) {
        queued_json = bytes_chars(g_queued);
        queued_len = static_cast(usize, byte_buffer_length(g_queued));
    }
    yyjson_doc* list =
        yyjson_read_opts(const_cast(char*, queued_json), queued_len, 0, json_alc(), nullptr);
    yyjson_mut_obj_add_val(
        json_doc, params, "diagnostics", yyjson_val_mut_copy(json_doc, yyjson_doc_get_root(list))
    );
    yyjson_doc_free(list);
    byte_buffer_clear(g_queued);
    g_diag_count = 0U;
    send_json(json_doc);
}

/**
 * append one diagnostic specification from a control script line into the queued JSON array.
 *
 * @param rest arguments after the diag command verb
 */
static void queue_diag(char* rest) {
    i32 start_line = 0;
    i32 start_col = 0;
    i32 end_line = 0;
    i32 end_col = 0;
    i32 severity = 1;
    int used = 0;
    if (sscanf(
            rest, "%d %d %d %d %d %n", &start_line, &start_col, &end_line, &end_col, &severity,
            &used
        )
        < 5) {
        return;
    }
    char item[2048];
    int item_len = snprintf(
        item, sizeof(item),
        "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},\"end\":{\"line\":%d,"
        "\"character\":%d}},\"severity\":%d,\"message\":\"%s\"}",
        start_line, start_col, end_line, end_col, severity, rest + used
    );
    if (g_diag_count == 0U) {
        bytes_add(g_queued, "[", 1U);
    } else {
        bytes_add(g_queued, ",", 1U);
    }
    bytes_add(g_queued, item, static_cast(u64, item_len));
    g_diag_count += 1U;
}

/**
 * execute a single command line read from the control script file.
 *
 * @param line mutable command line stripped of its trailing newline
 */
static void run_command(char* line) {
    char* rest = strchr(line, ' ');
    if (rest != nullptr) {
        *rest = 0;
        rest += 1;
    } else {
        rest = line + strlen(line);
    }
    if (strcmp(line, "diag") == 0) {
        queue_diag(rest);
    } else if (strcmp(line, "publish") == 0) {
        if (g_diag_count == 0U) {
            bytes_add(g_queued, "[", 1U);
        }
        bytes_add(g_queued, "]", 1U);
        g_diag_count = 0U;
        send_diagnostics(rest);
    } else if (strcmp(line, "request") == 0) {
        char* params = strchr(rest, ' ');
        const char* safe_params = "null";
        if (params != nullptr) {
            *params = 0;
            safe_params = params + 1;
        }
        char body[4096];
        int body_len = snprintf(
            body, sizeof(body),
            "{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":\"%s\",\"params\":%s}", rest, safe_params
        );
        send_body(body, static_cast(usize, body_len));
    } else if (strcmp(line, "crash") == 0) {
        _exit(3);
    } else if (strcmp(line, "exit-now") == 0) {
        exit(0);
    } else if (strcmp(line, "delay") == 0) {
        sleep_ms(static_cast(u32, strtoul(rest, nullptr, 10)));
    } else if (strcmp(line, "split") == 0) {
        g_split_next = true;
    } else if (strcmp(line, "coalesce") == 0) {
        g_coalesce_next = true;
    }
}

/**
 * read, delete, and execute commands from the control file whenever it appears.
 */
static void run_control(void) {
    if (g_ctl == nullptr) {
        return;
    }
    FILE* file = fopen(g_ctl, "rb");
    if (file == nullptr) {
        return;
    }
    char line[4096];
    ByteBuffer* lines = bytes_new();
    while (fgets(line, static_cast(int, sizeof(line)), file) != nullptr) {
        bytes_add_cstr(lines, line);
    }
    fclose(file);
    unlink(g_ctl);
    if (byte_buffer_length(lines) > 0U) {
        char* cursor = bytes_cstr(lines);
        while (cursor != nullptr && *cursor != 0) {
            char* newline = strchr(cursor, '\n');
            if (newline != nullptr) {
                *newline = 0;
            }
            run_command(cursor);
            if (newline != nullptr) {
                cursor = newline + 1;
            } else {
                cursor = nullptr;
            }
        }
    }
    byte_buffer_destroy(lines);
}

/**
 * match a --name=value command-line flag and return its value slice.
 *
 * @param option_arg command-line argument string to inspect
 * @param name flag prefix including leading dashes
 * @param value output receiving pointer to the value substring
 * @return true when matched, false otherwise
 */
static bool option(const char* option_arg, const char* name, const char** value) {
    usize name_len = strlen(name);
    if (strncmp(option_arg, name, name_len) == 0 && option_arg[name_len] == '=') {
        *value = option_arg + name_len + 1;
        return true;
    }
    return false;
}

/**
 * parse CLI options, initialize dynamic buffers, and run the framed JSON-RPC event loop.
 *
 * @param argc argument count
 * @param argv argument vector
 * @return exit status code
 */
int main(int argc, char** argv) {
    g_in = bytes_new();
    g_doc = bytes_new();
    g_queued = bytes_new();
    g_hold = bytes_new();
    for (usize index = 0U; index < sizeof(g_delayed) / sizeof(g_delayed[0]); index += 1U) {
        g_delayed[index].body = bytes_new();
    }
    for (int index = 1; index < argc; index += 1) {
        const char* value = nullptr;
        if (option(argv[index], "--enc", &value)) {
            g_enc = value;
            g_utf16 = strcmp(value, "utf-8") != 0;
        } else if (option(argv[index], "--sync", &value)) {
            g_sync_none = strcmp(value, "none") == 0;
            g_incremental = strcmp(value, "incremental") == 0;
        } else if (option(argv[index], "--log", &value)) {
            g_log = value;
        } else if (option(argv[index], "--doc", &value)) {
            g_docpath = value;
        } else if (option(argv[index], "--ctl", &value)) {
            g_ctl = value;
        } else if (option(argv[index], "--init-delay", &value)) {
            g_init_delay_ms = static_cast(u32, strtoul(value, nullptr, 10));
        } else if (option(argv[index], "--caps", &value)) {
            g_caps = value;
        } else if (option(argv[index], "--trigger", &value)) {
            g_trigger = value;
        } else if (option(argv[index], "--sigtrigger", &value)) {
            g_sigtrigger = value;
        } else if (option(argv[index], "--resp", &value)) {
            g_resp = value;
        } else if (strcmp(argv[index], "--sync-number") == 0) {
            g_sync_number = true;
        } else if (strcmp(argv[index], "--ignore-shutdown") == 0) {
            g_ignore_shutdown = true;
        }
    }
    for (;;) {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
        int ready = poll(&pfd, 1, 10);
        if (ready > 0) {
            char chunk[65536];
            isize received = read(STDIN_FILENO, chunk, sizeof(chunk));
            if (received <= 0) {
                return 0;
            }
            bytes_add(g_in, chunk, static_cast(u64, received));
            drain_input();
        }
        run_control();
        flush_delayed();
    }
}
