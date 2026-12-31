/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-30
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"

constexpr u32 LANGCONF_NAME_MAX = 32;
constexpr u32 LANGCONF_COMMENT_MAX = 15;
constexpr u32 LANGCONF_UNIT_MAX = 8;
constexpr u32 LANGCONF_UNIT_CAPACITY = 32;
constexpr u32 LANGCONF_ENTRIES_MAX = 96;
constexpr u32 LANGCONF_SERVERS_MAX = 64;
constexpr u32 LANGCONF_ERRORS_MAX = 64;
constexpr u32 LANGCONF_WARNINGS_MAX = 48;
constexpr u32 LANGCONF_TAB_WIDTH_MIN = 1;
constexpr u32 LANGCONF_TAB_WIDTH_MAX = 32;
constexpr u32 LANGCONF_LIST_MAX = 32;
constexpr u32 LANGCONF_COMMAND_MAX = 4096;
constexpr u32 LANGCONF_PAIRS_MAX = 16;
constexpr u32 LANGCONF_SUGGEST_DISTANCE_MAX = 2;
constexpr u32 LANGCONF_SUGGEST_CANDIDATES_MAX = 32;
constexpr u32 LANGCONF_SUGGEST_LEN_MAX = 32;

typedef struct {
    bool set;
    bool tab_width_set;
    bool unit_set;
    bool expandtab;
    u8 tab_width;
    u8 unit_len;
    u8 unit[LANGCONF_UNIT_CAPACITY];
} LangIndent;

typedef struct {
    bool set;
    u8 count;
    u8 open[LANGCONF_PAIRS_MAX];
    u8 close[LANGCONF_PAIRS_MAX];
} LangPairs;

typedef enum : u8 {
    CONFIG_SEVERITY_ERROR = 0,
    CONFIG_SEVERITY_WARNING,
} ConfigSeverity;

typedef struct {
    ByteSlice path;
    u32 line;
    u32 col;
    ConfigSeverity severity;
    ByteSlice key;
    ByteSlice message;
} ConfigIssue;

typedef struct {
    ConfigSeverity severity;
    ByteSlice file;
    u32 line;
    u32 column;
    ByteSlice key;
    ByteSlice message;
} ConfigIssueSpec;

typedef struct {
    ByteSlice languages_path;
    ByteSlice rc_path;
    bool skip_rc;
    bool skip_languages;
} ConfigPathsSpec;

typedef struct LangEntry LangEntry;
typedef struct LangServerDef LangServerDef;
typedef struct LangConf LangConf;

/**
 * allocate an empty language configuration store backed by allocator.
 */
[[nodiscard]] ExecStatus langconf_create(Allocator allocator, LangConf** out_conf);

/**
 * return the allocator owning a language configuration store.
 */
[[nodiscard]] Allocator langconf_allocator(const LangConf* conf);

/**
 * release a language configuration store and all owned buffers, ignoring null.
 */
void langconf_destroy(LangConf* conf);

/**
 * clear entries, servers, and recorded issues while keeping remembered paths.
 */
void langconf_clear(LangConf* conf);

/**
 * replace the remembered config file paths and skip flags for reload.
 */
[[nodiscard]] ExecStatus langconf_set_paths(LangConf* conf, const ConfigPathsSpec* spec);

/**
 * return the remembered languages.toml path override.
 */
[[nodiscard]] ByteSlice langconf_languages_path(const LangConf* conf);

/**
 * return the remembered rc file path override.
 */
[[nodiscard]] ByteSlice langconf_rc_path(const LangConf* conf);

/**
 * return whether rc loading is skipped.
 */
[[nodiscard]] bool langconf_skip_rc(const LangConf* conf);

/**
 * return whether languages.toml loading is skipped.
 */
[[nodiscard]] bool langconf_skip_languages(const LangConf* conf);

/**
 * return the number of stored language entries.
 */
[[nodiscard]] u32 langconf_entry_count(const LangConf* conf);

/**
 * return the language entry at index.
 */
[[nodiscard]] const LangEntry* langconf_entry_at(const LangConf* conf, u32 index);

/**
 * return the entry matching name, or null when absent.
 */
[[nodiscard]] const LangEntry* langconf_find(const LangConf* conf, ByteSlice name);

/**
 * find or create the entry matching name, returning overflow at the entry cap.
 */
[[nodiscard]] ExecStatus langconf_entry(LangConf* conf, ByteSlice name, LangEntry** out_entry);

/**
 * return the language name stored in entry.
 */
[[nodiscard]] ByteSlice langconf_entry_name(const LangEntry* entry);

/**
 * return whether entry defines an explicit comment prefix override.
 */
[[nodiscard]] bool langconf_has_comment(const LangEntry* entry);

/**
 * return the configured comment prefix for entry.
 */
[[nodiscard]] ByteSlice langconf_entry_comment(const LangEntry* entry);

/**
 * store an explicit comment prefix on entry, truncating to LANGCONF_COMMENT_MAX.
 */
void langconf_entry_set_comment(LangEntry* entry, ByteSlice comment);

/**
 * return the indentation policy stored on entry.
 */
[[nodiscard]] LangIndent langconf_entry_indent(const LangEntry* entry);

/**
 * replace the indentation policy stored on entry.
 */
void langconf_entry_set_indent(LangEntry* entry, LangIndent indent);

/**
 * return the auto-pair policy stored on entry.
 */
[[nodiscard]] LangPairs langconf_entry_pairs(const LangEntry* entry);

/**
 * replace the auto-pair policy stored on entry.
 */
void langconf_entry_set_pairs(LangEntry* entry, LangPairs pairs);

/**
 * return whether format-on-save is enabled on entry.
 */
[[nodiscard]] bool langconf_autosave(const LangEntry* entry);

/**
 * update whether format-on-save is enabled on entry.
 */
void langconf_set_autosave(LangEntry* entry, bool enabled);

/**
 * return whether external formatting takes priority over LSP on entry.
 */
[[nodiscard]] bool langconf_prefers_tool(const LangEntry* entry);

/**
 * update whether external formatting takes priority over LSP on entry.
 */
void langconf_prefer_tool(LangEntry* entry, bool enabled);

/**
 * return the quoted external formatter command line for entry.
 */
[[nodiscard]] ByteSlice langconf_entry_formatter(const LangEntry* entry);

/**
 * replace the quoted external formatter command line on entry.
 */
[[nodiscard]] ExecStatus langconf_entry_set_formatter(LangEntry* entry, ByteSlice command);

/**
 * return the number of stored language server definitions.
 */
[[nodiscard]] u32 langconf_server_count(const LangConf* conf);

/**
 * return the server definition matching name, or null when absent.
 */
[[nodiscard]] const LangServerDef* langconf_server_find(const LangConf* conf, ByteSlice name);

/**
 * insert or replace a language server definition copying command and config JSON.
 */
[[nodiscard]] ExecStatus langconf_server_put(
    LangConf* conf,
    ByteSlice name,
    ByteSlice command,
    ByteSlice config_json
);

/**
 * return the server name stored in definition.
 */
[[nodiscard]] ByteSlice langconf_server_name(const LangServerDef* definition);

/**
 * return the quoted server command line stored in definition.
 */
[[nodiscard]] ByteSlice langconf_server_command(const LangServerDef* definition);

/**
 * return the serialized JSON configuration stored in definition.
 */
[[nodiscard]] ByteSlice langconf_server_json(const LangServerDef* definition);

/**
 * record one configuration issue according to spec.
 */
[[nodiscard]] ExecStatus langconf_add_issue(LangConf* conf, const ConfigIssueSpec* spec);

/**
 * record one error issue without a column number.
 */
[[nodiscard]] ExecStatus langconf_add_error(
    LangConf* conf,
    ByteSlice file,
    u32 line,
    ByteSlice key,
    ByteSlice message
);

/**
 * return the total number of recorded errors, saturating at UINT32_MAX.
 */
[[nodiscard]] u32 langconf_error_count(const LangConf* conf);

/**
 * return the total number of recorded warnings, saturating at UINT32_MAX.
 */
[[nodiscard]] u32 langconf_warning_count(const LangConf* conf);

/**
 * return the total number of recorded issues of any severity, saturating.
 */
[[nodiscard]] u32 langconf_problem_count(const LangConf* conf);

/**
 * return the number of recorded issues omitted from storage.
 */
[[nodiscard]] u32 langconf_unlisted_count(const LangConf* conf);

/**
 * return the number of stored issue records, at most LANGCONF_ERRORS_MAX.
 */
[[nodiscard]] u32 langconf_issue_count(const LangConf* conf);

/**
 * return the stored length of the rendered errors text excluding the overflow line.
 */
[[nodiscard]] u64 langconf_errors_len(const LangConf* conf);

/**
 * return the stored issue at index.
 */
[[nodiscard]] ConfigIssue langconf_issue_at(const LangConf* conf, u32 index);

/**
 * append issue formatted as file:line: key: message without a trailing newline.
 */
[[nodiscard]] ExecStatus langconf_issue_format(ByteBuffer* out_buffer, const ConfigIssue* issue);

/**
 * return the rendered issue list including any trailing overflow summary line.
 */
[[nodiscard]] ByteSlice langconf_errors(const LangConf* conf);

/**
 * return the current byte length of the issue text pool.
 */
[[nodiscard]] u64 langconf_pool_len(const LangConf* conf);

/**
 * override the maximum byte capacity of the issue text pool for rollback testing.
 */
void langconf_cap_pool(LangConf* conf, u64 limit);

/**
 * return the bounded edit distance between first and second up to limit.
 */
[[nodiscard]] u32 langconf_edit_distance(ByteSlice first, ByteSlice second, u32 limit);

/**
 * pick the closest known key within LANGCONF_SUGGEST_DISTANCE_MAX edits.
 */
[[nodiscard]] bool langconf_suggest(
    ByteSlice key,
    const ByteSlice* known,
    u32 count,
    ByteSlice* out_hint
);

/**
 * append a pair of distinct ASCII graphic bytes to pairs if room remains.
 */
[[nodiscard]] bool langconf_pairs_add(LangPairs* pairs, u8 open_byte, u8 close_byte);

/**
 * construct an indentation policy from a tab width and space or tab unit.
 */
[[nodiscard]] bool langconf_indent_make(LangIndent* out_indent, u32 tab_width, ByteSlice unit);
