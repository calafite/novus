# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

#### Editing core

- Piece-table buffer with persistent AVL tree, paged backing stores and a branching undo history.
- Lossless UTF-8 handling, UAX #29 grapheme segmentation and Unicode 16.0 width tables.
- Multiple selections with selection-first editing: Helix-style word motions, text objects,
  bracket matching, surround edits and a register store.
- Streaming regex engine with reverse search, incremental search, structural select, split,
  keep and remove, and capture substitution.
- Atomic saves with conflict detection, CRLF and BOM preservation.
- Async shell filter pipes.
- Selection-aware `:toggle-comment` uses configured prefixes, stock C, Rust, Python and shell prefixes, and one undo step across multicursor edits.
- Git diff gutter signs (added, modified, removed lines) computed in the background, with the `git_signs` option, `git_sign_baseline` selector (`index` by default or `head` for net changes against `HEAD`), `git_add`, `git_change` and `git_delete` theme slots, and `]g` and `[g` hunk navigation.

#### Interface

- Terminal layer with input decoding, `CSI u` support, OSC 52 clipboard, synchronized output and
  a 24-bit cell differ.
- Soft-wrapped layout, splits, tabs, a tabline, cursorline, indent guides and a powerline
  status line.
- Fuzzy file and buffer picker, file tree sidebar with gitignore support and file operations.
- Command language with an interactive prompt, completion popup (words, paths, commands) and
  auto-pairs.
- Mouse support and `:?` key and command help.
- Theme presets with palette slots.

#### Languages

- Built-in checkpointed incremental lexers for C, shell, Markdown, diff, JSON and TOML, with
  shebang detection.
- Table-driven generic lexer that highlights Python, Rust, Go, JavaScript, TypeScript, YAML,
  Lua, Makefile and SQL out of the box, with multi-line comments and strings carried across
  lines. An installed tree-sitter grammar and the dedicated lexers still take precedence.
- Optional tree-sitter highlighting from user-supplied grammars (`-Dtreesitter`).
- Language server client (`-Dlsp`): diagnostics, hover, navigation, completion, signature help,
  formatting, rename, code actions and inlay hints.
- Hover popup renders the server's markdown: fenced code, inline code, headings, bold, italic and
  lists, wrapped to the popup width.
- Hover text ends with a `[truncated]` line when it is cut at the size limit.
- `languages.toml` configuration for languages, servers, formatters and indentation
  (`-Dlanguages_toml`), with reload without restarting.
- `:config-errors` jumps to the line and column of a `languages.toml` problem and marks each
  entry with a severity glyph (`✗` error, `▲` warning). Misspelled `languages.toml` keys now
  suggest the closest known key (`unknown key; did you mean indent?`). Errors and warnings are
  counted separately in the start-up message, warnings alone no longer read as errors, the
  list ends with `... and N more` when it is capped, and `set noicons` shows `E` and `W`.

#### Project

- User documentation under `docs/` and a README.
- `meson install` support for the binary, man page and documentation.
- Continuous integration and release workflows, contribution guide and security policy.
- clang-format configuration with gradual, changed-files-only adoption tooling and CI check.
- clang-tidy configuration with a changed-files CI job, and a `commit-msg` hook enforcing
  Conventional Commits.
- Changed-source C and header files are checked in CI for valid metadata headers and dates.

#### Recent additions

- `:languages` read-only report for discovering built-in lexers and optional catalog grammars.
- Command, search and filter prompts keep a history of recent entries, recalled with Up and Down.
- Which-key popup listing the continuations of a pending key prefix, and a register preview.
- `:messages` command to review past status messages.
- LSP semantic token highlighting.
- Exact-anchor inlay-hint tooltips and `gd` navigation through hint label-part locations.
- Syntax highlighting for language-tagged fenced code in hover and inlay documentation popups.
- Type and parameter inlay hint labels use their semantic theme colors, with ordinary inlay color fallback.
- `:grammar-install` command and a built-in grammar catalog for tree-sitter onboarding.
- Pinned optional Tree-sitter grammars for Java (`.java`) and Ruby (`.rb` and `ruby` shebangs).
- `:config-errors` opens a location picker; Enter jumps to the offending file and line.
- Quote-aware command-line completion, and `:map` completes action names.

### Changed

- `:lsp-info` reports the originally focused named document's hover and inlay-hint capability state.
- Errors in the rc file are reported with line numbers, and loading continues past them.
- The statusline prioritizes the file path and diagnostics when space is short.
- The file picker respects `.gitignore`.

### Fixed

- Language-tagged hover code keeps multiline lexer state when tab expansion exceeds the lexer line bound.
- `gd` now skips hint targets that cannot be opened or jumped to, then tries the next hint target
  or ordinary definition navigation without leaving an intermediate failure message.
- Layout checkpoints are remapped through change sets and retained for untouched lines.
- Raw byte and control character expansions stay atomic when wrapping.
- Out-of-bounds scratch pointer in the selection stable sort.
- Buffer piece-tree store pointers are rebound when the buffer slab grows.
