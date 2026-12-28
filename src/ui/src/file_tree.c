/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#include "ui/file_tree.h"

#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "text/utf8.h"
#include "ui/gitignore.h"

#include <assert.h>

constexpr u64 FTREE_GITIGNORE_MAX = 1ULL << 20;
constexpr u64 FTREE_NAMES_COMPACT_MIN = 1ULL << 16;
constexpr u32 FTREE_LEVELS = FTREE_MAX_DEPTH + 1U;

struct FileTree {
    Allocator allocator;
    ByteBuffer* root;
    ByteBuffer* names;
    ByteBuffer* entries;
    u64 dead_names;
    u32 selected;
    u32 scroll_top;
};

typedef struct {
    u32 indices[FTREE_LEVELS];
    u32 count;
} EntryChain;

typedef struct {
    const u8* names;
    const FsDirEntry* entries;
} SortContext;

typedef struct {
    Allocator allocator;
    IgnoreSet* sets[FTREE_LEVELS];
    u32 starts[FTREE_LEVELS];
    u32 count;
} IgnoreChain;

typedef struct {
    ByteSlice prefix;
    u32 starts[FTREE_LEVELS];
    u32 levels;
} RelPrefix;

typedef struct {
    const IgnoreChain* chain;
    const RelPrefix* rel;
    u8* buffer;
} IgnoreQuery;

typedef struct {
    ByteBuffer* root;
    ByteBuffer* names;
    ByteBuffer* entries;
    u64 dead_names;
    u32 selected;
    u32 scroll_top;
} TreeSnapshot;

typedef struct {
    FileTree* tree;
    u32 insert_at;
    u16 depth;
    const SortContext* sort;
    const u32* candidates;
    u32 count;
} InsertSpec;

/**
 * allocates an empty file tree backed by the supplied allocator.
 *
 * @param allocator valid allocator owning the handle and backing buffers.
 * @param out_tree non-null output receiving the created file tree handle.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_create(Allocator allocator, FileTree** out_tree) {
    if (out_tree == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_tree = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    FileTree* tree = nullptr;
    TRY(allocator_new(allocator, FileTree, &tree));
    tree->allocator = allocator;
    ExecStatus status = byte_buffer_create(allocator, 0U, &tree->root);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0U, &tree->names);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0U, &tree->entries);
    }
    if (status != STATUS_OK) {
        ftree_destroy(tree);
        return status;
    }
    *out_tree = tree;
    return STATUS_OK;
}

/**
 * releases a file tree and all owned storage.
 *
 * @param tree file tree handle to destroy, or null for a no-op.
 */
void ftree_destroy(FileTree* tree) {
    if (tree == nullptr) {
        return;
    }
    Allocator allocator = tree->allocator;
    byte_buffer_destroy(tree->entries);
    byte_buffer_destroy(tree->names);
    byte_buffer_destroy(tree->root);
    allocator_delete(allocator, FileTree, tree);
}

/**
 * reports whether the file tree currently holds a root directory.
 *
 * @param tree file tree handle to inspect, or null.
 * @return true when a root path has been loaded.
 */
[[nodiscard]] bool ftree_has_root(const FileTree* tree) {
    if (tree == nullptr) {
        return false;
    }
    return byte_buffer_length(tree->root) > 0U;
}

/**
 * returns the resolved absolute root directory path.
 *
 * @param tree file tree handle to inspect, or null.
 * @return root path slice, or an empty slice when unset or null.
 */
[[nodiscard]] ByteSlice ftree_root(const FileTree* tree) {
    if (tree == nullptr) {
        return slice_empty();
    }
    return byte_buffer_slice(tree->root);
}

/**
 * returns the number of visible entries currently in the tree.
 *
 * @param tree file tree handle to inspect, or null.
 * @return entry count, or zero when tree is null.
 */
[[nodiscard]] u32 ftree_count(const FileTree* tree) {
    if (tree == nullptr) {
        return 0U;
    }
    return narrow_u32(byte_buffer_length(tree->entries) / static_cast(u64, sizeof(TreeEntry)));
}

/**
 * returns the selected row index.
 *
 * @param tree file tree handle to inspect, or null.
 * @return current selected index, or zero when tree is null.
 */
[[nodiscard]] u32 ftree_selected(const FileTree* tree) {
    if (tree == nullptr) {
        return 0U;
    }
    return tree->selected;
}

/**
 * updates the selected row index without clamping against entry count.
 *
 * @param tree non-null file tree handle to update.
 * @param index new selected entry index.
 */
void ftree_set_selected(FileTree* tree, u32 index) {
    assert(tree != nullptr);
    tree->selected = index;
}

/**
 * returns the index of the first scrolled row.
 *
 * @param tree file tree handle to inspect, or null.
 * @return current scroll offset, or zero when tree is null.
 */
[[nodiscard]] u32 ftree_scroll_top(const FileTree* tree) {
    if (tree == nullptr) {
        return 0U;
    }
    return tree->scroll_top;
}

/**
 * updates the index of the first scrolled row.
 *
 * @param tree non-null file tree handle to update.
 * @param index new scroll offset.
 */
void ftree_set_scroll_top(FileTree* tree, u32 index) {
    assert(tree != nullptr);
    tree->scroll_top = index;
}

/**
 * returns a mutable pointer to the flat entry array backing tree.
 *
 * @param tree non-null file tree handle.
 * @return mutable pointer to the first entry record.
 */
static TreeEntry* entries_mut(FileTree* tree) {
    return reinterpret_cast(
        TreeEntry*, reinterpret_cast(void*, byte_buffer_mutable_data(tree->entries))
    );
}

/**
 * returns a read-only pointer to the flat entry array backing tree.
 *
 * @param tree non-null file tree handle.
 * @return read-only pointer to the first entry record.
 */
static const TreeEntry* entries_const(const FileTree* tree) {
    return reinterpret_cast(
        const TreeEntry*, reinterpret_cast(const void*, byte_buffer_data(tree->entries))
    );
}

/**
 * returns a read-only pointer to the visible entry at index.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @return pointer to the entry record.
 */
[[nodiscard]] const TreeEntry* ftree_entry(const FileTree* tree, u32 index) {
    assert(tree != nullptr);
    assert(index < ftree_count(tree));
    return entries_const(tree) + index;
}

/**
 * returns the entry name slice stored in the tree name table.
 *
 * @param tree non-null file tree handle owning the entry.
 * @param entry non-null entry pointer obtained from tree.
 * @return byte slice containing the entry basename.
 */
[[nodiscard]] ByteSlice ftree_name(const FileTree* tree, const TreeEntry* entry) {
    assert(tree != nullptr);
    assert(entry != nullptr);
    return slice_from_parts(byte_buffer_data(tree->names) + entry->name_off, entry->name_len);
}

/**
 * returns the parent directory entry index, or FTREE_NONE for top-level entries.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @return parent entry index or FTREE_NONE.
 */
[[nodiscard]] u32 ftree_parent(const FileTree* tree, u32 index) {
    assert(tree != nullptr);
    const TreeEntry* entries = entries_const(tree);
    u16 depth = entries[index].depth;
    if (depth == 0U) {
        return FTREE_NONE;
    }
    u32 cursor = index;
    while (cursor > 0U) {
        cursor -= 1U;
        if (entries[cursor].depth < depth) {
            return cursor;
        }
    }
    return FTREE_NONE;
}

/**
 * returns one past the last descendant entry of index.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @return exclusive end index of the subtree rooted at index.
 */
[[nodiscard]] u32 ftree_subtree_end(const FileTree* tree, u32 index) {
    u32 count = ftree_count(tree);
    u16 depth = ftree_entry(tree, index)->depth;
    u32 end = index + 1U;
    while (end < count) {
        if (ftree_entry(tree, end)->depth <= depth) {
            break;
        }
        end += 1U;
    }
    return end;
}

/**
 * converts an uppercase ASCII byte to lowercase, leaving other bytes unchanged.
 *
 * @param byte input byte to fold.
 * @return folded byte value.
 */
static u8 fold_ascii(u8 byte) {
    if (byte >= 'A' && byte <= 'Z') {
        return narrow_u8(static_cast(u32, byte) + 32U);
    }
    return byte;
}

/**
 * reports whether byte is an ASCII decimal digit.
 *
 * @param byte input byte to classify.
 * @return true for bytes in the range '0' through '9'.
 */
static bool is_digit(u8 byte) {
    return byte >= '0' && byte <= '9';
}

/**
 * compares two byte slices lexicographically by raw byte value.
 *
 * @param left first byte slice.
 * @param right second byte slice.
 * @return negative if left precedes right, zero if equal, or positive otherwise.
 */
static i32 compare_bytes(ByteSlice left, ByteSlice right) {
    u64 common = min_u64(left.len, right.len);
    for (u64 index = 0U; index < common; index += 1U) {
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
 * advances past a contiguous run of ASCII digits starting at start.
 *
 * @param text byte slice to scan.
 * @param start offset of the first digit byte.
 * @return offset immediately past the digit run.
 */
static u64 digit_run_end(ByteSlice text, u64 start) {
    u64 end = start;
    while (end < text.len) {
        if (!is_digit(text.ptr[end])) {
            break;
        }
        end += 1U;
    }
    return end;
}

/**
 * skips leading zero digits in a digit run while keeping at least one digit.
 *
 * @param text byte slice containing the digit run.
 * @param start offset of the first digit byte.
 * @param end exclusive end offset of the digit run.
 * @return offset of the first significant digit.
 */
static u64 skip_zeros(ByteSlice text, u64 start, u64 end) {
    while (start + 1U < end) {
        if (text.ptr[start] != '0') {
            break;
        }
        start += 1U;
    }
    return start;
}

/**
 * compares two digit runs by numeric magnitude and records any leading-zero tie.
 *
 * @param left first full name slice.
 * @param right second full name slice.
 * @param left_pos in-out offset into left pointing at a digit run.
 * @param right_pos in-out offset into right pointing at a digit run.
 * @param out_zero_tie in-out leading-zero tiebreaker updated when unset.
 * @return nonzero ordering result, or zero when both numeric values match.
 */
static i32 compare_digit_runs(
    ByteSlice left,
    ByteSlice right,
    u64* left_pos,
    u64* right_pos,
    i32* out_zero_tie
) {
    u64 left_end = digit_run_end(left, *left_pos);
    u64 right_end = digit_run_end(right, *right_pos);
    u64 left_sig = skip_zeros(left, *left_pos, left_end);
    u64 right_sig = skip_zeros(right, *right_pos, right_end);
    u64 left_len = left_end - left_sig;
    u64 right_len = right_end - right_sig;
    if (left_len != right_len) {
        if (left_len < right_len) {
            return -1;
        }
        return 1;
    }
    i32 cmp =
        compare_bytes(slice_sub(left, left_sig, left_end), slice_sub(right, right_sig, right_end));
    if (cmp != 0) {
        return cmp;
    }
    u64 left_zeros = left_sig - *left_pos;
    u64 right_zeros = right_sig - *right_pos;
    if (*out_zero_tie == 0 && left_zeros != right_zeros) {
        if (left_zeros < right_zeros) {
            *out_zero_tie = -1;
        } else {
            *out_zero_tie = 1;
        }
    }
    *left_pos = left_end;
    *right_pos = right_end;
    return 0;
}

/**
 * compares two entry names ignoring ASCII case with natural digit-run ordering.
 *
 * @param left first entry name slice.
 * @param right second entry name slice.
 * @return negative if left precedes right, zero if equal, or positive otherwise.
 */
[[nodiscard]] i32 ftree_name_compare(ByteSlice left, ByteSlice right) {
    u64 left_pos = 0U;
    u64 right_pos = 0U;
    i32 zero_tie = 0;
    while (left_pos < left.len && right_pos < right.len) {
        if (is_digit(left.ptr[left_pos]) && is_digit(right.ptr[right_pos])) {
            i32 cmp = compare_digit_runs(left, right, &left_pos, &right_pos, &zero_tie);
            if (cmp != 0) {
                return cmp;
            }
            continue;
        }
        u8 left_byte = fold_ascii(left.ptr[left_pos]);
        u8 right_byte = fold_ascii(right.ptr[right_pos]);
        if (left_byte != right_byte) {
            if (left_byte < right_byte) {
                return -1;
            }
            return 1;
        }
        left_pos += 1U;
        right_pos += 1U;
    }
    if (left_pos < left.len) {
        return 1;
    }
    if (right_pos < right.len) {
        return -1;
    }
    if (zero_tie != 0) {
        return zero_tie;
    }
    return compare_bytes(left, right);
}

/**
 * reports whether a decoded codepoint is forbidden in a plain path component.
 *
 * @param codepoint decoded Unicode scalar value.
 * @return true for C0/C1 controls, DEL, or forward slash.
 */
static bool is_disallowed_name_cp(u32 codepoint) {
    if (codepoint < 0x20U || codepoint == '/') {
        return true;
    }
    if (codepoint >= 0x7FU && codepoint <= 0x9FU) {
        return true;
    }
    return false;
}

/**
 * tests whether name is valid plain UTF-8 text suitable for a single path component.
 *
 * @param name candidate component name slice.
 * @return true when non-empty, bounded, non-dot, slash-free, and free of control bytes.
 */
[[nodiscard]] bool ftree_name_is_plain(ByteSlice name) {
    if (name.len == 0U || name.len > FTREE_NAME_MAX) {
        return false;
    }
    if (slice_eq(name, SLICE_LIT(".")) || slice_eq(name, SLICE_LIT(".."))) {
        return false;
    }
    u64 offset = 0U;
    while (offset < name.len) {
        TextToken token = { 0 };
        if (!utf8_decode_next(name, offset, &token) || token.is_raw_byte) {
            return false;
        }
        if (is_disallowed_name_cp(token.codepoint)) {
            return false;
        }
        offset += token.byte_len;
    }
    return true;
}

/**
 * joins base and name with a single slash separator into the scratch arena.
 *
 * @param scratch non-null arena receiving the joined path bytes.
 * @param base parent path slice.
 * @param name child path component slice.
 * @param out_path non-null output receiving the joined slice.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus join_path(Arena* scratch, ByteSlice base, ByteSlice name, ByteSlice* out_path) {
    bool need_slash = false;
    if (base.len > 0U && base.ptr[base.len - 1U] != '/') {
        need_slash = true;
    }
    u64 slash_len = 0U;
    if (need_slash) {
        slash_len = 1U;
    }
    u64 total = base.len + slash_len + name.len;
    u64 alloc_len = total;
    if (alloc_len == 0U) {
        alloc_len = 1U;
    }
    void* raw = nullptr;
    TRY(arena_alloc(scratch, alloc_len, 1U, &raw));
    u8* target = raw;
    core_memcpy(target, base.ptr, base.len);
    if (need_slash) {
        target[base.len] = '/';
    }
    core_memcpy(target + base.len + slash_len, name.ptr, name.len);
    *out_path = slice_from_parts(target, total);
    return STATUS_OK;
}

/**
 * collects the ancestor chain from root down to index inclusive.
 *
 * @param tree non-null file tree handle to inspect.
 * @param index valid target entry index.
 * @param out_chain non-null output receiving ancestor indices in top-down order.
 * @return execution status; STATUS_OK on success or STATUS_ERR_OVERFLOW if too deep.
 */
static ExecStatus chain_of(const FileTree* tree, u32 index, EntryChain* out_chain) {
    u32 reversed[FTREE_LEVELS];
    u32 count = 0U;
    u32 cursor = index;
    while (cursor != FTREE_NONE) {
        if (count >= FTREE_LEVELS) {
            return STATUS_ERR_OVERFLOW;
        }
        reversed[count] = cursor;
        count += 1U;
        cursor = ftree_parent(tree, cursor);
    }
    out_chain->count = count;
    for (u32 step = 0U; step < count; step += 1U) {
        out_chain->indices[step] = reversed[count - 1U - step];
    }
    return STATUS_OK;
}

/**
 * formats an entry chain as either an absolute or root-relative path in scratch.
 *
 * @param tree non-null file tree handle owning the entries.
 * @param chain non-null ancestor chain in top-down order.
 * @param absolute true to prefix the resolved root path.
 * @param scratch non-null arena receiving the formatted path.
 * @param out_path non-null output receiving the formatted slice.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus path_from_chain(
    const FileTree* tree,
    const EntryChain* chain,
    bool absolute,
    Arena* scratch,
    ByteSlice* out_path
) {
    ByteSlice root = byte_buffer_slice(tree->root);
    u64 total = 0U;
    if (absolute) {
        total = root.len;
    }
    for (u32 step = 0U; step < chain->count; step += 1U) {
        total += 1U + ftree_entry(tree, chain->indices[step])->name_len;
    }
    void* raw = nullptr;
    TRY(arena_alloc(scratch, total + 1U, 1U, &raw));
    u8* target = raw;
    u64 offset = 0U;
    if (absolute) {
        core_memcpy(target, root.ptr, root.len);
        offset = root.len;
        if (offset > 0U && target[offset - 1U] == '/') {
            offset -= 1U;
        }
    }
    const u8* name_bytes = byte_buffer_data(tree->names);
    for (u32 step = 0U; step < chain->count; step += 1U) {
        const TreeEntry* entry = ftree_entry(tree, chain->indices[step]);
        if (absolute || step > 0U) {
            target[offset] = '/';
            offset += 1U;
        }
        core_memcpy(target + offset, name_bytes + entry->name_off, entry->name_len);
        offset += entry->name_len;
    }
    *out_path = slice_from_parts(target, offset);
    return STATUS_OK;
}

/**
 * builds the absolute filesystem path for the entry at index.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @param scratch non-null arena receiving the formatted path.
 * @param out_path non-null output receiving the absolute path slice.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_path(
    const FileTree* tree,
    u32 index,
    Arena* scratch,
    ByteSlice* out_path
) {
    assert(tree != nullptr);
    assert(index < ftree_count(tree));
    EntryChain chain = { 0 };
    TRY(chain_of(tree, index, &chain));
    return path_from_chain(tree, &chain, true, scratch, out_path);
}

/**
 * builds the root-relative path without a leading slash for the entry at index.
 *
 * @param tree non-null file tree handle to query.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @param scratch non-null arena receiving the formatted path.
 * @param out_path non-null output receiving the relative path slice.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_rel_path(
    const FileTree* tree,
    u32 index,
    Arena* scratch,
    ByteSlice* out_path
) {
    assert(tree != nullptr);
    assert(index < ftree_count(tree));
    EntryChain chain = { 0 };
    TRY(chain_of(tree, index, &chain));
    return path_from_chain(tree, &chain, false, scratch, out_path);
}

/**
 * compares two directory listing candidates, placing directories before files.
 *
 * @param context non-null sort context holding raw names and directory entries.
 * @param left first candidate entry index.
 * @param right second candidate entry index.
 * @return negative if left precedes right, zero if equal, or positive otherwise.
 */
static i32 candidate_compare(const SortContext* context, u32 left, u32 right) {
    const FsDirEntry* left_entry = &context->entries[left];
    const FsDirEntry* right_entry = &context->entries[right];
    if (left_entry->is_dir != right_entry->is_dir) {
        if (left_entry->is_dir) {
            return -1;
        }
        return 1;
    }
    return ftree_name_compare(
        slice_from_parts(context->names + left_entry->name_off, left_entry->name_len),
        slice_from_parts(context->names + right_entry->name_off, right_entry->name_len)
    );
}

/**
 * restores the max-heap invariant below start within candidates[0..end).
 *
 * @param context non-null sort context.
 * @param candidates mutable array of candidate indices.
 * @param start heap root index to sift downward.
 * @param end exclusive upper bound of the active heap.
 */
static void sift_down(const SortContext* context, u32* candidates, u64 start, u64 end) {
    u64 root = start;
    while (root * 2U + 1U < end) {
        u64 child = root * 2U + 1U;
        if (child + 1U < end) {
            if (candidate_compare(context, candidates[child], candidates[child + 1U]) < 0) {
                child += 1U;
            }
        }
        if (candidate_compare(context, candidates[root], candidates[child]) >= 0) {
            return;
        }
        u32 swap = candidates[root];
        candidates[root] = candidates[child];
        candidates[child] = swap;
        root = child;
    }
}

/**
 * sorts candidate indices in display order using heapsort.
 *
 * @param context non-null sort context.
 * @param candidates mutable array of candidate indices.
 * @param count number of elements in candidates.
 */
static void sort_candidates(const SortContext* context, u32* candidates, u64 count) {
    if (count < 2U) {
        return;
    }
    for (u64 start = count / 2U; start > 0U; start -= 1U) {
        sift_down(context, candidates, start - 1U, count);
    }
    for (u64 end = count; end > 1U; end -= 1U) {
        u32 swap = candidates[0];
        candidates[0] = candidates[end - 1U];
        candidates[end - 1U] = swap;
        sift_down(context, candidates, 0U, end - 1U);
    }
}

/**
 * releases every ignore rule set owned by chain.
 *
 * @param chain non-null ignore chain to clear.
 */
static void ignore_chain_destroy(IgnoreChain* chain) {
    for (u32 step = 0U; step < chain->count; step += 1U) {
        ignore_set_destroy(chain->sets[step]);
        chain->sets[step] = nullptr;
    }
    chain->count = 0U;
}

/**
 * loads the .gitignore file inside dir_path if it exists and fits the size cap.
 *
 * @param chain non-null ignore chain receiving the new level rule set.
 * @param scratch non-null arena used for filesystem calls.
 * @param dir_path absolute path of the directory being loaded.
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on allocation failure.
 */
static ExecStatus ignore_chain_load_level(IgnoreChain* chain, Arena* scratch, ByteSlice dir_path) {
    IgnoreSet* set = nullptr;
    TRY(ignore_set_create(chain->allocator, &set));
    chain->sets[chain->count] = set;
    chain->count += 1U;
    ByteSlice file = slice_empty();
    TRY(join_path(scratch, dir_path, SLICE_LIT(".gitignore"), &file));
    FileStat stat = { 0 };
    if (fs_stat_path(scratch, file, &stat) != STATUS_OK || !stat.is_reg) {
        return STATUS_OK;
    }
    if (stat.size > FTREE_GITIGNORE_MAX) {
        return STATUS_OK;
    }
    HeapBuf data = { 0 };
    heap_buf_init(&data);
    ExecStatus status = fs_read_file(scratch, file, &data);
    if (status == STATUS_OK) {
        status = ignore_set_parse(set, slice_from_parts(data.data, data.len));
    }
    heap_buf_destroy(&data);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    return STATUS_OK;
}

/**
 * loads ignore rule sets for the root and every directory along path_dirs.
 *
 * @param chain non-null ignore chain initialized with the owning allocator.
 * @param tree non-null file tree handle owning the directories.
 * @param path_dirs non-null ancestor chain from root down to the listed directory.
 * @param scratch non-null arena for temporary path joins and file reads.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus ignore_chain_load(
    IgnoreChain* chain,
    const FileTree* tree,
    const EntryChain* path_dirs,
    Arena* scratch
) {
    chain->allocator = tree->allocator;
    chain->count = 0U;
    ByteSlice current = ftree_root(tree);
    ExecStatus status = ignore_chain_load_level(chain, scratch, current);
    for (u32 step = 0U; step < path_dirs->count; step += 1U) {
        if (status != STATUS_OK) {
            break;
        }
        ByteSlice name = ftree_name(tree, ftree_entry(tree, path_dirs->indices[step]));
        status = join_path(scratch, current, name, &current);
        if (status == STATUS_OK) {
            status = ignore_chain_load_level(chain, scratch, current);
        }
    }
    return status;
}

/**
 * precomputes the slash-terminated relative prefix and per-level offsets for path_dirs.
 *
 * @param tree non-null file tree handle owning the entries.
 * @param path_dirs non-null ancestor directory chain.
 * @param scratch non-null arena receiving the prefix string.
 * @param out_prefix non-null output receiving the prefix descriptor.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus rel_prefix_make(
    const FileTree* tree,
    const EntryChain* path_dirs,
    Arena* scratch,
    RelPrefix* out_prefix
) {
    u64 total = 0U;
    for (u32 step = 0U; step < path_dirs->count; step += 1U) {
        total += 1U + ftree_entry(tree, path_dirs->indices[step])->name_len;
    }
    void* raw = nullptr;
    TRY(arena_alloc(scratch, total + 1U, 1U, &raw));
    u8* target = raw;
    const u8* name_bytes = byte_buffer_data(tree->names);
    u64 offset = 0U;
    out_prefix->starts[0] = 0U;
    for (u32 step = 0U; step < path_dirs->count; step += 1U) {
        const TreeEntry* entry = ftree_entry(tree, path_dirs->indices[step]);
        core_memcpy(target + offset, name_bytes + entry->name_off, entry->name_len);
        offset += entry->name_len;
        target[offset] = '/';
        offset += 1U;
        out_prefix->starts[step + 1U] = narrow_u32(offset);
    }
    out_prefix->prefix = slice_from_parts(target, offset);
    out_prefix->levels = path_dirs->count + 1U;
    return STATUS_OK;
}

/**
 * evaluates stacked ignore rule sets for one child entry name.
 *
 * @param query non-null ignore query holding rule sets, prefix, and scratch buffer.
 * @param name candidate entry basename.
 * @param is_dir true when the candidate entry is a directory.
 * @return true when the final matching ignore verdict excludes the entry.
 */
static bool entry_excluded(const IgnoreQuery* query, ByteSlice name, bool is_dir) {
    u64 prefix_len = query->rel->prefix.len;
    core_memcpy(query->buffer, query->rel->prefix.ptr, prefix_len);
    core_memcpy(query->buffer + prefix_len, name.ptr, name.len);
    u64 total = prefix_len + name.len;
    IgnoreVerdict verdict = IGNORE_UNSET;
    for (u32 level = 0U; level < query->chain->count; level += 1U) {
        const IgnoreSet* set = query->chain->sets[level];
        if (ignore_set_count(set) == 0U) {
            continue;
        }
        u32 start = query->rel->starts[level];
        ByteSlice relative = slice_from_parts(query->buffer + start, total - start);
        IgnoreVerdict matched = ignore_set_match(set, relative, is_dir);
        if (matched != IGNORE_UNSET) {
            verdict = matched;
        }
    }
    return verdict == IGNORE_EXCLUDED;
}

/**
 * reports whether an entry basename passes basic visibility rules.
 *
 * @param name entry basename slice.
 * @param show_all true to include dotfiles other than .git.
 * @return true when the entry may be listed.
 */
static bool name_listed(ByteSlice name, bool show_all) {
    if (name.len == 0U || name.len > FTREE_NAME_MAX) {
        return false;
    }
    if (slice_eq(name, SLICE_LIT(".git"))) {
        return false;
    }
    if (show_all) {
        return true;
    }
    return name.ptr[0] != '.';
}

/**
 * splices sorted candidate entries into tree at spec.insert_at.
 *
 * @param spec insertion parameters describing target tree, position, depth, and candidates.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus insert_entries(const InsertSpec* spec) {
    FileTree* tree = spec->tree;
    u32 have = ftree_count(tree);
    u32 room = FTREE_MAX_ENTRIES - have;
    u32 take = min_u32(spec->count, room);
    if (spec->count > 0U && take == 0U) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 prev_entries_len = byte_buffer_length(tree->entries);
    u64 prev_names_len = byte_buffer_length(tree->names);
    u64 added_bytes = static_cast(u64, take) * static_cast(u64, sizeof(TreeEntry));
    TRY(byte_buffer_resize(tree->entries, prev_entries_len + added_bytes));
    TreeEntry* entries = entries_mut(tree);
    if (spec->insert_at < have) {
        u64 tail_bytes =
            static_cast(u64, have - spec->insert_at) * static_cast(u64, sizeof(TreeEntry));
        core_memmove(entries + spec->insert_at + take, entries + spec->insert_at, tail_bytes);
    }
    for (u32 step = 0U; step < take; step += 1U) {
        const FsDirEntry* source = &spec->sort->entries[spec->candidates[step]];
        u64 name_off = byte_buffer_length(tree->names);
        ByteSlice name = slice_from_parts(spec->sort->names + source->name_off, source->name_len);
        ExecStatus status = byte_buffer_append(tree->names, name);
        if (status != STATUS_OK) {
            if (spec->insert_at < have) {
                u64 tail_bytes =
                    static_cast(u64, have - spec->insert_at) * static_cast(u64, sizeof(TreeEntry));
                core_memmove(
                    entries + spec->insert_at, entries + spec->insert_at + take, tail_bytes
                );
            }
            ExecStatus rollback_entries = byte_buffer_resize(tree->entries, prev_entries_len);
            ExecStatus rollback_names = byte_buffer_resize(tree->names, prev_names_len);
            static_cast(void, rollback_entries);
            static_cast(void, rollback_names);
            return status;
        }
        entries[spec->insert_at + step] = (TreeEntry){
            .name_off = narrow_u32(name_off),
            .name_len = source->name_len,
            .depth = spec->depth,
            .is_dir = source->is_dir,
            .expanded = false,
            .is_last = step + 1U == take,
        };
    }
    return STATUS_OK;
}

typedef struct {
    FileTree* tree;
    u32 parent;
    const HeapBuf* raw_names;
    const HeapBuf* raw_entries;
    const IgnoreChain* ignores;
    const RelPrefix* rel;
    Arena* scratch;
    bool show_all;
} FilterInsertSpec;

/**
 * filters, sorts, and splices a raw directory listing into spec->tree.
 *
 * @param spec parameters describing the raw listing, ignore chain, and insertion target.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus filter_and_insert(const FilterInsertSpec* spec) {
    u64 found = spec->raw_entries->len / static_cast(u64, sizeof(FsDirEntry));
    void* raw_cand = nullptr;
    TRY(arena_alloc(spec->scratch, found * 4U + 4U, 4U, &raw_cand));
    u32* candidates = raw_cand;
    void* raw_query = nullptr;
    TRY(arena_alloc(spec->scratch, spec->rel->prefix.len + FTREE_NAME_MAX + 1U, 1U, &raw_query));
    u8* query_buffer = raw_query;
    const FsDirEntry* listed =
        reinterpret_cast(const FsDirEntry*, reinterpret_cast(const void*, spec->raw_entries->data));
    IgnoreQuery query = { .chain = spec->ignores, .rel = spec->rel, .buffer = query_buffer };
    u32 candidate_count = 0U;
    for (u64 step = 0U; step < found; step += 1U) {
        ByteSlice name =
            slice_from_parts(spec->raw_names->data + listed[step].name_off, listed[step].name_len);
        if (!name_listed(name, spec->show_all)) {
            continue;
        }
        if (!spec->show_all && entry_excluded(&query, name, listed[step].is_dir)) {
            continue;
        }
        candidates[candidate_count] = narrow_u32(step);
        candidate_count += 1U;
    }
    SortContext sort = { .names = spec->raw_names->data, .entries = listed };
    sort_candidates(&sort, candidates, candidate_count);
    u32 insert_at = 0U;
    u16 depth = 0U;
    if (spec->parent != FTREE_NONE) {
        insert_at = spec->parent + 1U;
        depth = narrow_u16(static_cast(u32, ftree_entry(spec->tree, spec->parent)->depth) + 1U);
    }
    InsertSpec insert = {
        .tree = spec->tree,
        .insert_at = insert_at,
        .depth = depth,
        .sort = &sort,
        .candidates = candidates,
        .count = candidate_count,
    };
    return insert_entries(&insert);
}

/**
 * reads, filters, sorts, and splices the direct children of parent into tree.
 *
 * uses scoped HeapBuf bridges solely to invoke core/fs.h fs_list_dir.
 *
 * @param tree non-null file tree handle receiving the listed children.
 * @param scratch non-null scratch arena.
 * @param parent parent directory entry index, or FTREE_NONE for the root.
 * @param show_all true to include dotfiles and gitignored entries.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus list_children(FileTree* tree, Arena* scratch, u32 parent, bool show_all) {
    ArenaMark mark = arena_mark(scratch);
    HeapBuf names = { 0 };
    HeapBuf listing = { 0 };
    IgnoreChain ignores = { 0 };
    heap_buf_init(&names);
    heap_buf_init(&listing);
    EntryChain path_dirs = { 0 };
    ExecStatus status = STATUS_OK;
    if (parent != FTREE_NONE) {
        status = chain_of(tree, parent, &path_dirs);
    }
    ByteSlice dir_path = ftree_root(tree);
    if (status == STATUS_OK && parent != FTREE_NONE) {
        status = path_from_chain(tree, &path_dirs, true, scratch, &dir_path);
    }
    if (status == STATUS_OK) {
        status = fs_list_dir(scratch, dir_path, &names, &listing);
    }
    RelPrefix rel = { 0 };
    if (status == STATUS_OK) {
        status = rel_prefix_make(tree, &path_dirs, scratch, &rel);
    }
    if (status == STATUS_OK && !show_all) {
        status = ignore_chain_load(&ignores, tree, &path_dirs, scratch);
    }
    if (status == STATUS_OK) {
        FilterInsertSpec spec = {
            .tree = tree,
            .parent = parent,
            .raw_names = &names,
            .raw_entries = &listing,
            .ignores = &ignores,
            .rel = &rel,
            .scratch = scratch,
            .show_all = show_all,
        };
        status = filter_and_insert(&spec);
    }
    ignore_chain_destroy(&ignores);
    heap_buf_destroy(&names);
    heap_buf_destroy(&listing);
    arena_rewind(scratch, mark);
    return status;
}

/**
 * clears all visible entries, names, and cursor state while keeping the root path.
 *
 * @param tree non-null file tree handle to reset.
 */
static void clear_entries(FileTree* tree) {
    byte_buffer_clear(tree->entries);
    byte_buffer_clear(tree->names);
    tree->dead_names = 0U;
    tree->selected = 0U;
    tree->scroll_top = 0U;
}

/**
 * resolves root_path and validates that it refers to an existing directory.
 *
 * uses a scoped HeapBuf bridge solely to invoke fs_resolve_target_path.
 *
 * @param tree non-null file tree owning the allocator for out_root.
 * @param scratch non-null scratch arena for path resolution.
 * @param root_path candidate directory path.
 * @param out_root non-null output receiving a newly allocated ByteBuffer with the resolved path.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus resolve_root_buffer(
    const FileTree* tree,
    Arena* scratch,
    ByteSlice root_path,
    ByteBuffer** out_root
) {
    *out_root = nullptr;
    if (root_path.len == 0U) {
        return STATUS_ERR_INVALID;
    }
    HeapBuf resolved = { 0 };
    heap_buf_init(&resolved);
    ExecStatus status = fs_resolve_target_path(scratch, root_path, &resolved);
    ByteSlice resolved_slice = slice_from_parts(resolved.data, resolved.len);
    if (status == STATUS_OK) {
        FsKind kind = FS_KIND_NONE;
        status = fs_path_kind(scratch, resolved_slice, &kind);
        if (status == STATUS_OK && kind == FS_KIND_NONE) {
            status = STATUS_ERR_NOT_FOUND;
        } else if (status == STATUS_OK && kind != FS_KIND_DIR) {
            status = STATUS_ERR_INVALID;
        }
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(tree->allocator, resolved_slice.len, out_root);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(*out_root, resolved_slice);
        if (status != STATUS_OK) {
            byte_buffer_destroy(*out_root);
            *out_root = nullptr;
        }
    }
    heap_buf_destroy(&resolved);
    return status;
}

/**
 * loads root_path as the tree root with symlinks resolved and lists top-level entries.
 *
 * @param tree non-null file tree handle to update.
 * @param scratch non-null scratch arena for temporary paths and listings.
 * @param root_path directory path to load, absolute or relative.
 * @param show_all true to include dotfiles and gitignored entries.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_set_root(
    FileTree* tree,
    Arena* scratch,
    ByteSlice root_path,
    bool show_all
) {
    assert(tree != nullptr);
    ByteBuffer* next_root = nullptr;
    TRY(resolve_root_buffer(tree, scratch, root_path, &next_root));
    ByteBuffer* next_names = nullptr;
    ByteBuffer* next_entries = nullptr;
    ExecStatus status = byte_buffer_create(tree->allocator, 0U, &next_names);
    if (status == STATUS_OK) {
        status = byte_buffer_create(tree->allocator, 0U, &next_entries);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(next_entries);
        byte_buffer_destroy(next_names);
        byte_buffer_destroy(next_root);
        return status;
    }
    TreeSnapshot saved = {
        .root = tree->root,
        .names = tree->names,
        .entries = tree->entries,
        .dead_names = tree->dead_names,
        .selected = tree->selected,
        .scroll_top = tree->scroll_top,
    };
    tree->root = next_root;
    tree->names = next_names;
    tree->entries = next_entries;
    clear_entries(tree);
    status = list_children(tree, scratch, FTREE_NONE, show_all);
    if (status != STATUS_OK) {
        byte_buffer_destroy(tree->root);
        byte_buffer_destroy(tree->names);
        byte_buffer_destroy(tree->entries);
        tree->root = saved.root;
        tree->names = saved.names;
        tree->entries = saved.entries;
        tree->dead_names = saved.dead_names;
        tree->selected = saved.selected;
        tree->scroll_top = saved.scroll_top;
        return status;
    }
    byte_buffer_destroy(saved.root);
    byte_buffer_destroy(saved.names);
    byte_buffer_destroy(saved.entries);
    return STATUS_OK;
}

/**
 * expands the directory entry at index by splicing its sorted children inline.
 *
 * @param tree non-null file tree handle to update.
 * @param scratch non-null scratch arena for listing and ignore matching.
 * @param index valid entry index strictly less than ftree_count(tree).
 * @param show_all true to include dotfiles and gitignored entries.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_expand(FileTree* tree, Arena* scratch, u32 index, bool show_all) {
    assert(tree != nullptr);
    assert(index < ftree_count(tree));
    const TreeEntry* entry = ftree_entry(tree, index);
    if (!entry->is_dir || entry->expanded) {
        return STATUS_OK;
    }
    if (static_cast(u32, entry->depth) + 1U >= FTREE_MAX_DEPTH) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(list_children(tree, scratch, index, show_all));
    entries_mut(tree)[index].expanded = true;
    if (tree->selected > index) {
        u32 grown = ftree_subtree_end(tree, index) - index - 1U;
        tree->selected = narrow_u32(static_cast(u64, tree->selected) + grown);
    }
    return STATUS_OK;
}

/**
 * rebuilds the name table without dead bytes left behind by collapsed subtrees.
 *
 * @param tree non-null file tree handle to compact.
 */
static void compact_names(FileTree* tree) {
    ByteBuffer* fresh = nullptr;
    if (byte_buffer_create(tree->allocator, 0U, &fresh) != STATUS_OK) {
        return;
    }
    u32 count = ftree_count(tree);
    TreeEntry* entries = entries_mut(tree);
    const u8* old_names = byte_buffer_data(tree->names);
    for (u32 step = 0U; step < count; step += 1U) {
        u64 offset = byte_buffer_length(fresh);
        ByteSlice name =
            slice_from_parts(old_names + entries[step].name_off, entries[step].name_len);
        if (byte_buffer_append(fresh, name) != STATUS_OK) {
            byte_buffer_destroy(fresh);
            return;
        }
        entries[step].name_off = narrow_u32(offset);
    }
    byte_buffer_destroy(tree->names);
    tree->names = fresh;
    tree->dead_names = 0U;
}

/**
 * collapses the expanded directory entry at index, removing its descendants.
 *
 * @param tree non-null file tree handle to update.
 * @param index valid entry index strictly less than ftree_count(tree).
 */
void ftree_collapse(FileTree* tree, u32 index) {
    assert(tree != nullptr);
    assert(index < ftree_count(tree));
    TreeEntry* entries = entries_mut(tree);
    if (!entries[index].is_dir || !entries[index].expanded) {
        return;
    }
    u32 count = ftree_count(tree);
    u32 end = ftree_subtree_end(tree, index);
    u32 removed = end - index - 1U;
    for (u32 step = index + 1U; step < end; step += 1U) {
        tree->dead_names += entries[step].name_len;
    }
    u64 tail_bytes = static_cast(u64, count - end) * static_cast(u64, sizeof(TreeEntry));
    core_memmove(entries + index + 1U, entries + end, tail_bytes);
    u64 new_len = byte_buffer_length(tree->entries)
                  - static_cast(u64, removed) * static_cast(u64, sizeof(TreeEntry));
    ExecStatus shrink_status = byte_buffer_resize(tree->entries, new_len);
    static_cast(void, shrink_status);
    entries[index].expanded = false;
    if (tree->selected >= end) {
        tree->selected -= removed;
    } else if (tree->selected > index) {
        tree->selected = index;
    }
    if (tree->scroll_top >= end) {
        tree->scroll_top -= removed;
    } else if (tree->scroll_top > index) {
        tree->scroll_top = index;
    }
    if (tree->dead_names > FTREE_NAMES_COMPACT_MIN) {
        if (tree->dead_names > byte_buffer_length(tree->names) / 2U) {
            compact_names(tree);
        }
    }
}

/**
 * records the relative path of every currently expanded directory into out_paths.
 *
 * @param tree non-null file tree handle to snapshot.
 * @param scratch non-null scratch arena for temporary path formatting.
 * @param out_paths non-null byte buffer storing length-prefixed relative paths.
 * @return execution status; STATUS_OK on success or error status.
 */
static ExecStatus remember_expanded(const FileTree* tree, Arena* scratch, ByteBuffer* out_paths) {
    u32 count = ftree_count(tree);
    for (u32 step = 0U; step < count; step += 1U) {
        if (!ftree_entry(tree, step)->expanded) {
            continue;
        }
        ArenaMark mark = arena_mark(scratch);
        ByteSlice relative = slice_empty();
        ExecStatus status = ftree_rel_path(tree, step, scratch, &relative);
        if (status == STATUS_OK) {
            u32 length = narrow_u32(relative.len);
            const u8* len_bytes = reinterpret_cast(const u8*, &length);
            status = byte_buffer_append(
                out_paths, slice_from_parts(len_bytes, static_cast(u64, sizeof(length)))
            );
        }
        if (status == STATUS_OK) {
            status = byte_buffer_append(out_paths, relative);
        }
        arena_rewind(scratch, mark);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * tests whether relative appears in the length-prefixed path set.
 *
 * @param paths non-null byte buffer holding length-prefixed relative paths.
 * @param relative candidate relative path slice.
 * @return true when relative matches a recorded entry.
 */
static bool remembered(const ByteBuffer* paths, ByteSlice relative) {
    const u8* data = byte_buffer_data(paths);
    u64 total = byte_buffer_length(paths);
    u64 offset = 0U;
    while (offset + sizeof(u32) <= total) {
        u32 length = 0U;
        core_memcpy(&length, data + offset, static_cast(u64, sizeof(length)));
        offset += sizeof(u32);
        if (slice_eq(slice_from_parts(data + offset, length), relative)) {
            return true;
        }
        offset += length;
    }
    return false;
}

/**
 * re-expands directories matching the snapshot in expanded.
 *
 * @param tree non-null file tree handle being refreshed.
 * @param scratch non-null scratch arena.
 * @param expanded non-null snapshot of previously expanded relative paths.
 * @param show_all true to include dotfiles and gitignored entries.
 * @return execution status; STATUS_OK on success or STATUS_ERR_OOM on allocation failure.
 */
static ExecStatus restore_expanded(
    FileTree* tree,
    Arena* scratch,
    const ByteBuffer* expanded,
    bool show_all
) {
    ExecStatus status = STATUS_OK;
    for (u32 step = 0U; step < ftree_count(tree); step += 1U) {
        if (status != STATUS_OK) {
            break;
        }
        const TreeEntry* entry = ftree_entry(tree, step);
        if (!entry->is_dir || entry->expanded) {
            continue;
        }
        ArenaMark mark = arena_mark(scratch);
        ByteSlice relative = slice_empty();
        status = ftree_rel_path(tree, step, scratch, &relative);
        if (status == STATUS_OK && remembered(expanded, relative)) {
            ExecStatus expand_status = ftree_expand(tree, scratch, step, show_all);
            if (expand_status == STATUS_ERR_OOM) {
                status = expand_status;
            }
        }
        arena_rewind(scratch, mark);
    }
    return status;
}

/**
 * reloads the tree from disk while preserving expanded directories and selection by path.
 *
 * @param tree non-null file tree handle to refresh.
 * @param scratch non-null scratch arena for temporary snapshots and listings.
 * @param show_all true to include dotfiles and gitignored entries.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_refresh(FileTree* tree, Arena* scratch, bool show_all) {
    assert(tree != nullptr);
    if (!ftree_has_root(tree)) {
        return STATUS_ERR_INVALID;
    }
    ByteBuffer* expanded = nullptr;
    TRY(byte_buffer_create(tree->allocator, 0U, &expanded));
    ArenaMark mark = arena_mark(scratch);
    ByteSlice selected = slice_empty();
    u32 keep_selected = tree->selected;
    u32 keep_scroll = tree->scroll_top;
    bool had_selection = ftree_count(tree) > 0U;
    ExecStatus status = remember_expanded(tree, scratch, expanded);
    if (status == STATUS_OK && had_selection) {
        status = ftree_rel_path(tree, tree->selected, scratch, &selected);
    }
    if (status == STATUS_OK) {
        clear_entries(tree);
        status = list_children(tree, scratch, FTREE_NONE, show_all);
    }
    if (status == STATUS_OK) {
        status = restore_expanded(tree, scratch, expanded, show_all);
    }
    u32 count = ftree_count(tree);
    if (count == 0U) {
        tree->selected = 0U;
        tree->scroll_top = 0U;
    } else {
        tree->selected = min_u32(keep_selected, count - 1U);
        tree->scroll_top = min_u32(keep_scroll, count - 1U);
    }
    for (u32 step = 0U; step < count; step += 1U) {
        if (status != STATUS_OK || !had_selection) {
            break;
        }
        ArenaMark inner = arena_mark(scratch);
        ByteSlice relative = slice_empty();
        status = ftree_rel_path(tree, step, scratch, &relative);
        bool same = false;
        if (status == STATUS_OK) {
            same = slice_eq(relative, selected);
        }
        arena_rewind(scratch, inner);
        if (same) {
            tree->selected = step;
            break;
        }
    }
    byte_buffer_destroy(expanded);
    arena_rewind(scratch, mark);
    return status;
}

/**
 * finds the child entry matching component at depth within [start, end).
 *
 * @param tree non-null file tree handle to scan.
 * @param start inclusive starting entry index.
 * @param end exclusive ending entry index.
 * @param depth target entry depth.
 * @param component target entry basename.
 * @return matching entry index, or FTREE_NONE when absent.
 */
static u32 find_child(const FileTree* tree, u32 start, u32 end, u16 depth, ByteSlice component) {
    for (u32 step = start; step < end; step += 1U) {
        const TreeEntry* entry = ftree_entry(tree, step);
        if (entry->depth == depth && slice_eq(ftree_name(tree, entry), component)) {
            return step;
        }
    }
    return FTREE_NONE;
}

/**
 * expands ancestors of abs_path below the root and reports its resulting entry index.
 *
 * @param tree non-null file tree handle to search and expand.
 * @param scratch non-null scratch arena for intermediate listings.
 * @param abs_path absolute path below the tree root.
 * @param show_all true to include dotfiles and gitignored entries.
 * @param out_index non-null output receiving the revealed entry index.
 * @return execution status; STATUS_OK on success or error status.
 */
[[nodiscard]] ExecStatus ftree_reveal(
    FileTree* tree,
    Arena* scratch,
    ByteSlice abs_path,
    bool show_all,
    u32* out_index
) {
    assert(tree != nullptr);
    assert(out_index != nullptr);
    if (!ftree_has_root(tree)) {
        return STATUS_ERR_NOT_FOUND;
    }
    ByteSlice root = ftree_root(tree);
    bool root_is_slash = root.len == 1U;
    u64 skip = root.len + 1U;
    if (root_is_slash) {
        skip = 1U;
    }
    if (abs_path.len <= skip || !slice_starts_with(abs_path, root)) {
        return STATUS_ERR_NOT_FOUND;
    }
    if (!root_is_slash && abs_path.ptr[root.len] != '/') {
        return STATUS_ERR_NOT_FOUND;
    }
    ByteSlice relative = slice_drop(abs_path, skip);
    u32 start = 0U;
    u32 end = ftree_count(tree);
    u16 depth = 0U;
    u64 offset = 0U;
    while (offset < relative.len) {
        u64 stop = offset;
        while (stop < relative.len) {
            if (relative.ptr[stop] == '/') {
                break;
            }
            stop += 1U;
        }
        ByteSlice component = slice_sub(relative, offset, stop);
        bool is_last = stop >= relative.len;
        offset = stop + 1U;
        if (component.len == 0U) {
            continue;
        }
        if (depth >= FTREE_MAX_DEPTH) {
            return STATUS_ERR_OVERFLOW;
        }
        u32 found = find_child(tree, start, end, depth, component);
        if (found == FTREE_NONE) {
            return STATUS_ERR_NOT_FOUND;
        }
        if (is_last) {
            *out_index = found;
            return STATUS_OK;
        }
        if (!ftree_entry(tree, found)->is_dir) {
            return STATUS_ERR_NOT_FOUND;
        }
        TRY(ftree_expand(tree, scratch, found, show_all));
        start = found + 1U;
        end = ftree_subtree_end(tree, found);
        depth += 1U;
    }
    return STATUS_ERR_NOT_FOUND;
}
