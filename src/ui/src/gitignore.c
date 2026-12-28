/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-28
 */
#include "ui/gitignore.h"

#include "core/byte_buffer.h"
#include "text/utf8.h"

#include <assert.h>

static constexpr u32 CLASS_RAW_BASE = 0x110000U;

typedef struct {
    u32 offset;
    u32 length;
    bool negated;
    bool dir_only;
    bool anchored;
} IgnoreRule;

struct IgnoreSet {
    Allocator allocator;
    ByteBuffer* text;
    ByteBuffer* rules;
};

typedef struct {
    u64 pattern_len;
    u64 text_len;
} StepLength;

typedef struct {
    ByteSlice pattern;
    u64 pattern_pos;
    ByteSlice subject;
    u64 subject_pos;
} ClassQuery;

/**
 * allocates an empty ignore rule set backed by the supplied allocator.
 *
 * @param allocator valid allocator owning the handle and backing buffers.
 * @param out_set non-null output receiving the created rule set handle.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ignore_set_create(Allocator allocator, IgnoreSet** out_set) {
    if (out_set == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_set = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    IgnoreSet* set = nullptr;
    TRY(allocator_new(allocator, IgnoreSet, &set));
    set->allocator = allocator;
    ExecStatus status = byte_buffer_create(allocator, 0U, &set->text);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0U, &set->rules);
    }
    if (status != STATUS_OK) {
        ignore_set_destroy(set);
        return status;
    }
    *out_set = set;
    return STATUS_OK;
}

/**
 * releases an ignore rule set and all owned rule storage.
 *
 * @param set rule set handle to destroy, or null for a no-op.
 */
void ignore_set_destroy(IgnoreSet* set) {
    if (set == nullptr) {
        return;
    }
    Allocator allocator = set->allocator;
    byte_buffer_destroy(set->rules);
    byte_buffer_destroy(set->text);
    allocator_delete(allocator, IgnoreSet, set);
}

/**
 * returns the number of compiled rules stored in the set.
 *
 * @param set rule set handle to inspect, or null.
 * @return rule count, or zero when set is null.
 */
[[nodiscard]] u32 ignore_set_count(const IgnoreSet* set) {
    if (set == nullptr) {
        return 0U;
    }
    return narrow_u32(byte_buffer_length(set->rules) / static_cast(u64, sizeof(IgnoreRule)));
}

/**
 * returns a read-only pointer to the compiled rule at index.
 *
 * @param set non-null rule set handle.
 * @param index zero-based rule index.
 * @return pointer to the rule entry.
 */
[[nodiscard]] static const IgnoreRule* rule_at(const IgnoreSet* set, u32 index) {
    const u8* raw = byte_buffer_data(set->rules);
    return reinterpret_cast(const IgnoreRule*, raw) + index;
}

/**
 * returns a slice viewing the normalized pattern bytes for rule.
 *
 * @param set non-null rule set handle owning rule text.
 * @param rule non-null rule entry.
 * @return byte slice viewing the rule pattern.
 */
[[nodiscard]] static ByteSlice rule_text(const IgnoreSet* set, const IgnoreRule* rule) {
    const u8* raw = byte_buffer_data(set->text);
    return slice_from_parts(raw + rule->offset, rule->length);
}

/**
 * tests whether a slice contains a slash byte.
 *
 * @param text byte slice to scan.
 * @return true when a slash appears in text.
 */
[[nodiscard]] static bool has_slash(ByteSlice text) {
    u64 at = 0U;
    return slice_find_byte(text, '/', &at);
}

/**
 * strips unescaped trailing ASCII space bytes from an ignore rule line.
 *
 * @param line raw rule line slice.
 * @return line slice without unescaped trailing spaces.
 */
[[nodiscard]] static ByteSlice strip_spaces(ByteSlice line) {
    while (line.len > 0U && line.ptr[line.len - 1U] == ' ') {
        bool escaped = line.len >= 2U && line.ptr[line.len - 2U] == '\\';
        if (escaped) {
            break;
        }
        line.len -= 1U;
    }
    return line;
}

/**
 * normalizes and appends one rule line to the rule set.
 *
 * @param set non-null rule set handle to update.
 * @param line raw line slice with line endings stripped.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] static ExecStatus push_rule(IgnoreSet* set, ByteSlice line) {
    line = strip_spaces(line);
    if (line.len == 0U || line.ptr[0] == '#') {
        return STATUS_OK;
    }
    IgnoreRule rule = { 0 };
    if (line.ptr[0] == '!') {
        rule.negated = true;
        line = slice_drop(line, 1U);
    }
    if (line.len > 0U && line.ptr[line.len - 1U] == '/') {
        rule.dir_only = true;
        line = slice_take(line, line.len - 1U);
    }
    rule.anchored = has_slash(line);
    if (line.len > 0U && line.ptr[0] == '/') {
        line = slice_drop(line, 1U);
    }
    if (line.len == 0U || line.len > IGNORE_PATTERN_MAX) {
        return STATUS_OK;
    }
    rule.offset = narrow_u32(byte_buffer_length(set->text));
    rule.length = narrow_u32(line.len);
    TRY(byte_buffer_append(set->text, line));
    ByteSlice entry =
        slice_from_parts(reinterpret_cast(const u8*, &rule), static_cast(u64, sizeof(rule)));
    return byte_buffer_append(set->rules, entry);
}

/**
 * appends the rules parsed from one .gitignore file.
 *
 * @param set non-null rule set handle to populate.
 * @param source byte slice containing the ignore file contents.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ignore_set_parse(IgnoreSet* set, ByteSlice source) {
    assert(set != nullptr);
    u64 offset = 0U;
    while (offset < source.len && ignore_set_count(set) < IGNORE_RULES_MAX) {
        u64 end = offset;
        while (end < source.len && source.ptr[end] != '\n') {
            end += 1U;
        }
        ByteSlice line = slice_sub(source, offset, end);
        offset = end + 1U;
        if (line.len > 0U && line.ptr[line.len - 1U] == '\r') {
            line = slice_take(line, line.len - 1U);
        }
        TRY(push_rule(set, line));
    }
    return STATUS_OK;
}

/**
 * maps a decoded UTF-8 token to a comparable class value including raw bytes.
 *
 * @param token non-null decoded text token.
 * @return scalar codepoint or raw-byte sentinel value.
 */
[[nodiscard]] static u32 token_value(const TextToken* token) {
    if (token->is_raw_byte) {
        return CLASS_RAW_BASE + token->raw_byte;
    }
    return token->codepoint;
}

/**
 * returns the byte width of the UTF-8 character starting at offset.
 *
 * @param text byte slice to inspect.
 * @param offset byte offset of the character start.
 * @return decoded byte length, or one on invalid data.
 */
[[nodiscard]] static u8 char_length(ByteSlice text, u64 offset) {
    TextToken token = { 0 };
    if (!utf8_decode_next(text, offset, &token)) {
        return 1U;
    }
    return token.byte_len;
}

/**
 * tests whether a byte negates a bracket character class.
 *
 * @param byte character value to classify.
 * @return true for exclamation mark or caret.
 */
[[nodiscard]] static bool is_class_negator(u8 byte) {
    return byte == '!' || byte == '^';
}

/**
 * tests whether a bracket class contains a range dash at offset.
 *
 * @param pattern pattern slice containing the class.
 * @param offset current offset inside the class.
 * @return true when a range separator precedes a non-closing character.
 */
[[nodiscard]] static bool has_class_range(ByteSlice pattern, u64 offset) {
    if (offset + 1U >= pattern.len) {
        return false;
    }
    const bool is_dash = pattern.ptr[offset] == '-';
    const bool not_end = pattern.ptr[offset + 1U] != ']';
    return is_dash && not_end;
}

/**
 * matches one bracket character class expression against the subject character.
 *
 * @param query pattern and subject positions for the bracket expression.
 * @param out_length non-null output receiving consumed pattern bytes.
 * @param out_valid non-null output indicating whether the bracket was well formed.
 * @return true when the character matches the class expression.
 */
[[nodiscard]] static bool class_match(ClassQuery query, u64* out_length, bool* out_valid) {
    TextToken subject = { 0 };
    if (!utf8_decode_next(query.subject, query.subject_pos, &subject)) {
        *out_valid = false;
        return false;
    }
    u32 target = token_value(&subject);
    u64 offset = query.pattern_pos + 1U;
    bool negate = offset < query.pattern.len && is_class_negator(query.pattern.ptr[offset]);
    if (negate) {
        offset += 1U;
    }
    bool first = true;
    bool matched = false;
    while (offset < query.pattern.len) {
        if (!first && query.pattern.ptr[offset] == ']') {
            break;
        }
        first = false;
        TextToken low = { 0 };
        if (query.pattern.ptr[offset] == '\\' && offset + 1U < query.pattern.len) {
            offset += 1U;
        }
        if (!utf8_decode_next(query.pattern, offset, &low)) {
            break;
        }
        offset += low.byte_len;
        u32 low_value = token_value(&low);
        u32 high_value = low_value;
        if (has_class_range(query.pattern, offset)) {
            TextToken high = { 0 };
            if (utf8_decode_next(query.pattern, offset + 1U, &high)) {
                high_value = token_value(&high);
                offset += 1U + high.byte_len;
            }
        }
        if (target >= low_value && target <= high_value) {
            matched = true;
        }
    }
    if (offset >= query.pattern.len) {
        *out_valid = false;
        return false;
    }
    *out_valid = true;
    *out_length = offset + 1U - query.pattern_pos;
    return matched != negate;
}

/**
 * matches a single non-wildcard glob step at the current pattern and subject offsets.
 *
 * @param query current pattern and subject positions.
 * @param out_step non-null output receiving consumed byte lengths.
 * @return true when the step matches.
 */
[[nodiscard]] static bool step_match(ClassQuery query, StepLength* out_step) {
    u8 lead = query.pattern.ptr[query.pattern_pos];
    if (lead == '?') {
        *out_step = (StepLength){
            .pattern_len = 1U,
            .text_len = char_length(query.subject, query.subject_pos),
        };
        return true;
    }
    if (lead == '[') {
        u64 pattern_len = 0U;
        bool valid = false;
        bool matched = class_match(query, &pattern_len, &valid);
        if (valid) {
            *out_step = (StepLength){
                .pattern_len = pattern_len,
                .text_len = char_length(query.subject, query.subject_pos),
            };
            return matched;
        }
    }
    u64 literal = query.pattern_pos;
    if (lead == '\\' && query.pattern_pos + 1U < query.pattern.len) {
        literal = query.pattern_pos + 1U;
    }
    if (query.pattern.ptr[literal] != query.subject.ptr[query.subject_pos]) {
        return false;
    }
    *out_step = (StepLength){
        .pattern_len = literal - query.pattern_pos + 1U,
        .text_len = 1U,
    };
    return true;
}

/**
 * matches a single path segment against a glob pattern without slashes.
 *
 * @param pattern glob pattern slice.
 * @param subject path segment slice.
 * @return true when pattern matches the entire segment.
 */
[[nodiscard]] static bool glob_match(ByteSlice pattern, ByteSlice subject) {
    u64 pattern_pos = 0U;
    u64 subject_pos = 0U;
    u64 star_pattern = UINT64_MAX;
    u64 star_subject = 0U;
    while (subject_pos < subject.len) {
        StepLength step = { 0 };
        if (pattern_pos < pattern.len && pattern.ptr[pattern_pos] == '*') {
            star_pattern = pattern_pos;
            star_subject = subject_pos;
            pattern_pos += 1U;
            continue;
        }
        ClassQuery query = {
            .pattern = pattern,
            .pattern_pos = pattern_pos,
            .subject = subject,
            .subject_pos = subject_pos,
        };
        if (pattern_pos < pattern.len && step_match(query, &step)) {
            pattern_pos += step.pattern_len;
            subject_pos += step.text_len;
            continue;
        }
        if (star_pattern == UINT64_MAX) {
            return false;
        }
        star_subject += char_length(subject, star_subject);
        subject_pos = star_subject;
        pattern_pos = star_pattern + 1U;
    }
    while (pattern_pos < pattern.len && pattern.ptr[pattern_pos] == '*') {
        pattern_pos += 1U;
    }
    return pattern_pos == pattern.len;
}

/**
 * tests whether a path segment equals the double-star wildcard.
 *
 * @param segment path segment slice.
 * @return true when segment is exactly "**".
 */
[[nodiscard]] static bool is_double_star(ByteSlice segment) {
    return segment.len == 2U && segment.ptr[0] == '*' && segment.ptr[1] == '*';
}

/**
 * matches pattern path segments against target path segments supporting "**".
 *
 * @param pattern_segs array of pattern segments.
 * @param pattern_count number of pattern segments.
 * @param target_segs array of target path segments.
 * @param target_count number of target path segments.
 * @return true when the segments match.
 */
[[nodiscard]] static bool segs_match(
    const ByteSlice* pattern_segs,
    u32 pattern_count,
    const ByteSlice* target_segs,
    u32 target_count
) {
    u32 pattern_pos = 0U;
    u32 target_pos = 0U;
    u32 star_pattern = UINT32_MAX;
    u32 star_target = 0U;
    while (target_pos < target_count) {
        if (pattern_pos < pattern_count && is_double_star(pattern_segs[pattern_pos])) {
            star_pattern = pattern_pos;
            star_target = target_pos;
            pattern_pos += 1U;
            continue;
        }
        const bool has_pattern = pattern_pos < pattern_count;
        if (has_pattern && glob_match(pattern_segs[pattern_pos], target_segs[target_pos])) {
            pattern_pos += 1U;
            target_pos += 1U;
            continue;
        }
        if (star_pattern == UINT32_MAX) {
            return false;
        }
        star_target += 1U;
        target_pos = star_target;
        pattern_pos = star_pattern + 1U;
    }
    while (pattern_pos < pattern_count && is_double_star(pattern_segs[pattern_pos])) {
        pattern_pos += 1U;
    }
    return pattern_pos == pattern_count;
}

/**
 * splits a slash-separated path into non-empty component slices.
 *
 * @param path input path slice.
 * @param out_segs destination array receiving component slices.
 * @param capacity maximum number of components to store.
 * @param out_overflow non-null flag set when the path exceeds capacity.
 * @return number of components written to out_segs.
 */
[[nodiscard]] static u32 split_segments(
    ByteSlice path,
    ByteSlice* out_segs,
    u32 capacity,
    bool* out_overflow
) {
    u32 count = 0U;
    u64 offset = 0U;
    *out_overflow = false;
    while (offset < path.len) {
        u64 end = offset;
        while (end < path.len && path.ptr[end] != '/') {
            end += 1U;
        }
        if (end > offset) {
            if (count >= capacity) {
                *out_overflow = true;
                return count;
            }
            out_segs[count] = slice_sub(path, offset, end);
            count += 1U;
        }
        offset = end + 1U;
    }
    return count;
}

/**
 * tests whether a single compiled rule matches a segmented target path.
 *
 * @param set rule set owning the pattern bytes.
 * @param rule rule entry to test.
 * @param segments segmented target path.
 * @param segment_count number of segments in the target path.
 * @param is_dir true when the target is a directory.
 * @return true when rule matches the target.
 */
[[nodiscard]] static bool rule_matches(
    const IgnoreSet* set,
    const IgnoreRule* rule,
    const ByteSlice* segments,
    u32 segment_count,
    bool is_dir
) {
    if (segment_count == 0U) {
        return false;
    }
    if (rule->dir_only && !is_dir) {
        return false;
    }
    ByteSlice pattern = rule_text(set, rule);
    if (!rule->anchored) {
        return glob_match(pattern, segments[segment_count - 1U]);
    }
    ByteSlice pattern_segs[IGNORE_SEGS_MAX];
    bool overflow = false;
    u32 pattern_count = split_segments(pattern, pattern_segs, IGNORE_SEGS_MAX, &overflow);
    if (overflow || pattern_count == 0U) {
        return false;
    }
    if (is_double_star(pattern_segs[pattern_count - 1U])) {
        for (u32 keep = 0U; keep < segment_count; keep += 1U) {
            if (segs_match(pattern_segs, pattern_count - 1U, segments, keep)) {
                return true;
            }
        }
        return false;
    }
    return segs_match(pattern_segs, pattern_count, segments, segment_count);
}

/**
 * computes the last matching rule verdict for a segmented path prefix.
 *
 * @param set rule set to evaluate.
 * @param segments segmented target path.
 * @param segment_count prefix segment count to test.
 * @param is_dir true when the prefix represents a directory.
 * @return resulting ignore verdict.
 */
[[nodiscard]] static IgnoreVerdict verdict_for(
    const IgnoreSet* set,
    const ByteSlice* segments,
    u32 segment_count,
    bool is_dir
) {
    IgnoreVerdict verdict = IGNORE_UNSET;
    u32 count = ignore_set_count(set);
    for (u32 index = 0U; index < count; index += 1U) {
        const IgnoreRule* rule = rule_at(set, index);
        if (rule_matches(set, rule, segments, segment_count, is_dir)) {
            if (rule->negated) {
                verdict = IGNORE_INCLUDED;
            } else {
                verdict = IGNORE_EXCLUDED;
            }
        }
    }
    return verdict;
}

/**
 * evaluates the verdict of the last matching rule for a relative path.
 *
 * @param set non-null rule set handle to query.
 * @param rel_path slash-separated path relative to the rule file directory.
 * @param is_dir true when the target path names a directory.
 * @return matching verdict, or IGNORE_UNSET when no rule applies.
 */
[[nodiscard]] IgnoreVerdict ignore_set_match(
    const IgnoreSet* set,
    ByteSlice rel_path,
    bool is_dir
) {
    assert(set != nullptr);
    ByteSlice segments[IGNORE_SEGS_MAX];
    bool overflow = false;
    u32 segment_count = split_segments(rel_path, segments, IGNORE_SEGS_MAX, &overflow);
    if (overflow || segment_count == 0U) {
        return IGNORE_UNSET;
    }
    for (u32 depth = 1U; depth < segment_count; depth += 1U) {
        if (verdict_for(set, segments, depth, true) == IGNORE_EXCLUDED) {
            return IGNORE_EXCLUDED;
        }
    }
    return verdict_for(set, segments, segment_count, is_dir);
}
