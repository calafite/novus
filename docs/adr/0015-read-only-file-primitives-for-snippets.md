# ADR-0015: read-only file primitives for snippets

- status: accepted
- date: 2026-12-29
- deciders: maintainer

## Context

[ADR-0014](0014-workspace-bus-registries-overlays-and-mruby.md) embeds mruby with `MRB_NO_STDIO` and rejects its IO gems. Snippets need to insert the contents of files the user keeps (a segment tree, a license header) and to define one snippet per file in a directory. Scripts can already read any file through `Novus.open(path).text`, at the price of creating a buffer and changing focus, which a snippet block is not allowed to do.

The editor is single threaded, so a read that blocks or never ends freezes it.

## Decision

We will add two host primitives, `Novus.read(path)` and `Novus.list_dir(path)`, implemented by the editor behind `ScriptPort` with the existing `core/fs` functions.

- Both are read-only. No write, process, or network access is added.
- Both are bounded on the handle that was actually opened: a read accepts a regular file of at most 1 MiB, and a listing at most 65,536 entries. There is no check of the path followed by a separate open.
- Files are opened without blocking, so a FIFO is rejected as not regular.
- What `snippet_dir` and the startup folder load is always data. No file in them is evaluated, and no path is spliced into Ruby source.

## Rejected alternatives

- Linking `mruby-io`: it brings writing, pipes, and process control, far more than inserting a file needs.
- Telling scripts to use `Novus.open(path).text`: it creates buffers and moves focus, which fails inside a snippet block.
- Project-local snippet directories: a cloned repository could then supply content the user inserts without reading it.

## Consequences

Plugins can read any file the user can, up to the cap, without a buffer appearing. This widens the earlier sandbox only slightly, since `Novus.open` already allowed it, but plugins remain trusted code. File snippets cannot hold binary data or more than 1 MiB.

## References

- [ADR-0014](0014-workspace-bus-registries-overlays-and-mruby.md)
- [Plugins: snippets](../plugins.md#snippets)
