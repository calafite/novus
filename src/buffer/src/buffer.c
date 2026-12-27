/*
 * author: Walter Linhares
 * created: 2026-09-13
 * modified: 2026-12-27
 */
#include "buffer/buffer.h"

#include "buffer/change.h"
#include "buffer/piece_tree.h"
#include "buffer/store.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

constexpr uint64_t WRITE_BLOCK = 8192;
constexpr uint64_t BOM_LEN = 3;
static const uint8_t BOM_BYTES[BOM_LEN] = { 0xEF, 0xBB, 0xBF };

typedef struct {
    int32_t fd;
    uint8_t block[WRITE_BLOCK];
    uint64_t len;
    uint64_t written;
} Writer;

static ExecStatus writer_flush(Writer* w) {
    ExecStatus st = fs_write_all(w->fd, slice_from_parts(w->block, w->len));
    w->written += w->len;
    w->len = 0;
    return st;
}

static ExecStatus writer_put(Writer* w, uint8_t byte) {
    w->block[w->len] = byte;
    w->len += 1U;
    return w->len + 2U > WRITE_BLOCK ? writer_flush(w) : STATUS_OK;
}

static ExecStatus write_tree_to_fd(const Buffer* buf, int32_t fd, uint64_t* out_written) {
    Writer* w = &(Writer){ .fd = fd };
    ExecStatus st = STATUS_OK;
    for (uint64_t i = 0; buf->bom && i < BOM_LEN && st == STATUS_OK; i += 1U) {
        st = writer_put(w, BOM_BYTES[i]);
    }
    PieceCursor cur = { 0 };
    piece_cursor_seek(&cur, &buf->pieces, buf->active_root, 0);
    ByteSlice chunk = slice_empty();
    while (st == STATUS_OK && piece_cursor_next_chunk(&cur, &chunk)) {
        if (!buf->crlf) {
            st = writer_flush(w);
            if (st == STATUS_OK) {
                st = fs_write_all(fd, chunk);
                w->written += chunk.len;
            }
            continue;
        }
        for (uint64_t i = 0; i < chunk.len && st == STATUS_OK; i += 1U) {
            if (chunk.ptr[i] == '\n') {
                st = writer_put(w, '\r');
            }
            if (st == STATUS_OK) {
                st = writer_put(w, chunk.ptr[i]);
            }
        }
    }
    if (st == STATUS_OK) {
        st = writer_flush(w);
    }
    *out_written = w->written;
    return st;
}

void buffer_set_crlf(Buffer* buf, bool crlf) {
    assert(buf != nullptr);
    if (buf->crlf != crlf) {
        buf->crlf = crlf;
        buf->format_dirty = true;
    }
}

void buffer_set_bom(Buffer* buf, bool bom) {
    assert(buf != nullptr);
    if (buf->bom != bom) {
        buf->bom = bom;
        buf->format_dirty = true;
    }
}

static bool has_bom(ByteSlice text) {
    return text.len >= BOM_LEN && text.ptr[0] == BOM_BYTES[0] && text.ptr[1] == BOM_BYTES[1]
           && text.ptr[2] == BOM_BYTES[2];
}

static bool prefers_crlf(ByteSlice text) {
    uint64_t crlf = 0;
    uint64_t bare = 0;
    int32_t first = -1;
    for (uint64_t i = 0; i < text.len; i += 1U) {
        if (text.ptr[i] != '\n') {
            continue;
        }
        bool is_crlf = i > 0 && text.ptr[i - 1U] == '\r';
        crlf += is_crlf ? 1U : 0U;
        bare += is_crlf ? 0U : 1U;
        first = first < 0 ? (is_crlf ? 1 : 0) : first;
    }
    return crlf > bare || (crlf == bare && first == 1);
}

static ExecStatus normalize_loaded(Buffer* buf) {
    ByteSlice raw = mapped_buffer_slice(buf->orig.backing);
    buf->bom = has_bom(raw);
    buf->crlf = prefers_crlf(raw);
    if (!buf->bom && !buf->crlf) {
        return STATUS_OK;
    }
    uint64_t skip = buf->bom ? BOM_LEN : 0U;
    HeapBuf clean;
    heap_buf_init(&clean);
    ExecStatus st = heap_buf_resize(&clean, raw.len - skip);
    uint64_t n = 0;
    for (uint64_t i = skip; st == STATUS_OK && i < raw.len; i += 1U) {
        bool fold = buf->crlf && raw.ptr[i] == '\r' && i + 1U < raw.len && raw.ptr[i + 1U] == '\n';
        if (!fold) {
            clean.data[n] = raw.ptr[i];
            n += 1U;
        }
    }
    if (st == STATUS_OK) {
        st = orig_store_from_slice(&buf->orig, slice_from_parts(clean.data, n));
    }
    heap_buf_destroy(&clean);
    return st;
}

static bool stat_matches_disk(const FileStat* a, const FileStat* b) {
    return a->dev == b->dev && a->ino == b->ino && a->size == b->size
           && a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec;
}

static ExecStatus maybe_auto_compact(Buffer* buf) {
    if (buf->undo_limit < UNDO_LIMIT_UNLIMITED && buf->pieces.last_compact_cap > 0
        && (uint64_t)slab_capacity(buf->pieces.nodes)
               >= (uint64_t)buf->pieces.last_compact_cap * 2ULL) {
        return buffer_compact_pieces(buf);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus buffer_init_empty(Buffer* buf) {
    assert(buf != nullptr);
    *buf = (Buffer){ 0 };
    orig_store_init_empty(&buf->orig);
    add_store_init(&buf->add);
    heap_buf_init(&buf->file_path);
    heap_buf_init(&buf->open_pre_sel);

    ExecStatus st = change_set_create(allocator_heap(), &buf->open_changes);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = piece_tree_init(&buf->pieces, &buf->orig, &buf->add, 16);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = undo_tree_create(allocator_heap(), NODE_NULL, &buf->undo);
    if (st != STATUS_OK) {
        goto fail;
    }
    buf->active_root = NODE_NULL;
    buf->next_gen = 1;
    buf->open_gen = 0;
    buf->undo_limit = UNDO_LIMIT_UNLIMITED;
    buf->saved_undo_id = undo_tree_current(buf->undo);
    return STATUS_OK;

fail:
    buffer_destroy(buf);
    return st;
}

[[nodiscard]] ExecStatus buffer_open_file(
    Buffer* buf,
    Arena* scratch,
    ByteSlice path,
    uint64_t mmap_threshold
) {
    assert(buf != nullptr);
    assert(scratch != nullptr);
    if (path.len == 0) {
        return STATUS_ERR_INVALID;
    }
    *buf = (Buffer){ 0 };
    orig_store_init_empty(&buf->orig);
    add_store_init(&buf->add);
    heap_buf_init(&buf->file_path);
    heap_buf_init(&buf->open_pre_sel);

    FileStat disk_st = { 0 };
    ExecStatus st = fs_stat_path(scratch, path, &disk_st);
    if (st == STATUS_ERR_NOT_FOUND) {
        st = buffer_init_empty(buf);
        if (st != STATUS_OK) {
            return st;
        }
        st = heap_buf_append(&buf->file_path, path.ptr, path.len);
        if (st != STATUS_OK) {
            buffer_destroy(buf);
            return st;
        }
        return STATUS_OK;
    }
    if (st != STATUS_OK) {
        return st;
    }
    if (!disk_st.is_reg) {
        return STATUS_ERR_INVALID;
    }

    int32_t fd = -1;
    st = fs_open_read(scratch, path, &fd);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = orig_store_load_fd(&buf->orig, fd, disk_st.size, mmap_threshold);
    fs_close(fd);
    if (st != STATUS_OK) {
        goto fail;
    }

    st = normalize_loaded(buf);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = change_set_create(allocator_heap(), &buf->open_changes);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = piece_tree_init(&buf->pieces, &buf->orig, &buf->add, 16);
    if (st != STATUS_OK) {
        goto fail;
    }
    NodeId init_root = NODE_NULL;
    st = piece_tree_build_orig(&buf->pieces, &init_root);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = undo_tree_create(allocator_heap(), init_root, &buf->undo);
    if (st != STATUS_OK) {
        goto fail;
    }
    st = heap_buf_append(&buf->file_path, path.ptr, path.len);
    if (st != STATUS_OK) {
        goto fail;
    }

    buf->active_root = init_root;
    buf->disk_stat = disk_st;
    buf->has_disk_stat = true;
    buf->next_gen = 1;
    buf->open_gen = 0;
    buf->undo_limit = UNDO_LIMIT_UNLIMITED;
    buf->saved_undo_id = undo_tree_current(buf->undo);
    return STATUS_OK;

fail:
    buffer_destroy(buf);
    return st;
}

void buffer_destroy(Buffer* buf) {
    assert(buf != nullptr);
    heap_buf_destroy(&buf->open_pre_sel);
    change_set_destroy(buf->open_changes);
    heap_buf_destroy(&buf->file_path);
    undo_tree_destroy(buf->undo);
    piece_tree_destroy(&buf->pieces);
    add_store_destroy(&buf->add);
    orig_store_destroy(&buf->orig);
    *buf = (Buffer){ 0 };
}

bool buffer_is_dirty(const Buffer* buf) {
    assert(buf != nullptr);
    return buf->open_gen != 0 || buf->format_dirty
           || !undo_id_eq(undo_tree_current(buf->undo), buf->saved_undo_id);
}

uint64_t buffer_total_bytes(const Buffer* buf) {
    assert(buf != nullptr);
    return piece_tree_total_bytes(&buf->pieces, buf->active_root);
}

uint64_t buffer_line_count(const Buffer* buf) {
    assert(buf != nullptr);
    return piece_tree_line_count(&buf->pieces, buf->active_root);
}

[[nodiscard]] ExecStatus buffer_line_start(
    const Buffer* buf,
    uint64_t line_idx,
    uint64_t* out_byte_offset
) {
    assert(buf != nullptr);
    return piece_tree_line_start(&buf->pieces, buf->active_root, line_idx, out_byte_offset);
}

[[nodiscard]] ExecStatus buffer_line_range(
    const Buffer* buf,
    uint64_t line_idx,
    uint64_t* out_start,
    uint64_t* out_end_excl_lf
) {
    assert(buf != nullptr);
    return piece_tree_line_range(
        &buf->pieces, buf->active_root, line_idx, out_start, out_end_excl_lf
    );
}

[[nodiscard]] ExecStatus buffer_byte_to_line(
    const Buffer* buf,
    uint64_t byte_offset,
    uint64_t* out_line_idx,
    uint64_t* out_line_start
) {
    assert(buf != nullptr);
    return piece_tree_byte_to_line(
        &buf->pieces, buf->active_root, byte_offset, out_line_idx, out_line_start
    );
}

[[nodiscard]] ExecStatus buffer_read(
    const Buffer* buf,
    uint64_t offset,
    uint64_t len,
    uint8_t* dst
) {
    assert(buf != nullptr);
    return piece_tree_read(&buf->pieces, buf->active_root, offset, len, dst);
}

[[nodiscard]] ExecStatus buffer_begin_edit(Buffer* buf, ByteSlice pre_sel) {
    assert(buf != nullptr);
    assert(buf->open_gen == 0);
    assert(pre_sel.ptr != nullptr || pre_sel.len == 0);
    buf->open_pre_sel.len = 0;
    ExecStatus st = heap_buf_append(&buf->open_pre_sel, pre_sel.ptr, pre_sel.len);
    if (st != STATUS_OK) {
        return st;
    }
    change_set_clear(buf->open_changes);
    buf->open_gen = buf->next_gen;
    buf->next_gen += 1U;
    return STATUS_OK;
}

[[nodiscard]] ExecStatus buffer_edit_replace(
    Buffer* buf,
    uint64_t pos,
    uint64_t del_len,
    ByteSlice ins_text,
    uint64_t* out_actual_pos,
    uint64_t* out_actual_del_len
) {
    assert(buf != nullptr);
    assert(buf->open_gen != 0);
    uint64_t actual_pos = 0;
    uint64_t actual_del = 0;
    ExecStatus st = piece_tree_replace(
        &buf->pieces, &buf->active_root, buf->open_gen, pos, del_len, ins_text, &actual_pos,
        &actual_del
    );
    if (st != STATUS_OK) {
        return st;
    }
    st = change_set_record_open(buf->open_changes, actual_pos, actual_del, ins_text.len);
    if (st != STATUS_OK) {
        return st;
    }
    if (out_actual_pos != nullptr) {
        *out_actual_pos = actual_pos;
    }
    if (out_actual_del_len != nullptr) {
        *out_actual_del_len = actual_del;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus buffer_commit_edit(Buffer* buf, ByteSlice post_sel, UndoId* out_undo_id) {
    assert(buf != nullptr);
    assert(buf->open_gen != 0);
    if (change_set_count(buf->open_changes) == 0) {
        piece_tree_release_open(&buf->pieces, buf->active_root, buf->open_gen);
        UndoId current = undo_tree_current(buf->undo);
        buf->active_root = undo_node_tree_root(undo_tree_get_const(buf->undo, current));
        buf->open_gen = 0;
        buf->open_pre_sel.len = 0;
        if (out_undo_id != nullptr) {
            *out_undo_id = current;
        }
        return STATUS_OK;
    }
    UndoId committed_id = UNDO_NULL;
    ExecStatus st = undo_tree_commit(
        buf->undo, buf->active_root, buf->open_gen, fs_monotonic_ns(), buf->open_changes,
        slice_from_parts(buf->open_pre_sel.data, buf->open_pre_sel.len), post_sel, &committed_id
    );
    if (st != STATUS_OK) {
        return st;
    }
    buf->open_gen = 0;
    change_set_clear(buf->open_changes);
    buf->open_pre_sel.len = 0;
    if (buf->undo_limit < UNDO_LIMIT_UNLIMITED) {
        undo_tree_prune(buf->undo, buf->undo_limit);
        st = maybe_auto_compact(buf);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (out_undo_id != nullptr) {
        *out_undo_id = committed_id;
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus buffer_apply_edit(
    Buffer* buf,
    uint64_t pos,
    uint64_t del_len,
    ByteSlice ins_text,
    ByteSlice pre_sel,
    ByteSlice post_sel,
    UndoId* out_undo_id
) {
    ExecStatus st = buffer_begin_edit(buf, pre_sel);
    if (st != STATUS_OK) {
        return st;
    }
    st = buffer_edit_replace(buf, pos, del_len, ins_text, nullptr, nullptr);
    if (st != STATUS_OK) {
        return st;
    }
    return buffer_commit_edit(buf, post_sel, out_undo_id);
}

[[nodiscard]] ExecStatus buffer_compact_pieces(Buffer* buf) {
    assert(buf != nullptr);
    HeapBuf roots_buf = { 0 };
    heap_buf_init(&roots_buf);
    ExecStatus st = undo_tree_collect_piece_roots(buf->undo, buf->active_root, &roots_buf);
    if (st != STATUS_OK) {
        heap_buf_destroy(&roots_buf);
        return st;
    }
    uint64_t root_count = roots_buf.len / (uint64_t)sizeof(NodeId);
    NodeId* roots = (NodeId*)roots_buf.data;
    st = piece_tree_compact(&buf->pieces, roots, root_count);
    if (st == STATUS_OK) {
        undo_tree_apply_remapped_roots(buf->undo, roots, &buf->active_root);
    }
    heap_buf_destroy(&roots_buf);
    return st;
}

[[nodiscard]] ExecStatus buffer_set_undo_limit(Buffer* buf, uint32_t limit) {
    assert(buf != nullptr);
    buf->undo_limit = limit;
    if (limit < UNDO_LIMIT_UNLIMITED) {
        undo_tree_prune(buf->undo, limit);
        return maybe_auto_compact(buf);
    }
    return STATUS_OK;
}

[[nodiscard]] ExecStatus buffer_undo(Buffer* buf, HeapBuf* out_steps) {
    assert(buf != nullptr);
    assert(out_steps != nullptr);
    if (buf->open_gen != 0) {
        ExecStatus st = buffer_commit_edit(buf, slice_empty(), nullptr);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (!undo_tree_can_undo(buf->undo)) {
        out_steps->len = 0;
        return STATUS_ERR_NOT_FOUND;
    }
    UndoId target = undo_node_parent(undo_tree_get_const(buf->undo, undo_tree_current(buf->undo)));
    return buffer_checkout_undo(buf, target, out_steps);
}

[[nodiscard]] ExecStatus buffer_redo(Buffer* buf, HeapBuf* out_steps) {
    assert(buf != nullptr);
    assert(out_steps != nullptr);
    if (buf->open_gen != 0) {
        ExecStatus st = buffer_commit_edit(buf, slice_empty(), nullptr);
        if (st != STATUS_OK) {
            return st;
        }
    }
    if (!undo_tree_can_redo(buf->undo)) {
        out_steps->len = 0;
        return STATUS_ERR_NOT_FOUND;
    }
    UndoId target =
        undo_node_active_child(undo_tree_get_const(buf->undo, undo_tree_current(buf->undo)));
    return buffer_checkout_undo(buf, target, out_steps);
}

[[nodiscard]] ExecStatus buffer_checkout_undo(Buffer* buf, UndoId target, HeapBuf* out_steps) {
    assert(buf != nullptr);
    assert(out_steps != nullptr);
    if (buf->open_gen != 0) {
        ExecStatus st = buffer_commit_edit(buf, slice_empty(), nullptr);
        if (st != STATUS_OK) {
            return st;
        }
    }
    ExecStatus st = undo_tree_navigate(buf->undo, target, out_steps);
    if (st != STATUS_OK) {
        return st;
    }
    buf->active_root =
        undo_node_tree_root(undo_tree_get_const(buf->undo, undo_tree_current(buf->undo)));
    return STATUS_OK;
}

[[nodiscard]] ExecStatus buffer_save(
    Buffer* buf,
    Arena* scratch,
    ByteSlice override_path,
    bool force
) {
    assert(buf != nullptr);
    assert(scratch != nullptr);
    if (buf->open_gen != 0) {
        ExecStatus st = buffer_commit_edit(buf, slice_empty(), nullptr);
        if (st != STATUS_OK) {
            return st;
        }
    }
    ByteSlice cur_path = slice_from_parts(buf->file_path.data, buf->file_path.len);
    ByteSlice raw_path = override_path.len > 0 ? override_path : cur_path;
    if (raw_path.len == 0) {
        return STATUS_ERR_INVALID;
    }

    HeapBuf resolved_path = { 0 };
    HeapBuf tmp_path = { 0 };
    heap_buf_init(&resolved_path);
    heap_buf_init(&tmp_path);

    ExecStatus st = fs_resolve_target_path(scratch, raw_path, &resolved_path);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    ByteSlice resolved_s = slice_from_parts(resolved_path.data, resolved_path.len);

    FileStat target_stat = { 0 };
    bool target_exists = false;
    st = fs_stat_path(scratch, resolved_s, &target_stat);
    if (st == STATUS_OK) {
        target_exists = true;
    } else if (st != STATUS_ERR_NOT_FOUND) {
        goto cleanup;
    }

    if (!force) {
        bool saving_own_path = override_path.len == 0 || slice_eq(override_path, cur_path);
        if (saving_own_path) {
            if (buf->has_disk_stat) {
                if (!target_exists || !stat_matches_disk(&target_stat, &buf->disk_stat)) {
                    st = STATUS_ERR_CONFLICT;
                    goto cleanup;
                }
            } else if (target_exists) {
                st = STATUS_ERR_CONFLICT;
                goto cleanup;
            }
        } else if (target_exists) {
            st = STATUS_ERR_CONFLICT;
            goto cleanup;
        }
    }

    bool use_atomic =
        !target_exists || (target_stat.is_reg && target_stat.nlink == 1 && !target_stat.has_xattr);
    bool did_atomic = false;
    if (use_atomic) {
        int32_t tmp_fd = -1;
        bool perm_denied = false;
        st = fs_create_temp_sibling(scratch, resolved_s, &tmp_path, &tmp_fd, &perm_denied);
        if (st == STATUS_OK) {
            ByteSlice tmp_s = slice_from_parts(tmp_path.data, tmp_path.len);
            uint64_t written = 0;
            st = write_tree_to_fd(buf, tmp_fd, &written);
            if (st == STATUS_OK) {
                st = fs_sync_fd(tmp_fd);
            }
            bool owner_ok = true;
            if (st == STATUS_OK && target_exists) {
                st = fs_copy_metadata(tmp_fd, &target_stat, &owner_ok);
            }
            fs_close(tmp_fd);
            if (st != STATUS_OK) {
                (void)fs_unlink(scratch, tmp_s);
                goto cleanup;
            }
            if (!owner_ok) {
                (void)fs_unlink(scratch, tmp_s);
            } else {
                st = fs_rename_replace(scratch, tmp_s, resolved_s);
                if (st != STATUS_OK) {
                    (void)fs_unlink(scratch, tmp_s);
                    goto cleanup;
                }
                (void)fs_sync_parent_dir(scratch, resolved_s);
                did_atomic = true;
            }
        } else if (!(perm_denied && target_exists)) {
            goto cleanup;
        }
    }

    if (!did_atomic) {
        st = orig_store_promote_to_heap(&buf->orig);
        if (st != STATUS_OK) {
            goto cleanup;
        }
        uint32_t create_mode = target_exists ? target_stat.mode : 0644U;
        int32_t out_fd = -1;
        st = fs_open_write_inplace(scratch, resolved_s, create_mode, &out_fd);
        if (st != STATUS_OK) {
            goto cleanup;
        }
        uint64_t written = 0;
        st = write_tree_to_fd(buf, out_fd, &written);
        if (st == STATUS_OK && (!target_exists || target_stat.is_reg)) {
            st = fs_truncate(out_fd, written);
        }
        if (st == STATUS_OK) {
            st = fs_sync_fd(out_fd);
        }
        fs_close(out_fd);
        if (st != STATUS_OK) {
            goto cleanup;
        }
    }

    if (override_path.len > 0) {
        buf->file_path.len = 0;
        st = heap_buf_append(&buf->file_path, override_path.ptr, override_path.len);
        if (st != STATUS_OK) {
            goto cleanup;
        }
    }
    st = fs_stat_path(scratch, resolved_s, &buf->disk_stat);
    if (st != STATUS_OK) {
        goto cleanup;
    }
    buf->has_disk_stat = true;
    buf->saved_undo_id = undo_tree_current(buf->undo);
    buf->format_dirty = false;

cleanup:
    heap_buf_destroy(&tmp_path);
    heap_buf_destroy(&resolved_path);
    return st;
}
