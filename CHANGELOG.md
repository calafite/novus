# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- Prebuilt Linux ARM64 (`aarch64`) release binaries.

### Fixed

- Keep `:wq` scoped to the original split and buffer when save callbacks change focus, and preserve
  long Lua and CMake comment openers while toggling ordinary bracket-prefixed comments.
- Ignore fixed-form Fortran continuation records when deciding whether selected comments should be
  removed.
- Selecting a whole large file, or jumping to its end, no longer lays out every line on the way. On a
  file with 10 million lines this froze the editor for more than 50 seconds.
- An edit that runs out of memory now leaves the text as it was. It could delete the old text without
  inserting the new one, and leave the undo history out of step with the buffer.
- Clicking a file in the tree while typing now ends the insert before opening it, as clicking a tab
  does. The editor stayed in insert mode with the old file's undo group still open.
- Refreshing `:plugins` while another split shows it no longer leaves that split's cursor past the end of
  a shorter report. Word completion also follows the new text of `:plugins`, `:inspect` and `:messages`.
- A `:dirty_changed` hook that undo or redo triggers now runs once the cursor is restored, so it can edit or
  open another buffer. It saw a cursor that could lie past the end of the text.
- A plugin hook that runs while you type can edit, save, open a file or run a command. Each of these could
  abort the editor or fail, because the insert's undo group was still open.
- Dragging the mouse left in Insert mode puts the cursor under the pointer. It stayed where the button was
  pressed. A drag also no longer selects past the end of text that got shorter since the press.
- A plugin hook may close or open buffers while a command opens, closes, reloads or splits one. The command
  went on with a buffer that no longer existed, which could abort the editor.
- Cancelling a search or selection prompt after a hook or a finished filter shortened the text no longer
  scrolls past its end or puts the cursor inside a character.
- `:dirty_changed` hooks now run when an edit first makes a buffer unsaved. They ran only on undo, redo and
  save, and by mistake after an insert that typed nothing. Such a hook may also close the buffer.
- A `:buf_saved` hook that opens many buffers during `:w name` no longer leaves the save using memory that
  was already freed.
- Clicking a split or a tab while typing no longer aborts the editor when a plugin hook closes that split or
  buffer as the insert ends.
- A hook that runs `:s` when another `:s` changes the buffer no longer leaks memory or stops its own
  substitution halfway.
- Text pasted while the file tree has the keyboard no longer goes into the buffer. It did when a plugin opened
  the tree in Insert mode.
- Opening a prompt from the file tree while the editor is in Insert mode now ends the insert. Cancelling the
  prompt used to leave Normal mode with an empty selection.
- Running out of memory while a report such as `:messages` is written no longer makes the next edit of that
  buffer abort the editor.
- With `undo_limit` set, an edit that was already made is no longer reported as failed when the clean-up after
  it runs out of memory. Highlighting and language servers were not told about that edit.
- A plugin that sets `cursor=` or `set_selections` to an offset inside a character now gets the start of
  that character. Typing there used to split it into invalid bytes.
- Moving up or down after a plugin moved the cursor starts from the new column instead of the old one.
- The report `:lsp-info` opens no longer counts as an unsaved buffer.
- A rename or other language server edit across files is stopped with a message, instead of aborting the
  editor, when a plugin hook closes one of the files midway.
- Running out of memory during a plugin or language server edit leaves the text as it was, and the next edit
  of that buffer no longer aborts the editor.
- With `undo_limit` set, editing a buffer with many pieces no longer rebuilds its whole piece tree at nearly
  every keystroke.
- Surrounding text, or changing and deleting a surrounding pair, that runs out of memory now leaves the text
  and the selections as they were. It left the edit half done and its undo group open.
- When updating one split after an edit runs out of memory, the other splits that show the buffer are still
  updated. Their cursors could stay past the end of the text.
- Deleting, changing, pasting, replacing, indenting, opening a line, filtering, `:s`, reverting a hunk or
  entering Insert mode leaves the text as it was when memory runs out. The edit stayed unfinished, and the
  next command of a plugin that caught the error could abort the editor.
- `:dirty_changed` hooks also run when surrounding text, or changing or deleting a pair, makes a saved
  buffer unsaved.
- A filter that a `:dirty_changed` hook starts while another filter's result is being applied is refused
  with a message. It was accepted and then dropped without a word.
- When many cursors move while memory has run out, the selections are still put in order and merged. They
  could be left unsorted, which broke the next edit.
- A search, a shell filter or a project search that runs out of memory partway now stops. It used to stay
  active and fail again on every following step.
- Running out of memory on a key, a paste, a redraw or background work no longer closes the editor and loses
  unsaved work. It shows "out of memory" and stays open, so the text can still be saved.
- Moving cursors into each other while memory runs out keeps them sorted and merged. They used to stay out
  of order, which later commands do not expect.
- Adding cursors on other lines or from search matches changes nothing when memory runs out. It used to keep
  some of the new cursors, out of order.
- Previewing, staging or reverting a git hunk with unsaved changes, or after the file changed on disk, no
  longer acts on the wrong lines: the commands now ask you to save or reload first.
- Reverting a git hunk in a file with CRLF line endings or a byte order mark no longer adds stray carriage
  returns or a second mark to the text.
- Accepting a completion or snippet when memory runs out no longer leaves the cursors inside the wrong text.
- Typing or deleting at several cursors keeps every cursor in its place when memory runs out partway.
- Resizing the terminal when memory runs out no longer closes the editor, and the new size is applied once
  memory is back.
- Reloading a file while memory runs out no longer leaves cursors past the end of the new text.
- Word completion no longer fails or offers broken words after memory ran out during an earlier edit.
- Renaming a saved `*plugins*` or other report buffer's file in the file tree no longer ends the session.
  The first save of such a buffer now records the file it wrote.
- Renaming or deleting a folder in the file tree now ignores report buffers that were never saved. Renaming
  the folder Novus runs in with `*plugins*` open could end the session.

### Changed

- Typing with many cursors is far faster: all edits of a keystroke now reach the buffer as one batch. With
  100,000 cursors a key takes about 0.03 to 0.07 s, where it took 1 to 5 s.
- Tab with many cursors on one long line no longer measures the line again for every cursor.
- Opening large files is faster: line-ending detection searches for line breaks instead of testing
  every byte. A 724 MiB log opens in about 0.5 s instead of 0.7 s.
- Prebuilt Linux binaries need only glibc 2.28, so they also run on Debian 10, Ubuntu 20.04 and RHEL 8.
  They needed glibc 2.38.

## [0.3.1] - 2026-12-30

### Added

- Terminal-independent `--help` and `--version` output, a first-run help hint,
  and installed third-party notices.
- File detection, indentation and comment toggling for 37 more languages and file types, among them
  Java, C#, Kotlin, Swift, Ruby, PHP, Haskell, HTML and CSS. See
  [docs/languages.md](docs/languages.md).
- Built-in generic highlighting for Zig, Odin, CMake, Gleam, Julia, Pascal, Agda, Ada, Fortran and
  Scheme, with matching file detection, comment and indentation defaults.
- Snippets, accepted by typing `@name` in Insert mode: `Novus.snippet`, `Novus.snippet_file`, and
  `Novus.snippet_dir`, plus a `snippets/` folder in the config directory whose files are loaded as
  snippet text at startup. See [docs/plugins.md](docs/plugins.md#snippets).
- Ruby primitives `Novus.time`, `Novus.read` (read-only, 1 MiB cap), `Novus.list_dir`,
  `Novus.language_for`, `Novus.config_dir`, and `Novus::Buffer#language`.
- Example plugin `docs/examples/plugins/headers.rb`.
- Time limits for Ruby code: snippet blocks and event hooks are stopped after 2 seconds of processor
  time, everything else after 10. See [docs/plugins.md](docs/plugins.md#time-limits).
- Option `clipboard`: plain `y` also copies to the system clipboard.

### Fixed

- Make the `:languages` report clean after opening it.
- Keep editable file contents in owned memory so external truncation cannot crash the editor.
- Reject special files on save without waiting for a FIFO reader.
- Go, JavaScript and TypeScript buffers use `//` for comment toggling without language configuration.
- Reading a FIFO reports an error instead of blocking the editor.
- A Ruby error inside a nested `:eval` no longer unwinds past the editor code that ran it.
- Publish new saves without replacing names created concurrently; file-tree moves use the same
  protection where atomic no-replace rename is supported.
- Keep a synced recovery copy while rewriting hard-linked or extended-attribute files in place.
- Report failed directory syncs after replacement as durability warnings.
- Refuse tree changes that would invalidate open paths through symlinks or `..`.
- Build bundled mruby when the C compiler runs through a launcher such as ccache.
- Report workspace path-resolution allocation failures instead of risking duplicate buffers.

### Development

- Validate pull request titles and descriptions in CI.
- Split buffer and workspace responsibilities into smaller modules and enforce a 1,200-line
  budget for new production C files and headers.

## [0.3.0] - 2026-12-29

### Added

#### Features and commands

- Workspace live grep (`Space /`, `:grep [pattern]`) running asynchronously with a 512 KiB per-file
  read limit and 2,000-match cap, alongside syntax-highlighted picker previews capped at 64 KiB.
- Non-recursive tree-sitter structural selections (`Alt-o`/`Alt-i` expand and shrink in Normal and
  Select modes), AST text objects for functions, classes, and parameters
  (`maf`/`mif`/`mac`/`mic`/`maa`/`mia`), and function/class motions (`]f`/`[f`/`]c`/`[c`).
- Interactive git hunk preview, stage, and revert (`Space g p`/`s`/`r`, `:git-preview`,
  `:git-stage`, `:git-revert`) rendered as a floating diff popup at overlay priority 35.
- Live `:inspect [all|buffers|commands|bus|overlays|lsp|grammars|plugins]` command opening a
  read-only `*inspect*` scratch buffer with live editor state.
- Full embedded `mruby 4.1.1` plugin system (`-Dmruby=enabled`, disabled via `-Dmruby=disabled`):
  - Object model (`Novus::Buffer`, `Novus::View`, `Novus::Selection`, `Novus::Event`,
    `Novus::Plugin`) with undo-grouped transactions and `replace_selections`.
  - Scoped keymaps (`Novus.map`/`Novus.unmap` with prior-binding restore), fuzzy picker integration
    (`Novus.pick`), and dynamic command removal.
  - `PluginManager` lifecycle with lexicographic discovery (`plugins/*.rb` and
    `plugins/<name>/init.rb` before `init.rb`), canonicalized `require_relative` confined to each
    plugin's root directory, atomic rollback on load errors, hot-reload preserving options without
    duplicate hooks, and `:plugins`, `:plugin-load`, `:plugin-unload`, `:plugin-reload`, `:eval`,
    and `:ruby-load`.
  - Authoring guide ([docs/plugins.md](docs/plugins.md)) and continuously tested example plugins
    (`docs/examples/plugins/word_count.rb`, `docs/examples/plugins/todo_picker.rb`).

#### Architecture, build, and testing

- `WsBus` reentrancy-safe workspace lifecycle event bus (`src/editor/src/ws_bus.h`) with 9 typed
  events and 5 built-in subscribers (`gitsigns`, `tree`, `words`, `complete`, `githunk`).
- Late-bound `CommandRegistry` (`src/editor/src/cmd_registry.h`) managing 57 built-in commands with
  owned string copies, dynamic-only replacement/removal protecting built-ins, and `EX_CMD_RAW_TAIL`.
- Unified `OverlayStack` (`src/editor/src/overlay.h`) providing priority-ordered input dispatch
  and z-order rendering across 7 overlays (`signature`, `completion`, `hover`, `githunk`,
  `which_key`, `prompt`, `picker`).
- 14th acyclic Meson static library `novus_script` (`src/script/`) with segregated `ScriptPort`,
  out-of-tree `mruby 4.1.1` build (`MRB_NO_STDIO`, minimal gem set without IO or sockets,
  vendored Prism), `mrb_basic_alloc_func` override backed by Novus's `Allocator` via `MrbAllocHdr`,
  and `-Dmruby=disabled` stub (`src/script/src/stub.c`).
- Direct `argv` child spawning via `process_spawn_argv` (`src/core/include/core/proc.h`).
- Unit tests `ws_bus`, `cmd_registry`, `overlay`, `inspect`, `script`, `script_off`, `plugins`,
  `grep`, `grammar_select`, and `githunk`, plus 71st encapsulation probe covering `novus_script`.
- Architecture decision record [0014](docs/adr/0014-workspace-bus-registries-overlays-and-mruby.md)
  and updated C4, arc42, command, keybinding, building, testing, and contributor documentation.

### Changed

- CI build and `clang-tidy` jobs (and release builds) install `ruby` and `bison` for `mruby`, and
  the `gcc-14 minimal` matrix job disables scripting with `-Dmruby=disabled`.
- Ex command dispatch and command-line prefix completion route through `CommandRegistry`; overlay
  keyboard dispatch and rendering route through `OverlayStack` while `INPUT_EVENT_MOUSE` stays in
  `editor_dispatch.c` for hit-map fidelity.
- Enabled `misc-include-cleaner` as a hard error in `.clang-tidy` (`MissingIncludes: false`,
  `UnusedIncludes: true`, narrow `IgnoreHeaders` for opaque-ADT completion headers) and removed 33
  unused includes across 25 files.

### Fixed

- Preserved exact EOF trailing newlines in `:git-revert` via per-side `old_no_nl`/`new_no_nl`
  tracking in `gitdiff`.
- Bounded git subprocess stream draining (`GITHUNK_DRAIN_CHUNKS`), terminated immediately on stdout
  overflow, and guarded monotonic elapsed-time arithmetic.
- Hardened embedded mruby scripting and plugin management: exception-safe `Novus.plugin`
  construction, `ByteBuffer`-to-`String` conversion, real exception reporting under
  `mrb_protect_error`, allocator preservation on GC unregister, 4 MiB script file size cap, 65,536
  item collection caps for `Novus.pick`, `apply_edits`, and `set_selections`, reentrancy-safe plugin
  reload/begin with transactional pre-allocation, failed `require_relative` rollback, eval-owned
  command protection, broken `init.rb` symlink skipping, and startup discovery error preservation.
- Made grep snippet truncation and preview header slicing UTF-8-safe, added time-bounded resumable
  grep regex scanning, and invalidated preview caches using monotonic `buffer_edit_rev` plus disk
  `mtime` and `size` checks.

## [0.2.0] - 2026-12-28

### Added

#### Editing and interface

- Selection-aware `:toggle-comment` using configured comment prefixes, stock C, Rust, Python, and
  shell prefixes, and one undo step across multicursor edits.
- Git diff gutter signs (added, modified, removed lines) refreshed in the background, with the
  `git_signs` option, `git_sign_baseline` (`index` by default or `head` for net changes against
  `HEAD`), `git_add`, `git_change`, and `git_delete` theme slots, and `]g`/`[g` hunk navigation.
- Command, search, and filter prompt history recalled with Up and Down.
- Which-key popup listing pending key prefix continuations, plus a register preview.
- `:messages` command to review past status and error messages.
- Quote-aware command-line completion, and `:map` action-name completion.

#### Languages and configuration

- Table-driven generic lexer highlighting Python, Rust, Go, JavaScript, TypeScript, YAML, Lua,
  Makefile, and SQL out of the box, carrying multi-line comments and strings across lines while
  giving precedence to installed tree-sitter grammars and dedicated lexers.
- Hover popup markdown rendering for fenced code, inline code, headings, bold, italic, and lists,
  wrapped by grapheme cluster and display width, ending with `[truncated]` when cut at the limit.
- Syntax highlighting for language-tagged fenced code in hover and inlay documentation popups.
- LSP semantic token highlighting.
- Exact-anchor inlay-hint tooltips, semantic theme colors for type and parameter hints (falling
  back to the ordinary inlay color), and `gd` navigation through hint label-part locations.
- `:grammar-install` command and built-in grammar catalog, including pinned optional tree-sitter
  grammars for Java (`.java`) and Ruby (`.rb` and `ruby` shebangs).
- `:languages` read-only discovery report for built-in lexers and optional catalog grammars.
- Structured `:config-errors` location picker jumping to the file, line, and column of each issue,
  with severity glyphs (`✗` error, `▲` warning; `E` and `W` under `set noicons`), closest-key
  suggestions for unknown `languages.toml` keys, separate error and warning counts at startup, and
  a `... and N more` marker when capped.

#### Architecture, build, and tooling

- 13 acyclic per-layer Meson static libraries enforced by `tools/check_conventions.py --all --check-dag`.
- Opaque forward-declared ADTs across all modules (including full `Lsp` opacity), backed by
  explicit `Allocator` dependency injection (`allocator_heap()`, `allocator_from_arena()`, and the
  `no-ambient-heap` gate).
- `ByteBuffer` growable byte container replacing the removed `HeapBuf`.
- `FaultAllocator` harness (`tests/unit/fault_allocator.h`) and `oom` allocation-failure sweep
  suite (`tests/unit/test_oom.c`).
- Segregated ports and polymorphic interfaces (`TextSource`, `HighlightProvider`, `BufferObserver`,
  `LspHostPort`, `ConfigPort`, and `AppHostPort`), explicit FSM transitions, and shared Liskov
  contract suites (`tests/unit/contract_test_util.h`).
- `Workspace` decomposition into opaque `Session` and `MsgLog` records, with
  `src/editor/include/editor/app.h` as the sole public header of `novus_editor`.
- POSIX signal-pipe plumbing isolated in `src/term/src/tty_signal.c`, leaving `tty.c` free of
  mutable globals.
- Deterministic headless event-loop test suite (`tests/unit/test_app_loop.c`) driving
  `app_run_with_host` through `AppHostPort`.
- Default `buildtype=release` and `b_ndebug=if-release` configuration, maximum supported strict
  warning flags in `meson.build`, `-fvisibility=hidden`, and 70 public-header encapsulation probes
  in `tools/check_encapsulation.py`.
- Enabled `bugprone-branch-clone`, `misc-use-internal-linkage`, and
  `bugprone-easily-swappable-parameters` (`MinimumLength: 3`) in `.clang-tidy`.
- `clang-format` changed-files check, `clang-tidy` changed-files CI job, `commit-msg` hook
  enforcing Conventional Commits, and CI validation of source metadata headers and dates.
- Architecture decision records 0001 through 0013, C4 diagrams, arc42 map, and contributor guides
  under `docs/`.

### Changed

- `:lsp-info` reports the originally focused named document's hover and inlay-hint capability state.
- Errors in the `rc` file are reported with line numbers, and loading continues past them.
- The statusline prioritizes file path and diagnostics when space is short.
- The file picker respects `.gitignore`.
- Default Meson builds now use `buildtype=release` (`-O3`, `-DNDEBUG` via `b_ndebug=if-release`).

### Fixed

- `flush_pending_esc` sets `needs_render` when dispatching a standalone Escape so the frame redraws.
- Release-only unused symbols under `-DNDEBUG` eliminated, and strict compiler warnings resolved
  across source and test files.
- CI `clang-tidy` job builds its compilation database with matching `clang-21`.
- Language-tagged hover code keeps multiline lexer state when tab expansion exceeds the lexer line
  bound.
- `gd` skips hint targets that cannot be opened or jumped to quietly, then tries the next hint
  target or ordinary definition navigation.
- Markdown hover fence sizing, line caps, grapheme wrapping, and UTF-8 cuts hardened.
- Key validation stays active in release builds.
- Release builds compile cleanly with `-Db_ndebug=true`.
- Implicit conversion issues in piece-tree cursor depth and surround target flags resolved, and
  interrupted reads and stream-state termination handled in the `fake_lsp` fixture.

## [0.1.0] - 2026-12-06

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

[Unreleased]: https://github.com/calafite/novus/compare/v0.3.1...HEAD
[0.3.1]: https://github.com/calafite/novus/compare/v0.3.0...v0.3.1
[0.3.0]: https://github.com/calafite/novus/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/calafite/novus/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/calafite/novus/releases/tag/v0.1.0
