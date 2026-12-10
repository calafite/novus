# ADR-0006: Built-in hand-written lexers alongside tree-sitter highlighting

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from [DESIGN.md](../../DESIGN.md))

## Context

Highlighting must be cheap on every keystroke for common languages, while arbitrary other languages need correct parsing. See the "Syntax Highlighting" row of the summary and "Checkpointed Incremental Lexers" in [DESIGN.md](../../DESIGN.md).

## Decision

Languages shipped with Novus (C/C++, POSIX shell, Markdown, diff, JSON and TOML) use hand-written state-machine lexers in C23. A lexer takes an incoming line state and emits styled spans plus an outgoing line state. The buffer keeps sparse checkpoints (for example every 64 lines) with a dirty watermark, and re-lexing stops early on convergence. Every other language is handled by user-configured tree-sitter grammars ([ADR-0005](0005-tree-sitter-optional-via-dlopen.md)). Filetype detection consults user `language` declarations first, so a grammar can replace a built-in lexer.

## Rejected alternatives

- Hand-maintained rule lists for every language: replaced by tree-sitter for non-built-in languages ([DESIGN.md](../../DESIGN.md): "a real incremental parser is more correct than a hand-maintained rule list").
- Tree-sitter for the built-in languages too: [DESIGN.md](../../DESIGN.md) keeps built-in lexers first-party for "microsecond re-lexing" and records no further reason.

## Consequences

- Easier: built-in languages highlight with no optional dependency, and a typical edit re-lexes only up to the next converged checkpoint.
- Harder: two highlighting engines to maintain. Lexer checkpoints depend on change-set remapping ([ADR-0002](0002-change-sets-and-position-mapping.md)). An edit that changes downstream state is re-lexed in budgeted steps and renders stale states meanwhile.

## References

- [DESIGN.md](../../DESIGN.md) (maintainers' design notes): "Checkpointed Incremental Lexers", "User-Configured Grammars (Tree-sitter)"
- [languages](../languages.md)
- Code: `src/syntax/`
