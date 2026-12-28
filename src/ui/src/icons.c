/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-28
 */
#include "ui/icons.h"

typedef struct {
    IconId id;
    const char* nerd;
    const char* ascii;
} IconEntry;

typedef struct {
    const char* name;
    IconId icon;
} IconName;

static const IconEntry ICON_TABLE[] = {
    { ICON_FILE_GENERIC, "\xEF\x85\x9B", "-" },
    { ICON_FILE_RUST, "\xEE\x9E\xA8", "rs" },
    { ICON_FILE_C, "\xEE\x98\x9E", "c" },
    { ICON_FILE_CPP, "\xEE\x98\x9D", "c++" },
    { ICON_FILE_PYTHON, "\xEE\x9C\xBC", "py" },
    { ICON_FILE_JS, "\xEE\x9D\x8E", "js" },
    { ICON_FILE_TS, "\xEE\x98\xA8", "ts" },
    { ICON_FILE_GO, "\xEE\x98\xA7", "go" },
    { ICON_FILE_JSON, "\xEE\x98\x8B", "{}" },
    { ICON_FILE_TOML, "\xEE\x9A\xB2", "tml" },
    { ICON_FILE_MARKDOWN, "\xEE\x9C\xBE", "md" },
    { ICON_FILE_SHELL, "\xEF\x92\x89", "sh" },
    { ICON_FILE_DIFF, "\xEF\x91\x80", "+-" },
    { ICON_FILE_HTML, "\xEE\x9C\xB6", "<>" },
    { ICON_FILE_CSS, "\xEE\x9D\x89", "#" },
    { ICON_FILE_LUA, "\xEE\x98\xA0", "lua" },
    { ICON_FILE_YAML, "\xEE\x9A\xA8", "yml" },
    { ICON_BRANCH, "\xEE\x82\xA0", "git" },
    { ICON_WARNING, "\xEF\x81\xB1", "W" },
    { ICON_ERROR, "\xEF\x81\x97", "E" },
    { ICON_CLOSE, "\xC3\x97", "x" },
    { ICON_MODIFIED, "\xE2\x97\x8F", "+" },
    { ICON_SEP_RIGHT, "\xEE\x82\xB0", ">" },
    { ICON_SEP_LEFT, "\xEE\x82\xB2", "<" },
    { ICON_SEP_THIN_RIGHT, "\xEE\x82\xB1", ">" },
    { ICON_SEP_THIN_LEFT, "\xEE\x82\xB3", "<" },
    { ICON_CLOCK, "\xEF\x80\x97", "" },
    { ICON_SELECTION, "\xEF\x89\x85", "sel" },
    { ICON_ELLIPSIS, "\xE2\x80\xA6", "~" },
    { ICON_GUIDE, "\xE2\x94\x82", "|" },
    { ICON_FOLDER_CLOSED, "\xEF\x81\xBB", ">" },
    { ICON_FOLDER_OPEN, "\xEF\x81\xBC", "v" },
    { ICON_COMP_TEXT, "\xEF\x80\xB6", "w" },
    { ICON_COMP_FUNCTION, "\xEF\x86\xB2", "f" },
    { ICON_COMP_VARIABLE, "\xEF\x80\xAB", "v" },
    { ICON_COMP_FIELD, "\xEF\x82\xAD", "p" },
    { ICON_COMP_CLASS, "\xEF\x83\xA8", "c" },
    { ICON_COMP_MODULE, "\xEF\x86\x87", "M" },
    { ICON_COMP_KEYWORD, "\xEF\x82\x84", "k" },
    { ICON_COMP_CONSTANT, "\xEF\x80\xA3", "C" },
    { ICON_SCROLL_TRACK, "\xE2\x94\x82", "|" },
    { ICON_SCROLL_THUMB, "\xE2\x96\x88", "#" },
};

static constexpr u32 ICON_TABLE_COUNT =
    static_cast(u32, sizeof(ICON_TABLE) / sizeof(ICON_TABLE[0]));

static const IconName LANGUAGE_NAMES[] = {
    { "rust", ICON_FILE_RUST },         { "c", ICON_FILE_C },
    { "cpp", ICON_FILE_CPP },           { "c++", ICON_FILE_CPP },
    { "python", ICON_FILE_PYTHON },     { "javascript", ICON_FILE_JS },
    { "typescript", ICON_FILE_TS },     { "go", ICON_FILE_GO },
    { "json", ICON_FILE_JSON },         { "toml", ICON_FILE_TOML },
    { "markdown", ICON_FILE_MARKDOWN }, { "shell", ICON_FILE_SHELL },
    { "bash", ICON_FILE_SHELL },        { "sh", ICON_FILE_SHELL },
    { "diff", ICON_FILE_DIFF },         { "html", ICON_FILE_HTML },
    { "css", ICON_FILE_CSS },           { "lua", ICON_FILE_LUA },
    { "yaml", ICON_FILE_YAML },
};

static const IconName EXTENSIONS[] = {
    { "rs", ICON_FILE_RUST },     { "c", ICON_FILE_C },
    { "h", ICON_FILE_C },         { "cc", ICON_FILE_CPP },
    { "cpp", ICON_FILE_CPP },     { "cxx", ICON_FILE_CPP },
    { "hpp", ICON_FILE_CPP },     { "py", ICON_FILE_PYTHON },
    { "js", ICON_FILE_JS },       { "mjs", ICON_FILE_JS },
    { "ts", ICON_FILE_TS },       { "go", ICON_FILE_GO },
    { "json", ICON_FILE_JSON },   { "toml", ICON_FILE_TOML },
    { "md", ICON_FILE_MARKDOWN }, { "markdown", ICON_FILE_MARKDOWN },
    { "sh", ICON_FILE_SHELL },    { "bash", ICON_FILE_SHELL },
    { "zsh", ICON_FILE_SHELL },   { "diff", ICON_FILE_DIFF },
    { "patch", ICON_FILE_DIFF },  { "html", ICON_FILE_HTML },
    { "css", ICON_FILE_CSS },     { "lua", ICON_FILE_LUA },
    { "yaml", ICON_FILE_YAML },   { "yml", ICON_FILE_YAML },
};

/**
 * resolves any icon identifier to its Nerd Font and ASCII literal pair.
 *
 * @param id icon identifier.
 * @return matching glyph pair, or question marks when absent.
 */
[[nodiscard]] static IconEntry icon_entry(IconId id) {
    for (u32 index = 0U; index < ICON_TABLE_COUNT; index += 1U) {
        if (ICON_TABLE[index].id == id) {
            return ICON_TABLE[index];
        }
    }
    return (IconEntry){ id, "?", "?" };
}

/**
 * looks up a name slice in a static icon mapping table.
 *
 * @param table array of name-to-icon entries.
 * @param count number of entries in table.
 * @param name key slice to match.
 * @return matching icon identifier, or ICON_FILE_GENERIC when absent.
 */
[[nodiscard]] static IconId lookup_icon_name(const IconName* table, u32 count, ByteSlice name) {
    for (u32 index = 0U; index < count; index += 1U) {
        if (slice_eq(name, slice_from_cstr(table[index].name))) {
            return table[index].icon;
        }
    }
    return ICON_FILE_GENERIC;
}

/**
 * returns the UTF-8 glyph bytes for an icon in Nerd Font or ASCII mode.
 *
 * @param id icon identifier.
 * @param nerd true for Nerd Font glyph, false for ASCII fallback.
 * @return byte slice viewing the static glyph literal.
 */
[[nodiscard]] ByteSlice icon_text(IconId id, bool nerd) {
    IconEntry entry = icon_entry(id);
    if (nerd) {
        return slice_from_cstr(entry.nerd);
    }
    return slice_from_cstr(entry.ascii);
}

/**
 * returns the column width of the glyph itself without trailing padding.
 *
 * @param id icon identifier.
 * @param nerd true for Nerd Font glyph, false for ASCII fallback.
 * @return one cell for Nerd Font glyphs, or fallback byte length otherwise.
 */
[[nodiscard]] u32 icon_cells(IconId id, bool nerd) {
    if (nerd) {
        return 1U;
    }
    ByteSlice fallback = icon_text(id, false);
    return narrow_u32(fallback.len);
}

/**
 * returns the column width of an icon slot including its trailing blank cell.
 *
 * @param id icon identifier.
 * @param nerd true for Nerd Font glyph, false for ASCII fallback.
 * @return glyph width plus one trailing space column.
 */
[[nodiscard]] u32 icon_slot_cells(IconId id, bool nerd) {
    return icon_cells(id, nerd) + 1U;
}

/**
 * resolves a configured language identifier to its icon, defaulting to generic.
 *
 * @param name language name slice.
 * @return matching icon identifier, or ICON_FILE_GENERIC when unknown.
 */
[[nodiscard]] IconId icon_for_language(ByteSlice name) {
    u32 count = static_cast(u32, sizeof(LANGUAGE_NAMES) / sizeof(LANGUAGE_NAMES[0]));
    return lookup_icon_name(LANGUAGE_NAMES, count, name);
}

/**
 * resolves a file path to an icon based on its extension, defaulting to generic.
 *
 * @param path file path slice.
 * @return matching icon identifier, or ICON_FILE_GENERIC when unknown.
 */
[[nodiscard]] IconId icon_for_path(ByteSlice path) {
    u64 base = 0U;
    for (u64 index = 0U; index < path.len; index += 1U) {
        if (path.ptr[index] == '/') {
            base = index + 1U;
        }
    }
    ByteSlice name = slice_drop(path, base);
    u64 dot = UINT64_MAX;
    for (u64 index = 1U; index < name.len; index += 1U) {
        if (name.ptr[index] == '.') {
            dot = index;
        }
    }
    if (dot == UINT64_MAX) {
        return ICON_FILE_GENERIC;
    }
    ByteSlice extension = slice_drop(name, dot + 1U);
    u32 count = static_cast(u32, sizeof(EXTENSIONS) / sizeof(EXTENSIONS[0]));
    return lookup_icon_name(EXTENSIONS, count, extension);
}
