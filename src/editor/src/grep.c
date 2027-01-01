/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2027-01-01
 */
#include "grep.h"

#include "buffer/text_source.h"
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/scheduler.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex_internal.h"
#include "picker.h"
#include "picker_internal.h"
#include "regex/regex.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u64 GREP_MAX_FILE_BYTES = 512ULL * 1024ULL;
static constexpr u64 GREP_BINARY_PROBE_BYTES = 8192ULL;
static constexpr u32 GREP_MAX_RESULTS = 2000U;
static constexpr u64 GREP_SNIPPET_MAX = 160ULL;
static constexpr u64 GREP_SCRATCH_CAP = 8192ULL;
static const char GREP_USAGE[] = "usage: :grep [pattern]";

typedef struct GrepJob GrepJob;

struct GrepJob {
    Allocator allocator;
    Regex* regex;
    PickerWalk* walk;
    RegexIter* iter;
    ByteBuffer* root_buf;
    ByteBuffer* rel_buf;
    ByteBuffer* open_buf;
    ByteBuffer* file_buf;
    ByteBuffer* label_buf;
    u64 prev_line_off;
    u64 scan_off;
    u32 cur_line;
    u32 match_count;
    bool have_prev;
    bool file_open;
    bool active;
};

/**
 * format an unsigned 32-bit decimal integer into out and return byte length.
 *
 * @param value integer value to format.
 * @param out caller buffer holding at least 16 bytes.
 * @return number of ASCII digit bytes written.
 */
[[nodiscard]] static u32 fmt_u32(u32 value, u8* out) {
    u8 rev[16];
    u32 count = 0U;
    do {
        rev[count] = narrow_u8('0' + (value % 10U));
        count += 1U;
        value /= 10U;
    } while (value > 0U);
    for (u32 index = 0U; index < count; index += 1U) {
        out[index] = rev[count - 1U - index];
    }
    return count;
}

/**
 * release per-file scan cursor and buffers after finishing or aborting a file.
 *
 * @param job grep job whose per-file state should be cleared, must not be null.
 */
static void grep_finish_file(GrepJob* job) {
    regex_iter_destroy(job->iter);
    job->iter = nullptr;
    byte_buffer_clear(job->rel_buf);
    byte_buffer_clear(job->open_buf);
    byte_buffer_clear(job->file_buf);
    job->prev_line_off = 0U;
    job->scan_off = 0U;
    job->cur_line = 0U;
    job->have_prev = false;
    job->file_open = false;
}

/**
 * release only the active regex and walker handles while preserving reusable grep buffers.
 *
 * @param job grep job to reset, must not be null.
 */
static void grep_stop_scan(GrepJob* job) {
    grep_finish_file(job);
    picker_walk_destroy(job->walk);
    job->walk = nullptr;
    regex_destroy(job->regex);
    job->regex = nullptr;
    job->match_count = 0U;
    job->active = false;
}

/**
 * cancel any active live grep job and release all owned resources.
 *
 * @param workspace workspace owning the grep state, must not be null.
 */
void grep_cancel(Workspace* workspace) {
    assert(workspace != nullptr);
    GrepJob* job = workspace->grep;
    if (job == nullptr) {
        return;
    }
    workspace->grep = nullptr;
    Allocator allocator = job->allocator;
    grep_stop_scan(job);
    byte_buffer_destroy(job->label_buf);
    byte_buffer_destroy(job->file_buf);
    byte_buffer_destroy(job->open_buf);
    byte_buffer_destroy(job->rel_buf);
    byte_buffer_destroy(job->root_buf);
    allocator_delete(allocator, GrepJob, job);
}

/**
 * report whether a live grep scan is still running in workspace.
 *
 * @param workspace workspace to inspect, must not be null.
 * @return true while additional files remain to be searched.
 */
[[nodiscard]] bool grep_is_active(const Workspace* workspace) {
    assert(workspace != nullptr);
    if (workspace->grep == nullptr) {
        return false;
    }
    return workspace->grep->active;
}

/**
 * lazily allocate the workspace grep job container.
 *
 * @param workspace active workspace owning the grep slot, must not be null.
 * @param out_job non-null output receiving the live job container.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus ensure_job(Workspace* workspace, GrepJob** out_job) {
    if (workspace->grep != nullptr) {
        *out_job = workspace->grep;
        return STATUS_OK;
    }
    GrepJob* job = nullptr;
    TRY(allocator_new(workspace->allocator, GrepJob, &job));
    job->allocator = workspace->allocator;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0U, &job->root_buf);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0U, &job->rel_buf);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0U, &job->open_buf);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0U, &job->file_buf);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0U, &job->label_buf);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(job->label_buf);
        byte_buffer_destroy(job->file_buf);
        byte_buffer_destroy(job->open_buf);
        byte_buffer_destroy(job->rel_buf);
        byte_buffer_destroy(job->root_buf);
        allocator_delete(workspace->allocator, GrepJob, job);
        return status;
    }
    workspace->grep = job;
    *out_job = job;
    return STATUS_OK;
}

/**
 * publish a regex compilation error message on workspace.
 *
 * @param workspace active workspace receiving the error status line.
 * @param kind regex error kind returned by regex_compile.
 */
static void report_regex_error(Workspace* workspace, RegexErrorKind kind) {
    ByteSlice msg = regex_error_message(kind);
    u8 buf[EDITOR_MESSAGE_CAP];
    ByteSlice prefix = SLICE_LIT("grep: ");
    u64 len = min_u64(prefix.len, sizeof(buf) - 1U);
    core_memcpy(buf, prefix.ptr, len);
    u64 copy_msg = min_u64(msg.len, sizeof(buf) - 1U - len);
    if (copy_msg > 0U) {
        core_memcpy(buf + len, msg.ptr, copy_msg);
        len += copy_msg;
    }
    buf[len] = '\0';
    ws_set_error(workspace, reinterpret_cast(const char*, buf));
}

/**
 * return true when the initial probe chunk contains a NUL byte.
 *
 * @param data file bytes read from disk.
 * @return true when data appears binary.
 */
[[nodiscard]] static bool is_binary_chunk(ByteSlice data) {
    u64 probe_len = min_u64(data.len, GREP_BINARY_PROBE_BYTES);
    u64 nul_pos = 0U;
    return slice_find_byte(slice_take(data, probe_len), 0U, &nul_pos);
}

/**
 * return true when byte is ASCII whitespace suitable for snippet trimming.
 *
 * @param byte input byte to classify.
 * @return true for space, tab, or carriage return.
 */
[[nodiscard]] static bool is_trim_ws(u8 byte) {
    if (byte == ' ' || byte == '\t') {
        return true;
    }
    return byte == '\r';
}

/**
 * extract the line containing match_start, trim leading and trailing whitespace, and cap length.
 *
 * @param content full file byte slice.
 * @param match_start byte offset of the match start inside content.
 * @param out_line_start non-null output receiving the byte offset of the line start.
 * @return trimmed snippet slice.
 */
[[nodiscard]] static ByteSlice extract_snippet(
    ByteSlice content,
    u64 match_start,
    u64* out_line_start
) {
    u64 line_start = match_start;
    while (line_start > 0U && content.ptr[line_start - 1U] != '\n') {
        line_start -= 1U;
    }
    u64 line_end = match_start;
    while (line_end < content.len && content.ptr[line_end] != '\n') {
        line_end += 1U;
    }
    *out_line_start = line_start;
    while (line_start < line_end && is_trim_ws(content.ptr[line_start])) {
        line_start += 1U;
    }
    while (line_end > line_start && is_trim_ws(content.ptr[line_end - 1U])) {
        line_end -= 1U;
    }
    u64 max_end = min_u64(line_end, line_start + GREP_SNIPPET_MAX);
    if (max_end < line_end) {
        while (max_end > line_start && (content.ptr[max_end] & 0xC0U) == 0x80U) {
            max_end -= 1U;
        }
    }
    return slice_sub(content, line_start, max_end);
}

typedef struct {
    ByteSlice open_path;
    u64 match_pos;
    u32 line;
    u32 column;
} GrepMatchSpec;

/**
 * append a formatted grep candidate record to the workspace picker state.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param spec match path, byte offset, and 1-based line/column descriptor.
 * @return success on completion, overflow, or an allocation error.
 */
[[nodiscard]] static ExecStatus push_grep_item(Workspace* workspace, const GrepMatchSpec* spec) {
    PickerState* picker = &workspace->picker;
    ByteSlice label = byte_buffer_slice(workspace->grep->label_buf);
    if (label.len > UINT32_MAX || spec->open_path.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(picker_ensure_buf(&picker->strings, picker->allocator));
    TRY(picker_ensure_buf(&picker->items, picker->allocator));
    TRY(picker_ensure_buf(&picker->matches, picker->allocator));
    u64 strings_len = byte_buffer_length(picker->strings);
    if (strings_len > static_cast(u64, UINT32_MAX) - label.len) {
        return STATUS_ERR_OVERFLOW;
    }
    if (strings_len + label.len > static_cast(u64, UINT32_MAX) - spec->open_path.len) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 item_idx = picker_item_count(picker);
    PickerItem item = {
        .label_off = narrow_u32(strings_len),
        .label_len = narrow_u32(label.len),
        .path_off = narrow_u32(strings_len + label.len),
        .path_len = narrow_u32(spec->open_path.len),
        .buffer_id = 0U,
        .pos = spec->match_pos,
        .line = spec->line,
        .col = spec->column,
    };
    TRY(byte_buffer_append(picker->strings, label));
    TRY(byte_buffer_append(picker->strings, spec->open_path));
    TRY(picker_append_raw(picker->items, &item, static_cast(u64, sizeof(item))));
    PickerMatch match = { .item_idx = item_idx, .score = 0 };
    return picker_append_raw(picker->matches, &match, static_cast(u64, sizeof(match)));
}

/**
 * format "rel_path:line:column: snippet" into job->label_buf.
 *
 * @param out destination byte buffer overwritten with the formatted label.
 * @param rel_path relative file path.
 * @param line 1-based line number.
 * @param column 1-based byte column.
 * @param snippet trimmed matching line text.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus format_match_label(
    ByteBuffer* out,
    ByteSlice rel_path,
    u32 line,
    u32 column,
    ByteSlice snippet
) {
    u8 digits[16];
    byte_buffer_clear(out);
    TRY(byte_buffer_append(out, rel_path));
    TRY(byte_buffer_append(out, SLICE_LIT(":")));
    u32 line_len = fmt_u32(line, digits);
    TRY(byte_buffer_append(out, slice_from_parts(digits, line_len)));
    TRY(byte_buffer_append(out, SLICE_LIT(":")));
    u32 col_len = fmt_u32(column, digits);
    TRY(byte_buffer_append(out, slice_from_parts(digits, col_len)));
    TRY(byte_buffer_append(out, SLICE_LIT(": ")));
    return byte_buffer_append(out, snippet);
}

/**
 * advance the walker to the next non-empty text file and initialize job's scan cursor.
 *
 * @param job active grep job owning the walker and per-file buffers.
 * @param scratch temporary arena used for directory traversal and file reads.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus open_next_grep_file(GrepJob* job, Arena* scratch) {
    ByteSlice rel_path = slice_empty();
    ByteSlice open_path = slice_empty();
    bool done = false;
    TRY(picker_walk_next_file(job->walk, scratch, &rel_path, &open_path, &done));
    if (done) {
        grep_stop_scan(job);
        return STATUS_OK;
    }
    byte_buffer_clear(job->file_buf);
    ExecStatus read_st = fs_read_prefix(scratch, open_path, GREP_MAX_FILE_BYTES, job->file_buf);
    if (read_st == STATUS_ERR_OOM) {
        return read_st;
    }
    if (read_st != STATUS_OK) {
        byte_buffer_clear(job->file_buf);
        return STATUS_OK;
    }
    ByteSlice content = byte_buffer_slice(job->file_buf);
    if (content.len == 0U || is_binary_chunk(content)) {
        byte_buffer_clear(job->file_buf);
        return STATUS_OK;
    }
    byte_buffer_clear(job->rel_buf);
    TRY(byte_buffer_append(job->rel_buf, rel_path));
    byte_buffer_clear(job->open_buf);
    TRY(byte_buffer_append(job->open_buf, open_path));
    TRY(regex_iter_create(job->allocator, job->regex, 0U, content.len, &job->iter));
    job->cur_line = 1U;
    job->scan_off = 0U;
    job->prev_line_off = 0U;
    job->have_prev = false;
    job->file_open = true;
    return STATUS_OK;
}

/**
 * advance scanning of the currently open file inside job until done or deadline expires.
 *
 * @param workspace active workspace owning the picker and grep state.
 * @param deadline monotonic deadline in nanoseconds, or zero for unlimited.
 * @param out_yielded output set true when scanning paused before EOF due to deadline.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus scan_file_matches(
    Workspace* workspace,
    u64 deadline,
    bool* out_yielded
) {
    *out_yielded = false;
    GrepJob* job = workspace->grep;
    ByteSlice content = byte_buffer_slice(job->file_buf);
    ByteSlice rel_path = byte_buffer_slice(job->rel_buf);
    ByteSlice open_path = byte_buffer_slice(job->open_buf);
    TextSource source = text_source_from_slice(&content);
    RegexBudget budget = { .max_bytes = UINT64_MAX, .deadline_ns = deadline };
    while (job->match_count < GREP_MAX_RESULTS) {
        RegexMatch match = { 0 };
        RegexStep step = regex_iter_next(job->iter, source, budget, &match);
        if (step == REGEX_STEP_MORE) {
            *out_yielded = true;
            return STATUS_OK;
        }
        if (step != REGEX_STEP_FOUND) {
            return STATUS_OK;
        }
        u64 start = match.group[0].start;
        while (job->scan_off < start) {
            if (content.ptr[job->scan_off] == '\n') {
                job->cur_line += 1U;
            }
            job->scan_off += 1U;
        }
        u64 line_start = 0U;
        ByteSlice snippet = extract_snippet(content, start, &line_start);
        if (!job->have_prev || line_start != job->prev_line_off) {
            job->have_prev = true;
            job->prev_line_off = line_start;
            u32 col = narrow_u32(start - line_start + 1U);
            TRY(format_match_label(job->label_buf, rel_path, job->cur_line, col, snippet));
            GrepMatchSpec spec = {
                .open_path = open_path,
                .match_pos = start,
                .line = job->cur_line,
                .column = col,
            };
            TRY(push_grep_item(workspace, &spec));
            job->match_count += 1U;
        }
        if (deadline != 0U && fs_monotonic_ns() >= deadline) {
            *out_yielded = true;
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

/**
 * advance an active live grep job within the supplied time budget in nanoseconds.
 *
 * @param workspace active workspace owning the grep state, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @param budget_ns time budget in nanoseconds for this slice.
 * @return success on completion, or an allocation error, which also ends the scan.
 */
[[nodiscard]] ExecStatus grep_step(Workspace* workspace, u64 now_ns, u64 budget_ns) {
    assert(workspace != nullptr);
    GrepJob* job = workspace->grep;
    if (job == nullptr || !job->active) {
        return STATUS_OK;
    }
    u8 scratch_mem[GREP_SCRATCH_CAP];
    Arena* scratch = nullptr;
    TRY(arena_create_fixed(
        (MutByteSlice){ .ptr = scratch_mem, .len = sizeof(scratch_mem) }, &scratch
    ));

    u64 deadline = 0U;
    if (budget_ns != UINT64_MAX) {
        if (budget_ns <= UINT64_MAX - now_ns) {
            deadline = now_ns + budget_ns;
        } else {
            deadline = UINT64_MAX;
        }
        if (deadline == 0U) {
            deadline = 1U;
        }
    }
    ExecStatus status = STATUS_OK;
    while (job->active && job->match_count < GREP_MAX_RESULTS) {
        arena_reset(scratch);
        if (!job->file_open) {
            status = open_next_grep_file(job, scratch);
            if (status != STATUS_OK || !job->active) {
                break;
            }
            if (!job->file_open) {
                if (deadline != 0U && fs_monotonic_ns() >= deadline) {
                    break;
                }
                continue;
            }
        }
        bool yielded = false;
        status = scan_file_matches(workspace, deadline, &yielded);
        if (status != STATUS_OK || yielded) {
            break;
        }
        grep_finish_file(job);
        if (deadline != 0U && fs_monotonic_ns() >= deadline) {
            break;
        }
    }
    if (status != STATUS_OK || job->match_count >= GREP_MAX_RESULTS) {
        grep_stop_scan(job);
    }
    arena_destroy(scratch);
    return status;
}

/**
 * clear picker item and match lists while preserving the active query text.
 *
 * @param picker picker state to clear, must not be null.
 */
static void clear_results_keep_query(PickerState* picker) {
    byte_buffer_clear(picker->strings);
    byte_buffer_clear(picker->items);
    byte_buffer_clear(picker->matches);
    picker->selected = 0U;
    picker->scroll_top = 0U;
}

/**
 * compile pattern, create a walker over job->root_buf, and execute the first slice.
 *
 * @param workspace active workspace owning the picker and grep state.
 * @param job live grep job container.
 * @param pattern regex pattern to compile and search.
 * @param out_bad_regex optional output set true on invalid regex syntax.
 * @return success on completion, STATUS_ERR_INVALID for bad regex, or an allocation error.
 */
[[nodiscard]] static ExecStatus begin_scan(
    Workspace* workspace,
    GrepJob* job,
    ByteSlice pattern,
    bool* out_bad_regex
) {
    if (out_bad_regex != nullptr) {
        *out_bad_regex = false;
    }
    grep_stop_scan(job);
    Regex* regex = nullptr;
    RegexError err = { 0 };
    ExecStatus status = regex_compile(job->allocator, pattern, &regex, &err);
    if (status == STATUS_ERR_INVALID) {
        if (out_bad_regex != nullptr) {
            *out_bad_regex = true;
        }
        report_regex_error(workspace, err.kind);
        return status;
    }
    if (status != STATUS_OK) {
        return status;
    }
    PickerWalk* walk = nullptr;
    status = picker_walk_create(job->allocator, byte_buffer_slice(job->root_buf), &walk);
    if (status != STATUS_OK) {
        regex_destroy(regex);
        return status;
    }
    job->regex = regex;
    job->walk = walk;
    job->match_count = 0U;
    job->active = true;
    return grep_step(workspace, fs_monotonic_ns(), DEFAULT_STEP_BUDGET_NS);
}

/**
 * open the live grep picker rooted at root_dir and start searching pattern when non-empty.
 *
 * @param workspace active workspace owning the picker and grep state, must not be null.
 * @param scratch temporary arena used for initial directory probing, must not be null.
 * @param pattern regex pattern to search, or empty to open the prompt awaiting input.
 * @param root_dir directory root to traverse; empty or "." searches the current directory.
 * @return success on completion, STATUS_ERR_INVALID for an invalid regex, or an allocation error.
 */
[[nodiscard]] ExecStatus grep_open(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice pattern,
    ByteSlice root_dir
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    static_cast(void, scratch);

    GrepJob* job = nullptr;
    TRY(ensure_job(workspace, &job));
    grep_stop_scan(job);
    byte_buffer_clear(job->root_buf);
    if (root_dir.len > 0U) {
        TRY(byte_buffer_append(job->root_buf, root_dir));
    }

    if (pattern.len > 0U) {
        Regex* compiled = nullptr;
        RegexError err = { 0 };
        ExecStatus compile_st = regex_compile(job->allocator, pattern, &compiled, &err);
        if (compile_st == STATUS_ERR_INVALID) {
            report_regex_error(workspace, err.kind);
            return STATUS_ERR_INVALID;
        }
        if (compile_st != STATUS_OK) {
            return compile_st;
        }
        regex_destroy(compiled);
    }

    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0U, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0U, &items);
    }
    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_GREP, &strings, &items);
    }
    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    if (status != STATUS_OK) {
        return status;
    }
    if (pattern.len == 0U) {
        return STATUS_OK;
    }
    TRY(picker_ensure_buf(&workspace->picker.query, workspace->picker.allocator));
    TRY(byte_buffer_append(workspace->picker.query, pattern));
    workspace->picker.cursor = narrow_u32(pattern.len);
    return begin_scan(workspace, job, pattern, nullptr);
}

/**
 * restart an active live grep session against a new query pattern while keeping the picker open.
 *
 * @param workspace active workspace owning the grep picker, must not be null.
 * @param scratch temporary arena used for initial stepping, must not be null.
 * @param pattern updated regex pattern from the picker query bar.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus grep_restart_query(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice pattern
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    static_cast(void, scratch);

    GrepJob* job = nullptr;
    TRY(ensure_job(workspace, &job));
    clear_results_keep_query(&workspace->picker);
    if (pattern.len == 0U) {
        grep_stop_scan(job);
        return STATUS_OK;
    }
    bool bad_regex = false;
    ExecStatus status = begin_scan(workspace, job, pattern, &bad_regex);
    if (bad_regex) {
        return STATUS_OK;
    }
    return status;
}

/**
 * execute the :grep ex command with an optional raw regex pattern argument.
 *
 * @param context workspace handle bound at command registration time.
 * @param command active ex command execution context.
 * @return success on completion, or a non-OOM error message status.
 */
[[nodiscard]] static ExecStatus cmd_grep(void* context, const ExCmdCtx* command) {
    Workspace* workspace = static_cast(Workspace*, context);
    ByteSlice pattern = slice_empty();
    if (command->command->arg_count > 0U) {
        pattern = command->command->args[0];
    }
    return grep_open(workspace, command->scratch, pattern, slice_empty());
}

/**
 * register the :grep command dynamically in registry with workspace as its context.
 *
 * @param registry non-null command registry handle.
 * @param workspace non-null workspace handle bound to the command callback.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus grep_register(CommandRegistry* registry, Workspace* workspace) {
    assert(registry != nullptr);
    assert(workspace != nullptr);
    CmdSpec spec = {
        .name = SLICE_LIT("grep"),
        .min_args = 0U,
        .max_args = 1U,
        .flags = EX_CMD_RAW_TAIL,
        .usage = slice_from_cstr(GREP_USAGE),
        .complete_kind = EX_ARG_NONE,
        .run = cmd_grep,
        .context = workspace,
        .is_dynamic = false,
    };
    return cmd_reg_add(registry, &spec);
}
