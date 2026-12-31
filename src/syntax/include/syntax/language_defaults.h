/*
 * author: Walter Linhares
 * created: 2026-12-29
 * modified: 2026-12-30
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "syntax/lex.h"

typedef struct {
    const char* const* values;
    u8 count;
} LanguageNames;

/**
 * describe built-in detection, editing and highlighting defaults for a language.
 */
typedef struct {
    const char* name;
    LanguageNames extensions;
    LanguageNames filenames;
    LanguageNames interpreters;
    const char* line_comment;
    const char* block_open;
    const char* block_close;
    u8 tab_width;
    const char* indent_unit;
    LexerKind lexer;
    const char* grammar;
} BuiltinLanguage;

/**
 * return the number of immutable built-in language records.
 */
[[nodiscard]] u32 language_defaults_count(void);

/**
 * return the built-in record at index, or null when index is out of range.
 */
[[nodiscard]] const BuiltinLanguage* language_defaults_at(u32 index);

/**
 * find a built-in record by canonical name, or return null when absent.
 */
[[nodiscard]] const BuiltinLanguage* language_defaults_find(ByteSlice name);

/**
 * detect built-in language metadata using basename, extension, then shebang.
 */
[[nodiscard]] const BuiltinLanguage* language_defaults_detect(ByteSlice path, ByteSlice first_line);

/**
 * match an interpreter name against an exact or versioned built-in rule.
 */
[[nodiscard]] bool language_interpreter_matches(ByteSlice name, ByteSlice rule);

/**
 * return the built-in line-comment prefix for a canonical language name.
 */
[[nodiscard]] ByteSlice language_comment(ByteSlice name);

/**
 * return the built-in indent unit for a canonical language name.
 */
[[nodiscard]] ByteSlice language_indent(ByteSlice name);

/**
 * test whether a byte continues an Agda name, so "--" before it is no comment.
 *
 * @param byte first byte after the run of dashes.
 * @return true for name characters, including every non-ASCII byte.
 */
[[nodiscard]] bool language_agda_name(u8 byte);
