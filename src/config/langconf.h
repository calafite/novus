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
constexpr uint32_t LANGCONF_TAB_WIDTH_MIN = 1;
constexpr uint32_t LANGCONF_TAB_WIDTH_MAX = 32;
constexpr uint32_t LANGCONF_LIST_MAX = 32;
constexpr uint32_t LANGCONF_COMMAND_MAX = 4096;
constexpr uint32_t LANGCONF_PAIRS_MAX = 16;

/*
 * the indentation a language asks for. unit is the text of one indent level; expandtab says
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

/* a [language_server.NAME] table: the quoted command line and the config as JSON text. */
typedef struct {
    uint8_t name[LANGCONF_NAME_MAX];
    uint8_t name_len;
    HeapBuf command;
    HeapBuf config_json;
} LangServerDef;

/*
 * the state of the language configuration file. errors holds one line per problem, as
 * "file:line: key.path: message", for :config-errors; languages_path and rc_path are what the
 * last load used, so :config-reload reads the same files.
 */
typedef struct {
    HeapBuf entries;
    HeapBuf servers;
    HeapBuf errors;
    uint32_t error_count;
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

/* appends "file:line: key: message" (line 0 omits the number). beyond the cap it only counts. */
[[nodiscard]] ExecStatus langconf_add_error(
    LangConf* conf,
    ByteSlice file,
    uint32_t line,
    ByteSlice key,
    ByteSlice message
);

ByteSlice langconf_errors(const LangConf* conf);

/* appends a pair; false when it is not two ASCII graphic bytes or the list is full. */
bool langconf_pairs_add(LangPairs* pairs, uint8_t open, uint8_t close);

/* builds an indentation from a tab width and a unit of spaces or one tab; false when invalid. */
bool langconf_indent_make(LangIndent* out, uint32_t tab_width, ByteSlice unit);
