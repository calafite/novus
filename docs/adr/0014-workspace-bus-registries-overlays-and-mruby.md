# ADR-0014: WorkspaceBus, CommandRegistry, OverlayStack, and optional mruby embedding

- status: accepted
- date: 2026-12-28
- deciders: Novus maintainers

## Context

After ADRs 0010 through 0013 established opaque ADTs, an acyclic module DAG, polymorphic buffer contracts, and `Workspace`/`Session` decomposition, adding cross-cutting editor features still required editing central dispatch functions in `src/editor/src/`. Opening, saving, reloading, or closing a buffer triggered hard-coded calls into git signs, the file tree, word completion, and popup state. Ex commands lived in a static table that could not accept late-bound or runtime-defined entries. Floating UI layers (signature help, completion, hover, which-key, prompts, and pickers) each carried separate input-dispatch branches and render calls in `editor_dispatch.c` and `render_frame.c`.

In addition, Novus had no runtime extension host for user automation or `init.rb` startup scripts, and no direct `argv`-based child process launcher to invoke tools such as `git` without passing user or buffer data through a shell.

## Decision

We introduce three internal editor extension mechanisms (`WsBus`, `CommandRegistry`, `OverlayStack`), a live `:inspect` diagnostic command, optional `mruby 4.1.1` embedding behind a new `novus_script` library, and three editor features built directly on top of those boundaries.

### `WsBus` lifecycle event bus

`WsBus` (`src/editor/src/ws_bus.h`, `src/editor/src/ws_bus.c`) is an opaque, reentrancy-safe synchronous event bus owned by `Workspace`. It broadcasts 9 typed lifecycle events:

- `WS_EVT_BUF_OPENED`, `WS_EVT_BUF_RELOADED`, `WS_EVT_BUF_SAVED`, `WS_EVT_BUF_CLOSED`
- `WS_EVT_FOCUS_CHANGED`, `WS_EVT_THEME_CHANGED`, `WS_EVT_OPTIONS_CHANGED`
- `WS_EVT_DIRTY_CHANGED`, `WS_EVT_CURSOR_MOVED`

Subscribers register a callback, opaque context pointer, and borrowed name, receiving a nonzero subscription identifier. Calling `ws_bus_subscribe`, `ws_bus_unsubscribe`, or a nested `ws_bus_emit` during dispatch is safe: newly added observers do not receive the in-flight event, and unsubscribed slots are tombstoned until the outermost emit returns and compacts them.

Five built-in subscribers attach to `WsBus`: `gitsigns`, `tree`, `words`, `complete`, and `githunk`. Incremental syntax and tree-sitter relexing do not subscribe to `WsBus`; they remain attached directly to `Buffer` via `BufferObserver` (`syntax_cache_as_observer` and `grammar_parse_as_observer`) and pull text on demand so per-edit change sets stay decoupled from workspace-level lifecycle notifications.

### `CommandRegistry` late-bound ex commands

`CommandRegistry` (`src/editor/src/cmd_registry.h`, `src/editor/src/cmd_registry.c`) replaces static table dispatch for ex commands and command-line prefix completion. Each registration copies its `name`, `alias`, and `usage` slices into registry-owned storage, allowing both static built-ins and dynamically allocated runtime commands to share one lookup path.

Fifty-seven built-in commands register through `CommandRegistry`, covering the core table in `ex_commands.c` along with `:inspect`, `:eval`, `:ruby-load`, `:plugins`, `:plugin-load`, `:plugin-unload`, `:plugin-reload`, `:grep`, `:git-preview`, `:git-stage`, and `:git-revert`. `cmd_reg_replace` permits replacing only existing dynamic entries matched by primary name, returning `STATUS_ERR_CONFLICT` if a caller tries to shadow a built-in, match only an alias, or collide with another command's alias. `cmd_reg_remove` supports dynamic command removal on plugin unload or rollback. The `EX_CMD_RAW_TAIL` flag passes the unparsed remainder of the command line as a single argument, used by `:eval` and `:grep` so Ruby expressions and search patterns are preserved verbatim.

### `OverlayStack` unified input and z-order rendering

`OverlayStack` (`src/editor/src/overlay.h`, `src/editor/src/overlay.c`) registers floating layers through an `OverlayVtable` (`is_active`, `handle_event`, `render`, `dismiss`) and a signed integer priority. Input events dispatch across active overlays from highest to lowest priority until one consumes the event; rendering paints active overlays from lowest to highest priority so higher-priority layers appear on top. Ties preserve registration order.

Seven built-in overlays register on the stack:

| Overlay | Priority |
| :--- | :--- |
| `signature` | 10 |
| `completion` | 20 |
| `hover` | 30 |
| `githunk` | 35 |
| `which_key` | 40 |
| `prompt` | 90 |
| `picker` | 100 |

`INPUT_EVENT_MOUSE` remains outside `OverlayStack` inside `src/editor/src/editor_dispatch.c` so mouse clicks, drags, and scrolls continue to resolve directly against the rendered `HitMap` without duplicating hit-test geometry in every overlay vtable.

### Live `:inspect` command

`src/editor/src/inspect.c` registers `:inspect [all|buffers|commands|bus|overlays|lsp|grammars|plugins]` through `CommandRegistry` as a late-bound feature outside `ex_commands.c`. It writes a live snapshot of open buffers, registered commands, `WsBus` subscribers, `OverlayStack` entries and priorities, LSP server state, loaded grammars, and Ruby plugin state into a read-only `*inspect*` scratch buffer.

### Optional `mruby 4.1.1` embedding (`novus_script`)

Scripting lives in a 14th acyclic Meson static library, `novus_script` (`src/script/`), which depends only on `novus_core_base` and the optional `mruby` subproject; `novus_editor` depends on `novus_script`. The build pulls the official `mruby 4.1.1` release tarball (which vendors Prism) via `subprojects/mruby.wrap` and compiles it out of tree using a Meson `custom_target` (`subprojects/packagefiles/mruby/meson.build`). The custom build config (`build_config/novus.rb`) sets `MRB_NO_STDIO` and includes a minimal gem set (`mruby-compiler`, `mruby-eval`, `mruby-metaprog`, `mruby-string-ext`, `mruby-array-ext`, `mruby-hash-ext`, `mruby-enumerator`, `mruby-numeric-ext`, `mruby-sprintf`, `mruby-error`, `mruby-proc-ext`, `mruby-symbol-ext`) with no IO or socket gems.

To respect [ADR-0003](0003-arena-slab-paged-memory-model.md) and [ADR-0010](0010-opaque-adts-and-allocator-interface.md), `src/script/src/mruby_vm.c` overrides `mrb_basic_alloc_func` and prefixes every mruby allocation with `MrbAllocHdr` storing the owning `Allocator` and byte size. A `thread_local Allocator active_allocator` routes `mrb_open()` and VM execution calls through the `ScriptVm`'s injected `Allocator` so reallocations and frees stay paired per VM and remain visible to `FaultAllocator` leak checks.

`ScriptVm` initializes lazily on the first `:eval`, `:ruby-load`, `:plugin-load`, or discovered plugin / startup `init.rb` under `$XDG_CONFIG_HOME/novus/` (or `~/.config/novus/`), so sessions that never invoke Ruby pay zero VM startup cost. Communication between `novus_script` and `novus_editor` crosses the segregated `ScriptPort` (`src/script/include/script/script_port.h`), split into `ScriptBufferPort`, `ScriptViewPort`, `ScriptHostPort`, `ScriptUiPort`, and `ScriptPluginPort`, bridged by `src/editor/src/script_bridge.c` and `src/editor/src/script_hooks.c`. The VM exposes `Novus` (`plugin`, `plugin_option`, `require_relative`, `command`, `on`, `map`, `unmap`, `pick`, `message`, `error`, `exec`, `buffer`, `buffers`, `view`, `open`, `scratch`, plus compatibility helpers) along with `Novus::Buffer`, `Novus::View`, `Novus::Selection`, `Novus::Event`, and `Novus::Plugin`.

`PluginManager` (`src/editor/src/plugin_mgr.h`, `src/editor/src/plugin_mgr.c`, `src/editor/src/plugin_cmd.c`) tracks commands, event hooks, keymaps, unload callbacks, loaded files, and options per plugin. It provides lexicographic discovery (`plugins/*.rb` and `plugins/<name>/init.rb` before `init.rb`), canonicalized `require_relative` confined to each plugin's root directory, atomic rollback of commands, hooks, and keymaps when a `Novus.plugin` block raises, and hot-reload via `:plugin-reload` that preserves stored options without duplicating hooks. Building with `-Dmruby=disabled` compiles `src/script/src/stub.c`, keeping `novus_script` and callers unchanged while returning `STATUS_ERR_NOT_FOUND` for script evaluation.

### Validating features and `process_spawn_argv`

Three user-facing features exercise these new boundaries without adding hard-coded hooks to core dispatch loops:

- Workspace live grep and syntax-highlighted picker preview (`src/editor/src/grep.c`, `src/editor/src/picker_preview.c`): registers `:grep [pattern]` with `EX_CMD_RAW_TAIL`, binds `Space /`, scans files asynchronously with a 512 KiB per-file read limit and 2,000-match cap, and renders a syntax-highlighted preview capped at 64 KiB inside the picker.
- Non-recursive tree-sitter structural selections (`src/grammar/src/ast_select.c`, `src/grammar/include/grammar/parse.h`): adds iterative (non-recursive) AST expansion and shrinking (`Alt-o`/`Alt-i`), structural text objects for functions, classes, and parameters (`maf`/`mif`/`mac`/`mic`/`maa`/`mia`), and next/previous function and class motions (`]f`/`[f`/`]c`/`[c`). Stubs in `src/grammar/src/stub.c` keep `-Dtreesitter=disabled` compiling cleanly.
- Interactive git hunk preview, stage, and revert (`src/editor/src/githunk.c`, `src/core/src/proc.c`): subscribes to `WsBus` (`githunk`), registers `:git-preview`, `:git-stage`, and `:git-revert` (`Space g p/s/r`), registers the `githunk` overlay at priority 35, and invokes `git` through the new `process_spawn_argv` helper in `src/core/include/core/proc.h` rather than shell interpolation.

## Rejected alternatives

- Keep lifecycle hooks and overlay routing hard-coded inside `workspace.c`, `editor_dispatch.c`, and `render_frame.c`: forces every new feature or script callback to modify central dispatch code and prevents runtime registration.
- Subscribe syntax lexing and tree-sitter incremental parsing to `WsBus`: workspace lifecycle events do not carry per-edit `ChangeSet` ranges, and pushing those through the bus would blur the separation between buffer-level observers and workspace-level observers.
- Allow dynamic or scripted commands to overwrite built-in ex commands: lets an `init.rb` script silently break core operations such as `:w` or `:q` or hijack aliases.
- Route `INPUT_EVENT_MOUSE` through `OverlayStack`: would force every overlay vtable to re-implement hit-map lookup or duplicate screen coordinates already tracked by `HitMap`.
- Embed mruby with its default `malloc` allocator or full stdlib gems: violates the no-`malloc`-outside-`core` rule, breaks `FaultAllocator` accounting, and exposes unrestricted filesystem and network IO to editor scripts.
- Invoke `git` via `process_spawn` and a shell command string: introduces shell-quoting hazards for paths and patches when `process_spawn_argv` executes the binary directly.

## Consequences

- Easier: new features and Ruby extensions subscribe to workspace events, register commands, and layer overlays without modifying central switch statements. Runtime introspection via `:inspect` exposes live registry, bus, and overlay state. Builds without Ruby, tree-sitter, LSP, or TOML still compile through dedicated stubs.
- Harder: building with mruby enabled requires `ruby` and `bison` at configure/build time and compiles `libmruby.a` out of tree on the first build. Any new script-facing editor capability must be explicitly exposed through `ScriptPort` and wired in `script_bridge.c`. The encapsulation suite grows from 70 to 71 probes to cover `script/script.h`, `script/script_port.h`, and opaque `ScriptVm`.

## References

- [ADR-0003](0003-arena-slab-paged-memory-model.md) (arena, slab, and paged memory model)
- [ADR-0004](0004-no-recursion-rule.md) (no unbounded call-stack recursion)
- [ADR-0008](0008-third-party-dependency-admission.md) (third-party dependency admission policy)
- [ADR-0010](0010-opaque-adts-and-allocator-interface.md) (opaque ADTs and allocator interface)
- [ADR-0011](0011-acyclic-module-dag-and-ports-adapters.md) (acyclic module DAG and ports-and-adapters boundaries)
- [ADR-0012](0012-buffer-observer-and-polymorphic-sources.md) (buffer observer and polymorphic text and highlight interfaces)
- [ADR-0013](0013-session-decomposition-allocator-di-and-app-port.md) (session decomposition, allocator DI, AppHostPort, and visibility hardening)
- Code: `src/editor/src/ws_bus.h`, `src/editor/src/cmd_registry.h`, `src/editor/src/overlay.h`, `src/editor/src/inspect.h`, `src/editor/src/script_bridge.h`, `src/editor/src/plugin_mgr.h`, `src/editor/src/grep.h`, `src/editor/src/picker_preview.h`, `src/editor/src/githunk.h`, `src/script/include/script/script.h`, `src/script/include/script/script_port.h`, `src/grammar/include/grammar/parse.h`, `src/core/include/core/proc.h`, `subprojects/mruby.wrap`
