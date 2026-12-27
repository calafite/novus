/*
 * author: Walter Linhares
 * created: 2026-12-07
 * modified: 2026-12-27
 */
#include "editor/grammar_install.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/grammar_cmd.h"
#include "editor/msgbuf.h"
#include "editor/picker.h"
#include "editor/workspace.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t GINST_STDERR_CAP = 16384;
constexpr uint64_t GINST_DRAIN_CHUNK = 4096;

void ginst_init(GrammarInstall* gi) {
    assert(gi != nullptr);
    *gi = (GrammarInstall){
        .proc = nullptr,
    };
    heap_buf_init(&gi->config_dir);
    heap_buf_init(&gi->err);
}

static void reset_active(GrammarInstall* gi) {
    process_destroy(gi->proc);
    gi->proc = nullptr;
    gi->active = false;
    gi->spec = (GrammarSpec){ 0 };
    gi->config_dir.len = 0;
    gi->err.len = 0;
}

void ginst_destroy(GrammarInstall* gi) {
    assert(gi != nullptr);
    reset_active(gi);
    heap_buf_destroy(&gi->config_dir);
    heap_buf_destroy(&gi->err);
}

void ginst_cancel(Workspace* ws) {
    assert(ws != nullptr);
    reset_active(&ws->ginst);
}

bool ginst_has_active(const Workspace* ws) {
    assert(ws != nullptr);
    return ws->ginst.active;
}

uint32_t ginst_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap) {
    assert(ws != nullptr);
    const GrammarInstall* gi = &ws->ginst;
    if (!gi->active) {
        return 0;
    }
    uint32_t n = 0;
    constexpr ProcStream STREAMS[2] = { PROC_STDOUT, PROC_STDERR };
    for (uint32_t i = 0; i < 2U && n < cap; i += 1U) {
        int32_t fd = process_stream_fd(gi->proc, STREAMS[i]);
        if (fd >= 0) {
            out[n] = (PollEntry){
                .fd = fd,
                .events = PROC_POLL_IN,
                .revents = 0,
                .tag = (uint32_t)STREAMS[i],
            };
            n += 1U;
        }
    }
    return n;
}

int32_t ginst_poll_timeout_ms(const Workspace* ws) {
    assert(ws != nullptr);
    return ws->ginst.active ? GINST_REAP_POLL_MS : -1;
}

static ExecStatus append_cstr(HeapBuf* out, const char* text) {
    ByteSlice s = slice_from_cstr(text);
    return heap_buf_append(out, s.ptr, s.len);
}

static ExecStatus append_quoted(HeapBuf* out, ByteSlice text) {
    ExecStatus st = heap_buf_append(out, "'", 1);
    for (uint64_t i = 0; st == STATUS_OK && i < text.len; i += 1U) {
        if (text.ptr[i] == '\'') {
            st = heap_buf_append(out, "'\\''", 4);
        } else {
            st = heap_buf_append(out, &text.ptr[i], 1);
        }
    }
    return st == STATUS_OK ? heap_buf_append(out, "'", 1) : st;
}

static ExecStatus append_var(HeapBuf* out, const char* name, ByteSlice val) {
    ExecStatus st = append_cstr(out, name);
    if (st == STATUS_OK) {
        st = heap_buf_append(out, "=", 1);
    }
    if (st == STATUS_OK) {
        st = append_quoted(out, val);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(out, "\n", 1);
    }
    return st;
}

static ExecStatus build_install_script(
    const GrammarSpec* spec,
    ByteSlice cfg_no_slash,
    HeapBuf* cmd
) {
    ByteSlice url = slice_from_cstr(spec->url);
    ByteSlice file_scheme = slice_from_cstr("file://");
    bool is_local = slice_starts_with(url, file_scheme);
    const char* hl_rel = spec->highlights_rel != nullptr ? spec->highlights_rel : "";

    ExecStatus st = append_cstr(cmd, "set -eu\n");
    if (st == STATUS_OK) {
        st = append_var(cmd, "name", slice_from_cstr(spec->name));
    }
    if (st == STATUS_OK) {
        st = append_var(cmd, "sha256", slice_from_cstr(spec->sha256));
    }
    if (st == STATUS_OK) {
        st = append_var(cmd, "src_dir", slice_from_cstr(spec->src_dir));
    }
    if (st == STATUS_OK) {
        st = append_var(cmd, "hl_rel", slice_from_cstr(hl_rel));
    }
    if (st == STATUS_OK) {
        st = append_var(cmd, "cfg", cfg_no_slash);
    }
    if (st == STATUS_OK) {
        st = append_var(
            cmd, is_local ? "src_file" : "url", is_local ? slice_drop(url, file_scheme.len) : url
        );
    }
    if (st == STATUS_OK) {
        st = append_cstr(
            cmd, "tmp=$(mktemp -d)\n"
                 "trap 'rm -rf \"$tmp\"' EXIT\n"
        );
    }
    if (st == STATUS_OK) {
        if (is_local) {
            st = append_cstr(cmd, "cp -- \"$src_file\" \"$tmp/src.tar.gz\"\n");
        } else {
            st = append_cstr(
                cmd, "if command -v curl >/dev/null 2>&1; then\n"
                     "  curl -fsSL \"$url\" -o \"$tmp/src.tar.gz\"\n"
                     "elif command -v wget >/dev/null 2>&1; then\n"
                     "  wget -qO \"$tmp/src.tar.gz\" \"$url\"\n"
                     "else\n"
                     "  printf '%s\\n' 'neither curl nor wget found' >&2\n"
                     "  exit 1\n"
                     "fi\n"
            );
        }
    }
    if (st == STATUS_OK) {
        st = append_cstr(
            cmd, "if command -v sha256sum >/dev/null 2>&1; then\n"
                 "  got=$(sha256sum \"$tmp/src.tar.gz\" | awk '{print $1}')\n"
                 "elif command -v shasum >/dev/null 2>&1; then\n"
                 "  got=$(shasum -a 256 \"$tmp/src.tar.gz\" | awk '{print $1}')\n"
                 "elif command -v openssl >/dev/null 2>&1; then\n"
                 "  got=$(openssl dgst -sha256 \"$tmp/src.tar.gz\" | awk '{print $NF}')\n"
                 "else\n"
                 "  printf '%s\\n' 'no sha256 tool found' >&2\n"
                 "  exit 1\n"
                 "fi\n"
                 "got=$(printf '%s' \"$got\" | tr 'A-F' 'a-f')\n"
                 "if [ \"$got\" != \"$sha256\" ]; then\n"
                 "  printf '%s\\n' 'checksum mismatch' >&2\n"
                 "  exit 1\n"
                 "fi\n"
                 "mkdir -p \"$tmp/extract\"\n"
                 "tar -xzf \"$tmp/src.tar.gz\" -C \"$tmp/extract\"\n"
                 "root=\n"
                 "if [ -f \"$tmp/extract/$src_dir/parser.c\" ]; then\n"
                 "  root=\"$tmp/extract\"\n"
                 "else\n"
                 "  for d in \"$tmp/extract\"/*; do\n"
                 "    if [ -d \"$d\" ]; then\n"
                 "      root=\"$d\"\n"
                 "      break\n"
                 "    fi\n"
                 "  done\n"
                 "fi\n"
                 "if [ -z \"$root\" ]; then\n"
                 "  printf '%s\\n' 'archive has no root directory' >&2\n"
                 "  exit 1\n"
                 "fi\n"
        );
    }
    if (st == STATUS_OK) {
        st = append_cstr(
            cmd, "${CC:-cc} -shared -fPIC -O2 -I\"$root/$src_dir\" -o \"$tmp/out.so\" "
                 "\"$root/$src_dir/parser.c\""
        );
    }
    if (st == STATUS_OK && spec->has_scanner) {
        st = append_cstr(cmd, " \"$root/$src_dir/scanner.c\"");
    }
    if (st == STATUS_OK) {
        st = append_cstr(
            cmd, "\n"
                 "mkdir -p \"$cfg/grammars\" \"$cfg/queries/$name\"\n"
                 "cp \"$tmp/out.so\" \"$cfg/grammars/.$name.so.$$\"\n"
                 "mv -f \"$cfg/grammars/.$name.so.$$\" \"$cfg/grammars/$name.so\"\n"
        );
    }
    if (st == STATUS_OK && hl_rel[0] != '\0') {
        st = append_cstr(
            cmd, "cp \"$root/$hl_rel\" \"$cfg/queries/$name/.highlights.scm.$$\"\n"
                 "mv -f \"$cfg/queries/$name/.highlights.scm.$$\" "
                 "\"$cfg/queries/$name/highlights.scm\"\n"
        );
    }
    return st;
}

[[nodiscard]] ExecStatus ginst_start_spec(
    Workspace* ws,
    const GrammarSpec* spec,
    ByteSlice config_dir
) {
    assert(ws != nullptr);
    assert(spec != nullptr);
    if (!grammar_supported()) {
        ws_set_error(ws, "tree-sitter support not built");
        return STATUS_ERR_INVALID;
    }
    GrammarInstall* gi = &ws->ginst;
    if (gi->active) {
        ws_set_error(ws, "grammar install already running");
        return STATUS_ERR_INVALID;
    }
    if (config_dir.len == 0) {
        ws_set_error(ws, "cannot determine config dir: HOME is not set");
        return STATUS_ERR_INVALID;
    }

    gi->config_dir.len = 0;
    gi->err.len = 0;
    ExecStatus st = heap_buf_append(&gi->config_dir, config_dir.ptr, config_dir.len);
    if (st == STATUS_OK && gi->config_dir.data[gi->config_dir.len - 1U] != '/') {
        st = heap_buf_append(&gi->config_dir, "/", 1);
    }
    if (st != STATUS_OK) {
        gi->config_dir.len = 0;
        return st;
    }

    uint64_t cfg_len = gi->config_dir.len;
    if (cfg_len > 1U && gi->config_dir.data[cfg_len - 1U] == '/') {
        cfg_len -= 1U;
    }
    ByteSlice cfg_no_slash = slice_from_parts(gi->config_dir.data, cfg_len);

    HeapBuf cmd = { 0 };
    heap_buf_init(&cmd);
    st = build_install_script(spec, cfg_no_slash, &cmd);
    if (st == STATUS_OK) {
        st = process_spawn(allocator_heap(), slice_from_parts(cmd.data, cmd.len), &gi->proc);
        if (st != STATUS_OK && st != STATUS_ERR_OOM) {
            ws_set_error(ws, "grammar-install: failed to start installer");
            st = STATUS_ERR_INVALID;
        }
    }
    heap_buf_destroy(&cmd);
    if (st != STATUS_OK) {
        gi->config_dir.len = 0;
        return st;
    }

    process_close_stream(gi->proc, PROC_STDIN);
    gi->spec = *spec;
    gi->active = true;
    return STATUS_OK;
}

static void list_known_grammars(Workspace* ws) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("known grammars: "));
    uint32_t count = grammar_catalog_count();
    for (uint32_t i = 0; i < count; i += 1U) {
        if (i > 0) {
            msgbuf_append(&msg, slice_from_cstr(", "));
        }
        msgbuf_append(&msg, slice_from_cstr(grammar_catalog_at(i)->name));
    }
    msgbuf_publish(ws, &msg);
}

[[nodiscard]] ExecStatus ginst_command(
    Workspace* ws,
    Arena* scratch,
    const ByteSlice* args,
    uint32_t argc
) {
    assert(ws != nullptr);
    if (argc == 0) {
        if (!grammar_supported()) {
            list_known_grammars(ws);
            return STATUS_OK;
        }
        return picker_open_grammars(ws, scratch);
    }
    if (argc != 1U) {
        ws_set_error(ws, "usage: :grammar-install [lang]");
        return STATUS_ERR_INVALID;
    }
    if (!grammar_supported()) {
        ws_set_error(ws, "tree-sitter support not built");
        return STATUS_ERR_INVALID;
    }
    if (ginst_has_active(ws)) {
        ws_set_error(ws, "grammar install already running");
        return STATUS_ERR_INVALID;
    }
    const GrammarSpec* spec = grammar_catalog_find(args[0]);
    if (spec == nullptr) {
        ws_set_error(ws, "unknown grammar: run :grammar-install to list known grammars");
        return STATUS_ERR_INVALID;
    }
    HeapBuf cfg_dir = { 0 };
    heap_buf_init(&cfg_dir);
    ExecStatus st = fs_config_dir(&cfg_dir);
    if (st == STATUS_ERR_NOT_FOUND) {
        heap_buf_destroy(&cfg_dir);
        ws_set_error(ws, "cannot determine config dir: HOME is not set");
        return STATUS_ERR_INVALID;
    }
    if (st == STATUS_OK) {
        st = ginst_start_spec(ws, spec, slice_from_parts(cfg_dir.data, cfg_dir.len));
    }
    heap_buf_destroy(&cfg_dir);
    return st;
}

static void drain_stdout(ChildProcess* proc) {
    uint8_t chunk[GINST_DRAIN_CHUNK];
    for (;;) {
        ProcIo io = process_read(proc, PROC_STDOUT, chunk, sizeof(chunk));
        switch (io.status) {
        case PROC_IO_OK:
            break;
        case PROC_IO_AGAIN:
            return;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            process_close_stream(proc, PROC_STDOUT);
            return;
        }
    }
}

static ExecStatus append_stderr(HeapBuf* err, const uint8_t* data, uint64_t len) {
    if (len >= GINST_STDERR_CAP) {
        err->len = 0;
        return heap_buf_append(err, data + (len - GINST_STDERR_CAP), GINST_STDERR_CAP);
    }
    if (err->len + len > GINST_STDERR_CAP) {
        uint64_t drop = err->len + len - GINST_STDERR_CAP;
        core_memmove(err->data, err->data + drop, err->len - drop);
        err->len -= drop;
    }
    return heap_buf_append(err, data, len);
}

static ExecStatus drain_stderr(ChildProcess* proc, HeapBuf* err) {
    uint8_t chunk[GINST_DRAIN_CHUNK];
    for (;;) {
        ProcIo io = process_read(proc, PROC_STDERR, chunk, sizeof(chunk));
        switch (io.status) {
        case PROC_IO_OK: {
            ExecStatus st = append_stderr(err, chunk, io.count);
            if (st != STATUS_OK) {
                return st;
            }
            break;
        }
        case PROC_IO_AGAIN:
            return STATUS_OK;
        case PROC_IO_CLOSED:
        case PROC_IO_ERROR:
            process_close_stream(proc, PROC_STDERR);
            return STATUS_OK;
        }
    }
}

static bool is_blank_byte(uint8_t ch) {
    return ch == '\n' || ch == '\r' || ch == ' ' || ch == '\t';
}

static ByteSlice last_nonempty_line(const HeapBuf* err, uint8_t* scratch, uint64_t cap) {
    uint64_t end = err->len;
    while (end > 0) {
        while (end > 0 && is_blank_byte(err->data[end - 1U])) {
            end -= 1U;
        }
        if (end == 0) {
            break;
        }
        uint64_t start = end;
        while (start > 0 && err->data[start - 1U] != '\n') {
            start -= 1U;
        }
        while (start < end && is_blank_byte(err->data[start])) {
            start += 1U;
        }
        if (start < end) {
            uint64_t len = min_u64(end - start, cap);
            for (uint64_t i = 0; i < len; i += 1U) {
                uint8_t ch = err->data[start + i];
                scratch[i] = ch < 0x20U || ch == 0x7FU ? (uint8_t)' ' : ch;
            }
            return slice_from_parts(scratch, len);
        }
    }
    return slice_from_cstr("install failed");
}

static void publish_install_error(Workspace* ws, ByteSlice name, const HeapBuf* err) {
    uint8_t line_buf[EDITOR_MESSAGE_CAP];
    ByteSlice line = last_nonempty_line(err, line_buf, sizeof(line_buf));
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("grammar-install "));
    msgbuf_append(&msg, name);
    msgbuf_append(&msg, slice_from_cstr(": "));
    msgbuf_append(&msg, line);
    ws_set_error_bytes(ws, slice_from_parts(msg.data, msg.len));
}

static void publish_installed(Workspace* ws, ByteSlice name, bool already_loaded) {
    MsgBuf msg = { 0 };
    msgbuf_append(&msg, slice_from_cstr("grammar "));
    msgbuf_append(&msg, name);
    msgbuf_append(
        &msg, slice_from_cstr(already_loaded ? " installed (restart to reload)" : " installed")
    );
    msgbuf_publish(ws, &msg);
}

static ExecStatus build_installed_path(
    HeapBuf* out,
    ByteSlice cfg_dir,
    const char* subdir,
    ByteSlice name,
    const char* suffix
) {
    out->len = 0;
    ExecStatus st = heap_buf_append(out, cfg_dir.ptr, cfg_dir.len);
    if (st == STATUS_OK) {
        st = append_cstr(out, subdir);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(out, name.ptr, name.len);
    }
    if (st == STATUS_OK) {
        st = append_cstr(out, suffix);
    }
    return st;
}

static ExecStatus finish_install(Workspace* ws, Arena* scratch) {
    GrammarInstall* gi = &ws->ginst;
    GrammarSpec spec = gi->spec;
    ProcExit exit_info = process_exit_status(gi->proc);
    gi->active = false;
    gi->spec = (GrammarSpec){ 0 };
    process_destroy(gi->proc);
    gi->proc = nullptr;

    ByteSlice name = slice_from_cstr(spec.name);
    if (exit_info.kind != PROC_EXIT_NORMAL || exit_info.value != 0) {
        publish_install_error(ws, name, &gi->err);
        gi->config_dir.len = 0;
        gi->err.len = 0;
        return STATUS_OK;
    }

    GrammarId id = GRAMMAR_NULL;
    ExecStatus st = grammar_declare(ws->grammars, name, &id);
    if (st == STATUS_ERR_OOM) {
        gi->config_dir.len = 0;
        gi->err.len = 0;
        return st;
    }
    if (st != STATUS_OK) {
        MsgBuf msg = { 0 };
        msgbuf_append(&msg, slice_from_cstr("grammar-install "));
        msgbuf_append(&msg, name);
        msgbuf_append(&msg, slice_from_cstr(": too many languages"));
        ws_set_error_bytes(ws, slice_from_parts(msg.data, msg.len));
        gi->config_dir.len = 0;
        gi->err.len = 0;
        return STATUS_OK;
    }

    st = gcmd_apply_spec_rules(ws, id, &spec);
    if (st == STATUS_ERR_OOM) {
        gi->config_dir.len = 0;
        gi->err.len = 0;
        return st;
    }

    if (grammar_lang_is_loaded(ws->grammars, id)) {
        st = ws_redetect_syntax(ws);
        gi->config_dir.len = 0;
        gi->err.len = 0;
        if (st == STATUS_OK) {
            publish_installed(ws, name, true);
        }
        return st;
    }

    HeapBuf so_path = { 0 };
    HeapBuf hl_path = { 0 };
    heap_buf_init(&so_path);
    heap_buf_init(&hl_path);
    ByteSlice cfg_dir = slice_from_parts(gi->config_dir.data, gi->config_dir.len);
    st = build_installed_path(&so_path, cfg_dir, "grammars/", name, ".so");
    if (st == STATUS_OK) {
        st = build_installed_path(&hl_path, cfg_dir, "queries/", name, "/highlights.scm");
    }
    gi->config_dir.len = 0;
    gi->err.len = 0;

    if (st == STATUS_OK) {
        st = gcmd_load_installed(
            ws, scratch, id, slice_from_parts(so_path.data, so_path.len),
            slice_from_parts(hl_path.data, hl_path.len), true
        );
    }
    heap_buf_destroy(&hl_path);
    heap_buf_destroy(&so_path);

    if (st == STATUS_ERR_OOM) {
        return st;
    }
    if (grammar_lang_is_loaded(ws->grammars, id)) {
        ExecStatus detect_st = ws_redetect_syntax(ws);
        if (detect_st != STATUS_OK) {
            return detect_st;
        }
    }
    if (st == STATUS_OK) {
        publish_installed(ws, name, false);
    } else {
        ws->message_is_error = true;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ginst_handle_poll(Workspace* ws, Arena* scratch, bool* out_changed) {
    assert(ws != nullptr);
    assert(scratch != nullptr);
    assert(out_changed != nullptr);
    *out_changed = false;
    GrammarInstall* gi = &ws->ginst;
    if (!gi->active) {
        return STATUS_OK;
    }
    if (process_stream_fd(gi->proc, PROC_STDOUT) >= 0) {
        drain_stdout(gi->proc);
    }
    if (process_stream_fd(gi->proc, PROC_STDERR) >= 0) {
        ExecStatus st = drain_stderr(gi->proc, &gi->err);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (process_stream_fd(gi->proc, PROC_STDOUT) >= 0
        || process_stream_fd(gi->proc, PROC_STDERR) >= 0) {
        return STATUS_OK;
    }
    if (!process_poll_exit(gi->proc)) {
        return STATUS_OK;
    }
    process_close_all(gi->proc);
    *out_changed = true;
    return finish_install(ws, scratch);
}
