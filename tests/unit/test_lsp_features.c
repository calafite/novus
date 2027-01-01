/*
 * author: Walter Linhares
 * created: 2026-11-29
 * modified: 2026-12-29
 */
#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "ex.h"
#include "keymap.h"
#include "lsp/diag.h"
#include "lsp/feature.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp/markup.h"
#include "lsp/overlay.h"
#include "lsp/ui.h"
#include "lsp_cmd.h"
#include "lsp_test_internal.h"
#include "complete.h"
#include "snippet.h"
#include "picker.h"
#include "popup.h"
#include "selection/selection.h"
#include "test_harness.h"
#include "ui/theme.h"
#include "ui/ui_options.h"
#include "workspace_internal.h"
#include "ws_bus.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr u64 GUARD_NS = 15ULL * 1000000000ULL;
constexpr i32 PUMP_MS = 10;

static char g_fake_path[1024];

typedef struct {
    Fx fx;
    char dir[256];
    char file[300];
    char log[300];
    char doc[300];
    char ctl[300];
} T;

/**
 * wait once for lsp poll descriptors and dispatch ready events.
 *
 * @param env test fixture state
 */
static void pump(T* env) {
    PollEntry fds[LSP_POLL_CAP];
    u32 count = lsp_poll_fds(env->fx.ws->lsp, fds, LSP_POLL_CAP);
    i32 timeout = lsp_poll_timeout_ms(env->fx.ws->lsp);
    if (timeout < 0 || timeout > PUMP_MS) {
        timeout = PUMP_MS;
    }
    bool expired = false;
    TEST_ASSERT(poll_wait(fds, count, timeout, &expired) == STATUS_OK);
    bool changed = false;
    TEST_ASSERT(lsp_handle_poll(env->fx.ws->lsp, &changed) == STATUS_OK);
}

/**
 * print current workspace message, server slots, and focused document state to stderr.
 *
 * @param env test fixture state
 */
static void dump_state(T* env) {
    fprintf(
        stderr, "message: %.*s\n", static_cast(int, env->fx.ws->msg_log->message_len),
        reinterpret_cast(const char*, env->fx.ws->msg_log->message)
    );
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        LspServerInfo info = { 0 };
        if (lsp_server_info(env->fx.ws->lsp, index, &info)) {
            fprintf(
                stderr, "server %u state %u pending %llu io_dead %d log: %.*s\n", index,
                static_cast(unsigned, info.state),
                static_cast(unsigned long long, info.pending_count), static_cast(int, info.io_dead),
                static_cast(int, info.log.len), reinterpret_cast(const char*, info.log.ptr)
            );
        }
    }
    const LspDoc* doc = fx_slot(&env->fx)->lsp;
    LspDocState state = lsp_doc_state(doc);
    fprintf(
        stderr, "doc state %u version %u\n", static_cast(unsigned, state), lsp_doc_version(doc)
    );
}

#define WAIT_UNTIL(env, cond) \
    do { \
        u64 wait_start_ = fs_monotonic_ns(); \
        while (!(cond)) { \
            if (fs_monotonic_ns() - wait_start_ >= GUARD_NS) { \
                dump_state(env); \
                test_fail_at(__FILE__, static_cast(u32, __LINE__), "timed out: " #cond); \
            } \
            pump(env); \
        } \
    } while (0)

/**
 * read a file into an initialized byte buffer.
 *
 * @param path source file path
 * @param out destination byte buffer cleared before reading
 */
static void read_file(const char* path, ByteBuffer* out) {
    byte_buffer_clear(out);
    FILE* file = fopen(path, "rb");
    if (file == nullptr) {
        return;
    }
    u8 chunk[4096];
    usize bytes_read = 0;
    while ((bytes_read = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        TEST_ASSERT(byte_buffer_append(out, slice_from_parts(chunk, bytes_read)) == STATUS_OK);
    }
    static_cast(void, fclose(file));
}

/**
 * write null-terminated text to a file path.
 *
 * @param path destination file path
 * @param text null-terminated contents to write
 */
static void write_file(const char* path, const char* text) {
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    static_cast(void, fwrite(text, 1, strlen(text), file));
    static_cast(void, fclose(file));
}

/**
 * check whether a byte slice contains a phrase within the supplied lengths.
 *
 * @param text haystack byte slice
 * @param phrase needle byte slice
 * @return true when phrase occurs in text
 */
static bool slice_has(ByteSlice text, ByteSlice phrase) {
    for (u64 offset = 0; offset + phrase.len <= text.len; offset += 1U) {
        if (slice_eq(slice_sub(text, offset, offset + phrase.len), phrase)) {
            return true;
        }
    }
    return false;
}

/**
 * count occurrences of a substring within a file.
 *
 * @param path file path to scan
 * @param needle null-terminated substring to count
 * @return number of matching positions
 */
static u64 count_sub(const char* path, const char* needle) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &data) == STATUS_OK);
    read_file(path, data);
    const u8* buf = byte_buffer_data(data);
    u64 len = byte_buffer_length(data);
    u64 found = 0;
    u64 needle_len = strlen(needle);
    for (u64 index = 0; index + needle_len <= len; index += 1U) {
        if (memcmp(buf + index, needle, needle_len) == 0) {
            found += 1U;
        }
    }
    byte_buffer_destroy(data);
    return found;
}

/**
 * check whether any single line in a file contains both substrings.
 *
 * @param path file path to scan
 * @param first first required substring
 * @param second second required substring
 * @return true when one line contains both substrings
 */
static bool line_has_both(const char* path, const char* first, const char* second) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &data) == STATUS_OK);
    read_file(path, data);
    const u8* buf = byte_buffer_data(data);
    u64 len = byte_buffer_length(data);
    ByteSlice want_first = slice_from_cstr(first);
    ByteSlice want_second = slice_from_cstr(second);
    bool hit = false;
    u64 start = 0;
    for (u64 index = 0; index <= len && !hit; index += 1U) {
        if (index == len || buf[index] == '\n') {
            ByteSlice line = slice_from_parts(buf + start, index - start);
            hit = slice_has(line, want_first) && slice_has(line, want_second);
            start = index + 1U;
        }
    }
    byte_buffer_destroy(data);
    return hit;
}

/**
 * check whether the fake server document file matches the focused buffer text.
 *
 * @param env test fixture state
 * @return true when both byte sequences are equal
 */
static bool doc_matches(T* env) {
    ByteBuffer* doc = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &doc) == STATUS_OK);
    read_file(env->doc, doc);
    const Buffer* buf = fx_buf_c(&env->fx);
    u64 total = buffer_total_bytes(buf);
    bool same = byte_buffer_length(doc) == total;
    if (same && total > 0) {
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
        TEST_ASSERT(byte_buffer_resize(text, total) == STATUS_OK);
        TEST_ASSERT(buffer_read(buf, 0, total, byte_buffer_mutable_data(text)) == STATUS_OK);
        same = memcmp(byte_buffer_data(text), byte_buffer_data(doc), total) == 0;
        byte_buffer_destroy(text);
    }
    byte_buffer_destroy(doc);
    return same;
}

/**
 * execute an ex command line against the fixture workspace.
 *
 * @param env test fixture state
 * @param line null-terminated ex command line
 * @return execution status
 */
static ExecStatus ex(T* env, const char* line) {
    arena_reset(env->fx.frame);
    return ex_exec_line(env->fx.ws, env->fx.frame, slice_from_cstr(line));
}

/**
 * open a file path in the fixture editor via the edit command.
 *
 * @param env test fixture state
 * @param path file path to open
 */
static void ex_open(T* env, const char* path) {
    char line[2048];
    test_fmt(line, sizeof(line), "e %s", path);
    TEST_ASSERT(ex(env, line) == STATUS_OK);
}

/**
 * atomically deliver a control script to the fake lsp server.
 *
 * @param env test fixture state
 * @param script control script text
 */
static void ctl(T* env, const char* script) {
    char tmp[320];
    test_fmt(tmp, sizeof(tmp), "%s.tmp", env->ctl);
    write_file(tmp, script);
    TEST_ASSERT(rename(tmp, env->ctl) == 0);
}

/**
 * initialize a temporary directory and editor fixture, optionally configuring the fake server.
 *
 * @param env test fixture state to initialize
 * @param flags extra fake server command-line flags
 * @param configure true to register the fake lsp server command
 */
static void t_init_with(T* env, const char* flags, bool configure) {
    *env = (T){ 0 };
    char tmpl[] = "/tmp/novus_lsp_XXXXXX";
    TEST_ASSERT(mkdtemp(tmpl) != nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* real = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &real) == STATUS_OK);
    TEST_ASSERT(fs_resolve_path(scratch, slice_from_cstr(tmpl), real) == STATUS_OK);
    u64 real_len = byte_buffer_length(real);
    TEST_ASSERT(real_len < sizeof(env->dir));
    memcpy(env->dir, byte_buffer_data(real), real_len);
    env->dir[real_len] = 0;
    byte_buffer_destroy(real);
    arena_destroy(scratch);
    test_fmt(env->log, sizeof(env->log), "%s/log", env->dir);
    test_fmt(env->doc, sizeof(env->doc), "%s/doc", env->dir);
    test_fmt(env->ctl, sizeof(env->ctl), "%s/ctl", env->dir);
    char mk[400];
    test_fmt(mk, sizeof(mk), "mkdir -p '%s/resp'", env->dir);
    TEST_ASSERT(system(mk) == 0);
    fx_init_sized(&env->fx, "", 8, 120);
    TEST_ASSERT(ex(env, "language fake ext fk") == STATUS_OK);
    if (configure) {
        char line[2048];
        test_fmt(
            line, sizeof(line), "lsp fake %s --log=%s --doc=%s --ctl=%s --resp=%s/resp %s",
            g_fake_path, env->log, env->doc, env->ctl, env->dir, flags
        );
        TEST_ASSERT(ex(env, line) == STATUS_OK);
    }
}

/**
 * initialize a fixture with the fake lsp server configured.
 *
 * @param env test fixture state to initialize
 * @param flags extra fake server command-line flags
 */
static void t_init(T* env, const char* flags) {
    t_init_with(env, flags, true);
}

/**
 * write a fixture file inside the temporary directory and open it in the editor.
 *
 * @param env test fixture state
 * @param name relative filename
 * @param content initial file contents
 */
static void t_open(T* env, const char* name, const char* content) {
    test_fmt(env->file, sizeof(env->file), "%s/%s", env->dir, name);
    write_file(env->file, content);
    ex_open(env, env->file);
    fx_view(&env->fx)->cfg.show_line_numbers = false;
    fx_view(&env->fx)->cfg.wordwrap = false;
}

/**
 * shut down lsp servers, destroy the editor fixture, and remove the temp directory.
 *
 * @param env test fixture state to tear down
 */
static void t_destroy(T* env) {
    lsp_shutdown_all(env->fx.ws->lsp, 500);
    fx_destroy(&env->fx);
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", env->dir);
    TEST_ASSERT(system(cmd) == 0);
}

/**
 * return the lsp document state attached to the focused buffer slot.
 *
 * @param env test fixture state
 * @return focused document lsp pointer
 */
static LspDoc* cur_doc(T* env) {
    return fx_slot(&env->fx)->lsp;
}

/**
 * pump lsp events until the focused document is open and matches disk text.
 *
 * @param env test fixture state
 */
static void wait_open(T* env) {
    WAIT_UNTIL(env, lsp_doc_state(cur_doc(env)) == LSP_DOC_OPEN && doc_matches(env));
}

/**
 * check whether the workspace status message contains a substring.
 *
 * @param env test fixture state
 * @param needle null-terminated substring to find
 * @return true when needle appears in the message
 */
static bool message_has(T* env, const char* needle) {
    ByteSlice msg =
        slice_from_parts(env->fx.ws->msg_log->message, env->fx.ws->msg_log->message_len);
    return slice_has(msg, slice_from_cstr(needle));
}

/**
 * deliver a control script to the fake server.
 *
 * @param env test fixture state
 * @param script control script text
 */
static void publish(T* env, const char* script) {
    ctl(env, script);
}

/**
 * write a scripted response body for an lsp method.
 *
 * @param env test fixture state
 * @param method method filename under resp/
 * @param body json response payload
 */
static void resp(T* env, const char* method, const char* body) {
    char path[400];
    test_fmt(path, sizeof(path), "%s/resp/%s", env->dir, method);
    write_file(path, body);
}

/**
 * return the primary selection head byte offset.
 *
 * @param env test fixture state
 * @return primary cursor byte offset
 */
static u64 head_of(T* env) {
    return sel_set_primary(fx_view(&env->fx)->sel).head;
}

/**
 * move the primary selection to a single point offset.
 *
 * @param env test fixture state
 * @param offset destination byte offset
 */
static void at(T* env, u64 offset) {
    FX_SET(&env->fx, 0, sel_point(offset));
}

/**
 * count occurrences of a substring in the fake server log file.
 *
 * @param env test fixture state
 * @param needle null-terminated substring to count
 * @return number of matches
 */
static u64 log_count(T* env, const char* needle) {
    return count_sub(env->log, needle);
}

static const char* const ENCS[] = { "utf-8", "utf-16" };

/**
 * initialize the fake server with all capabilities and open a test document.
 *
 * @param env test fixture state to initialize
 * @param enc encoding name flag value
 * @param extra additional fake server flags
 * @param text initial document text
 */
static void start(T* env, const char* enc, const char* extra, const char* text) {
    char flags[512];
    test_fmt(flags, sizeof(flags), "--enc=%s --caps=all --trigger=. --sigtrigger=@ %s", enc, extra);
    t_init(env, flags);
    t_open(env, "a.fk", text);
    wait_open(env);
}

/**
 * convert a utf-16 column after a two-byte accent to the active encoding column.
 *
 * @param enc encoding name
 * @param utf16_col utf-16 column offset
 * @return encoded column offset
 */
static u32 ecol(const char* enc, u32 utf16_col) {
    if (strcmp(enc, "utf-8") == 0) {
        return utf16_col + 1U;
    }
    return utf16_col;
}

/**
 * format a single-character lsp location json object.
 *
 * @param out destination character buffer
 * @param capacity buffer size in bytes
 * @param uri document uri string
 * @param line zero-based line number
 * @param column zero-based character offset
 */
static void loc_json(char* out, usize capacity, const char* uri, u32 line, u32 column) {
    test_fmt(
        out, capacity,
        "{\"uri\":\"%s\",\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
        "\"line\":%u,\"character\":%u}}}",
        uri, line, column, line, column + 1U
    );
}

static const char TEXT[] = "h\xc3\xa9llo world\nfoo(bar)\nlast line\n";

/**
 * exercise hover open, movement, dismiss, and empty response under an encoding.
 *
 * @param enc encoding name
 */
static void hover_case(const char* enc) {
    T env = { 0 };
    start(&env, enc, "", TEXT);
    resp(
        &env, "textDocument_hover",
        "{\"contents\":{\"kind\":\"markdown\",\"value\":\"```c\\nint x\\n```\\ndoc\"}}"
    );
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, lsp_ui_hover_open(env.fx.ws->lspui));
    TEST_ASSERT(count_sub(env.log, "textDocument/hover") == 1U);
    TEST_ASSERT(slice_eq(lsp_ui_hover(env.fx.ws->lspui).text, slice_from_cstr("int x\ndoc")));
    keys(&env.fx, "<Down>");
    TEST_ASSERT(lsp_ui_hover_open(env.fx.ws->lspui));
    keys(&env.fx, "<Esc>");
    TEST_ASSERT(!lsp_ui_hover_open(env.fx.ws->lspui));
    resp(&env, "textDocument_hover", "null");
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, message_has(&env, "no hover"));
    t_destroy(&env);
}

/**
 * return the text of the currently open hover popup as a slice.
 *
 * @param env test fixture state
 * @return hover popup text slice
 */
static ByteSlice hover_text(const T* env) {
    return lsp_ui_hover(env->fx.ws->lspui).text;
}

/**
 * configure a hover response, trigger hover, and wait for the popup to open.
 *
 * @param env test fixture state
 * @param json hover response payload
 */
static void hover_show(T* env, const char* json) {
    resp(env, "textDocument_hover", json);
    keys(&env->fx, " k");
    WAIT_UNTIL(env, lsp_ui_hover_open(env->fx.ws->lspui));
    LspHoverView hv = lsp_ui_hover(env->fx.ws->lspui);
    TEST_ASSERT(hv.styles.len == hv.text.len);
}

/**
 * verify markdown, marked-string array, and plaintext hover rendering.
 */
static void test_hover_markdown(void) {
    T env = { 0 };
    start(&env, "utf-16", "", TEXT);
    hover_show(
        &env, "{\"contents\":{\"kind\":\"markdown\",\"value\":\"# Title\\n\\nSome **bold** and "
              "`code` "
              "words.\\n\\n- one\\n- two\"}}"
    );
    const u8* styles = lsp_ui_hover(env.fx.ws->lspui).styles.ptr;
    TEST_ASSERT(slice_eq(
        hover_text(&env),
        slice_from_cstr("Title\n\nSome bold and code words.\n\n\xe2\x80\xa2 one\n\xe2\x80\xa2 two")
    ));
    TEST_ASSERT(styles[0] == MARKUP_HEADING && styles[4] == MARKUP_HEADING);
    TEST_ASSERT(styles[7] == 0 && styles[12] == MARKUP_BOLD && styles[15] == MARKUP_BOLD);
    TEST_ASSERT(styles[16] == 0 && styles[21] == MARKUP_CODE && styles[24] == MARKUP_CODE);
    keys(&env.fx, "<Esc>");
    TEST_ASSERT(
        !lsp_ui_hover_open(env.fx.ws->lspui) && lsp_ui_hover(env.fx.ws->lspui).styles.len == 0
    );

    hover_show(
        &env, "{\"contents\":[{\"language\":\"c\",\"value\":\"int f(void)\"},\"plain **x**\"]}"
    );
    styles = lsp_ui_hover(env.fx.ws->lspui).styles.ptr;
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("int f(void)\n\nplain x")));
    TEST_ASSERT(styles[0] == MARKUP_CODE && styles[10] == MARKUP_CODE);
    TEST_ASSERT(styles[19] == MARKUP_BOLD);
    keys(&env.fx, "<Esc>");

    hover_show(&env, "{\"contents\":{\"kind\":\"plaintext\",\"value\":\"*lit* `raw`\"}}");
    styles = lsp_ui_hover(env.fx.ws->lspui).styles.ptr;
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("*lit* `raw`")));
    TEST_ASSERT(styles[0] == 0);
    keys(&env.fx, "<Esc>");

    t_destroy(&env);
}

/**
 * verify long hover paragraphs wrap within LSP_HOVER_WRAP_COLS.
 */
static void test_hover_wrap(void) {
    T env = { 0 };
    start(&env, "utf-16", "", TEXT);
    hover_show(
        &env,
        "{\"contents\":{\"kind\":\"markdown\",\"value\":\"alpha beta gamma delta epsilon zeta eta "
        "theta iota kappa lambda mu nu xi omicron pi rho sigma tau upsilon phi chi psi omega\"}}"
    );
    ByteSlice text = hover_text(&env);
    u64 line_len = 0;
    u64 lines = 1;
    for (u64 index = 0; index < text.len; index += 1U) {
        if (text.ptr[index] == '\n') {
            line_len = 0U;
            lines += 1U;
        } else {
            line_len += 1U;
        }
        TEST_ASSERT(line_len <= LSP_HOVER_WRAP_COLS);
    }
    TEST_ASSERT(lines == 2U);
    t_destroy(&env);
}

/**
 * verify legacy code blocks holding long tilde runs remain a single code block.
 */
static void test_hover_fence_len(void) {
    T env = { 0 };
    start(&env, "utf-16", "", TEXT);
    hover_show(
        &env, "{\"contents\":[{\"language\":\"c\",\"value\":\"a\\n~~~~~~~~~~~~\\n**b**\"}]}"
    );
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("a\n~~~~~~~~~~~~\n**b**")));
    ByteSlice style_slice = lsp_ui_hover(env.fx.ws->lspui).styles;
    for (u64 index = 0; index < style_slice.len; index += 1U) {
        TEST_ASSERT(style_slice.ptr[index] == MARKUP_CODE || hover_text(&env).ptr[index] == '\n');
    }
    keys(&env.fx, "<Esc>");
    hover_show(&env, "{\"contents\":[{\"language\":\"c\",\"value\":\"x\"}]}");
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("x")));
    keys(&env.fx, "<Esc>");
    resp(&env, "textDocument_hover", "{\"contents\":[{\"language\":\"c\",\"value\":\"\"}]}");
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, message_has(&env, "no hover"));
    t_destroy(&env);
}

/**
 * verify oversized hovers are capped within limit and end with a truncation marker.
 */
static void test_hover_truncation_marker(void) {
    T env = { 0 };
    start(&env, "utf-16", "", TEXT);
    char json[40000];
    u64 offset = 0;
    const char HEAD[] = "{\"contents\":\"";
    memcpy(json, HEAD, sizeof(HEAD) - 1U);
    offset = sizeof(HEAD) - 1U;
    for (u32 index = 0; index < 3000U; index += 1U) {
        memcpy(json + offset, "abcdefg ", 8);
        offset += 8U;
    }
    memcpy(json + offset, "\"}", 3);
    resp(&env, "textDocument_hover", json);
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, lsp_ui_hover_open(env.fx.ws->lspui));
    ByteSlice text = hover_text(&env);
    TEST_ASSERT(text.len <= LSP_HOVER_MAX_BYTES);
    ByteSlice marker = slice_from_cstr("[truncated]");
    TEST_ASSERT(text.len > marker.len + 1U);
    TEST_ASSERT(slice_eq(slice_drop(text, text.len - marker.len), marker));
    TEST_ASSERT(text.ptr[text.len - marker.len - 1U] == '\n');
    TEST_ASSERT(lsp_ui_hover(env.fx.ws->lspui).styles.ptr[text.len - 1U] == MARKUP_ITALIC);
    keys(&env.fx, "<Esc>");
    hover_show(&env, "{\"contents\":\"short\"}");
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("short")));
    t_destroy(&env);
}

/**
 * run hover checks under both utf-8 and utf-16 encodings.
 */
static void test_hover(void) {
    for (u32 index = 0; index < 2U; index += 1U) {
        hover_case(ENCS[index]);
    }
}

/**
 * exercise definition navigation and jump list remapping under an encoding.
 *
 * @param enc encoding name
 */
static void def_case(const char* enc) {
    T env = { 0 };
    start(&env, enc, "", TEXT);
    char uri[400];
    char body[1200];
    test_fmt(uri, sizeof(uri), "file://%s", env.file);
    loc_json(body, sizeof(body), uri, 0, ecol(enc, 6));
    resp(&env, "textDocument_definition", body);
    at(&env, 14);
    keys(&env.fx, "gd");
    WAIT_UNTIL(&env, head_of(&env) == 7U);
    keys(&env.fx, "<C-o>");
    TEST_ASSERT(head_of(&env) == 14U);
    keys(&env.fx, "<Tab>");
    TEST_ASSERT(head_of(&env) == 7U);
    keys(&env.fx, "<C-o>");
    at(&env, 0);
    keys(&env.fx, "izz<Esc>");
    keys(&env.fx, "<Tab>");
    TEST_ASSERT(head_of(&env) == 9U);
    resp(&env, "textDocument_definition", "null");
    keys(&env.fx, "gd");
    WAIT_UNTIL(&env, message_has(&env, "no definition"));
    resp(&env, "textDocument_definition", "{\"x\":1}");
    keys(&env.fx, "gD");
    t_destroy(&env);
}

/**
 * run definition and jump list tests under both encodings.
 */
static void test_definition_and_jumps(void) {
    for (u32 index = 0; index < 2U; index += 1U) {
        def_case(ENCS[index]);
    }
}

/**
 * exercise multi-file references picker and type definition location links.
 *
 * @param enc encoding name
 */
static void multi_case(const char* enc) {
    T env = { 0 };
    start(&env, enc, "", TEXT);
    char uri[400];
    char other[400];
    char first_loc[600];
    char second_loc[600];
    char third_loc[600];
    char body[2400];
    test_fmt(uri, sizeof(uri), "file://%s", env.file);
    test_fmt(other, sizeof(other), "file://%s/b.fk", env.dir);
    char bpath[400];
    test_fmt(bpath, sizeof(bpath), "%s/b.fk", env.dir);
    write_file(bpath, "x\nsecond \xc3\xa9 target\n");
    loc_json(first_loc, sizeof(first_loc), uri, 1, 4);
    loc_json(second_loc, sizeof(second_loc), other, 1, ecol(enc, 9));
    test_fmt(body, sizeof(body), "[%s,%s]", first_loc, second_loc);
    resp(&env, "textDocument_references", body);
    keys(&env.fx, "gr");
    WAIT_UNTIL(&env, env.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(env.fx.ws->picker.kind == PICKER_LOCATIONS);
    TEST_ASSERT(picker_match_count(&env.fx.ws->picker) == 2U);
    TEST_ASSERT(log_count(&env, "\"includeDeclaration\"") == 1U);
    keys(&env.fx, "<Down><CR>");
    TEST_ASSERT(env.fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx_buf_c(&env.fx) != nullptr && buffer_total_bytes(fx_buf_c(&env.fx)) == 19U);
    TEST_ASSERT(head_of(&env) == 12U);
    keys(&env.fx, "<C-o>");
    TEST_ASSERT(buffer_total_bytes(fx_buf_c(&env.fx)) == strlen(TEXT));
    test_fmt(
        body, sizeof(body),
        "[{\"targetUri\":\"%s\",\"targetRange\":{\"start\":{\"line\":0,"
        "\"character\":0},\"end\":{\"line\":2,\"character\":0}},\"targetSelectionRange\":{"
        "\"start\":{\"line\":2,\"character\":5},\"end\":{\"line\":2,\"character\":6}}}]",
        uri
    );
    test_fmt(third_loc, sizeof(third_loc), "%s", body);
    resp(&env, "textDocument_typeDefinition", third_loc);
    keys(&env.fx, "gy");
    WAIT_UNTIL(&env, head_of(&env) == 13U + 9U + 5U);
    t_destroy(&env);
}

/**
 * run cross-file reference and type definition tests under both encodings.
 */
static void test_refs_cross_file(void) {
    for (u32 index = 0; index < 2U; index += 1U) {
        multi_case(ENCS[index]);
    }
}

/**
 * exercise multi-cursor completion with textEdit and additionalTextEdits.
 *
 * @param enc encoding name
 */
static void comp_case(const char* enc) {
    T env = { 0 };
    start(&env, enc, "", "ab\nzz\nab");
    char body[1200];
    test_fmt(
        body, sizeof(body),
        "{\"isIncomplete\":false,\"items\":[{\"label\":\"abc\",\"kind\":3,\"detail\":\"d\","
        "\"textEdit\":{\"newText\":\"abc\",\"range\":{\"start\":{\"line\":2,\"character\":0},"
        "\"end\":{\"line\":2,\"character\":2}}},\"additionalTextEdits\":[{\"range\":{\"start\":"
        "{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":0}},\"newText\":"
        "\"// \"}]},{\"label\":\"zeta\"},{\"label\":\"abacus\",\"insertText\":\"abacus\"}]}"
    );
    resp(&env, "textDocument_completion", body);
    FX_SET(&env.fx, 1, sel_point(2), sel_point(8));
    keys(&env.fx, "i");
    keys(&env.fx, "<C-x>");
    WAIT_UNTIL(&env, env.fx.ws->comp.open);
    TEST_ASSERT(comp_match_count(&env.fx.ws->comp) == 2U);
    keys(&env.fx, "<C-n><C-p><CR>");
    TEST_ASSERT(!env.fx.ws->comp.open);
    keys(&env.fx, "<Esc>");
    FX_TEXT(&env.fx, "abc\n// zz\nabc");
    keys(&env.fx, "u");
    FX_TEXT(&env.fx, "ab\nzz\nab");
    t_destroy(&env);
}

/**
 * run multi-cursor completion tests under both encodings.
 */
static void test_completion_multi_cursor(void) {
    for (u32 index = 0; index < 2U; index += 1U) {
        comp_case(ENCS[index]);
    }
}

/**
 * verify incomplete completion re-queries on typing and expands snippets.
 */
static void test_comp_snippet_incomplete(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "\n");
    resp(
        &env, "textDocument_completion",
        "{\"isIncomplete\":true,\"items\":[{\"label\":\"alpha\"},{\"label\":\"beta\"},"
        "{\"label\":\"call\",\"insertText\":\"call(${1:arg}, $2)$0\",\"insertTextFormat\":2},"
        "{\"label\":\"all\"}]}"
    );
    at(&env, 0);
    keys(&env.fx, "i");
    keys(&env.fx, "<C-x>");
    WAIT_UNTIL(&env, env.fx.ws->comp.open);
    TEST_ASSERT(comp_match_count(&env.fx.ws->comp) == 4U);
    keys(&env.fx, "c");
    TEST_ASSERT(env.fx.ws->comp.open);
    WAIT_UNTIL(&env, log_count(&env, "textDocument/completion") == 2U);
    WAIT_UNTIL(&env, comp_match_count(&env.fx.ws->comp) >= 1U && env.fx.ws->comp.open);
    keys(&env.fx, "<Tab>");
    FX_TEXT(&env.fx, "call(arg, )\n");
    keys(&env.fx, "<Esc>");
    t_destroy(&env);
}

/**
 * verify stale delayed completion responses are cancelled and discarded.
 */
static void test_comp_stale_discarded(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "x\n");
    resp(&env, "textDocument_completion", "#delay 300\n[{\"label\":\"late\"}]");
    at(&env, 1);
    keys(&env.fx, "i");
    keys(&env.fx, "<C-x>");
    keys(&env.fx, "q");
    WAIT_UNTIL(&env, log_count(&env, "$/cancelRequest") == 1U);
    for (u32 index = 0; index < 50U; index += 1U) {
        pump(&env);
    }
    TEST_ASSERT(!env.fx.ws->comp.open);
    keys(&env.fx, "<Esc>");
    t_destroy(&env);
}

/**
 * verify trigger characters open completion and signature help popups.
 */
static void test_trigger_and_signature(void) {
    T env = { 0 };
    start(&env, "utf-8", "", "x\n");
    resp(&env, "textDocument_completion", "[{\"label\":\"member\"}]");
    resp(
        &env, "textDocument_signatureHelp",
        "{\"signatures\":[{\"label\":\"f(a, bb)\",\"parameters\":[{\"label\":[2,3]},"
        "{\"label\":\"bb\"}]}],\"activeSignature\":0,\"activeParameter\":0}"
    );
    at(&env, 1);
    keys(&env.fx, "i");
    keys(&env.fx, ".");
    WAIT_UNTIL(&env, env.fx.ws->comp.open);
    TEST_ASSERT(log_count(&env, "\"triggerKind\":2") == 1U);
    keys(&env.fx, "<Esc>");
    TEST_ASSERT(!env.fx.ws->comp.open && env.fx.ws->modal.mode == MODE_INSERT);
    keys(&env.fx, "@");
    WAIT_UNTIL(&env, lsp_ui_signature_open(env.fx.ws->lspui));
    LspSignatureView sv = lsp_ui_signature(env.fx.ws->lspui);
    TEST_ASSERT(sv.hl_start == 2U && sv.hl_end == 3U);
    keys(&env.fx, ")");
    TEST_ASSERT(!lsp_ui_signature_open(env.fx.ws->lspui));
    fx_key(&env.fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'k');
    WAIT_UNTIL(&env, lsp_ui_signature_open(env.fx.ws->lspui));
    sv = lsp_ui_signature(env.fx.ws->lspui);
    TEST_ASSERT(sv.hl_start == 2U && sv.hl_end == 3U);
    keys(&env.fx, "<Esc>");
    TEST_ASSERT(!lsp_ui_signature_open(env.fx.ws->lspui) && env.fx.ws->modal.mode == MODE_NORMAL);
    keys(&env.fx, " K");
    WAIT_UNTIL(&env, lsp_ui_signature_open(env.fx.ws->lspui));
    fx_render(&env.fx);
    keys(&env.fx, "<Esc>");
    TEST_ASSERT(!lsp_ui_signature_open(env.fx.ws->lspui));
    t_destroy(&env);
}

/**
 * return an empty provider expansion for auto-off snippet delivery tests.
 *
 * @param context unused provider context.
 * @param token unused provider token.
 * @param out unused provider output.
 * @return success without changing the output buffer.
 */
static ExecStatus expand_empty(void* context, u32 token, SnipExpansion* out) {
    static_cast(void, context);
    static_cast(void, token);
    static_cast(void, out);
    return STATUS_OK;
}

/**
 * report whether the configured fake server has no outstanding request.
 *
 * @param env fixture owning the lsp connection.
 * @return true after every request has received a reply.
 */
static bool server_idle(const T* env) {
    LspServerInfo info = { 0 };
    if (!lsp_server_info(env->fx.ws->lsp, 0U, &info)) {
        return false;
    }
    return info.pending_count == 0U;
}

/**
 * suppress snippet delivery after an auto-off at-sign lsp trigger reply.
 */
static void test_trigger_auto_off(void) {
    T env = { 0 };
    t_init(&env, "--enc=utf-8 --caps=all --trigger=@");
    t_open(&env, "a.fk", "\n");
    wait_open(&env);
    resp(&env, "textDocument_completion", "#delay 100\n[]");
    TEST_ASSERT(ex(&env, "set auto_completion") == STATUS_OK);
    keys(&env.fx, "i@");
    WAIT_UNTIL(&env, log_count(&env, "textDocument/completion") == 1U);
    TEST_ASSERT(ex(&env, "set noauto_completion") == STATUS_OK);
    SnipSpec spec = {
        .name = SLICE_LIT("header"),
        .expand = expand_empty,
    };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(env.fx.ws->snippets, &spec, &id, &old_token) == STATUS_OK);
    WAIT_UNTIL(&env, server_idle(&env));
    TEST_ASSERT(!env.fx.ws->comp.open);
    t_destroy(&env);
}

/**
 * keep server triggers working without auto-completion while offering no snippets.
 */
static void test_trigger_lsp_only(void) {
    T env = { 0 };
    t_init(&env, "--enc=utf-8 --caps=all --trigger=@");
    t_open(&env, "a.fk", "\n");
    wait_open(&env);
    TEST_ASSERT(!env.fx.ws->options.auto_completion);
    const SnipSpec spec = { .name = SLICE_LIT("header"), .expand = expand_empty };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(env.fx.ws->snippets, &spec, &id, &old_token) == STATUS_OK);
    resp(&env, "textDocument_completion", "[{\"label\":\"member\"}]");
    keys(&env.fx, "i@");
    WAIT_UNTIL(&env, env.fx.ws->comp.open);
    TEST_ASSERT(comp_item_count(&env.fx.ws->comp) == 1U);
    TEST_ASSERT(!comp_snippet_selected(env.fx.ws));
    t_destroy(&env);
}

/**
 * offer server items and snippets together when both use the typed trigger.
 */
static void test_trigger_merged(void) {
    T env = { 0 };
    t_init(&env, "--enc=utf-8 --caps=all --trigger=@");
    t_open(&env, "a.fk", "\n");
    wait_open(&env);
    TEST_ASSERT(ex(&env, "set auto_completion") == STATUS_OK);
    const SnipSpec spec = { .name = SLICE_LIT("header"), .expand = expand_empty };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(env.fx.ws->snippets, &spec, &id, &old_token) == STATUS_OK);
    resp(&env, "textDocument_completion", "[{\"label\":\"member\"}]");
    keys(&env.fx, "i@");
    WAIT_UNTIL(&env, comp_match_count(&env.fx.ws->comp) == 2U);
    TEST_ASSERT(comp_snippet_selected(env.fx.ws));
    t_destroy(&env);
}

/**
 * ask the server after the pause when it does not declare the snippet trigger.
 */
static void test_trigger_server_joins(void) {
    T env = { 0 };
    t_init(&env, "--enc=utf-8 --caps=all");
    t_open(&env, "a.fk", "\n");
    wait_open(&env);
    TEST_ASSERT(ex(&env, "set auto_completion") == STATUS_OK);
    TEST_ASSERT(ex(&env, "set completion_min_chars 0") == STATUS_OK);
    const SnipSpec spec = { .name = SLICE_LIT("header"), .expand = expand_empty };
    u32 id = 0U;
    u32 old_token = 0U;
    TEST_ASSERT(snip_reg_put(env.fx.ws->snippets, &spec, &id, &old_token) == STATUS_OK);
    resp(&env, "textDocument_completion", "[{\"label\":\"hello\"}]");
    keys(&env.fx, "i@h");
    TEST_ASSERT(comp_match_count(&env.fx.ws->comp) == 1U);
    TEST_ASSERT(comp_tick(env.fx.ws, env.fx.now + FX_SECOND_NS) == STATUS_OK);
    WAIT_UNTIL(&env, comp_match_count(&env.fx.ws->comp) == 2U);
    TEST_ASSERT(comp_snippet_selected(env.fx.ws));
    t_destroy(&env);
}

/**
 * exercise document formatting, overlap rejection, and stale edit discard.
 *
 * @param enc encoding name
 */
static void format_case(const char* enc) {
    T env = { 0 };
    start(&env, enc, "", "a  b\n  c\n");
    resp(
        &env, "textDocument_formatting",
        "[{\"range\":{\"start\":{\"line\":0,\"character\":1},\"end\":{\"line\":0,"
        "\"character\":3}},\"newText\":\" \"},{\"range\":{\"start\":{\"line\":1,\"character\":0},"
        "\"end\":{\"line\":1,\"character\":2}},\"newText\":\"\"}]"
    );
    TEST_ASSERT(ex(&env, "format") == STATUS_OK);
    WAIT_UNTIL(&env, buffer_total_bytes(fx_buf_c(&env.fx)) == 6U);
    FX_TEXT(&env.fx, "a b\nc\n");
    keys(&env.fx, "u");
    FX_TEXT(&env.fx, "a  b\n  c\n");
    resp(
        &env, "textDocument_formatting",
        "[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,"
        "\"character\":3}},\"newText\":\"x\"},{\"range\":{\"start\":{\"line\":0,\"character\":2},"
        "\"end\":{\"line\":0,\"character\":4}},\"newText\":\"y\"}]"
    );
    TEST_ASSERT(ex(&env, "fmt") == STATUS_OK);
    WAIT_UNTIL(&env, message_has(&env, "rejected"));
    FX_TEXT(&env.fx, "a  b\n  c\n");
    resp(
        &env, "textDocument_formatting",
        "#delay 200\n[{\"range\":{\"start\":{\"line\":0,"
        "\"character\":0},\"end\":{\"line\":0,\"character\":1}},\"newText\":\"Q\"}]"
    );
    TEST_ASSERT(ex(&env, "format") == STATUS_OK);
    keys(&env.fx, "iz<Esc>");
    WAIT_UNTIL(&env, message_has(&env, "discarded"));
    t_destroy(&env);
}

/**
 * run document formatting tests under both encodings.
 */
static void test_format(void) {
    for (u32 index = 0; index < 2U; index += 1U) {
        format_case(ENCS[index]);
    }
}

/**
 * exercise cross-file rename and version mismatch abort under an encoding.
 *
 * @param enc encoding name
 */
static void rename_case(const char* enc) {
    T env = { 0 };
    start(&env, enc, "", "foo bar\nfoo\n");
    char bpath[400];
    test_fmt(bpath, sizeof(bpath), "%s/b.fk", env.dir);
    write_file(bpath, "foo\n");
    char body[1500];
    test_fmt(
        body, sizeof(body),
        "{\"changes\":{\"file://%s\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
        "\"end\":{\"line\":0,\"character\":3}},\"newText\":\"qux\"},{\"range\":{\"start\":"
        "{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":3}},\"newText\":"
        "\"qux\"}],\"file://%s\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":"
        "{\"line\":0,\"character\":3}},\"newText\":\"qux\"}]}}",
        env.file, bpath
    );
    resp(&env, "textDocument_rename", body);
    at(&env, 1);
    keys(&env.fx, " r");
    TEST_ASSERT(env.fx.ws->modal.mode == MODE_COMMAND && env.fx.ws->prompt.kind == PROMPT_RENAME);
    TEST_ASSERT(slice_eq(byte_buffer_slice(env.fx.ws->prompt.text), slice_from_cstr("foo")));
    keys(&env.fx, "<BS><BS><BS>qux<CR>");
    WAIT_UNTIL(&env, buffer_total_bytes(fx_buf_c(&env.fx)) == 12U && message_has(&env, "unsaved"));
    FX_TEXT(&env.fx, "qux bar\nqux\n");
    TEST_ASSERT(message_has(&env, "2 files changed"));
    arena_reset(env.fx.frame);
    BufferId other = ws_find_path(env.fx.ws, slice_from_cstr(bpath));
    TEST_ASSERT(!buffer_id_is_null(other) && ws_buffer_dirty(env.fx.ws, other));
    keys(&env.fx, "u");
    FX_TEXT(&env.fx, "foo bar\nfoo\n");
    test_fmt(
        body, sizeof(body),
        "{\"documentChanges\":[{\"textDocument\":{\"uri\":\"file://%s\",\"version\":999},"
        "\"edits\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,"
        "\"character\":3}},\"newText\":\"zzz\"}]}]}",
        env.file
    );
    resp(&env, "textDocument_rename", body);
    keys(&env.fx, " r<CR>");
    WAIT_UNTIL(&env, message_has(&env, "aborted"));
    FX_TEXT(&env.fx, "foo bar\nfoo\n");
    t_destroy(&env);
}

/**
 * run rename tests under both encodings.
 */
static void test_rename(void) {
    for (u32 index = 0; index < 2U; index += 1U) {
        rename_case(ENCS[index]);
    }
}

/**
 * close the buffer a test names as soon as another one reports a change.
 *
 * @param context test fixture state
 * @param event event being delivered
 */
static void close_other(void* context, const WsEvent* event) {
    T* env = static_cast(T*, context);
    if (event->kind != WS_EVT_DIRTY_CHANGED) {
        return;
    }
    char path[400];
    test_fmt(path, sizeof(path), "%s/b.fk", env->dir);
    const BufferId other = ws_find_path(env->fx.ws, slice_from_cstr(path));
    if (!buffer_id_is_null(other)) {
        TEST_ASSERT(ws_close_buffer(env->fx.ws, other, true) == STATUS_OK);
    }
}

/**
 * verify a rename stops when a hook closes a file the rename has still to change.
 */
static void test_rename_closed(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "foo\n");
    char first[400];
    test_fmt(first, sizeof(first), "%s", env.file);
    t_open(&env, "b.fk", "foo\n");
    wait_open(&env);
    char body[1500];
    test_fmt(
        body, sizeof(body),
        "{\"changes\":{\"file://%s\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
        "\"end\":{\"line\":0,\"character\":3}},\"newText\":\"qux\"}],\"file://%s\":[{"
        "\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,"
        "\"character\":3}},\"newText\":\"qux\"}]}}",
        first, env.file
    );
    resp(&env, "textDocument_rename", body);
    ex_open(&env, first);
    u32 observer = 0;
    TEST_ASSERT(
        ws_bus_subscribe(env.fx.ws->bus, (WsObserver){ &env, close_other, "close" }, &observer)
        == STATUS_OK
    );
    keys(&env.fx, " r<CR>");
    WAIT_UNTIL(&env, message_has(&env, "aborted"));
    FX_TEXT(&env.fx, "qux\n");
    ws_bus_unsubscribe(env.fx.ws->bus, observer);
    t_destroy(&env);
}

/**
 * verify code action execution, executeCommand forwarding, and workspace/applyEdit.
 */
static void test_code_action_edit(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "foo\nbar\n");
    char body[1500];
    test_fmt(
        body, sizeof(body),
        "[{\"title\":\"Fix it\",\"edit\":{\"changes\":{\"file://%s\":[{\"range\":{\"start\":"
        "{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":3}},\"newText\":"
        "\"FOO\"}]}},\"command\":{\"title\":\"c\",\"command\":\"do.it\",\"arguments\":[1]}},"
        "{\"title\":\"Other\",\"disabled\":{\"reason\":\"no\"}}]",
        env.file
    );
    resp(&env, "textDocument_codeAction", body);
    publish(&env, "diag 0 0 0 3 1 bad\npublish cur\n");
    WAIT_UNTIL(&env, lsp_diags_count(lsp_doc_diags(cur_doc(&env))) == 1U);
    keys(&env.fx, " a");
    WAIT_UNTIL(&env, env.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(env.fx.ws->picker.kind == PICKER_ACTIONS);
    TEST_ASSERT(picker_match_count(&env.fx.ws->picker) == 1U);
    TEST_ASSERT(log_count(&env, "\"diagnostics\":[{") == 1U);
    keys(&env.fx, "<CR>");
    FX_TEXT(&env.fx, "FOO\nbar\n");
    WAIT_UNTIL(&env, log_count(&env, "workspace/executeCommand") == 1U);
    TEST_ASSERT(log_count(&env, "\"arguments\":[1]") == 1U);
    char script[1400];
    test_fmt(
        script, sizeof(script),
        "request workspace/applyEdit {\"edit\":{\"changes\":{\"file://%s\":[{\"range\":{"
        "\"start\":{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":3}},"
        "\"newText\":\"BAR\"}]}}}\n",
        env.file
    );
    ctl(&env, script);
    WAIT_UNTIL(&env, line_has_both(env.log, "\"id\":\"s1\"", "\"applied\":true"));
    FX_TEXT(&env.fx, "FOO\nBAR\n");
    test_fmt(
        script, sizeof(script),
        "request workspace/applyEdit {\"edit\":{\"documentChanges\":[{\"textDocument\":{"
        "\"uri\":\"file://%s\",\"version\":777},\"edits\":[]}]}}\n",
        env.file
    );
    ctl(&env, script);
    WAIT_UNTIL(&env, line_has_both(env.log, "\"id\":\"s1\"", "\"applied\":false"));
    FX_TEXT(&env.fx, "FOO\nBAR\n");
    t_destroy(&env);
}

/**
 * verify unsupported feature messages, server error reporting, and cancellation.
 */
static void test_errors_and_cancel(void) {
    T env = { 0 };
    start(&env, "utf-16", "--caps=hover", "foo\n");
    keys(&env.fx, "gd");
    TEST_ASSERT(message_has(&env, "not supported"));
    resp(&env, "textDocument_hover", "#error boom\n");
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, message_has(&env, "boom"));
    resp(&env, "textDocument_hover", "#delay 400\n{\"contents\":\"slow\"}");
    keys(&env.fx, " k");
    keys(&env.fx, "<Esc> k");
    WAIT_UNTIL(&env, log_count(&env, "$/cancelRequest") == 1U);
    t_destroy(&env);
    T plain = { 0 };
    t_init_with(&plain, "", false);
    t_open(&plain, "a.fk", "x\n");
    keys(&plain.fx, " k");
    TEST_ASSERT(message_has(&plain, "no language server"));
    t_destroy(&plain);
}

/**
 * configure deterministic minimal UI options for rendering assertions.
 *
 * @param env test fixture state
 */
static void modern_ui(T* env) {
    env->fx.ws->options.ui = ui_options_default();
    env->fx.ws->options.ui.icons = false;
    env->fx.ws->options.ui.tabline = TABLINE_NEVER;
    env->fx.ws->options.ui.cursorline = false;
    env->fx.ws->options.ui.indent_guides = false;
    env->fx.ws->options.layout.relative_line_numbers = false;
    theme_reset_default(env->fx.ws->theme);
    ws_relayout(env->fx.ws);
    fx_view(&env->fx)->cfg.show_line_numbers = false;
}

/**
 * verify inlay hint rendering, remapping, refresh, and display toggle.
 */
static void test_inlay_hints_server(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\nfn main() {}\n");
    modern_ui(&env);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\"},"
        "{\"position\":{\"line\":1,\"character\":7},\"label\":[{\"value\":\"a\"},"
        "{\"value\":\"b\"}],\"paddingLeft\":true}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 2U);
    TEST_ASSERT(log_count(&env, "textDocument/inlayHint") == 1U);
    TEST_ASSERT(!lsp_hints_is_stale(lsp_doc_hints(cur_doc(&env))));
    fx_render(&env.fx);
    TEST_ASSERT(fx_row_starts_with(&env.fx, 0, "let x: i32 = 1;"));
    TEST_ASSERT(fx_row_starts_with(&env.fx, 1, "fn main ab() {}"));
    FX_TEXT(&env.fx, "let x = 1;\nfn main() {}\n");
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":7},\"label\":\": u8\"}]"
    );
    keys(&env.fx, "ggiZ<Esc>");
    TEST_ASSERT(lsp_hints_items(lsp_doc_hints(cur_doc(&env)))[0].byte == 6U);
    TEST_ASSERT(lsp_hints_is_stale(lsp_doc_hints(cur_doc(&env))));
    fx_render(&env.fx);
    TEST_ASSERT(fx_row_starts_with(&env.fx, 0, "Zlet x: i32 = 1;"));
    WAIT_UNTIL(&env, log_count(&env, "textDocument/inlayHint") == 2U);
    WAIT_UNTIL(
        &env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U
                  && lsp_hints_items(lsp_doc_hints(cur_doc(&env)))[0].byte == 7U
    );
    fx_render(&env.fx);
    TEST_ASSERT(fx_row_starts_with(&env.fx, 0, "Zlet x : u8= 1;"));
    env.fx.ws->options.ui.inlay_hints = false;
    u64 before = log_count(&env, "textDocument/inlayHint");
    keys(&env.fx, "ix<Esc>");
    for (u32 index = 0; index < 40U; index += 1U) {
        pump(&env);
    }
    TEST_ASSERT(log_count(&env, "textDocument/inlayHint") == before);
    t_destroy(&env);
}

/**
 * map declared and unsupported inlay hint kinds to layout roles.
 */
static void test_hint_kind_mapping(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "abcd\n");
    modern_ui(&env);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":0},\"label\":\"type\",\"kind\":1},"
        "{\"position\":{\"line\":0,\"character\":1},\"label\":\"param\",\"kind\":2},"
        "{\"position\":{\"line\":0,\"character\":2},\"label\":\"unknown\",\"kind\":99},"
        "{\"position\":{\"line\":0,\"character\":3},\"label\":\"missing\"},"
        "{\"position\":{\"line\":0,\"character\":4},\"label\":\"fraction\",\"kind\":1.5}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 5U);
    const LspHint* hints = lsp_hints_items(lsp_doc_hints(cur_doc(&env)));
    TEST_ASSERT(hints[0].style == LAYOUT_VIRT_STYLE_TYPE);
    TEST_ASSERT(hints[1].style == LAYOUT_VIRT_STYLE_PARAMETER);
    TEST_ASSERT(hints[2].style == LAYOUT_VIRT_STYLE_DEFAULT);
    TEST_ASSERT(hints[3].style == LAYOUT_VIRT_STYLE_DEFAULT);
    TEST_ASSERT(hints[4].style == LAYOUT_VIRT_STYLE_DEFAULT);
    t_destroy(&env);
}

/**
 * verify that a hint label location takes precedence over definition requests.
 */
static void test_hint_def_exact(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    char uri[400];
    char hint[1200];
    test_fmt(uri, sizeof(uri), "file://%s", env.file);
    test_fmt(
        hint, sizeof(hint),
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":[{\"value\":\": i32\","
        "\"location\":{\"uri\":\"%s\",\"range\":{\"start\":{\"line\":0,"
        "\"character\":5},\"end\":{\"line\":0,\"character\":6}}}},"
        "{\"value\":\" = i32\",\"location\":{\"uri\":\"%s\",\"range\":{\"start\":{"
        "\"line\":0,\"character\":9},\"end\":{\"line\":0,\"character\":10}}}}]}]",
        uri, uri
    );
    resp(&env, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    at(&env, 5);
    keys(&env.fx, "gd");
    TEST_ASSERT(head_of(&env) == 5U);
    TEST_ASSERT(log_count(&env, "textDocument/definition") == 0U);
    keys(&env.fx, "<C-o>");
    TEST_ASSERT(head_of(&env) == 5U);
    t_destroy(&env);
}

/**
 * confirm an edit-group no-op falls through to ordinary definition navigation.
 */
static void test_hint_edit_group(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    char uri[400];
    char hint[1000];
    test_fmt(uri, sizeof(uri), "file://%s", env.file);
    test_fmt(
        hint, sizeof(hint),
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":[{\"value\":\": i32\","
        "\"location\":{\"uri\":\"%s\",\"range\":{\"start\":{\"line\":0,"
        "\"character\":7},\"end\":{\"line\":0,\"character\":8}}}}]}]",
        uri
    );
    resp(&env, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    at(&env, 5);
    keys(&env.fx, "i");
    TEST_ASSERT(ws_focused_buffer(env.fx.ws)->group_open);
    ws_set_message(env.fx.ws, "keep this message");
    TEST_ASSERT(lfeat_navigate(env.fx.ws->lsp, LFEAT_NAV_DEFINITION) == STATUS_OK);
    TEST_ASSERT(head_of(&env) == 5U);
    TEST_ASSERT(fx_message_is(&env.fx, "keep this message"));
    WAIT_UNTIL(&env, log_count(&env, "textDocument/definition") == 1U);
    TEST_ASSERT(ws_focused_buffer(env.fx.ws)->group_open);
    TEST_ASSERT(lcmd_jump_buffer(env.fx.ws, ws_focused_view(env.fx.ws)->buffer, 7U) == STATUS_OK);
    TEST_ASSERT(fx_message_is(&env.fx, "cannot jump while an edit is open"));
    keys(&env.fx, "<Esc>");
    t_destroy(&env);
}

/**
 * confirm ordinary definition navigation runs when an inlay location cannot be used.
 *
 * @param prefix json fragment before the file uri
 * @param suffix optional json fragment after the file uri
 * @param edit true to mutate the buffer before navigating
 */
static void hint_fallback_case(const char* prefix, const char* suffix, bool edit) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    char hint[1600];
    char label_part[900];
    char uri[400];
    char definition_uri[400];
    char definition[800];
    test_fmt(uri, sizeof(uri), "file://%s", env.file);
    test_fmt(definition_uri, sizeof(definition_uri), "file://%s", env.file);
    if (suffix != nullptr) {
        test_fmt(label_part, sizeof(label_part), "%s%s%s", prefix, uri, suffix);
    } else {
        test_fmt(label_part, sizeof(label_part), "%s", prefix);
    }
    test_fmt(
        hint, sizeof(hint), "[{\"position\":{\"line\":0,\"character\":5},\"label\":[%s]}]",
        label_part
    );
    resp(&env, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    if (edit) {
        keys(&env.fx, "ggix<Esc>");
        at(&env, 6);
    } else {
        at(&env, 5);
    }
    loc_json(definition, sizeof(definition), definition_uri, 0, 7);
    resp(&env, "textDocument_definition", definition);
    keys(&env.fx, "gd");
    WAIT_UNTIL(&env, head_of(&env) == 7U);
    TEST_ASSERT(log_count(&env, "textDocument/definition") == 1U);
    t_destroy(&env);
}

/**
 * verify fallback for absent, malformed, non-file, and stale hint locations.
 */
static void test_hint_def_fallbacks(void) {
    hint_fallback_case("{\"value\":\"label\"}", nullptr, false);
    hint_fallback_case(
        "{\"value\":\"label\",\"location\":{\"uri\":\"file://",
        "\",\"range\":{\"start\":{},\"end\":{}}}}", false
    );
    hint_fallback_case(
        "{\"value\":\"label\",\"location\":{\"uri\":\"file://",
        "\",\"range\":{\"start\":{\"line\":0,\"character\":99},"
        "\"end\":{\"line\":0,\"character\":100}}}}",
        false
    );
    hint_fallback_case(
        "{\"value\":\"label\",\"location\":{\"uri\":\"https://example.test/a\","
        "\"range\":{\"start\":{\"line\":0,\"character\":7},"
        "\"end\":{\"line\":0,\"character\":8}}}}",
        nullptr, false
    );
    hint_fallback_case(
        "{\"value\":\"label\",\"location\":{\"uri\":\"file://",
        "\",\"range\":{\"start\":{\"line\":0,\"character\":7},"
        "\"end\":{\"line\":0,\"character\":8}}}}",
        true
    );
}

/**
 * verify definition navigation skips unusable hint locations before reaching a usable target.
 */
static void test_hint_skips_bad(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    char uri[400];
    char missing_uri[480];
    char hint[2200];
    test_fmt(uri, sizeof(uri), "file://%s", env.file);
    test_fmt(missing_uri, sizeof(missing_uri), "file://%s/missing-target", env.dir);
    test_fmt(
        hint, sizeof(hint),
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":["
        "{\"value\":\"missing\",\"location\":{\"uri\":\"%s\","
        "\"range\":{\"start\":{\"line\":0,\"character\":7},"
        "\"end\":{\"line\":0,\"character\":8}}}},"
        "{\"value\":\"outside\",\"location\":{\"uri\":\"%s\","
        "\"range\":{\"start\":{\"line\":8,\"character\":0},"
        "\"end\":{\"line\":8,\"character\":1}}}},"
        "{\"value\":\"usable\",\"location\":{\"uri\":\"%s\","
        "\"range\":{\"start\":{\"line\":0,\"character\":7},"
        "\"end\":{\"line\":0,\"character\":8}}}}]}]",
        missing_uri, uri, uri
    );
    resp(&env, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    at(&env, 5);
    keys(&env.fx, "gd");
    TEST_ASSERT(head_of(&env) == 7U);
    TEST_ASSERT(log_count(&env, "textDocument/definition") == 0U);
    keys(&env.fx, "<C-o>");
    TEST_ASSERT(head_of(&env) == 5U);
    t_destroy(&env);
}

/**
 * verify ordinary definition navigation runs after every hint location is unusable.
 */
static void test_hint_all_bad(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    char uri[400];
    char missing_uri[480];
    char hint[1800];
    char definition[800];
    test_fmt(uri, sizeof(uri), "file://%s", env.file);
    test_fmt(missing_uri, sizeof(missing_uri), "file://%s/missing-target", env.dir);
    test_fmt(
        hint, sizeof(hint),
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":["
        "{\"value\":\"missing\",\"location\":{\"uri\":\"%s\","
        "\"range\":{\"start\":{\"line\":0,\"character\":7},"
        "\"end\":{\"line\":0,\"character\":8}}}},"
        "{\"value\":\"outside\",\"location\":{\"uri\":\"%s\","
        "\"range\":{\"start\":{\"line\":8,\"character\":0},"
        "\"end\":{\"line\":8,\"character\":1}}}}]}]",
        missing_uri, uri
    );
    resp(&env, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    loc_json(definition, sizeof(definition), uri, 0, 9);
    resp(&env, "textDocument_definition", definition);
    at(&env, 5);
    keys(&env.fx, "gd");
    WAIT_UNTIL(&env, head_of(&env) == 9U);
    TEST_ASSERT(log_count(&env, "textDocument/definition") == 1U);
    t_destroy(&env);
}

/**
 * verify markup tooltip rendering without sending a hover request.
 */
static void test_hint_tip_exact(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":{\"kind\":\"markdown\",\"value\":\"**type** detail\"}}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    at(&env, 5);
    u64 requests = log_count(&env, "textDocument/hover");
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, lsp_ui_hover_open(env.fx.ws->lspui));
    TEST_ASSERT(log_count(&env, "textDocument/hover") == requests);
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("type detail")));
    TEST_ASSERT(lsp_ui_hover(env.fx.ws->lspui).styles.ptr[0] == MARKUP_BOLD);
    t_destroy(&env);
}

/**
 * verify fenced tooltip tokens reach the popup theme colors.
 */
static void test_hint_tip_color(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":{\"kind\":\"markdown\",\"value\":\"```c\\nconst int answer = 42;\\n```\"}}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    at(&env, 5);
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, lsp_ui_hover_open(env.fx.ws->lspui));
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("const int answer = 42;")));
    RenderCursor cursor = { .row = 0, .col = 0, .visible = true };
    TEST_ASSERT(popup_render(env.fx.ws, env.fx.grid, cursor, nullptr) == STATUS_OK);
    const Cell* keyword = cell_grid_at(env.fx.grid, 1, 1);
    TEST_ASSERT(keyword != nullptr);
    TEST_ASSERT(color_eq(keyword->fg, theme_token_color(env.fx.ws->theme, TOKEN_KEYWORD)));
    t_destroy(&env);
}

/**
 * verify string tooltip rendering at its exact anchor.
 */
static void test_hint_tip_string(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":\"earlier tooltip\"},{\"position\":{\"line\":0,\"character\":5},"
        "\"label\":\": u8\",\"tooltip\":\"string tooltip\"}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 2U);
    at(&env, 5);
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, lsp_ui_hover_open(env.fx.ws->lspui));
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("string tooltip")));
    t_destroy(&env);
}

/**
 * verify another byte falls back to a regular server hover request.
 */
static void test_hint_tip_fallback(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":\"hint detail\"}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    resp(&env, "textDocument_hover", "{\"contents\":\"normal hover\"}");
    at(&env, 4);
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, lsp_ui_hover_open(env.fx.ws->lspui));
    TEST_ASSERT(log_count(&env, "textDocument/hover") == 1U);
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("normal hover")));
    t_destroy(&env);
}

/**
 * verify editing the document invalidates previously owned tooltip text.
 */
static void test_hint_tip_stale(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":\"stale tooltip\"}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    keys(&env.fx, "ggix<Esc>");
    TEST_ASSERT(lsp_hints_is_stale(lsp_doc_hints(cur_doc(&env))));
    resp(&env, "textDocument_hover", "{\"contents\":\"fresh hover\"}");
    at(&env, 5);
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, lsp_ui_hover_open(env.fx.ws->lspui));
    TEST_ASSERT(log_count(&env, "textDocument/hover") == 1U);
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("fresh hover")));
    t_destroy(&env);
}

/**
 * verify a late hover answer cannot replace a newer tooltip popup.
 */
static void test_hint_tip_wins(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "let x = 1;\n");
    modern_ui(&env);
    resp(&env, "textDocument_hover", "#delay 300\n{\"contents\":\"older hover\"}");
    at(&env, 5);
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, log_count(&env, "textDocument/hover") == 1U);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":\"new tooltip\"}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    keys(&env.fx, " k");
    WAIT_UNTIL(&env, slice_eq(hover_text(&env), slice_from_cstr("new tooltip")));
    for (u32 index = 0; index < 60U; index += 1U) {
        pump(&env);
    }
    TEST_ASSERT(slice_eq(hover_text(&env), slice_from_cstr("new tooltip")));
    t_destroy(&env);
}

/**
 * verify scrolling requests fresh inlay hints for the new visible range.
 */
static void test_hints_scroll_refresh(void) {
    T env = { 0 };
    char text[1200] = { 0 };
    for (u32 index = 0; index < 80U; index += 1U) {
        char line[24];
        test_fmt(line, sizeof(line), "let v%u = 1;\n", index);
        strcat(text, line);
    }
    start(&env, "utf-16", "", text);
    modern_ui(&env);
    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":6},\"label\":\": i32\"}]"
    );
    WAIT_UNTIL(&env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U);
    TEST_ASSERT(log_count(&env, "textDocument/inlayHint") == 1U);
    u32 lo_line = 0;
    u32 hi_line = 0;
    lsp_hints_range(lsp_doc_hints(cur_doc(&env)), &lo_line, &hi_line);
    TEST_ASSERT(lo_line == 0U);
    for (u32 index = 0; index < 40U; index += 1U) {
        pump(&env);
    }
    TEST_ASSERT(log_count(&env, "textDocument/inlayHint") == 1U);
    TEST_ASSERT(!lsp_hints_is_stale(lsp_doc_hints(cur_doc(&env))));

    resp(
        &env, "textDocument_inlayHint",
        "[{\"position\":{\"line\":60,\"character\":7},\"label\":\": u8\"}]"
    );
    keys(&env.fx, "60j");
    fx_render(&env.fx);
    TEST_ASSERT(fx_view(&env.fx)->anchor.top_line_byte > 0U);
    WAIT_UNTIL(&env, log_count(&env, "textDocument/inlayHint") == 2U);
    WAIT_UNTIL(
        &env, lsp_hints_count(lsp_doc_hints(cur_doc(&env))) == 1U
                  && lsp_hints_items(lsp_doc_hints(cur_doc(&env)))[0].byte > 0U
    );
    lsp_hints_range(lsp_doc_hints(cur_doc(&env)), &lo_line, &hi_line);
    TEST_ASSERT(lo_line > 0U);
    TEST_ASSERT(hi_line > lo_line);
    TEST_ASSERT(!lsp_hints_is_stale(lsp_doc_hints(cur_doc(&env))));
    u64 settled = log_count(&env, "textDocument/inlayHint");
    for (u32 index = 0; index < 40U; index += 1U) {
        pump(&env);
    }
    TEST_ASSERT(log_count(&env, "textDocument/inlayHint") == settled);
    t_destroy(&env);
}

/**
 * verify hierarchical document symbols populate statusline breadcrumbs.
 */
static void test_breadcrumb_symbols(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "mod m {\n    fn inner() {}\n}\nfn other() {}\n");
    modern_ui(&env);
    env.fx.ws->options.ui.clock = false;
    resp(
        &env, "textDocument_documentSymbol",
        "[{\"name\":\"m\",\"kind\":2,\"range\":{\"start\":{\"line\":0,\"character\":0},"
        "\"end\":{\"line\":2,\"character\":1}},\"selectionRange\":{\"start\":{\"line\":0,"
        "\"character\":4},\"end\":{\"line\":0,\"character\":5}},\"children\":[{\"name\":"
        "\"inner\",\"kind\":12,\"range\":{\"start\":{\"line\":1,\"character\":4},\"end\":"
        "{\"line\":1,\"character\":17}},\"selectionRange\":{\"start\":{\"line\":1,"
        "\"character\":7},\"end\":{\"line\":1,\"character\":12}}}]},{\"name\":\"other\","
        "\"kind\":12,\"range\":{\"start\":{\"line\":3,\"character\":0},\"end\":{\"line\":3,"
        "\"character\":14}},\"selectionRange\":{\"start\":{\"line\":3,\"character\":3},"
        "\"end\":{\"line\":3,\"character\":8}}}]"
    );
    WAIT_UNTIL(&env, lsp_symbols_count(lsp_doc_symbols(cur_doc(&env))) == 3U);
    env.fx.ws->msg_log->message_len = 0;
    at(&env, 12);
    fx_render(&env.fx);
    TEST_ASSERT(
        fx_status_contains(&env.fx, "a.fk > inner") || fx_status_contains(&env.fx, "> inner")
    );
    at(&env, 1);
    fx_render(&env.fx);
    TEST_ASSERT(fx_status_contains(&env.fx, "> m"));
    TEST_ASSERT(!fx_status_contains(&env.fx, "inner"));
    at(&env, 40);
    fx_render(&env.fx);
    TEST_ASSERT(fx_status_contains(&env.fx, "> other"));
    keys(&env.fx, "ggO<Esc>");
    at(&env, 0);
    fx_render(&env.fx);
    TEST_ASSERT(lsp_symbols_is_stale(lsp_doc_symbols(cur_doc(&env))));
    WAIT_UNTIL(&env, log_count(&env, "textDocument/documentSymbol") == 2U);
    t_destroy(&env);
    T plain = { 0 };
    t_init_with(&plain, "", false);
    t_open(&plain, "a.fk", "x\n");
    modern_ui(&plain);
    fx_render(&plain.fx);
    TEST_ASSERT(!fx_status_contains(&plain.fx, ">  "));
    t_destroy(&plain);
}

#define LOC(l0, c0, l1, c1) \
    "\"location\":{\"uri\":\"file:///x\",\"range\":{\"start\":{\"line\":" #l0 \
    ",\"character\":" #c0 "},\"end\":{\"line\":" #l1 ",\"character\":" #c1 "}}}"

/**
 * verify breadcrumb chains built from flat SymbolInformation arrays.
 */
static void test_breadcrumb_flat_chain(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "mod m {\nimpl S {\nfn run() {}\n}\n}\nfn other() {}\n");
    modern_ui(&env);
    env.fx.ws->options.ui.clock = false;
    resp(
        &env, "textDocument_documentSymbol",
        "[{\"name\":\"run\",\"kind\":12," LOC(
            2, 0, 2, 11
        ) "},"
          "{\"name\":\"S\",\"kind\":5," LOC(1, 0, 3, 1) "},"
                                                        "{\"name\":\"m\",\"kind\":2," LOC(
                                                            0, 0, 4, 1
                                                        ) "},"
                                                          "{\"name\":\"other\",\"kind\":12," LOC(
                                                              5, 0, 5, 13
                                                          ) "}]"
    );
    WAIT_UNTIL(&env, lsp_symbols_count(lsp_doc_symbols(cur_doc(&env))) == 4U);
    env.fx.ws->msg_log->message_len = 0;
    at(&env, 20);
    fx_render(&env.fx);
    TEST_ASSERT(fx_status_contains(&env.fx, "m > S > run"));
    at(&env, 10);
    fx_render(&env.fx);
    TEST_ASSERT(fx_status_contains(&env.fx, "m > S"));
    TEST_ASSERT(!fx_status_contains(&env.fx, "run"));
    at(&env, 1);
    fx_render(&env.fx);
    TEST_ASSERT(fx_status_contains(&env.fx, "> m"));
    TEST_ASSERT(!fx_status_contains(&env.fx, "m > S"));
    at(&env, 33);
    fx_render(&env.fx);
    TEST_ASSERT(fx_status_contains(&env.fx, "> other"));
    TEST_ASSERT(!fx_status_contains(&env.fx, "m > S"));
    t_destroy(&env);
}

/**
 * verify long breadcrumb chains truncate leading ancestor segments.
 */
static void test_breadcrumb_trunc_left(void) {
    T env = { 0 };
    start(
        &env, "utf-16", "",
        "mod outer_module_name {\nimpl InnerImplName {\nfn function_name() {}\n}\n}\n"
    );
    modern_ui(&env);
    env.fx.ws->options.ui.clock = false;
    resp(
        &env, "textDocument_documentSymbol",
        "[{\"name\":\"outer_module_name\",\"kind\":2," LOC(
            0, 0, 4, 1
        ) "},"
          "{\"name\":\"InnerImplName\",\"kind\":5," LOC(
              1, 0, 3, 1
          ) "},"
            "{\"name\":\"function_name\",\"kind\":12," LOC(2, 0, 2, 21) "}]"
    );
    WAIT_UNTIL(&env, lsp_symbols_count(lsp_doc_symbols(cur_doc(&env))) == 3U);
    env.fx.ws->msg_log->message_len = 0;
    at(&env, 50);
    fx_render(&env.fx);
    TEST_ASSERT(fx_status_contains(&env.fx, "function_name"));
    TEST_ASSERT(!fx_status_contains(&env.fx, "outer_module_name"));
    TEST_ASSERT(fx_status_contains(&env.fx, " > function_name"));
    t_destroy(&env);
}

/**
 * check whether a rendered cell foreground matches the expected color.
 *
 * @param fx fixture supplying the rendered cell grid
 * @param row cell row index
 * @param column cell column index
 * @param want expected foreground color
 * @return true when both colors match
 */
static bool cell_fg_is(const Fx* fx, u16 row, u16 column, CellColor want) {
    return color_eq(cell_grid_at(fx->grid, row, column)->fg, want);
}

/**
 * verify semantic token highlighting colors and option toggles.
 */
static void test_sem_tokens_highlight(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "fn foo(x) {\n    let s = \"hi\";\n}\n");
    modern_ui(&env);
    env.fx.ws->options.layout.show_line_numbers = false;
    fx_view(&env.fx)->cfg.show_line_numbers = false;
    resp(
        &env, "textDocument_semanticTokens_full",
        "{\"data\":[0,0,2,0,0, 0,3,3,1,0, 0,4,1,2,0, 1,4,3,0,0, 0,4,1,2,0, 0,4,4,3,0, "
        "1,0,1,7,0]}"
    );
    WAIT_UNTIL(&env, lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&env))) == 6U);
    at(&env, 10);
    fx_render(&env.fx);
    const Theme* theme = env.fx.ws->theme;
    TEST_ASSERT(cell_fg_is(&env.fx, 0, 0, theme_role_color(theme, THEME_ROLE_SYN_KEYWORD)));
    TEST_ASSERT(cell_fg_is(&env.fx, 0, 3, theme_role_color(theme, THEME_ROLE_SYN_FUNCTION)));
    TEST_ASSERT(cell_fg_is(&env.fx, 0, 7, theme_role_color(theme, THEME_ROLE_SYN_VARIABLE)));
    TEST_ASSERT(cell_fg_is(&env.fx, 1, 4, theme_role_color(theme, THEME_ROLE_SYN_KEYWORD)));
    TEST_ASSERT(cell_fg_is(&env.fx, 1, 8, theme_role_color(theme, THEME_ROLE_SYN_VARIABLE)));
    TEST_ASSERT(cell_fg_is(&env.fx, 1, 12, theme_role_color(theme, THEME_ROLE_SYN_STRING)));
    TEST_ASSERT(cell_fg_is(&env.fx, 2, 0, theme_role_color(theme, THEME_ROLE_FG)));

    TEST_ASSERT(ex(&env, "set nosemantic_tokens") == STATUS_OK);
    TEST_ASSERT(!env.fx.ws->options.ui.semantic_tokens);
    fx_render(&env.fx);
    TEST_ASSERT(cell_fg_is(&env.fx, 0, 0, theme_role_color(theme, THEME_ROLE_FG)));
    TEST_ASSERT(cell_fg_is(&env.fx, 0, 3, theme_role_color(theme, THEME_ROLE_FG)));

    TEST_ASSERT(ex(&env, "set semantic_tokens") == STATUS_OK);
    TEST_ASSERT(env.fx.ws->options.ui.semantic_tokens);
    fx_render(&env.fx);
    TEST_ASSERT(cell_fg_is(&env.fx, 0, 0, theme_role_color(theme, THEME_ROLE_SYN_KEYWORD)));

    TEST_ASSERT(ex(&env, "set syntax off") == STATUS_OK);
    fx_render(&env.fx);
    TEST_ASSERT(cell_fg_is(&env.fx, 0, 0, theme_role_color(theme, THEME_ROLE_FG)));

    TEST_ASSERT(ex(&env, "set syntax auto") == STATUS_OK);
    WAIT_UNTIL(&env, lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&env))) == 6U);
    fx_render(&env.fx);
    TEST_ASSERT(cell_fg_is(&env.fx, 0, 0, theme_role_color(theme, THEME_ROLE_SYN_KEYWORD)));
    t_destroy(&env);
}

/**
 * verify semantic token utf-16 offsets, remapping on edits, and refresh.
 */
static void test_sem_tokens_edit(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "\xf0\x9f\x98\x80 fn bar\n");
    modern_ui(&env);
    resp(&env, "textDocument_semanticTokens_full", "{\"data\":[0,3,2,0,0, 0,3,3,1,0]}");
    WAIT_UNTIL(&env, lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&env))) == 2U);
    const SyntaxSpan* spans = lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&env)));
    TEST_ASSERT(spans[0].start == 5U && spans[0].end == 7U && spans[0].kind == TOKEN_KEYWORD);
    TEST_ASSERT(spans[1].start == 8U && spans[1].end == 11U && spans[1].kind == TOKEN_FUNCTION);

    resp(&env, "textDocument_semanticTokens_full", "{\"data\":[0,4,2,6,0, 0,3,3,1,0]}");
    keys(&env.fx, "ggiZ<Esc>");
    TEST_ASSERT(lsp_sem_is_stale(lsp_doc_sem_tokens(cur_doc(&env))));
    spans = lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&env)));
    TEST_ASSERT(spans[0].start == 6U && spans[0].end == 8U);
    TEST_ASSERT(spans[1].start == 9U && spans[1].end == 12U);
    WAIT_UNTIL(
        &env, log_count(&env, "textDocument/semanticTokens/full") == 2U
                  && !lsp_ui_sem_pending(env.fx.ws->lspui)
                  && !lsp_sem_is_stale(lsp_doc_sem_tokens(cur_doc(&env)))
    );
    spans = lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&env)));
    TEST_ASSERT(lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&env))) == 2U);
    TEST_ASSERT(spans[0].start == 6U && spans[0].end == 8U && spans[0].kind == TOKEN_TYPE);
    TEST_ASSERT(spans[1].start == 9U && spans[1].end == 12U && spans[1].kind == TOKEN_FUNCTION);
    t_destroy(&env);
}

/**
 * verify workspace/semanticTokens/refresh triggers a fresh token fetch.
 */
static void test_sem_tokens_refresh(void) {
    T env = { 0 };
    start(&env, "utf-16", "", "foo\n");
    modern_ui(&env);
    resp(&env, "textDocument_semanticTokens_full", "{\"data\":[0,0,3,0,0]}");
    WAIT_UNTIL(
        &env, lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&env))) == 1U
                  && !lsp_sem_is_stale(lsp_doc_sem_tokens(cur_doc(&env)))
    );
    TEST_ASSERT(lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&env)))[0].kind == TOKEN_KEYWORD);

    resp(&env, "textDocument_semanticTokens_full", "{\"data\":[0,0,3,6,0]}");
    ctl(&env, "request workspace/semanticTokens/refresh\n");
    WAIT_UNTIL(
        &env, line_has_both(env.log, "\"id\":\"s1\"", "\"result\":null")
                  && log_count(&env, "textDocument/semanticTokens/full") == 2U
                  && !lsp_ui_sem_pending(env.fx.ws->lspui)
                  && !lsp_sem_is_stale(lsp_doc_sem_tokens(cur_doc(&env)))
    );
    TEST_ASSERT(lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&env)))[0].kind == TOKEN_TYPE);
    t_destroy(&env);
}

static const TestCase CASES[] = {
    { "hover", test_hover },
    { "hover_markdown", test_hover_markdown },
    { "hover_wrap", test_hover_wrap },
    { "hover_code_fence_length", test_hover_fence_len },
    { "hover_truncation_marker", test_hover_truncation_marker },
    { "definition_and_jumps", test_definition_and_jumps },
    { "references_and_cross_file", test_refs_cross_file },
    { "completion_multi_cursor", test_completion_multi_cursor },
    { "completion_filter_snippet_incomplete", test_comp_snippet_incomplete },
    { "completion_stale_discarded", test_comp_stale_discarded },
    { "trigger_and_signature", test_trigger_and_signature },
    { "snippet_trigger_auto_off", test_trigger_auto_off },
    { "snippet_trigger_lsp_only", test_trigger_lsp_only },
    { "snippet_trigger_merged", test_trigger_merged },
    { "snippet_server_joins", test_trigger_server_joins },
    { "format", test_format },
    { "rename", test_rename },
    { "rename_closed", test_rename_closed },
    { "code_action_and_apply_edit", test_code_action_edit },
    { "errors_and_cancel", test_errors_and_cancel },
    { "inlay_hints_from_server", test_inlay_hints_server },
    { "inlay_hint_kind_mapping", test_hint_kind_mapping },
    { "inlay_hint_definition_exact_anchor", test_hint_def_exact },
    { "inlay_hint_definition_edit_group_fallback", test_hint_edit_group },
    { "inlay_hint_definition_fallbacks", test_hint_def_fallbacks },
    { "inlay_hint_definition_skips_unusable", test_hint_skips_bad },
    { "inlay_hint_definition_all_unusable", test_hint_all_bad },
    { "inlay_hint_tooltip_exact_anchor", test_hint_tip_exact },
    { "inlay_hint_tooltip_syntax_color", test_hint_tip_color },
    { "inlay_hint_tooltip_string", test_hint_tip_string },
    { "inlay_hint_tooltip_nonmatch_fallback", test_hint_tip_fallback },
    { "inlay_hint_tooltip_stale_edit", test_hint_tip_stale },
    { "inlay_hint_tooltip_older_hover", test_hint_tip_wins },
    { "inlay_hints_scroll_rerequest", test_hints_scroll_refresh },
    { "breadcrumb_symbols", test_breadcrumb_symbols },
    { "breadcrumb_chain_flat", test_breadcrumb_flat_chain },
    { "breadcrumb_chain_truncates", test_breadcrumb_trunc_left },
    { "semantic_tokens_highlighting", test_sem_tokens_highlight },
    { "semantic_tokens_utf16_and_edit_refresh", test_sem_tokens_edit },
    { "semantic_tokens_refresh_request", test_sem_tokens_refresh },
};

/**
 * resolve the fake lsp binary path and run all lsp feature tests.
 *
 * @param argc argument count
 * @param argv argument vector carrying the fake lsp binary path at index 1
 * @return zero on success or two when the fake lsp path argument is missing
 */
int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: test_lsp_features <fake_lsp>\n");
        return 2;
    }
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* real = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &real) == STATUS_OK);
    TEST_ASSERT(fs_resolve_path(scratch, slice_from_cstr(argv[1]), real) == STATUS_OK);
    u64 real_len = byte_buffer_length(real);
    TEST_ASSERT(real_len < sizeof(g_fake_path));
    memcpy(g_fake_path, byte_buffer_data(real), real_len);
    g_fake_path[real_len] = 0;
    byte_buffer_destroy(real);
    arena_destroy(scratch);
    test_run_all(CASES, static_cast(u32, sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
