/*
 * author: Walter Linhares
 * created: 2026-12-01
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"

/**
 * identifies every glyph drawn by the presentation layer with Nerd Font and
 * ASCII fallback variants. Nerd Font glyphs occupy one cell plus a trailing
 * space cell so overflowing glyphs never desynchronize the hardware cursor.
 */
typedef enum : u8 {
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

/**
 * returns the UTF-8 glyph bytes for an icon in Nerd Font or ASCII mode.
 *
 * @param id icon identifier.
 * @param nerd true for Nerd Font glyph, false for ASCII fallback.
 * @return byte slice viewing the static glyph literal.
 */
[[nodiscard]] ByteSlice icon_text(IconId id, bool nerd);

/**
 * returns the column width of the glyph itself without trailing padding.
 *
 * @param id icon identifier.
 * @param nerd true for Nerd Font glyph, false for ASCII fallback.
 * @return one cell for Nerd Font glyphs, or fallback byte length otherwise.
 */
[[nodiscard]] u32 icon_cells(IconId id, bool nerd);

/**
 * returns the column width of an icon slot including its trailing blank cell.
 *
 * @param id icon identifier.
 * @param nerd true for Nerd Font glyph, false for ASCII fallback.
 * @return glyph width plus one trailing space column.
 */
[[nodiscard]] u32 icon_slot_cells(IconId id, bool nerd);

/**
 * resolves a configured language identifier to its icon, defaulting to generic.
 *
 * @param name language name slice such as "rust", "cpp", or "shell".
 * @return matching icon identifier, or ICON_FILE_GENERIC when unknown.
 */
[[nodiscard]] IconId icon_for_language(ByteSlice name);

/**
 * resolves a file path to an icon based on its extension, defaulting to generic.
 *
 * @param path file path slice.
 * @return matching icon identifier, or ICON_FILE_GENERIC when unknown.
 */
[[nodiscard]] IconId icon_for_path(ByteSlice path);
