/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "picker_internal.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"
#include "lsp/diag.h"
#include "ui/gitignore.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 PICKER_MAX_DEPTH = 32;
static constexpr u32 PICKER_MAX_FILES = 65536;
static constexpr u64 PICKER_GITIGNORE_MAX = 1ULL << 20;

typedef struct {
    u32 rel_off;
    u32 rel_len;
    u32 depth;
} DirWorkItem;

struct PickerWalk {
    ByteBuffer* root_buf;
    ByteBuffer* work_str;
    ByteBuffer* work_stack;
    ByteBuffer* pending_dirs;
    ByteBuffer* names;
    ByteBuffer* entries;
    ByteBuffer* dir_buf;
    ByteBuffer* cur_rel_buf;
    ByteBuffer* rel_buf;
    ByteBuffer* open_buf;
    ByteBuffer* gi_path;
    ByteBuffer* gi_data;
    IgnoreSet* level_sets[PICKER_MAX_DEPTH + 1U];
    u32 level_prefix_len[PICKER_MAX_DEPTH + 1U];
    u32 active_levels;
    u32 cur_depth;
    u64 entry_idx;
    u64 entry_count;
    bool in_dir;
    bool custom_root;
    Allocator allocator;
};

typedef struct {
    ByteBuffer* cfg_dir;
    ByteBuffer* so_path;
    ByteBuffer* label_buf;
    bool have_cfg;
} GrammarScanCtx;

/**
 * join base and relative path segments into out, inserting a slash when needed.
 *
 * @param out destination byte buffer overwritten with the joined path, must not be null.
 * @param base leading path segment.
 * @param rel trailing relative path segment.
 * @return success on completion, or an allocation error.
 */
static ExecStatus join_path_parts(ByteBuffer* out, ByteSlice base, ByteSlice rel) {
    byte_buffer_clear(out);
    if (base.len > 0) {
        TRY(byte_buffer_append(out, base));
        if (rel.len > 0 && base.ptr[base.len - 1U] != '/') {
            TRY(byte_buffer_append(out, SLICE_LIT("/")));
        }
    }
    if (rel.len > 0) {
        return byte_buffer_append(out, rel);
    }
    return STATUS_OK;
}

/**
 * append a file picker item, reusing label storage when open_path matches label.
 *
 * @param strings destination string buffer, must not be null.
 * @param items destination PickerItem array buffer, must not be null.
 * @param label relative display label bytes.
 * @param open_path filesystem path used when opening the file.
 * @param same_str true when open_path shares the exact bytes of label.
 * @return success on completion, overflow if offsets exceed u32, or an allocation error.
 */
static ExecStatus push_file_item(
    ByteBuffer* strings,
    ByteBuffer* items,
    ByteSlice label,
    ByteSlice open_path,
    bool same_str
) {
    if (label.len > UINT32_MAX || open_path.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 strings_len = byte_buffer_length(strings);
    if (strings_len > static_cast(u64, UINT32_MAX) - label.len) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 label_off = narrow_u32(strings_len);
    u32 label_len = narrow_u32(label.len);
    TRY(byte_buffer_append(strings, label));
    u32 path_off = label_off;
    u32 path_len = label_len;
    if (!same_str) {
        strings_len = byte_buffer_length(strings);
        if (strings_len > static_cast(u64, UINT32_MAX) - open_path.len) {
            return STATUS_ERR_OVERFLOW;
        }
        path_off = narrow_u32(strings_len);
        path_len = narrow_u32(open_path.len);
        TRY(byte_buffer_append(strings, open_path));
    }
    PickerItem item = {
        .label_off = label_off,
        .label_len = label_len,
        .path_off = path_off,
        .path_len = path_len,
        .buffer_id = 0,
    };
    return picker_append_raw(items, &item, static_cast(u64, sizeof(item)));
}

/**
 * record a relative directory path and traversal depth onto a directory work stack.
 *
 * @param work_str backing string buffer storing directory paths, must not be null.
 * @param work_stack destination array of DirWorkItem records, must not be null.
 * @param rel relative path bytes of the directory.
 * @param depth recursion depth of the directory relative to the walk root.
 * @return success on completion, overflow if offsets exceed u32, or an allocation error.
 */
static ExecStatus push_work_dir(
    ByteBuffer* work_str,
    ByteBuffer* work_stack,
    ByteSlice rel,
    u32 depth
) {
    if (rel.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 work_len = byte_buffer_length(work_str);
    if (work_len > static_cast(u64, UINT32_MAX) - rel.len) {
        return STATUS_ERR_OVERFLOW;
    }
    u32 off = narrow_u32(work_len);
    if (rel.len > 0) {
        TRY(byte_buffer_append(work_str, rel));
    }
    DirWorkItem work_item = { .rel_off = off, .rel_len = narrow_u32(rel.len), .depth = depth };
    return picker_append_raw(work_stack, &work_item, static_cast(u64, sizeof(work_item)));
}

/**
 * read and parse a directory's .gitignore file into set when present and within size cap.
 *
 * @param set ignore rule set populated for the directory level, must not be null.
 * @param scratch temporary arena used during stat and read, must not be null.
 * @param dir_path directory containing the optional .gitignore file.
 * @param gi_path reusable path buffer, must not be null.
 * @param gi_data reusable file data buffer, must not be null.
 * @return success on completion or non-fatal read miss, or an OOM or parse error.
 */
static ExecStatus load_level_gitignore(
    IgnoreSet* set,
    Arena* scratch,
    ByteSlice dir_path,
    ByteBuffer* gi_path,
    ByteBuffer* gi_data
) {
    TRY(join_path_parts(gi_path, dir_path, SLICE_LIT(".gitignore")));
    ByteSlice path_slice = byte_buffer_slice(gi_path);
    ArenaMark mark = arena_mark(scratch);
    FileStat file_stat = { 0 };
    ExecStatus stat_status = fs_stat_path(scratch, path_slice, &file_stat);
    arena_rewind(scratch, mark);
    if (stat_status == STATUS_ERR_OOM) {
        return stat_status;
    }
    if (stat_status != STATUS_OK || !file_stat.is_reg) {
        return STATUS_OK;
    }
    if (file_stat.size > PICKER_GITIGNORE_MAX) {
        return STATUS_OK;
    }
    byte_buffer_clear(gi_data);
    ArenaMark read_mark = arena_mark(scratch);
    ExecStatus read_status = fs_read_file(scratch, path_slice, gi_data);
    arena_rewind(scratch, read_mark);
    if (read_status == STATUS_ERR_OOM) {
        return read_status;
    }
    if (read_status != STATUS_OK) {
        return STATUS_OK;
    }
    return ignore_set_parse(set, byte_buffer_slice(gi_data));
}

/**
 * evaluate stacked gitignore rule sets from root through max_level against rel_path.
 *
 * @param level_sets active ignore sets indexed by depth, must not be null.
 * @param prefix_lens byte lengths of directory prefixes per depth, must not be null.
 * @param max_level deepest active directory level to consult.
 * @param rel_path path relative to the walk root.
 * @param is_dir true when testing a directory entry.
 * @return true when the final matching rule excludes rel_path.
 */
static bool is_gitignored(
    IgnoreSet* const* level_sets,
    const u32* prefix_lens,
    u32 max_level,
    ByteSlice rel_path,
    bool is_dir
) {
    IgnoreVerdict verdict = IGNORE_UNSET;
    for (u32 level = 0; level <= max_level; level += 1U) {
        const IgnoreSet* set = level_sets[level];
        if (ignore_set_count(set) == 0U) {
            continue;
        }
        ByteSlice sub = slice_drop(rel_path, prefix_lens[level]);
        IgnoreVerdict got = ignore_set_match(set, sub, is_dir);
        if (got != IGNORE_UNSET) {
            verdict = got;
        }
    }
    return verdict == IGNORE_EXCLUDED;
}

/**
 * destroy stacked gitignore sets down to target_depth.
 *
 * @param walk walker owning the ignore set stack, must not be null.
 * @param target_depth number of active directory levels to retain.
 */
static void walk_pop_levels(PickerWalk* walk, u32 target_depth) {
    while (walk->active_levels > target_depth) {
        walk->active_levels -= 1U;
        ignore_set_destroy(walk->level_sets[walk->active_levels]);
        walk->level_sets[walk->active_levels] = nullptr;
    }
}

/**
 * release all buffers and ignore rule sets owned by walk.
 *
 * safely ignores a null pointer.
 *
 * @param walk walker handle to destroy, or null for a no-op.
 */
void picker_walk_destroy(PickerWalk* walk) {
    if (walk == nullptr) {
        return;
    }
    Allocator allocator = walk->allocator;
    walk_pop_levels(walk, 0U);
    byte_buffer_destroy(walk->gi_data);
    byte_buffer_destroy(walk->gi_path);
    byte_buffer_destroy(walk->open_buf);
    byte_buffer_destroy(walk->rel_buf);
    byte_buffer_destroy(walk->cur_rel_buf);
    byte_buffer_destroy(walk->dir_buf);
    byte_buffer_destroy(walk->entries);
    byte_buffer_destroy(walk->names);
    byte_buffer_destroy(walk->pending_dirs);
    byte_buffer_destroy(walk->work_stack);
    byte_buffer_destroy(walk->work_str);
    byte_buffer_destroy(walk->root_buf);
    allocator_delete(allocator, PickerWalk, walk);
}

/**
 * allocate buffers backing a recursive directory walker.
 *
 * @param walk newly allocated walker handle, must not be null.
 * @param allocator allocator backing all owned buffers.
 * @return success on completion, or an allocation error.
 */
static ExecStatus walk_alloc_bufs(PickerWalk* walk, Allocator allocator) {
    TRY(byte_buffer_create(allocator, 0, &walk->root_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->work_str));
    TRY(byte_buffer_create(allocator, 0, &walk->work_stack));
    TRY(byte_buffer_create(allocator, 0, &walk->pending_dirs));
    TRY(byte_buffer_create(allocator, 0, &walk->names));
    TRY(byte_buffer_create(allocator, 0, &walk->entries));
    TRY(byte_buffer_create(allocator, 0, &walk->dir_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->cur_rel_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->rel_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->open_buf));
    TRY(byte_buffer_create(allocator, 0, &walk->gi_path));
    return byte_buffer_create(allocator, 0, &walk->gi_data);
}

/**
 * allocate an incremental .gitignore-aware recursive directory walker rooted at root_dir.
 *
 * leaves out_walk set to null on error.
 *
 * @param allocator allocator owning walker buffers and ignore rule sets.
 * @param root_dir directory root to traverse; empty or "." walks the current directory.
 * @param out_walk non-null output receiving the created walker handle.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_walk_create(
    Allocator allocator,
    ByteSlice root_dir,
    PickerWalk** out_walk
) {
    assert(out_walk != nullptr);
    *out_walk = nullptr;
    while (root_dir.len > 1U && root_dir.ptr[root_dir.len - 1U] == '/') {
        root_dir = slice_take(root_dir, root_dir.len - 1U);
    }
    bool is_default_root = root_dir.len == 0;
    if (!is_default_root && root_dir.len == 1U) {
        is_default_root = root_dir.ptr[0] == '.';
    }
    PickerWalk* walk = nullptr;
    TRY(allocator_new(allocator, PickerWalk, &walk));
    walk->allocator = allocator;
    walk->custom_root = !is_default_root;
    ExecStatus status = walk_alloc_bufs(walk, allocator);
    ByteSlice chosen = SLICE_LIT(".");
    if (walk->custom_root) {
        chosen = root_dir;
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(walk->root_buf, chosen);
    }
    if (status == STATUS_OK) {
        status = push_work_dir(walk->work_str, walk->work_stack, slice_empty(), 0);
    }
    if (status != STATUS_OK) {
        picker_walk_destroy(walk);
        return status;
    }
    *out_walk = walk;
    return STATUS_OK;
}

/**
 * push queued subdirectories onto work_stack in reverse lexicographic order.
 *
 * @param walk active walker handle, must not be null.
 * @return success on completion, or an allocation error.
 */
static ExecStatus walk_flush_pending_dirs(PickerWalk* walk) {
    u64 dir_count = byte_buffer_length(walk->pending_dirs) / static_cast(u64, sizeof(DirWorkItem));
    const DirWorkItem* pending =
        reinterpret_cast(const DirWorkItem*, byte_buffer_data(walk->pending_dirs));
    for (u64 index = dir_count; index > 0; index -= 1U) {
        TRY(picker_append_raw(
            walk->work_stack, &pending[index - 1U], static_cast(u64, sizeof(DirWorkItem))
        ));
    }
    byte_buffer_clear(walk->pending_dirs);
    walk->in_dir = false;
    return STATUS_OK;
}

/**
 * filter one directory entry, queueing non-ignored subdirectories and yielding regular files.
 *
 * @param walk active walker handle, must not be null.
 * @param scratch temporary arena used for symlink and stat checks, must not be null.
 * @param entry directory entry metadata to process, must not be null.
 * @param out_yielded non-null flag set true when rel_buf/open_buf hold a regular file.
 * @return success on completion, or an OOM or buffer overflow error.
 */
static ExecStatus walk_handle_entry(
    PickerWalk* walk,
    Arena* scratch,
    const FsDirEntry* entry,
    bool* out_yielded
) {
    *out_yielded = false;
    ByteSlice name = slice_empty();
    if (entry->name_len > 0U) {
        name = slice_from_parts(byte_buffer_data(walk->names) + entry->name_off, entry->name_len);
    }
    TRY(join_path_parts(walk->rel_buf, byte_buffer_slice(walk->cur_rel_buf), name));
    ByteSlice rel_slice = byte_buffer_slice(walk->rel_buf);
    ByteSlice open_slice = rel_slice;
    if (walk->custom_root) {
        TRY(join_path_parts(walk->open_buf, byte_buffer_slice(walk->root_buf), rel_slice));
        open_slice = byte_buffer_slice(walk->open_buf);
    }
    if (entry->is_dir) {
        if (slice_eq(name, SLICE_LIT(".git")) || slice_eq(name, SLICE_LIT(".cache"))) {
            return STATUS_OK;
        }
        if (is_gitignored(
                walk->level_sets, walk->level_prefix_len, walk->cur_depth, rel_slice, true
            )) {
            return STATUS_OK;
        }
        if (walk->cur_depth >= PICKER_MAX_DEPTH) {
            return STATUS_OK;
        }
        ArenaMark sym_mark = arena_mark(scratch);
        bool is_link = false;
        ExecStatus sym_status = fs_is_symlink(scratch, open_slice, &is_link);
        arena_rewind(scratch, sym_mark);
        if (sym_status == STATUS_ERR_OOM) {
            return sym_status;
        }
        if (sym_status != STATUS_OK || is_link) {
            return STATUS_OK;
        }
        return push_work_dir(walk->work_str, walk->pending_dirs, rel_slice, walk->cur_depth + 1U);
    }
    if (is_gitignored(
            walk->level_sets, walk->level_prefix_len, walk->cur_depth, rel_slice, false
        )) {
        return STATUS_OK;
    }
    ArenaMark stat_mark = arena_mark(scratch);
    FileStat file_stat = { 0 };
    ExecStatus stat_status = fs_stat_path(scratch, open_slice, &file_stat);
    arena_rewind(scratch, stat_mark);
    if (stat_status == STATUS_ERR_OOM) {
        return stat_status;
    }
    if (stat_status != STATUS_OK || !file_stat.is_reg) {
        return STATUS_OK;
    }
    *out_yielded = true;
    return STATUS_OK;
}

/**
 * pop the next directory from work_stack, list its entries, and load its .gitignore rules.
 *
 * @param walk active walker handle, must not be null.
 * @param scratch temporary arena used for directory listing and gitignore reads, must not be null.
 * @return success on completion or non-fatal child directory error, or a fatal walk error.
 */
static ExecStatus walk_enter_next_dir(PickerWalk* walk, Arena* scratch) {
    u64 new_len = byte_buffer_length(walk->work_stack) - static_cast(u64, sizeof(DirWorkItem));
    u64 item_idx = new_len / static_cast(u64, sizeof(DirWorkItem));
    DirWorkItem current =
        reinterpret_cast(const DirWorkItem*, byte_buffer_data(walk->work_stack))[item_idx];
    TRY(byte_buffer_resize(walk->work_stack, new_len));

    walk_pop_levels(walk, current.depth);
    byte_buffer_clear(walk->cur_rel_buf);
    if (current.rel_len > 0) {
        ByteSlice rel_part =
            slice_from_parts(byte_buffer_data(walk->work_str) + current.rel_off, current.rel_len);
        TRY(byte_buffer_append(walk->cur_rel_buf, rel_part));
    }
    ByteSlice cur_rel = byte_buffer_slice(walk->cur_rel_buf);
    ByteSlice dir_path = byte_buffer_slice(walk->root_buf);
    if (current.rel_len > 0) {
        if (!walk->custom_root) {
            dir_path = cur_rel;
        } else {
            TRY(join_path_parts(walk->dir_buf, byte_buffer_slice(walk->root_buf), cur_rel));
            dir_path = byte_buffer_slice(walk->dir_buf);
        }
    }
    ArenaMark list_mark = arena_mark(scratch);
    ExecStatus list_status = fs_list_dir(scratch, dir_path, walk->names, walk->entries);
    arena_rewind(scratch, list_mark);
    if (list_status != STATUS_OK) {
        if (current.depth == 0U || list_status == STATUS_ERR_OOM) {
            return list_status;
        }
        return STATUS_OK;
    }
    assert(current.depth == walk->active_levels);
    assert(current.depth <= PICKER_MAX_DEPTH);
    TRY(ignore_set_create(walk->allocator, &walk->level_sets[current.depth]));
    if (cur_rel.len == 0) {
        walk->level_prefix_len[current.depth] = 0U;
    } else {
        walk->level_prefix_len[current.depth] = narrow_u32(cur_rel.len + 1U);
    }
    walk->active_levels += 1U;
    TRY(load_level_gitignore(
        walk->level_sets[current.depth], scratch, dir_path, walk->gi_path, walk->gi_data
    ));
    byte_buffer_clear(walk->pending_dirs);
    walk->cur_depth = current.depth;
    walk->entry_idx = 0U;
    walk->entry_count = byte_buffer_length(walk->entries) / static_cast(u64, sizeof(FsDirEntry));
    walk->in_dir = true;
    return STATUS_OK;
}

/**
 * advance walk until the next non-ignored regular file is found or traversal finishes.
 *
 * @param walk non-null walker handle.
 * @param scratch non-null temporary arena for filesystem probes.
 * @param out_rel non-null output receiving the relative path slice.
 * @param out_path non-null output receiving the openable filesystem path slice.
 * @param out_done non-null output set true when no more files remain.
 * @return success on completion, or a fatal root listing, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus picker_walk_next_file(
    PickerWalk* walk,
    Arena* scratch,
    ByteSlice* out_rel,
    ByteSlice* out_path,
    bool* out_done
) {
    assert(walk != nullptr);
    assert(scratch != nullptr);
    assert(out_rel != nullptr);
    assert(out_path != nullptr);
    assert(out_done != nullptr);
    *out_rel = slice_empty();
    *out_path = slice_empty();
    *out_done = false;
    while (true) {
        if (!walk->in_dir) {
            if (byte_buffer_length(walk->work_stack) == 0) {
                *out_done = true;
                return STATUS_OK;
            }
            TRY(walk_enter_next_dir(walk, scratch));
            continue;
        }
        if (walk->entry_idx >= walk->entry_count) {
            TRY(walk_flush_pending_dirs(walk));
            continue;
        }
        const FsDirEntry* recs =
            reinterpret_cast(const FsDirEntry*, byte_buffer_data(walk->entries));
        const FsDirEntry* entry = &recs[walk->entry_idx];
        walk->entry_idx += 1U;
        bool yielded = false;
        TRY(walk_handle_entry(walk, scratch, entry, &yielded));
        if (yielded) {
            *out_rel = byte_buffer_slice(walk->rel_buf);
            if (walk->custom_root) {
                *out_path = byte_buffer_slice(walk->open_buf);
            } else {
                *out_path = *out_rel;
            }
            return STATUS_OK;
        }
    }
}

/**
 * walk root_dir recursively, respecting gitignore rules, and open a file picker.
 *
 * @param workspace active workspace to switch into picker mode, must not be null.
 * @param scratch temporary arena used for filesystem probes, must not be null.
 * @param root_dir directory root to traverse; empty or "." walks the current directory.
 * @return success on completion, or a filesystem or allocation error.
 */
[[nodiscard]] ExecStatus picker_open_files(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice root_dir
) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    PickerWalk* walk = nullptr;
    TRY(picker_walk_create(workspace->allocator, root_dir, &walk));
    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &items);
    }
    u32 file_count = 0U;
    while (status == STATUS_OK && file_count < PICKER_MAX_FILES) {
        ByteSlice rel = slice_empty();
        ByteSlice open_path = slice_empty();
        bool done = false;
        status = picker_walk_next_file(walk, scratch, &rel, &open_path, &done);
        if (status != STATUS_OK || done) {
            break;
        }
        status = push_file_item(strings, items, rel, open_path, !walk->custom_root);
        file_count += 1U;
    }
    picker_walk_destroy(walk);
    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_FILES, &strings, &items);
    }
    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * populate and open the picker with all buffers currently registered in workspace.
 *
 * @param workspace active workspace to inspect and switch into picker mode, must not be null.
 * @return success on completion, overflow on string limits, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_open_buffers(Workspace* workspace) {
    assert(workspace != nullptr);

    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ByteBuffer* label_buf = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &items);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &label_buf);
    }

    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL);
         status == STATUS_OK && !buffer_id_is_null(id); id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice file_path = buffer_file_path(slot->buf);
        ByteSlice base = SLICE_LIT("[No Name]");
        if (file_path.len > 0) {
            base = file_path;
        }
        byte_buffer_clear(label_buf);
        status = byte_buffer_append(label_buf, base);
        if (status == STATUS_OK && ws_buffer_dirty(workspace, id)) {
            status = byte_buffer_append(label_buf, SLICE_LIT(" [+]"));
        }
        if (status != STATUS_OK) {
            break;
        }
        u64 label_len = byte_buffer_length(label_buf);
        u64 strings_len = byte_buffer_length(strings);
        if (label_len > UINT32_MAX || strings_len > static_cast(u64, UINT32_MAX) - label_len) {
            status = STATUS_ERR_OVERFLOW;
            break;
        }
        u32 off = narrow_u32(strings_len);
        status = byte_buffer_append(strings, byte_buffer_slice(label_buf));
        if (status != STATUS_OK) {
            break;
        }
        PickerItem item = {
            .label_off = off,
            .label_len = narrow_u32(label_len),
            .path_off = 0,
            .path_len = 0,
            .buffer_id = id.raw,
        };
        status = picker_append_raw(items, &item, static_cast(u64, sizeof(item)));
    }
    byte_buffer_destroy(label_buf);

    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_BUFFERS, &strings, &items);
    }
    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * format one LSP diagnostic into a single-line picker label with line number and severity.
 *
 * @param buffer source text buffer owning the diagnostic offset, must not be null.
 * @param set diagnostic collection owning message strings, must not be null.
 * @param diag diagnostic record to format, must not be null.
 * @param out destination byte buffer overwritten with the formatted label, must not be null.
 * @return success on completion, or a buffer lookup or allocation error.
 */
static ExecStatus diag_label(
    const Buffer* buffer,
    const LspDiagSet* set,
    const LspDiag* diag,
    ByteBuffer* out
) {
    u64 line = 0;
    u64 line_start = 0;
    TRY(
        buffer_line_at(buffer, min_u64(diag->start, buffer_total_bytes(buffer)), &line, &line_start)
    );
    u8 digits[20];
    u32 count = 0;
    u64 value = line + 1U;
    do {
        digits[count] = narrow_u8('0' + value % 10U);
        count += 1U;
        value /= 10U;
    } while (value > 0);
    byte_buffer_clear(out);
    while (count > 0) {
        count -= 1U;
        TRY(byte_buffer_append(out, slice_from_parts(&digits[count], 1U)));
    }
    ByteSlice name = lsp_severity_name(diag->severity);
    ByteSlice text = lsp_diag_message(set, diag);
    u64 eol = text.len;
    static_cast(void, slice_find_byte(text, '\n', &eol));
    TRY(byte_buffer_append(out, SLICE_LIT(" ")));
    TRY(byte_buffer_append(out, name));
    TRY(byte_buffer_append(out, SLICE_LIT(": ")));
    return byte_buffer_append(out, slice_take(text, eol));
}

/**
 * open a picker listing the focused buffer's diagnostics; accepting moves the cursor there.
 *
 * @param workspace active workspace owning the focused view and diagnostics, must not be null.
 * @return success on completion, overflow on string limits, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_open_diagnostics(Workspace* workspace) {
    assert(workspace != nullptr);
    BufferId id = ws_focused_view_const(workspace)->buffer;
    const BufferSlot* slot = ws_buffer_const(workspace, id);
    const LspDiagSet* set = lsp_doc_diags(slot->lsp);
    if (lsp_diags_count(set) == 0) {
        ws_set_message(workspace, "no diagnostics");
        return STATUS_OK;
    }
    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ByteBuffer* label_buf = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &strings);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &items);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &label_buf);
    }
    const LspDiag* all = lsp_diags_items(set);
    for (u64 index = 0; status == STATUS_OK && index < lsp_diags_count(set); index += 1U) {
        status = diag_label(slot->buf, set, &all[index], label_buf);
        if (status != STATUS_OK) {
            break;
        }
        u64 label_len = byte_buffer_length(label_buf);
        u64 strings_len = byte_buffer_length(strings);
        if (label_len > UINT32_MAX || strings_len > static_cast(u64, UINT32_MAX) - label_len) {
            status = STATUS_ERR_OVERFLOW;
            break;
        }
        PickerItem item = {
            .label_off = narrow_u32(strings_len),
            .label_len = narrow_u32(label_len),
            .path_off = 0,
            .path_len = 0,
            .buffer_id = id.raw,
            .pos = all[index].start,
        };
        status = byte_buffer_append(strings, byte_buffer_slice(label_buf));
        if (status == STATUS_OK) {
            status = picker_append_raw(items, &item, static_cast(u64, sizeof(item)));
        }
    }
    byte_buffer_destroy(label_buf);
    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_DIAGNOSTICS, &strings, &items);
    }
    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    return status;
}

/**
 * format a grammar catalog entry into padded name, status, and extension columns.
 *
 * @param out destination byte buffer overwritten with the formatted label, must not be null.
 * @param spec grammar catalog specification, must not be null.
 * @param status_text nul-terminated status word ("loaded", "installed", or "available").
 * @return success on completion, or an allocation error.
 */
static ExecStatus format_grammar_label(
    ByteBuffer* out,
    const GrammarSpec* spec,
    const char* status_text
) {
    byte_buffer_clear(out);
    ByteSlice name = slice_from_cstr(spec->name);
    TRY(byte_buffer_append(out, name));
    for (u64 col = name.len; col < 12U; col += 1U) {
        TRY(byte_buffer_append(out, SLICE_LIT(" ")));
    }
    ByteSlice st_slice = slice_from_cstr(status_text);
    TRY(byte_buffer_append(out, st_slice));
    for (u64 col = st_slice.len; col < 11U; col += 1U) {
        TRY(byte_buffer_append(out, SLICE_LIT(" ")));
    }
    for (u32 index = 0; index < spec->ext_count; index += 1U) {
        if (index > 0) {
            TRY(byte_buffer_append(out, SLICE_LIT(", ")));
        }
        TRY(byte_buffer_append(out, SLICE_LIT(".")));
        TRY(byte_buffer_append(out, slice_from_cstr(spec->exts[index])));
    }
    return STATUS_OK;
}

/**
 * determine whether a catalogued grammar is loaded, installed on disk, or available.
 *
 * @param workspace active workspace owning the grammar registry, must not be null.
 * @param scratch temporary arena used when probing the library path, must not be null.
 * @param scan grammar scan context holding config dir and path buffer, must not be null.
 * @param name grammar name slice from the catalog.
 * @param out_status output receiving the static status string, must not be null.
 * @return success on completion, or an OOM or allocation error.
 */
static ExecStatus grammar_status_label(
    Workspace* workspace,
    Arena* scratch,
    GrammarScanCtx* scan,
    ByteSlice name,
    const char** out_status
) {
    *out_status = "available";
    GrammarId grammar_id = grammar_find(workspace->grammars, name);
    bool have_grammar = !grammar_id_is_null(grammar_id);
    if (have_grammar && grammar_lang_is_loaded(workspace->grammars, grammar_id)) {
        *out_status = "loaded";
        return STATUS_OK;
    }
    if (!scan->have_cfg) {
        return STATUS_OK;
    }
    byte_buffer_clear(scan->so_path);
    ByteSlice cfg_dir = byte_buffer_slice(scan->cfg_dir);
    TRY(byte_buffer_append(scan->so_path, cfg_dir));
    if (cfg_dir.len > 0 && cfg_dir.ptr[cfg_dir.len - 1U] != '/') {
        TRY(byte_buffer_append(scan->so_path, SLICE_LIT("/")));
    }
    TRY(byte_buffer_append(scan->so_path, SLICE_LIT("grammars/")));
    TRY(byte_buffer_append(scan->so_path, name));
    TRY(byte_buffer_append(scan->so_path, SLICE_LIT(".so")));
    ArenaMark mark = arena_mark(scratch);
    FileStat file_stat = { 0 };
    ExecStatus stat_status = fs_stat_path(scratch, byte_buffer_slice(scan->so_path), &file_stat);
    arena_rewind(scratch, mark);
    if (stat_status == STATUS_ERR_OOM) {
        return STATUS_ERR_OOM;
    }
    if (stat_status == STATUS_OK && file_stat.is_reg) {
        *out_status = "installed";
    }
    return STATUS_OK;
}

/**
 * open a picker listing all catalogued tree-sitter grammars and their load status.
 *
 * @param workspace active workspace owning the grammar registry, must not be null.
 * @param scratch temporary arena used when checking installed libraries, must not be null.
 * @return success on completion, or a filesystem, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus picker_open_grammars(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    assert(scratch != nullptr);
    GrammarScanCtx ctx = { 0 };
    ByteBuffer* strings = nullptr;
    ByteBuffer* items = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &ctx.cfg_dir);
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &ctx.so_path);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &ctx.label_buf);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &strings);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(workspace->allocator, 0, &items);
    }

    if (status == STATUS_OK) {
        ExecStatus cfg_status = fs_config_dir(ctx.cfg_dir);
        ctx.have_cfg = cfg_status == STATUS_OK;
        if (cfg_status != STATUS_ERR_NOT_FOUND) {
            status = cfg_status;
        }
    }

    u32 count = grammar_catalog_count();
    for (u32 index = 0; status == STATUS_OK && index < count; index += 1U) {
        const GrammarSpec* spec = grammar_catalog_at(index);
        ByteSlice name = slice_from_cstr(spec->name);
        const char* status_text = "available";
        status = grammar_status_label(workspace, scratch, &ctx, name, &status_text);
        if (status == STATUS_OK) {
            status = format_grammar_label(ctx.label_buf, spec, status_text);
        }
        if (status == STATUS_OK) {
            status = picker_list_push(
                strings, items, byte_buffer_slice(ctx.label_buf), name, 0U, static_cast(u64, index)
            );
        }
    }

    byte_buffer_destroy(ctx.label_buf);
    byte_buffer_destroy(ctx.so_path);
    byte_buffer_destroy(ctx.cfg_dir);

    if (status == STATUS_OK) {
        status = picker_open_list(workspace, PICKER_GRAMMARS, &strings, &items);
    }
    byte_buffer_destroy(items);
    byte_buffer_destroy(strings);
    return status;
}
