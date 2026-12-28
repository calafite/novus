/*
 * author: Walter Linhares
 * created: 2026-10-15
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

/**
 * opaque identifier addressing one register slot in a register bank.
 */
typedef struct {
    u8 raw;
} RegId;

/**
 * default unnamed register identifier.
 */
constexpr RegId REG_DEFAULT = { .raw = 0 };

/**
 * system clipboard register identifier.
 */
constexpr RegId REG_CLIPBOARD = { .raw = 27 };

/**
 * search pattern register identifier.
 */
constexpr RegId REG_SEARCH = { .raw = 28 };

/**
 * total number of register slots managed by a register bank.
 */
constexpr u8 REG_COUNT = 29;

/**
 * storage for all selections yanked into a single register, packing text
 * payloads contiguously with per-selection byte spans.
 */
typedef struct {
    Allocator allocator;
    ByteBuffer* bytes;
    ByteBuffer* spans;
} RegSlot;

/**
 * complete set of editor registers together with the most recently written
 * register identifier for clipboard read fallback.
 */
typedef struct {
    RegSlot slots[REG_COUNT];
    RegId last_yank;
} Registers;

/**
 * reports whether two register identifiers refer to the same register slot.
 *
 * @param first first register identifier to compare.
 * @param second second register identifier to compare.
 * @return true when both identifiers address the same slot.
 */
[[nodiscard]] static inline bool reg_id_eq(RegId first, RegId second) {
    return first.raw == second.raw;
}

/**
 * initializes an empty register slot ready to accept pushed entries.
 *
 * @param slot register slot to initialize, must not be null.
 * @param allocator allocator used for slot storage.
 */
void reg_slot_init(RegSlot* slot, Allocator allocator);

/**
 * releases all heap memory owned by a register slot.
 *
 * @param slot register slot to destroy, must not be null.
 */
void reg_slot_destroy(RegSlot* slot);

/**
 * appends a text entry to a register slot, leaving the slot unchanged if
 * allocation fails.
 *
 * @param slot target register slot, must not be null.
 * @param value byte slice to append; pointer must be valid when non-empty.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus reg_slot_push(RegSlot* slot, ByteSlice value);

/**
 * returns the number of text entries stored in a register slot.
 *
 * @param slot register slot to inspect, must not be null.
 * @return entry count held by the slot.
 */
[[nodiscard]] u64 reg_slot_count(const RegSlot* slot);

/**
 * returns the byte slice for a single entry in a register slot.
 *
 * @param slot register slot to read, must not be null.
 * @param index zero-based entry index, must be less than the slot entry count.
 * @return byte slice pointing into the slot storage.
 */
[[nodiscard]] ByteSlice reg_slot_value(const RegSlot* slot, u64 index);

/**
 * initializes all register slots in a bank and sets the last yank register to
 * the default slot.
 *
 * @param regs register bank to initialize, must not be null.
 * @param allocator allocator used for all register slot storage.
 */
void reg_init(Registers* regs, Allocator allocator);

/**
 * releases all register slots owned by a register bank.
 *
 * @param regs register bank to destroy, must not be null.
 */
void reg_destroy(Registers* regs);

/**
 * maps a register key codepoint to its register identifier. accepts double
 * quote for default, plus for clipboard, slash for search, and lowercase ASCII
 * letters for named registers.
 *
 * @param codepoint unicode scalar value identifying a register.
 * @param out destination receiving the resolved identifier, must not be null.
 * @return true when the codepoint names a valid register, false otherwise.
 */
[[nodiscard]] bool reg_from_char(u32 codepoint, RegId* out);

/**
 * transfers ownership of a staged slot into the target register and updates
 * the last yank fallback register. the previous contents of the target slot
 * are swapped back into the caller slot for cleanup.
 *
 * @param regs register bank to update, must not be null.
 * @param id target register identifier within bounds.
 * @param slot staged slot whose contents are committed, must not be null.
 */
void reg_commit(Registers* regs, RegId id, RegSlot* slot);

/**
 * returns the entry count for a register, resolving an empty clipboard slot
 * to the last internal yank because the system clipboard cannot be read back
 * synchronously.
 *
 * @param regs register bank to query, must not be null.
 * @param id target register identifier within bounds.
 * @return number of entries available when reading the register.
 */
[[nodiscard]] u64 reg_count(const Registers* regs, RegId id);

/**
 * returns a stored entry from a register using the same clipboard fallback
 * resolution as counting entries.
 *
 * @param regs register bank to query, must not be null.
 * @param id target register identifier within bounds.
 * @param index zero-based entry index within the resolved slot.
 * @return byte slice for the requested entry.
 */
[[nodiscard]] ByteSlice reg_value(const Registers* regs, RegId id, u64 index);

/**
 * converts a valid register identifier back to its single-byte key character.
 *
 * @param id register identifier within bounds.
 * @return ASCII character representing the register.
 */
[[nodiscard]] u8 reg_to_char(RegId id);

/**
 * reports whether a register slot directly contains at least one entry without
 * applying clipboard fallback.
 *
 * @param regs register bank to inspect, must not be null.
 * @param id target register identifier within bounds.
 * @return true when the register slot itself is non-empty.
 */
[[nodiscard]] bool reg_is_populated(const Registers* regs, RegId id);

/**
 * returns the first entry directly stored in a register slot for previewing,
 * or an empty slice when the slot has no entries.
 *
 * @param regs register bank to inspect, must not be null.
 * @param id target register identifier within bounds.
 * @return first stored entry, or an empty slice when unpopulated.
 */
[[nodiscard]] ByteSlice reg_slot_preview(const Registers* regs, RegId id);
