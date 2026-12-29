/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "cmd_registry.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <limits.h>

static constexpr u32 CMD_REG_INIT_CAP = 64U;

typedef struct {
    CmdView view;
    u8* text;
    u64 text_len;
} CmdEntry;

struct CommandRegistry {
    Allocator allocator;
    CmdEntry* entries;
    u32 count;
    u32 cap;
};

/**
 * compare two byte slices lexicographically.
 *
 * @param left first byte slice.
 * @param right second byte slice.
 * @return negative, zero, or positive ordering value.
 */
static i32 compare_slice(ByteSlice left, ByteSlice right) {
    u64 min_len = min_u64(left.len, right.len);
    for (u64 index = 0U; index < min_len; index += 1U) {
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
 * validate structural invariants of an incoming command specification.
 *
 * @param spec candidate command specification.
 * @return true when slice pointers, arity bounds, and alias distinctness are valid.
 */
static bool spec_is_valid(const CmdSpec* spec) {
    if (spec == nullptr || spec->name.len == 0U) {
        return false;
    }
    if (spec->name.ptr == nullptr) {
        return false;
    }
    if (spec->alias.len > 0U && spec->alias.ptr == nullptr) {
        return false;
    }
    if (spec->usage.len > 0U && spec->usage.ptr == nullptr) {
        return false;
    }
    if (spec->alias.len > 0U && slice_eq(spec->name, spec->alias)) {
        return false;
    }
    bool check_argc = (spec->flags & EX_CMD_CHECK_ARGC) != 0U;
    return !check_argc || spec->min_args <= spec->max_args;
}

/**
 * find the entry index whose primary name or alias matches target.
 *
 * @param registry non-null command registry handle.
 * @param target non-empty command token to search for.
 * @return matching slot index, or UINT32_MAX when absent.
 */
static u32 find_slot(const CommandRegistry* registry, ByteSlice target) {
    for (u32 index = 0U; index < registry->count; index += 1U) {
        const CmdView* view = &registry->entries[index].view;
        if (slice_eq(view->name, target)) {
            return index;
        }
        if (view->alias.len > 0U && slice_eq(view->alias, target)) {
            return index;
        }
    }
    return UINT32_MAX;
}

/**
 * check whether target collides with any entry name or alias other than skip_index.
 *
 * @param registry non-null command registry handle.
 * @param target candidate command name or alias slice.
 * @param skip_index slot index excluded from collision checks, or UINT32_MAX.
 * @return true when another entry already owns target.
 */
static bool has_conflict(const CommandRegistry* registry, ByteSlice target, u32 skip_index) {
    if (target.len == 0U) {
        return false;
    }
    for (u32 index = 0U; index < registry->count; index += 1U) {
        if (index == skip_index) {
            continue;
        }
        const CmdView* view = &registry->entries[index].view;
        if (slice_eq(view->name, target)) {
            return true;
        }
        if (view->alias.len > 0U && slice_eq(view->alias, target)) {
            return true;
        }
    }
    return false;
}

/**
 * copy name, alias, and usage bytes into a single registry-owned allocation.
 *
 * @param allocator allocator backing the copied string blob.
 * @param spec validated command specification.
 * @param out_entry destination entry populated on success.
 * @return success status STATUS_OK, or STATUS_ERR_OVERFLOW or STATUS_ERR_OOM.
 */
[[nodiscard]] static ExecStatus build_entry(
    Allocator allocator,
    const CmdSpec* spec,
    CmdEntry* out_entry
) {
    u64 name_len = spec->name.len;
    u64 alias_len = spec->alias.len;
    u64 usage_len = spec->usage.len;
    if (alias_len > UINT64_MAX - name_len) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 total = name_len + alias_len;
    if (usage_len > UINT64_MAX - total) {
        return STATUS_ERR_OVERFLOW;
    }
    total += usage_len;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, total, 1U, &raw));
    u8* data = static_cast(u8*, raw);
    core_memcpy(data, spec->name.ptr, name_len);
    u64 offset = name_len;
    ByteSlice alias_copy = slice_empty();
    if (alias_len > 0U) {
        core_memcpy(data + offset, spec->alias.ptr, alias_len);
        alias_copy = slice_from_parts(data + offset, alias_len);
        offset += alias_len;
    }
    ByteSlice usage_copy = slice_empty();
    if (usage_len > 0U) {
        core_memcpy(data + offset, spec->usage.ptr, usage_len);
        usage_copy = slice_from_parts(data + offset, usage_len);
    }
    out_entry->text = data;
    out_entry->text_len = total;
    out_entry->view = (CmdView){
        .name = slice_from_parts(data, name_len),
        .alias = alias_copy,
        .min_args = spec->min_args,
        .max_args = spec->max_args,
        .flags = spec->flags,
        .filter_kind = spec->filter_kind,
        .usage = usage_copy,
        .complete_kind = spec->complete_kind,
        .run = spec->run,
        .context = spec->context,
        .is_dynamic = spec->is_dynamic,
    };
    return STATUS_OK;
}

/**
 * grow the registry entry array so at least one additional command fits.
 *
 * @param registry non-null command registry handle.
 * @return success status STATUS_OK, or STATUS_ERR_OVERFLOW or STATUS_ERR_OOM.
 */
[[nodiscard]] static ExecStatus grow_entries(CommandRegistry* registry) {
    if (registry->count < registry->cap) {
        return STATUS_OK;
    }
    u32 next_cap = CMD_REG_INIT_CAP;
    if (registry->cap > 0U) {
        if (registry->cap > UINT32_MAX / 2U) {
            return STATUS_ERR_OVERFLOW;
        }
        next_cap = registry->cap * 2U;
    }
    u64 elem_size = static_cast(u64, sizeof(CmdEntry));
    ReallocSpec spec = {
        .memory = registry->entries,
        .old_size = static_cast(u64, registry->cap) * elem_size,
        .new_size = static_cast(u64, next_cap) * elem_size,
        .alignment = static_cast(u64, alignof(CmdEntry)),
    };
    void* resized = nullptr;
    TRY(allocator_realloc(registry->allocator, spec, &resized));
    registry->entries = static_cast(CmdEntry*, resized);
    registry->cap = next_cap;
    return STATUS_OK;
}

/**
 * append a validated, conflict-free command entry into the registry.
 *
 * frees any temporary text allocation if growing the entry array fails.
 *
 * @param registry non-null command registry handle.
 * @param spec validated command specification.
 * @return success status STATUS_OK, or STATUS_ERR_OVERFLOW or STATUS_ERR_OOM.
 */
[[nodiscard]] static ExecStatus append_entry(CommandRegistry* registry, const CmdSpec* spec) {
    CmdEntry entry = { 0 };
    TRY(build_entry(registry->allocator, spec, &entry));
    ExecStatus status = grow_entries(registry);
    if (status != STATUS_OK) {
        allocator_free(registry->allocator, entry.text, entry.text_len);
        return status;
    }
    registry->entries[registry->count] = entry;
    registry->count += 1U;
    return STATUS_OK;
}

/**
 * insert a matching slice into a bounded lexicographically sorted array.
 *
 * @param matches destination sorted slice buffer.
 * @param limit maximum number of entries retained in matches.
 * @param count pointer to current number of populated entries.
 * @param candidate slice to insert if it fits or sorts before the final entry.
 */
static void insert_sorted(ByteSlice* matches, u32 limit, u32* count, ByteSlice candidate) {
    if (limit == 0U) {
        return;
    }
    u32 used = *count;
    if (used == limit && compare_slice(candidate, matches[limit - 1U]) >= 0) {
        return;
    }
    u32 pos = used;
    if (pos == limit) {
        pos = limit - 1U;
    } else {
        *count = used + 1U;
    }
    while (pos > 0U && compare_slice(matches[pos - 1U], candidate) > 0) {
        matches[pos] = matches[pos - 1U];
        pos -= 1U;
    }
    matches[pos] = candidate;
}

/**
 * allocate and initialize an empty late-bound command registry.
 *
 * leaves out_reg unchanged on failure.
 *
 * @param allocator allocator used for registry and command storage.
 * @param out_reg non-null output receiving the created registry handle.
 * @return success status STATUS_OK, or an invalid-input or allocation error.
 */
[[nodiscard]] ExecStatus cmd_reg_create(Allocator allocator, CommandRegistry** out_reg) {
    if (out_reg == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    CommandRegistry* reg = nullptr;
    TRY(allocator_new(allocator, CommandRegistry, &reg));
    reg->allocator = allocator;
    *out_reg = reg;
    return STATUS_OK;
}

/**
 * release all storage owned by a command registry.
 *
 * safely ignores null pointers.
 *
 * @param registry registry handle to tear down, or null for a no-op.
 */
void cmd_reg_destroy(CommandRegistry* registry) {
    if (registry == nullptr) {
        return;
    }
    Allocator allocator = registry->allocator;
    for (u32 index = 0U; index < registry->count; index += 1U) {
        allocator_free(allocator, registry->entries[index].text, registry->entries[index].text_len);
    }
    u64 cap_bytes = static_cast(u64, registry->cap) * static_cast(u64, sizeof(CmdEntry));
    allocator_free(allocator, registry->entries, cap_bytes);
    allocator_delete(allocator, CommandRegistry, registry);
}

/**
 * register a new command, copying its name, alias, and usage bytes into owned storage.
 *
 * rejects collisions against any existing command name or alias with STATUS_ERR_CONFLICT.
 * leaves the registry unchanged on failure.
 *
 * @param registry non-null command registry handle.
 * @param spec non-null command specification with non-empty name.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus cmd_reg_add(CommandRegistry* registry, const CmdSpec* spec) {
    if (registry == nullptr || !spec_is_valid(spec)) {
        return STATUS_ERR_INVALID;
    }
    if (has_conflict(registry, spec->name, UINT32_MAX)) {
        return STATUS_ERR_CONFLICT;
    }
    if (has_conflict(registry, spec->alias, UINT32_MAX)) {
        return STATUS_ERR_CONFLICT;
    }
    return append_entry(registry, spec);
}

/**
 * replace an existing dynamic command by primary name, or add it when absent.
 *
 * refuses to replace built-in entries, entries matched only by alias, or aliases
 * colliding with another command by returning STATUS_ERR_CONFLICT. preserves the
 * existing command unchanged if allocation fails.
 *
 * @param registry non-null command registry handle.
 * @param spec non-null command specification with non-empty name.
 * @return success status STATUS_OK, or an invalid, conflict, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus cmd_reg_replace(CommandRegistry* registry, const CmdSpec* spec) {
    if (registry == nullptr || !spec_is_valid(spec)) {
        return STATUS_ERR_INVALID;
    }
    u32 slot = find_slot(registry, spec->name);
    if (slot == UINT32_MAX) {
        if (has_conflict(registry, spec->alias, UINT32_MAX)) {
            return STATUS_ERR_CONFLICT;
        }
        return append_entry(registry, spec);
    }
    CmdEntry* existing = &registry->entries[slot];
    if (!existing->view.is_dynamic || !slice_eq(existing->view.name, spec->name)) {
        return STATUS_ERR_CONFLICT;
    }
    if (has_conflict(registry, spec->alias, slot)) {
        return STATUS_ERR_CONFLICT;
    }
    CmdEntry replacement = { 0 };
    TRY(build_entry(registry->allocator, spec, &replacement));
    allocator_free(registry->allocator, existing->text, existing->text_len);
    *existing = replacement;
    return STATUS_OK;
}

/**
 * remove a dynamic command matching primary name and release its owned string storage.
 *
 * returns STATUS_ERR_CONFLICT when matching a built-in command and STATUS_ERR_NOT_FOUND
 * when absent or matched only by alias.
 *
 * @param registry non-null command registry handle.
 * @param name non-empty primary command name to remove.
 * @return success status STATUS_OK, or an invalid, conflict, or not-found error.
 */
[[nodiscard]] ExecStatus cmd_reg_remove(CommandRegistry* registry, ByteSlice name) {
    if (registry == nullptr || name.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    if (name.ptr == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u32 slot = find_slot(registry, name);
    if (slot == UINT32_MAX) {
        return STATUS_ERR_NOT_FOUND;
    }
    CmdEntry* entry = &registry->entries[slot];
    if (!slice_eq(entry->view.name, name)) {
        return STATUS_ERR_NOT_FOUND;
    }
    if (!entry->view.is_dynamic) {
        return STATUS_ERR_CONFLICT;
    }
    allocator_free(registry->allocator, entry->text, entry->text_len);
    u32 tail = registry->count - slot - 1U;
    if (tail > 0U) {
        u64 tail_bytes = static_cast(u64, tail) * static_cast(u64, sizeof(CmdEntry));
        core_memmove(&registry->entries[slot], &registry->entries[slot + 1U], tail_bytes);
    }
    registry->count -= 1U;
    return STATUS_OK;
}

/**
 * look up a registered command by primary name or alias.
 *
 * @param registry command registry handle, or null.
 * @param name command token to match.
 * @return borrowed command snapshot valid until mutation, or null when absent.
 */
[[nodiscard]] const CmdView* cmd_reg_find(const CommandRegistry* registry, ByteSlice name) {
    if (registry == nullptr || name.len == 0U) {
        return nullptr;
    }
    if (name.ptr == nullptr) {
        return nullptr;
    }
    u32 slot = find_slot(registry, name);
    if (slot == UINT32_MAX) {
        return nullptr;
    }
    return &registry->entries[slot].view;
}

/**
 * return the number of commands currently stored in the registry.
 *
 * @param registry command registry handle, or null.
 * @return total registered command count, or zero when registry is null.
 */
[[nodiscard]] u32 cmd_reg_count(const CommandRegistry* registry) {
    if (registry == nullptr) {
        return 0U;
    }
    return registry->count;
}

/**
 * return the borrowed command snapshot at zero-based registration index.
 *
 * @param registry command registry handle, or null.
 * @param index zero-based index below cmd_reg_count(registry).
 * @return borrowed command snapshot valid until mutation, or null if out of range.
 */
[[nodiscard]] const CmdView* cmd_reg_at(const CommandRegistry* registry, u32 index) {
    if (registry == nullptr || index >= registry->count) {
        return nullptr;
    }
    return &registry->entries[index].view;
}

/**
 * collect up to limit command names and aliases starting with prefix in sorted order.
 *
 * when more than limit entries match, retains the lexicographically smallest limit slices.
 * returned slices borrow registry-owned storage without allocating heap memory.
 *
 * @param registry non-null command registry handle.
 * @param prefix leading bytes to match against command names and aliases.
 * @param out_matches output array receiving matched slices; may be null only when limit is zero.
 * @param limit maximum number of slices to write into out_matches.
 * @param out_count non-null output receiving the number of written slices.
 * @return success status STATUS_OK, or STATUS_ERR_INVALID for null arguments.
 */
[[nodiscard]] ExecStatus cmd_reg_match_prefix(
    const CommandRegistry* registry,
    ByteSlice prefix,
    ByteSlice* out_matches,
    u32 limit,
    u32* out_count
) {
    if (registry == nullptr || out_count == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (limit > 0U && out_matches == nullptr) {
        return STATUS_ERR_INVALID;
    }
    if (prefix.len > 0U && prefix.ptr == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u32 count = 0U;
    for (u32 index = 0U; index < registry->count; index += 1U) {
        const CmdView* view = &registry->entries[index].view;
        if (slice_starts_with(view->name, prefix)) {
            insert_sorted(out_matches, limit, &count, view->name);
        }
        if (view->alias.len > 0U && slice_starts_with(view->alias, prefix)) {
            insert_sorted(out_matches, limit, &count, view->alias);
        }
    }
    *out_count = count;
    return STATUS_OK;
}
