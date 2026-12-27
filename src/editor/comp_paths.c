/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-27
 */
#include "editor/comp_paths.h"

#include "core/arena.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"

#include <stdint.h>

constexpr uint64_t PATH_ARENA_BLOCK = 1ULL << 14;

typedef struct {
    uint32_t key_len;
    uint32_t names_len;
    uint32_t entries_len;
} DirHeader;

bool comp_path_byte(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
           || (byte >= '0' && byte <= '9') || byte == '_' || byte == '.' || byte == '-'
           || byte == '/' || byte == '~' || byte == '+' || byte == '@' || byte == '%'
           || byte >= 0x80U;
}

bool comp_path_token(ByteSlice before, uint32_t* out_len, uint32_t* out_back) {
    uint64_t len = 0;
    while (len < before.len && comp_path_byte(before.ptr[before.len - len - 1U])) {
        len += 1U;
    }
    ByteSlice token = slice_drop(before, before.len - len);
    uint64_t last_slash = 0;
    bool has_slash = false;
    bool has_name_byte = false;
    for (uint64_t i = 0; i < token.len; i += 1U) {
        if (token.ptr[i] == '/') {
            has_slash = true;
            last_slash = i;
        } else {
            has_name_byte = true;
        }
    }
    bool comment_like = token.len >= 2U && token.ptr[0] == '/' && token.ptr[1] == '/';
    if (!has_slash || !has_name_byte || comment_like) {
        return false;
    }
    *out_len = (uint32_t)token.len;
    *out_back = (uint32_t)(token.len - last_slash - 1U);
    return true;
}

static ExecStatus cache_find(
    const CompState* comp,
    ByteSlice key,
    HeapBuf* names,
    HeapBuf* entries,
    bool* out_hit
) {
    *out_hit = false;
    uint64_t off = 0;
    while (off + sizeof(DirHeader) <= comp->dirs.len) {
        DirHeader head = { 0 };
        core_memcpy(&head, comp->dirs.data + off, (uint64_t)sizeof(head));
        const uint8_t* key_at = comp->dirs.data + off + sizeof(head);
        const uint8_t* names_at = key_at + head.key_len;
        const uint8_t* entries_at = names_at + head.names_len;
        if (slice_eq(slice_from_parts(key_at, head.key_len), key)) {
            ExecStatus st = heap_buf_append(names, names_at, head.names_len);
            if (st == STATUS_OK) {
                st = heap_buf_append(entries, entries_at, head.entries_len);
            }
            *out_hit = st == STATUS_OK;
            return st;
        }
        off += sizeof(head) + head.key_len + head.names_len + head.entries_len;
    }
    return STATUS_OK;
}

static ExecStatus cache_add(
    CompState* comp,
    ByteSlice key,
    const HeapBuf* names,
    const HeapBuf* entries
) {
    uint64_t need = sizeof(DirHeader) + key.len + names->len + entries->len;
    if (comp->dirs.len + need > COMP_DIR_CACHE_MAX) {
        return STATUS_OK;
    }
    DirHeader head = {
        .key_len = u32_from_u64(key.len),
        .names_len = u32_from_u64(names->len),
        .entries_len = u32_from_u64(entries->len),
    };
    ExecStatus st = heap_buf_append(&comp->dirs, &head, (uint64_t)sizeof(head));
    if (st == STATUS_OK && key.len > 0) {
        st = heap_buf_append(&comp->dirs, key.ptr, key.len);
    }
    if (st == STATUS_OK && names->len > 0) {
        st = heap_buf_append(&comp->dirs, names->data, names->len);
    }
    if (st == STATUS_OK && entries->len > 0) {
        st = heap_buf_append(&comp->dirs, entries->data, entries->len);
    }
    return st;
}

/* STATUS_ERR_NOT_FOUND when the directory cannot be listed. */
static ExecStatus list_cached(
    CompState* comp,
    Arena* scratch,
    ByteSlice path,
    HeapBuf* names,
    HeapBuf* entries
) {
    bool hit = false;
    ExecStatus st = cache_find(comp, path, names, entries, &hit);
    if (st != STATUS_OK || hit) {
        return st;
    }
    st = fs_list_dir(scratch, path, names, entries);
    if (st == STATUS_OK) {
        return cache_add(comp, path, names, entries);
    }
    return st == STATUS_ERR_OOM ? st : STATUS_ERR_NOT_FOUND;
}

static ByteSlice dir_of(ByteSlice file_path) {
    for (uint64_t i = file_path.len; i > 0; i -= 1U) {
        if (file_path.ptr[i - 1U] == '/') {
            return slice_take(file_path, i == 1U ? 1U : i - 1U);
        }
    }
    return slice_empty();
}

static ExecStatus join_dir(HeapBuf* out, ByteSlice base, ByteSlice rel) {
    out->len = 0;
    ExecStatus st = heap_buf_append(out, base.ptr, base.len);
    bool needs_slash = base.len > 0 && base.ptr[base.len - 1U] != '/';
    if (st == STATUS_OK && needs_slash) {
        st = heap_buf_append(out, "/", 1);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(out, rel.ptr, rel.len);
    }
    return st;
}

static ExecStatus list_token_dir(
    CompState* comp,
    Arena* scratch,
    ByteSlice dir_text,
    ByteSlice file_path,
    HeapBuf* names,
    HeapBuf* entries
) {
    HeapBuf path = { 0 };
    heap_buf_init(&path);
    ExecStatus st = STATUS_ERR_NOT_FOUND;
    if (dir_text.ptr[0] == '~') {
        st = fs_expand_home(dir_text, &path);
        if (st == STATUS_OK) {
            st = list_cached(comp, scratch, slice_from_parts(path.data, path.len), names, entries);
        } else if (st != STATUS_ERR_OOM) {
            st = STATUS_ERR_NOT_FOUND;
        }
    } else if (dir_text.ptr[0] == '/') {
        st = list_cached(comp, scratch, dir_text, names, entries);
    } else {
        ByteSlice base = dir_of(file_path);
        if (base.len > 0) {
            st = join_dir(&path, base, dir_text);
            if (st == STATUS_OK) {
                st = list_cached(
                    comp, scratch, slice_from_parts(path.data, path.len), names, entries
                );
            }
        }
        if (st == STATUS_ERR_NOT_FOUND) {
            st = list_cached(comp, scratch, dir_text, names, entries);
        }
    }
    heap_buf_destroy(&path);
    return st;
}

/* The slash of a directory is stored right after its name, so the name's offset spans both. */
static ExecStatus add_entry(
    CompState* comp,
    ByteSlice name,
    bool is_dir,
    uint32_t back,
    uint32_t* seq
) {
    CompItem item = { .back = back, .source = COMP_SRC_PATH, .seq = *seq };
    item.flags = (uint8_t)((is_dir ? COMP_FLAG_DIR : 0U)
                           | (name.len > 0 && name.ptr[0] == '.' ? COMP_FLAG_HIDDEN : 0U));
    ExecStatus st = comp_store(comp, name, &item.filter_off, &item.filter_len);
    if (st == STATUS_OK) {
        item.label_off = item.filter_off;
        item.label_len = item.filter_len;
        item.text_off = item.filter_off;
        item.text_len = item.filter_len;
        if (is_dir) {
            uint32_t slash_off = 0;
            uint32_t slash_len = 0;
            st = comp_store(comp, slice_from_cstr("/"), &slash_off, &slash_len);
            item.label_len += slash_len;
            item.text_len += slash_len;
        }
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&comp->items, &item, (uint64_t)sizeof(item));
        *seq += 1U;
    }
    return st;
}

[[nodiscard]] ExecStatus comp_paths_gather(
    CompState* comp,
    ByteSlice token,
    ByteSlice file_path,
    uint32_t back,
    uint32_t* seq
) {
    uint64_t dir_len = token.len - back;
    if (dir_len == 0) {
        return STATUS_OK;
    }
    Arena* scratch = nullptr;
    ExecStatus st = arena_create(PATH_ARENA_BLOCK, &scratch);
    if (st != STATUS_OK) {
        return st;
    }
    HeapBuf names = { 0 };
    HeapBuf entries = { 0 };
    heap_buf_init(&names);
    heap_buf_init(&entries);
    st = list_token_dir(comp, scratch, slice_take(token, dir_len), file_path, &names, &entries);
    if (st == STATUS_OK) {
        uint64_t count = min_u64(entries.len / (uint64_t)sizeof(FsDirEntry), COMP_PATH_ITEMS_MAX);
        const FsDirEntry* recs = (const FsDirEntry*)entries.data;
        for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
            ByteSlice name = slice_from_parts(names.data + recs[i].name_off, recs[i].name_len);
            st = add_entry(comp, name, recs[i].is_dir, back, seq);
        }
    } else if (st == STATUS_ERR_NOT_FOUND) {
        st = STATUS_OK;
    }
    heap_buf_destroy(&entries);
    heap_buf_destroy(&names);
    arena_destroy(scratch);
    return st;
}
