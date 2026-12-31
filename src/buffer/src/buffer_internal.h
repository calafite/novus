/*
 * author: Walter Linhares
 * created: 2026-12-31
 * modified: 2026-12-31
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "piece_tree_internal.h"
#include "store_internal.h"

struct Buffer {
    Allocator allocator;
    OrigStore orig;
    AddStore add;
    PieceTree pieces;
    UndoTree* undo;
    NodeId active_root;
    ByteBuffer* file_path;
    ByteBuffer* recovery_path;
    FileStat disk_stat;
    bool has_disk_stat;
    u32 next_gen;
    u32 open_gen;
    u64 edit_rev;
    ChangeSet* open_changes;
    ChangeSet* batch_changes;
    ByteBuffer* open_pre_sel;
    ByteBuffer* observers;
    u32 undo_limit;
    UndoId saved_undo_id;
    bool bom;
    bool crlf;
    bool format_dirty;
    bool durability_unknown;
};

/**
 * compare disk snapshots using the stable fields that detect external changes.
 *
 * @param left first file snapshot.
 * @param right second file snapshot.
 * @return true when tracked disk metadata matches.
 */
bool buffer_stat_matches_disk(const FileStat* left, const FileStat* right);

/**
 * notify registered observers after a save has committed successfully.
 *
 * @param buffer saved buffer whose observers receive the event.
 */
void buffer_notify_saved(const Buffer* buffer);
