# Architecture decision records

An ADR records one significant decision: its context, the choice, the alternatives that were rejected and the consequences. ADRs are numbered sequentially and are append-only. To change a decision, add a new ADR and mark the old one `superseded by ADR-NNNN`; do not rewrite history. Start from [0000-template.md](0000-template.md).

ADRs 0001-0009 were recorded retroactively from the "Architectural Decisions Summary" and surrounding sections of [DESIGN.md](../../DESIGN.md) and from [DEVELOPMENT.md](../../DEVELOPMENT.md). They summarize those documents, which are the maintainers' design and coding notes. Where [DESIGN.md](../../DESIGN.md) names no rejected alternative, the ADR says so rather than inventing one.

| ADR | Title | Status |
| :--- | :--- | :--- |
| [0001](0001-piece-table-and-branching-undo.md) | Hybrid-persistent AVL piece table with branching undo | Accepted |
| [0002](0002-change-sets-and-position-mapping.md) | Per-transaction change sets as the single position-mapping primitive | Accepted |
| [0003](0003-arena-slab-paged-memory-model.md) | Arena, slab and paged memory model; no malloc/free outside `src/core` | Accepted |
| [0004](0004-no-recursion-rule.md) | No unbounded call-stack recursion | Accepted |
| [0005](0005-tree-sitter-optional-via-dlopen.md) | Tree-sitter is optional and grammars load through dlopen | Accepted |
| [0006](0006-builtin-lexers-and-treesitter-highlighting.md) | Built-in hand-written lexers alongside tree-sitter highlighting | Accepted |
| [0007](0007-single-threaded-event-loop-and-lsp-client.md) | Single-threaded poll loop with a config-driven LSP client | Accepted |
| [0008](0008-third-party-dependency-admission.md) | Third-party dependency admission policy (tree-sitter, yyjson, tomlc17) | Accepted |
| [0009](0009-first-party-terminal-stack.md) | First-party terminal stack; no ncurses | Accepted |
| [0010](0010-opaque-adts-and-allocator-interface.md) | Opaque ADTs and allocator interface | Accepted |
| [0011](0011-acyclic-module-dag-and-ports-adapters.md) | Acyclic module DAG and ports-and-adapters boundaries | Accepted |
| [0012](0012-buffer-observer-and-polymorphic-sources.md) | Buffer observer and polymorphic text and highlight interfaces | Accepted |
| [0013](0013-session-decomposition-allocator-di-and-app-port.md) | Session decomposition, allocator DI, AppHostPort, and visibility hardening | Accepted |
| [0014](0014-workspace-bus-registries-overlays-and-mruby.md) | WorkspaceBus, CommandRegistry, OverlayStack, and optional mruby embedding | Accepted |
| [0015](0015-read-only-file-primitives-for-snippets.md) | Read-only file primitives for snippets | Accepted |
| [0016](0016-processor-time-limits-for-ruby.md) | Processor time limits for Ruby code | Accepted |
| [0017](0017-static-language-defaults-table.md) | One static table for built-in language defaults | Accepted |
