#include "ui/icons.h"

#include "core/slice.h"
#include "core/types.h"

#include <stdint.h>

typedef struct {
    const char* nerd;
    const char* ascii;
} IconEntry;

static IconEntry icon_entry(IconId id) {
    switch (id) {
    case ICON_FILE_GENERIC:
        return (IconEntry){ "\xEF\x85\x9B", "-" };
    case ICON_FILE_RUST:
        return (IconEntry){ "\xEE\x9E\xA8", "rs" };
    case ICON_FILE_C:
        return (IconEntry){ "\xEE\x98\x9E", "c" };
    case ICON_FILE_CPP:
        return (IconEntry){ "\xEE\x98\x9D", "c++" };
    case ICON_FILE_PYTHON:
        return (IconEntry){ "\xEE\x9C\xBC", "py" };
    case ICON_FILE_JS:
        return (IconEntry){ "\xEE\x9D\x8E", "js" };
    case ICON_FILE_TS:
        return (IconEntry){ "\xEE\x98\xA8", "ts" };
    case ICON_FILE_GO:
        return (IconEntry){ "\xEE\x98\xA7", "go" };
    case ICON_FILE_JSON:
        return (IconEntry){ "\xEE\x98\x8B", "{}" };
    case ICON_FILE_TOML:
        return (IconEntry){ "\xEE\x9A\xB2", "tml" };
    case ICON_FILE_MARKDOWN:
        return (IconEntry){ "\xEE\x9C\xBE", "md" };
    case ICON_FILE_SHELL:
        return (IconEntry){ "\xEF\x92\x89", "sh" };
    case ICON_FILE_DIFF:
        return (IconEntry){ "\xEF\x91\x80", "+-" };
    case ICON_FILE_HTML:
        return (IconEntry){ "\xEE\x9C\xB6", "<>" };
    case ICON_FILE_CSS:
        return (IconEntry){ "\xEE\x9D\x89", "#" };
    case ICON_FILE_LUA:
        return (IconEntry){ "\xEE\x98\xA0", "lua" };
    case ICON_FILE_YAML:
        return (IconEntry){ "\xEE\x9A\xA8", "yml" };
    case ICON_BRANCH:
        return (IconEntry){ "\xEE\x82\xA0", "git" };
    case ICON_WARNING:
        return (IconEntry){ "\xEF\x81\xB1", "W" };
    case ICON_ERROR:
        return (IconEntry){ "\xEF\x81\x97", "E" };
    case ICON_CLOSE:
        return (IconEntry){ "\xC3\x97", "x" };
    case ICON_MODIFIED:
        return (IconEntry){ "\xE2\x97\x8F", "+" };
    case ICON_SEP_RIGHT:
        return (IconEntry){ "\xEE\x82\xB0", ">" };
    case ICON_SEP_LEFT:
        return (IconEntry){ "\xEE\x82\xB2", "<" };
    case ICON_SEP_THIN_RIGHT:
        return (IconEntry){ "\xEE\x82\xB1", ">" };
    case ICON_SEP_THIN_LEFT:
        return (IconEntry){ "\xEE\x82\xB3", "<" };
    case ICON_CLOCK:
        return (IconEntry){ "\xEF\x80\x97", "" };
    case ICON_SELECTION:
        return (IconEntry){ "\xEF\x89\x85", "sel" };
    case ICON_ELLIPSIS:
        return (IconEntry){ "\xE2\x80\xA6", "~" };
    case ICON_GUIDE:
        return (IconEntry){ "\xE2\x94\x82", "|" };
    case ICON_FOLDER_CLOSED:
        return (IconEntry){ "\xEF\x81\xBB", ">" };
    case ICON_FOLDER_OPEN:
        return (IconEntry){ "\xEF\x81\xBC", "v" };
    case ICON_COMP_TEXT:
        return (IconEntry){ "\xEF\x80\xB6", "w" };
    case ICON_COMP_FUNCTION:
        return (IconEntry){ "\xEF\x86\xB2", "f" };
    case ICON_COMP_VARIABLE:
        return (IconEntry){ "\xEF\x80\xAB", "v" };
    case ICON_COMP_FIELD:
        return (IconEntry){ "\xEF\x82\xAD", "p" };
    case ICON_COMP_CLASS:
        return (IconEntry){ "\xEF\x83\xA8", "c" };
    case ICON_COMP_MODULE:
        return (IconEntry){ "\xEF\x86\x87", "M" };
    case ICON_COMP_KEYWORD:
        return (IconEntry){ "\xEF\x82\x84", "k" };
    case ICON_COMP_CONSTANT:
        return (IconEntry){ "\xEF\x80\xA3", "C" };
    case ICON_SCROLL_TRACK:
        return (IconEntry){ "\xE2\x94\x82", "|" };
    case ICON_SCROLL_THUMB:
        return (IconEntry){ "\xE2\x96\x88", "#" };
    }
    return (IconEntry){ "?", "?" };
}

ByteSlice icon_text(IconId id, bool nerd) {
    IconEntry entry = icon_entry(id);
    return slice_from_cstr(nerd ? entry.nerd : entry.ascii);
}

uint32_t icon_cells(IconId id, bool nerd) {
    if (nerd) {
        return 1;
    }
    return u32_from_u64(icon_text(id, false).len);
}

uint32_t icon_slot_cells(IconId id, bool nerd) {
    return icon_cells(id, nerd) + 1U;
}

typedef struct {
    const char* name;
    IconId icon;
} IconName;

static const IconName LANGUAGE_NAMES[] = {
    { "rust", ICON_FILE_RUST },
    { "c", ICON_FILE_C },
    { "cpp", ICON_FILE_CPP },
    { "c++", ICON_FILE_CPP },
    { "python", ICON_FILE_PYTHON },
    { "javascript", ICON_FILE_JS },
    { "typescript", ICON_FILE_TS },
    { "go", ICON_FILE_GO },
    { "json", ICON_FILE_JSON },
    { "toml", ICON_FILE_TOML },
    { "markdown", ICON_FILE_MARKDOWN },
    { "shell", ICON_FILE_SHELL },
    { "bash", ICON_FILE_SHELL },
    { "sh", ICON_FILE_SHELL },
    { "diff", ICON_FILE_DIFF },
    { "html", ICON_FILE_HTML },
    { "css", ICON_FILE_CSS },
    { "lua", ICON_FILE_LUA },
    { "yaml", ICON_FILE_YAML },
};

static const IconName EXTENSIONS[] = {
    { "rs", ICON_FILE_RUST },
    { "c", ICON_FILE_C },
    { "h", ICON_FILE_C },
    { "cc", ICON_FILE_CPP },
    { "cpp", ICON_FILE_CPP },
    { "cxx", ICON_FILE_CPP },
    { "hpp", ICON_FILE_CPP },
    { "py", ICON_FILE_PYTHON },
    { "js", ICON_FILE_JS },
    { "mjs", ICON_FILE_JS },
    { "ts", ICON_FILE_TS },
    { "go", ICON_FILE_GO },
    { "json", ICON_FILE_JSON },
    { "toml", ICON_FILE_TOML },
    { "md", ICON_FILE_MARKDOWN },
    { "markdown", ICON_FILE_MARKDOWN },
    { "sh", ICON_FILE_SHELL },
    { "bash", ICON_FILE_SHELL },
    { "zsh", ICON_FILE_SHELL },
    { "diff", ICON_FILE_DIFF },
    { "patch", ICON_FILE_DIFF },
    { "html", ICON_FILE_HTML },
    { "css", ICON_FILE_CSS },
    { "lua", ICON_FILE_LUA },
    { "yaml", ICON_FILE_YAML },
    { "yml", ICON_FILE_YAML },
};

IconId icon_for_language(ByteSlice name) {
    for (uint32_t i = 0; i < sizeof(LANGUAGE_NAMES) / sizeof(LANGUAGE_NAMES[0]); i += 1U) {
        if (slice_eq(name, slice_from_cstr(LANGUAGE_NAMES[i].name))) {
            return LANGUAGE_NAMES[i].icon;
        }
    }
    return ICON_FILE_GENERIC;
}

IconId icon_for_path(ByteSlice path) {
    uint64_t base = 0;
    for (uint64_t i = 0; i < path.len; i += 1U) {
        if (path.ptr[i] == '/') {
            base = i + 1U;
        }
    }
    ByteSlice name = slice_drop(path, base);
    uint64_t dot = UINT64_MAX;
    for (uint64_t i = 1; i < name.len; i += 1U) {
        if (name.ptr[i] == '.') {
            dot = i;
        }
    }
    if (dot == UINT64_MAX) {
        return ICON_FILE_GENERIC;
    }
    ByteSlice ext = slice_drop(name, dot + 1U);
    for (uint32_t i = 0; i < sizeof(EXTENSIONS) / sizeof(EXTENSIONS[0]); i += 1U) {
        if (slice_eq(ext, slice_from_cstr(EXTENSIONS[i].name))) {
            return EXTENSIONS[i].icon;
        }
    }
    return ICON_FILE_GENERIC;
}
