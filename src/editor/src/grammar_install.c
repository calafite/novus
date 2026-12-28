/*
 * author: Walter Linhares
 * created: 2026-12-07
 * modified: 2026-12-28
 */
#include "editor/grammar_install.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/grammar_cmd.h"
#include "editor/msgbuf.h"
#include "editor/picker.h"
#include "workspace_internal.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"

#include <assert.h>

constexpr u64 GINST_STDERR_CAP = 16384;
constexpr u64 GINST_DRAIN_CHUNK = 4096;

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * initialize an empty grammar installer state.
 *
 * @param installer installer state to initialize, must not be null.
 */
void ginst_init(GrammarInstall* installer) {
    assert(installer != nullptr);
    *installer = (GrammarInstall){
        .proc = nullptr,
    };
}

/**
 * terminate any running child process and reset active installation fields.
 *
 * @param installer installer state to reset.
 */
static void reset_active(GrammarInstall* installer) {
    process_destroy(installer->proc);
    installer->proc = nullptr;
    installer->active = false;
    installer->spec = (GrammarSpec){ 0 };
    byte_buffer_clear(installer->config_dir);
    byte_buffer_clear(installer->err);
}

/**
 * cancel any active installer process and free owned buffers.
 *
 * @param installer installer state to destroy, must not be null.
 */
void ginst_destroy(GrammarInstall* installer) {
    assert(installer != nullptr);
    reset_active(installer);
    byte_buffer_destroy(installer->config_dir);
    byte_buffer_destroy(installer->err);
    installer->config_dir = nullptr;
    installer->err = nullptr;
}

/**
 * cancel any active background grammar installation and discard its state.
 *
 * @param workspace active workspace owning the installer state.
 */
void ginst_cancel(Workspace* workspace) {
    assert(workspace != nullptr);
    reset_active(&workspace->ginst);
}

/**
 * report whether a background grammar installation is currently running.
 *
 * @param workspace active workspace to inspect.
 * @return true when an installer process is active.
 */
bool ginst_has_active(const Workspace* workspace) {
    assert(workspace != nullptr);
    return workspace->ginst.active;
}

/**
 * populate poll descriptors for open streams of an active grammar install job.
 *
 * @param workspace active workspace owning the installer state.
 * @param out_entries destination array receiving poll entries.
 * @param capacity maximum number of entries to write into out_entries.
 * @return number of poll entries populated.
 */
u32 ginst_poll_fds(const Workspace* workspace, PollEntry* out_entries, u32 capacity) {
    assert(workspace != nullptr);
    const GrammarInstall* installer = &workspace->ginst;
    if (!installer->active) {
        return 0;
    }
    u32 count = 0;
    constexpr ProcStream STREAMS[2] = { PROC_STDOUT, PROC_STDERR };
    for (u32 index = 0; index < 2U; index += 1U) {
        if (count >= capacity) {
            break;
        }
        i32 stream_fd = process_stream_fd(installer->proc, STREAMS[index]);
        if (stream_fd >= 0) {
            out_entries[count] = (PollEntry){
                .fd = stream_fd,
                .events = PROC_POLL_IN,
                .revents = 0,
                .tag = static_cast(u32, STREAMS[index]),
            };
            count += 1U;
        }
    }
    return count;
}

/**
 * return the event-loop poll timeout required while waiting on an active install.
 *
 * @param workspace active workspace to inspect.
 * @return timeout in milliseconds while active, or -1 when idle.
 */
i32 ginst_poll_timeout_ms(const Workspace* workspace) {
    assert(workspace != nullptr);
    if (workspace->ginst.active) {
        return GINST_REAP_POLL_MS;
    }
    return -1;
}

/**
 * append a null-terminated string to a heap buffer without its trailing nul.
 *
 * @param out_buf destination heap buffer.
 * @param text null-terminated source string.
 * @return execution status from appending the bytes.
 */
static ExecStatus append_cstr(ByteBuffer* out_buf, const char* text) {
    return byte_buffer_append(out_buf, slice_from_cstr(text));
}

/**
 * append a byte slice formatted as a single-quoted POSIX shell literal.
 *
 * @param out_buf destination heap buffer.
 * @param text byte slice to quote safely.
 * @return execution status from appending the quoted bytes.
 */
static ExecStatus append_quoted(ByteBuffer* out_buf, ByteSlice text) {
    ExecStatus status = byte_buffer_append(out_buf, SLICE_LIT("'"));
    for (u64 index = 0; index < text.len; index += 1U) {
        if (status != STATUS_OK) {
            break;
        }
        if (text.ptr[index] == '\'') {
            status = byte_buffer_append(out_buf, SLICE_LIT("'\\''"));
        } else {
            status = byte_buffer_append(out_buf, slice_from_parts(&text.ptr[index], 1));
        }
    }
    if (status != STATUS_OK) {
        return status;
    }
    return byte_buffer_append(out_buf, SLICE_LIT("'"));
}

/**
 * append a shell variable assignment with single-quoted value to a script buffer.
 *
 * @param out_buf destination heap buffer.
 * @param name shell variable identifier.
 * @param value raw value bytes to quote and assign.
 * @return execution status from appending the assignment.
 */
static ExecStatus append_var(ByteBuffer* out_buf, const char* name, ByteSlice value) {
    ExecStatus status = append_cstr(out_buf, name);
    if (status == STATUS_OK) {
        status = byte_buffer_append(out_buf, SLICE_LIT("="));
    }
    if (status == STATUS_OK) {
        status = append_quoted(out_buf, value);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(out_buf, SLICE_LIT("\n"));
    }
    return status;
}

/**
 * append shell variable assignments describing the grammar source and destination.
 *
 * @param spec catalog grammar specification.
 * @param cfg_no_slash configuration directory without trailing slash.
 * @param is_local true when spec->url uses a local file URI.
 * @param out_script destination heap buffer receiving shell assignments.
 * @return execution status from appending the variable definitions.
 */
static ExecStatus append_script_vars(
    const GrammarSpec* spec,
    ByteSlice cfg_no_slash,
    bool is_local,
    ByteBuffer* out_script
) {
    ByteSlice url = slice_from_cstr(spec->url);
    ByteSlice file_scheme = slice_from_cstr("file://");
    const char* hl_rel = "";
    if (spec->highlights_rel != nullptr) {
        hl_rel = spec->highlights_rel;
    }
    ExecStatus status = append_cstr(out_script, "set -eu\n");
    if (status == STATUS_OK) {
        status = append_var(out_script, "name", slice_from_cstr(spec->name));
    }
    if (status == STATUS_OK) {
        status = append_var(out_script, "sha256", slice_from_cstr(spec->sha256));
    }
    if (status == STATUS_OK) {
        status = append_var(out_script, "src_dir", slice_from_cstr(spec->src_dir));
    }
    if (status == STATUS_OK) {
        status = append_var(out_script, "hl_rel", slice_from_cstr(hl_rel));
    }
    if (status == STATUS_OK) {
        status = append_var(out_script, "cfg", cfg_no_slash);
    }
    if (status == STATUS_OK) {
        if (is_local) {
            status = append_var(out_script, "src_file", slice_drop(url, file_scheme.len));
        } else {
            status = append_var(out_script, "url", url);
        }
    }
    return status;
}

/**
 * append the archive staging step that fetches or copies the source tarball.
 *
 * @param is_local true to copy from src_file rather than downloading url.
 * @param out_script destination heap buffer receiving shell commands.
 * @return execution status from appending the commands.
 */
static ExecStatus append_fetch_step(bool is_local, ByteBuffer* out_script) {
    ExecStatus status = append_cstr(
        out_script, "tmp=$(mktemp -d)\n"
                    "trap 'rm -rf \"$tmp\"' EXIT\n"
    );
    if (status != STATUS_OK) {
        return status;
    }
    if (is_local) {
        return append_cstr(out_script, "cp -- \"$src_file\" \"$tmp/src.tar.gz\"\n");
    }
    return append_cstr(
        out_script, "if command -v curl >/dev/null 2>&1; then\n"
                    "  curl -fsSL \"$url\" -o \"$tmp/src.tar.gz\"\n"
                    "elif command -v wget >/dev/null 2>&1; then\n"
                    "  wget -qO \"$tmp/src.tar.gz\" \"$url\"\n"
                    "else\n"
                    "  printf '%s\\n' 'neither curl nor wget found' >&2\n"
                    "  exit 1\n"
                    "fi\n"
    );
}

/**
 * append SHA-256 verification and source archive extraction shell steps.
 *
 * @param out_script destination heap buffer receiving shell commands.
 * @return execution status from appending the commands.
 */
static ExecStatus append_verify_extract_step(ByteBuffer* out_script) {
    return append_cstr(
        out_script, "if command -v sha256sum >/dev/null 2>&1; then\n"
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

/**
 * append shared library compilation and atomic artifact installation shell steps.
 *
 * @param spec catalog grammar specification.
 * @param out_script destination heap buffer receiving shell commands.
 * @return execution status from appending the commands.
 */
static ExecStatus append_compile_install_step(const GrammarSpec* spec, ByteBuffer* out_script) {
    ExecStatus status = append_cstr(
        out_script, "${CC:-cc} -shared -fPIC -O2 -I\"$root/$src_dir\" -o \"$tmp/out.so\" "
                    "\"$root/$src_dir/parser.c\""
    );
    if (status == STATUS_OK && spec->has_scanner) {
        status = append_cstr(out_script, " \"$root/$src_dir/scanner.c\"");
    }
    if (status == STATUS_OK) {
        status = append_cstr(
            out_script, "\n"
                        "mkdir -p \"$cfg/grammars\" \"$cfg/queries/$name\"\n"
                        "cp \"$tmp/out.so\" \"$cfg/grammars/.$name.so.$$\"\n"
                        "mv -f \"$cfg/grammars/.$name.so.$$\" \"$cfg/grammars/$name.so\"\n"
        );
    }
    if (status != STATUS_OK) {
        return status;
    }
    if (spec->highlights_rel != nullptr && spec->highlights_rel[0] != '\0') {
        status = append_cstr(
            out_script, "cp \"$root/$hl_rel\" \"$cfg/queries/$name/.highlights.scm.$$\"\n"
                        "mv -f \"$cfg/queries/$name/.highlights.scm.$$\" "
                        "\"$cfg/queries/$name/highlights.scm\"\n"
        );
    }
    return status;
}

/**
 * build the full POSIX shell install script for a catalog grammar specification.
 *
 * @param spec catalog grammar specification.
 * @param cfg_no_slash configuration directory without trailing slash.
 * @param out_script destination heap buffer receiving the complete script.
 * @return execution status from constructing the script.
 */
static ExecStatus build_install_script(
    const GrammarSpec* spec,
    ByteSlice cfg_no_slash,
    ByteBuffer* out_script
) {
    ByteSlice url = slice_from_cstr(spec->url);
    bool is_local = slice_starts_with(url, slice_from_cstr("file://"));
    ExecStatus status = append_script_vars(spec, cfg_no_slash, is_local, out_script);
    if (status == STATUS_OK) {
        status = append_fetch_step(is_local, out_script);
    }
    if (status == STATUS_OK) {
        status = append_verify_extract_step(out_script);
    }
    if (status == STATUS_OK) {
        status = append_compile_install_step(spec, out_script);
    }
    return status;
}

/**
 * start a background install job for a catalog grammar specification.
 *
 * @param workspace active workspace owning the installer state.
 * @param spec catalog specification to fetch, verify, compile, and install.
 * @param config_dir target configuration directory receiving compiled artifacts.
 * @return success, invalid if already running or unconfigured, or an allocation error.
 */
[[nodiscard]] ExecStatus ginst_start_spec(
    Workspace* workspace,
    const GrammarSpec* spec,
    ByteSlice config_dir
) {
    assert(workspace != nullptr);
    assert(spec != nullptr);
    if (!grammar_supported()) {
        ws_set_error(workspace, "tree-sitter support not built");
        return STATUS_ERR_INVALID;
    }
    GrammarInstall* installer = &workspace->ginst;
    if (installer->active) {
        ws_set_error(workspace, "grammar install already running");
        return STATUS_ERR_INVALID;
    }
    if (config_dir.len == 0) {
        ws_set_error(workspace, "cannot determine config dir: HOME is not set");
        return STATUS_ERR_INVALID;
    }

    TRY(ensure_buf(&installer->config_dir, workspace->allocator));
    byte_buffer_clear(installer->config_dir);
    byte_buffer_clear(installer->err);
    ExecStatus status = byte_buffer_append(installer->config_dir, config_dir);
    if (status == STATUS_OK) {
        const u64 cur_len = byte_buffer_length(installer->config_dir);
        const u8* cur_data = byte_buffer_data(installer->config_dir);
        if (cur_data[cur_len - 1U] != '/') {
            status = byte_buffer_append(installer->config_dir, SLICE_LIT("/"));
        }
    }
    if (status != STATUS_OK) {
        byte_buffer_clear(installer->config_dir);
        return status;
    }

    u64 cfg_len = byte_buffer_length(installer->config_dir);
    const u8* cfg_data = byte_buffer_data(installer->config_dir);
    if (cfg_len > 1U && cfg_data[cfg_len - 1U] == '/') {
        cfg_len -= 1U;
    }
    ByteSlice cfg_no_slash = slice_from_parts(cfg_data, cfg_len);

    ByteBuffer* script = nullptr;
    status = byte_buffer_create(workspace->allocator, 0, &script);
    if (status == STATUS_OK) {
        status = build_install_script(spec, cfg_no_slash, script);
    }
    if (status == STATUS_OK) {
        status = process_spawn(workspace->allocator, byte_buffer_slice(script), &installer->proc);
        if (status != STATUS_OK && status != STATUS_ERR_OOM) {
            ws_set_error(workspace, "grammar-install: failed to start installer");
            status = STATUS_ERR_INVALID;
        }
    }
    byte_buffer_destroy(script);
    if (status != STATUS_OK) {
        byte_buffer_clear(installer->config_dir);
        return status;
    }

    process_close_stream(installer->proc, PROC_STDIN);
    installer->spec = *spec;
    installer->active = true;
    return STATUS_OK;
}

/**
 * publish a comma-separated status message listing all catalogued grammar names.
 *
 * @param workspace active workspace receiving the message.
 */
static void list_known_grammars(Workspace* workspace) {
    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr("known grammars: "));
    u32 count = grammar_catalog_count();
    for (u32 index = 0; index < count; index += 1U) {
        if (index > 0) {
            msgbuf_append(&message, slice_from_cstr(", "));
        }
        msgbuf_append(&message, slice_from_cstr(grammar_catalog_at(index)->name));
    }
    msgbuf_publish(workspace, &message);
}

/**
 * execute the :grammar-install command with an optional language name argument.
 *
 * @param workspace active workspace owning the installer state.
 * @param scratch scratch arena used when opening the grammar picker.
 * @param args tokenized command arguments after the command name.
 * @param argc number of entries in args.
 * @return success, invalid on bad usage or state, or an allocation error.
 */
[[nodiscard]] ExecStatus ginst_command(
    Workspace* workspace,
    Arena* scratch,
    const ByteSlice* args,
    u32 argc
) {
    assert(workspace != nullptr);
    if (argc == 0) {
        if (!grammar_supported()) {
            list_known_grammars(workspace);
            return STATUS_OK;
        }
        return picker_open_grammars(workspace, scratch);
    }
    if (argc != 1U) {
        ws_set_error(workspace, "usage: :grammar-install [lang]");
        return STATUS_ERR_INVALID;
    }
    if (!grammar_supported()) {
        ws_set_error(workspace, "tree-sitter support not built");
        return STATUS_ERR_INVALID;
    }
    if (ginst_has_active(workspace)) {
        ws_set_error(workspace, "grammar install already running");
        return STATUS_ERR_INVALID;
    }
    const GrammarSpec* spec = grammar_catalog_find(args[0]);
    if (spec == nullptr) {
        ws_set_error(workspace, "unknown grammar: run :grammar-install to list known grammars");
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* cfg_dir = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &cfg_dir));
    ExecStatus status = fs_config_dir(cfg_dir);
    if (status == STATUS_ERR_NOT_FOUND) {
        byte_buffer_destroy(cfg_dir);
        ws_set_error(workspace, "cannot determine config dir: HOME is not set");
        return STATUS_ERR_INVALID;
    }
    if (status == STATUS_OK) {
        status = ginst_start_spec(workspace, spec, byte_buffer_slice(cfg_dir));
    }
    byte_buffer_destroy(cfg_dir);
    return status;
}

/**
 * drain and discard available stdout bytes from the installer child process.
 *
 * @param proc active child process handle.
 */
static void drain_stdout(ChildProcess* proc) {
    u8 chunk[GINST_DRAIN_CHUNK];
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

/**
 * append stderr bytes to a bounded ring-like tail buffer.
 *
 * @param err_buf destination stderr buffer capped at GINST_STDERR_CAP.
 * @param data newly read stderr bytes.
 * @param data_len byte count in data.
 * @return execution status from appending the bytes.
 */
static ExecStatus append_stderr(ByteBuffer* err_buf, const u8* data, u64 data_len) {
    if (data_len >= GINST_STDERR_CAP) {
        byte_buffer_clear(err_buf);
        return byte_buffer_append(
            err_buf, slice_from_parts(data + (data_len - GINST_STDERR_CAP), GINST_STDERR_CAP)
        );
    }
    const u64 cur_len = byte_buffer_length(err_buf);
    if (cur_len + data_len > GINST_STDERR_CAP) {
        u64 drop = cur_len + data_len - GINST_STDERR_CAP;
        u8* err_data = byte_buffer_mutable_data(err_buf);
        core_memmove(err_data, err_data + drop, cur_len - drop);
        TRY(byte_buffer_resize(err_buf, cur_len - drop));
    }
    return byte_buffer_append(err_buf, slice_from_parts(data, data_len));
}

/**
 * drain available stderr bytes from the installer child process into err_buf.
 *
 * @param proc active child process handle.
 * @param err_buf destination stderr buffer.
 * @return success or an out-of-memory error.
 */
static ExecStatus drain_stderr(ChildProcess* proc, ByteBuffer* err_buf) {
    u8 chunk[GINST_DRAIN_CHUNK];
    for (;;) {
        ProcIo io = process_read(proc, PROC_STDERR, chunk, sizeof(chunk));
        switch (io.status) {
        case PROC_IO_OK: {
            ExecStatus status = append_stderr(err_buf, chunk, io.count);
            if (status != STATUS_OK) {
                return status;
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

/**
 * report whether a byte is ASCII horizontal whitespace or line break.
 *
 * @param byte raw byte value to test.
 * @return true for newline, carriage return, space, or horizontal tab.
 */
static bool is_blank_byte(u8 byte) {
    switch (byte) {
    case '\n':
    case '\r':
    case ' ':
    case '\t':
        return true;
    default:
        return false;
    }
}

/**
 * extract and sanitize the last non-empty line from captured installer stderr.
 *
 * @param err_buf captured stderr buffer.
 * @param scratch_buf caller buffer receiving sanitized output bytes.
 * @param capacity size in bytes of scratch_buf.
 * @return slice pointing to the sanitized message or a generic failure fallback.
 */
static ByteSlice last_nonempty_line(const ByteBuffer* err_buf, u8* scratch_buf, u64 capacity) {
    u64 end = byte_buffer_length(err_buf);
    const u8* err_data = byte_buffer_data(err_buf);
    while (end > 0) {
        while (end > 0 && is_blank_byte(err_data[end - 1U])) {
            end -= 1U;
        }
        if (end == 0) {
            break;
        }
        u64 start = end;
        while (start > 0 && err_data[start - 1U] != '\n') {
            start -= 1U;
        }
        while (start < end && is_blank_byte(err_data[start])) {
            start += 1U;
        }
        if (start < end) {
            u64 line_len = min_u64(end - start, capacity);
            for (u64 index = 0; index < line_len; index += 1U) {
                u8 byte = err_data[start + index];
                if (byte < 0x20U || byte == 0x7FU) {
                    byte = static_cast(u8, ' ');
                }
                scratch_buf[index] = byte;
            }
            return slice_from_parts(scratch_buf, line_len);
        }
    }
    return slice_from_cstr("install failed");
}

/**
 * format and publish the final stderr line as a workspace error message.
 *
 * @param workspace active workspace receiving the error.
 * @param name installed grammar name slice.
 * @param err_buf captured stderr buffer.
 */
static void publish_install_error(Workspace* workspace, ByteSlice name, const ByteBuffer* err_buf) {
    u8 line_buf[EDITOR_MESSAGE_CAP];
    ByteSlice line = last_nonempty_line(err_buf, line_buf, sizeof(line_buf));
    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr("grammar-install "));
    msgbuf_append(&message, name);
    msgbuf_append(&message, slice_from_cstr(": "));
    msgbuf_append(&message, line);
    ws_post_error(workspace, slice_from_parts(message.data, message.len));
}

/**
 * publish a completion status message after a grammar installation succeeds.
 *
 * @param workspace active workspace receiving the message.
 * @param name installed grammar name slice.
 * @param already_loaded true when an older shared library was already loaded.
 */
static void publish_installed(Workspace* workspace, ByteSlice name, bool already_loaded) {
    MsgBuf message = { 0 };
    msgbuf_append(&message, slice_from_cstr("grammar "));
    msgbuf_append(&message, name);
    if (already_loaded) {
        msgbuf_append(&message, slice_from_cstr(" installed (restart to reload)"));
    } else {
        msgbuf_append(&message, slice_from_cstr(" installed"));
    }
    msgbuf_publish(workspace, &message);
}

/**
 * build an installed artifact path under cfg_dir from a subdirectory and suffix.
 *
 * @param out_buf destination heap buffer cleared and populated with the path.
 * @param cfg_dir base configuration directory ending with a path separator.
 * @param subdir null-terminated subdirectory prefix.
 * @param name language name slice.
 * @param suffix null-terminated filename suffix.
 * @return execution status from appending the path components.
 */
static ExecStatus build_installed_path(
    ByteBuffer* out_buf,
    ByteSlice cfg_dir,
    const char* subdir,
    ByteSlice name,
    const char* suffix
) {
    byte_buffer_clear(out_buf);
    ExecStatus status = byte_buffer_append(out_buf, cfg_dir);
    if (status == STATUS_OK) {
        status = append_cstr(out_buf, subdir);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(out_buf, name);
    }
    if (status == STATUS_OK) {
        status = append_cstr(out_buf, suffix);
    }
    return status;
}

/**
 * reset retained configuration and stderr buffers after an install completes.
 *
 * @param installer installer state whose buffers are cleared.
 */
static void clear_install_buffers(GrammarInstall* installer) {
    byte_buffer_clear(installer->config_dir);
    byte_buffer_clear(installer->err);
}

/**
 * load newly installed shared library and highlight query artifacts into the workspace.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for reading and compiling highlight queries.
 * @param grammar_id declared language identifier.
 * @param name language name slice.
 * @param cfg_dir base configuration directory ending with a path separator.
 * @return success or an out-of-memory error.
 */
static ExecStatus load_installed_grammar(
    Workspace* workspace,
    Arena* scratch,
    GrammarId grammar_id,
    ByteSlice name,
    ByteSlice cfg_dir
) {
    ByteBuffer* so_path = nullptr;
    ByteBuffer* hl_path = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &so_path);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &hl_path);
    }
    if (status == STATUS_OK) {
        status = build_installed_path(so_path, cfg_dir, "grammars/", name, ".so");
    }
    if (status == STATUS_OK) {
        status = build_installed_path(hl_path, cfg_dir, "queries/", name, "/highlights.scm");
    }
    if (status == STATUS_OK) {
        GrammarLoadSpec load_spec = {
            .grammar_id = grammar_id,
            .so_path = byte_buffer_slice(so_path),
            .default_hl_path = byte_buffer_slice(hl_path),
            .report_warnings = true,
        };
        status = gcmd_load_installed_spec(workspace, scratch, &load_spec);
    }
    byte_buffer_destroy(hl_path);
    byte_buffer_destroy(so_path);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    if (grammar_lang_is_loaded(workspace->grammars, grammar_id)) {
        ExecStatus detect_status = ws_redetect_syntax(workspace);
        if (detect_status != STATUS_OK) {
            return detect_status;
        }
    }
    if (status == STATUS_OK) {
        publish_installed(workspace, name, false);
    } else {
        workspace->msg_log->message_is_error = true;
    }
    return STATUS_OK;
}

/**
 * finalize a reaped installer process, registering rules and loading installed artifacts.
 *
 * @param workspace active workspace owning the installer state.
 * @param scratch scratch arena for reading and compiling highlight queries.
 * @return success or an out-of-memory error.
 */
static ExecStatus finish_install(Workspace* workspace, Arena* scratch) {
    GrammarInstall* installer = &workspace->ginst;
    GrammarSpec spec = installer->spec;
    ProcExit exit_info = process_exit_status(installer->proc);
    installer->active = false;
    installer->spec = (GrammarSpec){ 0 };
    process_destroy(installer->proc);
    installer->proc = nullptr;

    ByteSlice name = slice_from_cstr(spec.name);
    if (exit_info.kind != PROC_EXIT_NORMAL || exit_info.value != 0) {
        publish_install_error(workspace, name, installer->err);
        clear_install_buffers(installer);
        return STATUS_OK;
    }
    GrammarId grammar_id = GRAMMAR_NULL;
    ExecStatus status = grammar_declare(workspace->grammars, name, &grammar_id);
    if (status == STATUS_ERR_OOM) {
        clear_install_buffers(installer);
        return status;
    }
    if (status != STATUS_OK) {
        MsgBuf message = { 0 };
        msgbuf_append(&message, slice_from_cstr("grammar-install "));
        msgbuf_append(&message, name);
        msgbuf_append(&message, slice_from_cstr(": too many languages"));
        ws_post_error(workspace, slice_from_parts(message.data, message.len));
        clear_install_buffers(installer);
        return STATUS_OK;
    }
    status = gcmd_apply_spec(workspace, grammar_id, &spec);
    if (status == STATUS_ERR_OOM) {
        clear_install_buffers(installer);
        return status;
    }
    if (grammar_lang_is_loaded(workspace->grammars, grammar_id)) {
        status = ws_redetect_syntax(workspace);
        clear_install_buffers(installer);
        if (status == STATUS_OK) {
            publish_installed(workspace, name, true);
        }
        return status;
    }
    ByteSlice cfg_dir = byte_buffer_slice(installer->config_dir);
    status = load_installed_grammar(workspace, scratch, grammar_id, name, cfg_dir);
    clear_install_buffers(installer);
    return status;
}

/**
 * drain installer pipes, reap an exited child process, and load the installed grammar.
 *
 * @param workspace active workspace owning the installer state.
 * @param scratch scratch arena for loading and compiling the installed grammar.
 * @param out_changed output set to true when the install finishes and updates state.
 * @return success or an out-of-memory error.
 */
[[nodiscard]] ExecStatus ginst_handle_poll(
    Workspace* workspace,
    Arena* scratch,
    bool* out_changed
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    assert(out_changed != nullptr);
    *out_changed = false;
    GrammarInstall* installer = &workspace->ginst;
    if (!installer->active) {
        return STATUS_OK;
    }
    if (process_stream_fd(installer->proc, PROC_STDOUT) >= 0) {
        drain_stdout(installer->proc);
    }
    if (process_stream_fd(installer->proc, PROC_STDERR) >= 0) {
        TRY(ensure_buf(&installer->err, workspace->allocator));
        ExecStatus status = drain_stderr(installer->proc, installer->err);
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (process_stream_fd(installer->proc, PROC_STDOUT) >= 0) {
        return STATUS_OK;
    }
    if (process_stream_fd(installer->proc, PROC_STDERR) >= 0) {
        return STATUS_OK;
    }
    if (!process_poll_exit(installer->proc)) {
        return STATUS_OK;
    }
    process_close_all(installer->proc);
    *out_changed = true;
    return finish_install(workspace, scratch);
}
