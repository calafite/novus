# ADR-0016: processor time limits for Ruby code

- status: accepted
- date: 2026-12-29
- deciders: maintainer

## Context

[ADR-0014](0014-workspace-bus-registries-overlays-and-mruby.md) runs mruby on the editor's only thread. A block that never returns froze the editor, and unsaved work was lost with it. Snippet blocks and event hooks made this easier to hit, since they run while typing.

## Decision

We will build mruby with `MRB_USE_DEBUG_HOOK` and use its per-instruction hook to stop code that exceeds a budget.

- The budget is processor time of the editor thread, read every 128 instructions: two seconds for snippet blocks and event hooks, ten for everything else. Time spent blocked, for example on a slow disk, costs nothing.
- The hook raises `Novus::Timeout`, derived from `Exception`. Raising between instructions unwinds like any Ruby error, so existing rollback and cleanup apply, and no C code is interrupted midway.
- After the first raise, the code gets 256 more instructions for `ensure` blocks. From then on it is raised again every second instruction. One instruction has to pass in between, because mruby treats the first instruction of a handler as still covered by that handler, and raising there would loop.
- A call that used up its budget has failed, even if it rescued the exception and returned.
- The hook samples processor time every 128 instructions. Code that returns after its deadline but before the next sample keeps its result.
- A nested call shares the earlier deadline.
- An event hook that uses up its own limit is unsubscribed. One that runs out of the limit of the command around it is kept.
- Source is now evaluated inside `mrb_protect_error`, so a nested failure cannot jump over the host frames between two evaluations.
- Compiler context and filename setup also run inside the protected call. The host frees the context after success or failure.

## Rejected alternatives

- An interrupt key: the terminal is in raw mode and only the blocked loop reads it, so it needs a second thread or a signal handler. It could be added later on the same hook.
- `SIGALRM`: a handler may not raise into mruby, so it would need the hook anyway.
- Running Ruby in another thread or process: every buffer call would have to cross it.
- A wall-clock limit: it would stop innocent code when the disk is slow or the machine is busy or was suspended.

## Consequences

Arithmetic-heavy Ruby takes about 1.5 times as long (1.03 s against 0.67 s for a 20 million iteration loop). Reading the processor clock at every sample made that 2.5 times, so the hook reads the wall clock first: a thread cannot use more processor time than has passed. The define changes the layout of `mrb_state`, so the library and `novus_script` must agree on it; `packagefiles/mruby/meson.build` passes it to both and rebuilds the library when its configuration changes. A long call inside the C code of mruby is only stopped once it returns.

mruby can retain parser allocations if compilation raises on allocation failure after creating its parser. The compiler does not return the parser pointer to the host on this path, so the host cannot release it. This is upstream mruby behavior and remains a known allocation-failure limitation.

## References

- [ADR-0014](0014-workspace-bus-registries-overlays-and-mruby.md)
- [Plugins: time limits](../plugins.md#time-limits)
