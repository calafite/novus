#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/mem.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t WORD_LEN_MIN = 3;
constexpr uint32_t WORD_LEN_MAX = 64;
constexpr uint64_t WORD_OCC_MAX = 65536;
constexpr uint64_t WORD_BUFFER_BYTES_MAX = 16ULL * 1024ULL * 1024ULL;

/* One identifier-like word of the buffer: [start, start + len). */
typedef struct {
    uint64_t start;
    uint32_t len;
    uint32_t hash;
} WordOcc;

/*
 * The words of one buffer in text order, kept current from change sets. valid says occ matches
 * the text; total is the buffer length it was built for, a guard against edits that bypassed
 * words_on_changes. A buffer too large or with too many words stays invalid and is rescanned
 * whenever the index is needed.
 */
typedef struct {
    HeapBuf occ;
    uint64_t total;
    bool valid;
} WordIndex;

bool word_is_byte(uint8_t byte);

void words_init(WordIndex* idx);
void words_destroy(WordIndex* idx);
void words_invalidate(WordIndex* idx);

uint64_t words_count(const WordIndex* idx);
const WordOcc* words_items(const WordIndex* idx);

/* Scans the whole buffer. STATUS_ERR_OVERFLOW when it exceeds the caps, leaving idx invalid. */
[[nodiscard]] ExecStatus words_rebuild(WordIndex* idx, const Buffer* buf);

/*
 * Brings the index in line with the buffer after a transaction, whose change set is in
 * pre-transaction coordinates and whose result the buffer already shows. Occurrences that touch a
 * change are dropped and the text around each change, widened to word boundaries, is scanned
 * again; the others only shift. The result equals words_rebuild. An invalid index is left alone.
 */
[[nodiscard]] ExecStatus words_on_changes(WordIndex* idx, const Buffer* buf, const ChangeSet* cs);

/*
 * The same after undo or redo. One step maps like a transaction; several, whose intermediate texts
 * are gone, invalidate the index.
 */
[[nodiscard]] ExecStatus words_on_steps(
    WordIndex* idx,
    const Buffer* buf,
    const UndoStep* steps,
    uint64_t count
);

/* Rebuilds when the index is invalid or the buffer length differs from the one it was built for. */
[[nodiscard]] ExecStatus words_ensure(WordIndex* idx, const Buffer* buf);
