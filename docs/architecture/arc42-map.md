# arc42 coverage map

Maps each [arc42](https://arc42.org) architecture concern to the place where Novus documents it. It contains no architecture content of its own: it points to the single source of truth for each concern. Entries marked **new** were added with the knowledge base; entries marked **gap** are not yet documented in a dedicated place.

The maintainers' design notes ([DESIGN.md](../../DESIGN.md)) and coding notes ([DEVELOPMENT.md](../../DEVELOPMENT.md)) are the long-form architecture and coding documents.

| arc42 section | Concern | Where it is documented | Status |
| :--- | :--- | :--- | :--- |
| 1. Introduction and goals | What Novus is, who it is for, main features | [README.md](../../README.md) (overview, highlights); the intro and the "Architectural Decisions Summary" of [DESIGN.md](../../DESIGN.md); [getting-started](../getting-started.md) | Existing |
| 2. Constraints | C23 toolchain (GCC 14+ / Clang 20+), POSIX, Meson, no mutable globals, no `malloc` outside `src/core`, no recursion, dependency gates | [README.md](../../README.md) Requirements; [DEVELOPMENT.md](../../DEVELOPMENT.md) sections 5-7; [CONTRIBUTING.md](../../CONTRIBUTING.md); [ADR-0003](../adr/0003-arena-slab-paged-memory-model.md), [ADR-0004](../adr/0004-no-recursion-rule.md), [ADR-0008](../adr/0008-third-party-dependency-admission.md) | Existing + new ADRs |
| 3. Context and scope | Users, terminal, filesystem, language servers, shell filters | [c4.md](c4.md) level 1; [DESIGN.md](../../DESIGN.md) "System Architecture & Event Pipeline"; [lsp](../lsp.md), [configuration](../configuration.md) | New diagram |
| 4. Solution strategy | Selection-first modal editing, first-party core, piece table, arena memory, single-threaded loop, optional libraries | [DESIGN.md](../../DESIGN.md) "Architectural Decisions Summary"; [ADR index](../adr/README.md) | Existing + new ADRs |
| 5. Building-block view | Modules and their responsibilities | [c4.md](c4.md) levels 2-3; [DESIGN.md](../../DESIGN.md) "Directory Structure" | New diagrams |
| 6. Runtime view | Event loop, input to render, undo/redo, async filters, LSP request lifecycle, budgeted step functions | [DESIGN.md](../../DESIGN.md) event-pipeline flowchart, "Long-Running Operations", "Asynchronous Shell Filter Pipes", "Language Server Client"; [ADR-0007](../adr/0007-single-threaded-event-loop-and-lsp-client.md) | Existing |
| 7. Deployment view | Build options, install layout, release tarballs, CI build matrix | [building](../building.md); [README.md](../../README.md) Install; `.github/workflows/ci.yml` and `release.yml` | New guide |
| 8. Cross-cutting concepts | Memory model, change sets, lossless UTF-8, error handling, terminal restoration, configuration, testing, debugging | [DESIGN.md](../../DESIGN.md) (Memory Model, Change Sets, Lossless UTF-8, Terminal Restoration); [DEVELOPMENT.md](../../DEVELOPMENT.md) sections 4-6; [testing](../testing.md); [debugging](../debugging.md); [configuration](../configuration.md) | Existing + new guides |
| 9. Architecture decisions | Significant, costly-to-reverse decisions with rejected alternatives | [docs/adr](../adr/README.md) | New |
| 10. Quality requirements | Latency and responsiveness (budgeted steps, lexer convergence), worst-case bounds (`O(log n)` edits, `O(m * n)` regex), lossless byte fidelity, crash-safe saves, warning-free builds, sanitizer-clean tests | [DESIGN.md](../../DESIGN.md) (per-algorithm bounds, Smart Atomic Saves); [DEVELOPMENT.md](../../DEVELOPMENT.md) section 6; [testing](../testing.md) | Scattered; no consolidated quality scenarios (**gap**) |
| 11. Risks and technical debt | Known limitations and open items | Consequences sections of the [ADRs](../adr/README.md); [DESIGN.md](../../DESIGN.md) Milestone 14 follow-ups; [troubleshooting](../troubleshooting.md); [SECURITY.md](../../SECURITY.md) | Partial (**gap**: no single risk register) |
| 12. Glossary | Domain terms | [glossary](../glossary.md) | New |

## Keeping the map current

When a change adds or moves documentation for one of these concerns, update the row in the same pull request. A decision that invalidates an ADR is recorded as a new ADR that supersedes it (see [docs/adr](../adr/README.md)).
