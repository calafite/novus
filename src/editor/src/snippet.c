/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-30
 */
#include "snippet.h"

#include "core/allocator.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

typedef struct {
    SnipView view;
    u8* text;
    u64 text_len;
    u64 precedence;
} SnipEntry;

typedef struct {
    SnipEntry entries[64];
    u32 replaces[64];
    u32 add_count;
} SnipBatch;

struct SnipRegistry {
    Allocator allocator;
    SnipEntry* entries;
    u32 count;
    u32 cap;
    u32 next_id;
    u64 next_precedence;
};

[[nodiscard]] static ExecStatus build_entry(
    SnipRegistry* registry,
    const SnipSpec* spec,
    u32 id,
    SnipEntry* out
);

/**
 * validate one byte from the ASCII snippet-name alphabet.
 *
 * @param byte candidate name byte.
 * @return true for an ASCII letter, digit, or underscore.
 */
[[nodiscard]] static bool name_byte_valid(u8 byte) {
    bool upper = byte >= 'A' && byte <= 'Z';
    bool lower = byte >= 'a' && byte <= 'z';
    bool digit = byte >= '0' && byte <= '9';
    return upper || lower || digit || byte == '_';
}

/**
 * validate a snippet name and every borrowed input slice.
 *
 * @param spec candidate definition.
 * @return true when all fields are structurally valid.
 */
[[nodiscard]] static bool spec_valid(const SnipSpec* spec) {
    if (spec == nullptr) {
        return false;
    }
    if (spec->name.ptr == nullptr || spec->name.len == 0U) {
        return false;
    }
    if (spec->lang.len > 0U && spec->lang.ptr == nullptr) {
        return false;
    }
    if (spec->detail.len > 0U && spec->detail.ptr == nullptr) {
        return false;
    }
    if (spec->expand == nullptr) {
        return false;
    }
    for (u64 index = 0U; index < spec->name.len; index += 1U) {
        u8 byte = spec->name.ptr[index];
        if (!name_byte_valid(byte)) {
            return false;
        }
    }
    return true;
}

/**
 * locate an active definition by id.
 *
 * @param registry registry being searched.
 * @param id stable definition id.
 * @return entry index, or UINT32_MAX when absent.
 */
[[nodiscard]] static u32 find_id(const SnipRegistry* registry, u32 id) {
    for (u32 index = 0U; index < registry->count; index += 1U) {
        if (registry->entries[index].view.id == id) {
            return index;
        }
    }
    return UINT32_MAX;
}

/**
 * find a same-owner and same-origin definition by name and language.
 *
 * @param registry registry being searched.
 * @param spec candidate definition.
 * @return matching entry index, or UINT32_MAX when absent.
 */
[[nodiscard]] static u32 find_owned(const SnipRegistry* registry, const SnipSpec* spec) {
    for (u32 index = 0U; index < registry->count; index += 1U) {
        const SnipEntry* entry = &registry->entries[index];
        if (entry->view.owner != spec->owner || entry->view.origin != spec->origin) {
            continue;
        }
        if (slice_eq(entry->view.name, spec->name) && slice_eq(entry->view.lang, spec->lang)) {
            return index;
        }
    }
    return UINT32_MAX;
}

/**
 * grow registry slots for one more owned definition.
 *
 * @param registry registry to grow.
 * @return success, overflow, or allocation failure.
 */
[[nodiscard]] static ExecStatus grow_registry(SnipRegistry* registry, u32 needed) {
    if (needed <= registry->cap) {
        return STATUS_OK;
    }
    u32 cap = 16U;
    if (registry->cap > 0U) {
        cap = registry->cap;
        while (cap < needed) {
            if (cap > UINT32_MAX / 2U) {
                return STATUS_ERR_OVERFLOW;
            }
            cap *= 2U;
        }
    } else {
        while (cap < needed) {
            cap *= 2U;
        }
    }
    ReallocSpec resize = {
        .memory = registry->entries,
        .old_size = static_cast(u64, registry->cap) * static_cast(u64, sizeof(SnipEntry)),
        .new_size = static_cast(u64, cap) * static_cast(u64, sizeof(SnipEntry)),
        .alignment = static_cast(u64, alignof(SnipEntry)),
    };
    void* memory = nullptr;
    TRY(allocator_realloc(registry->allocator, resize, &memory));
    registry->entries = static_cast(SnipEntry*, memory);
    registry->cap = cap;
    return STATUS_OK;
}

/**
 * release every prepared entry that was not committed.
 *
 * @param registry storage owner.
 * @param entries prepared entries.
 * @param count number of entries to release.
 */
static void free_batch(SnipRegistry* registry, SnipBatch* batch, u32 count) {
    for (u32 index = 0U; index < count; index += 1U) {
        allocator_free(
            registry->allocator, batch->entries[index].text, batch->entries[index].text_len
        );
    }
}

/**
 * build every owned entry before the registry is mutated.
 *
 * @param registry storage owner.
 * @param specs definitions to prepare.
 * @param count number of definitions.
 * @param batch destination for prepared data and replacement indexes.
 * @return success, invalid input, overflow, or allocation failure.
 */
[[nodiscard]] static ExecStatus prepare_batch(
    SnipRegistry* registry,
    const SnipSpec* specs,
    u32 count,
    SnipBatch* batch
) {
    bool ids_overflow = count > UINT32_MAX - registry->next_id;
    bool order_overflow = count > UINT64_MAX - registry->next_precedence;
    if (ids_overflow || order_overflow) {
        return STATUS_ERR_OVERFLOW;
    }
    for (u32 index = 0U; index < count; index += 1U) {
        if (!spec_valid(&specs[index])) {
            free_batch(registry, batch, index);
            return STATUS_ERR_INVALID;
        }
        u32 replace = find_owned(registry, &specs[index]);
        batch->replaces[index] = replace;
        u32 id = registry->next_id + batch->add_count;
        if (replace != UINT32_MAX) {
            id = registry->entries[replace].view.id;
        } else {
            batch->add_count += 1U;
        }
        ExecStatus status = build_entry(registry, &specs[index], id, &batch->entries[index]);
        if (status != STATUS_OK) {
            free_batch(registry, batch, index);
            return status;
        }
        batch->entries[index].precedence = registry->next_precedence + index;
    }
    return STATUS_OK;
}

/**
 * copy definition strings into one allocation and initialize its view.
 *
 * @param registry owner of the allocation.
 * @param spec validated definition.
 * @param id stable id assigned to the definition.
 * @param out destination entry.
 * @return success, overflow, or allocation failure.
 */
[[nodiscard]] static ExecStatus build_entry(
    SnipRegistry* registry,
    const SnipSpec* spec,
    u32 id,
    SnipEntry* out
) {
    if (spec->lang.len > UINT64_MAX - spec->name.len) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 size = spec->name.len + spec->lang.len;
    if (spec->detail.len > UINT64_MAX - size) {
        return STATUS_ERR_OVERFLOW;
    }
    size += spec->detail.len;
    void* memory = nullptr;
    TRY(allocator_alloc(registry->allocator, size, 1U, &memory));
    u8* text = static_cast(u8*, memory);
    core_memcpy(text, spec->name.ptr, spec->name.len);
    u64 offset = spec->name.len;
    ByteSlice lang = slice_empty();
    if (spec->lang.len > 0U) {
        core_memcpy(text + offset, spec->lang.ptr, spec->lang.len);
        lang = slice_from_parts(text + offset, spec->lang.len);
        offset += spec->lang.len;
    }
    ByteSlice detail = slice_empty();
    if (spec->detail.len > 0U) {
        core_memcpy(text + offset, spec->detail.ptr, spec->detail.len);
        detail = slice_from_parts(text + offset, spec->detail.len);
    }
    *out = (SnipEntry){
        .view = {
            .id = id,
            .name = slice_from_parts(text, spec->name.len),
            .lang = lang,
            .detail = detail,
            .owner = spec->owner,
            .token = spec->token,
            .expand = spec->expand,
            .context = spec->context,
            .origin = spec->origin,
        },
        .text = text,
        .text_len = size,
    };
    return STATUS_OK;
}

/**
 * allocate and initialize an empty snippet registry.
 *
 * @param allocator storage allocator.
 * @param out_reg destination for the registry.
 * @return success, invalid input, or allocation failure.
 */
[[nodiscard]] ExecStatus snip_reg_create(Allocator allocator, SnipRegistry** out_reg) {
    if (out_reg == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    SnipRegistry* registry = nullptr;
    TRY(allocator_new(allocator, SnipRegistry, &registry));
    registry->allocator = allocator;
    registry->next_id = 1U;
    *out_reg = registry;
    return STATUS_OK;
}

/**
 * release all registry storage.
 *
 * @param registry registry to destroy, or null.
 */
void snip_reg_destroy(SnipRegistry* registry) {
    if (registry == nullptr) {
        return;
    }
    Allocator allocator = registry->allocator;
    for (u32 index = 0U; index < registry->count; index += 1U) {
        allocator_free(allocator, registry->entries[index].text, registry->entries[index].text_len);
    }
    u64 bytes = static_cast(u64, registry->cap) * static_cast(u64, sizeof(SnipEntry));
    allocator_free(allocator, registry->entries, bytes);
    allocator_delete(allocator, SnipRegistry, registry);
}

/**
 * add or replace a copied snippet definition.
 *
 * @param registry mutable registry.
 * @param spec definition to copy.
 * @param out_id destination for the stable id.
 * @param out_old_token destination for replaced provider token.
 * @return success, invalid input, overflow, or allocation failure.
 */
[[nodiscard]] ExecStatus snip_reg_put(
    SnipRegistry* registry,
    const SnipSpec* spec,
    u32* out_id,
    u32* out_old_token
) {
    if (registry == nullptr || !spec_valid(spec)) {
        return STATUS_ERR_INVALID;
    }
    if (out_id == nullptr || out_old_token == nullptr) {
        return STATUS_ERR_INVALID;
    }
    u32 replace = find_owned(registry, spec);
    if (replace == UINT32_MAX && registry->next_id == UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 id = registry->next_id;
    if (replace != UINT32_MAX) {
        id = registry->entries[replace].view.id;
    }
    SnipEntry entry = { 0 };
    TRY(build_entry(registry, spec, id, &entry));
    entry.precedence = registry->next_precedence;
    if (replace == UINT32_MAX) {
        ExecStatus status = grow_registry(registry, registry->count + 1U);
        if (status != STATUS_OK) {
            allocator_free(registry->allocator, entry.text, entry.text_len);
            return status;
        }
        registry->entries[registry->count] = entry;
        registry->count += 1U;
        registry->next_id += 1U;
        *out_old_token = 0U;
    } else {
        SnipEntry* old = &registry->entries[replace];
        *out_old_token = old->view.token;
        allocator_free(registry->allocator, old->text, old->text_len);
        *old = entry;
    }
    registry->next_precedence += 1U;
    *out_id = id;
    return STATUS_OK;
}

/**
 * prepare every replacement before changing the registry, then commit the group.
 *
 * @param registry mutable registry.
 * @param specs distinct definition keys to register.
 * @param count number of entries in each array.
 * @param out_ids destination array for stable definition ids.
 * @param out_old_tokens destination array for replaced callbacks, or zero.
 * @return success, invalid input, overflow, or allocation failure without changes.
 */
[[nodiscard]] ExecStatus snip_reg_put_batch(
    SnipRegistry* registry,
    const SnipSpec* specs,
    u32 count,
    u32* out_ids,
    u32* out_old_tokens
) {
    bool bad_ptr = registry == nullptr || specs == nullptr || out_ids == nullptr;
    bool bad_output = out_old_tokens == nullptr || count == 0U || count > 64U;
    if (bad_ptr || bad_output) {
        return STATUS_ERR_INVALID;
    }
    SnipBatch batch = { 0 };
    TRY(prepare_batch(registry, specs, count, &batch));
    if (batch.add_count > UINT32_MAX - registry->count) {
        free_batch(registry, &batch, count);
        return STATUS_ERR_OVERFLOW;
    }
    {
        ExecStatus status = grow_registry(registry, registry->count + batch.add_count);
        if (status != STATUS_OK) {
            free_batch(registry, &batch, count);
            return status;
        }
    }
    for (u32 index = 0U; index < count; index += 1U) {
        u32 replace = batch.replaces[index];
        if (replace == UINT32_MAX) {
            registry->entries[registry->count] = batch.entries[index];
            registry->count += 1U;
            out_old_tokens[index] = 0U;
        } else {
            SnipEntry* old = &registry->entries[replace];
            out_old_tokens[index] = old->view.token;
            allocator_free(registry->allocator, old->text, old->text_len);
            *old = batch.entries[index];
        }
        out_ids[index] = batch.entries[index].view.id;
    }
    registry->next_id += batch.add_count;
    registry->next_precedence += count;
    return STATUS_OK;
}

/**
 * remove an active definition without disturbing shadowed definitions.
 *
 * @param registry mutable registry.
 * @param id stable definition id.
 * @param out_token destination for the removed provider token.
 * @return true when removed.
 */
[[nodiscard]] bool snip_reg_remove(SnipRegistry* registry, u32 id, u32* out_token) {
    if (registry == nullptr) {
        return false;
    }
    u32 index = find_id(registry, id);
    if (index == UINT32_MAX) {
        return false;
    }
    SnipEntry* entry = &registry->entries[index];
    if (out_token != nullptr) {
        *out_token = entry->view.token;
    }
    allocator_free(registry->allocator, entry->text, entry->text_len);
    u32 last = registry->count - 1U;
    if (index != last) {
        registry->entries[index] = registry->entries[last];
    }
    registry->count -= 1U;
    return true;
}

/**
 * report whether a definition applies to a language.
 *
 * @param entry definition being tested.
 * @param language requested language.
 * @return true for a global definition or an exact language match.
 */
[[nodiscard]] static bool applies_to(const SnipEntry* entry, ByteSlice language) {
    return entry->view.lang.len == 0U || slice_eq(entry->view.lang, language);
}

/**
 * report whether one applicable definition outranks another of the same name.
 *
 * source decides first, then language specificity, then registration order.
 * owners never affect precedence.
 *
 * @param rival definition that may take priority.
 * @param entry definition being compared.
 * @return true when rival hides entry.
 */
[[nodiscard]] static bool outranks(const SnipEntry* rival, const SnipEntry* entry) {
    if (rival->view.origin != entry->view.origin) {
        return rival->view.origin > entry->view.origin;
    }
    const bool rival_specific = rival->view.lang.len > 0U;
    const bool entry_specific = entry->view.lang.len > 0U;
    if (rival_specific != entry_specific) {
        return rival_specific;
    }
    return rival->precedence > entry->precedence;
}

/**
 * report whether another applicable definition hides this one.
 *
 * @param registry registry being queried.
 * @param entry applicable definition stored in the registry.
 * @param language requested language.
 * @return true when a preferred definition has the same name.
 */
[[nodiscard]] static bool is_shadowed(
    const SnipRegistry* registry,
    const SnipEntry* entry,
    ByteSlice language
) {
    for (u32 index = 0U; index < registry->count; index += 1U) {
        const SnipEntry* rival = &registry->entries[index];
        bool same_name = slice_eq(rival->view.name, entry->view.name);
        bool applies = applies_to(rival, language);
        if (rival == entry) {
            continue;
        }
        if (!same_name || !applies) {
            continue;
        }
        if (outranks(rival, entry)) {
            return true;
        }
    }
    return false;
}

/**
 * return the next visible definition applicable to a language.
 *
 * @param registry registry to query.
 * @param language requested language.
 * @param io_index in/out scan index.
 * @param out destination snapshot.
 * @return true when a visible entry was found.
 */
[[nodiscard]] bool snip_reg_next(
    const SnipRegistry* registry,
    ByteSlice language,
    u32* io_index,
    SnipView* out
) {
    if (registry == nullptr) {
        return false;
    }
    if (io_index == nullptr || out == nullptr) {
        return false;
    }
    while (*io_index < registry->count) {
        const SnipEntry* entry = &registry->entries[*io_index];
        *io_index += 1U;
        if (applies_to(entry, language) && !is_shadowed(registry, entry, language)) {
            *out = entry->view;
            return true;
        }
    }
    return false;
}

/**
 * look up one active definition by stable id.
 *
 * @param registry registry to query.
 * @param id stable definition id.
 * @param out destination snapshot.
 * @return true when the id remains active.
 */
[[nodiscard]] bool snip_reg_find(const SnipRegistry* registry, u32 id, SnipView* out) {
    if (registry == nullptr || out == nullptr) {
        return false;
    }
    u32 index = find_id(registry, id);
    if (index == UINT32_MAX) {
        return false;
    }
    *out = registry->entries[index].view;
    return true;
}

/**
 * return the next active definition without applying language precedence.
 *
 * @param registry registry to query.
 * @param io_index in/out scan position.
 * @param out destination snapshot.
 * @return true when an active entry was found.
 */
[[nodiscard]] bool snip_reg_next_any(const SnipRegistry* registry, u32* io_index, SnipView* out) {
    if (registry == nullptr) {
        return false;
    }
    if (io_index == nullptr || out == nullptr) {
        return false;
    }
    if (*io_index >= registry->count) {
        return false;
    }
    *out = registry->entries[*io_index].view;
    *io_index += 1U;
    return true;
}
