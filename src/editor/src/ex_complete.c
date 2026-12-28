/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "ex.h"
#include "ex_internal.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "lsp/feature.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 EX_CAND_CAP = 512U;
static constexpr u32 EX_MAX_COMP_TOKENS = 4U;

typedef struct {
    u64 token_start;
    u8 quote_char;
} CandContext;

/**
 * clear active completion cycling state without erasing the prompt text.
 *
 * @param workspace active editor workspace.
 */
void ex_reset_comp(Workspace* workspace) {
    workspace->prompt.completing = false;
    workspace->prompt.filled = false;
    byte_buffer_clear(workspace->prompt.seed);
    workspace->prompt.match_idx = 0;
}
/**
 * copy one completion candidate into the candidate list when capacity remains.
 *
 * @param list destination candidate list.
 * @param arena arena backing the copied slice.
 * @param text candidate bytes to copy.
 * @return success on success or when full, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cand_push(ExCandList* list, Arena* arena, ByteSlice text) {
    if (list->count >= list->capacity) {
        return STATUS_OK;
    }
    ByteSlice copy = slice_empty();
    TRY(arena_copy_slice(arena, text, &copy));
    list->items[list->count] = copy;
    list->count += 1U;
    return STATUS_OK;
}

/**
 * concatenate three slices into one completion candidate when capacity remains.
 *
 * @param list destination candidate list.
 * @param arena arena backing the joined slice.
 * @param prefix first slice part.
 * @param middle second slice part.
 * @param suffix third slice part.
 * @return success on success or when full, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cand_join(
    ExCandList* list,
    Arena* arena,
    ByteSlice prefix,
    ByteSlice middle,
    ByteSlice suffix
) {
    if (list->count >= list->capacity) {
        return STATUS_OK;
    }
    u64 total = prefix.len + middle.len + suffix.len;
    u64 alloc_len = 1U;
    if (total > 0) {
        alloc_len = total;
    }
    void* raw = nullptr;
    TRY(arena_alloc(arena, alloc_len, 1U, &raw));
    u8* target = raw;
    if (prefix.len > 0) {
        core_memcpy(target, prefix.ptr, prefix.len);
    }
    if (middle.len > 0) {
        core_memcpy(target + prefix.len, middle.ptr, middle.len);
    }
    if (suffix.len > 0) {
        core_memcpy(target + prefix.len + middle.len, suffix.ptr, suffix.len);
    }
    list->items[list->count] = slice_from_parts(target, total);
    list->count += 1U;
    return STATUS_OK;
}

/**
 * compare two byte slices lexicographically.
 *
 * @param left first slice.
 * @param right second slice.
 * @return negative, zero, or positive ordering value.
 */
static i32 compare_slice(ByteSlice left, ByteSlice right) {
    u64 min_len = min_u64(left.len, right.len);
    for (u64 index = 0; index < min_len; index += 1U) {
        if (left.ptr[index] != right.ptr[index]) {
            if (left.ptr[index] < right.ptr[index]) {
                return -1;
            }
            return 1;
        }
    }
    if (left.len == right.len) {
        return 0;
    }
    if (left.len < right.len) {
        return -1;
    }
    return 1;
}

/**
 * restore the max-heap invariant starting at index within items[0..end).
 *
 * @param items slice array being sorted.
 * @param start subtree root index.
 * @param end exclusive heap boundary.
 */
static void sift_down(ByteSlice* items, u32 start, u32 end) {
    u32 root = start;
    while (root * 2U + 1U < end) {
        u32 child = root * 2U + 1U;
        if (child + 1U < end && compare_slice(items[child], items[child + 1U]) < 0) {
            child += 1U;
        }
        if (compare_slice(items[root], items[child]) >= 0) {
            return;
        }
        ByteSlice swap = items[root];
        items[root] = items[child];
        items[child] = swap;
        root = child;
    }
}

/**
 * sort a slice array lexicographically in place using heapsort.
 *
 * @param items slice array to sort.
 * @param count number of entries in items.
 */
void ex_sort_slices(ByteSlice* items, u32 count) {
    if (count < 2U) {
        return;
    }
    for (u32 start = count / 2U; start > 0; start -= 1U) {
        sift_down(items, start - 1U, count);
    }
    for (u32 end = count; end > 1U; end -= 1U) {
        ByteSlice swap = items[0];
        items[0] = items[end - 1U];
        items[end - 1U] = swap;
        sift_down(items, 0, end - 1U);
    }
}

/**
 * complete filesystem path entries matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_complete_paths(const ExCompleteCtx* context) {
    ByteSlice prefix = context->prefix;
    u64 last_slash = UINT64_MAX;
    for (u64 index = prefix.len; index > 0; index -= 1U) {
        if (prefix.ptr[index - 1U] == '/') {
            last_slash = index - 1U;
            break;
        }
    }
    ByteSlice dir_part = slice_empty();
    ByteSlice open_dir = SLICE_LIT(".");
    ByteSlice name_prefix = prefix;
    if (last_slash != UINT64_MAX) {
        dir_part = slice_sub(prefix, 0, last_slash + 1U);
        if (last_slash == 0) {
            open_dir = SLICE_LIT("/");
        } else {
            open_dir = slice_sub(prefix, 0, last_slash);
        }
        name_prefix = slice_drop(prefix, last_slash + 1U);
    }
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    ExecStatus status = byte_buffer_create(context->workspace->allocator, 0, &names);
    if (status == STATUS_OK) {
        status = byte_buffer_create(context->workspace->allocator, 0, &entries);
    }
    if (status == STATUS_OK) {
        status = fs_list_dir(context->frame, open_dir, names, entries);
    }
    if (status == STATUS_OK) {
        u64 count = byte_buffer_length(entries) / static_cast(u64, sizeof(FsDirEntry));
        const FsDirEntry* records = reinterpret_cast(
            const FsDirEntry*, reinterpret_cast(const void*, byte_buffer_data(entries))
        );
        const u8* name_bytes = byte_buffer_data(names);
        for (u64 index = 0; index < count; index += 1U) {
            ByteSlice name =
                slice_from_parts(name_bytes + records[index].name_off, records[index].name_len);
            if (!slice_starts_with(name, name_prefix)) {
                continue;
            }
            ByteSlice suffix = slice_empty();
            if (records[index].is_dir) {
                suffix = SLICE_LIT("/");
            }
            status = ex_cand_join(context->list, context->frame, dir_part, name, suffix);
            if (status != STATUS_OK) {
                break;
            }
        }
    } else if (status != STATUS_ERR_OOM) {
        status = STATUS_OK;
    }
    byte_buffer_destroy(entries);
    byte_buffer_destroy(names);
    return status;
}

/**
 * return true when name matches a built-in selectable syntax lexer.
 *
 * @param name language name slice.
 * @return true when a built-in lexer uses name.
 */
static bool is_builtin_lexer(ByteSlice name) {
    u32 count = lexer_selectable_count();
    for (u32 index = 0; index < count; index += 1U) {
        if (slice_eq(name, lexer_name(lexer_selectable(index)))) {
            return true;
        }
    }
    return false;
}

/**
 * complete registered grammar language names matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @param syntax_only true to restrict results to loaded non-builtin grammar languages.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_complete_langs(const ExCompleteCtx* context, bool syntax_only) {
    const Workspace* workspace = context->workspace;
    for (GrammarId id = grammar_next_id(workspace->grammars, GRAMMAR_NULL); !grammar_id_is_null(id);
         id = grammar_next_id(workspace->grammars, id)) {
        ByteSlice name = grammar_lang_name(workspace->grammars, id);
        if (syntax_only) {
            bool loaded = grammar_lang_is_loaded(workspace->grammars, id);
            if (!loaded || is_builtin_lexer(name)) {
                continue;
            }
        }
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
    }
    return STATUS_OK;
}

/**
 * tokenize a completion seed up to four tokens, recording the final token start and quote.
 *
 * @param seed prompt bytes up to the cursor.
 * @param output arena-backed buffer holding decoded token bytes.
 * @param tokens output array storing up to EX_MAX_COMP_TOKENS slices.
 * @param out_ctx destination receiving token_start and quote_char.
 * @param out_total destination receiving total token count encountered.
 * @param out_trailing destination set true when seed ended with whitespace or was empty.
 * @return number of slices stored in tokens.
 */
static u32 scan_seed_tokens(
    ExArgScan* scan,
    ExTokBuf* output,
    ByteSlice* tokens,
    CandContext* out_ctx,
    u32* out_counts
) {
    u32 stored = 0;
    u32 total = 0;
    u64 last_start = scan->cursor;
    u8 last_quote = 0;
    bool trailing = scan->cursor >= scan->line.len;
    while (scan->cursor < scan->line.len) {
        while (scan->cursor < scan->line.len && ex_is_space(scan->line.ptr[scan->cursor])) {
            scan->cursor += 1U;
        }
        if (scan->cursor >= scan->line.len) {
            trailing = true;
            break;
        }
        trailing = false;
        u64 token_start = scan->cursor;
        u8 quote = 0;
        u64 byte_start = output->used;
        bool is_map_cmd = stored >= 1U && slice_eq(tokens[0], SLICE_LIT("map"));
        bool map_rhs = is_map_cmd && total == 3U;
        if (total == 0U) {
            while (scan->cursor < scan->line.len && !ex_is_space(scan->line.ptr[scan->cursor])) {
                output->data[output->used] = scan->line.ptr[scan->cursor];
                output->used += 1U;
                scan->cursor += 1U;
            }
        } else if (map_rhs && scan->line.ptr[scan->cursor] == ':') {
            u64 rem_len = scan->line.len - scan->cursor;
            core_memcpy(output->data + output->used, scan->line.ptr + scan->cursor, rem_len);
            output->used += rem_len;
            scan->cursor = scan->line.len;
        } else {
            u8 first = scan->line.ptr[scan->cursor];
            if (first == '\'' || first == '"') {
                quote = first;
            }
            ByteSlice dummy = slice_empty();
            [[maybe_unused]] ExecStatus scan_status = ex_scan_arg(scan, output, nullptr, &dummy);
        }
        last_start = token_start;
        last_quote = quote;
        if (stored < EX_MAX_COMP_TOKENS) {
            tokens[stored] = slice_from_parts(output->data + byte_start, output->used - byte_start);
            stored += 1U;
        }
        total += 1U;
    }
    out_ctx->token_start = last_start;
    out_ctx->quote_char = last_quote;
    out_counts[0] = total;
    out_counts[1] = static_cast(u32, trailing);
    return stored;
}

/**
 * gather completion candidates matching seed into list.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena for candidate storage.
 * @param seed prompt bytes up to the cursor.
 * @param out_ctx destination receiving token start and quote metadata.
 * @param list destination candidate list.
 * @return success on success, or an OOM error.
 */
static ExecStatus gather_candidates(
    const Workspace* workspace,
    Arena* frame,
    ByteSlice seed,
    CandContext* out_ctx,
    ExCandList* list
) {
    u64 start = 0;
    while (start < seed.len && ex_is_space(seed.ptr[start])) {
        start += 1U;
    }
    if (start < seed.len && seed.ptr[start] == ':') {
        start += 1U;
        while (start < seed.len && ex_is_space(seed.ptr[start])) {
            start += 1U;
        }
    }
    void* raw = nullptr;
    TRY(arena_alloc(frame, seed.len + 1U, 1U, &raw));
    ExArgScan scan = { .line = seed, .cursor = start, .strict = false };
    ExTokBuf output = { .data = raw, .used = 0 };
    ByteSlice tokens[EX_MAX_COMP_TOKENS] = { 0 };
    u32 counts[2] = { 0 };
    u32 token_count = scan_seed_tokens(&scan, &output, tokens, out_ctx, counts);
    u32 total = counts[0];
    bool trailing = counts[1] != 0U;
    u32 token_index = 0;
    ByteSlice prefix = slice_empty();
    if (trailing) {
        token_index = total;
        out_ctx->token_start = seed.len;
        out_ctx->quote_char = 0;
    } else {
        if (total > 0) {
            token_index = total - 1U;
        }
        if (token_index < EX_MAX_COMP_TOKENS && token_index < token_count) {
            prefix = tokens[token_index];
        }
    }
    ExCompleteCtx context = {
        .workspace = workspace,
        .list = list,
        .frame = frame,
        .prefix = prefix,
    };
    if (token_index == 0) {
        return ex_cmd_complete_name(&context);
    }
    return ex_cmd_complete_arg(&context, tokens, token_count, token_index);
}

/**
 * copy prompt bytes before the cursor into the saved completion seed buffer.
 *
 * @param workspace active editor workspace.
 * @return success on success, or an OOM error.
 */
static ExecStatus capture_seed(Workspace* workspace) {
    byte_buffer_clear(workspace->prompt.seed);
    if (workspace->prompt.cursor == 0) {
        return STATUS_OK;
    }
    TRY(ex_ensure_buf(&workspace->prompt.seed, workspace->allocator));
    return byte_buffer_append(
        workspace->prompt.seed,
        slice_from_parts(byte_buffer_data(workspace->prompt.text), workspace->prompt.cursor)
    );
}

/**
 * allocate a temporary candidate list and populate it for the saved prompt seed.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena backing candidates.
 * @param list destination candidate list.
 * @param out_ctx destination receiving token start and quote metadata.
 * @return success on success, or an OOM error.
 */
static ExecStatus gather_for_seed(
    const Workspace* workspace,
    Arena* frame,
    ExCandList* list,
    CandContext* out_ctx
) {
    void* raw = nullptr;
    TRY(arena_alloc(frame, EX_CAND_CAP * static_cast(u64, sizeof(ByteSlice)), 8U, &raw));
    *list = (ExCandList){ .items = raw, .count = 0, .capacity = EX_CAND_CAP };
    ByteSlice seed = byte_buffer_slice(workspace->prompt.seed);
    return gather_candidates(workspace, frame, seed, out_ctx, list);
}

/**
 * serialize a candidate list into the workspace prompt popup cache.
 *
 * @param workspace active editor workspace.
 * @param list gathered candidate list.
 * @param token_start byte offset where the completed token begins.
 * @return success on success, or an OOM error.
 */
static ExecStatus cache_store(Workspace* workspace, const ExCandList* list, u64 token_start) {
    byte_buffer_clear(workspace->prompt.cands);
    workspace->prompt.cand_count = 0;
    workspace->prompt.cand_token = narrow_u32(token_start);
    if (list->count > 0) {
        TRY(ex_ensure_buf(&workspace->prompt.cands, workspace->allocator));
    }
    for (u32 index = 0; index < list->count; index += 1U) {
        u32 length = narrow_u32(list->items[index].len);
        ExecStatus status = byte_buffer_append(
            workspace->prompt.cands,
            slice_from_parts(reinterpret_cast(const u8*, &length), static_cast(u64, sizeof(length)))
        );
        if (status == STATUS_OK && length > 0) {
            status = byte_buffer_append(
                workspace->prompt.cands, slice_from_parts(list->items[index].ptr, length)
            );
        }
        if (status != STATUS_OK) {
            byte_buffer_clear(workspace->prompt.cands);
            workspace->prompt.cand_count = 0;
            return status;
        }
        workspace->prompt.cand_count += 1U;
    }
    return STATUS_OK;
}

/**
 * refresh the cached completion popup entries for the current prompt cursor.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @return success on success, or an OOM error.
 */
ExecStatus ex_cache_refresh(Workspace* workspace, Arena* frame) {
    TRY(capture_seed(workspace));
    ArenaMark mark = arena_mark(frame);
    ExCandList list = { 0 };
    CandContext context = { 0 };
    ExecStatus status = gather_for_seed(workspace, frame, &list, &context);
    if (status == STATUS_OK) {
        status = cache_store(workspace, &list, context.token_start);
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * report whether a candidate requires quoting inside the command prompt.
 *
 * @param text candidate bytes to inspect.
 * @return true when text contains whitespace, quotes, or backslashes.
 */
static bool needs_quotes(ByteSlice text) {
    for (u64 index = 0; index < text.len; index += 1U) {
        u8 byte = text.ptr[index];
        if (ex_is_space(byte) || byte == '"') {
            return true;
        }
        if (byte == '\'' || byte == '\\') {
            return true;
        }
    }
    return false;
}

/**
 * append a candidate slice to the prompt buffer with minimal quoting and escaping.
 *
 * @param target destination prompt text buffer.
 * @param chosen candidate bytes to insert.
 * @param open_quote quote byte already opening the token, or zero.
 * @return success on success, or an OOM error.
 */
static ExecStatus append_candidate(ByteBuffer* target, ByteSlice chosen, u8 open_quote) {
    u8 quote = open_quote;
    if (quote == 0 && needs_quotes(chosen)) {
        quote = '"';
    }
    if (quote == '\'' && slice_contains_byte(chosen, '\'')) {
        quote = '"';
    }
    if (quote == 0) {
        if (chosen.len == 0) {
            return STATUS_OK;
        }
        return byte_buffer_append(target, chosen);
    }
    TRY(byte_buffer_append(target, slice_from_parts(&quote, 1U)));
    ExecStatus status = STATUS_OK;
    if (quote == '\'') {
        if (chosen.len > 0) {
            status = byte_buffer_append(target, chosen);
        }
    } else {
        for (u64 index = 0; status == STATUS_OK && index < chosen.len; index += 1U) {
            u8 byte = chosen.ptr[index];
            if (byte == '"' || byte == '\\') {
                u8 escaped[2] = { '\\', byte };
                status = byte_buffer_append(target, slice_from_parts(escaped, 2U));
            } else if (byte == '\n') {
                status = byte_buffer_append(target, SLICE_LIT("\\n"));
            } else if (byte == '\t') {
                status = byte_buffer_append(target, SLICE_LIT("\\t"));
            } else if (byte == '\r') {
                status = byte_buffer_append(target, SLICE_LIT("\\r"));
            } else {
                status = byte_buffer_append(target, slice_from_parts(&byte, 1U));
            }
        }
    }
    bool is_dir = chosen.len > 0 && chosen.ptr[chosen.len - 1U] == '/';
    if (status == STATUS_OK && !is_dir) {
        status = byte_buffer_append(target, slice_from_parts(&quote, 1U));
    }
    return status;
}

/**
 * replace the active prompt token with candidate index while preserving trailing text.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena holding the trailing text copy.
 * @param list gathered candidate list.
 * @param context token start and quote metadata.
 * @param index candidate index to insert.
 * @return success on success, or an OOM error.
 */
static ExecStatus fill_candidate(
    Workspace* workspace,
    Arena* frame,
    const ExCandList* list,
    CandContext context,
    u32 index
) {
    ByteSlice chosen = list->items[index];
    u64 text_len = byte_buffer_length(workspace->prompt.text);
    u64 tail_len = text_len - workspace->prompt.cursor;
    ByteSlice tail = slice_empty();
    if (tail_len > 0) {
        ByteSlice src = slice_from_parts(
            byte_buffer_data(workspace->prompt.text) + workspace->prompt.cursor, tail_len
        );
        TRY(arena_copy_slice(frame, src, &tail));
    }
    TRY(ex_ensure_buf(&workspace->prompt.text, workspace->allocator));
    TRY(byte_buffer_resize(workspace->prompt.text, context.token_start));
    TRY(append_candidate(workspace->prompt.text, chosen, context.quote_char));
    u32 new_cursor = narrow_u32(byte_buffer_length(workspace->prompt.text));
    if (tail.len > 0) {
        TRY(byte_buffer_append(workspace->prompt.text, tail));
    }
    workspace->prompt.cursor = new_cursor;
    return STATUS_OK;
}

/**
 * compute the next candidate index when cycling forward or backward.
 *
 * @param current current highlighted index.
 * @param count total number of candidates, must be nonzero.
 * @param active true when already cycling through candidates.
 * @param backward true to move backward.
 * @return wrapped candidate index.
 */
static u32 next_match_index(u32 current, u32 count, bool active, bool backward) {
    if (!active) {
        if (backward) {
            return count - 1U;
        }
        return 0;
    }
    if (backward) {
        return (current % count + count - 1U) % count;
    }
    return (current + 1U) % count;
}

/**
 * advance tab completion and insert the selected candidate into the prompt.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @param backward true for shift-tab cycling.
 * @return success on success, or an OOM error.
 */
ExecStatus ex_prompt_comp(Workspace* workspace, Arena* frame, bool backward) {
    bool was_active = workspace->prompt.completing;
    if (!was_active) {
        TRY(capture_seed(workspace));
        workspace->prompt.match_idx = 0;
    }
    ArenaMark mark = arena_mark(frame);
    ExCandList list = { 0 };
    CandContext context = { 0 };
    ExecStatus status = gather_for_seed(workspace, frame, &list, &context);
    if (status != STATUS_OK || list.count == 0) {
        if (!was_active) {
            ex_reset_comp(workspace);
        }
        arena_rewind(frame, mark);
        return status;
    }
    u32 next_idx = next_match_index(workspace->prompt.match_idx, list.count, was_active, backward);
    workspace->prompt.match_idx = next_idx;
    workspace->prompt.completing = true;
    workspace->prompt.filled = true;
    workspace->prompt.popup_hidden = false;
    if (!was_active) {
        status = cache_store(workspace, &list, context.token_start);
    }
    if (status == STATUS_OK) {
        status = fill_candidate(workspace, frame, &list, context, next_idx);
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * report whether automatic completion popups are enabled for the active prompt.
 *
 * @param workspace active editor workspace.
 * @return true when command mode, command prompt, and auto_completion are active.
 */
bool ex_popup_enabled(const Workspace* workspace) {
    if (workspace->modal.mode != MODE_COMMAND || workspace->prompt.kind != PROMPT_COMMAND) {
        return false;
    }
    return workspace->options.auto_completion;
}

/**
 * report whether the command prompt completion popup should be displayed.
 *
 * @param workspace active editor workspace to inspect.
 * @return true when the completion popup is visible.
 */
bool ex_popup_visible(const Workspace* workspace) {
    assert(workspace != nullptr);
    if (!ex_popup_enabled(workspace) || workspace->prompt.cand_count == 0) {
        return false;
    }
    if (workspace->prompt.popup_hidden) {
        return false;
    }
    return byte_buffer_length(workspace->prompt.text) > 0 || workspace->prompt.completing;
}

/**
 * move the popup highlight without overwriting the prompt text yet.
 *
 * @param workspace active editor workspace.
 * @param backward true to highlight the previous candidate.
 * @return success on success, or an OOM error.
 */
ExecStatus ex_prompt_mark(Workspace* workspace, bool backward) {
    u32 count = workspace->prompt.cand_count;
    if (count == 0) {
        return STATUS_OK;
    }
    bool was_active = workspace->prompt.completing;
    if (!was_active) {
        TRY(capture_seed(workspace));
        workspace->prompt.completing = true;
        workspace->prompt.filled = false;
    }
    workspace->prompt.match_idx =
        next_match_index(workspace->prompt.match_idx, count, was_active, backward);
    workspace->prompt.popup_hidden = false;
    return STATUS_OK;
}

/**
 * insert the currently highlighted popup candidate and hide the popup.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @return success on success, or an OOM error.
 */
ExecStatus ex_accept_mark(Workspace* workspace, Arena* frame) {
    ArenaMark mark = arena_mark(frame);
    ExCandList list = { 0 };
    CandContext context = { 0 };
    ExecStatus status = gather_for_seed(workspace, frame, &list, &context);
    if (status == STATUS_OK && workspace->prompt.match_idx < list.count) {
        status = fill_candidate(workspace, frame, &list, context, workspace->prompt.match_idx);
    }
    arena_rewind(frame, mark);
    ex_reset_comp(workspace);
    workspace->prompt.popup_hidden = true;
    return status;
}

/**
 * highlight a completion popup candidate and optionally accept it into the prompt.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena used when accepting the candidate.
 * @param index zero-based candidate index inside the popup.
 * @param accept true to fill the candidate into the prompt as if enter were pressed.
 * @return success on success, or an allocation error.
 */
[[nodiscard]] ExecStatus ex_prompt_click(
    Workspace* workspace,
    Arena* frame,
    u32 index,
    bool accept
) {
    assert(workspace != nullptr);
    if (!ex_popup_visible(workspace) || index >= workspace->prompt.cand_count) {
        return STATUS_OK;
    }
    if (!workspace->prompt.completing) {
        TRY(capture_seed(workspace));
        workspace->prompt.completing = true;
        workspace->prompt.filled = false;
    }
    workspace->prompt.match_idx = index;
    workspace->prompt.popup_hidden = false;
    if (accept) {
        return ex_accept_mark(workspace, frame);
    }
    return STATUS_OK;
}
/**
 * map a prompt kind to its history ring buffer category.
 *
 * @param kind active prompt kind.
 * @param out_kind destination receiving the history category.
 * @return true when kind records history entries.
 */
static bool hist_category(PromptKind kind, PromptHistKind* out_kind) {
    switch (kind) {
    case PROMPT_COMMAND:
        *out_kind = PROMPT_HIST_COMMAND;
        return true;
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        *out_kind = PROMPT_HIST_SEARCH;
        return true;
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
        *out_kind = PROMPT_HIST_FILTER;
        return true;
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
        return false;
    }
    return false;
}

/**
 * append text to the prompt history ring, deduplicating consecutive matches.
 *
 * @param workspace active editor workspace.
 * @param kind prompt variant whose history ring is updated.
 * @param text entry bytes to record.
 * @return success on success, or an OOM error.
 */
ExecStatus ex_history_push(Workspace* workspace, PromptKind kind, ByteSlice text) {
    if (text.len == 0) {
        return STATUS_OK;
    }
    PromptHistKind category = PROMPT_HIST_COMMAND;
    if (!hist_category(kind, &category)) {
        return STATUS_OK;
    }
    PromptHistory* history = &workspace->prompt_hist[category];
    if (history->count > 0U) {
        u32 newest = (history->head + history->count - 1U) % PROMPT_HIST_CAP;
        if (slice_eq(byte_buffer_slice(history->entries[newest]), text)) {
            return STATUS_OK;
        }
    }
    u32 slot_index = 0U;
    if (history->count < PROMPT_HIST_CAP) {
        slot_index = (history->head + history->count) % PROMPT_HIST_CAP;
        history->count += 1U;
    } else {
        slot_index = history->head;
        history->head = (history->head + 1U) % PROMPT_HIST_CAP;
    }
    TRY(ex_ensure_buf(&history->entries[slot_index], workspace->allocator));
    byte_buffer_clear(history->entries[slot_index]);
    return byte_buffer_append(history->entries[slot_index], text);
}

/**
 * replace prompt text with text and hide any active completion popup.
 *
 * @param workspace active editor workspace.
 * @param text replacement prompt bytes.
 * @return success on success, or an OOM error.
 */
static ExecStatus set_prompt_text(Workspace* workspace, ByteSlice text) {
    byte_buffer_clear(workspace->prompt.text);
    if (text.len > 0) {
        TRY(ex_ensure_buf(&workspace->prompt.text, workspace->allocator));
        TRY(byte_buffer_append(workspace->prompt.text, text));
    }
    workspace->prompt.cursor = narrow_u32(byte_buffer_length(workspace->prompt.text));
    workspace->prompt.edit_gen += 1U;
    ex_reset_comp(workspace);
    byte_buffer_clear(workspace->prompt.cands);
    workspace->prompt.cand_count = 0;
    workspace->prompt.popup_hidden = true;
    return STATUS_OK;
}

/**
 * step backward or forward through prompt history while preserving the draft line.
 *
 * @param workspace active editor workspace.
 * @param move_up true to step to an older entry, false for newer.
 * @return success on success, or an OOM error.
 */
ExecStatus ex_history_step(Workspace* workspace, bool move_up) {
    PromptHistKind category = PROMPT_HIST_COMMAND;
    if (!hist_category(workspace->prompt.kind, &category)) {
        return STATUS_OK;
    }
    const PromptHistory* history = &workspace->prompt_hist[category];
    if (move_up) {
        if (history->count == 0U) {
            return STATUS_OK;
        }
        if (workspace->prompt.hist_cursor < 0) {
            byte_buffer_clear(workspace->prompt.draft);
            if (byte_buffer_length(workspace->prompt.text) > 0) {
                TRY(ex_ensure_buf(&workspace->prompt.draft, workspace->allocator));
                TRY(byte_buffer_append(
                    workspace->prompt.draft, byte_buffer_slice(workspace->prompt.text)
                ));
            }
            workspace->prompt.hist_cursor = narrow_i32(static_cast(u64, history->count) - 1U);
        } else if (workspace->prompt.hist_cursor > 0) {
            workspace->prompt.hist_cursor -= 1;
        } else {
            return STATUS_OK;
        }
        u32 offset = static_cast(u32, workspace->prompt.hist_cursor);
        u32 phys = (history->head + offset) % PROMPT_HIST_CAP;
        return set_prompt_text(workspace, byte_buffer_slice(history->entries[phys]));
    }
    if (workspace->prompt.hist_cursor < 0) {
        return STATUS_OK;
    }
    if (static_cast(u32, workspace->prompt.hist_cursor) + 1U < history->count) {
        workspace->prompt.hist_cursor += 1;
        u32 offset = static_cast(u32, workspace->prompt.hist_cursor);
        u32 phys = (history->head + offset) % PROMPT_HIST_CAP;
        return set_prompt_text(workspace, byte_buffer_slice(history->entries[phys]));
    }
    workspace->prompt.hist_cursor = -1;
    return set_prompt_text(workspace, byte_buffer_slice(workspace->prompt.draft));
}
