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
    conf->errors.len = 0;
    conf->error_count = 0;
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

static ExecStatus append_slice(HeapBuf* out, ByteSlice text) {
    return heap_buf_append(out, text.ptr, text.len);
}

[[nodiscard]] ExecStatus langconf_add_error(
    LangConf* conf,
    ByteSlice file,
    uint32_t line,
    ByteSlice key,
    ByteSlice message
) {
    assert(conf != nullptr);
    if (conf->error_count < UINT32_MAX) {
        conf->error_count += 1U;
    }
    if (conf->error_count > LANGCONF_ERRORS_MAX) {
        return STATUS_OK;
    }
    ExecStatus st = append_slice(&conf->errors, file);
    if (st == STATUS_OK && line > 0) {
        st = append_slice(&conf->errors, slice_from_cstr(":"));
        st = st == STATUS_OK ? append_u64(&conf->errors, line) : st;
    }
    if (st == STATUS_OK) {
        st = append_slice(&conf->errors, slice_from_cstr(": "));
    }
    if (st == STATUS_OK && key.len > 0) {
        st = append_slice(&conf->errors, key);
        st = st == STATUS_OK ? append_slice(&conf->errors, slice_from_cstr(": ")) : st;
    }
    st = st == STATUS_OK ? append_slice(&conf->errors, message) : st;
    st = st == STATUS_OK ? append_slice(&conf->errors, slice_from_cstr("\n")) : st;
    return st;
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
