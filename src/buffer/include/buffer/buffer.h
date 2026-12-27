/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-27
 */
#pragma once

#include "buffer/change.h"
#include "buffer/piece_tree.h"
#include "buffer/store.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t UNDO_LIMIT_UNLIMITED = UINT32_MAX;

typedef struct Buffer {
    OrigStore orig;
    AddStore add;
    PieceTree pieces;
    UndoTree* undo;
    NodeId active_root;
    HeapBuf file_path;
    FileStat disk_stat;
    bool has_disk_stat;
    uint32_t next_gen;
    uint32_t open_gen;
    ChangeSet* open_changes;
    HeapBuf open_pre_sel;
    uint32_t undo_limit;
    UndoId saved_undo_id;
    bool bom;
    bool crlf;
    bool format_dirty;
} Buffer;

/*
 * File encoding state. The buffer text is always LF-separated and BOM-free, so change sets,
 * selections and LSP offsets never see a CR that the file only uses as half of a line ending.
 * buffer_open_file detects a UTF-8 BOM and the line ending: CRLF when the file has more CRLF
 * than bare LF line ends (a tie follows the first line), LF otherwise. A CRLF file is stored
 * with CRLF folded to LF; an LF file is stored as it is, stray CRs included. buffer_save writes
 * the BOM first and expands every LF to CRLF when crlf is set, so files that use one ending
 * round-trip byte for byte; a CRLF file with some bare LF lines is saved with all CRLF.
 */
void buffer_set_crlf(Buffer* buf, bool crlf);
void buffer_set_bom(Buffer* buf, bool bom);

[[nodiscard]] ExecStatus buffer_init_empty(Buffer* buf);
[[nodiscard]] ExecStatus buffer_open_file(
    Buffer* buf,
    Arena* scratch,
    ByteSlice path,
    uint64_t mmap_threshold
);
void buffer_destroy(Buffer* buf);

bool buffer_is_dirty(const Buffer* buf);
uint64_t buffer_total_bytes(const Buffer* buf);
uint64_t buffer_line_count(const Buffer* buf);
[[nodiscard]] ExecStatus buffer_line_start(
    const Buffer* buf,
    uint64_t line_idx,
    uint64_t* out_byte_offset
);
[[nodiscard]] ExecStatus buffer_line_range(
    const Buffer* buf,
    uint64_t line_idx,
    uint64_t* out_start,
    uint64_t* out_end_excl_lf
);
[[nodiscard]] ExecStatus buffer_byte_to_line(
    const Buffer* buf,
    uint64_t byte_offset,
    uint64_t* out_line_idx,
    uint64_t* out_line_start
);
[[nodiscard]] ExecStatus buffer_read(
    const Buffer* buf,
    uint64_t offset,
    uint64_t len,
    uint8_t* dst
);

[[nodiscard]] ExecStatus buffer_begin_edit(Buffer* buf, ByteSlice pre_sel);
[[nodiscard]] ExecStatus buffer_edit_replace(
    Buffer* buf,
    uint64_t pos,
    uint64_t del_len,
    ByteSlice ins_text,
    uint64_t* out_actual_pos,
    uint64_t* out_actual_del_len
);
[[nodiscard]] ExecStatus buffer_commit_edit(Buffer* buf, ByteSlice post_sel, UndoId* out_undo_id);
[[nodiscard]] ExecStatus buffer_apply_edit(
    Buffer* buf,
    uint64_t pos,
    uint64_t del_len,
    ByteSlice ins_text,
    ByteSlice pre_sel,
    ByteSlice post_sel,
    UndoId* out_undo_id
);

[[nodiscard]] ExecStatus buffer_compact_pieces(Buffer* buf);
[[nodiscard]] ExecStatus buffer_set_undo_limit(Buffer* buf, uint32_t limit);
[[nodiscard]] ExecStatus buffer_undo(Buffer* buf, HeapBuf* out_steps);
[[nodiscard]] ExecStatus buffer_redo(Buffer* buf, HeapBuf* out_steps);
[[nodiscard]] ExecStatus buffer_checkout_undo(Buffer* buf, UndoId target, HeapBuf* out_steps);

[[nodiscard]] ExecStatus buffer_save(
    Buffer* buf,
    Arena* scratch,
    ByteSlice override_path,
    bool force
);

/**
 * construct a text source reflecting the current active root of a buffer.
 *
 * queries observe the buffer active root dynamically without storing a snapshot pointer.
 * the buffer must outlive the returned source.
 *
 * @param buffer non-null pointer to the backing buffer
 * @return text source bound to the buffer
 */
[[nodiscard]] TextSource buffer_text_source(const Buffer* buffer);
