# ADR-0010: Opaque ADTs and allocator interface

- status: accepted
- date: 2026-12-28
- deciders: Novus maintainers

## Context

Early Novus headers exposed struct fields directly so callers could embed subsystems by value or read internal buffers, capacities, and node arrays without going through module APIs. That convenience came with a maintenance cost: internal layout changes rippled across unrelated modules, callers bypassed invariants, and `HeapBuf` coupled dynamic byte storage to raw heap allocation wrappers instead of caller-selected memory strategies.

With the move to per-layer Meson static libraries, encapsulation needed to be enforced by the compiler and build graph rather than by convention alone.

## Decision

We will expose stateful module types as opaque forward-declared structs in public headers (`src/<mod>/include/<mod>/*.h`), keeping struct definitions and internal helpers inside private `src/<mod>/src/` directories.

- Callers construct handles through explicit create functions returning a `[[nodiscard]]` status code and an out-pointer, and tear them down through null-safe destroy functions.
- Allocations route through an explicit `Allocator` vtable (`alloc`, `realloc`, `free` callbacks plus a context pointer) with typed allocation helpers and overflow-checked array sizing. Heap and arena adapters both conform to the same interface.
- Fixed-capacity arenas can be initialized inline inside a caller-owned byte buffer with no heap allocation; destroying a fixed arena is a no-op so it never frees caller storage.
- `ByteBuffer` replaces the removed `HeapBuf`, storing its backing `Allocator` alongside the handle and backing bytes.
- Every public header must compile standalone under the full strict C23 warning set, and `tools/check_encapsulation.py` runs negative compile probes verifying that `sizeof` on opaque types fails with an incomplete-type diagnostic and that private `*_internal.h` headers are unreachable from public include paths.

## Rejected alternatives

- Keep structs open in headers and rely on code review to prevent direct field access: review cannot reliably catch accidental coupling across thirteen static libraries, and tests or callers quickly depend on private fields.
- Keep `HeapBuf` alongside `ByteBuffer`: maintaining two growable byte containers splits ownership rules and leaves lower layers tied to global heap helpers.
- Macro-based private-field name mangling: adds preprocessor noise without preventing stack allocation or layout coupling, and conflicts with the project rule restricting preprocessor usage.

## Consequences

- Easier: internal representations (piece-table layouts, arena blocks, parser state) can change without rebuilding or rewriting callers. Memory ownership and lifetime rules are uniform across heap-backed and arena-backed structures. Build-time probes catch accidental header leaks immediately.
- Harder: callers cannot stack-allocate opaque handles directly, so constructors return allocated handles or use inline fixed-arena buffers where zero-heap storage is required. Private unit tests need explicit internal test dependencies in `meson.build` to inspect hidden layout invariants.

## References

- [ADR-0003](0003-arena-slab-paged-memory-model.md) (arena, slab and paged memory model)
- [ADR-0011](0011-acyclic-module-dag-and-ports-adapters.md) (per-layer static libraries and DAG enforcement)
- [CONTRIBUTING.md](../../CONTRIBUTING.md)
- Code: `src/core/include/core/allocator.h`, `src/core/include/core/arena.h`, `src/core/include/core/byte_buffer.h`, `tools/check_encapsulation.py`
