/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-28
 */
#include "editor/comp_paths.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/comp_types.h"

#include <assert.h>

constexpr u64 PATH_ARENA_BLOCK = 1ULL << 14;

typedef struct {
    u32 key_len;
    u32 names_len;
    u32 entries_len;
} DirHeader;

typedef struct {
    ByteBuffer* names;
    ByteBuffer* entries;
} DirListing;

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * reports whether a byte can appear in a path completion token.
 *
 * @param byte raw byte to classify.
 * @return true when byte is a valid path character.
 */
[[nodiscard]] bool comp_path_byte(u8 byte) {
    const bool is_lower = byte >= 'a' && byte <= 'z';
    const bool is_upper = byte >= 'A' && byte <= 'Z';
    const bool is_digit = byte >= '0' && byte <= '9';
    if (is_lower || is_upper) {
        return true;
    }
    if (is_digit || byte >= 0x80U) {
        return true;
    }
    switch (byte) {
    case '_':
    case '.':
    case '-':
    case '/':
    case '~':
    case '+':
    case '@':
    case '%':
        return true;
    default:
        return false;
    }
}

/**
 * recognizes a path in the bytes before the cursor as the trailing run of path
 * characters containing a slash and not starting with two slashes.
 *
 * @param before text preceding the cursor.
 * @param out_len destination for total token length, must not be null.
 * @param out_back destination for trailing component length, must not be null.
 * @return true when a valid path token is found.
 */
[[nodiscard]] bool comp_path_token(ByteSlice before, u32* out_len, u32* out_back) {
    assert(out_len != nullptr);
    assert(out_back != nullptr);

    u64 length = 0;
    while (length < before.len && comp_path_byte(before.ptr[before.len - length - 1U])) {
        length += 1U;
    }
    ByteSlice token = slice_drop(before, before.len - length);
    u64 last_slash = 0;
    bool has_slash = false;
    bool has_name_byte = false;
    for (u64 index = 0; index < token.len; index += 1U) {
        if (token.ptr[index] == '/') {
            has_slash = true;
            last_slash = index;
        } else {
            has_name_byte = true;
        }
    }
    const bool double_slash = token.len >= 2U && token.ptr[0] == '/';
    const bool comment_like = double_slash && token.ptr[1] == '/';
    if (!has_slash || !has_name_byte) {
        return false;
    }
    if (comment_like) {
        return false;
    }
    *out_len = u32_from_u64(token.len);
    *out_back = u32_from_u64(token.len - last_slash - 1U);
    return true;
}

/**
 * looks up a cached directory listing by key and copies its data into out.
 *
 * @param comp completion state holding the directory cache.
 * @param key directory path cache key.
 * @param listing destination buffers receiving cached names and entries.
 * @param out_hit destination flag set true when a cache entry matched.
 * @return success or out-of-memory while copying cached data.
 */
[[nodiscard]] static ExecStatus cache_find(
    const CompState* comp,
    ByteSlice key,
    DirListing listing,
    bool* out_hit
) {
    *out_hit = false;
    const u64 dirs_len = byte_buffer_length(comp->dirs);
    const u8* dirs_data = byte_buffer_data(comp->dirs);
    u64 offset = 0;
    while (offset + sizeof(DirHeader) <= dirs_len) {
        DirHeader head = { 0 };
        core_memcpy(&head, dirs_data + offset, static_cast(u64, sizeof(head)));
        const u8* key_at = dirs_data + offset + sizeof(head);
        const u8* names_at = key_at + head.key_len;
        const u8* entries_at = names_at + head.names_len;
        if (slice_eq(slice_from_parts(key_at, head.key_len), key)) {
            ExecStatus status = STATUS_OK;
            if (head.names_len > 0) {
                status =
                    byte_buffer_append(listing.names, slice_from_parts(names_at, head.names_len));
            }
            if (status == STATUS_OK && head.entries_len > 0) {
                status = byte_buffer_append(
                    listing.entries, slice_from_parts(entries_at, head.entries_len)
                );
            }
            *out_hit = status == STATUS_OK;
            return status;
        }
        offset += sizeof(head) + head.key_len + head.names_len + head.entries_len;
    }
    return STATUS_OK;
}

/**
 * appends a directory listing record to the cache when within the size limit.
 *
 * @param comp completion state owning the directory cache.
 * @param key directory path cache key.
 * @param listing directory names and entry records to cache.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus cache_add(CompState* comp, ByteSlice key, DirListing listing) {
    const u64 names_len = byte_buffer_length(listing.names);
    const u64 entries_len = byte_buffer_length(listing.entries);
    const u64 need = sizeof(DirHeader) + key.len + names_len + entries_len;
    if (byte_buffer_length(comp->dirs) + need > COMP_DIR_CACHE_MAX) {
        return STATUS_OK;
    }
    TRY(ensure_buf(&comp->dirs, comp->allocator));
    const DirHeader head = {
        .key_len = u32_from_u64(key.len),
        .names_len = u32_from_u64(names_len),
        .entries_len = u32_from_u64(entries_len),
    };
    ExecStatus status = byte_buffer_append(
        comp->dirs, slice_from_parts(reinterpret_cast(const u8*, &head), sizeof(head))
    );
    if (status == STATUS_OK && key.len > 0) {
        status = byte_buffer_append(comp->dirs, key);
    }
    if (status == STATUS_OK && names_len > 0) {
        status = byte_buffer_append(comp->dirs, byte_buffer_slice(listing.names));
    }
    if (status == STATUS_OK && entries_len > 0) {
        status = byte_buffer_append(comp->dirs, byte_buffer_slice(listing.entries));
    }
    return status;
}

/**
 * lists a directory using the cache, returning not-found when listing fails
 * for any reason other than out-of-memory.
 *
 * @param comp completion state owning the directory cache.
 * @param scratch temporary arena for filesystem listing.
 * @param path directory path to list.
 * @param listing destination buffers receiving names and entry records.
 * @return success, not-found, or out-of-memory.
 */
[[nodiscard]] static ExecStatus list_cached(
    CompState* comp,
    Arena* scratch,
    ByteSlice path,
    DirListing listing
) {
    bool hit = false;
    ExecStatus status = cache_find(comp, path, listing, &hit);
    if (status != STATUS_OK || hit) {
        return status;
    }
    ByteBuffer* tmp_names = nullptr;
    ByteBuffer* tmp_entries = nullptr;
    TRY(byte_buffer_create(comp->allocator, 0, &tmp_names));
    status = byte_buffer_create(comp->allocator, 0, &tmp_entries);
    if (status == STATUS_OK) {
        status = fs_list_dir(scratch, path, tmp_names, tmp_entries);
    }
    if (status == STATUS_OK) {
        byte_buffer_clear(listing.names);
        byte_buffer_clear(listing.entries);
        status = byte_buffer_append(listing.names, byte_buffer_slice(tmp_names));
        if (status == STATUS_OK) {
            status = byte_buffer_append(listing.entries, byte_buffer_slice(tmp_entries));
        }
    }
    byte_buffer_destroy(tmp_entries);
    byte_buffer_destroy(tmp_names);
    if (status == STATUS_OK) {
        return cache_add(comp, path, listing);
    }
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    return STATUS_ERR_NOT_FOUND;
}

/**
 * returns the parent directory slice of a file path, or empty if none exists.
 *
 * @param file_path file path slice to split.
 * @return directory portion excluding the trailing slash unless at root.
 */
[[nodiscard]] static ByteSlice dir_of(ByteSlice file_path) {
    for (u64 index = file_path.len; index > 0; index -= 1U) {
        if (file_path.ptr[index - 1U] == '/') {
            if (index == 1U) {
                return slice_take(file_path, 1U);
            }
            return slice_take(file_path, index - 1U);
        }
    }
    return slice_empty();
}

/**
 * joins a base directory and relative path into out, inserting a slash when
 * needed.
 *
 * @param out destination buffer cleared before writing.
 * @param base base directory slice.
 * @param rel relative path slice.
 * @return success or out-of-memory.
 */
[[nodiscard]] static ExecStatus join_dir(ByteBuffer* out, ByteSlice base, ByteSlice rel) {
    byte_buffer_clear(out);
    ExecStatus status = byte_buffer_append(out, base);
    const bool needs_slash = base.len > 0 && base.ptr[base.len - 1U] != '/';
    if (status == STATUS_OK && needs_slash) {
        status = byte_buffer_append(out, SLICE_LIT("/"));
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(out, rel);
    }
    return status;
}

/**
 * resolves and lists the directory named by dir_text using home expansion,
 * absolute lookup, file-relative lookup, and working-directory fallback.
 *
 * @param comp completion state owning the directory cache.
 * @param scratch temporary arena for filesystem listing.
 * @param dir_text directory prefix extracted from the path token.
 * @param file_path path of the active file for relative resolution.
 * @param listing destination buffers receiving names and entry records.
 * @return success, not-found, or out-of-memory.
 */
[[nodiscard]] static ExecStatus list_token_dir(
    CompState* comp,
    Arena* scratch,
    ByteSlice dir_text,
    ByteSlice file_path,
    DirListing listing
) {
    ByteBuffer* path = nullptr;
    TRY(byte_buffer_create(comp->allocator, 0, &path));
    ExecStatus status = STATUS_ERR_NOT_FOUND;
    if (dir_text.ptr[0] == '~') {
        ByteBuffer* tmp_home = nullptr;
        status = byte_buffer_create(comp->allocator, 0, &tmp_home);
        if (status == STATUS_OK) {
            status = fs_expand_home(dir_text, tmp_home);
        }
        if (status == STATUS_OK) {
            status = byte_buffer_append(path, byte_buffer_slice(tmp_home));
        }
        byte_buffer_destroy(tmp_home);
        if (status == STATUS_OK) {
            status = list_cached(comp, scratch, byte_buffer_slice(path), listing);
        } else if (status != STATUS_ERR_OOM) {
            status = STATUS_ERR_NOT_FOUND;
        }
    } else if (dir_text.ptr[0] == '/') {
        status = list_cached(comp, scratch, dir_text, listing);
    } else {
        ByteSlice base = dir_of(file_path);
        if (base.len > 0) {
            status = join_dir(path, base, dir_text);
            if (status == STATUS_OK) {
                status = list_cached(comp, scratch, byte_buffer_slice(path), listing);
            }
        }
        if (status == STATUS_ERR_NOT_FOUND) {
            status = list_cached(comp, scratch, dir_text, listing);
        }
    }
    byte_buffer_destroy(path);
    return status;
}

/**
 * appends one directory entry as a completion item. a directory's trailing
 * slash is stored directly after its name so the offset spans both.
 *
 * @param comp completion state receiving the new item and strings.
 * @param name entry base name slice.
 * @param is_dir true when the entry represents a directory.
 * @param back byte count before the cursor replaced by the item.
 * @param seq sequence counter incremented after appending the item.
 * @return success, overflow, or out-of-memory.
 */
[[nodiscard]] static ExecStatus add_entry(
    CompState* comp,
    ByteSlice name,
    bool is_dir,
    u32 back,
    u32* seq
) {
    CompItem item = { .back = back, .source = COMP_SRC_PATH, .seq = *seq };
    u8 flags = 0;
    if (is_dir) {
        flags = static_cast(u8, flags | COMP_FLAG_DIR);
    }
    if (name.len > 0 && name.ptr[0] == '.') {
        flags = static_cast(u8, flags | COMP_FLAG_HIDDEN);
    }
    item.flags = flags;
    ExecStatus status = comp_store(comp, name, &item.filter_off, &item.filter_len);
    if (status == STATUS_OK) {
        item.label_off = item.filter_off;
        item.label_len = item.filter_len;
        item.text_off = item.filter_off;
        item.text_len = item.filter_len;
        if (is_dir) {
            u32 slash_off = 0;
            u32 slash_len = 0;
            status = comp_store(comp, slice_from_cstr("/"), &slash_off, &slash_len);
            item.label_len += slash_len;
            item.text_len += slash_len;
        }
    }
    if (status == STATUS_OK) {
        status = ensure_buf(&comp->items, comp->allocator);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(
            comp->items, slice_from_parts(reinterpret_cast(const u8*, &item), sizeof(item))
        );
        *seq += 1U;
    }
    return status;
}

/**
 * appends entries of the directory named by a path token as completion items
 * replacing back bytes before the cursor.
 *
 * @param comp completion state receiving candidates and cache entries.
 * @param token recognized path token before the cursor.
 * @param file_path path of the current file for relative resolution.
 * @param back byte count of the trailing path component being replaced.
 * @param seq monotonic sequence counter incremented per added item.
 * @return success, or out-of-memory if caching or appending fails.
 */
[[nodiscard]] ExecStatus comp_paths_gather(
    CompState* comp,
    ByteSlice token,
    ByteSlice file_path,
    u32 back,
    u32* seq
) {
    assert(comp != nullptr);
    assert(seq != nullptr);

    const u64 dir_len = token.len - back;
    if (dir_len == 0) {
        return STATUS_OK;
    }
    Arena* scratch = nullptr;
    ExecStatus status = arena_create(PATH_ARENA_BLOCK, &scratch);
    if (status != STATUS_OK) {
        return status;
    }
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    status = byte_buffer_create(comp->allocator, 0, &names);
    if (status == STATUS_OK) {
        status = byte_buffer_create(comp->allocator, 0, &entries);
    }
    if (status == STATUS_OK) {
        const DirListing listing = { .names = names, .entries = entries };
        status = list_token_dir(comp, scratch, slice_take(token, dir_len), file_path, listing);
    }
    if (status == STATUS_OK) {
        const u64 total = byte_buffer_length(entries) / static_cast(u64, sizeof(FsDirEntry));
        const u64 count = min_u64(total, COMP_PATH_ITEMS_MAX);
        const FsDirEntry* recs = reinterpret_cast(
            const FsDirEntry*, reinterpret_cast(const void*, byte_buffer_data(entries))
        );
        const u8* name_data = byte_buffer_data(names);
        for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
            ByteSlice name = slice_empty();
            if (recs[index].name_len > 0) {
                name = slice_from_parts(name_data + recs[index].name_off, recs[index].name_len);
            }
            status = add_entry(comp, name, recs[index].is_dir, back, seq);
        }
    } else if (status == STATUS_ERR_NOT_FOUND) {
        status = STATUS_OK;
    }
    byte_buffer_destroy(entries);
    byte_buffer_destroy(names);
    arena_destroy(scratch);
    return status;
}
