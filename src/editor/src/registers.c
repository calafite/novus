/*
 * author: Walter Linhares
 * created: 2026-10-15
 * modified: 2026-12-28
 */
#include "editor/registers.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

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
 * resolves reads against a register identifier, falling back from an empty
 * clipboard register to the most recently written register.
 *
 * @param regs register bank to query, must not be null.
 * @param id target register identifier within bounds.
 * @return pointer to the resolved register slot.
 */
[[nodiscard]] static const RegSlot* resolve_slot(const Registers* regs, RegId id) {
    assert(regs != nullptr);
    assert(id.raw < REG_COUNT);

    const RegSlot* slot = &regs->slots[id.raw];
    const bool use_fallback = reg_id_eq(id, REG_CLIPBOARD) && reg_slot_count(slot) == 0;
    if (use_fallback) {
        assert(regs->last_yank.raw < REG_COUNT);
        return &regs->slots[regs->last_yank.raw];
    }
    return slot;
}

/**
 * initializes an empty register slot ready to accept pushed entries.
 *
 * @param slot register slot to initialize, must not be null.
 * @param allocator allocator used for slot storage.
 */
void reg_slot_init(RegSlot* slot, Allocator allocator) {
    assert(slot != nullptr);

    *slot = (RegSlot){ .allocator = allocator };
}

/**
 * releases all heap memory owned by a register slot.
 *
 * @param slot register slot to destroy, must not be null.
 */
void reg_slot_destroy(RegSlot* slot) {
    assert(slot != nullptr);

    byte_buffer_destroy(slot->bytes);
    byte_buffer_destroy(slot->spans);
    slot->bytes = nullptr;
    slot->spans = nullptr;
}

/**
 * appends a text entry to a register slot, rolling back the payload length if
 * recording the span fails.
 *
 * @param slot target register slot, must not be null.
 * @param value byte slice to append; pointer must be valid when non-empty.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus reg_slot_push(RegSlot* slot, ByteSlice value) {
    assert(slot != nullptr);
    assert(value.len == 0 || value.ptr != nullptr);

    TRY(ensure_buf(&slot->bytes, slot->allocator));
    TRY(ensure_buf(&slot->spans, slot->allocator));
    const ByteSpan span = { .off = byte_buffer_length(slot->bytes), .len = value.len };
    ExecStatus status = byte_buffer_append(slot->bytes, value);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_append(
        slot->spans, slice_from_parts(reinterpret_cast(const u8*, &span), sizeof(span))
    );
    if (status != STATUS_OK) {
        const ExecStatus rollback = byte_buffer_resize(slot->bytes, span.off);
        assert(rollback == STATUS_OK);
        static_cast(void, rollback);
    }
    return status;
}

/**
 * returns the number of text entries stored in a register slot.
 *
 * @param slot register slot to inspect, must not be null.
 * @return entry count held by the slot.
 */
[[nodiscard]] u64 reg_slot_count(const RegSlot* slot) {
    assert(slot != nullptr);

    return byte_buffer_length(slot->spans) / static_cast(u64, sizeof(ByteSpan));
}

/**
 * returns the byte slice for a single entry in a register slot.
 *
 * @param slot register slot to read, must not be null.
 * @param index zero-based entry index, must be less than the slot entry count.
 * @return byte slice pointing into the slot storage.
 */
[[nodiscard]] ByteSlice reg_slot_value(const RegSlot* slot, u64 index) {
    assert(slot != nullptr);
    assert(index < reg_slot_count(slot));

    const ByteSpan* spans = reinterpret_cast(
        const ByteSpan*, reinterpret_cast(const void*, byte_buffer_data(slot->spans))
    );
    const ByteSpan span = spans[index];
    if (span.len == 0) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(slot->bytes) + span.off, span.len);
}

/**
 * initializes all register slots in a bank and sets the last yank register to
 * the default slot.
 *
 * @param regs register bank to initialize, must not be null.
 * @param allocator allocator used for all register slot storage.
 */
void reg_init(Registers* regs, Allocator allocator) {
    assert(regs != nullptr);

    for (u8 index = 0; index < REG_COUNT; index += 1U) {
        reg_slot_init(&regs->slots[index], allocator);
    }
    regs->last_yank = REG_DEFAULT;
}

/**
 * releases all register slots owned by a register bank.
 *
 * @param regs register bank to destroy, must not be null.
 */
void reg_destroy(Registers* regs) {
    assert(regs != nullptr);

    for (u8 index = 0; index < REG_COUNT; index += 1U) {
        reg_slot_destroy(&regs->slots[index]);
    }
}

/**
 * maps a register key codepoint to its register identifier.
 *
 * @param codepoint unicode scalar value identifying a register.
 * @param out destination receiving the resolved identifier, must not be null.
 * @return true when the codepoint names a valid register, false otherwise.
 */
[[nodiscard]] bool reg_from_char(u32 codepoint, RegId* out) {
    assert(out != nullptr);

    switch (codepoint) {
    case '"':
        *out = REG_DEFAULT;
        return true;
    case '+':
        *out = REG_CLIPBOARD;
        return true;
    case '/':
        *out = REG_SEARCH;
        return true;
    default:
        if (codepoint >= 'a' && codepoint <= 'z') {
            *out = (RegId){ .raw = u8_from_u32(codepoint - 'a' + 1U) };
            return true;
        }
        return false;
    }
}

/**
 * transfers ownership of a staged slot into the target register and updates
 * the last yank fallback register.
 *
 * @param regs register bank to update, must not be null.
 * @param id target register identifier within bounds.
 * @param slot staged slot whose contents are committed, must not be null.
 */
void reg_commit(Registers* regs, RegId id, RegSlot* slot) {
    assert(regs != nullptr);
    assert(id.raw < REG_COUNT);
    assert(slot != nullptr);

    const RegSlot previous = regs->slots[id.raw];
    regs->slots[id.raw] = *slot;
    *slot = previous;
    regs->last_yank = id;
}

/**
 * returns the entry count for a register, applying clipboard fallback when
 * needed.
 *
 * @param regs register bank to query, must not be null.
 * @param id target register identifier within bounds.
 * @return number of entries available when reading the register.
 */
[[nodiscard]] u64 reg_count(const Registers* regs, RegId id) {
    assert(regs != nullptr);

    return reg_slot_count(resolve_slot(regs, id));
}

/**
 * returns a stored entry from a register, applying clipboard fallback when
 * needed.
 *
 * @param regs register bank to query, must not be null.
 * @param id target register identifier within bounds.
 * @param index zero-based entry index within the resolved slot.
 * @return byte slice for the requested entry.
 */
[[nodiscard]] ByteSlice reg_value(const Registers* regs, RegId id, u64 index) {
    assert(regs != nullptr);

    return reg_slot_value(resolve_slot(regs, id), index);
}

/**
 * converts a valid register identifier back to its single-byte key character.
 *
 * @param id register identifier within bounds.
 * @return ASCII character representing the register.
 */
[[nodiscard]] u8 reg_to_char(RegId id) {
    assert(id.raw < REG_COUNT);

    if (reg_id_eq(id, REG_DEFAULT)) {
        return '"';
    }
    if (reg_id_eq(id, REG_CLIPBOARD)) {
        return '+';
    }
    if (reg_id_eq(id, REG_SEARCH)) {
        return '/';
    }
    return u8_from_u32(static_cast(u32, 'a') + (id.raw - 1U));
}

/**
 * reports whether a register slot directly contains at least one entry without
 * applying clipboard fallback.
 *
 * @param regs register bank to inspect, must not be null.
 * @param id target register identifier within bounds.
 * @return true when the register slot itself is non-empty.
 */
[[nodiscard]] bool reg_is_populated(const Registers* regs, RegId id) {
    assert(regs != nullptr);
    assert(id.raw < REG_COUNT);

    return reg_slot_count(&regs->slots[id.raw]) > 0;
}

/**
 * returns the first entry directly stored in a register slot for previewing,
 * or an empty slice when the slot has no entries.
 *
 * @param regs register bank to inspect, must not be null.
 * @param id target register identifier within bounds.
 * @return first stored entry, or an empty slice when unpopulated.
 */
[[nodiscard]] ByteSlice reg_slot_preview(const Registers* regs, RegId id) {
    assert(regs != nullptr);
    assert(id.raw < REG_COUNT);

    const RegSlot* slot = &regs->slots[id.raw];
    if (reg_slot_count(slot) == 0) {
        return slice_empty();
    }
    return reg_slot_value(slot, 0);
}
