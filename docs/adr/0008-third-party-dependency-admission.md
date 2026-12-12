# ADR-0008: Third-party dependency admission policy (tree-sitter, yyjson, tomlc17)

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from [DEVELOPMENT.md](../../DEVELOPMENT.md))

## Context

Core editor mechanics stay first-party, but reinventing commodity formats is wasteful. [DEVELOPMENT.md](../../DEVELOPMENT.md) section 7 draws the boundary: libraries are for *interpreting data*, not *displaying text*. See "External Library & Dependency Policy" in [DEVELOPMENT.md](../../DEVELOPMENT.md).

## Decision

A library is admitted only if it passes all four gates:

1. Domain boundary: a non-core commodity problem that does not dictate buffer, selection, modal or terminal architecture.
2. C interface and isolation: a pure C API, no hidden global mutable state, no interference with signals, stdio or terminal modes, and custom allocator hooks or caller-owned buffers.
3. Footprint and build: small and self-contained, building cleanly as a Meson subproject.
4. License: MIT, BSD, ISC or Apache-2.0.

The admitted libraries:

| Library | Purpose | Admitted for |
| :--- | :--- | :--- |
| tree-sitter | incremental parsing runtime | user-configured grammars ([ADR-0005](0005-tree-sitter-optional-via-dlopen.md)). It is the one deliberate exception that sits inside a core mechanic, and its allocator hook is installed once at startup. |
| yyjson | JSON parser and writer | LSP JSON-RPC bodies, through its caller-supplied allocator interface |
| tomlc17 | TOML parser | `languages.toml`. Options, keymaps and palettes stay in the first-party `rc` language. |

Each is a pinned Meson wrap behind a feature option (`-Dtreesitter`, `-Dlsp`, `-Dlanguages_toml`).

## Rejected alternatives

- General terminal libraries such as `ncurses`: strictly rejected ([ADR-0009](0009-first-party-terminal-stack.md)).
- Bespoke JSON or TOML parsers: rejected as reinventing standardized commodity formats. The JSON/TOML *lexers* stay first-party because highlighting is core editor mechanics.
- An interchange format for Novus's own configuration: rejected. `rc` stays first-party, and only `languages.toml` (declarative data) uses TOML.

## Consequences

- Easier: no hand-written JSON, TOML or incremental-parser code to maintain, and optional features can be compiled out.
- Harder: every new dependency must clear the four gates. Wraps add a one-time network dependency at first configure. The stub sources (`src/lsp/stub.c`, `src/grammar/stub.c`, `src/config/toml_stub.c`) must be kept in step with the real ones.

## References

- [DEVELOPMENT.md](../../DEVELOPMENT.md) (maintainers' coding notes): section 7
- [DESIGN.md](../../DESIGN.md) (maintainers' design notes): "User-Configured Grammars (Tree-sitter)", "Language Server Client", "Language Configuration File (`languages.toml`)"
- [building](../building.md)
- Code: `subprojects/*.wrap`, `meson.options`
