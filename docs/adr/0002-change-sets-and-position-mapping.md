# ADR-0002: Per-transaction change sets as the single position-mapping primitive

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from [DESIGN.md](../../DESIGN.md))

## Context

Several subsystems hold byte positions into a buffer they do not own: other views, lexer checkpoints, pending async filter targets, marks, jump lists, layout caches and LSP diagnostics. A root swap alone records nothing about *what* changed. See "Change Sets & Position Mapping" in [DESIGN.md](../../DESIGN.md).

## Decision

Every committed transaction stores a change set: an ordered array of `(pos, deleted_len, inserted_len)` triples in pre-transaction coordinates. Its inverse is computed without reading text, so undo and redo map positions equally well. One primitive, `change_map_pos(changes, pos, assoc)`, maps a position through a change set, and every holder of buffer positions consumes change sets through it.

## Rejected alternatives

[DESIGN.md](../../DESIGN.md) records no specific rejected alternative. It contrasts the approach with a bare root swap that "records nothing about what changed", which would leave each position holder unable to update itself.

## Consequences

- Easier: one mapping rule, tested once, shared by views, lexers, filters, marks, layout caches and (through document versions) the LSP client.
- Harder: every new holder of buffer positions must be remapped through change sets. Forgetting to do so is a correctness bug.

## References

- [DESIGN.md](../../DESIGN.md) (maintainers' design notes): "Change Sets & Position Mapping"
- [ADR-0001](0001-piece-table-and-branching-undo.md)
- Code: `src/buffer/change.c`
