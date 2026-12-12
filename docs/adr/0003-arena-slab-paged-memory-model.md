# ADR-0003: Arena, slab and paged memory model; no malloc/free outside src/core

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from [DESIGN.md](../../DESIGN.md))

## Context

Tree nodes, text storage and per-frame temporaries have very different lifetimes. [DESIGN.md](../../DESIGN.md) states the goal as letting "every subsystem match its allocator to the actual lifetime of its data" instead of scattering general-purpose heap allocations. See "Memory Model" in [DESIGN.md](../../DESIGN.md) and the allocation rule in section 5 of [DEVELOPMENT.md](../../DEVELOPMENT.md).

## Decision

- Tree nodes (piece nodes, undo nodes) live in per-buffer slab arrays and link by 32-bit indices, with `0` as the null sentinel.
- Typed text is appended into fixed-size pages (such as 64 KiB) that never move or reallocate. An oversized paste gets its own page.
- Each event-loop iteration has a bump-allocated scratch arena that resets after the frame is rendered. Nothing from it may be referenced after the frame ends.
- Direct `malloc`, `calloc`, `realloc` and `free` are forbidden outside the `src/core/` allocators. Callers pass arenas or allocator pointers explicitly.

## Rejected alternatives

- 64-bit pointers for tree links: replaced by 32-bit indices, which trim 8 bytes from every tree node and keep siblings packed in cache lines ([DESIGN.md](../../DESIGN.md), "Memory Model").
- General-purpose heap allocation per node or temporary string: the "scattering" the model is meant to avoid.

## Consequences

- Easier: `O(1)` bulk cleanup (closing a buffer releases a slab, a frame resets an arena), byte slices that stay valid for the lifetime of every undo branch, deterministic behaviour under sanitizers.
- Harder: node counts are bounded by `2^32 - 1`. Ownership must be explicit, so state that outlives a frame lives in a workspace, buffer or view. Third-party libraries must accept allocator hooks ([ADR-0008](0008-third-party-dependency-admission.md)).

## References

- [DESIGN.md](../../DESIGN.md) (maintainers' design notes): "Memory Model"
- [DEVELOPMENT.md](../../DEVELOPMENT.md) (maintainers' coding notes): section 4 Struct Design, section 5 Acceptable vs Forbidden C23 Constructs
- Code: `src/core/arena.c`, `slab.c`, `pages.c`, `mem.c`
