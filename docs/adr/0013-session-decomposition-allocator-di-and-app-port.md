# ADR-0013: Session decomposition, allocator DI, AppHostPort, and visibility hardening

- status: accepted
- date: 2026-12-28
- deciders: Novus maintainers

## Context

After ADRs 0010 through 0012 established opaque ADTs, an acyclic module DAG, and polymorphic buffer interfaces, several encapsulation and testability gaps remained.

In `lsp`, consumers could still see internal struct layouts for `Lsp`, `LspDoc`, `LspServer`, `LspUi`, overlays, diagnostics, and document mirrors. Lower and middle layers still reached into `allocator_heap()` directly instead of receiving an `Allocator`, preventing deterministic out-of-memory and leak sweeps. Wide parameter lists and multi-responsibility `.c` files persisted across `buffer` and `editor`.

`struct Workspace` had grown to 61 members (13,640 bytes), mixing buffer/view/split ownership, message history, modal state, jobs, and UI controllers in a single struct. `src/editor/include/editor/` exported 37 headers, forcing 21 lower-layer unit tests to link against `novus_editor_dep`. Inside `term`, mutable signal-pipe state lived alongside TTY protocol logic in `src/term/src/tty.c`. The main loop in `src/editor/src/app.c` called POSIX TTY and clock functions directly, making full loop behavior impossible to drive deterministically in a unit test.

Finally, `meson.build` compiled with default symbol visibility, and three `clang-tidy` checks (`bugprone-branch-clone`, `misc-use-internal-linkage`, and `bugprone-easily-swappable-parameters`) were disabled or unaddressed.

## Decision

We close these gaps across six coordinated changes:

### Full `Lsp` opacity

`Lsp`, `LspDoc`, `LspServer`, `LspUi`, overlays, diagnostics, and mirrors are opaque behind private headers inside `src/lsp/src/`: `lsp_internal.h`, `ui_internal.h`, `overlay_internal.h`, `diag_internal.h`, `mirror_internal.h`, and `lsp_test_internal.h`. Internal JSON and URI headers moved out of `src/lsp/include/lsp/` into `src/lsp/src/`. Negative encapsulation probes in `tools/check_encapsulation.py` verify that public callers cannot take `sizeof` on those types or include the private headers; the probe suite now passes 70/70 checks (2 positive, 43 opaque-type, and 25 private-header probes).

### End-to-end `Allocator` dependency injection

Every library subsystem receives its `Allocator` explicitly from its caller. Ambient `allocator_heap()` calls are restricted to `src/core/src/allocator.c` (definition) and `src/editor/src/app.c` (composition root), enforced by the `no-ambient-heap` rule in `tools/check_conventions.py`. The `FaultAllocator` harness (`tests/unit/fault_allocator.h`) wraps a backing allocator to inject failures after a specified allocation count and detect leaks on teardown. Dedicated OOM sweep tests in `tests/unit/test_oom.c` exercise core, buffer, editor, and workspace allocation paths under every reachable failure point.

### Interface segregation and module decomposition

Wide signatures were grouped into cohesive parameter structs: `LayoutEnv` (`src/term/include/term/layout.h`), `StatusInfo` (`src/ui/include/ui/statusline.h`), and `ConfigRuntimePort` (`src/config/include/config/config_port.h`).

Oversized implementation files were split along clear responsibilities with module-private headers:

- `src/buffer/src/`: `piece_tree.c`, `piece_tree_avl.c`, `piece_tree_query.c`, and `piece_tree_internal.h`.
- `src/editor/src/`: `picker_*`, `tree_*`, `popup_*`, `ex_*`, `filter_*`, `render_*`, and `editor_*` sub-modules with matching `*_internal.h` headers.

### `Workspace`, `Session`, and `MsgLog` decomposition and public surface pruning

Document, view, and split-tree ownership moved into an opaque `Session` (`src/editor/src/session.h` and `src/editor/src/session.c`), while the status message buffer and ring history moved into a heap-allocated `MsgLog` (`src/editor/src/workspace_internal.h`). Modal flags, scheduling budgets, and viewport dimensions were grouped into `ModalState`, `FrameTiming`, and `ViewportDims`. `struct Workspace` shrank from 61 to 28 members (`sizeof(Workspace)` from 13,640 to 2,912 bytes), and `src/editor/src/app.c` constructs it through the opaque `ws_create` entry point.

Thirty-six internal headers moved from `src/editor/include/editor/` to `src/editor/src/`, leaving `src/editor/include/editor/app.h` as the sole public header of `novus_editor`. As a result, 21 lower-layer unit tests no longer depend on `novus_editor_dep`.

### `tty_signal` isolation and `AppHostPort`

POSIX signal-pipe plumbing and its signal-handler state moved out of `src/term/src/tty.c` into `src/term/src/tty_signal.h` and `src/term/src/tty_signal.c`, leaving `tty.c` with zero mutable globals.

`AppHostPort` (`src/editor/src/app_port.h`) splits the event loop's host environment into terminal, I/O, clock, and allocator sub-ports. `app_run_with_host` (`src/editor/src/app.c`) drives the real event loop against any conforming port, allowing `tests/unit/test_app_loop.c` to run deterministic headless loop scenarios paired with `FaultAllocator` and fake terminal I/O.

### Static analysis and symbol visibility hardening

`.clang-tidy` now enables `bugprone-branch-clone`, `misc-use-internal-linkage`, and `bugprone-easily-swappable-parameters` with `MinimumLength: 3`. Under `WarningsAsErrors: 'bugprone-*,clang-analyzer-*'`, branch clones and 3+ swappable parameter runs fail analysis directly, while internal-linkage findings are cleaned across all modules.

`meson.build` passes `-fvisibility=hidden` project-wide so internal symbols are not exported from shared artifacts or test plugins. The ABI mismatch test fixture (`tests/fixtures/abi_fixture.c`) marks its exported entry points explicitly with `[[gnu::visibility("default")]]`.

## Rejected alternatives

- Keep `Workspace` flat and hide only its pointer behind `workspace.h`: leaves unrelated state coupled inside a 13.6 KB struct and blocks independent testing of session lifetime and message logging.
- Allow `allocator_heap()` as a default fallback when a caller passes a null allocator: silently hides uninjected dependencies and lets allocation paths escape `FaultAllocator` OOM sweeps.
- Keep signal-pipe globals inside `tty.c`: keeps POSIX async-signal plumbing mixed with escape-sequence parsing and terminal negotiation.
- Test the event loop by spawning a PTY subprocess: slower, timing-sensitive, and unable to inject exact allocation failures or monotonic clock steps.
- Rely on static linkage alone without `-fvisibility=hidden`: leaves non-static helper symbols visible by default in dynamic artifacts.

## Consequences

- Easier: new subsystems cannot accidentally bypass the injected allocator or peek into `Lsp` or `Workspace` internals. The entire event loop is testable without a real terminal, clock, or heap fallback. Lower-layer tests compile and link without `novus_editor`.
- Harder: adding a new allocation path requires threading `Allocator` through its owner rather than grabbing the heap directly. Test fixtures built as shared modules must annotate intentionally exported symbols with `[[gnu::visibility("default")]]`.

## References

- [ADR-0003](0003-arena-slab-paged-memory-model.md) (arena, slab, and paged memory model)
- [ADR-0010](0010-opaque-adts-and-allocator-interface.md) (opaque ADTs and allocator interface)
- [ADR-0011](0011-acyclic-module-dag-and-ports-adapters.md) (acyclic module DAG and ports-and-adapters boundaries)
- [ADR-0012](0012-buffer-observer-and-polymorphic-sources.md) (buffer observer and polymorphic text and highlight interfaces)
- Code: `src/editor/include/editor/app.h`, `src/editor/src/app_port.h`, `src/editor/src/session.h`, `src/term/src/tty_signal.h`, `tests/unit/fault_allocator.h`, `tests/unit/test_oom.c`, `tests/unit/test_app_loop.c`, `tools/check_conventions.py`, `tools/check_encapsulation.py`
