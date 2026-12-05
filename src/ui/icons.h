#pragma once

#include "core/slice.h"

#include <stdint.h>

/*
 * Every glyph the presentation layer draws has a Nerd Font form and an ASCII fallback. A Nerd
 * Font glyph lives in the Unicode private use area, where terminals, fonts and the width probe
 * disagree about whether it takes one or two cells. Novus therefore never asks the width tables:
 * icon_cells reports exactly one cell for every Nerd Font glyph, painters store it in a cell
 * declared one column wide, and every icon is drawn together with a plain space cell after it
 * (icon_slot_cells), so a terminal that lets the glyph overflow into its neighbor draws over a
 * blank cell and the hardware cursor stays in step with the grid either way.
 */
typedef enum : uint8_t {
    ICON_FILE_GENERIC = 0,
    ICON_FILE_RUST,
    ICON_FILE_C,
    ICON_FILE_CPP,
    ICON_FILE_PYTHON,
    ICON_FILE_JS,
    ICON_FILE_TS,
    ICON_FILE_GO,
    ICON_FILE_JSON,
    ICON_FILE_TOML,
    ICON_FILE_MARKDOWN,
    ICON_FILE_SHELL,
    ICON_FILE_DIFF,
    ICON_FILE_HTML,
    ICON_FILE_CSS,
    ICON_FILE_LUA,
    ICON_FILE_YAML,
    ICON_BRANCH,
    ICON_WARNING,
    ICON_ERROR,
    ICON_CLOSE,
    ICON_MODIFIED,
    ICON_SEP_RIGHT,
    ICON_SEP_LEFT,
    ICON_SEP_THIN_RIGHT,
    ICON_SEP_THIN_LEFT,
    ICON_CLOCK,
    ICON_SELECTION,
    ICON_ELLIPSIS,
    ICON_GUIDE,
    ICON_FOLDER_CLOSED,
    ICON_FOLDER_OPEN,
    ICON_COMP_TEXT,
    ICON_COMP_FUNCTION,
    ICON_COMP_VARIABLE,
    ICON_COMP_FIELD,
    ICON_COMP_CLASS,
    ICON_COMP_MODULE,
    ICON_COMP_KEYWORD,
    ICON_COMP_CONSTANT,
    ICON_SCROLL_TRACK,
    ICON_SCROLL_THUMB,
} IconId;

ByteSlice icon_text(IconId id, bool nerd);

/* Cells the glyph itself takes: one for every Nerd Font glyph, the text length otherwise. */
uint32_t icon_cells(IconId id, bool nerd);

/* Cells an icon takes in a row: the glyph plus the space cell that follows it. */
uint32_t icon_slot_cells(IconId id, bool nerd);

/* A language name as the configuration spells it ("rust", "cpp", "shell"); generic if unknown. */
IconId icon_for_language(ByteSlice name);

/* By file extension or well-known file name; generic if unknown. */
IconId icon_for_path(ByteSlice path);
