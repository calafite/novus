# ADR-0005: Tree-sitter is optional and grammars load through dlopen

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from [DESIGN.md](../../DESIGN.md))

## Context

Hand-maintaining highlighting rules for every language is not viable, and an established incremental-parser and grammar ecosystem already exists. See "User-Configured Grammars (Tree-sitter)" in [DESIGN.md](../../DESIGN.md).

## Decision

The tree-sitter runtime is a pinned Meson wrap behind `-Dtreesitter=enabled|disabled|auto`. Grammars are compiled shared objects supplied by the user. `grammar <lang> <path>` loads one with `dlopen` and resolves its `tree_sitter_<lang>` symbol, checking its ABI version against the range the linked runtime supports (a mismatch is a recoverable configuration error). With the option disabled, the `language`, `grammar` and `highlights` directives report that support was not built. The runtime's allocator hook is installed once at startup and routes to `src/core/` wrappers.

## Rejected alternatives

[DESIGN.md](../../DESIGN.md) explains why a real parser is used (it is more correct than a hand-maintained rule list) but does not list alternative loading mechanisms that were rejected. No alternative to `dlopen` is recorded.

## Consequences

- Easier: any language with a grammar can be highlighted without changing Novus. A build without tree-sitter still works (see the no-optional-feature job in [testing](../testing.md)).
- Harder: a grammar is native code running in-process, "as trusted as the config file that names it". ABI mismatches are a user-facing failure mode. Tree-sitter offsets are 32-bit, so buffers over 4 GiB stay unhighlighted. Language injections are out of scope for the first version.

## References

- [DESIGN.md](../../DESIGN.md) (maintainers' design notes): "User-Configured Grammars (Tree-sitter)"
- [DEVELOPMENT.md](../../DEVELOPMENT.md) (maintainers' coding notes): section 7 (the one deliberate exception to first-party core logic)
- [ADR-0006](0006-builtin-lexers-and-treesitter-highlighting.md), [ADR-0008](0008-third-party-dependency-admission.md)
- [languages](../languages.md), [building](../building.md)
- Code: `src/grammar/`, `src/core/dl.c`
