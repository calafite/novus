/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-30
 */
#include "ex.h"
#include "ex_internal.h"

#include "config/langconf.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "feedback.h"
#include "filter.h"
#include "msgbuf.h"
#include "structural.h"
#include "workspace_internal.h"

#include <assert.h>

/**
 * parse and execute a substitute command line using the structural engine.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena holding decoded pattern and replacement bytes.
 * @param line trimmed command line slice.
 * @param delim_index offset of the opening delimiter byte.
 * @return status from substitute parsing or execution.
 */
static ExecStatus run_substitute(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice line,
    u64 delim_index
) {
    ExSubstParts parts = { 0 };
    TRY(ex_parse_subst(workspace, scratch, line, delim_index, &parts));
    return structural_substitute(workspace, parts.pattern, parts.replace, parts.global);
}

/**
 * parse one trimmed ex command line and execute it with feedback publication.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena for parsing and execution.
 * @param line raw command line slice.
 * @return status from parsing or the dispatched handler.
 */
static ExecStatus parse_and_exec(Workspace* workspace, Arena* scratch, ByteSlice line) {
    u64 end = 0;
    u64 start = ex_skip_leader(line, &end);
    if (start >= end) {
        return STATUS_OK;
    }

    ByteSlice trimmed = slice_take(line, end);
    u64 delim_index = 0;
    if (ex_match_subst(trimmed, start, &delim_index)) {
        return run_substitute(workspace, scratch, trimmed, delim_index);
    }

    ExCommand command = { 0 };
    u64 next = 0;
    TRY(ex_read_head(workspace, trimmed, start, &command, &next));

    FilterKind filter_kind = FILTER_PIPE;
    if (ex_cmd_filter_kind(workspace, command.name, &filter_kind)) {
        while (next < end && ex_is_space(trimmed.ptr[next])) {
            next += 1U;
        }
        return filter_start(workspace, filter_kind, slice_sub(trimmed, next, end));
    }

    if (ex_cmd_raw_tail(workspace, command.name)) {
        while (next < end && ex_is_space(trimmed.ptr[next])) {
            next += 1U;
        }
        if (next < end) {
            command.args[0] = slice_sub(trimmed, next, end);
            command.arg_count = 1U;
        }
    } else {
        TRY(ex_parse_args(workspace, scratch, trimmed, next, &command));
    }
    workspace->msg_log->message_len = 0;
    ExecStatus status = ex_cmd_dispatch(workspace, scratch, &command);
    if (workspace->msg_log->message_len == 0) {
        if (status == STATUS_OK) {
            feedback_command_ok(workspace, command.name, command.args, command.arg_count);
        } else if (status != STATUS_ERR_OOM) {
            ws_set_error(workspace, "command failed");
        }
    }
    return status;
}

/**
 * parse and execute a single ex command line in the workspace using scratch memory.
 *
 * @param workspace active editor workspace receiving state changes and status messages.
 * @param scratch temporary arena rewound before returning.
 * @param line raw command text without requiring a leading colon.
 * @return status from parsing or the selected command handler.
 */
[[nodiscard]] ExecStatus ex_exec_line(Workspace* workspace, Arena* scratch, ByteSlice line) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    ArenaMark mark = arena_mark(scratch);
    ExecStatus status = parse_and_exec(workspace, scratch, line);
    arena_rewind(scratch, mark);
    return status;
}

/**
 * publish a summary message for errors recorded while sourcing a command file.
 *
 * @param workspace active editor workspace.
 * @param first_offset byte offset inside the config error log before sourcing began.
 * @param error_count number of failing lines recorded during sourcing.
 */
static void publish_source_summary(Workspace* workspace, u64 first_offset, u32 error_count) {
    ByteSlice added = slice_drop(langconf_errors(workspace->langconf), first_offset);
    MsgBuf buffer = { 0 };
    msgbuf_append(&buffer, SLICE_LIT("config: "));
    msgbuf_append_u64(&buffer, error_count);
    if (error_count == 1U) {
        msgbuf_append(&buffer, SLICE_LIT(" error, "));
    } else {
        msgbuf_append(&buffer, SLICE_LIT(" errors, "));
    }
    msgbuf_append(&buffer, SLICE_LIT(":config-errors"));
    if (added.len > 0) {
        u64 line_end = added.len;
        if (!slice_find_byte(added, '\n', &line_end)) {
            line_end = added.len;
        }
        msgbuf_append(&buffer, SLICE_LIT("; first: "));
        msgbuf_append(&buffer, slice_take(added, line_end));
    }
    ws_post_error(workspace, slice_from_parts(buffer.data, buffer.len));
}

/**
 * execute one sourced line and record any non-OOM failure against the config error log.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena used for command execution.
 * @param file source label for diagnostics.
 * @param line command line slice to execute.
 * @param line_number one-based line number within file.
 * @return success on success, STATUS_ERR_BUSY when a line error was logged, or STATUS_ERR_OOM.
 */
static ExecStatus source_one_line(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice file,
    ByteSlice line,
    u32 line_number
) {
    workspace->msg_log->message_len = 0;
    workspace->msg_log->message_is_error = false;
    ExecStatus status = ex_exec_line(workspace, scratch, line);
    if (status == STATUS_ERR_OOM) {
        return STATUS_ERR_OOM;
    }
    if (status == STATUS_OK) {
        return STATUS_OK;
    }
    ByteSlice message = SLICE_LIT("command failed");
    if (workspace->msg_log->message_len > 0) {
        message = slice_from_parts(workspace->msg_log->message, workspace->msg_log->message_len);
    }
    TRY(langconf_add_error(workspace->langconf, file, line_number, slice_empty(), message));
    return STATUS_ERR_BUSY;
}

/**
 * execute newline-delimited ex commands and record per-line failures against file.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena used for line parsing and execution.
 * @param file source label recorded with any reported configuration errors.
 * @param text script text containing ex commands and optional comments.
 * @return success unless an out-of-memory error occurs.
 */
[[nodiscard]] ExecStatus ex_source_file(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice file,
    ByteSlice text
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    u64 offset = 0;
    u32 line_number = 1U;
    u32 error_count = 0;
    u64 first_offset = langconf_errors_len(workspace->langconf);
    workspace->options.rc_loading = true;
    while (offset < text.len) {
        u64 newline = offset;
        while (newline < text.len && text.ptr[newline] != '\n') {
            newline += 1U;
        }
        ByteSlice line = slice_sub(text, offset, newline);
        ExecStatus status = source_one_line(workspace, scratch, file, line, line_number);
        if (status == STATUS_ERR_OOM) {
            workspace->options.rc_loading = false;
            return STATUS_ERR_OOM;
        }
        if (status == STATUS_ERR_BUSY) {
            error_count += 1U;
        }
        if (newline < text.len) {
            offset = newline + 1U;
        } else {
            offset = newline;
        }
        if (line_number < UINT32_MAX) {
            line_number += 1U;
        }
    }
    if (error_count > 0) {
        publish_source_summary(workspace, first_offset, error_count);
    }
    workspace->options.rc_loading = false;
    return STATUS_OK;
}

/**
 * execute newline-delimited ex commands attributed to the default rc source name.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena used for line parsing and execution.
 * @param text script text containing ex commands and optional comments.
 * @return success unless an out-of-memory error occurs.
 */
[[nodiscard]] ExecStatus ex_source_text(Workspace* workspace, Arena* scratch, ByteSlice text) {
    return ex_source_file(workspace, scratch, SLICE_LIT("<rc>"), text);
}

/**
 * load and source the startup rc script unless skip_rc is set.
 *
 * @param workspace active editor workspace.
 * @param scratch temporary arena used while reading and executing the file.
 * @param custom_path optional explicit rc file path; empty uses the default location.
 * @param skip_rc true to skip loading any rc script.
 * @return success when skipped, missing by default, or sourced; otherwise an I/O or OOM error.
 */
[[nodiscard]] ExecStatus ex_load_rc(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice custom_path,
    bool skip_rc
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    if (skip_rc) {
        return STATUS_OK;
    }
    ByteBuffer* path = nullptr;
    ByteBuffer* data = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &path);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &data);
    }
    bool is_custom = custom_path.len > 0;
    ByteSlice target = custom_path;
    if (status != STATUS_OK) {
        goto cleanup;
    }
    if (!is_custom) {
        status = fs_rc_path(path);
        if (status == STATUS_ERR_NOT_FOUND) {
            status = STATUS_OK;
            goto cleanup;
        }
        if (status != STATUS_OK) {
            goto cleanup;
        }
        target = byte_buffer_slice(path);
    }
    status = fs_read_file(scratch, target, data);
    if (status == STATUS_ERR_NOT_FOUND && !is_custom) {
        status = STATUS_OK;
        goto cleanup;
    }
    if (status != STATUS_OK) {
        if (is_custom) {
            ws_set_error(workspace, "failed to load rc file");
        }
        goto cleanup;
    }
    status = ex_source_file(workspace, scratch, target, byte_buffer_slice(data));

cleanup:
    byte_buffer_destroy(data);
    byte_buffer_destroy(path);
    return status;
}
