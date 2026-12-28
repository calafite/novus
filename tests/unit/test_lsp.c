/*
 * author: Walter Linhares
 * created: 2026-11-27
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
#include "editor/editor.h"
#include "editor/ex.h"
#include "editor/keymap.h"
#include "editor/picker.h"
#include "workspace_internal.h"
#include "lsp/diag.h"
#include "lsp_test_internal.h"
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "selection/selection.h"
#include "editor_test_util.h"
#include "test_harness.h"

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr uint64_t GUARD_NS = 15ULL * 1000000000ULL;
constexpr int32_t PUMP_MS = 10;
constexpr uint32_t RANDOM_OPS = 220;
constexpr uint64_t NS_PER_MS_T = 1000000ULL;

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
    fprintf(
        stderr, "doc state %u version %u\n", (unsigned)lsp_doc_state(doc), lsp_doc_version(doc)
    );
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

/*
 * reads a file into an initialized buffer. read or allocation failures fail the test rather than
 * returning incomplete fixture data.
 */
static void read_file(const char* path, ByteBuffer* out) {
    byte_buffer_clear(out);
    FILE* f = fopen(path, "rb");
    if (f == nullptr) {
        return;
    }
    uint8_t chunk[4096];
    for (;;) {
        errno = 0;
        size_t bytes_read = fread(chunk, 1, sizeof(chunk), f);
        bool interrupted = ferror(f) && errno == EINTR;
        if (bytes_read > 0) {
            TEST_ASSERT(byte_buffer_append(out, slice_from_parts(chunk, bytes_read)) == STATUS_OK);
        }
        if (interrupted) {
            clearerr(f);
            continue;
        }
        TEST_ASSERT(!ferror(f));
        if (feof(f) || bytes_read == 0) {
            break;
        }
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

static void exf(T* t, const char* fmt, const char* a, const char* b) {
    char line[2048];
    test_fmt(line, sizeof(line), fmt, a, b);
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
    fx_init_sized(&t->fx, "", 8, 120);
    TEST_ASSERT(ex(t, "language fake ext fk") == STATUS_OK);
    if (configure) {
        char line[2048];
        test_fmt(
            line, sizeof(line), "lsp fake %s --log=%s --doc=%s --ctl=%s %s", g_fake_path, t->log,
            t->doc, t->ctl, flags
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
    exf(t, "e %s%s", t->file, "");
    t->fx.ws->msg_log->message_len = 0;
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

static bool server0_info(T* t, LspServerInfo* out) {
    return lsp_server_info(t->fx.ws->lsp, 0, out);
}

static LspServerState server0_state(T* t) {
    LspServerInfo info = { 0 };
    if (!server0_info(t, &info)) {
        return LSP_SRV_FREE;
    }
    return info.state;
}

static LspDoc* cur_doc(T* t) {
    return fx_slot(&t->fx)->lsp;
}

static uint32_t server_count(T* t) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < LSP_SERVERS_MAX; i += 1U) {
        LspServerInfo info = { 0 };
        n += lsp_server_info(t->fx.ws->lsp, i, &info) ? 1U : 0U;
    }
    return n;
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

/*
 * checks whether a byte slice contains a phrase. the scan stays within the supplied lengths.
 */
static bool slice_has(ByteSlice text, ByteSlice phrase) {
    for (uint64_t offset = 0; offset + phrase.len <= text.len; offset += 1U) {
        if (slice_eq(slice_sub(text, offset, offset + phrase.len), phrase)) {
            return true;
        }
    }
    return false;
}

/*
 * verifies lazy startup and reports the negotiated features for the focused document.
 */
static void test_config_and_lazy_start(void) {
    T t = { 0 };
    t_init_with(&t, "", false);
    t_open(&t, "a.fk", "one\n");
    TEST_ASSERT(!lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(lsp_doc_state(cur_doc(&t)) == LSP_DOC_NONE);
    TEST_ASSERT(ex(&t, "lsp") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex(&t, "lsp fake") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex(&t, "lsp bad/name cmd") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex(&t, "lsp_root fake") == STATUS_ERR_INVALID);
    TEST_ASSERT(!lsp_has_servers(t.fx.ws->lsp));
    char line[1024];
    test_fmt(line, sizeof(line), "lsp fake %s --doc=%s", g_fake_path, t.doc);
    TEST_ASSERT(ex(&t, line) == STATUS_OK);
    TEST_ASSERT(lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(lsp_doc_state(cur_doc(&t)) == LSP_DOC_PENDING);
    wait_open(&t);
    TEST_ASSERT(server0_state(&t) == LSP_SRV_RUNNING);
    TEST_ASSERT(ex(&t, "lsp-info") == STATUS_OK);
    const Buffer* info = fx_buf_c(&t.fx);
    uint64_t info_len = buffer_total_bytes(info);
    ByteBuffer* info_text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &info_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(info_text, info_len) == STATUS_OK);
    TEST_ASSERT(buffer_read(info, 0, info_len, byte_buffer_mutable_data(info_text)) == STATUS_OK);
    ByteSlice report = byte_buffer_slice(info_text);
    TEST_ASSERT(slice_has(report, slice_from_cstr("focused document: ")));
    TEST_ASSERT(slice_has(report, slice_from_cstr("/a.fk")));
    TEST_ASSERT(slice_has(report, slice_from_cstr("symbol hover: supported")));
    TEST_ASSERT(slice_has(report, slice_from_cstr("inlay hints: server does not support")));
    byte_buffer_destroy(info_text);
    t_destroy(&t);
}

/*
 * reports negotiated inlay support separately from its user-facing display setting.
 */
static void test_info_reports_inlay_display_state(void) {
    T t = { 0 };
    t_init_with(&t, "", false);
    t_open(&t, "a.fk", "one\n");
    char line[1024];
    test_fmt(line, sizeof(line), "lsp fake %s --caps=hover,inlay --doc=%s", g_fake_path, t.doc);
    TEST_ASSERT(ex(&t, line) == STATUS_OK);
    wait_open(&t);
    TEST_ASSERT(ex(&t, "set noinlay_hints") == STATUS_OK);
    TEST_ASSERT(ex(&t, "lsp-info") == STATUS_OK);
    const Buffer* info = fx_buf_c(&t.fx);
    uint64_t info_len = buffer_total_bytes(info);
    ByteBuffer* info_text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &info_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(info_text, info_len) == STATUS_OK);
    TEST_ASSERT(buffer_read(info, 0, info_len, byte_buffer_mutable_data(info_text)) == STATUS_OK);
    ByteSlice report = byte_buffer_slice(info_text);
    TEST_ASSERT(slice_has(report, slice_from_cstr("symbol hover: supported")));
    TEST_ASSERT(
        slice_has(report, slice_from_cstr("inlay hints: server supports them, display is disabled"))
    );
    TEST_ASSERT(slice_has(
        report,
        slice_from_cstr("does not guarantee a particular hint has tooltip or location metadata")
    ));
    byte_buffer_destroy(info_text);
    t_destroy(&t);
}

/*
 * reports that a configured document server is still completing its handshake.
 */
static void test_info_reports_starting_server(void) {
    T t = { 0 };
    t_init_with(&t, "", false);
    t_open(&t, "a.fk", "one\n");
    char line[1024];
    test_fmt(line, sizeof(line), "lsp fake %s --init-delay=1000", g_fake_path);
    TEST_ASSERT(ex(&t, line) == STATUS_OK);
    TEST_ASSERT(lsp_doc_server_slot(fx_slot(&t.fx)->lsp) != LSP_SERVERS_MAX);
    TEST_ASSERT(ex(&t, "lsp-info") == STATUS_OK);
    const Buffer* info = fx_buf_c(&t.fx);
    uint64_t info_len = buffer_total_bytes(info);
    ByteBuffer* info_text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &info_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(info_text, info_len) == STATUS_OK);
    TEST_ASSERT(buffer_read(info, 0, info_len, byte_buffer_mutable_data(info_text)) == STATUS_OK);
    TEST_ASSERT(slice_has(
        byte_buffer_slice(info_text), slice_from_cstr("configured, starting; capabilities pending")
    ));
    byte_buffer_destroy(info_text);
    t_destroy(&t);
}

/*
 * reports the configured state when the focused document has no attached server.
 */
static void test_info_reports_configured_unattached_server(void) {
    T t = { 0 };
    t_init_with(&t, "", false);
    t_open(&t, "a.fk", "plain\n");
    char line[1024];
    test_fmt(line, sizeof(line), "lsp fake %s", g_fake_path);
    TEST_ASSERT(ex(&t, line) == STATUS_OK);
    lsp_doc_clear_server(cur_doc(&t));
    TEST_ASSERT(ex(&t, "lsp-info") == STATUS_OK);
    const Buffer* info = fx_buf_c(&t.fx);
    uint64_t info_len = buffer_total_bytes(info);
    ByteBuffer* info_text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &info_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(info_text, info_len) == STATUS_OK);
    TEST_ASSERT(buffer_read(info, 0, info_len, byte_buffer_mutable_data(info_text)) == STATUS_OK);
    ByteSlice report = byte_buffer_slice(info_text);
    TEST_ASSERT(
        slice_has(report, slice_from_cstr("language server: configured, not attached or running"))
    );
    byte_buffer_destroy(info_text);
    t_destroy(&t);
}

/*
 * verifies that a named document without a language server reports no matching configuration.
 */
static void test_other_language_is_ignored(void) {
    T t = { 0 };
    t_init(&t, "");
    t_open(&t, "a.txt", "plain\n");
    TEST_ASSERT(!lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(ex(&t, "lsp-info") == STATUS_OK);
    const Buffer* info = fx_buf_c(&t.fx);
    uint64_t info_len = buffer_total_bytes(info);
    ByteBuffer* info_text = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &info_text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(info_text, info_len) == STATUS_OK);
    TEST_ASSERT(buffer_read(info, 0, info_len, byte_buffer_mutable_data(info_text)) == STATUS_OK);
    TEST_ASSERT(
        slice_has(byte_buffer_slice(info_text), slice_from_cstr("no matching configured server"))
    );
    byte_buffer_destroy(info_text);
    t_destroy(&t);
}

static void test_root_detection(void) {
    T t = { 0 };
    t_init_with(&t, "", false);
    char path[600];
    char cmd[900];
    test_fmt(
        cmd, sizeof(cmd),
        "mkdir -p '%s/proj/src' '%s/g/.git' '%s/g/x' '%s/n' && touch '%s/proj/Cargo.toml'", t.dir,
        t.dir, t.dir, t.dir, t.dir
    );
    TEST_ASSERT(system(cmd) == 0);
    TEST_ASSERT(ex(&t, "lsp_root fake Cargo.toml go.mod") == STATUS_OK);
    uint32_t cfg_idx = lsp_config_find(t.fx.ws->lsp, slice_from_cstr("fake"));
    TEST_ASSERT(cfg_idx != LSP_CONFIG_NONE);
    const LspConfig* cfg = lsp_config_at(t.fx.ws->lsp, cfg_idx);
    TEST_ASSERT(cfg != nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* root = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator_heap(), 0, &root) == STATUS_OK);
    test_fmt(path, sizeof(path), "%s/proj/src/a.fk", t.dir);
    TEST_ASSERT(lsp_find_root(scratch, slice_from_cstr(path), cfg, root) == STATUS_OK);
    test_fmt(cmd, sizeof(cmd), "%s/proj", t.dir);
    TEST_ASSERT(slice_eq(byte_buffer_slice(root), slice_from_cstr(cmd)));
    test_fmt(path, sizeof(path), "%s/g/x/b.fk", t.dir);
    TEST_ASSERT(lsp_find_root(scratch, slice_from_cstr(path), cfg, root) == STATUS_OK);
    test_fmt(cmd, sizeof(cmd), "%s/g", t.dir);
    TEST_ASSERT(slice_eq(byte_buffer_slice(root), slice_from_cstr(cmd)));
    test_fmt(path, sizeof(path), "%s/n/c.fk", t.dir);
    TEST_ASSERT(lsp_find_root(scratch, slice_from_cstr(path), cfg, root) == STATUS_OK);
    test_fmt(cmd, sizeof(cmd), "%s/n", t.dir);
    TEST_ASSERT(slice_eq(byte_buffer_slice(root), slice_from_cstr(cmd)));
    byte_buffer_destroy(root);
    arena_destroy(scratch);

    char line[1500];
    test_fmt(line, sizeof(line), "lsp fake %s", g_fake_path);
    TEST_ASSERT(ex(&t, line) == STATUS_OK);
    test_fmt(path, sizeof(path), "%s/proj/src/a.fk", t.dir);
    write_file(path, "x\n");
    exf(&t, "e %s%s", path, "");
    test_fmt(path, sizeof(path), "%s/proj/src/b.fk", t.dir);
    write_file(path, "y\n");
    exf(&t, "e %s%s", path, "");
    TEST_ASSERT(server_count(&t) == 1U);
    test_fmt(cmd, sizeof(cmd), "%s/proj", t.dir);
    LspServerInfo s0 = { 0 };
    TEST_ASSERT(server0_info(&t, &s0));
    TEST_ASSERT(slice_eq(s0.root, slice_from_cstr(cmd)));
    test_fmt(path, sizeof(path), "%s/n/c.fk", t.dir);
    write_file(path, "z\n");
    exf(&t, "e %s%s", path, "");
    TEST_ASSERT(server_count(&t) == 2U);
    t_destroy(&t);
}

static void test_handshake_and_open(void) {
    T t = { 0 };
    t_init(&t, "--enc=utf-8");
    t_open(&t, "a.fk", "caf\xC3\xA9\n");
    wait_open(&t);
    LspServerInfo srv = { 0 };
    TEST_ASSERT(server0_info(&t, &srv));
    TEST_ASSERT(srv.enc == LSP_ENC_UTF8 && srv.sync == LSP_SYNC_INCREMENTAL);
    TEST_ASSERT(srv.save_notify && (srv.caps & LSP_CAP_HOVER) != 0);
    TEST_ASSERT(slice_eq(srv.name, slice_from_cstr("fake-lsp")));
    WAIT_UNTIL(&t, count_sub(t.log, "\n") >= 2U);
    TEST_ASSERT(line_has_both(t.log, "\"method\":\"initialize\"", "\"positionEncodings\""));
    TEST_ASSERT(line_has_both(t.log, "\"method\":\"initialize\"", "\"rootUri\":\"file://"));
    TEST_ASSERT(count_sub(t.log, "\"method\":\"initialized\"") == 1U);
    TEST_ASSERT(line_has_both(t.log, "\"method\":\"textDocument/didOpen\"", "\"version\":1"));
    TEST_ASSERT(line_has_both(t.log, "\"languageId\":\"fake\"", "caf\xC3\xA9"));
    TEST_ASSERT(lsp_doc_version(cur_doc(&t)) == 1U);
    t_destroy(&t);
}

static void test_encoding_defaults_to_utf16(void) {
    T t = { 0 };
    t_init(&t, "--enc=none --sync=full --sync-number");
    t_open(&t, "a.fk", "x\n");
    wait_open(&t);
    LspServerInfo srv = { 0 };
    TEST_ASSERT(server0_info(&t, &srv));
    TEST_ASSERT(srv.enc == LSP_ENC_UTF16 && srv.sync == LSP_SYNC_FULL);
    t_destroy(&t);
}

static void edit_and_check(T* t, const char* script) {
    keys(&t->fx, script);
    WAIT_UNTIL(t, doc_matches(t));
}

static void run_sync_script(const char* flags, const char* initial) {
    T t = { 0 };
    t_init(&t, flags);
    t_open(&t, "a.fk", initial);
    wait_open(&t);
    edit_and_check(&t, "ihello \xF0\x9F\x98\x80 world<Esc>");
    edit_and_check(&t, "i<CR>second line<CR><Esc>");
    edit_and_check(&t, "x");
    edit_and_check(&t, "d");
    edit_and_check(&t, "u");
    edit_and_check(&t, "u");
    edit_and_check(&t, "U");
    edit_and_check(&t, "%d");
    edit_and_check(&t, "u");
    edit_and_check(&t, "gg");
    edit_and_check(&t, "Cixyz<Esc>");
    edit_and_check(&t, "u");
    edit_and_check(&t, "uuuu");
    edit_and_check(&t, "UUU");
    uint64_t changes = count_sub(t.log, "\"method\":\"textDocument/didChange\"");
    if (strstr(flags, "--sync=none") != nullptr) {
        TEST_ASSERT(changes == 0);
    } else {
        TEST_ASSERT(changes + 1U == lsp_doc_version(cur_doc(&t)));
    }
    t_destroy(&t);
}

static void test_sync_utf16_incremental(void) {
    run_sync_script("--enc=utf-16", "a\xC3\xA9\xF0\x9F\x98\x80z\nline two\n");
}

static void test_sync_utf8_incremental(void) {
    run_sync_script("--enc=utf-8", "a\xC3\xA9\xF0\x9F\x98\x80z\nline two\n");
}

static void test_sync_full(void) {
    run_sync_script("--sync=full --sync-number", "full\nsync\n");
}

static void test_sync_crlf_document(void) {
    run_sync_script("--enc=utf-16", "one\r\ntwo\r\nthree");
}

static void test_sync_none_sends_no_changes(void) {
    T t = { 0 };
    t_init(&t, "--sync=none");
    t_open(&t, "a.fk", "abc\n");
    wait_open(&t);
    keys(&t.fx, "ixyz<Esc>");
    for (uint32_t i = 0; i < 10U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(count_sub(t.log, "didChange") == 0);
    t_destroy(&t);
}

static uint64_t rng_next(uint64_t* state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void run_random_edits(const char* flags, uint64_t seed) {
    static const char* const OPS[] = {
        "ix<Esc>",     "ia\xC3\xA9\xF0\x9F\x98\x80<Esc>",
        "i<CR>q<Esc>", "d",
        "u",           "U",
        "w",           "b",
        "l",           "h",
        "j",           "k",
        "x",           "C",
        "p",           "y",
        ",",           ";",
        "%",           "ofoo<Esc>",
        "cZ<Esc>",     "gg",
        "ge",          "uu",
        "Cd",          "i\r\n<Esc>",
    };
    T t = { 0 };
    t_init(&t, flags);
    t_open(&t, "a.fk", "alpha beta\ngamma \xF0\x9F\x98\x80 delta\n\nepsilon\n");
    wait_open(&t);
    uint64_t rng = seed;
    for (uint32_t i = 0; i < RANDOM_OPS; i += 1U) {
        const char* op = OPS[rng_next(&rng) % (sizeof(OPS) / sizeof(OPS[0]))];
        keys(&t.fx, op);
        if (rng_next(&rng) % 4U == 0) {
            WAIT_UNTIL(&t, doc_matches(&t));
        }
    }
    WAIT_UNTIL(&t, doc_matches(&t));
    TEST_ASSERT(
        count_sub(t.log, "\"method\":\"textDocument/didChange\"") + 1U
        == lsp_doc_version(cur_doc(&t))
    );
    t_destroy(&t);
}

static void test_random_edits_utf16(void) {
    run_random_edits("--enc=utf-16", 0x1234567ULL);
}

static void test_random_edits_utf8(void) {
    run_random_edits("--enc=utf-8", 0xABCDEF1ULL);
}

static void test_random_edits_full(void) {
    run_random_edits("--sync=full", 0x7777ULL);
}

static void test_save_and_close(void) {
    T t = { 0 };
    t_init(&t, "");
    t_open(&t, "a.fk", "save me\n");
    wait_open(&t);
    keys(&t.fx, "ix<Esc>");
    TEST_ASSERT(ex(&t, "w") == STATUS_OK);
    WAIT_UNTIL(&t, count_sub(t.log, "\"method\":\"textDocument/didSave\"") == 1U);
    TEST_ASSERT(ex(&t, "bd") == STATUS_OK);
    WAIT_UNTIL(&t, count_sub(t.log, "\"method\":\"textDocument/didClose\"") == 1U);
    t_destroy(&t);
}

static const char* const DIAG_TEXT = "let x = 1;\nlet y = \"\xF0\x9F\x98\x80\" + z;\n";

static void publish(T* t, const char* script) {
    ctl(t, script);
    WAIT_UNTIL(t, access(t->ctl, F_OK) != 0);
}

static void diag_case(const char* enc, const char* z_col_start, const char* z_col_end) {
    T t = { 0 };
    char flags[64];
    test_fmt(flags, sizeof(flags), "--enc=%s", enc);
    t_init(&t, flags);
    t_open(&t, "a.fk", DIAG_TEXT);
    wait_open(&t);
    fx_view(&t.fx)->cfg.show_line_numbers = true;
    char script[512];
    test_fmt(
        script, sizeof(script),
        "diag 0 4 0 5 1 unused x\ndiag 1 %s 1 %s 2 undefined z\npublish cur\n", z_col_start,
        z_col_end
    );
    publish(&t, script);
    WAIT_UNTIL(&t, lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 2U);
    const LspDiag* items = lsp_diags_items(lsp_doc_diags(cur_doc(&t)));
    TEST_ASSERT(items[0].start == 4U && items[0].end == 5U && items[0].severity == LSP_SEV_ERROR);
    TEST_ASSERT(items[1].start == 28U && items[1].end == 29U);
    TEST_ASSERT(items[1].severity == LSP_SEV_WARNING);
    TEST_ASSERT(slice_eq(
        lsp_diag_message(lsp_doc_diags(cur_doc(&t)), &items[1]), slice_from_cstr("undefined z")
    ));

    FX_SET(&t.fx, 0, pt(0));
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "E1 W1"));
    TEST_ASSERT(fx_cell_is(&t.fx, 0, 3, "E"));
    TEST_ASSERT(fx_cell_is(&t.fx, 1, 3, "W"));
    TEST_ASSERT((cell_grid_at(t.fx.grid, 0, 8)->attrs & CELL_ATTR_UNDERLINE) != 0);
    TEST_ASSERT((cell_grid_at(t.fx.grid, 0, 9)->attrs & CELL_ATTR_UNDERLINE) == 0);

    FX_SET(&t.fx, 0, pt(4));
    fx_render(&t.fx);
    TEST_ASSERT(fx_status_contains(&t.fx, "unused x"));

    keys(&t.fx, "gn");
    TEST_ASSERT(sel_set_primary(fx_view(&t.fx)->sel).head == 28U);
    keys(&t.fx, "gn");
    TEST_ASSERT(sel_set_primary(fx_view(&t.fx)->sel).head == 4U);
    keys(&t.fx, "gp");
    TEST_ASSERT(sel_set_primary(fx_view(&t.fx)->sel).head == 28U);
    keys(&t.fx, "]d");
    TEST_ASSERT(sel_set_primary(fx_view(&t.fx)->sel).head == 4U);
    keys(&t.fx, "[d");
    TEST_ASSERT(sel_set_primary(fx_view(&t.fx)->sel).head == 28U);

    FX_SET(&t.fx, 0, pt(0));
    keys(&t.fx, "iAB<Esc>");
    items = lsp_diags_items(lsp_doc_diags(cur_doc(&t)));
    TEST_ASSERT(items[0].start == 6U && items[1].start == 30U);
    keys(&t.fx, "u");
    items = lsp_diags_items(lsp_doc_diags(cur_doc(&t)));
    TEST_ASSERT(items[0].start == 4U && items[1].start == 28U);
    WAIT_UNTIL(&t, doc_matches(&t));

    uint32_t stale = lsp_doc_version(cur_doc(&t)) - 1U;
    char stale_script[256];
    test_fmt(stale_script, sizeof(stale_script), "publish %u\n", stale);
    publish(&t, stale_script);
    for (uint32_t i = 0; i < 6U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 2U);
    publish(&t, "publish cur\n");
    WAIT_UNTIL(&t, lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 0);
    publish(&t, "diag 0 0 0 3 3 info only\npublish none\n");
    WAIT_UNTIL(&t, lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 1U);
    TEST_ASSERT(lsp_diags_items(lsp_doc_diags(cur_doc(&t)))[0].severity == LSP_SEV_INFO);

    keys(&t.fx, " d");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_PICKER && t.fx.ws->picker.kind == PICKER_DIAGNOSTICS);
    TEST_ASSERT(picker_item_count(&t.fx.ws->picker) == 1U);
    keys(&t.fx, "<CR>");
    TEST_ASSERT(t.fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(sel_set_primary(fx_view(&t.fx)->sel).head == 0);
    t_destroy(&t);
}

static void test_diagnostics_utf16(void) {
    diag_case("utf-16", "15", "16");
}

static void test_diagnostics_utf8(void) {
    diag_case("utf-8", "17", "18");
}

static void test_diagnostics_range_checks(void) {
    T t = { 0 };
    t_init(&t, "");
    t_open(&t, "a.fk", "short\n");
    wait_open(&t);
    publish(&t, "diag 0 2 0 99 1 past the end\ndiag 99 0 99 5 2 far away\npublish cur\n");
    WAIT_UNTIL(&t, lsp_diags_count(lsp_doc_diags(cur_doc(&t))) >= 1U);
    const LspDiag* items = lsp_diags_items(lsp_doc_diags(cur_doc(&t)));
    for (uint64_t i = 0; i < lsp_diags_count(lsp_doc_diags(cur_doc(&t))); i += 1U) {
        TEST_ASSERT(items[i].start <= 6U && items[i].end <= 6U);
    }
    t_destroy(&t);
}

static void test_server_requests_are_answered(void) {
    T t = { 0 };
    t_init(&t, "");
    t_open(&t, "a.fk", "x\n");
    wait_open(&t);
    publish(
        &t,
        "request workspace/configuration {\"items\":[{\"section\":\"a\"},{\"section\":\"b\"}]}\n"
    );
    WAIT_UNTIL(&t, line_has_both(t.log, "\"id\":\"s1\"", "\"result\":[null,null]"));
    publish(&t, "request window/workDoneProgress/create {\"token\":1}\n");
    WAIT_UNTIL(&t, line_has_both(t.log, "\"id\":\"s1\"", "\"result\":null"));
    publish(&t, "request custom/unknown {}\n");
    WAIT_UNTIL(&t, line_has_both(t.log, "\"id\":\"s1\"", "\"code\":-32601"));
    publish(&t, "request client/registerCapability {\"registrations\":[]}\n");
    WAIT_UNTIL(&t, count_sub(t.log, "\"id\":\"s1\"") == 4U);
    TEST_ASSERT(server0_state(&t) == LSP_SRV_RUNNING);
    t_destroy(&t);
}

static void test_split_and_coalesced_frames(void) {
    T t = { 0 };
    t_init(&t, "");
    t_open(&t, "a.fk", "abcdef\n");
    wait_open(&t);
    publish(&t, "split\ndiag 0 0 0 2 1 split frame\npublish cur\n");
    WAIT_UNTIL(&t, lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 1U);
    publish(
        &t, "coalesce\ndiag 0 1 0 3 2 first\npublish cur\n"
            "diag 0 2 0 4 1 second\ndiag 0 4 0 5 3 third\npublish cur\n"
    );
    WAIT_UNTIL(&t, lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 2U);
    TEST_ASSERT(server0_state(&t) == LSP_SRV_RUNNING);
    t_destroy(&t);
}

static void test_delayed_handshake_stays_responsive(void) {
    T t = { 0 };
    t_init(&t, "--init-delay=300");
    t_open(&t, "a.fk", "early\n");
    TEST_ASSERT(server0_state(&t) == LSP_SRV_STARTING);
    keys(&t.fx, "ityped before ready <Esc>");
    uint64_t worst = 0;
    while (server0_state(&t) != LSP_SRV_RUNNING) {
        uint64_t start = fs_monotonic_ns();
        bool changed = false;
        TEST_ASSERT(lsp_handle_poll(t.fx.ws->lsp, &changed) == STATUS_OK);
        worst = fs_monotonic_ns() - start > worst ? fs_monotonic_ns() - start : worst;
        pump(&t);
    }
    TEST_ASSERT(worst < 100U * NS_PER_MS_T);
    wait_open(&t);
    TEST_ASSERT(line_has_both(t.log, "didOpen", "typed before ready"));
    t_destroy(&t);
}

static void test_crash_then_restart(void) {
    T t = { 0 };
    t_init(&t, "");
    t_open(&t, "a.fk", "crashy\n");
    wait_open(&t);
    publish(&t, "diag 0 0 0 2 1 boom\npublish cur\n");
    WAIT_UNTIL(&t, lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 1U);
    uint32_t before = lsp_doc_version(cur_doc(&t));
    publish(&t, "crash\n");
    WAIT_UNTIL(&t, !lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(message_has(&t, "server exited"));
    TEST_ASSERT(lsp_doc_state(cur_doc(&t)) == LSP_DOC_NONE);
    TEST_ASSERT(lsp_diags_count(lsp_doc_diags(cur_doc(&t))) == 0);
    LspConfigInfo cfg_info = { 0 };
    TEST_ASSERT(lsp_config_info(t.fx.ws->lsp, 0, &cfg_info));
    TEST_ASSERT(cfg_info.crashes == 1U);
    keys(&t.fx, "iz<Esc>");
    for (uint32_t i = 0; i < 4U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(!lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(ex(&t, "lsp-restart") == STATUS_OK);
    TEST_ASSERT(lsp_has_servers(t.fx.ws->lsp));
    wait_open(&t);
    TEST_ASSERT(lsp_doc_version(cur_doc(&t)) > before);
    TEST_ASSERT(lsp_config_info(t.fx.ws->lsp, 0, &cfg_info));
    TEST_ASSERT(cfg_info.crashes == 0);
    TEST_ASSERT(ex(&t, "lsp-stop") == STATUS_OK);
    WAIT_UNTIL(&t, !lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(lsp_doc_state(cur_doc(&t)) == LSP_DOC_NONE);
    keys(&t.fx, "iy<Esc>");
    for (uint32_t i = 0; i < 4U; i += 1U) {
        pump(&t);
    }
    TEST_ASSERT(!lsp_has_servers(t.fx.ws->lsp));
    t_destroy(&t);
}

static void test_missing_server_binary(void) {
    T t = { 0 };
    t_init_with(&t, "", false);
    t_open(&t, "a.fk", "x\n");
    TEST_ASSERT(ex(&t, "lsp fake /nonexistent/novus-no-such-server") == STATUS_OK);
    WAIT_UNTIL(&t, !lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(message_has(&t, "server exited"));
    t_destroy(&t);
}

static void test_shutdown_is_graceful(void) {
    T t = { 0 };
    t_init(&t, "");
    t_open(&t, "a.fk", "bye\n");
    wait_open(&t);
    int32_t pid = lsp_server_pid(t.fx.ws->lsp, 0);
    uint64_t start = fs_monotonic_ns();
    lsp_shutdown_all(t.fx.ws->lsp, 2000);
    TEST_ASSERT(fs_monotonic_ns() - start < 1500U * NS_PER_MS_T);
    TEST_ASSERT(!lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(count_sub(t.log, "\"method\":\"shutdown\"") == 1U);
    TEST_ASSERT(count_sub(t.log, "\"method\":\"exit\"") == 1U);
    TEST_ASSERT(kill((pid_t)pid, 0) != 0);
    t_destroy(&t);
}

static void test_shutdown_is_bounded_without_answer(void) {
    T t = { 0 };
    t_init(&t, "--ignore-shutdown");
    t_open(&t, "a.fk", "stuck\n");
    wait_open(&t);
    int32_t pid = lsp_server_pid(t.fx.ws->lsp, 0);
    uint64_t start = fs_monotonic_ns();
    lsp_shutdown_all(t.fx.ws->lsp, 300);
    uint64_t took = fs_monotonic_ns() - start;
    TEST_ASSERT(took < 1500U * NS_PER_MS_T);
    TEST_ASSERT(took >= 250U * NS_PER_MS_T);
    TEST_ASSERT(!lsp_has_servers(t.fx.ws->lsp));
    TEST_ASSERT(kill((pid_t)pid, 0) != 0);
    t_destroy(&t);
}

static const TestCase CASES[] = {
    { "config_and_lazy_start", test_config_and_lazy_start },
    { "info_reports_inlay_display_state", test_info_reports_inlay_display_state },
    { "info_reports_starting_server", test_info_reports_starting_server },
    { "info_reports_configured_unattached_server", test_info_reports_configured_unattached_server },
    { "other_language_is_ignored", test_other_language_is_ignored },
    { "root_detection", test_root_detection },
    { "handshake_and_open", test_handshake_and_open },
    { "encoding_defaults_to_utf16", test_encoding_defaults_to_utf16 },
    { "sync_utf16_incremental", test_sync_utf16_incremental },
    { "sync_utf8_incremental", test_sync_utf8_incremental },
    { "sync_full", test_sync_full },
    { "sync_crlf_document", test_sync_crlf_document },
    { "sync_none_sends_no_changes", test_sync_none_sends_no_changes },
    { "random_edits_utf16", test_random_edits_utf16 },
    { "random_edits_utf8", test_random_edits_utf8 },
    { "random_edits_full", test_random_edits_full },
    { "save_and_close", test_save_and_close },
    { "diagnostics_utf16", test_diagnostics_utf16 },
    { "diagnostics_utf8", test_diagnostics_utf8 },
    { "diagnostics_range_checks", test_diagnostics_range_checks },
    { "server_requests_are_answered", test_server_requests_are_answered },
    { "split_and_coalesced_frames", test_split_and_coalesced_frames },
    { "delayed_handshake_stays_responsive", test_delayed_handshake_stays_responsive },
    { "crash_then_restart", test_crash_then_restart },
    { "missing_server_binary", test_missing_server_binary },
    { "shutdown_is_graceful", test_shutdown_is_graceful },
    { "shutdown_is_bounded_without_answer", test_shutdown_is_bounded_without_answer },
};

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: test_lsp <fake_lsp>\n");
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
