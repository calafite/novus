# ADR-0011: Acyclic module DAG and ports-and-adapters boundaries

- status: accepted
- date: 2026-12-28
- deciders: Novus maintainers

## Context

Previously, all sources compiled into a single `novus_core` static library with one shared `src/` include root. That setup allowed upward and mutual header dependencies: `src/core/tty.c` included `term/input.h`, `ui` reached directly into `editor` and `lsp`, `lsp/host.h` included `editor/workspace.h`, and `config` included `editor`. As a result, lower and middle layers could not be compiled or reasoned about independently of the full editor workspace.

## Decision

We will split the build into 13 per-layer Meson static libraries (`novus_core_base`, `novus_git`, `novus_text`, `novus_buffer`, `novus_regex`, `novus_selection`, `novus_syntax`, `novus_grammar`, `novus_term`, `novus_lsp`, `novus_ui`, `novus_config`, and `novus_editor`) wired as a strict acyclic DAG, with `src/main.c` reduced to a one-line delegation into `editor/app.h`.

- Move terminal session handling (`tty`) out of `core` into `src/term/src/tty.c` so `core` has no upward dependency on `term`.
- Extract `Theme` and `HitMap` into `ui` and decouple `ui` from both `editor` and `lsp` by passing view-model snapshots rather than workspace or diagnostic internals.
- Invert `lsp` onto a segregated hexagonal port (`LspHostPort` in `src/lsp/include/lsp/host_port.h`), split into document, UI, and edit sub-ports, with `editor` supplying the concrete adapter bridge.
- Invert `config` onto a segregated hexagonal port (`ConfigPort` in `src/config/include/config/config_port.h`), split into runtime and format sub-ports, with `editor` supplying the concrete adapter bridge.
- Enforce the allowed include matrix and block cross-module private header includes with `tools/check_conventions.py --all --check-dag`, wired into the Meson `gates` test suite.

## Rejected alternatives

- Keep the `novus_core` monolith and document layering guidelines only: without separate Meson include paths and an automated DAG check, cross-layer includes creep back in under feature pressure.
- Pass a single monolithic editor callback table into `lsp` and `config`: violates interface segregation and obscures which capabilities each layer actually requires.
- Merge `editor`, `lsp`, `ui`, and `config` into one upper-layer library: preserves cycles among the largest subsystems and blocks isolated compilation of UI, protocol, and configuration logic.

## Consequences

- Easier: every layer below `editor` compiles and can be tested without pulling in workspace state. Dependency direction is explicit and verified on every test run. `src/main.c` holds no startup or lifecycle logic of its own.
- Harder: adding a capability needed by `lsp` or `config` from `editor` requires extending the relevant sub-port and adapter bridge instead of including an editor header directly. Some existing unit tests still link `novus_editor_dep` transitively, which remains straightforward to narrow over time.

## References

- [ADR-0009](0009-first-party-terminal-stack.md) (first-party terminal stack)
- [ADR-0010](0010-opaque-adts-and-allocator-interface.md) (opaque ADTs and allocator interface)
- [C4 architecture diagrams](../architecture/c4.md)
- Code: `meson.build`, `tools/check_conventions.py`, `src/lsp/include/lsp/host_port.h`, `src/config/include/config/config_port.h`, `src/main.c`
