# ADR-0017: one static table for built-in language defaults

- status: accepted
- date: 2026-12-30
- deciders: Novus maintainers

## Context

File detection, generic lexer shebang matching, comment prefixes, indentation,
and grammar names were maintained in separate switches and arrays. Metadata-only
languages could not receive editor defaults without a lexer, and documentation
could describe values that did not match detection behavior.

## Decision

Keep one immutable table in `src/syntax` for canonical language names, file
extensions, exact file names, shebang interpreters, comment forms, indentation,
optional lexer kinds, and grammar names. Detection checks exact file names,
extensions, then shebangs. The existing C++ to C lexer behavior and JSX and TSX
lexer mappings remain explicit table data.

Consumers borrow records and string literals from the static table. User
configuration remains a separate layer and may override built-in defaults.

## Rejected alternatives

- Keep lexer detection and editing defaults in separate lists: this preserves
  duplicated policy and allows them to disagree.
- Add a default language record when each feature needs one: this makes a
  language appear only in the features that happen to have added it.

## Consequences

Metadata-only languages can be detected and receive comments and indentation
without claiming lexer support. The table is the place to add or review built-in
language identity and defaults. Consumers must not mutate its static storage.
The table adds a small linear lookup at file-open and editor-option resolution;
the set is fixed and small.

## References

- [Built-in language defaults](../languages.md#built-in-languages)
- [Built-in lexers and tree-sitter highlighting](0006-builtin-lexers-and-treesitter-highlighting.md)
