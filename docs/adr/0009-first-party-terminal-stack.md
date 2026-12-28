# ADR-0009: First-party terminal stack; no ncurses

- status: accepted
- date: 2026-12-10
- deciders: Novus maintainers (recorded retroactively from [DESIGN.md](../../DESIGN.md) and [DEVELOPMENT.md](../../DEVELOPMENT.md))

## Context

Terminal input decoding, `CSI u` disambiguation, synchronized output framing and 24-bit cell diffing are core editor mechanics. See the "Terminal Stack" row of the summary and "Terminal Rendering & Input Protocols" in [DESIGN.md](../../DESIGN.md), and section 7 of [DEVELOPMENT.md](../../DEVELOPMENT.md).

## Decision

Novus implements its own terminal layer: raw `termios`, a `CSI u` + legacy VT input state machine, bracketed paste, a double-buffered 2D cell grid with per-grid overflow pools, a differ that emits minimal synchronized output (`CSI ? 2026`), and OSC 52 for the clipboard. Every terminal state change has a matching restore sequence, and crash handlers restore the terminal with async-signal-safe calls.

## Rejected alternatives

- `ncurses` and other general terminal libraries: delegating protocol handling "surrenders control over protocol sequences, adds global hidden state, and creates impedance mismatches with Novus's frame arena and double-buffered cell grid" ([DEVELOPMENT.md](../../DEVELOPMENT.md) section 7).

## Consequences

- Easier: flicker-free rendering, unambiguous key chords, clipboard over SSH and tmux with no extra dependency, and a frame arena that fits the compositor.
- Harder: terminals disagree about widths and protocol support, so Novus probes at startup (`DECRQM ?2027`, `CSI 6n`, the Kitty keyboard query) and falls back. Reproducing terminal bugs is manual ([debugging](../debugging.md)). The signal boundary is the one place mutable process-wide state is permitted.

## References

- [DESIGN.md](../../DESIGN.md) (maintainers' design notes): "Terminal Rendering & Input Protocols", "Terminal Restoration"
- [DEVELOPMENT.md](../../DEVELOPMENT.md) (maintainers' coding notes): section 5 (shared state), section 7
- [ADR-0003](0003-arena-slab-paged-memory-model.md)
- Code: `src/term/`, `src/term/src/tty.c`
