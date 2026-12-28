# ADR-0012: Buffer observer and polymorphic text and highlight interfaces

- status: accepted
- date: 2026-12-28
- deciders: Novus maintainers

## Context

Subsystems across Novus previously coupled directly to concrete buffer internals and highlighting engines. Regular expression matching, grammar parsing, line layout, and the LSP document mirror reached directly into `PieceTree` rather than reading through a shared text interface. On edits, undo transitions, and saves, the editor manually fanned out notifications to syntax caches, grammar parses, and LSP state in scattered call sites. Lifecycle state in the LSP client and editor was tracked through ad-hoc flag combinations rather than explicit transitions.

## Decision

We will introduce three small vtable interfaces and explicit finite-state transition functions, backed by shared contract tests:

- **Polymorphic `TextSource`** (`src/buffer/include/buffer/text_source.h`): `regex`, `grammar`, `term/layout`, and `lsp/mirror` read byte ranges, chunks, line lookups, and UTF-8 codepoint boundaries through `TextSource` instead of `PieceTree`. A slice-backed adapter lets tests and standalone callers pass immutable byte slices without constructing a buffer.
- **Unified `HighlightProvider`** (`src/syntax/include/syntax/highlight_provider.h`): built-in checkpointed lexers, tree-sitter incremental highlighting, and the editor's composite highlighter (`src/editor/src/highlight_composite.c`) all expose the same budgeted `want`, `advance`, `collect`, and `reset` contract.
- **Lifecycle `BufferObserver`** (`src/buffer/include/buffer/observer.h`): `Buffer` maintains attached observers via attach and detach operations and broadcasts change sets, undo steps, and save events directly, replacing manual fan-out sites in `editor`.
- **Explicit FSM transitions**: stateful lifecycles such as LSP documents and servers transition through dedicated transition functions with closed enum events (`lsp_doc_transition`, `lsp_server_transition`), rejecting invalid transitions explicitly rather than mutating flags in place.
- **Shared Liskov contract suites** (`tests/unit/contract_test_util.h`): every `Allocator`, `TextSource`, and `HighlightProvider` implementation is verified against the same reusable invariant suite to ensure substitutability across adapters.

## Rejected alternatives

- Keep `PieceTree` headers public to middle layers: couples consumers to AVL piece-table representation details and forces tests to construct full piece trees for simple byte-level checks.
- Keep branching between lexer, tree-sitter, and composite highlighters inside render code: duplicates budget handling and dirty-range logic across render paths.
- Use one global event bus for buffer mutations: introduces hidden shared state and breaks explicit ownership tied to each buffer lifetime.

## Consequences

- Easier: new text sources, highlighters, or buffer-tracking subsystems plug into existing contracts and immediately reuse the shared invariant tests. Edit notification wiring stays local to buffer attach and detach points, so observers cannot be silently skipped on new edit paths.
- Harder: vtable calls add minimal indirection compared to direct calls, and callers must detach observers before destroying them to avoid dangling context pointers.

## References

- [ADR-0002](0002-change-sets-and-position-mapping.md) (change sets and position mapping)
- [ADR-0006](0006-builtin-lexers-and-treesitter-highlighting.md) (built-in lexers and tree-sitter highlighting)
- [ADR-0010](0010-opaque-adts-and-allocator-interface.md) (opaque ADTs and allocator interface)
- [ADR-0011](0011-acyclic-module-dag-and-ports-adapters.md) (acyclic module DAG and ports-and-adapters boundaries)
- Code: `src/buffer/include/buffer/text_source.h`, `src/buffer/include/buffer/observer.h`, `src/syntax/include/syntax/highlight_provider.h`, `tests/unit/contract_test_util.h`
