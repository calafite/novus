/*
 * author: Walter Linhares
 * created: 2026-12-03
 * modified: 2026-12-27
 */
#include "ui/file_tree.h"

#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "text/utf8.h"
#include "ui/gitignore.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t FTREE_GITIGNORE_MAX = 1ULL << 20;
constexpr uint64_t FTREE_NAMES_COMPACT_MIN = 1ULL << 16;
constexpr uint32_t FTREE_LEVELS = FTREE_MAX_DEPTH + 1U;

void ftree_init(FileTree* tree) {
    assert(tree != nullptr);
    *tree = (FileTree){ 0 };
    heap_buf_init(&tree->root);
    heap_buf_init(&tree->names);
    heap_buf_init(&tree->entries);
}

void ftree_destroy(FileTree* tree) {
    assert(tree != nullptr);
    heap_buf_destroy(&tree->root);
    heap_buf_destroy(&tree->names);
    heap_buf_destroy(&tree->entries);
}

bool ftree_has_root(const FileTree* tree) {
    return tree->root.len > 0;
}

ByteSlice ftree_root(const FileTree* tree) {
    return slice_from_parts(tree->root.data, tree->root.len);
}

uint32_t ftree_count(const FileTree* tree) {
    return u32_from_u64(tree->entries.len / (uint64_t)sizeof(TreeEntry));
}

static TreeEntry* entries_of(FileTree* tree) {
    return (TreeEntry*)(void*)tree->entries.data;
}

const TreeEntry* ftree_entry(const FileTree* tree, uint32_t idx) {
    assert(idx < ftree_count(tree));
    return (const TreeEntry*)(const void*)tree->entries.data + idx;
}

ByteSlice ftree_name(const FileTree* tree, const TreeEntry* entry) {
    return slice_from_parts(tree->names.data + entry->name_off, entry->name_len);
}

uint32_t ftree_parent(const FileTree* tree, uint32_t idx) {
    const TreeEntry* entries = (const TreeEntry*)(const void*)tree->entries.data;
    uint16_t depth = entries[idx].depth;
    if (depth == 0) {
        return FTREE_NONE;
    }
    uint32_t cur = idx;
    while (cur > 0) {
        cur -= 1U;
        if (entries[cur].depth < depth) {
            return cur;
        }
    }
    return FTREE_NONE;
}

uint32_t ftree_subtree_end(const FileTree* tree, uint32_t idx) {
    uint32_t count = ftree_count(tree);
    uint16_t depth = ftree_entry(tree, idx)->depth;
    uint32_t end = idx + 1U;
    while (end < count && ftree_entry(tree, end)->depth > depth) {
        end += 1U;
    }
    return end;
}

static uint8_t fold_ascii(uint8_t ch) {
    return ch >= 'A' && ch <= 'Z' ? u8_from_u32((uint32_t)ch + 32U) : ch;
}

static bool is_digit(uint8_t ch) {
    return ch >= '0' && ch <= '9';
}

static int32_t compare_bytes(ByteSlice a, ByteSlice b) {
    uint64_t common = min_u64(a.len, b.len);
    for (uint64_t i = 0; i < common; i += 1U) {
        if (a.ptr[i] != b.ptr[i]) {
            return a.ptr[i] < b.ptr[i] ? -1 : 1;
        }
    }
    if (a.len == b.len) {
        return 0;
    }
    return a.len < b.len ? -1 : 1;
}

static uint64_t digit_run_end(ByteSlice text, uint64_t from) {
    uint64_t end = from;
    while (end < text.len && is_digit(text.ptr[end])) {
        end += 1U;
    }
    return end;
}

static uint64_t skip_zeros(ByteSlice text, uint64_t from, uint64_t end) {
    while (from + 1U < end && text.ptr[from] == '0') {
        from += 1U;
    }
    return from;
}

int32_t ftree_name_compare(ByteSlice a, ByteSlice b) {
    uint64_t i = 0;
    uint64_t j = 0;
    int32_t zeros_tie = 0;
    while (i < a.len && j < b.len) {
        if (is_digit(a.ptr[i]) && is_digit(b.ptr[j])) {
            uint64_t a_end = digit_run_end(a, i);
            uint64_t b_end = digit_run_end(b, j);
            uint64_t a_sig = skip_zeros(a, i, a_end);
            uint64_t b_sig = skip_zeros(b, j, b_end);
            uint64_t a_len = a_end - a_sig;
            uint64_t b_len = b_end - b_sig;
            if (a_len != b_len) {
                return a_len < b_len ? -1 : 1;
            }
            int32_t cmp = compare_bytes(slice_sub(a, a_sig, a_end), slice_sub(b, b_sig, b_end));
            if (cmp != 0) {
                return cmp;
            }
            if (zeros_tie == 0 && (a_sig - i) != (b_sig - j)) {
                zeros_tie = (a_sig - i) < (b_sig - j) ? -1 : 1;
            }
            i = a_end;
            j = b_end;
            continue;
        }
        uint8_t ca = fold_ascii(a.ptr[i]);
        uint8_t cb = fold_ascii(b.ptr[j]);
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
        i += 1U;
        j += 1U;
    }
    if (i < a.len || j < b.len) {
        return i < a.len ? 1 : -1;
    }
    if (zeros_tie != 0) {
        return zeros_tie;
    }
    return compare_bytes(a, b);
}

bool ftree_name_is_plain(ByteSlice name) {
    if (name.len == 0 || name.len > FTREE_NAME_MAX) {
        return false;
    }
    if (slice_eq(name, slice_from_cstr(".")) || slice_eq(name, slice_from_cstr(".."))) {
        return false;
    }
    uint64_t pos = 0;
    while (pos < name.len) {
        TextToken tok = { 0 };
        if (!utf8_decode_next(name, pos, &tok) || tok.is_raw_byte) {
            return false;
        }
        uint32_t cp = tok.codepoint;
        if (cp < 0x20U || (cp >= 0x7FU && cp <= 0x9FU) || cp == '/') {
            return false;
        }
        pos += tok.byte_len;
    }
    return true;
}

static ExecStatus join_path(Arena* scratch, ByteSlice base, ByteSlice name, ByteSlice* out) {
    bool need_slash = base.len > 0 && base.ptr[base.len - 1U] != '/';
    uint64_t total = base.len + (need_slash ? 1U : 0U) + name.len;
    void* raw = nullptr;
    ExecStatus st = arena_alloc(scratch, total > 0 ? total : 1U, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* dst = raw;
    core_memcpy(dst, base.ptr, base.len);
    if (need_slash) {
        dst[base.len] = '/';
    }
    core_memcpy(dst + base.len + (need_slash ? 1U : 0U), name.ptr, name.len);
    *out = slice_from_parts(dst, total);
    return STATUS_OK;
}

typedef struct {
    uint32_t idx[FTREE_LEVELS];
    uint32_t count;
} Chain;

static ExecStatus chain_of(const FileTree* tree, uint32_t idx, Chain* out) {
    uint32_t rev[FTREE_LEVELS];
    uint32_t n = 0;
    uint32_t cur = idx;
    while (cur != FTREE_NONE) {
        if (n >= FTREE_LEVELS) {
            return STATUS_ERR_OVERFLOW;
        }
        rev[n] = cur;
        n += 1U;
        cur = ftree_parent(tree, cur);
    }
    out->count = n;
    for (uint32_t i = 0; i < n; i += 1U) {
        out->idx[i] = rev[n - 1U - i];
    }
    return STATUS_OK;
}

static ExecStatus path_from_chain(
    const FileTree* tree,
    const Chain* chain,
    bool absolute,
    Arena* scratch,
    ByteSlice* out
) {
    uint64_t total = absolute ? tree->root.len : 0;
    for (uint32_t i = 0; i < chain->count; i += 1U) {
        total += 1U + ftree_entry(tree, chain->idx[i])->name_len;
    }
    void* raw = nullptr;
    ExecStatus st = arena_alloc(scratch, total + 1U, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* dst = raw;
    uint64_t pos = 0;
    if (absolute) {
        core_memcpy(dst, tree->root.data, tree->root.len);
        pos = tree->root.len;
        if (pos > 0 && dst[pos - 1U] == '/') {
            pos -= 1U;
        }
    }
    for (uint32_t i = 0; i < chain->count; i += 1U) {
        const TreeEntry* entry = ftree_entry(tree, chain->idx[i]);
        if (absolute || i > 0) {
            dst[pos] = '/';
            pos += 1U;
        }
        core_memcpy(dst + pos, tree->names.data + entry->name_off, entry->name_len);
        pos += entry->name_len;
    }
    *out = slice_from_parts(dst, pos);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ftree_path(
    const FileTree* tree,
    uint32_t idx,
    Arena* scratch,
    ByteSlice* out
) {
    assert(idx < ftree_count(tree));
    Chain chain = { 0 };
    ExecStatus st = chain_of(tree, idx, &chain);
    if (st != STATUS_OK) {
        return st;
    }
    return path_from_chain(tree, &chain, true, scratch, out);
}

[[nodiscard]] ExecStatus ftree_rel_path(
    const FileTree* tree,
    uint32_t idx,
    Arena* scratch,
    ByteSlice* out
) {
    assert(idx < ftree_count(tree));
    Chain chain = { 0 };
    ExecStatus st = chain_of(tree, idx, &chain);
    if (st != STATUS_OK) {
        return st;
    }
    return path_from_chain(tree, &chain, false, scratch, out);
}

typedef struct {
    const uint8_t* names;
    const FsDirEntry* entries;
} SortCtx;

static int32_t candidate_compare(const SortCtx* ctx, uint32_t a, uint32_t b) {
    const FsDirEntry* ea = &ctx->entries[a];
    const FsDirEntry* eb = &ctx->entries[b];
    if (ea->is_dir != eb->is_dir) {
        return ea->is_dir ? -1 : 1;
    }
    return ftree_name_compare(
        slice_from_parts(ctx->names + ea->name_off, ea->name_len),
        slice_from_parts(ctx->names + eb->name_off, eb->name_len)
    );
}

static void sift_down(const SortCtx* ctx, uint32_t* cand, uint64_t start, uint64_t end) {
    uint64_t root = start;
    while (root * 2U + 1U < end) {
        uint64_t child = root * 2U + 1U;
        if (child + 1U < end && candidate_compare(ctx, cand[child], cand[child + 1U]) < 0) {
            child += 1U;
        }
        if (candidate_compare(ctx, cand[root], cand[child]) >= 0) {
            return;
        }
        uint32_t tmp = cand[root];
        cand[root] = cand[child];
        cand[child] = tmp;
        root = child;
    }
}

static void sort_candidates(const SortCtx* ctx, uint32_t* cand, uint64_t count) {
    if (count < 2U) {
        return;
    }
    for (uint64_t start = count / 2U; start > 0; start -= 1U) {
        sift_down(ctx, cand, start - 1U, count);
    }
    for (uint64_t end = count; end > 1U; end -= 1U) {
        uint32_t tmp = cand[0];
        cand[0] = cand[end - 1U];
        cand[end - 1U] = tmp;
        sift_down(ctx, cand, 0, end - 1U);
    }
}

typedef struct {
    IgnoreSet* sets[FTREE_LEVELS];
    uint32_t starts[FTREE_LEVELS];
    uint32_t count;
} IgnoreChain;

static void ignore_chain_destroy(IgnoreChain* chain) {
    for (uint32_t i = 0; i < chain->count; i += 1U) {
        ignore_set_destroy(chain->sets[i]);
        chain->sets[i] = nullptr;
    }
    chain->count = 0;
}

static ExecStatus ignore_chain_load_level(IgnoreChain* chain, Arena* scratch, ByteSlice dir_path) {
    IgnoreSet* set = nullptr;
    ExecStatus create_st = ignore_set_create(allocator_heap(), &set);
    if (create_st != STATUS_OK) {
        return create_st;
    }
    chain->sets[chain->count] = set;
    chain->count += 1U;
    ByteSlice file = slice_empty();
    ExecStatus st = join_path(scratch, dir_path, slice_from_cstr(".gitignore"), &file);
    if (st != STATUS_OK) {
        return st;
    }
    FileStat stat = { 0 };
    if (fs_stat_path(scratch, file, &stat) != STATUS_OK || !stat.is_reg
        || stat.size > FTREE_GITIGNORE_MAX) {
        return STATUS_OK;
    }
    HeapBuf data = { 0 };
    heap_buf_init(&data);
    st = fs_read_file(scratch, file, &data);
    if (st == STATUS_OK) {
        st = ignore_set_parse(set, slice_from_parts(data.data, data.len));
    }
    heap_buf_destroy(&data);
    return st == STATUS_ERR_OOM ? st : STATUS_OK;
}

static ExecStatus ignore_chain_load(
    IgnoreChain* chain,
    const FileTree* tree,
    const Chain* dirs,
    Arena* scratch
) {
    chain->count = 0;
    ByteSlice dir = ftree_root(tree);
    ExecStatus st = ignore_chain_load_level(chain, scratch, dir);
    for (uint32_t i = 0; st == STATUS_OK && i < dirs->count; i += 1U) {
        st = join_path(scratch, dir, ftree_name(tree, ftree_entry(tree, dirs->idx[i])), &dir);
        if (st == STATUS_OK) {
            st = ignore_chain_load_level(chain, scratch, dir);
        }
    }
    return st;
}

typedef struct {
    ByteSlice prefix;
    uint32_t starts[FTREE_LEVELS];
    uint32_t levels;
} RelPrefix;

static ExecStatus rel_prefix_make(
    const FileTree* tree,
    const Chain* dirs,
    Arena* scratch,
    RelPrefix* out
) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < dirs->count; i += 1U) {
        total += 1U + ftree_entry(tree, dirs->idx[i])->name_len;
    }
    void* raw = nullptr;
    ExecStatus st = arena_alloc(scratch, total + 1U, 1, &raw);
    if (st != STATUS_OK) {
        return st;
    }
    uint8_t* dst = raw;
    uint64_t pos = 0;
    out->starts[0] = 0;
    for (uint32_t i = 0; i < dirs->count; i += 1U) {
        const TreeEntry* entry = ftree_entry(tree, dirs->idx[i]);
        core_memcpy(dst + pos, tree->names.data + entry->name_off, entry->name_len);
        pos += entry->name_len;
        dst[pos] = '/';
        pos += 1U;
        out->starts[i + 1U] = u32_from_u64(pos);
    }
    out->prefix = slice_from_parts(dst, pos);
    out->levels = dirs->count + 1U;
    return STATUS_OK;
}

typedef struct {
    const IgnoreChain* chain;
    const RelPrefix* rel;
    uint8_t* buf;
} IgnoreQuery;

static bool entry_excluded(const IgnoreQuery* query, ByteSlice name, bool is_dir) {
    uint64_t prefix_len = query->rel->prefix.len;
    core_memcpy(query->buf, query->rel->prefix.ptr, prefix_len);
    core_memcpy(query->buf + prefix_len, name.ptr, name.len);
    uint64_t total = prefix_len + name.len;
    IgnoreVerdict verdict = IGNORE_UNSET;
    for (uint32_t level = 0; level < query->chain->count; level += 1U) {
        const IgnoreSet* set = query->chain->sets[level];
        if (ignore_set_count(set) == 0) {
            continue;
        }
        uint32_t start = query->rel->starts[level];
        ByteSlice rel = slice_from_parts(query->buf + start, total - start);
        IgnoreVerdict got = ignore_set_match(set, rel, is_dir);
        if (got != IGNORE_UNSET) {
            verdict = got;
        }
    }
    return verdict == IGNORE_EXCLUDED;
}

static bool name_listed(ByteSlice name, bool show_all) {
    if (name.len == 0 || name.len > FTREE_NAME_MAX) {
        return false;
    }
    if (slice_eq(name, slice_from_cstr(".git"))) {
        return false;
    }
    return show_all || name.ptr[0] != '.';
}

static ExecStatus insert_entries(
    FileTree* tree,
    uint32_t at,
    uint16_t depth,
    const SortCtx* ctx,
    const uint32_t* cand,
    uint32_t count
) {
    uint32_t have = ftree_count(tree);
    uint32_t room = FTREE_MAX_ENTRIES - have;
    uint32_t take = min_u32(count, room);
    if (count > 0 && take == 0) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = heap_buf_resize(
        &tree->entries, tree->entries.len + (uint64_t)take * (uint64_t)sizeof(TreeEntry)
    );
    if (st != STATUS_OK) {
        return st;
    }
    TreeEntry* entries = entries_of(tree);
    if (at < have) {
        core_memmove(
            entries + at + take, entries + at, (uint64_t)(have - at) * (uint64_t)sizeof(TreeEntry)
        );
    }
    for (uint32_t i = 0; i < take; i += 1U) {
        const FsDirEntry* src = &ctx->entries[cand[i]];
        uint64_t name_off = tree->names.len;
        st = heap_buf_append(&tree->names, ctx->names + src->name_off, src->name_len);
        if (st != STATUS_OK) {
            core_memmove(
                entries + at, entries + at + take,
                (uint64_t)(have - at) * (uint64_t)sizeof(TreeEntry)
            );
            tree->entries.len -= (uint64_t)take * (uint64_t)sizeof(TreeEntry);
            return st;
        }
        entries[at + i] = (TreeEntry){
            .name_off = u32_from_u64(name_off),
            .name_len = src->name_len,
            .depth = depth,
            .is_dir = src->is_dir,
            .expanded = false,
            .is_last = i + 1U == take,
        };
    }
    return STATUS_OK;
}

static ExecStatus list_children(FileTree* tree, Arena* scratch, uint32_t parent, bool show_all) {
    ArenaMark mark = arena_mark(scratch);
    HeapBuf names = { 0 };
    HeapBuf listing = { 0 };
    IgnoreChain ignores = { 0 };
    heap_buf_init(&names);
    heap_buf_init(&listing);
    Chain dirs = { 0 };
    ExecStatus st = STATUS_OK;
    if (parent != FTREE_NONE) {
        st = chain_of(tree, parent, &dirs);
    }
    ByteSlice dir_path = ftree_root(tree);
    if (st == STATUS_OK && parent != FTREE_NONE) {
        st = path_from_chain(tree, &dirs, true, scratch, &dir_path);
    }
    if (st == STATUS_OK) {
        st = fs_list_dir(scratch, dir_path, &names, &listing);
    }
    RelPrefix rel = { 0 };
    if (st == STATUS_OK) {
        st = rel_prefix_make(tree, &dirs, scratch, &rel);
    }
    if (st == STATUS_OK && !show_all) {
        st = ignore_chain_load(&ignores, tree, &dirs, scratch);
    }
    uint64_t found = listing.len / (uint64_t)sizeof(FsDirEntry);
    uint32_t* cand = nullptr;
    uint8_t* query_buf = nullptr;
    uint32_t cand_n = 0;
    if (st == STATUS_OK) {
        void* raw = nullptr;
        st = arena_alloc(scratch, found * 4U + 4U, 4, &raw);
        cand = raw;
    }
    if (st == STATUS_OK) {
        void* raw = nullptr;
        st = arena_alloc(scratch, rel.prefix.len + FTREE_NAME_MAX + 1U, 1, &raw);
        query_buf = raw;
    }
    if (st == STATUS_OK) {
        const FsDirEntry* ents = (const FsDirEntry*)(const void*)listing.data;
        IgnoreQuery query = { .chain = &ignores, .rel = &rel, .buf = query_buf };
        for (uint64_t i = 0; i < found; i += 1U) {
            ByteSlice name = slice_from_parts(names.data + ents[i].name_off, ents[i].name_len);
            if (!name_listed(name, show_all)) {
                continue;
            }
            if (!show_all && entry_excluded(&query, name, ents[i].is_dir)) {
                continue;
            }
            cand[cand_n] = u32_from_u64(i);
            cand_n += 1U;
        }
        SortCtx ctx = { .names = names.data, .entries = ents };
        sort_candidates(&ctx, cand, cand_n);
        uint32_t at = parent == FTREE_NONE ? 0U : parent + 1U;
        uint16_t depth = 0;
        if (parent != FTREE_NONE) {
            depth = u16_from_u32((uint32_t)ftree_entry(tree, parent)->depth + 1U);
        }
        st = insert_entries(tree, at, depth, &ctx, cand, cand_n);
    }
    ignore_chain_destroy(&ignores);
    heap_buf_destroy(&names);
    heap_buf_destroy(&listing);
    arena_rewind(scratch, mark);
    return st;
}

static void clear_entries(FileTree* tree) {
    tree->entries.len = 0;
    tree->names.len = 0;
    tree->dead_names = 0;
    tree->selected = 0;
    tree->scroll_top = 0;
}

[[nodiscard]] ExecStatus ftree_set_root(
    FileTree* tree,
    Arena* scratch,
    ByteSlice dir,
    bool show_all
) {
    assert(tree != nullptr);
    if (dir.len == 0) {
        return STATUS_ERR_INVALID;
    }
    HeapBuf real = { 0 };
    heap_buf_init(&real);
    ExecStatus st = fs_resolve_target_path(scratch, dir, &real);
    if (st == STATUS_OK) {
        FsKind kind = FS_KIND_NONE;
        st = fs_path_kind(scratch, slice_from_parts(real.data, real.len), &kind);
        if (st == STATUS_OK && kind == FS_KIND_NONE) {
            st = STATUS_ERR_NOT_FOUND;
        } else if (st == STATUS_OK && kind != FS_KIND_DIR) {
            st = STATUS_ERR_INVALID;
        }
    }
    if (st != STATUS_OK) {
        heap_buf_destroy(&real);
        return st;
    }
    HeapBuf old_root = tree->root;
    tree->root = real;
    HeapBuf saved_names = tree->names;
    HeapBuf saved_entries = tree->entries;
    heap_buf_init(&tree->names);
    heap_buf_init(&tree->entries);
    uint32_t saved_selected = tree->selected;
    uint32_t saved_scroll = tree->scroll_top;
    uint64_t saved_dead = tree->dead_names;
    clear_entries(tree);
    st = list_children(tree, scratch, FTREE_NONE, show_all);
    if (st != STATUS_OK) {
        heap_buf_destroy(&tree->root);
        heap_buf_destroy(&tree->names);
        heap_buf_destroy(&tree->entries);
        tree->root = old_root;
        tree->names = saved_names;
        tree->entries = saved_entries;
        tree->selected = saved_selected;
        tree->scroll_top = saved_scroll;
        tree->dead_names = saved_dead;
        return st;
    }
    heap_buf_destroy(&old_root);
    heap_buf_destroy(&saved_names);
    heap_buf_destroy(&saved_entries);
    return STATUS_OK;
}

[[nodiscard]] ExecStatus ftree_expand(FileTree* tree, Arena* scratch, uint32_t idx, bool show_all) {
    assert(idx < ftree_count(tree));
    const TreeEntry* entry = ftree_entry(tree, idx);
    if (!entry->is_dir || entry->expanded) {
        return STATUS_OK;
    }
    if ((uint32_t)entry->depth + 1U >= FTREE_MAX_DEPTH) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = list_children(tree, scratch, idx, show_all);
    if (st != STATUS_OK) {
        return st;
    }
    entries_of(tree)[idx].expanded = true;
    if (tree->selected > idx) {
        uint32_t grown = ftree_subtree_end(tree, idx) - idx - 1U;
        tree->selected = u32_from_u64((uint64_t)tree->selected + grown);
    }
    return STATUS_OK;
}

static void compact_names(FileTree* tree) {
    HeapBuf fresh = { 0 };
    heap_buf_init(&fresh);
    uint32_t count = ftree_count(tree);
    TreeEntry* entries = entries_of(tree);
    for (uint32_t i = 0; i < count; i += 1U) {
        uint64_t off = fresh.len;
        if (heap_buf_append(&fresh, tree->names.data + entries[i].name_off, entries[i].name_len)
            != STATUS_OK) {
            heap_buf_destroy(&fresh);
            return;
        }
        entries[i].name_off = u32_from_u64(off);
    }
    heap_buf_destroy(&tree->names);
    tree->names = fresh;
    tree->dead_names = 0;
}

void ftree_collapse(FileTree* tree, uint32_t idx) {
    assert(idx < ftree_count(tree));
    TreeEntry* entries = entries_of(tree);
    if (!entries[idx].is_dir || !entries[idx].expanded) {
        return;
    }
    uint32_t count = ftree_count(tree);
    uint32_t end = ftree_subtree_end(tree, idx);
    uint32_t removed = end - idx - 1U;
    for (uint32_t i = idx + 1U; i < end; i += 1U) {
        tree->dead_names += entries[i].name_len;
    }
    core_memmove(
        entries + idx + 1U, entries + end, (uint64_t)(count - end) * (uint64_t)sizeof(TreeEntry)
    );
    tree->entries.len -= (uint64_t)removed * (uint64_t)sizeof(TreeEntry);
    entries[idx].expanded = false;
    if (tree->selected >= end) {
        tree->selected -= removed;
    } else if (tree->selected > idx) {
        tree->selected = idx;
    }
    if (tree->scroll_top >= end) {
        tree->scroll_top -= removed;
    } else if (tree->scroll_top > idx) {
        tree->scroll_top = idx;
    }
    if (tree->dead_names > FTREE_NAMES_COMPACT_MIN && tree->dead_names > tree->names.len / 2U) {
        compact_names(tree);
    }
}

static ExecStatus remember_expanded(const FileTree* tree, Arena* scratch, HeapBuf* out) {
    uint32_t count = ftree_count(tree);
    for (uint32_t i = 0; i < count; i += 1U) {
        if (!ftree_entry(tree, i)->expanded) {
            continue;
        }
        ArenaMark mark = arena_mark(scratch);
        ByteSlice rel = slice_empty();
        ExecStatus st = ftree_rel_path(tree, i, scratch, &rel);
        if (st == STATUS_OK) {
            uint32_t len = u32_from_u64(rel.len);
            st = heap_buf_append(out, &len, (uint64_t)sizeof(len));
        }
        if (st == STATUS_OK) {
            st = heap_buf_append(out, rel.ptr, rel.len);
        }
        arena_rewind(scratch, mark);
        if (st != STATUS_OK) {
            return st;
        }
    }
    return STATUS_OK;
}

static bool remembered(const HeapBuf* set, ByteSlice rel) {
    uint64_t pos = 0;
    while (pos + sizeof(uint32_t) <= set->len) {
        uint32_t len = 0;
        core_memcpy(&len, set->data + pos, (uint64_t)sizeof(len));
        pos += sizeof(uint32_t);
        if (slice_eq(slice_from_parts(set->data + pos, len), rel)) {
            return true;
        }
        pos += len;
    }
    return false;
}

[[nodiscard]] ExecStatus ftree_refresh(FileTree* tree, Arena* scratch, bool show_all) {
    assert(tree != nullptr);
    if (!ftree_has_root(tree)) {
        return STATUS_ERR_INVALID;
    }
    HeapBuf expanded = { 0 };
    heap_buf_init(&expanded);
    ArenaMark mark = arena_mark(scratch);
    ByteSlice selected = slice_empty();
    uint32_t keep_selected = tree->selected;
    uint32_t keep_scroll = tree->scroll_top;
    bool had_selection = ftree_count(tree) > 0;
    ExecStatus st = remember_expanded(tree, scratch, &expanded);
    if (st == STATUS_OK && had_selection) {
        st = ftree_rel_path(tree, tree->selected, scratch, &selected);
    }
    if (st == STATUS_OK) {
        clear_entries(tree);
        st = list_children(tree, scratch, FTREE_NONE, show_all);
    }
    for (uint32_t i = 0; st == STATUS_OK && i < ftree_count(tree); i += 1U) {
        const TreeEntry* entry = ftree_entry(tree, i);
        if (!entry->is_dir || entry->expanded) {
            continue;
        }
        ArenaMark inner = arena_mark(scratch);
        ByteSlice rel = slice_empty();
        st = ftree_rel_path(tree, i, scratch, &rel);
        if (st == STATUS_OK && remembered(&expanded, rel)) {
            ExecStatus ex = ftree_expand(tree, scratch, i, show_all);
            st = ex == STATUS_ERR_OOM ? ex : STATUS_OK;
        }
        arena_rewind(scratch, inner);
    }
    uint32_t count = ftree_count(tree);
    tree->selected = count == 0 ? 0U : min_u32(keep_selected, count - 1U);
    tree->scroll_top = count == 0 ? 0U : min_u32(keep_scroll, count - 1U);
    for (uint32_t i = 0; st == STATUS_OK && had_selection && i < count; i += 1U) {
        ArenaMark inner = arena_mark(scratch);
        ByteSlice rel = slice_empty();
        st = ftree_rel_path(tree, i, scratch, &rel);
        bool same = st == STATUS_OK && slice_eq(rel, selected);
        arena_rewind(scratch, inner);
        if (same) {
            tree->selected = i;
            break;
        }
    }
    heap_buf_destroy(&expanded);
    arena_rewind(scratch, mark);
    return st;
}

[[nodiscard]] ExecStatus ftree_reveal(
    FileTree* tree,
    Arena* scratch,
    ByteSlice abs_path,
    bool show_all,
    uint32_t* out_idx
) {
    assert(tree != nullptr);
    assert(out_idx != nullptr);
    ByteSlice root = ftree_root(tree);
    bool root_is_slash = root.len == 1U;
    uint64_t skip = root_is_slash ? 1U : root.len + 1U;
    if (!ftree_has_root(tree) || abs_path.len <= skip || !slice_starts_with(abs_path, root)
        || (!root_is_slash && abs_path.ptr[root.len] != '/')) {
        return STATUS_ERR_NOT_FOUND;
    }
    ByteSlice rel = slice_drop(abs_path, skip);
    uint32_t start = 0;
    uint32_t end = ftree_count(tree);
    uint16_t depth = 0;
    uint64_t pos = 0;
    while (pos < rel.len) {
        uint64_t stop = pos;
        while (stop < rel.len && rel.ptr[stop] != '/') {
            stop += 1U;
        }
        ByteSlice comp = slice_sub(rel, pos, stop);
        bool last = stop >= rel.len;
        pos = stop + 1U;
        if (comp.len == 0) {
            continue;
        }
        if (depth >= FTREE_MAX_DEPTH) {
            return STATUS_ERR_OVERFLOW;
        }
        uint32_t found = FTREE_NONE;
        for (uint32_t i = start; i < end && found == FTREE_NONE; i += 1U) {
            const TreeEntry* entry = ftree_entry(tree, i);
            if (entry->depth == depth && slice_eq(ftree_name(tree, entry), comp)) {
                found = i;
            }
        }
        if (found == FTREE_NONE) {
            return STATUS_ERR_NOT_FOUND;
        }
        if (last) {
            *out_idx = found;
            return STATUS_OK;
        }
        if (!ftree_entry(tree, found)->is_dir) {
            return STATUS_ERR_NOT_FOUND;
        }
        ExecStatus st = ftree_expand(tree, scratch, found, show_all);
        if (st != STATUS_OK) {
            return st;
        }
        start = found + 1U;
        end = ftree_subtree_end(tree, found);
        depth += 1U;
    }
    return STATUS_ERR_NOT_FOUND;
}
