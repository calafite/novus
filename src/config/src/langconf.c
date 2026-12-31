/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-30
 */
#include "config/langconf.h"

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>

struct LangEntry {
    u8 name[LANGCONF_NAME_MAX];
    u8 name_len;
    u8 comment_len;
    u8 comment[LANGCONF_COMMENT_MAX];
    bool has_comment;
    LangIndent indent;
    LangPairs pairs;
    bool format_on_save;
    bool prefer_formatter;
    ByteBuffer* formatter;
};

struct LangServerDef {
    u8 name[LANGCONF_NAME_MAX];
    u8 name_len;
    ByteBuffer* command;
    ByteBuffer* config_json;
};

typedef struct {
    u32 path_off;
    u32 path_len;
    u32 key_off;
    u32 key_len;
    u32 message_off;
    u32 message_len;
    u32 line;
    u32 col;
    ConfigSeverity severity;
} LangIssue;

struct LangConf {
    Allocator allocator;
    ByteBuffer* entries;
    ByteBuffer* servers;
    ByteBuffer* issues;
    ByteBuffer* issue_text;
    ByteBuffer* errors;
    u64 errors_body_len;
    u64 issue_pool_cap;
    u32 warning_stored;
    u32 error_count;
    u32 warning_count;
    ByteBuffer* languages_path;
    ByteBuffer* rc_path;
    bool skip_rc;
    bool skip_languages;
};

/**
 * return a mutable pointer to the backing LangEntry array.
 */
[[nodiscard]] static LangEntry* entries_mut(LangConf* conf) {
    return reinterpret_cast(LangEntry*, byte_buffer_mutable_data(conf->entries));
}

/**
 * return a read-only pointer to the backing LangEntry array.
 */
[[nodiscard]] static const LangEntry* entries_const(const LangConf* conf) {
    return reinterpret_cast(const LangEntry*, byte_buffer_data(conf->entries));
}

/**
 * return a mutable pointer to the backing LangServerDef array.
 */
[[nodiscard]] static LangServerDef* servers_mut(LangConf* conf) {
    return reinterpret_cast(LangServerDef*, byte_buffer_mutable_data(conf->servers));
}

/**
 * return a read-only pointer to the backing LangServerDef array.
 */
[[nodiscard]] static const LangServerDef* servers_const(const LangConf* conf) {
    return reinterpret_cast(const LangServerDef*, byte_buffer_data(conf->servers));
}

/**
 * release owned buffers inside every entry and server definition and clear lists.
 */
static void release_contents(LangConf* conf) {
    u32 entry_count = langconf_entry_count(conf);
    for (u32 index = 0U; index < entry_count; index += 1U) {
        byte_buffer_destroy(entries_mut(conf)[index].formatter);
    }
    u32 server_count = langconf_server_count(conf);
    for (u32 index = 0U; index < server_count; index += 1U) {
        byte_buffer_destroy(servers_mut(conf)[index].command);
        byte_buffer_destroy(servers_mut(conf)[index].config_json);
    }
    byte_buffer_clear(conf->entries);
    byte_buffer_clear(conf->servers);
    byte_buffer_clear(conf->issues);
    byte_buffer_clear(conf->issue_text);
    byte_buffer_clear(conf->errors);
    conf->errors_body_len = 0ULL;
    conf->warning_stored = 0U;
    conf->error_count = 0U;
    conf->warning_count = 0U;
}

/**
 * allocate an empty language configuration store backed by allocator.
 */
[[nodiscard]] ExecStatus langconf_create(Allocator allocator, LangConf** out_conf) {
    assert(out_conf != nullptr);
    *out_conf = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    LangConf* conf = nullptr;
    TRY(allocator_new(allocator, LangConf, &conf));
    conf->allocator = allocator;
    conf->issue_pool_cap = UINT32_MAX;
    ExecStatus status = byte_buffer_create(allocator, 0, &conf->entries);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &conf->servers);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &conf->issues);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &conf->issue_text);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &conf->errors);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &conf->languages_path);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &conf->rc_path);
    }
    if (status != STATUS_OK) {
        langconf_destroy(conf);
        return status;
    }
    *out_conf = conf;
    return STATUS_OK;
}

/**
 * release a language configuration store and all owned buffers, ignoring null.
 */
void langconf_destroy(LangConf* conf) {
    if (conf == nullptr) {
        return;
    }
    Allocator allocator = conf->allocator;
    release_contents(conf);
    byte_buffer_destroy(conf->entries);
    byte_buffer_destroy(conf->servers);
    byte_buffer_destroy(conf->issues);
    byte_buffer_destroy(conf->issue_text);
    byte_buffer_destroy(conf->errors);
    byte_buffer_destroy(conf->languages_path);
    byte_buffer_destroy(conf->rc_path);
    allocator_delete(allocator, LangConf, conf);
}

/**
 * clear entries, servers, and recorded issues while keeping remembered paths.
 */
void langconf_clear(LangConf* conf) {
    assert(conf != nullptr);
    release_contents(conf);
}

/**
 * replace the remembered config file paths and skip flags for reload.
 */
[[nodiscard]] ExecStatus langconf_set_paths(LangConf* conf, const ConfigPathsSpec* spec) {
    assert(conf != nullptr);
    assert(spec != nullptr);
    byte_buffer_clear(conf->languages_path);
    byte_buffer_clear(conf->rc_path);
    TRY(byte_buffer_append(conf->languages_path, spec->languages_path));
    TRY(byte_buffer_append(conf->rc_path, spec->rc_path));
    conf->skip_rc = spec->skip_rc;
    conf->skip_languages = spec->skip_languages;
    return STATUS_OK;
}

/**
 * return the remembered languages.toml path override.
 */
[[nodiscard]] ByteSlice langconf_languages_path(const LangConf* conf) {
    assert(conf != nullptr);
    return byte_buffer_slice(conf->languages_path);
}

/**
 * return the remembered rc file path override.
 */
[[nodiscard]] ByteSlice langconf_rc_path(const LangConf* conf) {
    assert(conf != nullptr);
    return byte_buffer_slice(conf->rc_path);
}

/**
 * return whether rc loading is skipped.
 */
[[nodiscard]] bool langconf_skip_rc(const LangConf* conf) {
    assert(conf != nullptr);
    return conf->skip_rc;
}

/**
 * return whether languages.toml loading is skipped.
 */
[[nodiscard]] bool langconf_skip_languages(const LangConf* conf) {
    assert(conf != nullptr);
    return conf->skip_languages;
}

/**
 * return the number of stored language entries.
 */
[[nodiscard]] u32 langconf_entry_count(const LangConf* conf) {
    assert(conf != nullptr);
    u64 bytes = byte_buffer_length(conf->entries);
    return narrow_u32(bytes / static_cast(u64, sizeof(LangEntry)));
}

/**
 * return the language entry at index.
 */
[[nodiscard]] const LangEntry* langconf_entry_at(const LangConf* conf, u32 index) {
    assert(conf != nullptr);
    assert(index < langconf_entry_count(conf));
    return &entries_const(conf)[index];
}

/**
 * find the array index of the language entry matching name, or UINT32_MAX.
 */
[[nodiscard]] static u32 find_entry_index(const LangConf* conf, ByteSlice name) {
    u32 count = langconf_entry_count(conf);
    for (u32 index = 0U; index < count; index += 1U) {
        const LangEntry* entry = &entries_const(conf)[index];
        if (slice_eq(slice_from_parts(entry->name, entry->name_len), name)) {
            return index;
        }
    }
    return UINT32_MAX;
}

/**
 * return the entry matching name, or null when absent.
 */
[[nodiscard]] const LangEntry* langconf_find(const LangConf* conf, ByteSlice name) {
    assert(conf != nullptr);
    u32 index = find_entry_index(conf, name);
    if (index == UINT32_MAX) {
        return nullptr;
    }
    return &entries_const(conf)[index];
}

/**
 * find or create the entry matching name, returning overflow at the entry cap.
 */
[[nodiscard]] ExecStatus langconf_entry(LangConf* conf, ByteSlice name, LangEntry** out_entry) {
    assert(conf != nullptr);
    assert(out_entry != nullptr);
    assert(name.len > 0U && name.len <= LANGCONF_NAME_MAX);
    u32 found = find_entry_index(conf, name);
    if (found != UINT32_MAX) {
        *out_entry = &entries_mut(conf)[found];
        return STATUS_OK;
    }
    u32 index = langconf_entry_count(conf);
    if (index >= LANGCONF_ENTRIES_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    LangEntry fresh = { .name_len = narrow_u8(name.len) };
    core_memcpy(fresh.name, name.ptr, name.len);
    TRY(byte_buffer_create(conf->allocator, 0, &fresh.formatter));
    ByteSlice raw = slice_from_parts(reinterpret_cast(const u8*, &fresh), sizeof(fresh));
    ExecStatus status = byte_buffer_append(conf->entries, raw);
    if (status != STATUS_OK) {
        byte_buffer_destroy(fresh.formatter);
        return status;
    }
    *out_entry = &entries_mut(conf)[index];
    return STATUS_OK;
}

/**
 * return the language name stored in entry.
 */
[[nodiscard]] ByteSlice langconf_entry_name(const LangEntry* entry) {
    assert(entry != nullptr);
    return slice_from_parts(entry->name, entry->name_len);
}

/**
 * return whether entry defines an explicit comment prefix override.
 */
[[nodiscard]] bool langconf_has_comment(const LangEntry* entry) {
    assert(entry != nullptr);
    return entry->has_comment;
}

/**
 * return the configured comment prefix for entry.
 */
[[nodiscard]] ByteSlice langconf_entry_comment(const LangEntry* entry) {
    assert(entry != nullptr);
    return slice_from_parts(entry->comment, entry->comment_len);
}

/**
 * store an explicit comment prefix on entry, truncating to LANGCONF_COMMENT_MAX.
 */
void langconf_entry_set_comment(LangEntry* entry, ByteSlice comment) {
    assert(entry != nullptr);
    ByteSlice kept = slice_take(comment, LANGCONF_COMMENT_MAX);
    entry->has_comment = true;
    entry->comment_len = narrow_u8(kept.len);
    if (kept.len > 0U) {
        core_memcpy(entry->comment, kept.ptr, kept.len);
    }
}

/**
 * return the indentation policy stored on entry.
 */
[[nodiscard]] LangIndent langconf_entry_indent(const LangEntry* entry) {
    assert(entry != nullptr);
    return entry->indent;
}

/**
 * replace the indentation policy stored on entry.
 */
void langconf_entry_set_indent(LangEntry* entry, LangIndent indent) {
    assert(entry != nullptr);
    entry->indent = indent;
}

/**
 * return the auto-pair policy stored on entry.
 */
[[nodiscard]] LangPairs langconf_entry_pairs(const LangEntry* entry) {
    assert(entry != nullptr);
    return entry->pairs;
}

/**
 * replace the auto-pair policy stored on entry.
 */
void langconf_entry_set_pairs(LangEntry* entry, LangPairs pairs) {
    assert(entry != nullptr);
    entry->pairs = pairs;
}

/**
 * return whether format-on-save is enabled on entry.
 */
[[nodiscard]] bool langconf_autosave(const LangEntry* entry) {
    assert(entry != nullptr);
    return entry->format_on_save;
}

/**
 * update whether format-on-save is enabled on entry.
 */
void langconf_set_autosave(LangEntry* entry, bool enabled) {
    assert(entry != nullptr);
    entry->format_on_save = enabled;
}

/**
 * return whether external formatting takes priority over LSP on entry.
 */
[[nodiscard]] bool langconf_prefers_tool(const LangEntry* entry) {
    assert(entry != nullptr);
    return entry->prefer_formatter;
}

/**
 * update whether external formatting takes priority over LSP on entry.
 */
void langconf_prefer_tool(LangEntry* entry, bool enabled) {
    assert(entry != nullptr);
    entry->prefer_formatter = enabled;
}

/**
 * return the quoted external formatter command line for entry.
 */
[[nodiscard]] ByteSlice langconf_entry_formatter(const LangEntry* entry) {
    assert(entry != nullptr);
    return byte_buffer_slice(entry->formatter);
}

/**
 * replace the quoted external formatter command line on entry.
 */
[[nodiscard]] ExecStatus langconf_entry_set_formatter(LangEntry* entry, ByteSlice command) {
    assert(entry != nullptr);
    byte_buffer_clear(entry->formatter);
    return byte_buffer_append(entry->formatter, command);
}

/**
 * return the number of stored language server definitions.
 */
[[nodiscard]] u32 langconf_server_count(const LangConf* conf) {
    assert(conf != nullptr);
    u64 bytes = byte_buffer_length(conf->servers);
    return narrow_u32(bytes / static_cast(u64, sizeof(LangServerDef)));
}

/**
 * find the array index of a language server definition matching name.
 */
[[nodiscard]] static u32 find_server_index(const LangConf* conf, ByteSlice name) {
    u32 count = langconf_server_count(conf);
    for (u32 index = 0U; index < count; index += 1U) {
        const LangServerDef* definition = &servers_const(conf)[index];
        if (slice_eq(slice_from_parts(definition->name, definition->name_len), name)) {
            return index;
        }
    }
    return UINT32_MAX;
}

/**
 * return the server definition matching name, or null when absent.
 */
[[nodiscard]] const LangServerDef* langconf_server_find(const LangConf* conf, ByteSlice name) {
    assert(conf != nullptr);
    u32 index = find_server_index(conf, name);
    if (index == UINT32_MAX) {
        return nullptr;
    }
    return &servers_const(conf)[index];
}

/**
 * replace command and config JSON buffers on an existing server definition.
 */
[[nodiscard]] static ExecStatus replace_server(
    LangServerDef* slot,
    ByteSlice command,
    ByteSlice config_json
) {
    u64 old_cmd = byte_buffer_length(slot->command);
    u64 old_json = byte_buffer_length(slot->config_json);
    byte_buffer_clear(slot->command);
    ExecStatus status = byte_buffer_append(slot->command, command);
    if (status == STATUS_OK) {
        byte_buffer_clear(slot->config_json);
        status = byte_buffer_append(slot->config_json, config_json);
    }
    if (status != STATUS_OK) {
        static_cast(void, byte_buffer_resize(slot->command, old_cmd));
        static_cast(void, byte_buffer_resize(slot->config_json, old_json));
    }
    return status;
}

/**
 * insert or replace a language server definition copying command and config JSON.
 */
[[nodiscard]] ExecStatus langconf_server_put(
    LangConf* conf,
    ByteSlice name,
    ByteSlice command,
    ByteSlice config_json
) {
    assert(conf != nullptr);
    assert(name.len > 0U && name.len <= LANGCONF_NAME_MAX);
    u32 existing = find_server_index(conf, name);
    if (existing != UINT32_MAX) {
        return replace_server(&servers_mut(conf)[existing], command, config_json);
    }
    if (langconf_server_count(conf) >= LANGCONF_SERVERS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    LangServerDef fresh = { .name_len = narrow_u8(name.len) };
    core_memcpy(fresh.name, name.ptr, name.len);
    ExecStatus status = byte_buffer_create(conf->allocator, 0, &fresh.command);
    if (status == STATUS_OK) {
        status = byte_buffer_create(conf->allocator, 0, &fresh.config_json);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(fresh.command, command);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(fresh.config_json, config_json);
    }
    if (status == STATUS_OK) {
        ByteSlice raw = slice_from_parts(reinterpret_cast(const u8*, &fresh), sizeof(fresh));
        status = byte_buffer_append(conf->servers, raw);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(fresh.command);
        byte_buffer_destroy(fresh.config_json);
    }
    return status;
}

/**
 * return the server name stored in definition.
 */
[[nodiscard]] ByteSlice langconf_server_name(const LangServerDef* definition) {
    assert(definition != nullptr);
    return slice_from_parts(definition->name, definition->name_len);
}

/**
 * return the quoted server command line stored in definition.
 */
[[nodiscard]] ByteSlice langconf_server_command(const LangServerDef* definition) {
    assert(definition != nullptr);
    return byte_buffer_slice(definition->command);
}

/**
 * return the serialized JSON configuration stored in definition.
 */
[[nodiscard]] ByteSlice langconf_server_json(const LangServerDef* definition) {
    assert(definition != nullptr);
    return byte_buffer_slice(definition->config_json);
}

/**
 * append the decimal digits of value to out_buffer.
 */
[[nodiscard]] static ExecStatus append_u64(ByteBuffer* out_buffer, u64 value) {
    u8 digits[20];
    u32 count = 0U;
    do {
        u64 digit = static_cast(u64, '0') + value % 10U;
        digits[count] = narrow_u8(digit);
        value /= 10ULL;
        count += 1U;
    } while (value > 0ULL);
    while (count > 0U) {
        count -= 1U;
        TRY(byte_buffer_append(out_buffer, slice_from_parts(&digits[count], 1U)));
    }
    return STATUS_OK;
}

/**
 * append issue formatted as file:line: key: message without a trailing newline.
 */
[[nodiscard]] ExecStatus langconf_issue_format(ByteBuffer* out_buffer, const ConfigIssue* issue) {
    assert(out_buffer != nullptr);
    assert(issue != nullptr);
    TRY(byte_buffer_append(out_buffer, issue->path));
    if (issue->line > 0U) {
        TRY(byte_buffer_append(out_buffer, SLICE_LIT(":")));
        TRY(append_u64(out_buffer, issue->line));
    }
    TRY(byte_buffer_append(out_buffer, SLICE_LIT(": ")));
    if (issue->key.len > 0U) {
        TRY(byte_buffer_append(out_buffer, issue->key));
        TRY(byte_buffer_append(out_buffer, SLICE_LIT(": ")));
    }
    return byte_buffer_append(out_buffer, issue->message);
}

/**
 * append text into the issue text pool bounded by conf->issue_pool_cap.
 */
[[nodiscard]] static ExecStatus pool_put(
    LangConf* conf,
    ByteSlice text,
    u32* out_offset,
    u32* out_length
) {
    u64 current = byte_buffer_length(conf->issue_text);
    if (text.len > conf->issue_pool_cap || current > conf->issue_pool_cap - text.len) {
        return STATUS_ERR_OVERFLOW;
    }
    *out_offset = narrow_u32(current);
    *out_length = narrow_u32(text.len);
    return byte_buffer_append(conf->issue_text, text);
}

/**
 * increment the saturating severity counter on conf.
 */
static void count_issue(LangConf* conf, ConfigSeverity severity) {
    switch (severity) {
    case CONFIG_SEVERITY_ERROR:
        if (conf->error_count < UINT32_MAX) {
            conf->error_count += 1U;
        }
        return;
    case CONFIG_SEVERITY_WARNING:
        if (conf->warning_count < UINT32_MAX) {
            conf->warning_count += 1U;
        }
        return;
    }
    assert(false);
}

/**
 * return true when conf still has storage capacity for an issue of severity.
 */
[[nodiscard]] static bool has_room(const LangConf* conf, ConfigSeverity severity) {
    if (langconf_issue_count(conf) >= LANGCONF_ERRORS_MAX) {
        return false;
    }
    switch (severity) {
    case CONFIG_SEVERITY_ERROR:
        return true;
    case CONFIG_SEVERITY_WARNING:
        return conf->warning_stored < LANGCONF_WARNINGS_MAX;
    }
    assert(false);
    return false;
}

/**
 * store one issue record and rendered text line, rolling back on failure.
 */
[[nodiscard]] static ExecStatus store_issue(LangConf* conf, const ConfigIssueSpec* spec) {
    static_cast(void, byte_buffer_resize(conf->errors, conf->errors_body_len));
    u64 pool_len = byte_buffer_length(conf->issue_text);
    u64 text_len = byte_buffer_length(conf->errors);
    LangIssue record = { .line = spec->line, .col = spec->column, .severity = spec->severity };
    ExecStatus status = pool_put(conf, spec->file, &record.path_off, &record.path_len);
    if (status == STATUS_OK) {
        status = pool_put(conf, spec->key, &record.key_off, &record.key_len);
    }
    if (status == STATUS_OK) {
        status = pool_put(conf, spec->message, &record.message_off, &record.message_len);
    }
    ConfigIssue shown = {
        .path = spec->file,
        .line = spec->line,
        .key = spec->key,
        .message = spec->message,
    };
    if (status == STATUS_OK) {
        status = langconf_issue_format(conf->errors, &shown);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(conf->errors, SLICE_LIT("\n"));
    }
    if (status == STATUS_OK) {
        ByteSlice raw = slice_from_parts(reinterpret_cast(const u8*, &record), sizeof(record));
        status = byte_buffer_append(conf->issues, raw);
    }
    if (status != STATUS_OK) {
        static_cast(void, byte_buffer_resize(conf->issue_text, pool_len));
        static_cast(void, byte_buffer_resize(conf->errors, text_len));
        return status;
    }
    conf->errors_body_len = byte_buffer_length(conf->errors);
    if (spec->severity == CONFIG_SEVERITY_WARNING) {
        conf->warning_stored += 1U;
    }
    return STATUS_OK;
}

/**
 * rebuild the trailing overflow summary line on conf->errors when needed.
 */
[[nodiscard]] static ExecStatus sync_more_line(LangConf* conf) {
    static_cast(void, byte_buffer_resize(conf->errors, conf->errors_body_len));
    u32 unlisted = langconf_unlisted_count(conf);
    if (unlisted == 0U) {
        return STATUS_OK;
    }
    ExecStatus status = byte_buffer_append(conf->errors, SLICE_LIT("... and "));
    if (status == STATUS_OK) {
        status = append_u64(conf->errors, unlisted);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(conf->errors, SLICE_LIT(" more\n"));
    }
    if (status != STATUS_OK) {
        static_cast(void, byte_buffer_resize(conf->errors, conf->errors_body_len));
    }
    return status;
}

/**
 * record one configuration issue according to spec.
 */
[[nodiscard]] ExecStatus langconf_add_issue(LangConf* conf, const ConfigIssueSpec* spec) {
    assert(conf != nullptr);
    assert(spec != nullptr);
    count_issue(conf, spec->severity);
    ExecStatus status = STATUS_OK;
    if (has_room(conf, spec->severity)) {
        status = store_issue(conf, spec);
    }
    ExecStatus more_status = sync_more_line(conf);
    if (status != STATUS_OK) {
        return status;
    }
    return more_status;
}

/**
 * record one error issue without a column number.
 */
[[nodiscard]] ExecStatus langconf_add_error(
    LangConf* conf,
    ByteSlice file,
    u32 line,
    ByteSlice key,
    ByteSlice message
) {
    ConfigIssueSpec spec = {
        .severity = CONFIG_SEVERITY_ERROR,
        .file = file,
        .line = line,
        .column = 0U,
        .key = key,
        .message = message,
    };
    return langconf_add_issue(conf, &spec);
}

/**
 * return the total number of recorded errors, saturating at UINT32_MAX.
 */
[[nodiscard]] u32 langconf_error_count(const LangConf* conf) {
    assert(conf != nullptr);
    return conf->error_count;
}

/**
 * return the total number of recorded warnings, saturating at UINT32_MAX.
 */
[[nodiscard]] u32 langconf_warning_count(const LangConf* conf) {
    assert(conf != nullptr);
    return conf->warning_count;
}

/**
 * return the total number of recorded issues of any severity, saturating.
 */
[[nodiscard]] u32 langconf_problem_count(const LangConf* conf) {
    assert(conf != nullptr);
    u64 total = static_cast(u64, conf->error_count) + static_cast(u64, conf->warning_count);
    if (total > UINT32_MAX) {
        return UINT32_MAX;
    }
    return static_cast(u32, total);
}

/**
 * return the number of recorded issues omitted from storage.
 */
[[nodiscard]] u32 langconf_unlisted_count(const LangConf* conf) {
    assert(conf != nullptr);
    u32 total = langconf_problem_count(conf);
    u32 stored = langconf_issue_count(conf);
    assert(stored <= total || total == UINT32_MAX);
    if (total > stored) {
        return total - stored;
    }
    return 0U;
}

/**
 * return the number of stored issue records, at most LANGCONF_ERRORS_MAX.
 */
[[nodiscard]] u32 langconf_issue_count(const LangConf* conf) {
    assert(conf != nullptr);
    u64 bytes = byte_buffer_length(conf->issues);
    return narrow_u32(bytes / static_cast(u64, sizeof(LangIssue)));
}

/**
 * return the stored length of the rendered errors text excluding the overflow line.
 */
[[nodiscard]] u64 langconf_errors_len(const LangConf* conf) {
    assert(conf != nullptr);
    return conf->errors_body_len;
}

/**
 * return a slice pointing into the issue text pool at offset and length.
 */
[[nodiscard]] static ByteSlice pool_slice(const LangConf* conf, u32 offset, u32 length) {
    if (length == 0U) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(conf->issue_text) + offset, length);
}

/**
 * return the stored issue at index.
 */
[[nodiscard]] ConfigIssue langconf_issue_at(const LangConf* conf, u32 index) {
    assert(conf != nullptr);
    assert(index < langconf_issue_count(conf));
    const LangIssue* records = reinterpret_cast(const LangIssue*, byte_buffer_data(conf->issues));
    const LangIssue* record = &records[index];
    return (ConfigIssue){
        .path = pool_slice(conf, record->path_off, record->path_len),
        .line = record->line,
        .col = record->col,
        .severity = record->severity,
        .key = pool_slice(conf, record->key_off, record->key_len),
        .message = pool_slice(conf, record->message_off, record->message_len),
    };
}

/**
 * return the rendered issue list including any trailing overflow summary line.
 */
[[nodiscard]] ByteSlice langconf_errors(const LangConf* conf) {
    assert(conf != nullptr);
    return byte_buffer_slice(conf->errors);
}

/**
 * return the current byte length of the issue text pool.
 */
[[nodiscard]] u64 langconf_pool_len(const LangConf* conf) {
    assert(conf != nullptr);
    return byte_buffer_length(conf->issue_text);
}

/**
 * override the maximum byte capacity of the issue text pool for rollback testing.
 */
void langconf_cap_pool(LangConf* conf, u64 limit) {
    assert(conf != nullptr);
    conf->issue_pool_cap = limit;
}

/**
 * construct an indentation policy from a tab width and space or tab unit.
 */
[[nodiscard]] bool langconf_indent_make(LangIndent* out_indent, u32 tab_width, ByteSlice unit) {
    if (tab_width < LANGCONF_TAB_WIDTH_MIN || tab_width > LANGCONF_TAB_WIDTH_MAX) {
        return false;
    }
    if (unit.len == 0U || unit.len > LANGCONF_UNIT_MAX) {
        return false;
    }
    bool tab = unit.ptr[0] == '\t';
    u8 expected = ' ';
    if (tab) {
        expected = '\t';
    }
    for (u64 index = 0U; index < unit.len; index += 1U) {
        if (unit.ptr[index] != expected) {
            return false;
        }
    }
    if (tab && unit.len != 1U) {
        return false;
    }
    *out_indent = (LangIndent){
        .set = true,
        .tab_width_set = true,
        .unit_set = true,
        .expandtab = !tab,
        .tab_width = narrow_u8(tab_width),
        .unit_len = narrow_u8(unit.len),
    };
    core_memcpy(out_indent->unit, unit.ptr, unit.len);
    return true;
}

/**
 * return the smaller of two 32-bit unsigned edit costs.
 */
[[nodiscard]] static u32 min_cost(u32 left, u32 right) {
    if (left < right) {
        return left;
    }
    return right;
}

/**
 * return the absolute difference between two lengths.
 */
[[nodiscard]] static u32 length_gap(u32 left, u32 right) {
    if (left > right) {
        return left - right;
    }
    return right - left;
}

/**
 * return the bounded edit distance between first and second up to limit.
 */
[[nodiscard]] u32 langconf_edit_distance(ByteSlice first, ByteSlice second, u32 limit) {
    assert(limit < UINT32_MAX);
    u32 over = limit + 1U;
    if (first.len > LANGCONF_SUGGEST_LEN_MAX || second.len > LANGCONF_SUGGEST_LEN_MAX) {
        return over;
    }
    u32 left_len = narrow_u32(first.len);
    u32 right_len = narrow_u32(second.len);
    if (length_gap(left_len, right_len) > limit) {
        return over;
    }
    u32 prev[LANGCONF_SUGGEST_LEN_MAX + 1U];
    u32 next[LANGCONF_SUGGEST_LEN_MAX + 1U];
    for (u32 column = 0U; column <= right_len; column += 1U) {
        prev[column] = column;
    }
    for (u32 row = 1U; row <= left_len; row += 1U) {
        next[0] = row;
        u32 best = row;
        for (u32 column = 1U; column <= right_len; column += 1U) {
            u32 sub = prev[column - 1U];
            if (first.ptr[row - 1U] != second.ptr[column - 1U]) {
                sub += 1U;
            }
            u32 cost = min_cost(min_cost(sub, prev[column] + 1U), next[column - 1U] + 1U);
            next[column] = cost;
            best = min_cost(best, cost);
        }
        if (best > limit) {
            return over;
        }
        for (u32 column = 0U; column <= right_len; column += 1U) {
            prev[column] = next[column];
        }
    }
    return min_cost(prev[right_len], over);
}

/**
 * pick the closest known key within LANGCONF_SUGGEST_DISTANCE_MAX edits.
 */
[[nodiscard]] bool langconf_suggest(
    ByteSlice key,
    const ByteSlice* known,
    u32 count,
    ByteSlice* out_hint
) {
    assert(out_hint != nullptr);
    assert(count == 0U || known != nullptr);
    u32 seen = min_cost(count, LANGCONF_SUGGEST_CANDIDATES_MAX);
    u32 best = LANGCONF_SUGGEST_DISTANCE_MAX + 1U;
    bool found = false;
    for (u32 index = 0U; index < seen; index += 1U) {
        u32 limit = best - 1U;
        u32 distance = langconf_edit_distance(key, known[index], limit);
        if (distance == 0U) {
            return false;
        }
        if (distance <= limit) {
            best = distance;
            *out_hint = known[index];
            found = true;
        }
    }
    return found;
}

/**
 * test whether byte is a printable non-space ASCII character.
 */
[[nodiscard]] static bool is_ascii_graphic(u8 byte) {
    return byte > ' ' && byte < 0x7FU;
}

/**
 * append a pair of distinct ASCII graphic bytes to pairs if room remains.
 */
[[nodiscard]] bool langconf_pairs_add(LangPairs* pairs, u8 open_byte, u8 close_byte) {
    assert(pairs != nullptr);
    if (!is_ascii_graphic(open_byte) || !is_ascii_graphic(close_byte)) {
        return false;
    }
    if (pairs->count >= LANGCONF_PAIRS_MAX) {
        return false;
    }
    for (u8 index = 0U; index < pairs->count; index += 1U) {
        if (pairs->open[index] == open_byte) {
            return false;
        }
    }
    pairs->open[pairs->count] = open_byte;
    pairs->close[pairs->count] = close_byte;
    pairs->count += 1U;
    pairs->set = true;
    return true;
}

/**
 * return the allocator owning a language configuration store.
 */
[[nodiscard]] Allocator langconf_allocator(const LangConf* conf) {
    assert(conf != nullptr);
    return conf->allocator;
}
