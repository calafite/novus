/*
 * author: Walter Linhares
 * created: 2026-11-30
 * modified: 2026-12-10
 */

#include "config/langconf.h"

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"

#include <assert.h>
#include <stdint.h>

static LangEntry* entries_of(const LangConf* conf) {
    return (LangEntry*)conf->entries.data;
}

static LangServerDef* servers_of(const LangConf* conf) {
    return (LangServerDef*)conf->servers.data;
}

void langconf_init(LangConf* conf) {
    assert(conf != nullptr);
    *conf = (LangConf){ 0 };
    heap_buf_init(&conf->entries);
    heap_buf_init(&conf->servers);
    heap_buf_init(&conf->issues);
    heap_buf_init(&conf->issue_text);
    heap_buf_init(&conf->errors);
    heap_buf_init(&conf->languages_path);
    heap_buf_init(&conf->rc_path);
}

static void release_contents(LangConf* conf) {
    for (uint32_t i = 0; i < langconf_entry_count(conf); i += 1U) {
        heap_buf_destroy(&entries_of(conf)[i].formatter);
    }
    for (uint32_t i = 0; i < langconf_server_count(conf); i += 1U) {
        heap_buf_destroy(&servers_of(conf)[i].command);
        heap_buf_destroy(&servers_of(conf)[i].config_json);
    }
    conf->entries.len = 0;
    conf->servers.len = 0;
    conf->issues.len = 0;
    conf->issue_text.len = 0;
    conf->errors.len = 0;
    conf->errors_body_len = 0;
    conf->warning_stored = 0;
    conf->error_count = 0;
    conf->warning_count = 0;
}

void langconf_clear(LangConf* conf) {
    assert(conf != nullptr);
    release_contents(conf);
}

void langconf_destroy(LangConf* conf) {
    assert(conf != nullptr);
    release_contents(conf);
    heap_buf_destroy(&conf->entries);
    heap_buf_destroy(&conf->servers);
    heap_buf_destroy(&conf->issues);
    heap_buf_destroy(&conf->issue_text);
    heap_buf_destroy(&conf->errors);
    heap_buf_destroy(&conf->languages_path);
    heap_buf_destroy(&conf->rc_path);
}

uint32_t langconf_entry_count(const LangConf* conf) {
    return u32_from_u64(conf->entries.len / (uint64_t)sizeof(LangEntry));
}

const LangEntry* langconf_entry_at(const LangConf* conf, uint32_t index) {
    assert(index < langconf_entry_count(conf));
    return &entries_of(conf)[index];
}

static uint32_t find_index(const LangConf* conf, ByteSlice name) {
    for (uint32_t i = 0; i < langconf_entry_count(conf); i += 1U) {
        const LangEntry* entry = &entries_of(conf)[i];
        if (slice_eq(slice_from_parts(entry->name, entry->name_len), name)) {
            return i;
        }
    }
    return UINT32_MAX;
}

const LangEntry* langconf_find(const LangConf* conf, ByteSlice name) {
    assert(conf != nullptr);
    uint32_t index = find_index(conf, name);
    return index == UINT32_MAX ? nullptr : &entries_of(conf)[index];
}

[[nodiscard]] ExecStatus langconf_entry(LangConf* conf, ByteSlice name, LangEntry** out) {
    assert(conf != nullptr);
    assert(name.len > 0 && name.len <= LANGCONF_NAME_MAX);
    uint32_t found = find_index(conf, name);
    if (found != UINT32_MAX) {
        *out = &entries_of(conf)[found];
        return STATUS_OK;
    }
    if (langconf_entry_count(conf) >= LANGCONF_ENTRIES_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    LangEntry fresh = { .name_len = u8_from_u64(name.len) };
    core_memcpy(fresh.name, name.ptr, name.len);
    heap_buf_init(&fresh.formatter);
    uint32_t index = langconf_entry_count(conf);
    ExecStatus st = heap_buf_append(&conf->entries, &fresh, (uint64_t)sizeof(fresh));
    if (st != STATUS_OK) {
        return st;
    }
    *out = &entries_of(conf)[index];
    return STATUS_OK;
}

uint32_t langconf_server_count(const LangConf* conf) {
    return u32_from_u64(conf->servers.len / (uint64_t)sizeof(LangServerDef));
}

const LangServerDef* langconf_server_find(const LangConf* conf, ByteSlice name) {
    assert(conf != nullptr);
    for (uint32_t i = 0; i < langconf_server_count(conf); i += 1U) {
        const LangServerDef* def = &servers_of(conf)[i];
        if (slice_eq(slice_from_parts(def->name, def->name_len), name)) {
            return def;
        }
    }
    return nullptr;
}

[[nodiscard]] ExecStatus langconf_server_put(LangConf* conf, LangServerDef* def) {
    assert(conf != nullptr);
    assert(def != nullptr);
    for (uint32_t i = 0; i < langconf_server_count(conf); i += 1U) {
        LangServerDef* slot = &servers_of(conf)[i];
        if (slice_eq(
                slice_from_parts(slot->name, slot->name_len),
                slice_from_parts(def->name, def->name_len)
            )) {
            heap_buf_destroy(&slot->command);
            heap_buf_destroy(&slot->config_json);
            *slot = *def;
            *def = (LangServerDef){ 0 };
            return STATUS_OK;
        }
    }
    if (langconf_server_count(conf) >= LANGCONF_SERVERS_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    ExecStatus st = heap_buf_append(&conf->servers, def, (uint64_t)sizeof(*def));
    if (st == STATUS_OK) {
        *def = (LangServerDef){ 0 };
    }
    return st;
}

/*
 * appends the decimal digits of a number. digits are produced least significant first into a
 * small buffer and written back in order. fails only when the buffer cannot grow.
 */
static ExecStatus append_u64(HeapBuf* out, uint64_t value) {
    uint8_t digits[20];
    uint32_t n = 0;
    do {
        digits[n] = u8_from_u64('0' + value % 10U);
        value /= 10U;
        n += 1U;
    } while (value > 0);
    ExecStatus st = STATUS_OK;
    while (st == STATUS_OK && n > 0) {
        n -= 1U;
        st = heap_buf_append(out, &digits[n], 1);
    }
    return st;
}

/* appends the bytes of a slice to a buffer. fails only when the buffer cannot grow. */
static ExecStatus append_slice(HeapBuf* out, ByteSlice text) {
    return heap_buf_append(out, text.ptr, text.len);
}

[[nodiscard]] ExecStatus langconf_issue_format(HeapBuf* out, const ConfigIssue* issue) {
    assert(out != nullptr);
    assert(issue != nullptr);
    ExecStatus st = append_slice(out, issue->path);
    if (st == STATUS_OK && issue->line > 0) {
        st = append_slice(out, slice_from_cstr(":"));
        st = st == STATUS_OK ? append_u64(out, issue->line) : st;
    }
    if (st == STATUS_OK) {
        st = append_slice(out, slice_from_cstr(": "));
    }
    if (st == STATUS_OK && issue->key.len > 0) {
        st = append_slice(out, issue->key);
        st = st == STATUS_OK ? append_slice(out, slice_from_cstr(": ")) : st;
    }
    return st == STATUS_OK ? append_slice(out, issue->message) : st;
}

/*
 * appends text to the pool and reports where it landed as an offset and a length. fails with
 * an overflow status when the pool would outgrow 32-bit offsets, leaving the pool untouched.
 */
[[nodiscard]] static ExecStatus pool_put(
    HeapBuf* pool,
    ByteSlice text,
    uint32_t* off,
    uint32_t* len
) {
    if (pool->len + text.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    *off = u32_from_u64(pool->len);
    *len = u32_from_u64(text.len);
    return heap_buf_append(pool, text.ptr, text.len);
}

/*
 * counts one issue under its severity. both counters saturate instead of wrapping, so a flood
 * of problems can never make the totals look small.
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

/*
 * tells whether another issue of this severity may be stored. the list holds at most
 * LANGCONF_ERRORS_MAX issues and warnings may use only LANGCONF_WARNINGS_MAX of them, so a
 * flood of warnings can never push errors out.
 */
static bool has_room(const LangConf* conf, ConfigSeverity severity) {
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

/*
 * stores one issue: its text goes to the pool, its record to the issue array and its rendered
 * line to the text cache. a failure part way leaves the pool and text cache as they were.
 * the line of left out problems is not part of the cache while this runs.
 */
static ExecStatus store_issue(
    LangConf* conf,
    ConfigSeverity severity,
    ByteSlice file,
    uint32_t line,
    uint32_t col,
    ByteSlice key,
    ByteSlice message
) {
    conf->errors.len = conf->errors_body_len;
    uint64_t pool_len = conf->issue_text.len;
    uint64_t text_len = conf->errors.len;
    LangIssue rec = { .line = line, .col = col, .severity = severity };
    ExecStatus st = pool_put(&conf->issue_text, file, &rec.path_off, &rec.path_len);
    st = st == STATUS_OK ? pool_put(&conf->issue_text, key, &rec.key_off, &rec.key_len) : st;
    st = st == STATUS_OK ? pool_put(&conf->issue_text, message, &rec.message_off, &rec.message_len)
                         : st;
    ConfigIssue shown = { .path = file, .line = line, .key = key, .message = message };
    st = st == STATUS_OK ? langconf_issue_format(&conf->errors, &shown) : st;
    st = st == STATUS_OK ? append_slice(&conf->errors, slice_from_cstr("\n")) : st;
    st = st == STATUS_OK ? heap_buf_append(&conf->issues, &rec, (uint64_t)sizeof(rec)) : st;
    if (st != STATUS_OK) {
        conf->issue_text.len = pool_len;
        conf->errors.len = text_len;
        return st;
    }
    conf->errors_body_len = conf->errors.len;
    conf->warning_stored += severity == CONFIG_SEVERITY_WARNING ? 1U : 0U;
    return STATUS_OK;
}

/*
 * makes the text cache end with the line "... and N more" exactly when problems were left
 * out, replacing any older version of that line. the body of the cache is never touched, so a
 * failure only loses the last line.
 */
static ExecStatus sync_more_line(LangConf* conf) {
    conf->errors.len = conf->errors_body_len;
    uint32_t unlisted = langconf_unlisted_count(conf);
    if (unlisted == 0) {
        return STATUS_OK;
    }
    ExecStatus st = append_slice(&conf->errors, slice_from_cstr("... and "));
    st = st == STATUS_OK ? append_u64(&conf->errors, unlisted) : st;
    st = st == STATUS_OK ? append_slice(&conf->errors, slice_from_cstr(" more\n")) : st;
    if (st != STATUS_OK) {
        conf->errors.len = conf->errors_body_len;
    }
    return st;
}

[[nodiscard]] ExecStatus langconf_add_issue(
    LangConf* conf,
    ConfigSeverity severity,
    ByteSlice file,
    uint32_t line,
    uint32_t col,
    ByteSlice key,
    ByteSlice message
) {
    assert(conf != nullptr);
    count_issue(conf, severity);
    ExecStatus st = STATUS_OK;
    if (has_room(conf, severity)) {
        st = store_issue(conf, severity, file, line, col, key, message);
    }
    ExecStatus more_st = sync_more_line(conf);
    return st != STATUS_OK ? st : more_st;
}

[[nodiscard]] ExecStatus langconf_add_error(
    LangConf* conf,
    ByteSlice file,
    uint32_t line,
    ByteSlice key,
    ByteSlice message
) {
    return langconf_add_issue(conf, CONFIG_SEVERITY_ERROR, file, line, 0, key, message);
}

/*
 * the number of problems of every severity. the sum is taken in 64 bits and clamped, so two
 * saturated counters do not wrap.
 */
uint32_t langconf_problem_count(const LangConf* conf) {
    assert(conf != nullptr);
    uint64_t total = (uint64_t)conf->error_count + (uint64_t)conf->warning_count;
    return total > UINT32_MAX ? UINT32_MAX : (uint32_t)total;
}

/*
 * the problems that did not fit in the issue list. it is never negative: every stored issue
 * was counted first.
 */
uint32_t langconf_unlisted_count(const LangConf* conf) {
    assert(conf != nullptr);
    uint32_t total = langconf_problem_count(conf);
    uint32_t stored = langconf_issue_count(conf);
    assert(stored <= total || total == UINT32_MAX);
    return total > stored ? total - stored : 0U;
}

uint32_t langconf_issue_count(const LangConf* conf) {
    assert(conf != nullptr);
    return u32_from_u64(conf->issues.len / (uint64_t)sizeof(LangIssue));
}

/*
 * the text stored in the pool at an offset and length. an empty text is the empty slice, so
 * the pool is never indexed for it. the slice points into the pool and is only valid until the
 * next call that adds an issue or clears the configuration.
 */
static ByteSlice pool_slice(const LangConf* conf, uint32_t off, uint32_t len) {
    if (len == 0) {
        return slice_empty();
    }
    return slice_from_parts(&conf->issue_text.data[off], len);
}

ConfigIssue langconf_issue_at(const LangConf* conf, uint32_t index) {
    assert(index < langconf_issue_count(conf));
    const LangIssue* rec = &((const LangIssue*)conf->issues.data)[index];
    return (ConfigIssue){
        .path = pool_slice(conf, rec->path_off, rec->path_len),
        .line = rec->line,
        .col = rec->col,
        .severity = rec->severity,
        .key = pool_slice(conf, rec->key_off, rec->key_len),
        .message = pool_slice(conf, rec->message_off, rec->message_len),
    };
}

ByteSlice langconf_errors(const LangConf* conf) {
    return slice_from_parts(conf->errors.data, conf->errors.len);
}

bool langconf_indent_make(LangIndent* out, uint32_t tab_width, ByteSlice unit) {
    if (tab_width < LANGCONF_TAB_WIDTH_MIN || tab_width > LANGCONF_TAB_WIDTH_MAX) {
        return false;
    }
    if (unit.len == 0 || unit.len > LANGCONF_UNIT_MAX) {
        return false;
    }
    bool tab = unit.ptr[0] == '\t';
    for (uint64_t i = 0; i < unit.len; i += 1U) {
        if (unit.ptr[i] != (tab ? '\t' : ' ')) {
            return false;
        }
    }
    if (tab && unit.len != 1U) {
        return false;
    }
    *out = (LangIndent){
        .set = true,
        .expandtab = !tab,
        .tab_width = u8_from_u32(tab_width),
        .unit_len = u8_from_u64(unit.len),
    };
    core_memcpy(out->unit, unit.ptr, unit.len);
    return true;
}

uint32_t langconf_edit_distance(ByteSlice a, ByteSlice b, uint32_t limit) {
    assert(limit < UINT32_MAX);
    uint32_t over = limit + 1U;
    if (a.len > LANGCONF_SUGGEST_LEN_MAX || b.len > LANGCONF_SUGGEST_LEN_MAX) {
        return over;
    }
    uint32_t la = u32_from_u64(a.len);
    uint32_t lb = u32_from_u64(b.len);
    if ((la > lb ? la - lb : lb - la) > limit) {
        return over;
    }
    uint32_t prev[LANGCONF_SUGGEST_LEN_MAX + 1U];
    uint32_t cur[LANGCONF_SUGGEST_LEN_MAX + 1U];
    for (uint32_t j = 0; j <= lb; j += 1U) {
        prev[j] = j;
    }
    for (uint32_t i = 1; i <= la; i += 1U) {
        cur[0] = i;
        uint32_t best = cur[0];
        for (uint32_t j = 1; j <= lb; j += 1U) {
            uint32_t cost = a.ptr[i - 1U] == b.ptr[j - 1U] ? 0U : 1U;
            uint32_t sub = prev[j - 1U] + cost;
            uint32_t del = prev[j] + 1U;
            uint32_t ins = cur[j - 1U] + 1U;
            uint32_t low = sub < del ? sub : del;
            cur[j] = low < ins ? low : ins;
            best = cur[j] < best ? cur[j] : best;
        }
        if (best > limit) {
            return over;
        }
        for (uint32_t j = 0; j <= lb; j += 1U) {
            prev[j] = cur[j];
        }
    }
    return prev[lb] < over ? prev[lb] : over;
}

bool langconf_suggest(ByteSlice key, const ByteSlice* known, uint32_t count, ByteSlice* out) {
    assert(out != nullptr);
    assert(count == 0 || known != nullptr);
    uint32_t seen =
        count < LANGCONF_SUGGEST_CANDIDATES_MAX ? count : LANGCONF_SUGGEST_CANDIDATES_MAX;
    uint32_t best = LANGCONF_SUGGEST_DISTANCE_MAX + 1U;
    bool found = false;
    for (uint32_t i = 0; i < seen; i += 1U) {
        uint32_t limit = best - 1U;
        uint32_t dist = langconf_edit_distance(key, known[i], limit);
        if (dist == 0) {
            return false;
        }
        if (dist <= limit) {
            best = dist;
            *out = known[i];
            found = true;
        }
    }
    return found;
}

bool langconf_pairs_add(LangPairs* pairs, uint8_t open, uint8_t close) {
    bool graphic = open > ' ' && open < 0x7FU && close > ' ' && close < 0x7FU;
    if (!graphic || pairs->count >= LANGCONF_PAIRS_MAX) {
        return false;
    }
    for (uint8_t i = 0; i < pairs->count; i += 1U) {
        if (pairs->open[i] == open) {
            return false;
        }
    }
    pairs->open[pairs->count] = open;
    pairs->close[pairs->count] = close;
    pairs->count += 1U;
    pairs->set = true;
    return true;
}
