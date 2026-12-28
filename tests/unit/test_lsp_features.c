/*
 * author: Walter Linhares
 * created: 2026-11-29
 * modified: 2026-12-28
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
#include "ex.h"
#include "keymap.h"
#include "lsp_cmd.h"
#include "picker.h"
#include "popup.h"
#include "lsp_test_internal.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "lsp/feature.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp/markup.h"
#include "lsp/overlay.h"
#include "lsp/ui.h"
#include "selection/selection.h"
#include "ui/ui_options.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr uint64_t GUARD_NS = 15ULL * 1000000000ULL;
constexpr int32_t PUMP_MS = 10;

static char g_fake_path[1024];

typedef struct {
    Fx fx;
    char dir[256];
    char file[300];
    char log[300];
    char doc[300];
    char ctl[300];
} T;

static void pump(T* t) {
    PollEntry fds[LSP_POLL_CAP];
    uint32_t count = lsp_poll_fds(t->fx.ws->lsp, fds, LSP_POLL_CAP);
    int32_t timeout = lsp_poll_timeout_ms(t->fx.ws->lsp);
    bool expired = false;
    TEST_ASSERT(
        poll_wait(fds, count, timeout < 0 || timeout > PUMP_MS ? PUMP_MS : timeout, &expired)
        == STATUS_OK
    );
    bool changed = false;
    TEST_ASSERT(lsp_handle_poll(t->fx.ws->lsp, &changed) == STATUS_OK);
}

static void dump_state(T* t) {
    fprintf(
        stderr, "message: %.*s\n", (int)t->fx.ws->msg_log->message_len,
        (const char*)t->fx.ws->msg_log->message
    );
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        LspServerInfo info = { 0 };
        if (lsp_server_info(t->fx.ws->lsp, i, &info)) {
            fprintf(
                stderr, "server %u state %u pending %llu io_dead %d log: %.*s\n", i,
                (unsigned)info.state, (unsigned long long)info.pending_count, (int)info.io_dead,
                (int)info.log.len, (const char*)info.log.ptr
            );
        }
    }
    const LspDoc* doc = fx_slot(&t->fx)->lsp;
    LspDocState state = lsp_doc_state(doc);
    fprintf(stderr, "doc state %u version %u\n", (unsigned)state, lsp_doc_version(doc));
}

#define WAIT_UNTIL(t, cond) \
    do { \
        uint64_t wait_start_ = fs_monotonic_ns(); \
        while (!(cond)) { \
            if (fs_monotonic_ns() - wait_start_ >= GUARD_NS) { \
                dump_state(t); \
                test_fail_at(__FILE__, (uint32_t)__LINE__, "timed out: " #cond); \
            } \
            pump(t); \
        } \
    } while (0)

static void read_file(const char* path, ByteBuffer* out) {
    byte_buffer_clear(out);
    FILE* f = fopen(path, "rb");
    if (f == nullptr) {
        return;
    }
    uint8_t chunk[4096];
    size_t n = 0;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        TEST_ASSERT(byte_buffer_append(out, slice_from_parts(chunk, n)) == STATUS_OK);
    }
    fclose(f);
}

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != nullptr);
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}

static uint64_t count_sub(const char* path, const char* needle) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &data) == STATUS_OK);
    read_file(path, data);
    const u8* buf = byte_buffer_data(data);
    uint64_t len = byte_buffer_length(data);
    uint64_t found = 0;
    uint64_t n = strlen(needle);
    for (uint64_t i = 0; i + n <= len; i += 1U) {
        if (memcmp(buf + i, needle, n) == 0) {
            found += 1U;
        }
    }
    byte_buffer_destroy(data);
    return found;
}

static bool line_has_both(const char* path, const char* a, const char* b) {
    ByteBuffer* data = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &data) == STATUS_OK);
    read_file(path, data);
    const u8* buf = byte_buffer_data(data);
    uint64_t len = byte_buffer_length(data);
    bool hit = false;
    uint64_t start = 0;
    for (uint64_t i = 0; i <= len && !hit; i += 1U) {
        if (i == len || buf[i] == '\n') {
            char* line = malloc(i - start + 1U);
            TEST_ASSERT(line != nullptr);
            memcpy(line, buf + start, i - start);
            line[i - start] = 0;
            hit = strstr(line, a) != nullptr && strstr(line, b) != nullptr;
            free(line);
            start = i + 1U;
        }
    }
    byte_buffer_destroy(data);
    return hit;
}

static bool doc_matches(T* t) {
    ByteBuffer* doc = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &doc) == STATUS_OK);
    read_file(t->doc, doc);
    const Buffer* buf = fx_buf_c(&t->fx);
    uint64_t total = buffer_total_bytes(buf);
    bool same = byte_buffer_length(doc) == total;
    if (same && total > 0) {
        ByteBuffer* text = nullptr;
        TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &text) == STATUS_OK);
        TEST_ASSERT(byte_buffer_resize(text, total) == STATUS_OK);
        TEST_ASSERT(buffer_read(buf, 0, total, byte_buffer_mutable_data(text)) == STATUS_OK);
        same = memcmp(byte_buffer_data(text), byte_buffer_data(doc), total) == 0;
        byte_buffer_destroy(text);
    }
    byte_buffer_destroy(doc);
    return same;
}

static ExecStatus ex(T* t, const char* line) {
    arena_reset(t->fx.frame);
    return ex_exec_line(t->fx.ws, t->fx.frame, slice_from_cstr(line));
}

static void ex_open(T* t, const char* path) {
    char line[2048];
    test_fmt(line, sizeof(line), "e %s", path);
    TEST_ASSERT(ex(t, line) == STATUS_OK);
}

static void ctl(T* t, const char* script) {
    char tmp[320];
    test_fmt(tmp, sizeof(tmp), "%s.tmp", t->ctl);
    write_file(tmp, script);
    TEST_ASSERT(rename(tmp, t->ctl) == 0);
}

static void t_init_with(T* t, const char* flags, bool configure) {
    *t = (T){ 0 };
    char tmpl[] = "/tmp/novus_lsp_XXXXXX";
    TEST_ASSERT(mkdtemp(tmpl) != nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* real = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &real) == STATUS_OK);
    TEST_ASSERT(fs_resolve_path(scratch, slice_from_cstr(tmpl), real) == STATUS_OK);
    u64 real_len = byte_buffer_length(real);
    TEST_ASSERT(real_len < sizeof(t->dir));
    memcpy(t->dir, byte_buffer_data(real), real_len);
    t->dir[real_len] = 0;
    byte_buffer_destroy(real);
    arena_destroy(scratch);
    test_fmt(t->log, sizeof(t->log), "%s/log", t->dir);
    test_fmt(t->doc, sizeof(t->doc), "%s/doc", t->dir);
    test_fmt(t->ctl, sizeof(t->ctl), "%s/ctl", t->dir);
    char mk[400];
    test_fmt(mk, sizeof(mk), "mkdir -p '%s/resp'", t->dir);
    TEST_ASSERT(system(mk) == 0);
    fx_init_sized(&t->fx, "", 8, 120);
    TEST_ASSERT(ex(t, "language fake ext fk") == STATUS_OK);
    if (configure) {
        char line[2048];
        test_fmt(
            line, sizeof(line), "lsp fake %s --log=%s --doc=%s --ctl=%s --resp=%s/resp %s",
            g_fake_path, t->log, t->doc, t->ctl, t->dir, flags
        );
        TEST_ASSERT(ex(t, line) == STATUS_OK);
    }
}

static void t_init(T* t, const char* flags) {
    t_init_with(t, flags, true);
}

static void t_open(T* t, const char* name, const char* content) {
    test_fmt(t->file, sizeof(t->file), "%s/%s", t->dir, name);
    write_file(t->file, content);
    ex_open(t, t->file);
    fx_view(&t->fx)->cfg.show_line_numbers = false;
    fx_view(&t->fx)->cfg.wordwrap = false;
}

static void t_destroy(T* t) {
    lsp_shutdown_all(t->fx.ws->lsp, 500);
    fx_destroy(&t->fx);
    char cmd[400];
    test_fmt(cmd, sizeof(cmd), "rm -rf '%s'", t->dir);
    TEST_ASSERT(system(cmd) == 0);
}

static LspDoc* cur_doc(T* t) {
    return fx_slot(&t->fx)->lsp;
}

static void wait_open(T* t) {
    WAIT_UNTIL(t, lsp_doc_state(cur_doc(t)) == LSP_DOC_OPEN && doc_matches(t));
}

static bool message_has(T* t, const char* needle) {
    ByteSlice msg = slice_from_parts(t->fx.ws->msg_log->message, t->fx.ws->msg_log->message_len);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= msg.len; i += 1U) {
        if (slice_eq(slice_sub(msg, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

static void publish(T* t, const char* script) {
    ctl(t, script);
}

static void resp(T* t, const char* method, const char* body) {
    char path[400];
    test_fmt(path, sizeof(path), "%s/resp/%s", t->dir, method);
    write_file(path, body);
}

static uint64_t head_of(T* t) {
    return sel_set_primary(fx_view(&t->fx)->sel).head;
}

static void at(T* t, uint64_t pos) {
    FX_SET(&t->fx, 0, sel_point(pos));
}

static uint64_t log_count(T* t, const char* needle) {
    return count_sub(t->log, needle);
}

static const char* const ENCS[] = { "utf-8", "utf-16" };

static void start(T* t, const char* enc, const char* extra, const char* text) {
    char flags[512];
    test_fmt(flags, sizeof(flags), "--enc=%s --caps=all --trigger=. --sigtrigger=@ %s", enc, extra);
    t_init(t, flags);
    t_open(t, "a.fk", text);
    wait_open(t);
}

static uint32_t ecol(const char* enc, uint32_t utf16_col) {
    return strcmp(enc, "utf-8") == 0 ? utf16_col + 1U : utf16_col;
}

static void loc_json(char* out, size_t cap, const char* uri, uint32_t line, uint32_t col) {
    test_fmt(
        out, cap,
        "{\"uri\":\"%s\",\"range\":{\"start\":{\"line\":%u,\"character\":%u},\"end\":{"
        "\"line\":%u,\"character\":%u}}}",
        uri, line, col, line, col + 1U
    );
}

static const char TEXT[] = "h\xc3\xa9llo world\nfoo(bar)\nlast line\n";

static void hover_case(const char* enc) {
    T t = { 0 };
    start(&t, enc, "", TEXT);
    resp(
        &t, "textDocument_hover",
        "{\"contents\":{\"kind\":\"markdown\",\"value\":\"```c\\nint x\\n```\\ndoc\"}}"
    );
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, lsp_ui_hover_open(t.fx.ws->lspui));
    TEST_ASSERT(count_sub(t.log, "textDocument/hover") == 1U);
    TEST_ASSERT(slice_eq(lsp_ui_hover(t.fx.ws->lspui).text, slice_from_cstr("int x\ndoc")));
    keys(&t.fx, "<Down>");
    TEST_ASSERT(lsp_ui_hover_open(t.fx.ws->lspui));
    keys(&t.fx, "<Esc>");
    TEST_ASSERT(!lsp_ui_hover_open(t.fx.ws->lspui));
    resp(&t, "textDocument_hover", "null");
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, message_has(&t, "no hover"));
    t_destroy(&t);
}

/* the text of the open hover as a slice. */
static ByteSlice hover_text(const T* t) {
    return lsp_ui_hover(t->fx.ws->lspui).text;
}

/* answers the next hover request with json, triggers it and waits until the hover is open. */
static void hover_show(T* t, const char* json) {
    resp(t, "textDocument_hover", json);
    keys(&t->fx, " k");
    WAIT_UNTIL(t, lsp_ui_hover_open(t->fx.ws->lspui));
    LspHoverView hv = lsp_ui_hover(t->fx.ws->lspui);
    TEST_ASSERT(hv.styles.len == hv.text.len);
}

/* regression test for hover markdown. */
static void test_hover_markdown(void) {
    T t = { 0 };
    start(&t, "utf-16", "", TEXT);
    hover_show(
        &t, "{\"contents\":{\"kind\":\"markdown\",\"value\":\"# Title\\n\\nSome **bold** and "
            "`code` "
            "words.\\n\\n- one\\n- two\"}}"
    );
    const uint8_t* styles = lsp_ui_hover(t.fx.ws->lspui).styles.ptr;
    TEST_ASSERT(slice_eq(
        hover_text(&t),
        slice_from_cstr("Title\n\nSome bold and code words.\n\n\xe2\x80\xa2 one\n\xe2\x80\xa2 two")
    ));
    TEST_ASSERT(styles[0] == MARKUP_HEADING && styles[4] == MARKUP_HEADING);
    TEST_ASSERT(styles[7] == 0 && styles[12] == MARKUP_BOLD && styles[15] == MARKUP_BOLD);
    TEST_ASSERT(styles[16] == 0 && styles[21] == MARKUP_CODE && styles[24] == MARKUP_CODE);
    keys(&t.fx, "<Esc>");
    TEST_ASSERT(!lsp_ui_hover_open(t.fx.ws->lspui) && lsp_ui_hover(t.fx.ws->lspui).styles.len == 0);

    hover_show(
        &t, "{\"contents\":[{\"language\":\"c\",\"value\":\"int f(void)\"},\"plain **x**\"]}"
    );
    styles = lsp_ui_hover(t.fx.ws->lspui).styles.ptr;
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("int f(void)\n\nplain x")));
    TEST_ASSERT(styles[0] == MARKUP_CODE && styles[10] == MARKUP_CODE);
    TEST_ASSERT(styles[19] == MARKUP_BOLD);
    keys(&t.fx, "<Esc>");

    hover_show(&t, "{\"contents\":{\"kind\":\"plaintext\",\"value\":\"*lit* `raw`\"}}");
    styles = lsp_ui_hover(t.fx.ws->lspui).styles.ptr;
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("*lit* `raw`")));
    TEST_ASSERT(styles[0] == 0);
    keys(&t.fx, "<Esc>");

    t_destroy(&t);
}

/* regression test for hover wrap. */
static void test_hover_wrap(void) {
    T t = { 0 };
    start(&t, "utf-16", "", TEXT);
    hover_show(
        &t,
        "{\"contents\":{\"kind\":\"markdown\",\"value\":\"alpha beta gamma delta epsilon zeta eta "
        "theta iota kappa lambda mu nu xi omicron pi rho sigma tau upsilon phi chi psi omega\"}}"
    );
    ByteSlice text = hover_text(&t);
    uint64_t line_len = 0;
    uint64_t lines = 1;
    for (uint64_t i = 0; i < text.len; i += 1U) {
        line_len = text.ptr[i] == '\n' ? 0U : line_len + 1U;
        lines += text.ptr[i] == '\n' ? 1U : 0U;
        TEST_ASSERT(line_len <= LSP_HOVER_WRAP_COLS);
    }
    TEST_ASSERT(lines == 2U);
    t_destroy(&t);
}

/* a legacy code value holding long tilde runs stays one code block and never closes early. */
static void test_hover_code_fence_length(void) {
    T t = { 0 };
    start(&t, "utf-16", "", TEXT);
    hover_show(&t, "{\"contents\":[{\"language\":\"c\",\"value\":\"a\\n~~~~~~~~~~~~\\n**b**\"}]}");
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("a\n~~~~~~~~~~~~\n**b**")));
    ByteSlice style_slice = lsp_ui_hover(t.fx.ws->lspui).styles;
    for (uint64_t i = 0; i < style_slice.len; i += 1U) {
        TEST_ASSERT(style_slice.ptr[i] == MARKUP_CODE || hover_text(&t).ptr[i] == '\n');
    }
    keys(&t.fx, "<Esc>");
    hover_show(&t, "{\"contents\":[{\"language\":\"c\",\"value\":\"x\"}]}");
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("x")));
    keys(&t.fx, "<Esc>");
    resp(&t, "textDocument_hover", "{\"contents\":[{\"language\":\"c\",\"value\":\"\"}]}");
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, message_has(&t, "no hover"));
    t_destroy(&t);
}

/* a hover longer than the limit is cut within the limit and ends with a visible marker line. */
static void test_hover_truncation_marker(void) {
    T t = { 0 };
    start(&t, "utf-16", "", TEXT);
    char json[40000];
    uint64_t at = 0;
    const char HEAD[] = "{\"contents\":\"";
    memcpy(json, HEAD, sizeof(HEAD) - 1U);
    at = sizeof(HEAD) - 1U;
    for (uint32_t i = 0; i < 3000U; i += 1U) {
        memcpy(json + at, "abcdefg ", 8);
        at += 8U;
    }
    memcpy(json + at, "\"}", 3);
    resp(&t, "textDocument_hover", json);
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, lsp_ui_hover_open(t.fx.ws->lspui));
    ByteSlice text = hover_text(&t);
    TEST_ASSERT(text.len <= LSP_HOVER_MAX_BYTES);
    ByteSlice marker = slice_from_cstr("[truncated]");
    TEST_ASSERT(text.len > marker.len + 1U);
    TEST_ASSERT(slice_eq(slice_drop(text, text.len - marker.len), marker));
    TEST_ASSERT(text.ptr[text.len - marker.len - 1U] == '\n');
    TEST_ASSERT(lsp_ui_hover(t.fx.ws->lspui).styles.ptr[text.len - 1U] == MARKUP_ITALIC);
    keys(&t.fx, "<Esc>");
    hover_show(&t, "{\"contents\":\"short\"}");
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("short")));
    t_destroy(&t);
}

static void test_hover(void) {
    for (uint32_t i = 0; i < 2U; i += 1U) {
        hover_case(ENCS[i]);
    }
}

static void def_case(const char* enc) {
    T t = { 0 };
    start(&t, enc, "", TEXT);
    char uri[400];
    char body[1200];
    test_fmt(uri, sizeof(uri), "file://%s", t.file);
    loc_json(body, sizeof(body), uri, 0, ecol(enc, 6));
    resp(&t, "textDocument_definition", body);
    at(&t, 14);
    keys(&t.fx, "gd");
    WAIT_UNTIL(&t, head_of(&t) == 7U);
    keys(&t.fx, "<C-o>");
    TEST_ASSERT(head_of(&t) == 14U);
    keys(&t.fx, "<Tab>");
    TEST_ASSERT(head_of(&t) == 7U);
    keys(&t.fx, "<C-o>");
    at(&t, 0);
    keys(&t.fx, "izz<Esc>");
    keys(&t.fx, "<Tab>");
    TEST_ASSERT(head_of(&t) == 9U);
    resp(&t, "textDocument_definition", "null");
    keys(&t.fx, "gd");
    WAIT_UNTIL(&t, message_has(&t, "no definition"));
    resp(&t, "textDocument_definition", "{\"x\":1}");
    keys(&t.fx, "gD");
    t_destroy(&t);
}

static void test_definition_and_jumps(void) {
    for (uint32_t i = 0; i < 2U; i += 1U) {
        def_case(ENCS[i]);
    }
}

static void multi_case(const char* enc) {
    T t = { 0 };
    start(&t, enc, "", TEXT);
    char uri[400];
    char other[400];
    char a[600];
    char b[600];
    char c[600];
    char body[2400];
    test_fmt(uri, sizeof(uri), "file://%s", t.file);
    test_fmt(other, sizeof(other), "file://%s/b.fk", t.dir);
    char bpath[400];
    test_fmt(bpath, sizeof(bpath), "%s/b.fk", t.dir);
    write_file(bpath, "x\nsecond \xc3\xa9 target\n");
    loc_json(a, sizeof(a), uri, 1, 4);
    loc_json(b, sizeof(b), other, 1, ecol(enc, 9));
    test_fmt(body, sizeof(body), "[%s,%s]", a, b);
    resp(&t, "textDocument_references", body);
    keys(&t.fx, "gr");
    WAIT_UNTIL(&t, t.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(t.fx.ws->picker.kind == PICKER_LOCATIONS);
    TEST_ASSERT(picker_match_count(&t.fx.ws->picker) == 2U);
    TEST_ASSERT(log_count(&t, "\"includeDeclaration\"") == 1U);
    keys(&t.fx, "<Down><CR>");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(fx_buf_c(&t.fx) != nullptr && buffer_total_bytes(fx_buf_c(&t.fx)) == 19U);
    TEST_ASSERT(head_of(&t) == 12U);
    keys(&t.fx, "<C-o>");
    TEST_ASSERT(buffer_total_bytes(fx_buf_c(&t.fx)) == strlen(TEXT));
    test_fmt(
        body, sizeof(body),
        "[{\"targetUri\":\"%s\",\"targetRange\":{\"start\":{\"line\":0,"
        "\"character\":0},\"end\":{\"line\":2,\"character\":0}},\"targetSelectionRange\":{"
        "\"start\":{\"line\":2,\"character\":5},\"end\":{\"line\":2,\"character\":6}}}]",
        uri
    );
    test_fmt(c, sizeof(c), "%s", body);
    resp(&t, "textDocument_typeDefinition", c);
    keys(&t.fx, "gy");
    WAIT_UNTIL(&t, head_of(&t) == 13U + 9U + 5U);
    t_destroy(&t);
}

static void test_references_and_cross_file(void) {
    for (uint32_t i = 0; i < 2U; i += 1U) {
        multi_case(ENCS[i]);
    }
}

static void comp_case(const char* enc) {
    T t = { 0 };
    start(&t, enc, "", "ab\nzz\nab");
    char body[1200];
    test_fmt(
        body, sizeof(body),
        "{\"isIncomplete\":false,\"items\":[{\"label\":\"abc\",\"kind\":3,\"detail\":\"d\","
        "\"textEdit\":{\"newText\":\"abc\",\"range\":{\"start\":{\"line\":2,\"character\":0},"
        "\"end\":{\"line\":2,\"character\":2}}},\"additionalTextEdits\":[{\"range\":{\"start\":"
        "{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":0}},\"newText\":"
        "\"// \"}]},{\"label\":\"zeta\"},{\"label\":\"abacus\",\"insertText\":\"abacus\"}]}"
    );
    resp(&t, "textDocument_completion", body);
    FX_SET(&t.fx, 1, sel_point(2), sel_point(8));
    keys(&t.fx, "i");
    keys(&t.fx, "<C-x>");
    WAIT_UNTIL(&t, t.fx.ws->comp.open);
    TEST_ASSERT(comp_match_count(&t.fx.ws->comp) == 2U);
    keys(&t.fx, "<C-n><C-p><CR>");
    TEST_ASSERT(!t.fx.ws->comp.open);
    keys(&t.fx, "<Esc>");
    FX_TEXT(&t.fx, "abc\n// zz\nabc");
    keys(&t.fx, "u");
    FX_TEXT(&t.fx, "ab\nzz\nab");
    t_destroy(&t);
}

static void test_completion_multi_cursor(void) {
    for (uint32_t i = 0; i < 2U; i += 1U) {
        comp_case(ENCS[i]);
    }
}

static void test_completion_filter_snippet_incomplete(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "\n");
    resp(
        &t, "textDocument_completion",
        "{\"isIncomplete\":true,\"items\":[{\"label\":\"alpha\"},{\"label\":\"beta\"},"
        "{\"label\":\"call\",\"insertText\":\"call(${1:arg}, $2)$0\",\"insertTextFormat\":2},"
        "{\"label\":\"all\"}]}"
    );
    at(&t, 0);
    keys(&t.fx, "i");
    keys(&t.fx, "<C-x>");
    WAIT_UNTIL(&t, t.fx.ws->comp.open);
    TEST_ASSERT(comp_match_count(&t.fx.ws->comp) == 4U);
    keys(&t.fx, "c");
    TEST_ASSERT(t.fx.ws->comp.open);
    WAIT_UNTIL(&t, log_count(&t, "textDocument/completion") == 2U);
    WAIT_UNTIL(&t, comp_match_count(&t.fx.ws->comp) >= 1U && t.fx.ws->comp.open);
    keys(&t.fx, "<Tab>");
    FX_TEXT(&t.fx, "call(arg, )\n");
    keys(&t.fx, "<Esc>");
    t_destroy(&t);
}

static void test_completion_stale_discarded(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "x\n");
    resp(&t, "textDocument_completion", "#delay 300\n[{\"label\":\"late\"}]");
    at(&t, 1);
    keys(&t.fx, "i");
    keys(&t.fx, "<C-x>");
    keys(&t.fx, "q");
    WAIT_UNTIL(&t, log_count(&t, "$/cancelRequest") == 1U);
    for (uint32_t i = 0; i < 50U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(!t.fx.ws->comp.open);
    keys(&t.fx, "<Esc>");
    t_destroy(&t);
}

static void test_trigger_and_signature(void) {
    T t = { 0 };
    start(&t, "utf-8", "", "x\n");
    resp(&t, "textDocument_completion", "[{\"label\":\"member\"}]");
    resp(
        &t, "textDocument_signatureHelp",
        "{\"signatures\":[{\"label\":\"f(a, bb)\",\"parameters\":[{\"label\":[2,3]},"
        "{\"label\":\"bb\"}]}],\"activeSignature\":0,\"activeParameter\":0}"
    );
    at(&t, 1);
    keys(&t.fx, "i");
    keys(&t.fx, ".");
    WAIT_UNTIL(&t, t.fx.ws->comp.open);
    TEST_ASSERT(log_count(&t, "\"triggerKind\":2") == 1U);
    keys(&t.fx, "<Esc>");
    TEST_ASSERT(!t.fx.ws->comp.open && t.fx.ws->modal.mode == MODE_INSERT);
    keys(&t.fx, "@");
    WAIT_UNTIL(&t, lsp_ui_signature_open(t.fx.ws->lspui));
    LspSignatureView sv = lsp_ui_signature(t.fx.ws->lspui);
    TEST_ASSERT(sv.hl_start == 2U && sv.hl_end == 3U);
    keys(&t.fx, ")");
    TEST_ASSERT(!lsp_ui_signature_open(t.fx.ws->lspui));
    fx_key(&t.fx, KEY_CODEPOINT, KEY_MOD_CTRL, 'k');
    WAIT_UNTIL(&t, lsp_ui_signature_open(t.fx.ws->lspui));
    sv = lsp_ui_signature(t.fx.ws->lspui);
    TEST_ASSERT(sv.hl_start == 2U && sv.hl_end == 3U);
    keys(&t.fx, "<Esc>");
    TEST_ASSERT(!lsp_ui_signature_open(t.fx.ws->lspui) && t.fx.ws->modal.mode == MODE_NORMAL);
    keys(&t.fx, " K");
    WAIT_UNTIL(&t, lsp_ui_signature_open(t.fx.ws->lspui));
    fx_render(&t.fx);
    keys(&t.fx, "<Esc>");
    TEST_ASSERT(!lsp_ui_signature_open(t.fx.ws->lspui));
    t_destroy(&t);
}

static void format_case(const char* enc) {
    T t = { 0 };
    start(&t, enc, "", "a  b\n  c\n");
    resp(
        &t, "textDocument_formatting",
        "[{\"range\":{\"start\":{\"line\":0,\"character\":1},\"end\":{\"line\":0,"
        "\"character\":3}},\"newText\":\" \"},{\"range\":{\"start\":{\"line\":1,\"character\":0},"
        "\"end\":{\"line\":1,\"character\":2}},\"newText\":\"\"}]"
    );
    TEST_ASSERT(ex(&t, "format") == STATUS_OK);
    WAIT_UNTIL(&t, buffer_total_bytes(fx_buf_c(&t.fx)) == 6U);
    FX_TEXT(&t.fx, "a b\nc\n");
    keys(&t.fx, "u");
    FX_TEXT(&t.fx, "a  b\n  c\n");
    resp(
        &t, "textDocument_formatting",
        "[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,"
        "\"character\":3}},\"newText\":\"x\"},{\"range\":{\"start\":{\"line\":0,\"character\":2},"
        "\"end\":{\"line\":0,\"character\":4}},\"newText\":\"y\"}]"
    );
    TEST_ASSERT(ex(&t, "fmt") == STATUS_OK);
    WAIT_UNTIL(&t, message_has(&t, "rejected"));
    FX_TEXT(&t.fx, "a  b\n  c\n");
    resp(
        &t, "textDocument_formatting",
        "#delay 200\n[{\"range\":{\"start\":{\"line\":0,"
        "\"character\":0},\"end\":{\"line\":0,\"character\":1}},\"newText\":\"Q\"}]"
    );
    TEST_ASSERT(ex(&t, "format") == STATUS_OK);
    keys(&t.fx, "iz<Esc>");
    WAIT_UNTIL(&t, message_has(&t, "discarded"));
    t_destroy(&t);
}

static void test_format(void) {
    for (uint32_t i = 0; i < 2U; i += 1U) {
        format_case(ENCS[i]);
    }
}

static void rename_case(const char* enc) {
    T t = { 0 };
    start(&t, enc, "", "foo bar\nfoo\n");
    char bpath[400];
    test_fmt(bpath, sizeof(bpath), "%s/b.fk", t.dir);
    write_file(bpath, "foo\n");
    char body[1500];
    test_fmt(
        body, sizeof(body),
        "{\"changes\":{\"file://%s\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},"
        "\"end\":{\"line\":0,\"character\":3}},\"newText\":\"qux\"},{\"range\":{\"start\":"
        "{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":3}},\"newText\":"
        "\"qux\"}],\"file://%s\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":"
        "{\"line\":0,\"character\":3}},\"newText\":\"qux\"}]}}",
        t.file, bpath
    );
    resp(&t, "textDocument_rename", body);
    at(&t, 1);
    keys(&t.fx, " r");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_COMMAND && t.fx.ws->prompt.kind == PROMPT_RENAME);
    TEST_ASSERT(slice_eq(byte_buffer_slice(t.fx.ws->prompt.text), slice_from_cstr("foo")));
    keys(&t.fx, "<BS><BS><BS>qux<CR>");
    WAIT_UNTIL(&t, buffer_total_bytes(fx_buf_c(&t.fx)) == 12U && message_has(&t, "unsaved"));
    FX_TEXT(&t.fx, "qux bar\nqux\n");
    TEST_ASSERT(message_has(&t, "2 files changed"));
    arena_reset(t.fx.frame);
    BufferId other = ws_find_path(t.fx.ws, slice_from_cstr(bpath));
    TEST_ASSERT(!buffer_id_is_null(other) && ws_buffer_dirty(t.fx.ws, other));
    keys(&t.fx, "u");
    FX_TEXT(&t.fx, "foo bar\nfoo\n");
    test_fmt(
        body, sizeof(body),
        "{\"documentChanges\":[{\"textDocument\":{\"uri\":\"file://%s\",\"version\":999},"
        "\"edits\":[{\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,"
        "\"character\":3}},\"newText\":\"zzz\"}]}]}",
        t.file
    );
    resp(&t, "textDocument_rename", body);
    keys(&t.fx, " r<CR>");
    WAIT_UNTIL(&t, message_has(&t, "aborted"));
    FX_TEXT(&t.fx, "foo bar\nfoo\n");
    t_destroy(&t);
}

static void test_rename(void) {
    for (uint32_t i = 0; i < 2U; i += 1U) {
        rename_case(ENCS[i]);
    }
}

static void test_code_action_and_apply_edit(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "foo\nbar\n");
    char body[1500];
    test_fmt(
        body, sizeof(body),
        "[{\"title\":\"Fix it\",\"edit\":{\"changes\":{\"file://%s\":[{\"range\":{\"start\":"
        "{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":3}},\"newText\":"
        "\"FOO\"}]}},\"command\":{\"title\":\"c\",\"command\":\"do.it\",\"arguments\":[1]}},"
        "{\"title\":\"Other\",\"disabled\":{\"reason\":\"no\"}}]",
        t.file
    );
    resp(&t, "textDocument_codeAction", body);
    publish(&t, "diag 0 0 0 3 1 bad\npublish cur\n");
    WAIT_UNTIL(&t, lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 1U);
    keys(&t.fx, " a");
    WAIT_UNTIL(&t, t.fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(t.fx.ws->picker.kind == PICKER_ACTIONS);
    TEST_ASSERT(picker_match_count(&t.fx.ws->picker) == 1U);
    TEST_ASSERT(log_count(&t, "\"diagnostics\":[{") == 1U);
    keys(&t.fx, "<CR>");
    FX_TEXT(&t.fx, "FOO\nbar\n");
    WAIT_UNTIL(&t, log_count(&t, "workspace/executeCommand") == 1U);
    TEST_ASSERT(log_count(&t, "\"arguments\":[1]") == 1U);
    char script[1400];
    test_fmt(
        script, sizeof(script),
        "request workspace/applyEdit {\"edit\":{\"changes\":{\"file://%s\":[{\"range\":{"
        "\"start\":{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":3}},"
        "\"newText\":\"BAR\"}]}}}\n",
        t.file
    );
    ctl(&t, script);
    WAIT_UNTIL(&t, line_has_both(t.log, "\"id\":\"s1\"", "\"applied\":true"));
    FX_TEXT(&t.fx, "FOO\nBAR\n");
    test_fmt(
        script, sizeof(script),
        "request workspace/applyEdit {\"edit\":{\"documentChanges\":[{\"textDocument\":{"
        "\"uri\":\"file://%s\",\"version\":777},\"edits\":[]}]}}\n",
        t.file
    );
    ctl(&t, script);
    WAIT_UNTIL(&t, line_has_both(t.log, "\"id\":\"s1\"", "\"applied\":false"));
    FX_TEXT(&t.fx, "FOO\nBAR\n");
    t_destroy(&t);
}

static void test_errors_and_cancel(void) {
    T t = { 0 };
    start(&t, "utf-16", "--caps=hover", "foo\n");
    keys(&t.fx, "gd");
    TEST_ASSERT(message_has(&t, "not supported"));
    resp(&t, "textDocument_hover", "#error boom\n");
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, message_has(&t, "boom"));
    resp(&t, "textDocument_hover", "#delay 400\n{\"contents\":\"slow\"}");
    keys(&t.fx, " k");
    keys(&t.fx, "<Esc> k");
    WAIT_UNTIL(&t, log_count(&t, "$/cancelRequest") == 1U);
    t_destroy(&t);
    T plain = { 0 };
    t_init_with(&plain, "", false);
    t_open(&plain, "a.fk", "x\n");
    keys(&plain.fx, " k");
    TEST_ASSERT(message_has(&plain, "no language server"));
    t_destroy(&plain);
}

static void modern_ui(T* t) {
    t->fx.ws->options.ui = ui_options_default();
    t->fx.ws->options.ui.icons = false;
    t->fx.ws->options.ui.tabline = TABLINE_NEVER;
    t->fx.ws->options.ui.cursorline = false;
    t->fx.ws->options.ui.indent_guides = false;
    t->fx.ws->options.layout.relative_line_numbers = false;
    theme_reset_default(t->fx.ws->theme);
    ws_relayout(t->fx.ws);
    fx_view(&t->fx)->cfg.show_line_numbers = false;
}

static void test_inlay_hints_from_server(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\nfn main() {}\n");
    modern_ui(&t);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\"},"
        "{\"position\":{\"line\":1,\"character\":7},\"label\":[{\"value\":\"a\"},"
        "{\"value\":\"b\"}],\"paddingLeft\":true}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 2U);
    TEST_ASSERT(log_count(&t, "textDocument/inlayHint") == 1U);
    TEST_ASSERT(!lsp_hints_is_stale(lsp_doc_hints(cur_doc(&t))));
    fx_render(&t.fx);
    TEST_ASSERT(fx_row_starts_with(&t.fx, 0, "let x: i32 = 1;"));
    TEST_ASSERT(fx_row_starts_with(&t.fx, 1, "fn main ab() {}"));
    FX_TEXT(&t.fx, "let x = 1;\nfn main() {}\n");
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":7},\"label\":\": u8\"}]"
    );
    keys(&t.fx, "ggiZ<Esc>");
    TEST_ASSERT(lsp_hints_items(lsp_doc_hints(cur_doc(&t)))[0].byte == 6U);
    TEST_ASSERT(lsp_hints_is_stale(lsp_doc_hints(cur_doc(&t))));
    fx_render(&t.fx);
    TEST_ASSERT(fx_row_starts_with(&t.fx, 0, "Zlet x: i32 = 1;"));
    WAIT_UNTIL(&t, log_count(&t, "textDocument/inlayHint") == 2U);
    WAIT_UNTIL(
        &t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U
                && lsp_hints_items(lsp_doc_hints(cur_doc(&t)))[0].byte == 7U
    );
    fx_render(&t.fx);
    TEST_ASSERT(fx_row_starts_with(&t.fx, 0, "Zlet x : u8= 1;"));
    t.fx.ws->options.ui.inlay_hints = false;
    uint64_t before = log_count(&t, "textDocument/inlayHint");
    keys(&t.fx, "ix<Esc>");
    for (uint32_t i = 0; i < 40U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(log_count(&t, "textDocument/inlayHint") == before);
    t_destroy(&t);
}

/*
 * maps declared and unsupported inlay hint kinds to layout roles.
 *
 * missing and out-of-range kinds remain ordinary hints instead of inspecting label text.
 */
static void test_inlay_hint_kind_mapping(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "abcd\n");
    modern_ui(&t);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":0},\"label\":\"type\",\"kind\":1},"
        "{\"position\":{\"line\":0,\"character\":1},\"label\":\"param\",\"kind\":2},"
        "{\"position\":{\"line\":0,\"character\":2},\"label\":\"unknown\",\"kind\":99},"
        "{\"position\":{\"line\":0,\"character\":3},\"label\":\"missing\"},"
        "{\"position\":{\"line\":0,\"character\":4},\"label\":\"fraction\",\"kind\":1.5}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 5U);
    const LspHint* hints = lsp_hints_items(lsp_doc_hints(cur_doc(&t)));
    TEST_ASSERT(hints[0].style == LAYOUT_VIRT_STYLE_TYPE);
    TEST_ASSERT(hints[1].style == LAYOUT_VIRT_STYLE_PARAMETER);
    TEST_ASSERT(hints[2].style == LAYOUT_VIRT_STYLE_DEFAULT);
    TEST_ASSERT(hints[3].style == LAYOUT_VIRT_STYLE_DEFAULT);
    TEST_ASSERT(hints[4].style == LAYOUT_VIRT_STYLE_DEFAULT);
    t_destroy(&t);
}

/* verifies that a hint label location takes precedence over definition requests. */
static void test_inlay_hint_definition_exact_anchor(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    char uri[400];
    char hint[1200];
    test_fmt(uri, sizeof(uri), "file://%s", t.file);
    test_fmt(
        hint, sizeof(hint),
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":[{\"value\":\": i32\","
        "\"location\":{\"uri\":\"%s\",\"range\":{\"start\":{\"line\":0,"
        "\"character\":5},\"end\":{\"line\":0,\"character\":6}}}},"
        "{\"value\":\" = i32\",\"location\":{\"uri\":\"%s\",\"range\":{\"start\":{"
        "\"line\":0,\"character\":9},\"end\":{\"line\":0,\"character\":10}}}}]}]",
        uri, uri
    );
    resp(&t, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    at(&t, 5);
    keys(&t.fx, "gd");
    TEST_ASSERT(head_of(&t) == 5U);
    TEST_ASSERT(log_count(&t, "textDocument/definition") == 0U);
    keys(&t.fx, "<C-o>");
    TEST_ASSERT(head_of(&t) == 5U);
    t_destroy(&t);
}

/*
 * confirms an edit-group no-op falls through to ordinary definition navigation.
 *
 * the exact-anchor location must not count as a completed jump while an insert group is open.
 */
static void test_inlay_hint_definition_falls_back_during_edit_group(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    char uri[400];
    char hint[1000];
    test_fmt(uri, sizeof(uri), "file://%s", t.file);
    test_fmt(
        hint, sizeof(hint),
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":[{\"value\":\": i32\","
        "\"location\":{\"uri\":\"%s\",\"range\":{\"start\":{\"line\":0,"
        "\"character\":7},\"end\":{\"line\":0,\"character\":8}}}}]}]",
        uri
    );
    resp(&t, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    at(&t, 5);
    keys(&t.fx, "i");
    TEST_ASSERT(ws_focused_buffer(t.fx.ws)->group_open);
    ws_set_message(t.fx.ws, "keep this message");
    TEST_ASSERT(lfeat_navigate(t.fx.ws->lsp, LFEAT_NAV_DEFINITION) == STATUS_OK);
    TEST_ASSERT(head_of(&t) == 5U);
    TEST_ASSERT(fx_message_is(&t.fx, "keep this message"));
    WAIT_UNTIL(&t, log_count(&t, "textDocument/definition") == 1U);
    TEST_ASSERT(ws_focused_buffer(t.fx.ws)->group_open);
    TEST_ASSERT(lcmd_jump_buffer(t.fx.ws, ws_focused_view(t.fx.ws)->buffer, 7U) == STATUS_OK);
    TEST_ASSERT(fx_message_is(&t.fx, "cannot jump while an edit is open"));
    keys(&t.fx, "<Esc>");
    t_destroy(&t);
}

/*
 * confirms ordinary definition navigation runs when an inlay location cannot be used.
 *
 * optional editing invalidates the response metadata before navigation. the fake server supplies
 * a normal definition and the test verifies its jump and request.
 */
static void hint_fallback_case(const char* prefix, const char* suffix, bool edit) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    char hint[1600];
    char label_part[900];
    char uri[400];
    char definition_uri[400];
    char definition[800];
    test_fmt(uri, sizeof(uri), "file://%s", t.file);
    test_fmt(definition_uri, sizeof(definition_uri), "file://%s", t.file);
    if (suffix != nullptr) {
        test_fmt(label_part, sizeof(label_part), "%s%s%s", prefix, uri, suffix);
    } else {
        test_fmt(label_part, sizeof(label_part), "%s", prefix);
    }
    test_fmt(
        hint, sizeof(hint), "[{\"position\":{\"line\":0,\"character\":5},\"label\":[%s]}]",
        label_part
    );
    resp(&t, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    if (edit) {
        keys(&t.fx, "ggix<Esc>");
        at(&t, 6);
    } else {
        at(&t, 5);
    }
    loc_json(definition, sizeof(definition), definition_uri, 0, 7);
    resp(&t, "textDocument_definition", definition);
    keys(&t.fx, "gd");
    WAIT_UNTIL(&t, head_of(&t) == 7U);
    TEST_ASSERT(log_count(&t, "textDocument/definition") == 1U);
    t_destroy(&t);
}

/* verifies fallback for absent, malformed, non-file and stale locations. */
static void test_inlay_hint_definition_fallbacks(void) {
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

/*
 * verifies definition navigation skips unusable hint locations before reaching a usable target.
 *
 * the fake server supplies a missing file and an out-of-file position before a valid location.
 * navigation must open and jump to the valid location without sending an ordinary request.
 */
static void test_inlay_hint_definition_skips_unusable_locations(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    char uri[400];
    char missing_uri[480];
    char hint[2200];
    test_fmt(uri, sizeof(uri), "file://%s", t.file);
    test_fmt(missing_uri, sizeof(missing_uri), "file://%s/missing-target", t.dir);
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
    resp(&t, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    at(&t, 5);
    keys(&t.fx, "gd");
    TEST_ASSERT(head_of(&t) == 7U);
    TEST_ASSERT(log_count(&t, "textDocument/definition") == 0U);
    keys(&t.fx, "<C-o>");
    TEST_ASSERT(head_of(&t) == 5U);
    t_destroy(&t);
}

/*
 * verifies ordinary definition navigation runs after every hint location is unusable.
 *
 * the fake server supplies a missing file and an out-of-file position, then a normal definition.
 * the normal request must run and its location must become the active cursor position.
 */
static void test_inlay_hint_definition_falls_back_after_unusable_locations(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    char uri[400];
    char missing_uri[480];
    char hint[1800];
    char definition[800];
    test_fmt(uri, sizeof(uri), "file://%s", t.file);
    test_fmt(missing_uri, sizeof(missing_uri), "file://%s/missing-target", t.dir);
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
    resp(&t, "textDocument_inlayHint", hint);
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    loc_json(definition, sizeof(definition), uri, 0, 9);
    resp(&t, "textDocument_definition", definition);
    at(&t, 5);
    keys(&t.fx, "gd");
    WAIT_UNTIL(&t, head_of(&t) == 9U);
    TEST_ASSERT(log_count(&t, "textDocument/definition") == 1U);
    t_destroy(&t);
}

/* verifies markup tooltip rendering without sending a hover request. */
static void test_inlay_hint_tooltip_exact_anchor(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":{\"kind\":\"markdown\",\"value\":\"**type** detail\"}}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    at(&t, 5);
    uint64_t requests = log_count(&t, "textDocument/hover");
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, lsp_ui_hover_open(t.fx.ws->lspui));
    TEST_ASSERT(log_count(&t, "textDocument/hover") == requests);
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("type detail")));
    TEST_ASSERT(lsp_ui_hover(t.fx.ws->lspui).styles.ptr[0] == MARKUP_BOLD);
    t_destroy(&t);
}

/* verifies fenced tooltip tokens reach the popup's theme colors. */
static void test_inlay_hint_tooltip_syntax_color(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":{\"kind\":\"markdown\",\"value\":\"```c\\nconst int answer = 42;\\n```\"}}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    at(&t, 5);
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, lsp_ui_hover_open(t.fx.ws->lspui));
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("const int answer = 42;")));
    RenderCursor cursor = { .row = 0, .col = 0, .visible = true };
    TEST_ASSERT(popup_render(t.fx.ws, t.fx.grid, cursor, nullptr) == STATUS_OK);
    const Cell* keyword = cell_grid_at(t.fx.grid, 1, 1);
    TEST_ASSERT(keyword != nullptr);
    TEST_ASSERT(color_eq(keyword->fg, theme_token_color(t.fx.ws->theme, TOKEN_KEYWORD)));
    t_destroy(&t);
}

/* verifies string tooltip rendering at its exact anchor. */
static void test_inlay_hint_tooltip_string(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":\"earlier tooltip\"},{\"position\":{\"line\":0,\"character\":5},"
        "\"label\":\": u8\",\"tooltip\":\"string tooltip\"}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 2U);
    at(&t, 5);
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, lsp_ui_hover_open(t.fx.ws->lspui));
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("string tooltip")));
    t_destroy(&t);
}

/* verifies that another byte uses the regular server hover request. */
static void test_inlay_hint_tooltip_nonmatch_falls_back(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":\"hint detail\"}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    resp(&t, "textDocument_hover", "{\"contents\":\"normal hover\"}");
    at(&t, 4);
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, lsp_ui_hover_open(t.fx.ws->lspui));
    TEST_ASSERT(log_count(&t, "textDocument/hover") == 1U);
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("normal hover")));
    t_destroy(&t);
}

/* verifies that editing the document removes previously owned tooltip text. */
static void test_inlay_hint_tooltip_stale_after_edit(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":\"stale tooltip\"}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    keys(&t.fx, "ggix<Esc>");
    TEST_ASSERT(lsp_hints_is_stale(lsp_doc_hints(cur_doc(&t))));
    resp(&t, "textDocument_hover", "{\"contents\":\"fresh hover\"}");
    at(&t, 5);
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, lsp_ui_hover_open(t.fx.ws->lspui));
    TEST_ASSERT(log_count(&t, "textDocument/hover") == 1U);
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("fresh hover")));
    t_destroy(&t);
}

/* verifies that a late hover answer cannot replace a newer tooltip popup. */
static void test_inlay_hint_tooltip_wins_over_older_hover(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "let x = 1;\n");
    modern_ui(&t);
    resp(&t, "textDocument_hover", "#delay 300\n{\"contents\":\"older hover\"}");
    at(&t, 5);
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, log_count(&t, "textDocument/hover") == 1U);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":5},\"label\":\": i32\","
        "\"tooltip\":\"new tooltip\"}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    keys(&t.fx, " k");
    WAIT_UNTIL(&t, slice_eq(hover_text(&t), slice_from_cstr("new tooltip")));
    for (uint32_t i = 0; i < 60U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(slice_eq(hover_text(&t), slice_from_cstr("new tooltip")));
    t_destroy(&t);
}

static void test_inlay_hints_rerequest_when_the_view_scrolls(void) {
    T t = { 0 };
    char text[1200] = { 0 };
    for (uint32_t i = 0; i < 80U; i += 1U) {
        char line[24];
        test_fmt(line, sizeof(line), "let v%u = 1;\n", i);
        strcat(text, line);
    }
    start(&t, "utf-16", "", text);
    modern_ui(&t);
    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":0,\"character\":6},\"label\":\": i32\"}]"
    );
    WAIT_UNTIL(&t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U);
    TEST_ASSERT(log_count(&t, "textDocument/inlayHint") == 1U);
    uint32_t lo_line = 0;
    uint32_t hi_line = 0;
    lsp_hints_range(lsp_doc_hints(cur_doc(&t)), &lo_line, &hi_line);
    TEST_ASSERT(lo_line == 0U);
    for (uint32_t i = 0; i < 40U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(log_count(&t, "textDocument/inlayHint") == 1U);
    TEST_ASSERT(!lsp_hints_is_stale(lsp_doc_hints(cur_doc(&t))));

    resp(
        &t, "textDocument_inlayHint",
        "[{\"position\":{\"line\":60,\"character\":7},\"label\":\": u8\"}]"
    );
    keys(&t.fx, "60j");
    fx_render(&t.fx);
    TEST_ASSERT(fx_view(&t.fx)->anchor.top_line_byte > 0U);
    WAIT_UNTIL(&t, log_count(&t, "textDocument/inlayHint") == 2U);
    WAIT_UNTIL(
        &t, lsp_hints_count(lsp_doc_hints(cur_doc(&t))) == 1U
                && lsp_hints_items(lsp_doc_hints(cur_doc(&t)))[0].byte > 0U
    );
    lsp_hints_range(lsp_doc_hints(cur_doc(&t)), &lo_line, &hi_line);
    TEST_ASSERT(lo_line > 0U);
    TEST_ASSERT(hi_line > lo_line);
    TEST_ASSERT(!lsp_hints_is_stale(lsp_doc_hints(cur_doc(&t))));
    uint64_t settled = log_count(&t, "textDocument/inlayHint");
    for (uint32_t i = 0; i < 40U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(log_count(&t, "textDocument/inlayHint") == settled);
    t_destroy(&t);
}

static void test_breadcrumb_symbols(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "mod m {\n    fn inner() {}\n}\nfn other() {}\n");
    modern_ui(&t);
    t.fx.ws->options.ui.clock = false;
    resp(
        &t, "textDocument_documentSymbol",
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
    WAIT_UNTIL(&t, lsp_symbols_count(lsp_doc_symbols(cur_doc(&t))) == 3U);
    t.fx.ws->msg_log->message_len = 0;
    at(&t, 12);
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "a.fk > inner") || fx_status_contains(&t.fx, "> inner"));
    at(&t, 1);
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "> m"));
    TEST_ASSERT(!fx_status_contains(&t.fx, "inner"));
    at(&t, 40);
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "> other"));
    keys(&t.fx, "ggO<Esc>");
    at(&t, 0);
    fx_render(&t.fx);
    TEST_ASSERT(lsp_symbols_is_stale(lsp_doc_symbols(cur_doc(&t))));
    WAIT_UNTIL(&t, log_count(&t, "textDocument/documentSymbol") == 2U);
    t_destroy(&t);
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

static void test_breadcrumb_chain_from_flat_symbol_information(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "mod m {\nimpl S {\nfn run() {}\n}\n}\nfn other() {}\n");
    modern_ui(&t);
    t.fx.ws->options.ui.clock = false;
    resp(
        &t, "textDocument_documentSymbol",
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
    WAIT_UNTIL(&t, lsp_symbols_count(lsp_doc_symbols(cur_doc(&t))) == 4U);
    t.fx.ws->msg_log->message_len = 0;
    at(&t, 20);
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "m > S > run"));
    at(&t, 10);
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "m > S"));
    TEST_ASSERT(!fx_status_contains(&t.fx, "run"));
    at(&t, 1);
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "> m"));
    TEST_ASSERT(!fx_status_contains(&t.fx, "m > S"));
    at(&t, 33);
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "> other"));
    TEST_ASSERT(!fx_status_contains(&t.fx, "m > S"));
    t_destroy(&t);
}

static void test_breadcrumb_chain_truncates_from_the_left(void) {
    T t = { 0 };
    start(
        &t, "utf-16", "",
        "mod outer_module_name {\nimpl InnerImplName {\nfn function_name() {}\n}\n}\n"
    );
    modern_ui(&t);
    t.fx.ws->options.ui.clock = false;
    resp(
        &t, "textDocument_documentSymbol",
        "[{\"name\":\"outer_module_name\",\"kind\":2," LOC(
            0, 0, 4, 1
        ) "},"
          "{\"name\":\"InnerImplName\",\"kind\":5," LOC(
              1, 0, 3, 1
          ) "},"
            "{\"name\":\"function_name\",\"kind\":12," LOC(2, 0, 2, 21) "}]"
    );
    WAIT_UNTIL(&t, lsp_symbols_count(lsp_doc_symbols(cur_doc(&t))) == 3U);
    t.fx.ws->msg_log->message_len = 0;
    at(&t, 50);
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "function_name"));
    TEST_ASSERT(!fx_status_contains(&t.fx, "outer_module_name"));
    TEST_ASSERT(fx_status_contains(&t.fx, " > function_name"));
    t_destroy(&t);
}

static bool cell_fg_is(const Fx* fx, uint16_t row, uint16_t col, CellColor want) {
    return color_eq(cell_grid_at(fx->grid, row, col)->fg, want);
}

static void test_semantic_tokens_highlighting(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "fn foo(x) {\n    let s = \"hi\";\n}\n");
    modern_ui(&t);
    t.fx.ws->options.layout.show_line_numbers = false;
    fx_view(&t.fx)->cfg.show_line_numbers = false;
    resp(
        &t, "textDocument_semanticTokens_full",
        "{\"data\":[0,0,2,0,0, 0,3,3,1,0, 0,4,1,2,0, 1,4,3,0,0, 0,4,1,2,0, 0,4,4,3,0, "
        "1,0,1,7,0]}"
    );
    WAIT_UNTIL(&t, lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&t))) == 6U);
    at(&t, 10);
    fx_render(&t.fx);
    const Theme* th = t.fx.ws->theme;
    TEST_ASSERT(cell_fg_is(&t.fx, 0, 0, theme_role_color(th, THEME_ROLE_SYN_KEYWORD)));
    TEST_ASSERT(cell_fg_is(&t.fx, 0, 3, theme_role_color(th, THEME_ROLE_SYN_FUNCTION)));
    TEST_ASSERT(cell_fg_is(&t.fx, 0, 7, theme_role_color(th, THEME_ROLE_SYN_VARIABLE)));
    TEST_ASSERT(cell_fg_is(&t.fx, 1, 4, theme_role_color(th, THEME_ROLE_SYN_KEYWORD)));
    TEST_ASSERT(cell_fg_is(&t.fx, 1, 8, theme_role_color(th, THEME_ROLE_SYN_VARIABLE)));
    TEST_ASSERT(cell_fg_is(&t.fx, 1, 12, theme_role_color(th, THEME_ROLE_SYN_STRING)));
    TEST_ASSERT(cell_fg_is(&t.fx, 2, 0, theme_role_color(th, THEME_ROLE_FG)));

    TEST_ASSERT(ex(&t, "set nosemantic_tokens") == STATUS_OK);
    TEST_ASSERT(!t.fx.ws->options.ui.semantic_tokens);
    fx_render(&t.fx);
    TEST_ASSERT(cell_fg_is(&t.fx, 0, 0, theme_role_color(th, THEME_ROLE_FG)));
    TEST_ASSERT(cell_fg_is(&t.fx, 0, 3, theme_role_color(th, THEME_ROLE_FG)));

    TEST_ASSERT(ex(&t, "set semantic_tokens") == STATUS_OK);
    TEST_ASSERT(t.fx.ws->options.ui.semantic_tokens);
    fx_render(&t.fx);
    TEST_ASSERT(cell_fg_is(&t.fx, 0, 0, theme_role_color(th, THEME_ROLE_SYN_KEYWORD)));

    TEST_ASSERT(ex(&t, "set syntax off") == STATUS_OK);
    fx_render(&t.fx);
    TEST_ASSERT(cell_fg_is(&t.fx, 0, 0, theme_role_color(th, THEME_ROLE_FG)));

    TEST_ASSERT(ex(&t, "set syntax auto") == STATUS_OK);
    WAIT_UNTIL(&t, lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&t))) == 6U);
    fx_render(&t.fx);
    TEST_ASSERT(cell_fg_is(&t.fx, 0, 0, theme_role_color(th, THEME_ROLE_SYN_KEYWORD)));
    t_destroy(&t);
}

static void test_semantic_tokens_utf16_and_edit_refresh(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "\xf0\x9f\x98\x80 fn bar\n");
    modern_ui(&t);
    resp(&t, "textDocument_semanticTokens_full", "{\"data\":[0,3,2,0,0, 0,3,3,1,0]}");
    WAIT_UNTIL(&t, lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&t))) == 2U);
    const SyntaxSpan* spans = lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&t)));
    TEST_ASSERT(spans[0].start == 5U && spans[0].end == 7U && spans[0].kind == TOKEN_KEYWORD);
    TEST_ASSERT(spans[1].start == 8U && spans[1].end == 11U && spans[1].kind == TOKEN_FUNCTION);

    resp(&t, "textDocument_semanticTokens_full", "{\"data\":[0,4,2,6,0, 0,3,3,1,0]}");
    keys(&t.fx, "ggiZ<Esc>");
    TEST_ASSERT(lsp_sem_is_stale(lsp_doc_sem_tokens(cur_doc(&t))));
    spans = lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&t)));
    TEST_ASSERT(spans[0].start == 6U && spans[0].end == 8U);
    TEST_ASSERT(spans[1].start == 9U && spans[1].end == 12U);
    WAIT_UNTIL(
        &t, log_count(&t, "textDocument/semanticTokens/full") == 2U
                && !lsp_ui_sem_pending(t.fx.ws->lspui)
                && !lsp_sem_is_stale(lsp_doc_sem_tokens(cur_doc(&t)))
    );
    spans = lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&t)));
    TEST_ASSERT(lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&t))) == 2U);
    TEST_ASSERT(spans[0].start == 6U && spans[0].end == 8U && spans[0].kind == TOKEN_TYPE);
    TEST_ASSERT(spans[1].start == 9U && spans[1].end == 12U && spans[1].kind == TOKEN_FUNCTION);
    t_destroy(&t);
}

static void test_semantic_tokens_refresh_request(void) {
    T t = { 0 };
    start(&t, "utf-16", "", "foo\n");
    modern_ui(&t);
    resp(&t, "textDocument_semanticTokens_full", "{\"data\":[0,0,3,0,0]}");
    WAIT_UNTIL(
        &t, lsp_sem_count(lsp_doc_sem_tokens(cur_doc(&t))) == 1U
                && !lsp_sem_is_stale(lsp_doc_sem_tokens(cur_doc(&t)))
    );
    TEST_ASSERT(lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&t)))[0].kind == TOKEN_KEYWORD);

    resp(&t, "textDocument_semanticTokens_full", "{\"data\":[0,0,3,6,0]}");
    ctl(&t, "request workspace/semanticTokens/refresh\n");
    WAIT_UNTIL(
        &t, line_has_both(t.log, "\"id\":\"s1\"", "\"result\":null")
                && log_count(&t, "textDocument/semanticTokens/full") == 2U
                && !lsp_ui_sem_pending(t.fx.ws->lspui)
                && !lsp_sem_is_stale(lsp_doc_sem_tokens(cur_doc(&t)))
    );
    TEST_ASSERT(lsp_sem_items(lsp_doc_sem_tokens(cur_doc(&t)))[0].kind == TOKEN_TYPE);
    t_destroy(&t);
}

static const TestCase CASES[] = {
    { "hover", test_hover },
    { "hover_markdown", test_hover_markdown },
    { "hover_wrap", test_hover_wrap },
    { "hover_code_fence_length", test_hover_code_fence_length },
    { "hover_truncation_marker", test_hover_truncation_marker },
    { "definition_and_jumps", test_definition_and_jumps },
    { "references_and_cross_file", test_references_and_cross_file },
    { "completion_multi_cursor", test_completion_multi_cursor },
    { "completion_filter_snippet_incomplete", test_completion_filter_snippet_incomplete },
    { "completion_stale_discarded", test_completion_stale_discarded },
    { "trigger_and_signature", test_trigger_and_signature },
    { "format", test_format },
    { "rename", test_rename },
    { "code_action_and_apply_edit", test_code_action_and_apply_edit },
    { "errors_and_cancel", test_errors_and_cancel },
    { "inlay_hints_from_server", test_inlay_hints_from_server },
    { "inlay_hint_kind_mapping", test_inlay_hint_kind_mapping },
    { "inlay_hint_definition_exact_anchor", test_inlay_hint_definition_exact_anchor },
    { "inlay_hint_definition_edit_group_fallback",
      test_inlay_hint_definition_falls_back_during_edit_group },
    { "inlay_hint_definition_fallbacks", test_inlay_hint_definition_fallbacks },
    { "inlay_hint_definition_skips_unusable", test_inlay_hint_definition_skips_unusable_locations },
    { "inlay_hint_definition_all_unusable",
      test_inlay_hint_definition_falls_back_after_unusable_locations },
    { "inlay_hint_tooltip_exact_anchor", test_inlay_hint_tooltip_exact_anchor },
    { "inlay_hint_tooltip_syntax_color", test_inlay_hint_tooltip_syntax_color },
    { "inlay_hint_tooltip_string", test_inlay_hint_tooltip_string },
    { "inlay_hint_tooltip_nonmatch_fallback", test_inlay_hint_tooltip_nonmatch_falls_back },
    { "inlay_hint_tooltip_stale_edit", test_inlay_hint_tooltip_stale_after_edit },
    { "inlay_hint_tooltip_older_hover", test_inlay_hint_tooltip_wins_over_older_hover },
    { "inlay_hints_scroll_rerequest", test_inlay_hints_rerequest_when_the_view_scrolls },
    { "breadcrumb_symbols", test_breadcrumb_symbols },
    { "breadcrumb_chain_flat", test_breadcrumb_chain_from_flat_symbol_information },
    { "breadcrumb_chain_truncates", test_breadcrumb_chain_truncates_from_the_left },
    { "semantic_tokens_highlighting", test_semantic_tokens_highlighting },
    { "semantic_tokens_utf16_and_edit_refresh", test_semantic_tokens_utf16_and_edit_refresh },
    { "semantic_tokens_refresh_request", test_semantic_tokens_refresh_request },
};

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: test_lsp_features <fake_lsp>\n");
        return 2;
    }
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* real = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &real) == STATUS_OK);
    TEST_ASSERT(fs_resolve_path(scratch, slice_from_cstr(argv[1]), real) == STATUS_OK);
    u64 real_len = byte_buffer_length(real);
    TEST_ASSERT(real_len < sizeof(g_fake_path));
    memcpy(g_fake_path, byte_buffer_data(real), real_len);
    g_fake_path[real_len] = 0;
    byte_buffer_destroy(real);
    arena_destroy(scratch);
    test_run_all(CASES, (uint32_t)(sizeof(CASES) / sizeof(CASES[0])));
    return 0;
}
