# Glossary

Domain terms as Novus uses them. Each entry is a short definition with a pointer to the place that explains it; the glossary does not restate the design. See [DESIGN.md](../DESIGN.md) for the architecture and [arc42-map.md](architecture/arc42-map.md) for where each concern lives.

**Add-buffer page.** A fixed-size block (such as 64 KiB) that receives newly typed or pasted text. Pages never move, so byte slices stay valid. See [ADR-0003](adr/0003-arena-slab-paged-memory-model.md).

**Allocator.** The explicit `(vtable, context)` interface used by every library subsystem to allocate, resize, and free memory without calling global heap wrappers directly. See [ADR-0010](adr/0010-opaque-adts-and-allocator-interface.md) and [ADR-0013](adr/0013-session-decomposition-allocator-di-and-app-port.md).

**Anchor / head.** The two byte offsets of a selection. The head is the end motions move; the anchor stays fixed in Select mode. Both are gap positions between bytes. See [editing](editing.md).

**AppHostPort.** The segregated host port decoupling the event loop from POSIX TTY, monotonic clock, and ambient heap calls so tests can drive `app_run_with_host` headlessly. See [ADR-0013](adr/0013-session-decomposition-allocator-di-and-app-port.md).

**Arena.** A bump allocator whose contents are released all at once. Novus has a per-frame scratch arena that resets after rendering. See [ADR-0003](adr/0003-arena-slab-paged-memory-model.md).

**Buffer.** The text of one file or scratch document: piece storage, the current tree root, undo history, file metadata and lexer checkpoints. Distinct from a *view*. See [files-and-buffers](files-and-buffers.md).

**BufferObserver.** The attachable callback interface that lets a buffer broadcast change sets, undo steps, and save events without manual fan-out in the editor. See [ADR-0012](adr/0012-buffer-observer-and-polymorphic-sources.md).

**ByteBuffer.** The opaque, allocator-backed growable byte container that replaces the removed `HeapBuf`. See [ADR-0010](adr/0010-opaque-adts-and-allocator-interface.md).

**Change set.** The ordered `(pos, deleted_len, inserted_len)` triples of one committed transaction, used to remap every stored position. See [ADR-0002](adr/0002-change-sets-and-position-mapping.md).

**Checkpoint.** See *lexer checkpoint*.

**Command line.** The `:` prompt. The same command parser reads the `rc` file. See [commands](commands.md) and [configuration](configuration.md).

**CommandRegistry.** The table of ex commands, both built-in and added at run time by plugins. The `:` prompt runs and completes commands from it. See [ADR-0014](adr/0014-workspace-bus-registries-overlays-and-mruby.md).

**Completion popup.** The overlay that lists candidates from LSP, buffer words and paths in Insert mode, and commands and paths on the command line. See [completion](completion.md).

**Diagnostic.** An error or warning published by a language server, shown as an underline and gutter mark. See [lsp](lsp.md).

**Event loop.** The single-threaded `poll` loop that services terminal input, signals and child-process pipes. See [ADR-0007](adr/0007-single-threaded-event-loop-and-lsp-client.md).

**Filter.** An external command run on each selection through `|` (or inserted with `!`), as an asynchronous child process. See [commands](commands.md).

**Frame arena.** The scratch arena of one event-loop iteration. Nothing allocated in it may outlive the frame.

**Generation.** A monotonically increasing stamp on undo groups. Nodes of the open generation mutate in place; older nodes are path-copied. See [ADR-0001](adr/0001-piece-table-and-branching-undo.md).

**Grammar.** A compiled tree-sitter parser (shared object) for one language, loaded with `dlopen`, plus its highlight query. See [languages](languages.md) and [ADR-0005](adr/0005-tree-sitter-optional-via-dlopen.md).

**Grapheme cluster.** A user-perceived character, which may be several codepoints (emoji sequences, combining marks). Cursor motion moves by grapheme. See [DESIGN.md](../DESIGN.md), "Lossless UTF-8 & Embedded Unicode Tables".

**Highlight query.** A tree-sitter query file (`highlights.scm`) whose captures are mapped to theme faces.

**HighlightProvider.** The polymorphic budgeted highlighting interface shared by built-in lexers, tree-sitter grammars, and the composite editor highlighter. See [ADR-0012](adr/0012-buffer-observer-and-polymorphic-sources.md).

**Jump list.** The history of positions visited by jumps such as go-to-definition, remapped through change sets.

**Lexer.** A built-in state machine that highlights a language line by line. Six languages have a dedicated lexer; nine more share a table-driven one. See [ADR-0006](adr/0006-builtin-lexers-and-treesitter-highlighting.md).

**Lexer checkpoint.** A stored line state at a periodic line interval (for example every 64 lines). Re-lexing resumes from the nearest valid checkpoint and stops early when a recomputed state equals the stored one (*convergence*).

**Line state.** A 32-bit handle into a per-buffer intern table describing the lexer context at the end of a line.

**LSP.** Language Server Protocol: JSON-RPC between the editor and a language server process. See [lsp](lsp.md) and [ADR-0007](adr/0007-single-threaded-event-loop-and-lsp-client.md).

**Mark.** A saved position that is remapped through change sets.

**Mode.** The current interpretation of keys: Normal, Select, Insert, Command, Picker, or a prefix menu. See [editing](editing.md).

**Multi-selection.** A view's sorted set of non-overlapping selections, all acted on by the same command. See [editing](editing.md).

**Nerd Font.** A patched font with icon glyphs. Novus uses them by default and has an ASCII fallback (`set noicons`). See [appearance](appearance.md).

**OSC 52.** The terminal escape sequence used to write to (and try to read from) the system clipboard. See [troubleshooting](troubleshooting.md).

**OverlayStack.** The prioritized set of floating layers (completion, hover, prompt, picker, ...). Input goes to the highest layer first; drawing runs from lowest to highest. See [ADR-0014](adr/0014-workspace-bus-registries-overlays-and-mruby.md).

**Picker.** The fuzzy-search overlay for files, buffers and LSP results. See [files-and-buffers](files-and-buffers.md).

**Piece table.** A text representation as a sequence of pieces, each a slice of the immutable original store or an add-buffer page. See [ADR-0001](adr/0001-piece-table-and-branching-undo.md).

**PikeVM.** The lockstep NFA interpreter used by Novus's regex engine, with `O(m * n)` worst-case time. See [DESIGN.md](../DESIGN.md).

**PluginManager.** The record of loaded Ruby plugins and of the commands, event hooks and key maps each one owns, so that unloading a plugin removes them. See [plugins](plugins.md) and [ADR-0014](adr/0014-workspace-bus-registries-overlays-and-mruby.md).

**Powerline.** The status bar style made of colored, separated segments (mode, branch, diagnostics, breadcrumb, position). See [appearance](appearance.md).

**Prefix menu.** A key that opens a menu of follow-up keys: `g` (goto), `m` (match), `Space` (leader), `Ctrl-w` (window), `]` (next), `[` (previous) and `Space g` (git hunks).

**Primary selection.** The selection that carries the hardware cursor and that single-valued operations use.

**rc.** The startup file of ex commands (`~/.config/novus/rc`). See [configuration](configuration.md).

**Register.** A named store for yanked text; `+` uses the system clipboard through OSC 52. See [editing](editing.md).

**Resumable step function.** A long operation (search, re-lexing, re-parsing) that does a time-budgeted amount of work per loop iteration and can be cancelled with `Ctrl+c`.

**Revision / undo group.** The set of edits between two commit points (leaving Insert mode, or one Normal-mode command), stored as one node of the undo tree.

**ScriptPort.** The set of callbacks through which `novus_script` reaches buffers, views, UI and plugins without depending on the editor. See [ADR-0014](adr/0014-workspace-bus-registries-overlays-and-mruby.md).

**ScriptVm.** The opaque, lazily started mruby interpreter that runs `init.rb`, plugins and `:eval`. See [plugins](plugins.md) and [ADR-0014](adr/0014-workspace-bus-registries-overlays-and-mruby.md).

**Selection.** A half-open byte range `[min(anchor, head), max(anchor, head))` on which commands act. Novus selects first and then acts. See [editing](editing.md).

**Session.** The opaque record extracted from `Workspace` that owns open buffers, views, and the split tree. See [ADR-0013](adr/0013-session-decomposition-allocator-di-and-app-port.md).

**Slab.** A contiguous growable array of fixed-size nodes addressed by 32-bit index, where `0` is the null sentinel. See [ADR-0003](adr/0003-arena-slab-paged-memory-model.md).

**Snippet.** Text inserted by typing `@name` in Insert mode, produced by a Ruby block or read from a file. See [plugins](plugins.md#snippets).

**Text object.** A structural span chosen with `i`/`a` after `m` (word, brackets, quotes, function, ...). See [editing](editing.md).

**TextSource.** The polymorphic read interface letting regex, grammar, layout, and LSP mirror code read text ranges, chunks, lines, and UTF-8 boundaries without depending on `PieceTree`. See [ADR-0012](adr/0012-buffer-observer-and-polymorphic-sources.md).

**Tree-sitter.** The incremental parsing library used for user-configured grammars. See [ADR-0005](adr/0005-tree-sitter-optional-via-dlopen.md).

**Undo tree.** The branching history of frozen tree roots and change sets; undoing and then editing starts a new branch.

**View.** A scroll viewport plus a selection set onto a buffer. Several views can show one buffer. Views are arranged in a binary split tree. See [files-and-buffers](files-and-buffers.md).

**Width mode.** How the terminal's display width of emoji and ZWJ sequences is treated (`unicode` or `legacy`), probed at startup and settable with `set width_mode`. See [troubleshooting](troubleshooting.md).

**WsBus.** The synchronous bus on which the workspace announces events such as a buffer being opened or saved, or the theme changing. See [ADR-0014](adr/0014-workspace-bus-registries-overlays-and-mruby.md).

**`<XX>` raw byte.** How an invalid UTF-8 byte is shown: four cells wide, one byte in the buffer, written back unchanged on save.

**Workspace.** The top-level editor state owning the `Session` (buffers, views, splits), `MsgLog`, settings, and UI controllers. See [ADR-0013](adr/0013-session-decomposition-allocator-di-and-app-port.md).
