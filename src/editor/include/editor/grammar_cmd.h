/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "grammar/catalog.h"
#include "grammar/grammar.h"

/**
 * parameters for loading an installed tree-sitter grammar and optional highlights.
 */
typedef struct {
    GrammarId grammar_id;
    ByteSlice so_path;
    ByteSlice default_hl_path;
    bool report_warnings;
} GrammarLoadSpec;

/**
 * declare a user-configured language and its file matching rules.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param args tokenized command arguments after the command name.
 * @param argc number of entries in args.
 * @return success, invalid on bad usage or syntax, or an allocation error.
 */
[[nodiscard]] ExecStatus gcmd_language(Workspace* workspace, const ByteSlice* args, u32 argc);

/**
 * open a read-only buffer listing built-in lexers and catalogued grammars.
 *
 * @param workspace active workspace where the report buffer is created and focused.
 * @return success or a recoverable allocation or buffer-edit failure.
 */
[[nodiscard]] ExecStatus gcmd_languages(Workspace* workspace);

/**
 * load a compiled tree-sitter shared library and default highlights for a language.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for file reads and compilation temporaries.
 * @param args two-element argument slice giving language name and library path.
 * @param argc number of entries in args.
 * @return success, invalid on usage or load error, or an allocation error.
 */
[[nodiscard]] ExecStatus gcmd_grammar(
    Workspace* workspace,
    Arena* scratch,
    const ByteSlice* args,
    u32 argc
);

/**
 * configure and optionally compile custom highlight queries for a language.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for reading and compiling highlight queries.
 * @param args two-element argument slice giving language name and query path.
 * @param argc number of entries in args.
 * @return success, invalid on usage or query error, or an allocation error.
 */
[[nodiscard]] ExecStatus gcmd_highlights(
    Workspace* workspace,
    Arena* scratch,
    const ByteSlice* args,
    u32 argc
);

/**
 * apply extension and shebang matching rules from a catalog spec when unset.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param grammar_id target language identifier in the workspace registry.
 * @param spec catalog specification supplying default extension and shebang rules.
 * @return success or an error from rule registration.
 */
[[nodiscard]] ExecStatus gcmd_apply_spec_rules(
    Workspace* workspace,
    GrammarId grammar_id,
    const GrammarSpec* spec
);

/**
 * load an installed grammar shared library and its configured or default highlights.
 *
 * @param workspace active workspace owning the grammar registry.
 * @param scratch scratch arena for reading and compiling highlight queries.
 * @param load_spec grammar identifier, shared library path, fallback query path, and warning flag.
 * @return success, invalid on load or query error, or an allocation error.
 */
[[nodiscard]] ExecStatus gcmd_load_installed_spec(
    Workspace* workspace,
    Arena* scratch,
    const GrammarLoadSpec* load_spec
);

#define gcmd_load_installed( \
    workspace_ptr, scratch_ptr, grammar_id_val, so_path_val, hl_path_val, report_warnings_val \
) \
    gcmd_load_installed_spec( \
        (workspace_ptr), (scratch_ptr), \
        &(const GrammarLoadSpec){ \
            .grammar_id = (grammar_id_val), \
            .so_path = (so_path_val), \
            .default_hl_path = (hl_path_val), \
            .report_warnings = (report_warnings_val), \
        } \
    )
