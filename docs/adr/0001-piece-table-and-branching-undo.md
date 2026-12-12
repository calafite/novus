# ADR-0001: Hybrid-persistent AVL piece table with branching undo

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from [DESIGN.md](../../DESIGN.md))

## Context

An editor buffer needs `O(log n)` edits and line lookups on very large files, cheap undo that survives multi-selection edits, and storage that never invalidates byte slices already handed out. See the "Text Buffer & Undo" row of the Architectural Decisions Summary and the "Hybrid-Persistent AVL Piece Table & Undo Tree" section of [DESIGN.md](../../DESIGN.md).

## Decision

Buffer text is a piece table: pieces point into an immutable original store or into append-only add-buffer pages, and the pieces are indexed by an AVL tree whose nodes cache the byte length and line-break count of their subtree. The tree is *hybrid-persistent*: every undo group has a generation stamp, nodes older than the open generation are path-copied, and nodes of the open generation mutate in place. Each frozen root is recorded in a branching undo tree together with the transaction's change set ([ADR-0002](0002-change-sets-and-position-mapping.md)) and the before/after selections, so undo, redo and switching branches swap a root index in `O(1)`.

## Rejected alternatives

Both are named in [DESIGN.md](../../DESIGN.md):

- Purely functional (fully persistent) tree: allocates `O(log n)` path-copied nodes for every character typed in insert mode.
- Purely mutable tree plus an inverse-operation log: inverse-operation logs become error-prone under multi-selection edits.

## Consequences

- Easier: `O(log n)` offset and line lookups, minimal node churn while typing, `O(1)` timeline switching, a non-destructive branching history.
- Harder: superseded nodes cannot be freed individually because a frozen root may still reach them. Reclamation uses open-generation free lists and, with `set undolimit N`, an iterative mark-compact pass ([DESIGN.md](../../DESIGN.md), "Node Reclamation").
- Piece boundaries are not decoding boundaries, so the UTF-8 decoder, grapheme iterator and regex engine must read through a piece-spanning cursor.
- A memory-mapped original store that another process truncates raises `SIGBUS`. That case is handled only by the crash-restore path.

## References

- [DESIGN.md](../../DESIGN.md) (maintainers' design notes): "Hybrid-Persistent AVL Piece Table & Undo Tree", "Node Reclamation"
- [ADR-0003](0003-arena-slab-paged-memory-model.md)
- Code: `src/buffer/`
