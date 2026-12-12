# Novus Architecture & Implementation Plan

Novus is a selection-first modal text editor for POSIX systems written in pure C23 with all core editor, buffer, and terminal subsystems implemented first-party (no `ncurses` or external UI/buffer frameworks). It combines Helix-inspired multi-selection ergonomics with a hybrid-persistent AVL piece table, lossless UTF-8 grapheme segmentation, a streaming linear-time regular expression engine, incremental state-machine syntax lexers, and a synchronized 24-bit terminal compositor.

## Architectural Decisions Summary

| Area | Design Choice | Rationale |
| :--- | :--- | :--- |
| Editing Model | Selection-first (`select` then `act`) with multi-selection from day one | Eliminates operator-motion combinatorics and treats single-cursor and multi-cursor edits uniformly |
| Keybinding Ergonomics | Helix-inspired modal bindings (`v` sticky extend, `g`/`m`/`Space` prefix menus) | Preserves tactile Vi navigation while avoiding heavy reliance on terminal `Alt` chords |
| Language & Dependencies | Pure C23 on POSIX (Linux, BSD, macOS); first-party core logic, vetted libraries for non-core formats plus the tree-sitter runtime for user grammars | Retains full control over buffers, selections, and terminal protocols while avoiding reinventing commodity parsers like JSON or general-purpose incremental parsing |
| Build & Verification | Meson + Ninja with unit tests and a seeded randomized property fuzzer | Built-in sanitizer support and automated invariant verification against a flat reference buffer |
| Memory Management | Arenas, paged text chunks, and typed slab pools with 32-bit indices | Halves tree link overhead compared to 64-bit pointers, improves cache locality, and enables instant bulk cleanup |
| Text Buffer & Undo | Piece table indexed by a hybrid-persistent AVL tree with branching undo and per-revision change sets | `O(log n)` edits and line lookups, minimal node churn while typing, `O(1)` timeline switching, and change sets that remap every view, lexer checkpoint, and pending filter |
| Text Encoding | Lossless UTF-8 with compiled-in UAX #29 grapheme and column-width tables | Accurate multi-codepoint emoji and CJK cursor movement without corrupting stray invalid bytes on save |
| Terminal Stack | 2D cell-grid diffing, 24-bit RGB, synchronized output, Kitty `CSI u`, OSC 52 | Flicker-free rendering, unambiguous key chords, and zero-dependency clipboard support over SSH/tmux |
| Workspace | Multi-buffer session, binary split tree of soft-wrapping views, built-in fuzzy picker | Self-contained multi-file workflow where multiple views can inspect independent parts of one buffer |
| Search & Splitting | Streaming Thompson NFA / PikeVM engine with literal prefix acceleration | Guaranteed `O(m * n)` execution directly across piece spans with capture groups for `s`/`S` selection ops |
| Syntax Highlighting | Hand-written incremental C23 state-machine lexers with line checkpoints, plus user-configured tree-sitter grammars | Microsecond re-lexing for the built-in languages (C/C++, Shell, Markdown, Diff, JSON/TOML); any other language (Rust, Go, ...) through a grammar and highlight query named in the config |
| Config & Commands | Unified command parser shared by `.config/novus/rc` and interactive `:` prompt | One small parser handles startup options, key remaps, and 24-bit color palettes |
| External Tooling | Asynchronous Unix shell pipes (`\|` and `!`) and a config-driven Language Server Protocol client, both over `poll` | Composable text transformations plus diagnostics, navigation, completion, and formatting from any language server, without freezing the UI |
| File Persistence | Smart atomic rename with inode-preserving fallback, zero `.swp` files | Protects files against truncated writes on crash while respecting symlinks, hardlinks, and clean directories |

---

## System Architecture & Event Pipeline

Novus runs on a single-threaded, non-blocking POSIX `poll` loop. Terminal input bytes, window-resize signals (delivered via a self-pipe or `ppoll` signal mask), and stdout/stderr pipes from asynchronous shell filters all feed the central dispatcher without background thread locking.

```mermaid
flowchart LR
    subgraph IO["POSIX Event Loop (poll)"]
        TTYIn["Terminal Stdin"]
        Sig["Signals (Resize / Child)"]
        PipeIO["Async Filter Pipes"]
    end

    subgraph Input["Input & Command Layer"]
        Decode["Key Decoder (CSI-u & VT)"]
        Modal["Modal Keymap & Prefix Tree"]
        Cmd["Unified ':' Command Parser"]
    end

    subgraph Core["Workspace & Buffer Engine"]
        Views["Split Tree & View Selections"]
        AVL["Hybrid-Persistent AVL Piece Table"]
        Undo["Branching Undo Tree"]
        Regex["Streaming PikeVM Regex"]
    end

    subgraph Render["Presentation Pipeline"]
        Lex["Checkpointed Syntax Lexers"]
        Comp["2D Cell Grid Compositor"]
        Diff["Grid Differ & Sync ANSI Output"]
    end

    TTYIn --> Decode --> Modal
    Modal --> Cmd
    Modal --> Views
    Cmd --> Views
    Sig --> Comp
    PipeIO --> Views
    Views <--> Regex
    Views --> AVL
    AVL <--> Undo
    Views --> Comp
    AVL --> Lex --> Comp --> Diff
```

Strict separation exists between **buffers** and **views**. A buffer owns raw piece storage, the active AVL root, the branching undo history, file metadata, and syntax checkpoints. A view owns a scroll viewport and a sorted set of selections referencing a buffer. Splitting a window onto an existing buffer allocates a new view with its own independent multi-cursor state while sharing the underlying text tree and lexer cache.

---

## Memory Model

First-party C23 control lets every subsystem match its allocator to the actual lifetime of its data rather than scattering general-purpose heap allocations across tree nodes and temporary strings.

AVL piece nodes and undo-tree nodes live inside contiguous, dynamically grown slab arrays per buffer and reference children via 32-bit unsigned indices (`0` reserved as the null sentinel, supporting up to `2³² - 1` nodes). Replacing two 64-bit child pointers with two 32-bit indices trims 8 bytes from every tree node, keeps sibling nodes packed in CPU cache lines during `O(log n)` traversals, and lets buffer closure release the entire slab in constant time.

Newly typed or pasted text appends into fixed-size memory pages (such as 64 KiB blocks). A paste larger than one page receives a dedicated page sized to fit it. Existing pages never reallocate or move, ensuring byte slices remain valid for the entire lifetime of the buffer and every undo branch.

Each iteration of the main event loop provides a bump-allocated scratch arena that resets to offset zero once the frame finishes rendering. Temporary regex NFA thread lists, fuzzy-picker candidate scores, formatted statuslines, and command-line tokens allocate in `O(1)` pointer bumps with zero individual cleanup calls. Nothing allocated in the frame arena may be referenced after its frame ends: state that outlives a frame (the previous cell grid, picker result lists, the last search pattern, suspended long-running operations) lives in storage owned by its workspace, buffer, or view.

### Node Reclamation

Superseded piece nodes are not freed individually, because any node stamped with a frozen generation may still be reachable from an undo-tree root. Each undo group costs `O(log n)` path-copied nodes (typically 1–2 KiB). Nodes stamped with the *open* generation that become unreachable during that generation (through rotations or deletions) were never visible to any frozen root, so they return immediately to a slab free list.

Undo history is retained for the life of the buffer by default. `set undolimit N` prunes the oldest undo groups; when the slab has doubled in size since the last pass, an iterative mark-compact pass copies the nodes reachable from the surviving undo roots into a fresh slab and remaps their indices.

---

## Hybrid-Persistent AVL Piece Table & Undo Tree

### Backing Stores & Node Summaries

When opening an existing file, small and medium files read into an immutable contiguous allocation, while large files above a configurable threshold map read-only pages into memory. All subsequent insertions append to the paged add buffer.

At load, the original store is split into pieces of at most 64 KiB, cut at `LF` boundaries where possible and never inside a codepoint. Add-buffer pieces obey the same bound, so oversized pastes span several pieces. Because pieces have bounded size, the 32-bit per-piece length stays sufficient and a line lookup scans at most one bounded piece after the tree descent.

Each node in the AVL tree represents a contiguous byte slice in either the original store or an add-buffer page, paired with cached subtree aggregates:

- The piece's own source location, byte length, and `LF` count
- Total byte length of the subtree (64-bit, so buffers are not capped at 4 GiB)
- Total line-break count (`LF` count, tracking `CRLF` cleanly at line rendering and save time)
- Subtree height / balance factor and transient transaction stamp

Because AVL rotations maintain strict height bounds of at most `1.44 log₂(n)`, locating the piece containing an arbitrary byte offset or jumping directly to line `L` takes `O(log n)` integer comparisons down the tree plus a scan of at most one bounded piece.

A mapped file that another process truncates raises `SIGBUS` on access. That case is unrecoverable: the crash handler restores the terminal and reports the path before terminating (see Terminal Rendering & Input Protocols).

> [!IMPORTANT]
> Edits snap to codepoint boundaries: an insertion or deletion never splits a valid multi-byte UTF-8 sequence. This keeps edit positions meaningful, but it does **not** make piece boundaries decoding boundaries. A deletion can join a stray lead byte in one piece to continuation bytes in another, and grapheme clusters routinely span pieces. The UTF-8 decoder, grapheme iterator, and regex engine therefore read through a piece-spanning cursor and never assume that a piece starts a codepoint or a cluster.

### Hybrid Persistence & Branching History

Purely functional trees allocate `O(log n)` path-copied nodes on every single character typed in insert mode, whereas purely mutable trees require complex inverse-operation logs that become error-prone under multi-selection edits. Novus combines both strategies using generation stamps:

```mermaid
stateDiagram-v2
    [*] --> Committed: Open File (Gen 0)
    Committed --> Editing: Begin Edit Group (Gen k)
    Editing --> Editing: Mutate Gen-k Nodes In Place / Copy Older Ancestors
    Editing --> Committed: Exit Insert Mode or Idle Timeout (Freeze Root k)
    Committed --> Committed: Normal-Mode Action (Single Frozen Revision)
    Committed --> Branched: Undo to Gen j, Then Edit (Spawn New Child Gen k+1)
    Branched --> Committed: Freeze New Branch Root
```

Every undo group receives a monotonically increasing generation ID. When modifying a path down the AVL tree during generation `k`, any node whose stamp is strictly older than `k` is copied into a fresh slab slot stamped `k`, while nodes already stamped `k` (created earlier in the same insert session) mutate in place. Leaving insert mode, pausing past an idle threshold, or executing a discrete normal-mode command increments the generation counter and records a new node in the branching undo tree containing:

- The 32-bit root index of the frozen AVL tree
- The transaction's change set (see below)
- A compact copy of the editing view's selection set before and after the transaction
- Monotonic timestamp and parent/child/sibling links in the undo tree

Undoing, redoing, or navigating alternate timeline branches swaps the active AVL root index in `O(1)` time, restores the saved selections of the view that issued the command, and applies the change sets along the traversed undo-tree path to everything else that holds a position in the buffer.

### Change Sets & Position Mapping

A root swap alone records nothing about *what* changed, yet several subsystems hold byte positions into a buffer they do not exclusively own. Every committed transaction therefore stores a change set: an ordered array of `(pos, deleted_len, inserted_len)` triples in pre-transaction coordinates. Its inverse is computed without consulting text (swap the two lengths and walk the triples in order, accumulating the delta), so undo and redo map positions equally well.

A single primitive, `change_map_pos(changes, pos, assoc)`, maps a position through a change set in `O(log c)`, using a bias that says whether positions at an insertion point stick before or after the inserted text. Sorted position arrays map in one linear merge. Every holder of buffer positions consumes change sets through this primitive:

- **Other views** on the same buffer remap their selections and scroll anchors after every edit, undo, or redo issued from any view.
- **Lexer checkpoints** shift by the line delta, and the dirty watermark drops to the first changed line.
- **Pending async filter targets** remap through every transaction committed while the filter runs (see Asynchronous Shell Filter Pipes).
- **Marks, jump lists, and layout caches** remap the same way.

While a generation is open, its in-progress change set accumulates alongside the mutable nodes and freezes with the root.

---

## Lossless UTF-8 & Embedded Unicode Tables

A small build-time generator script run by Meson compiles official Unicode data into compact two-stage lookup tables embedded directly into read-only static data (~25 KB total). The grapheme segmentation table (UAX #29) tracks state transitions across Regional Indicator pairs, Zero-Width Joiner (`ZWJ`) emoji sequences, skin-tone modifiers, and combining diacritics so cursor movement never lands inside a composite character. Alongside it, the display-width table maps codepoints to `0`, `1`, or `2` terminal columns to cover control characters, combining marks, and East Asian Wide or emoji glyphs.

To guarantee lossless editing of arbitrary files on POSIX systems, raw bytes inside the piece table are never normalized or replaced with `U+FFFD` in memory. When the decoder encounters an overlong sequence, stray continuation byte, or truncated multi-byte prefix, it yields an isolated 1-byte synthetic token that renders visually in four cells using dim highlight styling (`<80>` through `<FF>`). Moving over `<XX>` advances 1 byte in the buffer and 4 columns on screen; saving writes the untouched byte back out verbatim.

---

## Multi-Selection & Modal Grammar

### Selection Representation & Invariants

Every view holds a dynamic array of selections alongside the index of the primary selection. Each selection consists of two 64-bit byte offsets, an anchor and a head. Both are *gap* positions between bytes, and the selection covers the half-open range `[min(anchor, head), max(anchor, head))`. The head is the end that motions move, and the anchor stays fixed in Select mode.

The block cursor is derived at render time rather than stored. For a forward selection (`head > anchor`) it covers the grapheme ending at the head; for a backward selection it covers the grapheme starting at the head. Normal-mode motions always produce selections at least one grapheme wide, so a cursor always has a grapheme (or the virtual end-of-file cell) to sit on.

Because offsets are gaps, an edit never needs a grapheme lookup to keep selections valid: positions are remapped through the change set. An edit can still leave a gap inside a cluster, for example when a combining mark is typed after its base character. Motions and the renderer snap such positions to the enclosing grapheme boundary lazily, at the moment they next need one.

After every motion, split, or edit, a single normalization pass enforces two invariants:
1. Selections are sorted in ascending order of their start offset.
2. Overlapping selections (sharing at least one byte) merge into one span, keeping the direction of the selection that contributed the head and keeping the primary selection tracked. Adjacent selections that only touch remain separate.

Multi-selection replacements apply in a single ordered sweep across the `k` sorted selections. The sweep emits one change set and accumulates the net byte delta `Δ` as edits progress, so updated selection offsets compute in `O(k log n)` total time without quadratic re-indexing.

### Modal State Machine

```mermaid
stateDiagram-v2
    [*] --> Normal
    Normal --> Select: 'v' (Sticky Extend)
    Select --> Normal: 'v' or 'Esc'
    Normal --> Insert: 'i' / 'a' / 'c' / 'o' / 'O'
    Select --> Insert: 'i' / 'a' / 'c'
    Insert --> Normal: 'Esc' (Commit Undo Group)
    Normal --> Prefix: 'g' (Goto) / 'm' (Match) / 'Space' (Leader) / 'Ctrl-w' (Window)
    Select --> Prefix: 'g' / 'm' / 'Space'
    Prefix --> Normal: Single Key Dispatch
    Prefix --> Select: Single Key Dispatch (Extend Active)
    Normal --> Command: ':' / '/' / '?' / '|' / '!'
    Select --> Command: ':' / '/' / '?' / '|' / '!'
    Command --> Normal: 'Enter' or 'Esc'
    Normal --> Picker: 'Space + f' (Files) / 'Space + b' (Buffers)
    Picker --> Normal: Open Target or 'Esc'
```

In Normal mode, single-step motions (`h`, `j`, `k`, `l`) move each cursor as a 1-grapheme selection, while word motions (`w`, `b`, `e`) select the traversed word span and `x` selects entire lines (extending downward on repeat). Toggling Select mode (`v`) makes every motion move the head while pinning the anchor. Match mode (`m`) provides surround operations and structural text objects (`miw`, `ma(`, `md"`, `mr([`) without requiring `Alt` key combinations.

---

## Streaming PikeVM Regular Expression Engine

In a selection-first editor, regular expressions power structural editing: `s` narrows each active selection to all internal regex matches, `S` splits selections around delimiter matches, and filter keys keep or drop selections matching a pattern.

Novus implements a self-contained regular expression compiler and PikeVM interpreter in C23 supporting character classes, ASCII shorthands, greedy and non-greedy quantifiers (`*`, `+`, `?`, `{m,n}`), alternation, line and word-boundary anchors, and numbered capture groups (`$1`..`$9`) for replacement and selection extraction.

Thompson NFA simulation advances lockstep across active states deduplicated per bytecode instruction, guaranteeing `O(m * n)` worst-case time and zero stack overflow risk on adversarial patterns. Rather than flattening a 200 MB piece table into a contiguous string before searching, a piece-tree chunk iterator feeds contiguous byte spans directly into the PikeVM loop. When a pattern begins with a known literal byte or substring, a fast byte scan jumps across whole pieces before waking the NFA state machine.

The `O(m * n)` bound is only as good as the bound on `m`. Counted repetition (`{m,n}`) expands into copies of its operand, so `(a{1000}){1000}` would compile to a million instructions. The compiler therefore rejects any program larger than a fixed instruction cap (on the order of 64 Ki instructions) with a recoverable syntax error. The parser uses an explicit operator stack with a fixed nesting cap instead of recursive descent.

Matching is UTF-8 aware. `.` and character classes consume one well-formed codepoint, or exactly one byte when the input holds an invalid `<XX>` byte. `.` also matches invalid bytes, while explicit classes never do, and `\xHH` matches a raw byte. Word-boundary anchors look back one codepoint across piece boundaries through the chunk iterator.

Backward search (`?`, and `N` after `/`) runs a reverse-compiled program over a reverse chunk iterator starting at the cursor, rather than scanning forward from the start of the buffer to find the last match. Capture positions from reverse runs are recovered by a short forward re-match anchored at the found start.

---

## Syntax Highlighting, Workspace & Terminal Compositor

### Checkpointed Incremental Lexers

Each supported language (C/C++, POSIX Shell, Markdown, Diff, and JSON/TOML) uses a compact, hand-written state-machine lexer in C23 that takes an incoming line state and emits styled byte spans plus the outgoing line state.

A line state is a 32-bit handle into a per-buffer intern table of variable-length state records, so lexers can carry context that does not fit in 32 bits, such as a shell heredoc terminator or the language of a Markdown fenced block. Equal records intern to equal handles, so comparing two line states is an integer comparison.

Buffers maintain a sparse array of lexer states at periodic intervals (for example, every 64 lines) along with an earliest-dirty-line watermark. Each committed change set shifts checkpoint line numbers past the edit by the edit's line delta and lowers the watermark to the first changed line. During rendering, if the top visible line sits past the dirty watermark, the lexer resumes from the nearest valid checkpoint before the watermark and advances line states toward the bottom of the viewport.

Re-lexing stops early through convergence. When the newly computed state at a shifted checkpoint equals the state stored there before the edit, every later checkpoint is still valid, so the watermark jumps past the viewport. A typical edit (one that does not open or close a comment, string, or fence) therefore re-lexes only up to the next checkpoint.

An edit that does change downstream state, such as opening a block comment near the top of a 1M-line file, re-lexes in budgeted steps (see Long-Running Operations). The viewport renders with the stale states until the lexer catches up.

### Terminal Rendering & Input Protocols

The compositor renders split borders, line numbers, gutter marks, syntax-highlighted buffer lines, multiple cursors/selections, fuzzy-picker overlays, and the status/command bar into a virtual 2D grid of cells. Each cell stores 24-bit foreground and background RGB values, attribute bitflags (bold, italic, underline, reverse, dim), and an inline UTF-8 grapheme buffer. Long ZWJ clusters that do not fit inline go to an overflow slice in an overflow byte pool owned by that grid. The front and back grids each own their pool, and a pool is cleared only when its grid is reused as the back buffer. The differ therefore never reads memory freed by a frame-arena reset.

### Viewport & Line Layout

Views soft-wrap by default; `set wrap false` switches a view to horizontal scrolling. Wrapping breaks at grapheme boundaries (preferring whitespace when `set wordwrap true`), expands tabs to `tabstop` columns, and lays out `<XX>` raw bytes as four cells.

`j`/`k` move by logical lines, preserving the desired display column. `gj`/`gk` in the goto menu move by visual rows.

A view's scroll position is a pair: the byte offset of its top logical line plus a visual-row offset within that line. This lets a view scroll smoothly through a single line that wraps across thousands of rows.

Mapping a display column to a byte offset requires decoding from a known point. To keep minified or multi-megabyte lines responsive, each view keeps a layout cache of `(byte offset, visual column)` checkpoints every few KiB within long lines. The cache remaps through change sets and invalidates from the first changed byte.

### Display Width Agreement

Terminals disagree with Unicode, and with each other, about the width of emoji presentation sequences and ZWJ clusters. Any disagreement desynchronizes the hardware cursor from the grid. At startup Novus queries grapheme-cluster mode with `DECRQM ?2027` and enables it where it is supported. Otherwise it prints a probe cluster off-screen and reads back the cursor position with `CSI 6n` to choose between `unicode` widths and `legacy` widths (the width of the first codepoint). `set width_mode` overrides the probe.

At flush time, the renderer compares the current cell grid against the previous frame's grid:
1. Emits `CSI ? 2026 h` to begin synchronized terminal updates.
2. Skips unchanged cells, coalesces adjacent runs sharing SGR attributes, and emits minimal cursor positioning sequences.
3. Renders secondary selections directly in the cell grid using distinct theme colors while placing the hardware terminal cursor on the primary selection head (switching cursor shape via `DECSCUSR` between block in Normal/Select and bar in Insert).
4. Emits `CSI ? 2026 l` and flushes the output buffer in a single `write` loop.

On startup, Novus enters raw `termios` mode, switches to the alternate screen buffer, enables bracketed paste, and negotiates the Kitty keyboard protocol for unambiguous key-press disambiguation (`Esc` vs escape sequences, `Ctrl+i` vs `Tab`). Negotiation sends the `CSI ? u` query followed by a primary device attributes request (`CSI c`). If a flags reply arrives before the attributes reply, Novus pushes `CSI > 1 u`; otherwise it falls back cleanly to legacy VT sequence parsing with a short `poll` timeout.

System clipboard yanks emit base64 `OSC 52` sequences alongside internal named registers. Reading the clipboard through an `OSC 52` query is attempted with a timeout, because many terminals and multiplexers disable it. When it is unavailable, paste falls back to the most recent internal yank.

#### Terminal Restoration

Every change to terminal state has a matching undo sequence: pop the keyboard protocol (`CSI < u`), disable bracketed paste, reset the cursor shape, leave the alternate screen, and restore the original `termios`. These run on normal exit and on `SIGTSTP` before suspension, and they are re-applied on `SIGCONT` followed by a full repaint.

For crashes, the original `termios` and a precomputed restore byte sequence are stored at the signal boundary (the one place mutable process-wide state is permitted). Handlers for `SIGABRT`, `SIGSEGV`, `SIGBUS`, and `SIGFPE` emit the sequence with `write`, call `tcsetattr`, restore the default disposition, and re-raise. Both calls are async-signal-safe, so a failed `assert` or a truncated memory-mapped file never strands the user in raw mode.

### Long-Running Operations

The event loop is single-threaded, so any operation that may touch the whole buffer runs as a resumable step function with a time budget (about 8 ms per loop iteration). Examples are regex search and `s`/`S` across large selections, backward search, convergent re-lexing, and building the line index for a newly mapped file. Between steps the loop services input and repaints; the status bar shows progress, and `Ctrl+c` cancels.

Incremental search (`/` while typing) restarts its step function on each keystroke instead of queuing searches. Resumable state lives in its owning buffer or view, never in the frame arena. Positions it holds are remapped through any change sets committed in the meantime.

### Asynchronous Shell Filter Pipes

When piping `k` selections through an external filter (`| sort` or `| clang-format`), Novus spawns child processes connected via non-blocking pipes registered in the main `poll` array. At most `set filter_jobs` children (default: the number of online CPUs) run at once; the remaining selections queue and start as earlier children exit. Selection bytes stream into child stdin while stdout accumulates in paged buffers. The editor stays fully responsive, including further edits to the same buffer, and `Ctrl+c` cancels the whole batch.

Each pending target is recorded as a selection range and remapped through every change set committed to its buffer while the filter runs. A target whose range the user deleted entirely is dropped and reported in the status bar. Once every process has exited, each with status zero, the collected outputs replace the surviving remapped targets in a single atomic undo commit. If any child fails, the batch is discarded and its stderr is shown.

### User-Configured Grammars (Tree-sitter)

The built-in lexers cover the languages Novus ships with. Every other language is supplied by the user as a tree-sitter grammar, because a real incremental parser is more correct than a hand-maintained rule list and an established grammar ecosystem already exists. The tree-sitter runtime is the one library admitted into a core mechanic (see DEVELOPMENT.md §7).

Languages are declared in the `rc` command language:

```text
language rust ext rs
language go ext go name go.mod
grammar rust ~/.config/novus/grammars/rust.so
grammar go ~/.config/novus/grammars/go.so
```

`grammar <lang> <path>` loads a compiled grammar shared object with `dlopen` and resolves its `tree_sitter_<lang>` symbol. The grammar's ABI version is checked against the range the linked runtime supports, and a mismatch is a recoverable configuration error. Highlight queries are read from `$XDG_CONFIG_HOME/novus/queries/<lang>/highlights.scm` (overridable with `highlights <lang> <path>`), compiled once per language, and query errors are reported with their offset. A grammar is native code that runs in-process, so it is as trusted as the config file that names it.

Filetype detection consults user `language` declarations before the built-in tables, so a user grammar can also replace a built-in lexer.

**Parsing.** Each buffer with a grammar owns a parser and its current tree. The parser reads through a `TSInput` callback backed by the piece cursor, so the buffer is never flattened. Every committed change set and every undo-tree traversal is translated into `ts_tree_edit` calls in the same remap hook that shifts lexer checkpoints. Byte offsets come from the change set, and row/column points from the piece tree's line index. Re-parsing runs as a budgeted step function through the parse progress callback; until it finishes, the edited old tree remains queryable, so the viewport renders with slightly stale but correctly shifted highlights.

**Highlighting.** Rendering runs the highlight query over the visible byte range only (`ts_query_cursor_set_byte_range`). Capture names map to theme faces by longest dotted prefix (`function.method` falls back to `function`, then plain). Overlapping captures resolve in favor of the later pattern in the query. Language injections (for example code blocks inside a Markdown grammar) are out of scope for the first version.

**Edit points.** The piece tree cannot report pre-edit row/column points, because the open generation mutates in place. Each grammar buffer therefore keeps a mirror of the line starts of the text its tree was built from. Change-set triples and undo steps are applied to the mirror and to `ts_tree_edit` in descending position order, and the mirror is rebuilt in one linear merge. If the mirror ever disagrees with the buffer, the tree is dropped and the buffer reparses from scratch. Tree-sitter offsets are 32-bit, so buffers over 4 GiB stay unhighlighted.

**Query predicates.** `#eq?`, `#match?`, `#any-of?` and their `not-` forms are evaluated, with `#match?` using the Novus regex engine. Directives ending in `!`, and `#is?`/`#is-not?`, are ignored. Any other predicate disables its pattern, with a one-time warning. Captures named `punctuation*`, names starting with `_`, and unknown names style nothing.

**Build.** The runtime is a pinned Meson wrap behind `-Dtreesitter=enabled|disabled|auto`. When it is disabled, the `language`, `grammar` and `highlights` directives report that support was not built.

**Memory.** The runtime allocates through hooks installed once at startup (`ts_set_allocator`) that route to `src/core/` allocation wrappers. Parser, tree, and query objects are owned by their buffer or language registry and freed with it.

### Language Server Client

Language servers are configured per language in `rc`:

```text
lsp rust rust-analyzer
lsp go gopls
lsp_root rust Cargo.toml
lsp_root go go.mod
```

A server starts lazily when the first buffer of its language opens. Its workspace root is the nearest ancestor directory containing a `lsp_root` marker, falling back to `.git` and then the file's directory, and one server instance runs per (language, root) pair. The server process reuses the filter-pipe process layer (non-blocking stdio pipes in the `poll` loop, own process group, `Ctrl+c`-independent lifetime). Messages use JSON-RPC with `Content-Length` framing, accumulate in paged buffers, and are parsed and serialized with yyjson.

**Positions.** Novus offers `utf-8` in `general.positionEncodings` and uses byte columns when the server accepts it. Otherwise it converts to and from UTF-16 code units per line with the lossless decoder; a raw `<XX>` byte counts as one unit.

**Document sync.** `didOpen`, `didChange`, `didSave`, and `didClose` carry a per-buffer version that increments with every committed change set. A change set is sent as incremental content changes in pre-transaction coordinates, applied in order. Undo and redo are just more change sets. Servers that only support full sync receive the whole text, streamed from the piece cursor.

**Features.**

- Diagnostics: underlines and gutter marks, plus a picker. Their ranges are remapped through every change set until the next `publishDiagnostics` replaces them.
- Navigation: hover, go to definition, declaration, type definition, and references (through the jump list and picker).
- Insert-mode completion: an overlay applied as a multi-selection edit.
- Signature help.
- Edits: formatting, rename, and code-action edits are applied as one undo group through the selection sweep.

**Staleness and failure.** Every request records the document version it was issued against. A response for an older version is remapped through the intervening change sets when it only carries positions, or discarded when it carries edits. Superseded requests send `$/cancelRequest`. A crashed server is reported in the status bar and restarted on the next request, and on quit Novus sends `shutdown` and `exit` and waits for at most a bounded time before killing the process group. Nothing in the client blocks the event loop.

### Language Configuration File (`languages.toml`)

Language definitions are data, not commands, so they live in a declarative file, `$XDG_CONFIG_HOME/novus/languages.toml`, modeled on Helix. The `rc` file keeps options, keymaps and the palette.

```toml
[[language]]
name = "rust"
extensions = ["rs"]
filenames = []
shebangs = []
roots = ["Cargo.toml", "rust-project.json"]
comment = "//"
indent = { tab_width = 4, unit = "    " }
grammar = "~/.config/novus/grammars/rust.so"
highlights = "~/.config/novus/queries/rust/highlights.scm"
language_servers = ["rust-analyzer"]
formatter = { command = "rustfmt", args = ["--emit=stdout"] }
format_on_save = false

[language_server.rust-analyzer]
command = "rust-analyzer"
args = []
config = { checkOnSave = { command = "clippy" } }
```

- **Load order.** The file is read at startup before `rc`. `rc` directives (`language`, `grammar`, `highlights`, `lsp`, `lsp_root`) still work and override the same keys, so existing configs keep working. `:config-reload` re-reads both files.
- **Built-in languages.** Built-in lexers appear as implicit entries that the file may extend (for example adding `language_servers` to `c`) or override (a `grammar` replaces the built-in lexer).
- **Errors.** Unknown keys and type mismatches are reported with file, line and key path. A broken entry is skipped; it never aborts startup.
- **Server settings.** `config` is sent as `initializationOptions` and answers `workspace/configuration` requests by section path.
- **Formatter.** `formatter` runs through the filter-pipe layer when the language has no LSP formatting, or when it is preferred.
- **Parser.** TOML is parsed by a vetted commodity library, per the dependency policy.

### Modern Presentation

The default look targets a contemporary terminal-IDE style while staying a pure cell-grid compositor.

- **Tabline.** The top row shows one tab per buffer: file-type icon, name, diagnostic count, a modified dot, and a close mark. The active tab is emphasized, and the row scrolls to keep the active tab visible. `set tabline always|multiple|never`.
- **Gutter.** It holds relative or absolute numbers (`set number`, `set relativenumber`) with the cursor line's number emphasized, a diagnostic sign column, and optional VCS change marks later. The cursor line gets a subtle background (`set cursorline`).
- **Indent guides.** Dim vertical guides at each indent level of leading whitespace (`set indent_guides`), drawn as cell overlays so they never alter text.
- **Inlay hints.** Type and parameter hints from `textDocument/inlayHint` render as dim virtual text. They are requested for the viewport and remapped through change sets until refreshed (`set inlay_hints`). Virtual text takes layout columns but no buffer bytes: cursor motion skips it, and wrapping accounts for it.
- **Statusline.** Powerline-style segments: a mode block colored per mode, the Git branch (read from `.git/HEAD`, with no `git` process), diagnostic counts, and a breadcrumb `path > symbol` (from `textDocument/documentSymbol` when a server is available). On the right: language icon, selection count, encoding/line-ending, scroll percent, `line:col`, and a clock. Segments drop from the middle outward when space runs short.
- **Icons.** Nerd Font glyphs for file types, separators and markers are on by default. `set icons false` switches every glyph to an ASCII fallback. Icon width is fixed at one cell, regardless of the width probe.
- **Feedback.** Every command reports its outcome in the message line (for example `:w` prints `"src/main.rs" 120L, 3.4KiB written`), and errors use the error face.
- **Theme.** The default theme is a warm dark palette in the spirit of the reference design. Every new element has a palette slot.

### File Tree Sidebar

A toggleable sidebar (`Space e`, `:tree`) shows the workspace root as an expandable tree, similar to an IDE explorer.

- **Layout.** The sidebar is a special view pinned to the left of the split tree, with its own width (`set tree_width`).
- **Listing.** Directories list lazily on expansion through the existing sorted directory listing: directories first, then files. Ignore rules come from `.gitignore` and `set tree_hidden`.
- **Navigation.** `j`/`k` move, `l`/Enter opens a file or expands a directory, `h` collapses, and `Esc` or `Space e` returns focus.
- **File operations.** `a` adds, `r` renames and `d` deletes (with confirmation), each through `src/core/` wrappers. These operations refuse to touch dirty open buffers.
- **Highlighting.** Entries carry icons, and the open buffer and files with diagnostics or modifications are highlighted. The tree follows the focused buffer (reveals and selects it).
- **Refresh.** Explicit (`R`) plus on focus regain; there is no filesystem watcher.

### Editor Completion

Completion is one subsystem with several sources feeding a single popup.

- **Insert-mode sources.** LSP items, words from open buffers (a per-buffer word index rebuilt incrementally from change sets and capped in size), and file paths when the token before the cursor looks like a path (relative to the buffer's directory, then the working directory).
- **Insert-mode popup.** It opens automatically after a short idle delay once the typed prefix reaches `set completion_min_chars` (default 2), or immediately on LSP trigger characters, or manually with `Ctrl-x`. Items are ranked by fuzzy score, then source priority (LSP > path > words), then recency. `Ctrl-n`/`Ctrl-p` move, Tab/Enter accept, and `Esc` dismisses without leaving Insert mode on the first press. Accepting applies at every cursor inside the current insert undo group.
- **Command-line popup.** The same popup renders above the `:` prompt, listing commands, options, option values, buffers, languages and paths as you type, instead of only cycling with Tab.

### Auto-Pairs

Bracket and quote pairs balance automatically in Insert mode by default (`set auto_pairs false` disables it; `languages.toml` may override the pair list per language with `auto_pairs = { "(" = ")", ... }`).

- **Pairs.** The defaults are `()`, `[]`, `{}`, `""`, `''` and `` ` ` ``.
- **Typing an opener.** It inserts both characters with the cursor between them, at every cursor. Quotes pair only when the next character is whitespace, a closer, or the end of the line, and the previous character is not a word character. Without that rule, apostrophes in prose and in Rust lifetimes would pair.
- **Typing a closer.** When the character under the cursor is the same closer, it is skipped over instead of inserted.
- **Backspace.** Between an empty pair it deletes both characters.
- **Enter.** Between `{}`, `[]` or `()` it opens an indented blank line, and the closer goes on its own line at the original indentation.
- **Selections.** With a non-empty selection in Select mode, typing an opener surrounds the selection (as `m s` does).
- **Undo.** All of this happens inside the current insert undo group.

---

## File Persistence, Configuration & Repository Layout

### Smart Atomic Saves

Saving a buffer resolves symlinks to find the real target path and inspects file metadata. If the target's device, inode, size, or modification time differ from those recorded at load or at the last save, the save is refused as an external modification until the user confirms with `:w!`.

For standard single-link regular files, Novus writes piece chunks sequentially to an unpredictable temporary file in the same directory and flushes file data to disk (`fsync`). It then copies the original mode bits (`fchmod`) and owner (`fchown`), atomically replaces the target via `rename`, and flushes the parent directory so the rename itself is durable.

Saving falls back to the in-place path in any of these cases:

- the file has multiple hardlinks
- it is a special file
- the parent directory is unwritable
- its owner cannot be preserved by `fchown`
- it carries extended attributes (ACLs, SELinux or other security labels) that a fresh inode would lose

The in-place path writes sequentially over the existing file, truncates to the final length with `ftruncate`, and calls `fsync`, so existing hardlinks, ownership, and labels remain intact.

> [!IMPORTANT]
> The in-place path overwrites the same inode the original store may be reading from. Before writing in place, a memory-mapped original store is first copied into a heap allocation, and only then is the mapping released. Pieces address the original store by offset rather than by pointer, so swapping its backing is invisible to the live tree and to every frozen undo revision. The rename path needs no such step: the old inode stays alive behind the mapping until it is unmapped.

No `.swp` or backup files are ever written into project directories.

### Configuration & Command Grammar

At startup (unless `-u NONE` is passed), Novus reads `$XDG_CONFIG_HOME/novus/rc` (defaulting to `~/.config/novus/rc`) line by line through the exact same command interpreter invoked interactively via `:`. Core directives cover editor options (`set tabstop 4`, `set expandtab true`, `set relativenumber true`), modal key remapping (`map normal <space>w :write`), and 24-bit color palette customization (`palette bg #18181b`, `palette sel_primary #3f3f46`, syntax token face mappings, and built-in themes).

### Directory Structure

```text
novus/
├── meson.build              # C23 build definition, warning flags, sanitizer options, test targets
├── subprojects/             # Meson wraps for tree-sitter and yyjson
├── tools/
│   └── gen_ucd.py           # Offline/build-time generator for compact Unicode grapheme & width tables
├── src/
│   ├── main.c               # CLI argument parsing and process lifecycle
│   ├── core/                # Arena, slab pool, dynamic arrays, string slices, error types, OS wrappers
│   ├── text/                # Lossless UTF-8 codec, UAX #29 grapheme iterator, column width tables
│   ├── buffer/              # Paged stores, hybrid-persistent AVL piece table, branching undo, atomic save
│   ├── selection/           # Multi-selection spans, merge/sort invariants, grapheme & word motions, text objects
│   ├── regex/               # Regex parser, bytecode compiler, literal prefilter, streaming PikeVM
│   ├── syntax/              # Checkpointed lexer interface + C/C++, Shell, Markdown, Diff, JSON/TOML lexers
│   ├── term/                # Raw termios, CSI-u / VT input parser, 2D cell grid, diffing ANSI renderer, OSC 52
│   ├── editor/              # Workspace, binary split tree, modal keymaps, ':' command parser, picker, async pipes
│   ├── grammar/             # Tree-sitter grammar registry, dlopen loading, piece-table input, query highlighting
│   ├── lsp/                 # JSON-RPC framing, server lifecycle, document sync, position encoding, features
│   ├── config/              # languages.toml loading and merging with rc directives
│   └── ui/                  # Tabline, statusline segments, icons, file tree, completion popup
└── tests/
    ├── unit/                # Deterministic unit tests per subsystem
    └── fuzz/                # Seeded randomized property fuzzer comparing AVL piece table + undo + multi-selection against a flat byte buffer
```

---

## Phased Implementation Roadmap

Each milestone produces a self-contained, warning-free C23 build verified by `meson test` under AddressSanitizer and UndefinedBehaviorSanitizer before the next phase begins.

### Milestone 1: Foundation, Memory & Lossless Unicode
Set up the Meson C23 project with strict compiler flags (`-Wall -Wextra -Wpedantic -Werror` in debug/CI), implement the bump arena and 32-bit indexed slab pool allocators, build the UAX #29 grapheme and East Asian width lookup tables, and implement the lossless UTF-8 / `<XX>` raw-byte decoder with comprehensive unit tests covering ASCII, CJK, ZWJ emoji sequences, and malformed byte streams.

### Milestone 2: Hybrid-Persistent AVL Piece Table & Branching Undo
Implement paged text stores, memory-mapped / heap file loading with bounded-size initial pieces, the AVL piece tree with 64-bit cached byte and line summaries, generation-stamped hybrid path-copying with open-generation free lists, per-transaction change sets with `change_map_pos` and inverse mapping, smart atomic file saving with external-modification detection, and the branching undo tree. Build the seeded randomized property test executing thousands of random insertions, deletions, line queries, undos, redos, and timeline branches verified byte-for-byte against a simple contiguous byte array, and assert that mapping random positions through each change set agrees with the reference buffer.

### Milestone 3: Terminal Engine & First Interactive Loop
Implement POSIX `termios` raw mode, signal handling (`SIGWINCH`, `SIGTSTP`/`SIGCONT`, and crash-path terminal restoration), the `CSI u` + legacy VT input state machine, bracketed paste, `OSC 52` clipboard output, display-width probing, and the double-buffered 2D cell-grid compositor with per-grid overflow pools and synchronized ANSI diffing. Wire up a minimal interactive viewer/editor over a single buffer with soft wrap and horizontal scrolling to validate flicker-free scrolling, `<XX>` byte rendering, wide glyphs, very long lines, and resize stability. Add the budgeted step-function scheduler to the event loop.

### Milestone 4: Multi-Selection Core & Helix-Inspired Modal Grammar
Implement the sorted half-open multi-selection engine, change-set remapping of selections in every view of a buffer, selection normalization/merging, single-pass multi-cursor edit application, Normal / Select (`v`) / Insert modes, motions (`h/j/k/l`, `w/b/e`, `f/t`, `x`, `gg/ge`), Match mode (`m` surround and text objects `iw`/`aw`/brackets/quotes), counts, internal registers, and undo-group commit boundaries. Extend the randomized property test to verify multi-selection edits and selection restoration across undo branches.

### Milestone 5: Workspace Splits, Command Language, Config & Fuzzy Picker
Generalize to multiple buffers and the binary window split tree (`Ctrl-w` / `Space + w`), build the interactive `:` command line with tab completion (`:e`, `:w`, `:q`, `:b`, `:bn`, `:vs`, `:sp`, `:set`, `:map`, `:palette`), load `~/.config/novus/rc` at startup, and add the modal fuzzy picker overlay for files and open buffers.

### Milestone 6: Streaming PikeVM Regex & Structural Selection Ops
Build the regular expression parser (explicit stack, nesting and program-size caps), UTF-8-aware NFA bytecode compiler with forward and reverse programs, literal prefix accelerator, and streaming budgeted piece-table PikeVM with submatch capture groups. Wire up interactive incremental search (`/`, `?`, `n`, `N`) and structural multi-selection commands (`s` sub-select, `S` split, keep/drop matching selections, and capture-group substitutions).

### Milestone 7: Incremental Syntax Highlighting & Async Unix Filter Pipes
Implement the checkpointed line-state lexer engine with interned line states and convergence-based early termination, alongside built-in lexers for C/C++, POSIX Shell, Markdown, Diff, and JSON/TOML, integrated with customizable 24-bit color palettes. Add concurrency-capped, non-blocking child process management into the `poll` loop for `|` (filter each selection through a shell command, remapping pending targets through concurrent edits) and `!` (insert/append command output), completing the core editor specification.

### Milestone 8: User-Configured Tree-sitter Grammars
Add the tree-sitter runtime as a Meson subproject with allocator hooks, the `language` / `grammar` / `highlights` `rc` directives, a grammar registry with `dlopen` loading and ABI checks, user-first filetype detection, a piece-cursor `TSInput`, translation of change sets and undo traversals into `ts_tree_edit`, budgeted resumable re-parsing, and viewport-range highlight queries mapped onto theme faces. Verify with a grammar built from source in the test suite and a property test comparing incremental re-parses against from-scratch parses under random edits, undo, and redo.

### Milestone 9: Language Server Client
Add yyjson as a Meson subproject and build the JSON-RPC transport over the filter-pipe process layer, `lsp` / `lsp_root` configuration, lazy per-root server lifecycle with crash reporting and bounded shutdown, position-encoding negotiation with UTF-16 conversion, incremental document sync from change sets, and the features above: diagnostics, hover, navigation, completion, signature help, formatting, rename, and code actions. Verify against a scripted fake language server in the test suite that checks message order, versions, and position conversions.

### Milestone 10: Language Configuration File
Admit a TOML library as a Meson subproject and load `languages.toml` before `rc`, with `rc` directives overriding it, built-in languages as extendable implicit entries, per-key error reporting with line numbers, `initializationOptions` and `workspace/configuration` from `config`, external formatters through the filter-pipe layer, and `:config-reload`.

### Milestone 11: Modern Presentation
Implement the tabline, the gutter with relative numbers and a cursor line, indent guides, LSP inlay hints as virtual text, the powerline statusline with Git branch, diagnostics, breadcrumb, position and clock, Nerd Font icons with ASCII fallback, outcome messages for every command, and a warm dark default theme with palette slots for each element. Verify with render tests at several widths, with icons on and off.

### Milestone 12: File Tree Sidebar
Implement the pinned sidebar view, lazy directory expansion, ignore rules, keyboard navigation, file add, rename and delete through `src/core/` wrappers, reveal-on-focus, and integration with icons, diagnostics and modified state.

### Milestone 13: Editor Completion
Implement the unified completion popup with buffer-word, path and LSP sources, automatic and manual triggering, fuzzy ranking, multi-cursor acceptance inside the insert undo group, and the command-line completion popup. Add auto-pairs (on by default) with per-language pair lists from `languages.toml`.

### Milestone 14: Mouse Support & Presentation Follow-ups
The top priority is **mouse support**. Novus enables SGR mouse reporting (`CSI ? 1000 h` / `1002 h` / `1006 h`, popped on exit, suspend and crash like every other mode change) and decodes press, release, drag and wheel events in the input parser. Mouse handling is switched with `set mouse`, which defaults to true.

- **Text:** a click places the primary cursor, a drag extends a selection, a double click selects a word, and Alt-click adds a cursor.
- **Scrolling:** the wheel scrolls the view under the pointer.
- **Tabs:** a click on a tab focuses that buffer, and a click on `×` closes it (with the usual dirty-buffer confirmation).
- **Other targets:** clicking file-tree entries works like `l`/Enter, clicking a statusline segment runs a matching action, clicking picker and completion items selects them, and dragging a split border resizes the split.

Also add a **keybinding help screen** opened with `:?`.
- It is generated from the live keymap tables, so user `map` remaps and `languages.toml`-independent defaults are both reflected.
- It is grouped by mode and prefix menu (Normal, Select, Insert, Goto `g`, Match `m`, Space, Window `Ctrl-w`, file tree), shows each chord with its action name and a short description, and lists ex commands with their aliases.
- It is shown as a scrollable overlay with live filtering as you type (fuzzy, reusing the picker scorer). `Esc` closes it.
- An action can be run directly by selecting it and pressing Enter.

The remaining gaps from Milestone 11:
- A buffer encoding and line-ending model (detect CRLF and BOM, preserve them on save), shown as a statusline segment.
- A full breadcrumb chain (`mod > impl > fn`) from the `documentSymbol` hierarchy, not just the innermost symbol.
- Inlay-hint lines that still use layout checkpoints, so very long wrapped lines stay cheap.
- A test for the scroll-triggered inlay-hint re-request.
- Inlay hints without an LSP server (no source exists in that build today).
