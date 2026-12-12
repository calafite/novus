/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-12
 */

#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

constexpr uint32_t LANGCONF_NAME_MAX = 32;
constexpr uint32_t LANGCONF_COMMENT_MAX = 15;
constexpr uint32_t LANGCONF_UNIT_MAX = 8;
constexpr uint32_t LANGCONF_ENTRIES_MAX = 96;
constexpr uint32_t LANGCONF_SERVERS_MAX = 64;
constexpr uint32_t LANGCONF_ERRORS_MAX = 64;
constexpr uint32_t LANGCONF_WARNINGS_MAX = 48;
constexpr uint32_t LANGCONF_TAB_WIDTH_MIN = 1;
constexpr uint32_t LANGCONF_TAB_WIDTH_MAX = 32;
constexpr uint32_t LANGCONF_LIST_MAX = 32;
constexpr uint32_t LANGCONF_COMMAND_MAX = 4096;
constexpr uint32_t LANGCONF_PAIRS_MAX = 16;
constexpr uint32_t LANGCONF_SUGGEST_DISTANCE_MAX = 2;
constexpr uint32_t LANGCONF_SUGGEST_CANDIDATES_MAX = 32;
constexpr uint32_t LANGCONF_SUGGEST_LEN_MAX = 32;

/*
 * the indentation a language asks for. unit is the text of one indent level; expandtab says
 * it is made of spaces, and then unit_len is also the width a tab inserts. set is false when
 * the language does not configure indentation, in which case the global options apply.
 */
typedef struct {
    bool set;
    bool expandtab;
    uint8_t tab_width;
    uint8_t unit_len;
    uint8_t unit[LANGCONF_UNIT_MAX];
} LangIndent;

/*
 * the auto-pairs a language asks for, as ASCII openers with their closers. set is false when
 * the language does not list pairs, in which case the defaults apply. an opener equal to its
 * closer is a quote.
 */
typedef struct {
    bool set;
    uint8_t count;
    uint8_t open[LANGCONF_PAIRS_MAX];
    uint8_t close[LANGCONF_PAIRS_MAX];
} LangPairs;

/*
 * everything languages.toml says about one language besides detection, grammar and server
 * wiring, which live in the grammar and language server registries. formatter is the shell
 * command line (already quoted) the formatter runs as, empty when there is none.
 */
typedef struct {
    uint8_t name[LANGCONF_NAME_MAX];
    uint8_t name_len;
    uint8_t comment_len;
    uint8_t comment[LANGCONF_COMMENT_MAX];
    bool has_comment;
    LangIndent indent;
    LangPairs pairs;
    bool format_on_save;
    bool prefer_formatter;
    HeapBuf formatter;
} LangEntry;

/* a [language_server.name] table: the quoted command line and the config as JSON text. */
typedef struct {
    uint8_t name[LANGCONF_NAME_MAX];
    uint8_t name_len;
    HeapBuf command;
    HeapBuf config_json;
} LangServerDef;

typedef enum : uint8_t {
    CONFIG_SEVERITY_ERROR = 0,
    CONFIG_SEVERITY_WARNING,
} ConfigSeverity;

/*
 * one problem found while loading the configuration. path is the file, line and col are
 * 1-based and 0 when unknown, key is the dotted key path (empty when there is none). col is
 * byte based and points at the value of the key, not at the key itself. the
 * slices point into the LangConf that returned the issue and stay valid until the next call
 * that adds an issue or clears the configuration.
 */
typedef struct {
    ByteSlice path;
    uint32_t line;
    uint32_t col;
    ConfigSeverity severity;
    ByteSlice key;
    ByteSlice message;
} ConfigIssue;

/* the stored form of a ConfigIssue: text lives in the pool of the LangConf as offsets. */
typedef struct {
    uint32_t path_off;
    uint32_t path_len;
    uint32_t key_off;
    uint32_t key_len;
    uint32_t message_off;
    uint32_t message_len;
    uint32_t line;
    uint32_t col;
    ConfigSeverity severity;
} LangIssue;

/*
 * the state of the language configuration file. issues holds the first LANGCONF_ERRORS_MAX
 * problems as LangIssue records over issue_text; errors is the same list rendered one line per
 * problem, as "file:line: key.path: message", for langconf_errors, followed by one line "... and N
 * more" when problems were left out. errors_body_len is the length of errors without that last
 * line, and warning_stored is how many stored issues are warnings. error_count and warning_count
 * count every problem of that severity, including those beyond the cap. languages_path and rc_path
 * are what the last load used, so :config-reload reads the same files.
 */
typedef struct {
    HeapBuf entries;
    HeapBuf servers;
    HeapBuf issues;
    HeapBuf issue_text;
    HeapBuf errors;
    uint64_t errors_body_len;
    uint32_t warning_stored;
    uint32_t error_count;
    uint32_t warning_count;
    HeapBuf languages_path;
    HeapBuf rc_path;
    bool skip_rc;
    bool skip_languages;
} LangConf;

void langconf_init(LangConf* conf);
void langconf_destroy(LangConf* conf);

/* forgets entries, servers and errors, keeping the remembered paths. */
void langconf_clear(LangConf* conf);

uint32_t langconf_entry_count(const LangConf* conf);
const LangEntry* langconf_entry_at(const LangConf* conf, uint32_t index);

/* the entry of a language, or null when the file does not mention it. */
const LangEntry* langconf_find(const LangConf* conf, ByteSlice name);

/*
 * finds or creates the entry; STATUS_ERR_OVERFLOW once LANGCONF_ENTRIES_MAX exist. the pointer
 * is valid until the next call that creates an entry.
 */
[[nodiscard]] ExecStatus langconf_entry(LangConf* conf, ByteSlice name, LangEntry** out);

uint32_t langconf_server_count(const LangConf* conf);
const LangServerDef* langconf_server_find(const LangConf* conf, ByteSlice name);

/* replaces or adds the definition; the HeapBufs of def move into the table. */
[[nodiscard]] ExecStatus langconf_server_put(LangConf* conf, LangServerDef* def);

/*
 * records one issue. beyond LANGCONF_ERRORS_MAX issues it only counts, by severity, so the
 * overflow can be reported. warnings may fill only LANGCONF_WARNINGS_MAX slots, so the rest of
 * the list stays free for errors. a failure leaves the stored issues as they were; the problem
 * is still counted and shows up as left out. the slices are copied, so they must not point into
 * conf itself. the rendered text line is "file:line: key: message" (line 0 omits the number); the
 * column is not part of the text.
 */
[[nodiscard]] ExecStatus langconf_add_issue(
    LangConf* conf,
    ConfigSeverity severity,
    ByteSlice file,
    uint32_t line,
    uint32_t col,
    ByteSlice key,
    ByteSlice message
);

/* records an error without a column. */
[[nodiscard]] ExecStatus langconf_add_error(
    LangConf* conf,
    ByteSlice file,
    uint32_t line,
    ByteSlice key,
    ByteSlice message
);

/* the number of problems of any severity, including those beyond the cap. saturates. */
uint32_t langconf_problem_count(const LangConf* conf);

/* the number of problems counted but not stored, because a cap was reached or storing failed. */
uint32_t langconf_unlisted_count(const LangConf* conf);

/* the number of stored issues, at most LANGCONF_ERRORS_MAX. */
uint32_t langconf_issue_count(const LangConf* conf);

/* the stored issue at index, which must be below langconf_issue_count. */
ConfigIssue langconf_issue_at(const LangConf* conf, uint32_t index);

/*
 * appends one issue as "file:line: key: message" to out, without a trailing newline. the line
 * is omitted when 0 and so is the key when empty; the column is not part of the text.
 */
[[nodiscard]] ExecStatus langconf_issue_format(HeapBuf* out, const ConfigIssue* issue);

/* the stored issues rendered one text line each, then "... and N more" when some were left out. */
ByteSlice langconf_errors(const LangConf* conf);

/*
 * the edit distance between a and b when it is at most limit, else limit + 1. insertions,
 * deletions and substitutions cost 1. it is iterative over two rows and bounded: texts longer
 * than LANGCONF_SUGGEST_LEN_MAX are never within the limit.
 */
uint32_t langconf_edit_distance(ByteSlice a, ByteSlice b, uint32_t limit);

/*
 * picks the known name closest to key, at most LANGCONF_SUGGEST_DISTANCE_MAX edits away, looking
 * at no more than LANGCONF_SUGGEST_CANDIDATES_MAX names. the first of equally close names wins.
 * returns false, leaving out untouched, when nothing is close enough or key is an exact match.
 */
bool langconf_suggest(ByteSlice key, const ByteSlice* known, uint32_t count, ByteSlice* out);

/* appends a pair; false when it is not two ASCII graphic bytes or the list is full. */
bool langconf_pairs_add(LangPairs* pairs, uint8_t open, uint8_t close);

/* builds an indentation from a tab width and a unit of spaces or one tab; false when invalid. */
bool langconf_indent_make(LangIndent* out, uint32_t tab_width, ByteSlice unit);
