/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2027-01-01
 */
#include "tree_internal.h"

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "ex.h"
#include "keymap.h"
#include "msgbuf.h"
#include "term/input.h"
#include "ui/file_tree.h"

#include <assert.h>

static constexpr u32 TREE_DIR_MODE = 0755;
static constexpr u32 TREE_FILE_MODE = 0644;
static constexpr u32 TREE_DELETE_MAX_DIRS = 1U << 20;
static constexpr u32 TREE_LABEL_NAME_COLS = 28;

typedef struct {
    ByteSlice comps[FTREE_MAX_DEPTH];
    u32 count;
    bool trailing_slash;
} TypedPath;

typedef struct {
    u32* ids;
    u32 count;
    BufferId dirty;
    BufferId alias;
} Affected;

typedef struct {
    Allocator allocator;
    ByteBuffer* blob;
    ByteBuffer* spans;
    u32 count;
} DirList;

/**
 * checks whether a key chord represents an unmodified codepoint match.
 *
 * @param chord normalized key chord to inspect, must not be null.
 * @param codepoint expected unicode codepoint.
 * @return true when chord matches the bare codepoint.
 */
static bool is_char(const KeyChord* chord, u32 codepoint) {
    assert(chord != nullptr);
    if (chord->code != KEY_CODEPOINT || chord->mods != 0) {
        return false;
    }
    return chord->codepoint == codepoint;
}

/**
 * opens a tree prompt and seeds its input buffer with initial text.
 *
 * @param workspace active workspace, must not be null.
 * @param kind prompt kind to open.
 * @param text initial text to copy into the prompt.
 * @return success on completion, or an allocation error.
 */
static ExecStatus prefill_prompt(Workspace* workspace, PromptKind kind, ByteSlice text) {
    assert(workspace != nullptr);
    ExecStatus status = ex_prompt_open(workspace, kind);
    if (status == STATUS_OK && text.len > 0) {
        TRY(tree_ensure_buf(&workspace->prompt.text, workspace->allocator));
        status = byte_buffer_append(workspace->prompt.text, text);
        workspace->prompt.cursor = narrow_u32(byte_buffer_length(workspace->prompt.text));
    }
    return status;
}

/**
 * opens the add-entry prompt prefilled with the selected directory prefix.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path construction, must not be null.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] ExecStatus tree_add_prompt(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    ByteSlice directory = slice_empty();
    u32 selected = ftree_selected(tree);
    if (ftree_count(tree) > 0) {
        const TreeEntry* entry = ftree_entry(tree, selected);
        u32 target = selected;
        if (!entry->is_dir) {
            target = ftree_parent(tree, selected);
        }
        if (target != FTREE_NONE) {
            ExecStatus status = ftree_rel_path(tree, target, scratch, &directory);
            if (status != STATUS_OK) {
                return tree_soft_error(workspace, status, "path too deep");
            }
        }
    }
    ByteBuffer* text = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &text));
    ExecStatus status = byte_buffer_append(text, directory);
    if (status == STATUS_OK && directory.len > 0) {
        status = byte_buffer_append(text, SLICE_LIT("/"));
    }
    if (status == STATUS_OK) {
        status = prefill_prompt(workspace, PROMPT_TREE_ADD, byte_buffer_slice(text));
    }
    byte_buffer_destroy(text);
    return status;
}

/**
 * splits a relative typed path into plain components and validates depth.
 *
 * @param text user-entered relative path text.
 * @param out parsed path components output, must not be null.
 * @return static error message on failure, or null when valid.
 */
static const char* typed_path_parse(ByteSlice text, TypedPath* out) {
    assert(out != nullptr);
    *out = (TypedPath){ 0 };
    if (text.len == 0) {
        return "empty name";
    }
    if (text.ptr[0] == '/') {
        return "the path is relative to the tree root";
    }
    out->trailing_slash = text.ptr[text.len - 1U] == '/';
    u64 offset = 0;
    while (offset < text.len) {
        u64 end = offset;
        while (end < text.len && text.ptr[end] != '/') {
            end += 1U;
        }
        if (end > offset) {
            ByteSlice component = slice_sub(text, offset, end);
            if (!ftree_name_plain(component)) {
                return "invalid name";
            }
            if (out->count + 1U >= FTREE_MAX_DEPTH) {
                return "path too deep";
            }
            out->comps[out->count] = component;
            out->count += 1U;
        }
        offset = end + 1U;
    }
    if (out->count == 0) {
        return "empty name";
    }
    return nullptr;
}

/**
 * joins the root slice with the first upto components of a parsed relative
 * path inside scratch memory.
 *
 * @param scratch scratch arena for path bytes, must not be null.
 * @param root absolute root path slice.
 * @param path parsed relative path components, must not be null.
 * @param upto number of path components to append.
 * @param out resulting joined path slice, must not be null.
 * @return success on completion, or an allocation error.
 */
static ExecStatus join_typed(
    Arena* scratch,
    ByteSlice root,
    const TypedPath* path,
    u32 upto,
    ByteSlice* out
) {
    assert(scratch != nullptr);
    assert(path != nullptr);
    assert(out != nullptr);
    ByteSlice current = root;
    for (u32 index = 0; index < upto; index += 1U) {
        u64 total = current.len + 1U + path->comps[index].len;
        void* raw = nullptr;
        TRY(arena_alloc(scratch, total, 1, &raw));
        u8* dest = raw;
        core_memcpy(dest, current.ptr, current.len);
        u64 offset = current.len;
        if (offset == 0 || dest[offset - 1U] != '/') {
            dest[offset] = '/';
            offset += 1U;
        }
        core_memcpy(dest + offset, path->comps[index].ptr, path->comps[index].len);
        current = slice_from_parts(dest, offset + path->comps[index].len);
    }
    *out = current;
    return STATUS_OK;
}

/**
 * creates any missing parent directories needed for a typed relative path.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @param path parsed relative path whose parents are ensured, must not be null.
 * @param out_ok set to true when all parents exist as directories.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus make_parents(
    Workspace* workspace,
    Arena* scratch,
    const TypedPath* path,
    bool* out_ok
) {
    assert(workspace != nullptr);
    assert(path != nullptr);
    assert(out_ok != nullptr);
    ByteSlice root = ftree_root(workspace->tree.model);
    *out_ok = false;
    for (u32 index = 1; index < path->count; index += 1U) {
        ByteSlice directory = slice_empty();
        ExecStatus status = join_typed(scratch, root, path, index, &directory);
        FsKind kind = FS_KIND_NONE;
        if (status == STATUS_OK) {
            status = fs_path_kind(scratch, directory, &kind);
        }
        if (status != STATUS_OK) {
            return tree_soft_error(workspace, status, "cannot inspect path");
        }
        if (kind == FS_KIND_NONE) {
            status = fs_mkdir(scratch, directory, TREE_DIR_MODE);
            if (status != STATUS_OK) {
                return tree_soft_error(workspace, status, "cannot create directory");
            }
        } else if (kind == FS_KIND_FILE || kind == FS_KIND_OTHER) {
            tree_say(workspace, "not a directory: ", path->comps[index - 1U], "", true);
            return STATUS_OK;
        }
    }
    *out_ok = true;
    return STATUS_OK;
}

/**
 * reveals an absolute path inside the tree model and scrolls it into view.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param abs_path absolute path to select.
 */
static void reselect(Workspace* workspace, Arena* scratch, ByteSlice abs_path) {
    assert(workspace != nullptr);
    u32 index = 0;
    ExecStatus status =
        ftree_reveal(workspace->tree.model, scratch, abs_path, tree_show_all(workspace), &index);
    if (status == STATUS_OK) {
        ftree_set_selected(workspace->tree.model, index);
        tree_reveal_selected(workspace);
    }
}

/**
 * creates the requested file or directory after validating the typed path and
 * ensuring parent directories exist.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @param text relative path submitted from the add prompt.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus add_confirm(Workspace* workspace, Arena* scratch, ByteSlice text) {
    assert(workspace != nullptr);
    TypedPath path = { 0 };
    const char* error = typed_path_parse(text, &path);
    if (error != nullptr) {
        ws_set_error(workspace, error);
        return STATUS_OK;
    }
    bool parents_ok = false;
    TRY(make_parents(workspace, scratch, &path, &parents_ok));
    if (!parents_ok) {
        return STATUS_OK;
    }
    ByteSlice abs_path = slice_empty();
    TRY(join_typed(scratch, ftree_root(workspace->tree.model), &path, path.count, &abs_path));
    ExecStatus status = STATUS_OK;
    if (path.trailing_slash) {
        status = fs_mkdir(scratch, abs_path, TREE_DIR_MODE);
    } else {
        status = fs_create_file(scratch, abs_path, TREE_FILE_MODE);
    }
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_CONFLICT) {
            tree_say(workspace, "already exists: ", path.comps[path.count - 1U], "", true);
            return STATUS_OK;
        }
        return tree_soft_error(workspace, status, "cannot create it");
    }
    status = tree_refresh(workspace, scratch);
    if (status == STATUS_OK) {
        reselect(workspace, scratch, abs_path);
        const char* prefix = "created ";
        if (path.trailing_slash) {
            prefix = "created directory ";
        }
        tree_say(workspace, prefix, text, "", false);
    }
    return status;
}

/**
 * tests whether candidate lies strictly beneath parent on a slash boundary.
 *
 * @param candidate path slice to test.
 * @param parent directory path slice acting as ancestor.
 * @return true when candidate is nested inside parent.
 */
static bool is_subdir_of(ByteSlice candidate, ByteSlice parent) {
    if (candidate.len <= parent.len) {
        return false;
    }
    if (!slice_starts_with(candidate, parent)) {
        return false;
    }
    return candidate.ptr[parent.len] == '/';
}

/**
 * resolves an entry path by canonicalizing its parent directory while keeping
 * the entry basename unchanged.
 *
 * @param allocator allocator used for temporary path resolution buffer.
 * @param scratch scratch arena for the joined output, must not be null.
 * @param abs_path absolute path whose parent should be resolved.
 * @param out resolved path output slice, must not be null.
 * @return success on completion, or a filesystem or allocation error.
 */
static ExecStatus entry_real_path(
    Allocator allocator,
    Arena* scratch,
    ByteSlice abs_path,
    ByteSlice* out
) {
    assert(scratch != nullptr);
    assert(out != nullptr);
    u64 slash = 0;
    bool has_slash = false;
    for (u64 index = 0; index < abs_path.len; index += 1U) {
        if (abs_path.ptr[index] == '/') {
            slash = index;
            has_slash = true;
        }
    }
    ByteSlice parent = SLICE_LIT("/");
    if (!has_slash) {
        parent = SLICE_LIT(".");
    } else if (slash != 0) {
        parent = slice_take(abs_path, slash);
    }
    ByteSlice name = abs_path;
    if (has_slash) {
        name = slice_drop(abs_path, slash + 1U);
    }
    ByteBuffer* real = nullptr;
    TRY(byte_buffer_create(allocator, 0, &real));
    ExecStatus status = fs_resolve_path(scratch, parent, real);
    if (status == STATUS_OK) {
        ByteSlice real_slice = byte_buffer_slice(real);
        u64 extra_slash = 0U;
        if (real_slice.len > 0 && real_slice.ptr[real_slice.len - 1U] != '/') {
            extra_slash = 1U;
        }
        u64 total = real_slice.len + extra_slash + name.len;
        void* raw = nullptr;
        status = arena_alloc(scratch, total, 1, &raw);
        if (status == STATUS_OK) {
            u8* dest = raw;
            core_memcpy(dest, real_slice.ptr, real_slice.len);
            if (extra_slash != 0U) {
                dest[real_slice.len] = '/';
            }
            core_memcpy(dest + real_slice.len + extra_slash, name.ptr, name.len);
            *out = slice_from_parts(dest, total);
        }
    }
    byte_buffer_destroy(real);
    return status;
}

/** identify parent components that require filesystem path resolution. */
static bool has_parent_component(ByteSlice path) {
    u64 start = 0;
    for (u64 index = 0; index <= path.len; index += 1U) {
        if (index == path.len || path.ptr[index] == '/') {
            bool two_dots = index - start == 2U;
            if (!two_dots) {
                start = index + 1U;
                continue;
            }
            if (path.ptr[start] == '.' && path.ptr[start + 1U] == '.') {
                return true;
            }
            start = index + 1U;
        }
    }
    return false;
}

/** normalize a path into the scratch arena without resolving filesystem entries. */
static ExecStatus lexical_path(
    Allocator allocator,
    Arena* scratch,
    ByteSlice path,
    ByteSlice* out
) {
    ByteBuffer* normalized = nullptr;
    TRY(byte_buffer_create(allocator, 0, &normalized));
    ExecStatus status = fs_normalize_path(path, normalized);
    if (status == STATUS_OK) {
        status = arena_copy_slice(scratch, byte_buffer_slice(normalized), out);
    }
    byte_buffer_destroy(normalized);
    return status;
}

/** check whether a file path is the target or lies inside a target directory. */
static bool path_covered(ByteSlice path, ByteSlice target, bool is_dir) {
    return slice_eq(path, target) || (is_dir && is_subdir_of(path, target));
}

/** lowercase one ASCII letter and leave every other byte unchanged. */
static u8 fold_ascii(u8 byte) {
    if (byte >= 'A' && byte <= 'Z') {
        return byte | 0x20U;
    }
    return byte;
}

/** check whether two paths are equal when ASCII letter case is ignored. */
static bool equal_folded(ByteSlice left, ByteSlice right) {
    if (left.len != right.len) {
        return false;
    }
    for (u64 index = 0; index < left.len; index += 1U) {
        if (fold_ascii(left.ptr[index]) != fold_ascii(right.ptr[index])) {
            return false;
        }
    }
    return true;
}

/**
 * check whether path reaches target under a different spelling, as on a
 * case-insensitive file system.
 *
 * @param scratch arena for path strings.
 * @param path resolved buffer path.
 * @param target resolved tree entry path.
 * @param is_dir true when target is a directory that may contain path.
 * @return true when only letter case differs and both name the same entry.
 */
static bool case_alias(Arena* scratch, ByteSlice path, ByteSlice target, bool is_dir) {
    if (path.len < target.len) {
        return false;
    }
    bool below = path.len > target.len;
    if (below && !is_dir) {
        return false;
    }
    if (below && path.ptr[target.len] != '/') {
        return false;
    }
    ByteSlice prefix = slice_sub(path, 0, target.len);
    if (slice_eq(prefix, target) || !equal_folded(prefix, target)) {
        return false;
    }
    FileStat left = { 0 };
    FileStat right = { 0 };
    if (fs_stat_path(scratch, prefix, &left) != STATUS_OK) {
        return false;
    }
    if (fs_stat_path(scratch, target, &right) != STATUS_OK) {
        return false;
    }
    return left.dev == right.dev && left.ino == right.ino;
}

/** collect affected buffers and refuse paths that cannot be safely rewritten. */
static ExecStatus collect_affected(
    const Workspace* workspace,
    Arena* scratch,
    ByteSlice real,
    bool is_dir,
    Affected* out
) {
    *out = (Affected){ 0 };
    u32 total = ws_buffer_count(workspace);
    void* raw = nullptr;
    TRY(arena_alloc(scratch, static_cast(u64, total) * 4U + 4U, 4, &raw));
    out->ids = raw;
    ByteBuffer* resolved = nullptr;
    TRY(byte_buffer_create(workspace->allocator, 0, &resolved));
    ExecStatus status = STATUS_OK;
    for (BufferId id = ws_next_buffer(workspace, BUFFER_NULL); !buffer_id_is_null(id);
         id = ws_next_buffer(workspace, id)) {
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        if (byte_buffer_length(slot->real_path) == 0U) {
            continue;
        }
        ByteSlice name = buffer_file_path(slot->buf);
        ByteSlice lexical = slice_empty();
        status = lexical_path(workspace->allocator, scratch, name, &lexical);
        if (status != STATUS_OK) {
            break;
        }
        bool lexical_match = path_covered(lexical, real, is_dir);
        status = fs_resolve_path(scratch, name, resolved);
        if (status == STATUS_ERR_OOM) {
            break;
        }
        bool resolved_match =
            status == STATUS_OK && path_covered(byte_buffer_slice(resolved), real, is_dir);
        if (status != STATUS_OK) {
            status = STATUS_OK;
            if (lexical_match) {
                out->alias = id;
            }
            continue;
        }
        bool parent = has_parent_component(name);
        bool alias = parent || !slice_eq(lexical, byte_buffer_slice(resolved));
        bool contained = resolved_match || (lexical_match && !parent);
        bool respelled = case_alias(scratch, byte_buffer_slice(resolved), real, is_dir);
        bool aliased = alias && contained;
        if (respelled || aliased) {
            out->alias = id;
            continue;
        }
        if (!resolved_match) {
            continue;
        }
        out->ids[out->count++] = id.raw;
        if (slot->group_open || ws_buffer_dirty(workspace, id)) {
            out->dirty = id;
        }
    }
    byte_buffer_destroy(resolved);
    return status;
}

/** report an open alias that must be closed before changing the tree. */
static void say_alias(Workspace* workspace, BufferId id) {
    const BufferSlot* slot = ws_buffer_const(workspace, id);
    tree_say(workspace, "open path ", buffer_file_path(slot->buf), ": close it first", true);
}

/**
 * reports an error naming the buffer that blocks a rename or delete because
 * it has unsaved changes.
 *
 * @param workspace active workspace, must not be null.
 * @param id buffer identifier with unsaved changes.
 */
static void say_unsaved(Workspace* workspace, BufferId id) {
    assert(workspace != nullptr);
    const BufferSlot* slot = ws_buffer_const(workspace, id);
    tree_say(
        workspace, "unsaved changes in ", buffer_file_path(slot->buf), ": save or close it first",
        true
    );
}

/**
 * resolves both absolute and tree-relative paths for an entry index.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path strings, must not be null.
 * @param index entry index within the tree model.
 * @param out_abs absolute path output, must not be null.
 * @param out_rel root-relative path output, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus entry_target(
    Workspace* workspace,
    Arena* scratch,
    u32 index,
    ByteSlice* out_abs,
    ByteSlice* out_rel
) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    ExecStatus status = ftree_path(tree, index, scratch, out_abs);
    if (status == STATUS_OK) {
        status = ftree_rel_path(tree, index, scratch, out_rel);
    }
    if (status == STATUS_OK) {
        return status;
    }
    return tree_soft_error(workspace, status, "path too deep");
}

/**
 * verifies that every slash-delimited segment of a relative path is a plain
 * name safe to prefill in the rename prompt.
 *
 * @param rel tree-relative path slice.
 * @return true when all path components are plain names.
 */
static bool rel_is_plain(ByteSlice rel) {
    u64 offset = 0;
    while (offset < rel.len) {
        u64 end = offset;
        while (end < rel.len && rel.ptr[end] != '/') {
            end += 1U;
        }
        if (!ftree_name_plain(slice_sub(rel, offset, end))) {
            return false;
        }
        offset = end + 1U;
    }
    return true;
}

/**
 * stores the absolute target path used by a pending rename or delete prompt.
 *
 * @param workspace active workspace, must not be null.
 * @param abs_path unresolved absolute target path.
 * @return success on completion, or an allocation error.
 */
static ExecStatus remember_target(Workspace* workspace, ByteSlice abs_path) {
    assert(workspace != nullptr);
    TRY(tree_ensure_buf(&workspace->tree.op_path, workspace->allocator));
    byte_buffer_clear(workspace->tree.op_path);
    return byte_buffer_append(workspace->tree.op_path, abs_path);
}

/**
 * validates the selected entry and opens the rename prompt prefilled with its
 * relative path.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_rename_prompt(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    if (ftree_count(tree) == 0) {
        return STATUS_OK;
    }
    u32 selected = ftree_selected(tree);
    ByteSlice abs_path = slice_empty();
    ByteSlice rel = slice_empty();
    TRY(entry_target(workspace, scratch, selected, &abs_path, &rel));
    if (rel.len == 0) {
        return STATUS_OK;
    }
    if (!rel_is_plain(rel)) {
        ws_set_error(workspace, "this name cannot be edited here");
        return STATUS_OK;
    }
    bool is_dir = ftree_entry(tree, selected)->is_dir;
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    ExecStatus status = entry_real_path(workspace->allocator, scratch, abs_path, &real);
    if (status == STATUS_OK) {
        status = collect_affected(workspace, scratch, real, is_dir, &affected);
    }
    if (status != STATUS_OK) {
        return tree_soft_error(workspace, status, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.alias)) {
        say_alias(workspace, affected.alias);
        return STATUS_OK;
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(workspace, affected.dirty);
        return STATUS_OK;
    }
    status = remember_target(workspace, abs_path);
    if (status == STATUS_OK) {
        status = prefill_prompt(workspace, PROMPT_TREE_RENAME, rel);
    }
    return status;
}

/**
 * updates paths of open buffers affected by a rename from old_real to new_abs.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for rewritten buffer paths, must not be null.
 * @param affected open buffers covered by the renamed path, must not be null.
 * @param old_real resolved path before the rename.
 * @param new_abs target absolute path after the rename.
 * @return success on completion, or an allocation error.
 */
typedef struct {
    ByteSlice old_real;
    ByteSlice new_abs;
} MovePaths;

typedef struct {
    ByteSlice path;
    ByteSlice real;
} PreparedPath;

/** prepare and reserve every buffer path before moving the directory entry. */
static ExecStatus rename_prepare_paths(
    Workspace* workspace,
    Arena* scratch,
    const Affected* affected,
    const MovePaths* move,
    PreparedPath** out_paths
) {
    assert(workspace != nullptr);
    assert(affected != nullptr);
    void* paths = nullptr;
    TRY(
        arena_alloc(scratch, sizeof(PreparedPath) * affected->count, alignof(PreparedPath), &paths)
    );
    *out_paths = paths;
    ByteSlice new_real = slice_empty();
    TRY(entry_real_path(workspace->allocator, scratch, move->new_abs, &new_real));
    for (u32 index = 0; index < affected->count; index += 1U) {
        BufferId id = { .raw = affected->ids[index] };
        const BufferSlot* slot = ws_buffer_const(workspace, id);
        ByteSlice have = slice_empty();
        TRY(lexical_path(workspace->allocator, scratch, buffer_file_path(slot->buf), &have));
        ByteSlice suffix = slice_drop(have, move->old_real.len);
        u64 total = move->new_abs.len + suffix.len;
        TRY(buffer_reserve_path(slot->buf, total));
        void* raw = nullptr;
        TRY(arena_alloc(scratch, total, 1, &raw));
        u8* dest = raw;
        core_memcpy(dest, move->new_abs.ptr, move->new_abs.len);
        core_memcpy(dest + move->new_abs.len, suffix.ptr, suffix.len);
        (*out_paths)[index].path = slice_from_parts(dest, total);
        u64 real_len = new_real.len + suffix.len;
        void* raw_real = nullptr;
        TRY(arena_alloc(scratch, real_len, 1, &raw_real));
        u8* data = raw_real;
        core_memcpy(data, new_real.ptr, new_real.len);
        core_memcpy(data + new_real.len, suffix.ptr, suffix.len);
        TRY(byte_buffer_reserve(slot->real_path, real_len));
        (*out_paths)[index].real = slice_from_parts(data, real_len);
    }
    return STATUS_OK;
}

/** update every affected buffer after all destination paths have been prepared. */
static ExecStatus rename_update_buffers(
    Workspace* workspace,
    Arena* scratch,
    const Affected* affected,
    const PreparedPath* paths
) {
    ExecStatus result = STATUS_OK;
    for (u32 index = 0; index < affected->count; index += 1U) {
        BufferId id = { .raw = affected->ids[index] };
        ExecStatus status =
            ws_buffer_moved_prepared(workspace, id, scratch, paths[index].path, paths[index].real);
        if (status != STATUS_OK && result == STATUS_OK) {
            result = status;
        }
    }
    return result;
}

typedef struct {
    ByteSlice real_path;
    Affected affected;
    bool ready;
} RenamePrepared;

/**
 * verify source existence and buffer state before a confirmed tree rename.
 *
 * @param workspace active workspace
 * @param scratch scratch arena for path and metadata checks
 * @param old_abs absolute source path
 * @param prepared receives the resolved path, affected buffers, and readiness
 * @return success or a tree error status
 */
static ExecStatus rename_prepare_source(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice old_abs,
    RenamePrepared* prepared
) {
    prepared->ready = false;
    FsKind kind = FS_KIND_NONE;
    ExecStatus status = fs_path_kind(scratch, old_abs, &kind);
    if (status != STATUS_OK || kind == FS_KIND_NONE) {
        return tree_soft_error(workspace, status, "it no longer exists: refresh the tree with R");
    }
    status = entry_real_path(workspace->allocator, scratch, old_abs, &prepared->real_path);
    if (status == STATUS_OK) {
        status = collect_affected(
            workspace, scratch, prepared->real_path, kind == FS_KIND_DIR, &prepared->affected
        );
    }
    if (status != STATUS_OK) {
        return tree_soft_error(workspace, status, "cannot inspect path");
    }
    if (!buffer_id_is_null(prepared->affected.alias)) {
        say_alias(workspace, prepared->affected.alias);
        return STATUS_OK;
    }
    if (!buffer_id_is_null(prepared->affected.dirty)) {
        say_unsaved(workspace, prepared->affected.dirty);
        return STATUS_OK;
    }
    prepared->ready = true;
    return STATUS_OK;
}

/**
 * performs a confirmed rename after revalidating the source path, affected
 * buffers, and destination parent directories.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @param text new relative path submitted from the rename prompt.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus rename_confirm(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice text,
    FsPublishHook hook,
    void* context
) {
    assert(workspace != nullptr);
    ByteSlice old_abs = slice_empty();
    TRY(arena_copy_slice(scratch, byte_buffer_slice(workspace->tree.op_path), &old_abs));
    TypedPath path = { 0 };
    const char* error = typed_path_parse(text, &path);
    if (error != nullptr) {
        ws_set_error(workspace, error);
        return STATUS_OK;
    }
    ByteSlice new_abs = slice_empty();
    TRY(join_typed(scratch, ftree_root(workspace->tree.model), &path, path.count, &new_abs));
    if (slice_eq(new_abs, old_abs)) {
        ws_set_message(workspace, "name unchanged");
        return STATUS_OK;
    }
    if (is_subdir_of(new_abs, old_abs)) {
        ws_set_error(workspace, "cannot move a directory into itself");
        return STATUS_OK;
    }
    RenamePrepared prepared = { 0 };
    ExecStatus status = rename_prepare_source(workspace, scratch, old_abs, &prepared);
    if (status != STATUS_OK) {
        return status;
    }
    if (!prepared.ready) {
        return STATUS_OK;
    }
    bool parents_ok = false;
    TRY(make_parents(workspace, scratch, &path, &parents_ok));
    if (!parents_ok) {
        return STATUS_OK;
    }
    PreparedPath* moved_paths = nullptr;
    MovePaths move = { .old_real = prepared.real_path, .new_abs = new_abs };
    TRY(rename_prepare_paths(workspace, scratch, &prepared.affected, &move, &moved_paths));
    status = fs_rename_hook(scratch, old_abs, new_abs, hook, context);
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_CONFLICT) {
            tree_say(workspace, "already exists: ", path.comps[path.count - 1U], "", true);
            return STATUS_OK;
        }
        if (status == STATUS_ERR_UNSUPPORTED) {
            ws_set_error(workspace, "safe no-replace rename is unsupported");
            return STATUS_OK;
        }
        return tree_soft_error(workspace, status, "rename failed");
    }
    ExecStatus moved = rename_update_buffers(workspace, scratch, &prepared.affected, moved_paths);
    status = tree_refresh(workspace, scratch);
    if (moved != STATUS_OK) {
        return tree_soft_error(workspace, moved, "renamed, but buffer refresh failed");
    }
    if (status == STATUS_OK) {
        reselect(workspace, scratch, new_abs);
        tree_say(workspace, "renamed to ", text, "", false);
    }
    return status;
}

/**
 * appends a truncated, ASCII-sanitized entry name to the delete confirmation
 * prompt label.
 *
 * @param label destination prompt label buffer, must not be null.
 * @param name raw entry name bytes.
 */
static void append_label_name(MsgBuf* label, ByteSlice name) {
    assert(label != nullptr);
    u64 shown = min_u64(name.len, TREE_LABEL_NAME_COLS);
    for (u64 index = 0; index < shown; index += 1U) {
        u8 byte = name.ptr[index];
        u8 plain = static_cast(u8, '?');
        if (byte >= 0x20U && byte < 0x7FU) {
            plain = byte;
        }
        msgbuf_append(label, slice_from_parts(&plain, 1));
    }
    if (shown < name.len) {
        msgbuf_append(label, SLICE_LIT("..."));
    }
}

/**
 * validates the selected entry, builds its confirmation label, and opens the
 * delete prompt.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for path work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_delete_prompt(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    FileTree* tree = workspace->tree.model;
    if (ftree_count(tree) == 0) {
        return STATUS_OK;
    }
    u32 selected = ftree_selected(tree);
    ByteSlice abs_path = slice_empty();
    ByteSlice rel = slice_empty();
    TRY(entry_target(workspace, scratch, selected, &abs_path, &rel));
    if (rel.len == 0) {
        return STATUS_OK;
    }
    const TreeEntry* entry = ftree_entry(tree, selected);
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    ExecStatus status = entry_real_path(workspace->allocator, scratch, abs_path, &real);
    if (status == STATUS_OK) {
        status = collect_affected(workspace, scratch, real, entry->is_dir, &affected);
    }
    if (status != STATUS_OK) {
        return tree_soft_error(workspace, status, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.alias)) {
        say_alias(workspace, affected.alias);
        return STATUS_OK;
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(workspace, affected.dirty);
        return STATUS_OK;
    }
    ByteSlice name = ftree_name(tree, entry);
    TRY(tree_ensure_buf(&workspace->tree.op_label, workspace->allocator));
    byte_buffer_clear(workspace->tree.op_label);
    MsgBuf label = { 0 };
    ByteSlice verb = SLICE_LIT("delete ");
    if (entry->is_dir) {
        verb = SLICE_LIT("delete dir ");
    }
    msgbuf_append(&label, verb);
    append_label_name(&label, name);
    msgbuf_append(&label, SLICE_LIT("? [y/N]:"));
    status = byte_buffer_append(workspace->tree.op_label, slice_from_parts(label.data, label.len));
    if (status == STATUS_OK) {
        status = remember_target(workspace, abs_path);
    }
    if (status == STATUS_OK) {
        status = ex_prompt_open(workspace, PROMPT_TREE_DELETE);
    }
    return status;
}

/**
 * appends a directory path to the breadth-first deletion queue.
 *
 * @param list directory queue to append to, must not be null.
 * @param path absolute directory path slice.
 * @return success on completion, overflow past limit, or allocation error.
 */
static ExecStatus dir_list_push(DirList* list, ByteSlice path) {
    assert(list != nullptr);
    if (list->count >= TREE_DELETE_MAX_DIRS) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(tree_ensure_buf(&list->blob, list->allocator));
    TRY(tree_ensure_buf(&list->spans, list->allocator));
    ByteSpan span = { .off = byte_buffer_length(list->blob), .len = path.len };
    ExecStatus status = byte_buffer_append(list->blob, path);
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            list->spans, slice_from_parts(reinterpret_cast(const u8*, &span), sizeof(span))
        );
    }
    if (status == STATUS_OK) {
        list->count += 1U;
    }
    return status;
}

/**
 * returns the stored directory path at the given queue index.
 *
 * @param list directory queue to inspect, must not be null.
 * @param index zero-based index within list.
 * @return byte slice referencing the stored path.
 */
static ByteSlice dir_list_at(const DirList* list, u32 index) {
    assert(list != nullptr);
    ByteSpan span = { 0 };
    u64 offset = static_cast(u64, index) * static_cast(u64, sizeof(span));
    core_memcpy(&span, byte_buffer_data(list->spans) + offset, static_cast(u64, sizeof(span)));
    if (span.len == 0) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(list->blob) + span.off, span.len);
}

/**
 * scans one queued directory, unlinking non-directory entries and queueing
 * subdirectories for traversal.
 *
 * @param dirs directory queue holding pending directories, must not be null.
 * @param index index of the directory to scan.
 * @param scratch scratch arena for temporary path joins, must not be null.
 * @param removed incremented for each removed item, must not be null.
 * @return success on completion, or a filesystem or allocation error.
 */
static ExecStatus remove_children(DirList* dirs, u32 index, Arena* scratch, u64* removed) {
    assert(dirs != nullptr);
    assert(scratch != nullptr);
    assert(removed != nullptr);
    ByteSlice directory = dir_list_at(dirs, index);
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    ByteSlice dir_copy = slice_empty();
    ExecStatus status = byte_buffer_create(dirs->allocator, 0, &names);
    if (status == STATUS_OK) {
        status = byte_buffer_create(dirs->allocator, 0, &entries);
    }
    if (status == STATUS_OK) {
        status = arena_copy_slice(scratch, directory, &dir_copy);
    }
    if (status == STATUS_OK) {
        status = fs_list_dir(scratch, dir_copy, names, entries);
    }
    u64 found = byte_buffer_length(entries) / static_cast(u64, sizeof(FsDirEntry));
    const FsDirEntry* ents = reinterpret_cast(
        const FsDirEntry*, reinterpret_cast(const void*, byte_buffer_data(entries))
    );
    const u8* name_bytes = byte_buffer_data(names);
    for (u64 entry_idx = 0; status == STATUS_OK && entry_idx < found; entry_idx += 1U) {
        ArenaMark mark = arena_mark(scratch);
        ByteSlice name =
            slice_from_parts(name_bytes + ents[entry_idx].name_off, ents[entry_idx].name_len);
        u64 total = dir_copy.len + 1U + name.len;
        void* raw = nullptr;
        status = arena_alloc(scratch, total, 1, &raw);
        FsKind kind = FS_KIND_NONE;
        ByteSlice child = slice_empty();
        if (status == STATUS_OK) {
            u8* dest = raw;
            core_memcpy(dest, dir_copy.ptr, dir_copy.len);
            dest[dir_copy.len] = '/';
            core_memcpy(dest + dir_copy.len + 1U, name.ptr, name.len);
            child = slice_from_parts(dest, total);
            status = fs_path_kind(scratch, child, &kind);
        }
        if (status == STATUS_OK && kind == FS_KIND_DIR) {
            status = dir_list_push(dirs, child);
        } else if (status == STATUS_OK && kind != FS_KIND_NONE) {
            status = fs_unlink(scratch, child);
            if (status == STATUS_OK) {
                *removed += 1U;
            }
        }
        arena_rewind(scratch, mark);
    }
    byte_buffer_destroy(names);
    byte_buffer_destroy(entries);
    return status;
}

/**
 * recursively deletes a directory tree by listing directories breadth-first
 * and removing them in reverse order so children go before parents.
 *
 * @param scratch scratch arena for traversal work, must not be null.
 * @param root absolute directory path to delete.
 * @param removed incremented for each removed item, must not be null.
 * @return success on completion, or a filesystem or allocation error.
 */
static ExecStatus remove_tree(Allocator allocator, Arena* scratch, ByteSlice root, u64* removed) {
    assert(scratch != nullptr);
    assert(removed != nullptr);
    DirList dirs = { .allocator = allocator };
    ExecStatus status = dir_list_push(&dirs, root);
    for (u32 next = 0; status == STATUS_OK && next < dirs.count; next += 1U) {
        status = remove_children(&dirs, next, scratch, removed);
    }
    for (u32 index = dirs.count; status == STATUS_OK && index > 0; index -= 1U) {
        ArenaMark mark = arena_mark(scratch);
        ByteSlice directory = slice_empty();
        status = arena_copy_slice(scratch, dir_list_at(&dirs, index - 1U), &directory);
        if (status == STATUS_OK) {
            status = fs_rmdir(scratch, directory);
        }
        if (status == STATUS_OK) {
            *removed += 1U;
        }
        arena_rewind(scratch, mark);
    }
    byte_buffer_destroy(dirs.blob);
    byte_buffer_destroy(dirs.spans);
    return status;
}

/**
 * publishes the summary message after deleting a file or directory tree.
 *
 * @param workspace active workspace, must not be null.
 * @param abs_path absolute path of the deleted item.
 * @param is_dir true when a directory tree was removed.
 * @param removed number of files and directories deleted.
 */
static void publish_deleted_message(
    Workspace* workspace,
    ByteSlice abs_path,
    bool is_dir,
    u64 removed
) {
    assert(workspace != nullptr);
    MsgBuf message = { 0 };
    msgbuf_append(&message, SLICE_LIT("deleted "));
    u64 base = 0;
    for (u64 index = 0; index < abs_path.len; index += 1U) {
        if (abs_path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    tree_append_clean(&message, slice_drop(abs_path, base));
    if (is_dir) {
        msgbuf_append(&message, SLICE_LIT("/ ("));
        msgbuf_append_u64(&message, removed);
        msgbuf_append(&message, SLICE_LIT(" items)"));
    }
    msgbuf_publish(workspace, &message);
}

/**
 * deletes the remembered target path, closes any affected clean buffers, and
 * refreshes the tree model.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for traversal and refresh, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
static ExecStatus delete_confirm(Workspace* workspace, Arena* scratch) {
    assert(workspace != nullptr);
    ByteSlice abs_path = slice_empty();
    TRY(arena_copy_slice(scratch, byte_buffer_slice(workspace->tree.op_path), &abs_path));
    FsKind kind = FS_KIND_NONE;
    ExecStatus status = fs_path_kind(scratch, abs_path, &kind);
    if (status != STATUS_OK || kind == FS_KIND_NONE) {
        return tree_soft_error(workspace, status, "it no longer exists: refresh the tree with R");
    }
    ByteSlice real = slice_empty();
    Affected affected = { 0 };
    status = entry_real_path(workspace->allocator, scratch, abs_path, &real);
    if (status == STATUS_OK) {
        status = collect_affected(workspace, scratch, real, kind == FS_KIND_DIR, &affected);
    }
    if (status != STATUS_OK) {
        return tree_soft_error(workspace, status, "cannot inspect path");
    }
    if (!buffer_id_is_null(affected.alias)) {
        say_alias(workspace, affected.alias);
        return STATUS_OK;
    }
    if (!buffer_id_is_null(affected.dirty)) {
        say_unsaved(workspace, affected.dirty);
        return STATUS_OK;
    }
    u64 removed = 0;
    if (kind == FS_KIND_DIR) {
        status = remove_tree(workspace->allocator, scratch, abs_path, &removed);
    } else {
        status = fs_unlink(scratch, abs_path);
        if (status == STATUS_OK) {
            removed += 1U;
        }
    }
    for (u32 index = 0; index < affected.count; index += 1U) {
        ExecStatus close_status =
            ws_close_buffer(workspace, (BufferId){ .raw = affected.ids[index] }, false);
        if (close_status == STATUS_ERR_OOM) {
            return close_status;
        }
    }
    TRY(tree_refresh(workspace, scratch));
    if (status != STATUS_OK) {
        return tree_soft_error(workspace, status, "delete failed part way: refresh with R");
    }
    publish_deleted_message(workspace, abs_path, kind == FS_KIND_DIR, removed);
    return STATUS_OK;
}

/**
 * executes the confirmed add or rename prompt action after closing the prompt.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_prompt_confirm_hook(
    Workspace* workspace,
    Arena* scratch,
    FsPublishHook hook,
    void* context
) {
    assert(workspace != nullptr);
    PromptKind kind = workspace->prompt.kind;
    ByteSlice text = slice_empty();
    TRY(arena_copy_slice(scratch, byte_buffer_slice(workspace->prompt.text), &text));
    ex_prompt_close(workspace);
    switch (kind) {
    case PROMPT_TREE_ADD:
        return add_confirm(workspace, scratch, text);
    case PROMPT_TREE_RENAME:
        return rename_confirm(workspace, scratch, text, hook, context);
    case PROMPT_TREE_DELETE:
    case PROMPT_COMMAND:
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
    case PROMPT_RENAME:
        return STATUS_OK;
    }
    return STATUS_OK;
}

/**
 * execute a confirmed tree prompt action without a publication injection.
 *
 * @param workspace active workspace with an open tree prompt
 * @param scratch scratch arena for filesystem work
 * @return success or the prompt action status
 */
[[nodiscard]] ExecStatus tree_prompt_confirm(Workspace* workspace, Arena* scratch) {
    return tree_prompt_confirm_hook(workspace, scratch, nullptr, nullptr);
}

/**
 * handles the confirmation key for the delete prompt, deleting on y or Y and
 * cancelling on any other key.
 *
 * @param workspace active workspace, must not be null.
 * @param scratch scratch arena for filesystem work, must not be null.
 * @param event key event received while the delete prompt is open.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tree_delete_key(
    Workspace* workspace,
    Arena* scratch,
    const InputEvent* event
) {
    assert(workspace != nullptr);
    assert(event != nullptr);
    assert(event->kind == INPUT_EVENT_KEY);
    KeyChord chord = keymap_chord_from_event(event);
    ex_prompt_close(workspace);
    if (is_char(&chord, 'y') || is_char(&chord, 'Y')) {
        return delete_confirm(workspace, scratch);
    }
    ws_set_message(workspace, "delete cancelled");
    return STATUS_OK;
}

/**
 * returns the prompt label shown ahead of the cursor for delete confirmation.
 *
 * @param workspace active workspace, must not be null.
 * @return byte slice viewing the stored prompt label.
 */
ByteSlice tree_prompt_label(const Workspace* workspace) {
    assert(workspace != nullptr);
    return byte_buffer_slice(workspace->tree.op_label);
}
