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
- `languages.toml` configuration for languages, servers, formatters and indentation
  (`-Dlanguages_toml`), with reload without restarting.

#### Project

- User documentation under `docs/` and a README.
- `meson install` support for the binary, man page and documentation.
- Continuous integration and release workflows, contribution guide and security policy.

### Fixed

- Layout checkpoints are remapped through change sets and retained for untouched lines.
- Raw byte and control character expansions stay atomic when wrapping.
- Out-of-bounds scratch pointer in the selection stable sort.
- Buffer piece-tree store pointers are rebound when the buffer slab grows.
