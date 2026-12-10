# ADR-0004: No unbounded call-stack recursion

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from DEVELOPMENT.md)

## Context

Tree balancing, regex compilation and NFA execution must not depend on call-stack depth, and the editor must not crash on adversarial input. See sections 5 and 6 of DEVELOPMENT.md and "Streaming PikeVM Regular Expression Engine" in DESIGN.md.

## Decision

Unbounded call-stack recursion is forbidden, including recursive-descent parsing. Traversals use explicit fixed-capacity ancestor arrays sized for the maximum tree height, or scratch-allocated worklists. The regex and command parsers use explicit operator stacks with nesting caps. Cleanup uses forward-only `goto cleanup;`. Backward `goto`, `setjmp` and `longjmp` are also forbidden.

## Rejected alternatives

- Recursive-descent parsing: listed as forbidden in DEVELOPMENT.md section 5. The regex parser uses an explicit stack with a fixed nesting cap instead. DEVELOPMENT.md gives no other rejected alternative.

## Consequences

- Easier: worst-case stack use is bounded and independent of input. The regex engine's `O(m * n)` bound comes with "zero stack overflow risk on adversarial patterns".
- Harder: algorithms must be written with explicit stacks. Limits (nesting caps, a program-size cap of about 64 Ki regex instructions) must be chosen and surfaced as recoverable errors.

## References

- DEVELOPMENT.md (maintainers' coding notes, kept outside the repository): section 5
- DESIGN.md (maintainers' design notes, kept outside the repository): "Streaming PikeVM Regular Expression Engine"
- Code: `src/regex/regex.h` (`REGEX_MAX_NEST`, `REGEX_MAX_INSTS`)
