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
constexpr uint32_t LANGCONF_TAB_WIDTH_MIN = 1;
constexpr uint32_t LANGCONF_TAB_WIDTH_MAX = 32;
constexpr uint32_t LANGCONF_LIST_MAX = 32;
constexpr uint32_t LANGCONF_COMMAND_MAX = 4096;
constexpr uint32_t LANGCONF_PAIRS_MAX = 16;
constexpr uint32_t LANGCONF_SUGGEST_DISTANCE_MAX = 2;
constexpr uint32_t LANGCONF_SUGGEST_CANDIDATES_MAX = 32;
constexpr uint32_t LANGCONF_SUGGEST_LEN_MAX = 32;

/*
 * The indentation a language asks for. unit is the text of one indent level; expandtab says
 * it is made of spaces, and then unit_len is also the width a Tab inserts. set is false when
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
 * The auto-pairs a language asks for, as ASCII openers with their closers. set is false when
 * the language does not list pairs, in which case the defaults apply. An opener equal to its
 * closer is a quote.
 */
typedef struct {
    bool set;
    uint8_t count;
    uint8_t open[LANGCONF_PAIRS_MAX];
    uint8_t close[LANGCONF_PAIRS_MAX];
} LangPairs;

/*
 * Everything languages.toml says about one language besides detection, grammar and server
 * wiring, which live in the grammar and language server registries. formatter is the shell
 * command line (already quoted) the formatter runs as, empty when there is none.
 */
typedef struct {
    uint8_t name[LANGCONF_NAME_MAX];
    uint8_t name_len;
    uint8_t comment_len;
    uint8_t comment[LANGCONF_COMMENT_MAX];
    LangIndent indent;
    LangPairs pairs;
    bool format_on_save;
    bool prefer_formatter;
    HeapBuf formatter;
} LangEntry;

/* A [language_server.NAME] table: the quoted command line and the config as JSON text. */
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
 * One problem found while loading the configuration. path is the file, line and col are
 * 1-based and 0 when unknown, key is the dotted key path (empty when there is none). The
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

/* The stored form of a ConfigIssue: text lives in the pool of the LangConf as offsets. */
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
 * The state of the language configuration file. issues holds the first LANGCONF_ERRORS_MAX
 * problems as LangIssue records over issue_text; errors is the same list rendered one line per
 * problem, as "file:line: key.path: message", for langconf_errors. error_count counts every
 * problem, including those beyond the cap. languages_path and rc_path are what the last load
 * used, so :config-reload reads the same files.
 */
typedef struct {
    HeapBuf entries;
    HeapBuf servers;
    HeapBuf issues;
    HeapBuf issue_text;
    HeapBuf errors;
    uint32_t error_count;
    HeapBuf languages_path;
    HeapBuf rc_path;
    bool skip_rc;
    bool skip_languages;
} LangConf;

void langconf_init(LangConf* conf);
void langconf_destroy(LangConf* conf);

/* Forgets entries, servers and errors, keeping the remembered paths. */
void langconf_clear(LangConf* conf);

uint32_t langconf_entry_count(const LangConf* conf);
const LangEntry* langconf_entry_at(const LangConf* conf, uint32_t index);

/* The entry of a language, or null when the file does not mention it. */
const LangEntry* langconf_find(const LangConf* conf, ByteSlice name);

/*
 * Finds or creates the entry; STATUS_ERR_OVERFLOW once LANGCONF_ENTRIES_MAX exist. The pointer
 * is valid until the next call that creates an entry.
 */
[[nodiscard]] ExecStatus langconf_entry(LangConf* conf, ByteSlice name, LangEntry** out);

uint32_t langconf_server_count(const LangConf* conf);
const LangServerDef* langconf_server_find(const LangConf* conf, ByteSlice name);

/* Replaces or adds the definition; the HeapBufs of def move into the table. */
[[nodiscard]] ExecStatus langconf_server_put(LangConf* conf, LangServerDef* def);

/*
 * Records one issue. Beyond LANGCONF_ERRORS_MAX issues it only counts. The rendered text line is
 * "file:line: key: message" (line 0 omits the number); the column is not part of the text.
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

/* Records an error without a column. */
[[nodiscard]] ExecStatus langconf_add_error(
    LangConf* conf,
    ByteSlice file,
    uint32_t line,
    ByteSlice key,
    ByteSlice message
);

/* The number of stored issues, at most LANGCONF_ERRORS_MAX. */
uint32_t langconf_issue_count(const LangConf* conf);

/* The stored issue at index, which must be below langconf_issue_count. */
ConfigIssue langconf_issue_at(const LangConf* conf, uint32_t index);

/*
 * Appends one issue as "file:line: key: message" to out, without a trailing newline. The line
 * is omitted when 0 and so is the key when empty; the column is not part of the text.
 */
[[nodiscard]] ExecStatus langconf_issue_format(HeapBuf* out, const ConfigIssue* issue);

/* The stored issues rendered one text line each. */
ByteSlice langconf_errors(const LangConf* conf);

/*
 * The edit distance between a and b when it is at most limit, else limit + 1. Insertions,
 * deletions and substitutions cost 1. It is iterative over two rows and bounded: texts longer
 * than LANGCONF_SUGGEST_LEN_MAX are never within the limit.
 */
uint32_t langconf_edit_distance(ByteSlice a, ByteSlice b, uint32_t limit);

/*
 * Picks the known name closest to key, at most LANGCONF_SUGGEST_DISTANCE_MAX edits away, looking
 * at no more than LANGCONF_SUGGEST_CANDIDATES_MAX names. The first of equally close names wins.
 * Returns false, leaving out untouched, when nothing is close enough or key is an exact match.
 */
bool langconf_suggest(ByteSlice key, const ByteSlice* known, uint32_t count, ByteSlice* out);

/* Appends a pair; false when it is not two ASCII graphic bytes or the list is full. */
bool langconf_pairs_add(LangPairs* pairs, uint8_t open, uint8_t close);

/* Builds an indentation from a tab width and a unit of spaces or one tab; false when invalid. */
bool langconf_indent_make(LangIndent* out, uint32_t tab_width, ByteSlice unit);
