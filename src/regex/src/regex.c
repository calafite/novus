/*
 * author: Walter Linhares
 * created: 2026-11-08
 * modified: 2026-12-28
 */
#include "regex/regex.h"

#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "regex_internal.h"

#include <assert.h>

struct RegexIter {
    Allocator allocator;
    RegexSearch* search;
    u64 next_from;
    u64 end_offset;
    u64 last_end;
    bool has_last;
    bool searching;
    bool done;
};

/**
 * return a static description for a regular expression compilation error kind.
 *
 * @param kind error classification returned during compilation
 * @return human-readable message slice
 */
[[nodiscard]] ByteSlice regex_error_message(RegexErrorKind kind) {
    switch (kind) {
    case REGEX_ERR_NONE:
        return slice_from_cstr("no error");
    case REGEX_ERR_TOO_LONG:
        return slice_from_cstr("pattern too long");
    case REGEX_ERR_NESTING:
        return slice_from_cstr("groups nested too deeply");
    case REGEX_ERR_UNCLOSED_GROUP:
        return slice_from_cstr("unclosed group");
    case REGEX_ERR_UNMATCHED_PAREN:
        return slice_from_cstr("unmatched )");
    case REGEX_ERR_UNCLOSED_CLASS:
        return slice_from_cstr("unclosed character class");
    case REGEX_ERR_BAD_RANGE:
        return slice_from_cstr("invalid range in character class");
    case REGEX_ERR_NOTHING_TO_REPEAT:
        return slice_from_cstr("nothing to repeat");
    case REGEX_ERR_BAD_REPEAT:
        return slice_from_cstr("invalid repeat counts");
    case REGEX_ERR_REPEAT_TOO_LARGE:
        return slice_from_cstr("repeat count too large");
    case REGEX_ERR_BAD_ESCAPE:
        return slice_from_cstr("invalid escape");
    case REGEX_ERR_TRAILING_BACKSLASH:
        return slice_from_cstr("trailing backslash");
    case REGEX_ERR_TOO_MANY_GROUPS:
        return slice_from_cstr("too many capture groups");
    case REGEX_ERR_BAD_GROUP_SYNTAX:
        return slice_from_cstr("unsupported group syntax");
    case REGEX_ERR_RAW_IN_CLASS:
        return slice_from_cstr("invalid byte in character class");
    case REGEX_ERR_TOO_LARGE:
        return slice_from_cstr("pattern compiles to too many instructions");
    }
    return slice_from_cstr("unknown error");
}

/**
 * return the total capture group count including group zero.
 *
 * @param regex compiled handle, or null
 * @return number of capture groups, or zero when regex is null
 */
[[nodiscard]] u32 regex_group_count(const Regex* regex) {
    if (regex == nullptr) {
        return 0;
    }
    return regex->group_count;
}

/**
 * return the literal leading byte prefix extracted from a compiled pattern.
 *
 * @param regex compiled handle, or null
 * @return slice over the literal prefix bytes, or empty when absent or null
 */
[[nodiscard]] ByteSlice regex_prefix(const Regex* regex) {
    if (regex == nullptr || regex->prefix_length == 0) {
        return slice_empty();
    }
    return slice_from_parts(regex->prefix, regex->prefix_length);
}

/**
 * run an initialized search cursor to completion without a budget limit.
 *
 * @param search non-null search handle
 * @param source valid text source to scan
 * @param out_match non-null output receiving the match spans on success
 * @return status of STATUS_OK when found, or STATUS_ERR_NOT_FOUND when absent
 */
[[nodiscard]] static ExecStatus run_blocking(
    RegexSearch* search,
    TextSource source,
    RegexMatch* out_match
) {
    RegexStep step = regex_search_step(search, source, REGEX_BUDGET_UNLIMITED);
    assert(step != REGEX_STEP_MORE);
    if (step == REGEX_STEP_NOT_FOUND) {
        return STATUS_ERR_NOT_FOUND;
    }
    *out_match = regex_search_match(search);
    return STATUS_OK;
}

/**
 * execute a blocking directional search using a temporary search cursor.
 *
 * @param allocator valid allocator for temporary search storage
 * @param regex non-null compiled regular expression
 * @param source valid text source to scan
 * @param spec search direction and offset bounds
 * @param out_match non-null output receiving the captured match spans
 * @return status of STATUS_OK when found, STATUS_ERR_NOT_FOUND when absent, or an allocation error
 */
[[nodiscard]] static ExecStatus find_direction(
    Allocator allocator,
    const Regex* regex,
    TextSource source,
    RegexSearchSpec spec,
    RegexMatch* out_match
) {
    assert(regex != nullptr);
    assert(out_match != nullptr);
    RegexSearch* search = nullptr;
    ExecStatus status = regex_search_create(allocator, regex, spec, &search);
    if (status != STATUS_OK) {
        return status;
    }
    status = run_blocking(search, source, out_match);
    regex_search_destroy(search);
    return status;
}

/**
 * run a blocking forward search over [range.from_offset, range.bound_offset].
 *
 * @param allocator valid allocator for temporary search storage
 * @param regex non-null compiled regular expression
 * @param source valid text source to scan
 * @param range inclusive starting and ending byte offsets
 * @param out_match non-null output receiving the captured match spans
 * @return status of STATUS_OK when found, STATUS_ERR_NOT_FOUND when absent, or an allocation error
 */
[[nodiscard]] ExecStatus regex_find_next(
    Allocator allocator,
    const Regex* regex,
    TextSource source,
    RegexRangeSpec range,
    RegexMatch* out_match
) {
    RegexSearchSpec spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = range.from_offset,
        .bound_offset = range.bound_offset,
        .anchored = false,
    };
    return find_direction(allocator, regex, source, spec, out_match);
}

/**
 * run a blocking backward search over [range.bound_offset, range.from_offset].
 *
 * @param allocator valid allocator for temporary search storage
 * @param regex non-null compiled regular expression
 * @param source valid text source to scan
 * @param range starting high-end offset and inclusive lower boundary offset
 * @param out_match non-null output receiving the captured match spans
 * @return status of STATUS_OK when found, STATUS_ERR_NOT_FOUND when absent, or an allocation error
 */
[[nodiscard]] ExecStatus regex_find_prev(
    Allocator allocator,
    const Regex* regex,
    TextSource source,
    RegexRangeSpec range,
    RegexMatch* out_match
) {
    RegexSearchSpec spec = {
        .direction = REGEX_DIR_BACKWARD,
        .from_offset = range.from_offset,
        .bound_offset = range.bound_offset,
        .anchored = false,
    };
    return find_direction(allocator, regex, source, spec, out_match);
}

/**
 * create a resumable iterator yielding all non-overlapping matches in [from_offset, end_offset].
 *
 * @param allocator valid allocator owning the iterator and inner search cursor
 * @param regex non-null compiled regular expression that must outlive the iterator
 * @param from_offset inclusive starting byte offset
 * @param end_offset inclusive ending byte offset
 * @param out_iter non-null output receiving the created iterator, set to null on error
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID, or STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus regex_iter_create(
    Allocator allocator,
    const Regex* regex,
    u64 from_offset,
    u64 end_offset,
    RegexIter** out_iter
) {
    if (out_iter == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_iter = nullptr;
    if (!allocator_is_valid(allocator) || regex == nullptr) {
        return STATUS_ERR_INVALID;
    }
    void* memory = nullptr;
    ExecStatus status = allocator_alloc_zero(
        allocator, static_cast(u64, sizeof(RegexIter)), static_cast(u64, alignof(RegexIter)),
        &memory
    );
    if (status != STATUS_OK) {
        return status;
    }
    RegexIter* iter = static_cast(RegexIter*, memory);
    iter->allocator = allocator;
    iter->next_from = from_offset;
    iter->end_offset = end_offset;
    RegexSearchSpec spec = {
        .direction = REGEX_DIR_FORWARD,
        .from_offset = from_offset,
        .bound_offset = end_offset,
        .anchored = false,
    };
    status = regex_search_create(allocator, regex, spec, &iter->search);
    if (status != STATUS_OK) {
        allocator_free(allocator, iter, static_cast(u64, sizeof(RegexIter)));
        return status;
    }
    *out_iter = iter;
    return STATUS_OK;
}

/**
 * release a match iterator and its owned search cursor.
 *
 * @param iter iterator handle to destroy, or null for a no-op
 */
void regex_iter_destroy(RegexIter* iter) {
    if (iter == nullptr) {
        return;
    }
    Allocator allocator = iter->allocator;
    regex_search_destroy(iter->search);
    allocator_free(allocator, iter, static_cast(u64, sizeof(RegexIter)));
}

/**
 * advance a match iterator within the supplied text source and budget.
 *
 * @param iter non-null iterator handle
 * @param source valid text source to scan
 * @param budget byte and monotonic deadline limits for this slice
 * @param out_match non-null output receiving the next match when found
 * @return step outcome indicating more work needed, match found, or iteration complete
 */
[[nodiscard]] RegexStep regex_iter_next(
    RegexIter* iter,
    TextSource source,
    RegexBudget budget,
    RegexMatch* out_match
) {
    assert(iter != nullptr);
    assert(out_match != nullptr);
    for (;;) {
        if (!iter->searching) {
            if (iter->done) {
                return REGEX_STEP_NOT_FOUND;
            }
            RegexRangeSpec range = {
                .from_offset = iter->next_from,
                .bound_offset = iter->end_offset,
            };
            regex_search_reset(iter->search, REGEX_DIR_FORWARD, range);
            iter->searching = true;
        }
        RegexStep step = regex_search_step(iter->search, source, budget);
        if (step == REGEX_STEP_MORE) {
            return REGEX_STEP_MORE;
        }
        iter->searching = false;
        if (step == REGEX_STEP_NOT_FOUND) {
            iter->done = true;
            return REGEX_STEP_NOT_FOUND;
        }
        RegexMatch match = regex_search_match(iter->search);
        RegexSpan whole = match.group[0];
        bool empty = whole.start == whole.end;
        u64 skip = 0;
        if (empty) {
            skip = rx_token_len_at(source, whole.end);
        }
        bool repeat_empty = empty && iter->has_last;
        if (repeat_empty && whole.start == iter->last_end) {
            if (skip == 0 || whole.end >= iter->end_offset) {
                iter->done = true;
                return REGEX_STEP_NOT_FOUND;
            }
            iter->next_from = whole.end + skip;
            continue;
        }
        iter->has_last = true;
        iter->last_end = whole.end;
        iter->next_from = whole.end + skip;
        bool at_end = skip == 0 || whole.end >= iter->end_offset;
        if (empty && at_end) {
            iter->done = true;
        }
        *out_match = match;
        return REGEX_STEP_FOUND;
    }
}

/**
 * return the current scan byte offset of the iterator's underlying search cursor.
 *
 * @param iter iterator handle, or null
 * @return current byte offset, or zero when iter is null
 */
[[nodiscard]] u64 regex_iter_pos(const RegexIter* iter) {
    if (iter == nullptr) {
        return 0;
    }
    return regex_search_pos(iter->search);
}

/**
 * copy a byte span from a text source into output via contiguous chunk lookups.
 *
 * @param output non-null destination byte buffer
 * @param source valid text source
 * @param span byte range to append
 * @return execution status; STATUS_OK on success or an allocation or overflow error
 */
[[nodiscard]] static ExecStatus append_range(
    ByteBuffer* output,
    TextSource source,
    RegexSpan span
) {
    u64 cursor = span.start;
    u64 remaining = span.end - span.start;
    while (remaining > 0) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_at(source, byte_offset(cursor), &chunk_start);
        if (chunk.len == 0) {
            break;
        }
        assert(chunk_start.raw <= cursor);
        ByteSlice available = slice_drop(chunk, cursor - chunk_start.raw);
        u64 take = min_u64(available.len, remaining);
        ExecStatus status = byte_buffer_append(output, slice_take(available, take));
        if (status != STATUS_OK) {
            return status;
        }
        cursor += take;
        remaining -= take;
    }
    return STATUS_OK;
}

/**
 * test whether a byte is an ASCII decimal digit.
 *
 * @param byte input byte to classify
 * @return true when byte lies between '0' and '9' inclusive
 */
static bool is_digit(u8 byte) {
    return byte >= '0' && byte <= '9';
}

/**
 * expand template_slice into output, replacing group references with matched text.
 *
 * @param output non-null destination byte buffer receiving expanded bytes
 * @param template_slice template bytes to expand
 * @param match non-null match providing capture spans
 * @param source valid text source supplying matched bytes
 * @return execution status; STATUS_OK on success or an allocation or overflow error
 */
[[nodiscard]] ExecStatus regex_expand(
    ByteBuffer* output,
    ByteSlice template_slice,
    const RegexMatch* match,
    TextSource source
) {
    assert(output != nullptr);
    assert(match != nullptr);
    u64 index = 0;
    while (index < template_slice.len) {
        u8 byte = template_slice.ptr[index];
        index += 1;
        ExecStatus status = STATUS_OK;
        bool is_dollar = byte == '$' && index < template_slice.len;
        if (is_dollar && template_slice.ptr[index] == '$') {
            index += 1;
            status = byte_buffer_append(output, slice_from_parts(&byte, 1));
        } else if (is_dollar && is_digit(template_slice.ptr[index])) {
            RegexSpan span = match->group[template_slice.ptr[index] - '0'];
            index += 1;
            if (span.set) {
                status = append_range(output, source, span);
            }
        } else {
            status = byte_buffer_append(output, slice_from_parts(&byte, 1));
        }
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}
