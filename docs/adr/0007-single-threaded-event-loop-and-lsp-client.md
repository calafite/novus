# ADR-0007: Single-threaded poll loop with a config-driven LSP client

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from [DESIGN.md](../../DESIGN.md))

## Context

Diagnostics, navigation, completion and formatting should be available from any language server without freezing the UI. [DESIGN.md](../../DESIGN.md) also requires no background-thread locking. See "System Architecture & Event Pipeline" and "Language Server Client" in [DESIGN.md](../../DESIGN.md).

## Decision

Novus runs on a single-threaded, non-blocking POSIX `poll` loop, and the LSP client lives inside it. Servers are configured per language, started lazily, one per (language, root) pair, and speak JSON-RPC with `Content-Length` framing over non-blocking stdio pipes. The client reuses the async filter-pipe process layer, parses and writes JSON with yyjson, and sends per-buffer document versions with change sets. A response for an older version is remapped (positions only) or discarded (edits). A crashed server is reported and restarted on the next request. On quit Novus sends `shutdown` and `exit` and waits a bounded time before killing the process group. Work that may touch a whole buffer runs as resumable step functions with a time budget (about 8 ms per iteration).

## Rejected alternatives

[DESIGN.md](../../DESIGN.md) names no rejected threaded design. It states the single-threaded loop as the premise ("without background thread locking") and requires that "nothing in the client blocks the event loop".

## Consequences

- Easier: no locks and no cross-thread ownership. The buffer, views and client share one consistent state, and the client can be tested against a scripted server ([testing](../testing.md)).
- Harder: every long operation must be a budgeted, resumable step function. A slow server's answers arrive when they arrive and must be reconciled with newer edits through document versions.

## References

- [DESIGN.md](../../DESIGN.md) (maintainers' design notes): "System Architecture & Event Pipeline", "Long-Running Operations", "Language Server Client"
- [lsp](../lsp.md), [debugging](../debugging.md)
- Code: `src/lsp/`, `src/core/proc.c`, `src/core/scheduler.c`
