/*
 * author: Walter Linhares
 * created: 2026-11-27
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
#include "lsp/host.h"
#include "lsp/lsp.h"
#include "lsp_test_internal.h"
#include "picker.h"
#include "selection/selection.h"
#include "test_harness.h"
#include "workspace_internal.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr u64 GUARD_NS = 15ULL * 1000000000ULL;
constexpr i32 PUMP_MS = 10;
constexpr u32 RANDOM_OPS = 220;
constexpr u64 NS_PER_MS_T = 1000000ULL;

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
 * read a file into an initialized buffer; read or allocation failures fail the test.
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
    for (;;) {
        errno = 0;
        usize bytes_read = fread(chunk, 1, sizeof(chunk), file);
        bool interrupted = ferror(file) && errno == EINTR;
        if (bytes_read > 0) {
            TEST_ASSERT(byte_buffer_append(out, slice_from_parts(chunk, bytes_read)) == STATUS_OK);
        }
        if (interrupted) {
            clearerr(file);
            continue;
        }
        TEST_ASSERT(!ferror(file));
        if (feof(file) || bytes_read == 0) {
            break;
        }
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
    fx_init_sized(&env->fx, "", 8, 120);
    TEST_ASSERT(ex(env, "language fake ext fk") == STATUS_OK);
    if (configure) {
        char line[2048];
        test_fmt(
            line, sizeof(line), "lsp fake %s --log=%s --doc=%s --ctl=%s %s", g_fake_path, env->log,
            env->doc, env->ctl, flags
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
    env->fx.ws->msg_log->message_len = 0;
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
 * query metadata for server slot zero.
 *
 * @param env test fixture state
 * @param out destination info struct
 * @return true when slot zero is occupied
 */
static bool server0_info(T* env, LspServerInfo* out) {
    return lsp_server_info(env->fx.ws->lsp, 0, out);
}

/**
 * return the current state of server slot zero.
 *
 * @param env test fixture state
 * @return slot state or LSP_SRV_FREE if unused
 */
static LspServerState server0_state(T* env) {
    LspServerInfo info = { 0 };
    if (!server0_info(env, &info)) {
        return LSP_SRV_FREE;
    }
    return info.state;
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
 * count occupied lsp server slots in the workspace.
 *
 * @param env test fixture state
 * @return number of occupied server slots
 */
static u32 server_count(T* env) {
    u32 count = 0;
    for (u32 index = 0; index < LSP_SERVERS_MAX; index += 1U) {
        LspServerInfo info = { 0 };
        if (lsp_server_info(env->fx.ws->lsp, index, &info)) {
            count += 1U;
        }
    }
    return count;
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
 * read the focused buffer contents into a newly allocated byte buffer.
 *
 * @param env test fixture state
 * @return byte buffer owned by caller
 */
static ByteBuffer* read_focused_buf(T* env) {
    const Buffer* info = fx_buf_c(&env->fx);
    u64 info_len = buffer_total_bytes(info);
    ByteBuffer* text = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &text) == STATUS_OK);
    TEST_ASSERT(byte_buffer_resize(text, info_len) == STATUS_OK);
    TEST_ASSERT(buffer_read(info, 0, info_len, byte_buffer_mutable_data(text)) == STATUS_OK);
    return text;
}

/**
 * verify lazy startup and report negotiated features for the focused document.
 */
static void test_config_lazy_start(void) {
    T env = { 0 };
    t_init_with(&env, "", false);
    t_open(&env, "a.fk", "one\n");
    TEST_ASSERT(!lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(lsp_doc_state(cur_doc(&env)) == LSP_DOC_NONE);
    TEST_ASSERT(ex(&env, "lsp") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex(&env, "lsp fake") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex(&env, "lsp bad/name cmd") == STATUS_ERR_INVALID);
    TEST_ASSERT(ex(&env, "lsp_root fake") == STATUS_ERR_INVALID);
    TEST_ASSERT(!lsp_has_servers(env.fx.ws->lsp));
    char line[1024];
    test_fmt(line, sizeof(line), "lsp fake %s --doc=%s", g_fake_path, env.doc);
    TEST_ASSERT(ex(&env, line) == STATUS_OK);
    TEST_ASSERT(lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(lsp_doc_state(cur_doc(&env)) == LSP_DOC_PENDING);
    wait_open(&env);
    TEST_ASSERT(server0_state(&env) == LSP_SRV_RUNNING);
    TEST_ASSERT(ex(&env, "lsp-info") == STATUS_OK);
    ByteBuffer* info_text = read_focused_buf(&env);
    ByteSlice report = byte_buffer_slice(info_text);
    TEST_ASSERT(!ws_buffer_dirty(env.fx.ws, fx_view(&env.fx)->buffer));
    TEST_ASSERT(slice_has(report, slice_from_cstr("focused document: ")));
    TEST_ASSERT(slice_has(report, slice_from_cstr("/a.fk")));
    TEST_ASSERT(slice_has(report, slice_from_cstr("symbol hover: supported")));
    TEST_ASSERT(slice_has(report, slice_from_cstr("inlay hints: server does not support")));
    byte_buffer_destroy(info_text);
    t_destroy(&env);
}

/**
 * verify negotiated inlay support is reported separately from display state.
 */
static void test_info_inlay_state(void) {
    T env = { 0 };
    t_init_with(&env, "", false);
    t_open(&env, "a.fk", "one\n");
    char line[1024];
    test_fmt(line, sizeof(line), "lsp fake %s --caps=hover,inlay --doc=%s", g_fake_path, env.doc);
    TEST_ASSERT(ex(&env, line) == STATUS_OK);
    wait_open(&env);
    TEST_ASSERT(ex(&env, "set noinlay_hints") == STATUS_OK);
    TEST_ASSERT(ex(&env, "lsp-info") == STATUS_OK);
    ByteBuffer* info_text = read_focused_buf(&env);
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
    t_destroy(&env);
}

/**
 * verify lsp-info reports when a configured document server is still starting.
 */
static void test_info_starting_srv(void) {
    T env = { 0 };
    t_init_with(&env, "", false);
    t_open(&env, "a.fk", "one\n");
    char line[1024];
    test_fmt(line, sizeof(line), "lsp fake %s --init-delay=1000", g_fake_path);
    TEST_ASSERT(ex(&env, line) == STATUS_OK);
    TEST_ASSERT(lsp_doc_server_slot(fx_slot(&env.fx)->lsp) != LSP_SERVERS_MAX);
    TEST_ASSERT(ex(&env, "lsp-info") == STATUS_OK);
    ByteBuffer* info_text = read_focused_buf(&env);
    TEST_ASSERT(slice_has(
        byte_buffer_slice(info_text), slice_from_cstr("configured, starting; capabilities pending")
    ));
    byte_buffer_destroy(info_text);
    t_destroy(&env);
}

/**
 * verify lsp-info reports when the focused document has no attached server.
 */
static void test_info_unattached_srv(void) {
    T env = { 0 };
    t_init_with(&env, "", false);
    t_open(&env, "a.fk", "plain\n");
    char line[1024];
    test_fmt(line, sizeof(line), "lsp fake %s", g_fake_path);
    TEST_ASSERT(ex(&env, line) == STATUS_OK);
    lsp_doc_clear_server(cur_doc(&env));
    TEST_ASSERT(ex(&env, "lsp-info") == STATUS_OK);
    ByteBuffer* info_text = read_focused_buf(&env);
    TEST_ASSERT(slice_has(
        byte_buffer_slice(info_text),
        slice_from_cstr("language server: configured, not attached or running")
    ));
    byte_buffer_destroy(info_text);
    t_destroy(&env);
}

/**
 * verify a document without a configured server reports no matching server.
 */
static void test_other_lang_ignored(void) {
    T env = { 0 };
    t_init(&env, "");
    t_open(&env, "a.txt", "plain\n");
    TEST_ASSERT(!lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(ex(&env, "lsp-info") == STATUS_OK);
    ByteBuffer* info_text = read_focused_buf(&env);
    TEST_ASSERT(
        slice_has(byte_buffer_slice(info_text), slice_from_cstr("no matching configured server"))
    );
    byte_buffer_destroy(info_text);
    t_destroy(&env);
}

/**
 * verify workspace root marker detection and server instance sharing.
 */
static void test_root_detection(void) {
    T env = { 0 };
    t_init_with(&env, "", false);
    char path[600];
    char cmd[900];
    test_fmt(
        cmd, sizeof(cmd),
        "mkdir -p '%s/proj/src' '%s/g/.git' '%s/g/x' '%s/n' && touch '%s/proj/Cargo.toml'", env.dir,
        env.dir, env.dir, env.dir, env.dir
    );
    TEST_ASSERT(system(cmd) == 0);
    TEST_ASSERT(ex(&env, "lsp_root fake Cargo.toml go.mod") == STATUS_OK);
    u32 cfg_idx = lsp_config_find(env.fx.ws->lsp, slice_from_cstr("fake"));
    TEST_ASSERT(cfg_idx != LSP_CONFIG_NONE);
    const LspConfig* cfg = lsp_config_at(env.fx.ws->lsp, cfg_idx);
    TEST_ASSERT(cfg != nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(1U << 14, &scratch) == STATUS_OK);
    ByteBuffer* root = nullptr;
    TEST_ASSERT(byte_buffer_create(test_allocator(), 0, &root) == STATUS_OK);
    test_fmt(path, sizeof(path), "%s/proj/src/a.fk", env.dir);
    TEST_ASSERT(lsp_find_root(scratch, slice_from_cstr(path), cfg, root) == STATUS_OK);
    test_fmt(cmd, sizeof(cmd), "%s/proj", env.dir);
    TEST_ASSERT(slice_eq(byte_buffer_slice(root), slice_from_cstr(cmd)));
    test_fmt(path, sizeof(path), "%s/g/x/b.fk", env.dir);
    TEST_ASSERT(lsp_find_root(scratch, slice_from_cstr(path), cfg, root) == STATUS_OK);
    test_fmt(cmd, sizeof(cmd), "%s/g", env.dir);
    TEST_ASSERT(slice_eq(byte_buffer_slice(root), slice_from_cstr(cmd)));
    test_fmt(path, sizeof(path), "%s/n/c.fk", env.dir);
    TEST_ASSERT(lsp_find_root(scratch, slice_from_cstr(path), cfg, root) == STATUS_OK);
    test_fmt(cmd, sizeof(cmd), "%s/n", env.dir);
    TEST_ASSERT(slice_eq(byte_buffer_slice(root), slice_from_cstr(cmd)));
    byte_buffer_destroy(root);
    arena_destroy(scratch);

    char line[1500];
    test_fmt(line, sizeof(line), "lsp fake %s", g_fake_path);
    TEST_ASSERT(ex(&env, line) == STATUS_OK);
    test_fmt(path, sizeof(path), "%s/proj/src/a.fk", env.dir);
    write_file(path, "x\n");
    ex_open(&env, path);
    test_fmt(path, sizeof(path), "%s/proj/src/b.fk", env.dir);
    write_file(path, "y\n");
    ex_open(&env, path);
    TEST_ASSERT(server_count(&env) == 1U);
    test_fmt(cmd, sizeof(cmd), "%s/proj", env.dir);
    LspServerInfo info = { 0 };
    TEST_ASSERT(server0_info(&env, &info));
    TEST_ASSERT(slice_eq(info.root, slice_from_cstr(cmd)));
    test_fmt(path, sizeof(path), "%s/n/c.fk", env.dir);
    write_file(path, "z\n");
    ex_open(&env, path);
    TEST_ASSERT(server_count(&env) == 2U);
    t_destroy(&env);
}

/**
 * verify initialize handshake, initialized notification, and didOpen payload.
 */
static void test_handshake_and_open(void) {
    T env = { 0 };
    t_init(&env, "--enc=utf-8");
    t_open(&env, "a.fk", "caf\xC3\xA9\n");
    wait_open(&env);
    LspServerInfo srv = { 0 };
    TEST_ASSERT(server0_info(&env, &srv));
    TEST_ASSERT(srv.enc == LSP_ENC_UTF8 && srv.sync == LSP_SYNC_INCREMENTAL);
    TEST_ASSERT(srv.save_notify && (srv.caps & LSP_CAP_HOVER) != 0);
    TEST_ASSERT(slice_eq(srv.name, slice_from_cstr("fake-lsp")));
    WAIT_UNTIL(&env, count_sub(env.log, "\n") >= 2U);
    TEST_ASSERT(line_has_both(env.log, "\"method\":\"initialize\"", "\"positionEncodings\""));
    TEST_ASSERT(line_has_both(env.log, "\"method\":\"initialize\"", "\"rootUri\":\"file://"));
    TEST_ASSERT(count_sub(env.log, "\"method\":\"initialized\"") == 1U);
    TEST_ASSERT(line_has_both(env.log, "\"method\":\"textDocument/didOpen\"", "\"version\":1"));
    TEST_ASSERT(line_has_both(env.log, "\"languageId\":\"fake\"", "caf\xC3\xA9"));
    TEST_ASSERT(lsp_doc_version(cur_doc(&env)) == 1U);
    t_destroy(&env);
}

/**
 * verify encoding defaults to utf-16 when omitted by the server.
 */
static void test_enc_default_utf16(void) {
    T env = { 0 };
    t_init(&env, "--enc=none --sync=full --sync-number");
    t_open(&env, "a.fk", "x\n");
    wait_open(&env);
    LspServerInfo srv = { 0 };
    TEST_ASSERT(server0_info(&env, &srv));
    TEST_ASSERT(srv.enc == LSP_ENC_UTF16 && srv.sync == LSP_SYNC_FULL);
    t_destroy(&env);
}

/**
 * feed a key sequence and wait until the server document matches the editor buffer.
 *
 * @param env test fixture state
 * @param script key sequence to send
 */
static void edit_and_check(T* env, const char* script) {
    keys(&env->fx, script);
    WAIT_UNTIL(env, doc_matches(env));
}

/**
 * run a scripted sequence of edits and verify document synchronization.
 *
 * @param flags fake server command-line flags
 * @param initial starting document text
 */
static void run_sync_script(const char* flags, const char* initial) {
    T env = { 0 };
    t_init(&env, flags);
    t_open(&env, "a.fk", initial);
    wait_open(&env);
    edit_and_check(&env, "ihello \xF0\x9F\x98\x80 world<Esc>");
    edit_and_check(&env, "i<CR>second line<CR><Esc>");
    edit_and_check(&env, "x");
    edit_and_check(&env, "d");
    edit_and_check(&env, "u");
    edit_and_check(&env, "u");
    edit_and_check(&env, "U");
    edit_and_check(&env, "%d");
    edit_and_check(&env, "u");
    edit_and_check(&env, "gg");
    edit_and_check(&env, "Cixyz<Esc>");
    edit_and_check(&env, "u");
    edit_and_check(&env, "uuuu");
    edit_and_check(&env, "UUU");
    u64 changes = count_sub(env.log, "\"method\":\"textDocument/didChange\"");
    if (strstr(flags, "--sync=none") != nullptr) {
        TEST_ASSERT(changes == 0);
    } else {
        TEST_ASSERT(changes + 1U == lsp_doc_version(cur_doc(&env)));
    }
    t_destroy(&env);
}

/**
 * verify incremental sync with utf-16 positions.
 */
static void test_sync_utf16_incremental(void) {
    run_sync_script("--enc=utf-16", "a\xC3\xA9\xF0\x9F\x98\x80z\nline two\n");
}

/**
 * verify incremental sync with utf-8 positions.
 */
static void test_sync_utf8_incremental(void) {
    run_sync_script("--enc=utf-8", "a\xC3\xA9\xF0\x9F\x98\x80z\nline two\n");
}

/**
 * verify full document sync mode.
 */
static void test_sync_full(void) {
    run_sync_script("--sync=full --sync-number", "full\nsync\n");
}

/**
 * verify incremental sync across crlf line endings.
 */
static void test_sync_crlf_document(void) {
    run_sync_script("--enc=utf-16", "one\r\ntwo\r\nthree");
}

/**
 * verify sync=none omits didChange notifications.
 */
static void test_sync_none_silent(void) {
    T env = { 0 };
    t_init(&env, "--sync=none");
    t_open(&env, "a.fk", "abc\n");
    wait_open(&env);
    keys(&env.fx, "ixyz<Esc>");
    for (u32 index = 0; index < 10U; index += 1U) {
        pump(&env);
    }
    TEST_ASSERT(count_sub(env.log, "didChange") == 0);
    t_destroy(&env);
}

/**
 * advance a xorshift64 pseudo-random generator state.
 *
 * @param state generator state updated in place
 * @return next pseudo-random value
 */
static u64 rng_next(u64* state) {
    u64 value = *state;
    value ^= value << 13;
    value ^= value >> 7;
    value ^= value << 17;
    *state = value;
    return value;
}

/**
 * run randomized edit sequences and confirm the server mirror converges.
 *
 * @param flags fake server command-line flags
 * @param seed initial generator seed
 */
static void run_random_edits(const char* flags, u64 seed) {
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
    T env = { 0 };
    t_init(&env, flags);
    t_open(&env, "a.fk", "alpha beta\ngamma \xF0\x9F\x98\x80 delta\n\nepsilon\n");
    wait_open(&env);
    u64 rng = seed;
    for (u32 index = 0; index < RANDOM_OPS; index += 1U) {
        const char* op = OPS[rng_next(&rng) % (sizeof(OPS) / sizeof(OPS[0]))];
        keys(&env.fx, op);
        if (rng_next(&rng) % 4U == 0) {
            WAIT_UNTIL(&env, doc_matches(&env));
        }
    }
    WAIT_UNTIL(&env, doc_matches(&env));
    TEST_ASSERT(
        count_sub(env.log, "\"method\":\"textDocument/didChange\"") + 1U
        == lsp_doc_version(cur_doc(&env))
    );
    t_destroy(&env);
}

/**
 * verify randomized edits converge under utf-16 incremental sync.
 */
static void test_random_edits_utf16(void) {
    run_random_edits("--enc=utf-16", 0x1234567ULL);
}

/**
 * verify randomized edits converge under utf-8 incremental sync.
 */
static void test_random_edits_utf8(void) {
    run_random_edits("--enc=utf-8", 0xABCDEF1ULL);
}

/**
 * verify randomized edits converge under full document sync.
 */
static void test_random_edits_full(void) {
    run_random_edits("--sync=full", 0x7777ULL);
}

/**
 * verify didSave and didClose notifications are emitted on write and buffer delete.
 */
static void test_save_and_close(void) {
    T env = { 0 };
    t_init(&env, "");
    t_open(&env, "a.fk", "save me\n");
    wait_open(&env);
    keys(&env.fx, "ix<Esc>");
    TEST_ASSERT(ex(&env, "w") == STATUS_OK);
    WAIT_UNTIL(&env, count_sub(env.log, "\"method\":\"textDocument/didSave\"") == 1U);
    TEST_ASSERT(ex(&env, "bd") == STATUS_OK);
    WAIT_UNTIL(&env, count_sub(env.log, "\"method\":\"textDocument/didClose\"") == 1U);
    t_destroy(&env);
}

static const char* const DIAG_TEXT = "let x = 1;\nlet y = \"\xF0\x9F\x98\x80\" + z;\n";

/**
 * send a control script and wait until the fake server consumes it.
 *
 * @param env test fixture state
 * @param script control script text
 */
static void publish(T* env, const char* script) {
    ctl(env, script);
    WAIT_UNTIL(env, access(env->ctl, F_OK) != 0);
}

/**
 * verify diagnostic rendering, gutter markers, and navigation motions.
 *
 * @param env test fixture state
 */
static void verify_diag_nav(T* env) {
    FX_SET(&env->fx, 0, pt(0));
    fx_render(&env->fx);
    TEST_ASSERT(fx_status_contains(&env->fx, "E1 W1"));
    TEST_ASSERT(fx_cell_is(&env->fx, 0, 3, "E"));
    TEST_ASSERT(fx_cell_is(&env->fx, 1, 3, "W"));
    TEST_ASSERT((cell_grid_at(env->fx.grid, 0, 8)->attrs & CELL_ATTR_UNDERLINE) != 0);
    TEST_ASSERT((cell_grid_at(env->fx.grid, 0, 9)->attrs & CELL_ATTR_UNDERLINE) == 0);
    FX_SET(&env->fx, 0, pt(4));
    fx_render(&env->fx);
    TEST_ASSERT(fx_status_contains(&env->fx, "unused x"));
    keys(&env->fx, "gn");
    TEST_ASSERT(sel_set_primary(fx_view(&env->fx)->sel).head == 28U);
    keys(&env->fx, "gn");
    TEST_ASSERT(sel_set_primary(fx_view(&env->fx)->sel).head == 4U);
    keys(&env->fx, "gp");
    TEST_ASSERT(sel_set_primary(fx_view(&env->fx)->sel).head == 28U);
    keys(&env->fx, "]d");
    TEST_ASSERT(sel_set_primary(fx_view(&env->fx)->sel).head == 4U);
    keys(&env->fx, "[d");
    TEST_ASSERT(sel_set_primary(fx_view(&env->fx)->sel).head == 28U);
}

/**
 * verify diagnostic remapping, stale-version filtering, and picker navigation.
 *
 * @param env test fixture state
 */
static void verify_diag_picker(T* env) {
    FX_SET(&env->fx, 0, pt(0));
    keys(&env->fx, "iAB<Esc>");
    const LspDiag* items = lsp_diags_items(lsp_doc_diags(cur_doc(env)));
    TEST_ASSERT(items[0].start == 6U && items[1].start == 30U);
    keys(&env->fx, "u");
    items = lsp_diags_items(lsp_doc_diags(cur_doc(env)));
    TEST_ASSERT(items[0].start == 4U && items[1].start == 28U);
    WAIT_UNTIL(env, doc_matches(env));
    u32 stale = lsp_doc_version(cur_doc(env)) - 1U;
    char stale_script[256];
    test_fmt(stale_script, sizeof(stale_script), "publish %u\n", stale);
    publish(env, stale_script);
    for (u32 index = 0; index < 6U; index += 1U) {
        pump(env);
    }
    TEST_ASSERT(lsp_diags_count(lsp_doc_diags(cur_doc(env))) == 2U);
    publish(env, "publish cur\n");
    WAIT_UNTIL(env, lsp_diags_count(lsp_doc_diags(cur_doc(env))) == 0);
    publish(env, "diag 0 0 0 3 3 info only\npublish none\n");
    WAIT_UNTIL(env, lsp_diags_count(lsp_doc_diags(cur_doc(env))) == 1U);
    TEST_ASSERT(lsp_diags_items(lsp_doc_diags(cur_doc(env)))[0].severity == LSP_SEV_INFO);
    keys(&env->fx, " d");
    TEST_ASSERT(
        env->fx.ws->modal.mode == MODE_PICKER && env->fx.ws->picker.kind == PICKER_DIAGNOSTICS
    );
    TEST_ASSERT(picker_item_count(&env->fx.ws->picker) == 1U);
    keys(&env->fx, "<CR>");
    TEST_ASSERT(env->fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(sel_set_primary(fx_view(&env->fx)->sel).head == 0);
}

/**
 * exercise diagnostics end-to-end under the requested position encoding.
 *
 * @param enc encoding name flag value
 * @param z_col_start start column string for z token
 * @param z_col_end end column string for z token
 */
static void diag_case(const char* enc, const char* z_col_start, const char* z_col_end) {
    T env = { 0 };
    char flags[64];
    test_fmt(flags, sizeof(flags), "--enc=%s", enc);
    t_init(&env, flags);
    t_open(&env, "a.fk", DIAG_TEXT);
    wait_open(&env);
    fx_view(&env.fx)->cfg.show_line_numbers = true;
    char script[512];
    test_fmt(
        script, sizeof(script),
        "diag 0 4 0 5 1 unused x\ndiag 1 %s 1 %s 2 undefined z\npublish cur\n", z_col_start,
        z_col_end
    );
    publish(&env, script);
    WAIT_UNTIL(&env, lsp_diags_count(lsp_doc_diags(cur_doc(&env))) == 2U);
    const LspDiag* items = lsp_diags_items(lsp_doc_diags(cur_doc(&env)));
    TEST_ASSERT(items[0].start == 4U && items[0].end == 5U && items[0].severity == LSP_SEV_ERROR);
    TEST_ASSERT(items[1].start == 28U && items[1].end == 29U);
    TEST_ASSERT(items[1].severity == LSP_SEV_WARNING);
    TEST_ASSERT(slice_eq(
        lsp_diag_message(lsp_doc_diags(cur_doc(&env)), &items[1]), slice_from_cstr("undefined z")
    ));
    verify_diag_nav(&env);
    verify_diag_picker(&env);
    t_destroy(&env);
}

/**
 * verify diagnostics handling under utf-16 encoding.
 */
static void test_diagnostics_utf16(void) {
    diag_case("utf-16", "15", "16");
}

/**
 * verify diagnostics handling under utf-8 encoding.
 */
static void test_diagnostics_utf8(void) {
    diag_case("utf-8", "17", "18");
}

/**
 * verify out-of-range diagnostic coordinates are clamped safely.
 */
static void test_diag_range_checks(void) {
    T env = { 0 };
    t_init(&env, "");
    t_open(&env, "a.fk", "short\n");
    wait_open(&env);
    publish(&env, "diag 0 2 0 99 1 past the end\ndiag 99 0 99 5 2 far away\npublish cur\n");
    WAIT_UNTIL(&env, lsp_diags_count(lsp_doc_diags(cur_doc(&env))) >= 1U);
    const LspDiag* items = lsp_diags_items(lsp_doc_diags(cur_doc(&env)));
    for (u64 index = 0; index < lsp_diags_count(lsp_doc_diags(cur_doc(&env))); index += 1U) {
        TEST_ASSERT(items[index].start <= 6U && items[index].end <= 6U);
    }
    t_destroy(&env);
}

/**
 * verify server-initiated requests receive valid json-rpc responses.
 */
static void test_server_requests_ok(void) {
    T env = { 0 };
    t_init(&env, "");
    t_open(&env, "a.fk", "x\n");
    wait_open(&env);
    publish(
        &env,
        "request workspace/configuration {\"items\":[{\"section\":\"a\"},{\"section\":\"b\"}]}\n"
    );
    WAIT_UNTIL(&env, line_has_both(env.log, "\"id\":\"s1\"", "\"result\":[null,null]"));
    publish(&env, "request window/workDoneProgress/create {\"token\":1}\n");
    WAIT_UNTIL(&env, line_has_both(env.log, "\"id\":\"s1\"", "\"result\":null"));
    publish(&env, "request custom/unknown {}\n");
    WAIT_UNTIL(&env, line_has_both(env.log, "\"id\":\"s1\"", "\"code\":-32601"));
    publish(&env, "request client/registerCapability {\"registrations\":[]}\n");
    WAIT_UNTIL(&env, count_sub(env.log, "\"id\":\"s1\"") == 4U);
    TEST_ASSERT(server0_state(&env) == LSP_SRV_RUNNING);
    t_destroy(&env);
}

/**
 * verify split and coalesced wire frames decode correctly during live operation.
 */
static void test_split_coalesced_io(void) {
    T env = { 0 };
    t_init(&env, "");
    t_open(&env, "a.fk", "abcdef\n");
    wait_open(&env);
    publish(&env, "split\ndiag 0 0 0 2 1 split frame\npublish cur\n");
    WAIT_UNTIL(&env, lsp_diags_count(lsp_doc_diags(cur_doc(&env))) == 1U);
    publish(
        &env, "coalesce\ndiag 0 1 0 3 2 first\npublish cur\n"
              "diag 0 2 0 4 1 second\ndiag 0 4 0 5 3 third\npublish cur\n"
    );
    WAIT_UNTIL(&env, lsp_diags_count(lsp_doc_diags(cur_doc(&env))) == 2U);
    TEST_ASSERT(server0_state(&env) == LSP_SRV_RUNNING);
    t_destroy(&env);
}

/**
 * verify a slow initialize handshake does not block editing or poll handling.
 */
static void test_delayed_handshake(void) {
    T env = { 0 };
    t_init(&env, "--init-delay=300");
    t_open(&env, "a.fk", "early\n");
    TEST_ASSERT(server0_state(&env) == LSP_SRV_STARTING);
    keys(&env.fx, "ityped before ready <Esc>");
    u64 worst = 0;
    while (server0_state(&env) != LSP_SRV_RUNNING) {
        u64 start = fs_monotonic_ns();
        bool changed = false;
        TEST_ASSERT(lsp_handle_poll(env.fx.ws->lsp, &changed) == STATUS_OK);
        u64 elapsed = fs_monotonic_ns() - start;
        if (elapsed > worst) {
            worst = elapsed;
        }
        pump(&env);
    }
    TEST_ASSERT(worst < 100U * NS_PER_MS_T);
    wait_open(&env);
    TEST_ASSERT(line_has_both(env.log, "didOpen", "typed before ready"));
    t_destroy(&env);
}

/**
 * verify crash cleanup, manual restart, and explicit stop behavior.
 */
static void test_crash_then_restart(void) {
    T env = { 0 };
    t_init(&env, "");
    t_open(&env, "a.fk", "crashy\n");
    wait_open(&env);
    publish(&env, "diag 0 0 0 2 1 boom\npublish cur\n");
    WAIT_UNTIL(&env, lsp_diags_count(lsp_doc_diags(cur_doc(&env))) == 1U);
    u32 before = lsp_doc_version(cur_doc(&env));
    publish(&env, "crash\n");
    WAIT_UNTIL(&env, !lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(message_has(&env, "server exited"));
    TEST_ASSERT(lsp_doc_state(cur_doc(&env)) == LSP_DOC_NONE);
    TEST_ASSERT(lsp_diags_count(lsp_doc_diags(cur_doc(&env))) == 0);
    LspConfigInfo cfg_info = { 0 };
    TEST_ASSERT(lsp_config_info(env.fx.ws->lsp, 0, &cfg_info));
    TEST_ASSERT(cfg_info.crashes == 1U);
    keys(&env.fx, "iz<Esc>");
    for (u32 index = 0; index < 4U; index += 1U) {
        pump(&env);
    }
    TEST_ASSERT(!lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(ex(&env, "lsp-restart") == STATUS_OK);
    TEST_ASSERT(lsp_has_servers(env.fx.ws->lsp));
    wait_open(&env);
    TEST_ASSERT(lsp_doc_version(cur_doc(&env)) > before);
    TEST_ASSERT(lsp_config_info(env.fx.ws->lsp, 0, &cfg_info));
    TEST_ASSERT(cfg_info.crashes == 0);
    TEST_ASSERT(ex(&env, "lsp-stop") == STATUS_OK);
    WAIT_UNTIL(&env, !lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(lsp_doc_state(cur_doc(&env)) == LSP_DOC_NONE);
    keys(&env.fx, "iy<Esc>");
    for (u32 index = 0; index < 4U; index += 1U) {
        pump(&env);
    }
    TEST_ASSERT(!lsp_has_servers(env.fx.ws->lsp));
    t_destroy(&env);
}

/**
 * verify missing server executable exits cleanly and notifies the user.
 */
static void test_missing_server_binary(void) {
    T env = { 0 };
    t_init_with(&env, "", false);
    t_open(&env, "a.fk", "x\n");
    TEST_ASSERT(ex(&env, "lsp fake /nonexistent/novus-no-such-server") == STATUS_OK);
    WAIT_UNTIL(&env, !lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(message_has(&env, "server exited"));
    t_destroy(&env);
}

/**
 * verify shutdown sends shutdown and exit requests and reaps the child promptly.
 */
static void test_shutdown_is_graceful(void) {
    T env = { 0 };
    t_init(&env, "");
    t_open(&env, "a.fk", "bye\n");
    wait_open(&env);
    i32 pid = lsp_server_pid(env.fx.ws->lsp, 0);
    u64 start = fs_monotonic_ns();
    lsp_shutdown_all(env.fx.ws->lsp, 2000);
    TEST_ASSERT(fs_monotonic_ns() - start < 1500U * NS_PER_MS_T);
    TEST_ASSERT(!lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(count_sub(env.log, "\"method\":\"shutdown\"") == 1U);
    TEST_ASSERT(count_sub(env.log, "\"method\":\"exit\"") == 1U);
    TEST_ASSERT(kill(static_cast(pid_t, pid), 0) != 0);
    t_destroy(&env);
}

/**
 * verify shutdown terminates an unresponsive server within the timeout window.
 */
static void test_shutdown_is_bounded(void) {
    T env = { 0 };
    t_init(&env, "--ignore-shutdown");
    t_open(&env, "a.fk", "stuck\n");
    wait_open(&env);
    i32 pid = lsp_server_pid(env.fx.ws->lsp, 0);
    u64 start = fs_monotonic_ns();
    lsp_shutdown_all(env.fx.ws->lsp, 300);
    u64 took = fs_monotonic_ns() - start;
    TEST_ASSERT(took < 1500U * NS_PER_MS_T);
    TEST_ASSERT(took >= 250U * NS_PER_MS_T);
    TEST_ASSERT(!lsp_has_servers(env.fx.ws->lsp));
    TEST_ASSERT(kill(static_cast(pid_t, pid), 0) != 0);
    t_destroy(&env);
}

static const TestCase CASES[] = {
    { "config_and_lazy_start", test_config_lazy_start },
    { "info_reports_inlay_display_state", test_info_inlay_state },
    { "info_reports_starting_server", test_info_starting_srv },
    { "info_reports_configured_unattached_server", test_info_unattached_srv },
    { "other_language_is_ignored", test_other_lang_ignored },
    { "root_detection", test_root_detection },
    { "handshake_and_open", test_handshake_and_open },
    { "encoding_defaults_to_utf16", test_enc_default_utf16 },
    { "sync_utf16_incremental", test_sync_utf16_incremental },
    { "sync_utf8_incremental", test_sync_utf8_incremental },
    { "sync_full", test_sync_full },
    { "sync_crlf_document", test_sync_crlf_document },
    { "sync_none_sends_no_changes", test_sync_none_silent },
    { "random_edits_utf16", test_random_edits_utf16 },
    { "random_edits_utf8", test_random_edits_utf8 },
    { "random_edits_full", test_random_edits_full },
    { "save_and_close", test_save_and_close },
    { "diagnostics_utf16", test_diagnostics_utf16 },
    { "diagnostics_utf8", test_diagnostics_utf8 },
    { "diagnostics_range_checks", test_diag_range_checks },
    { "server_requests_are_answered", test_server_requests_ok },
    { "split_and_coalesced_frames", test_split_coalesced_io },
    { "delayed_handshake_stays_responsive", test_delayed_handshake },
    { "crash_then_restart", test_crash_then_restart },
    { "missing_server_binary", test_missing_server_binary },
    { "shutdown_is_graceful", test_shutdown_is_graceful },
    { "shutdown_is_bounded_without_answer", test_shutdown_is_bounded },
};

/**
 * resolve the fake lsp binary path and run all lsp integration tests.
 *
 * @param argc argument count
 * @param argv argument vector carrying the fake lsp binary path at index 1
 * @return zero on success or two when the fake lsp path argument is missing
 */
int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: test_lsp <fake_lsp>\n");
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
