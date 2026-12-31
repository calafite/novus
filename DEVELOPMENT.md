# Novus C23 Development Guide

## 1. Engineering Philosophy

Novus is written in data-oriented C23 (`-std=c23`) built around opaque pointer ADTs, explicit `Allocator` dependency injection, arena and 32-bit slab ownership, length-delimited byte slices, strict fixed-width integer safety, self-documenting code free of redundant comments, and first-party ownership of all core editor mechanics paired with pragmatic library reuse for non-core commodity formats.

Every subsystem owns flat, cache-conscious data layouts behind a narrow public header rather than exposing internal fields or building deep class hierarchies. Lifetimes and allocation paths are explicit at function boundaries: callers pass the state they mutate and the `Allocator` or `Arena` backing any dynamic storage. The goal is code that reads directly from top to bottom, compiles cleanly under maximum strictness, and runs deterministically under sanitizers and allocation-failure sweeps.

---

## 2. Naming Conventions

Identifier naming encodes scope, mutability boundaries, and module ownership without relying on IDE tooltips. Types avoid the `_t` suffix because POSIX reserves `*_t` across standard headers. Public functions carry a short subsystem prefix instead of a redundant global project prefix, keeping at most two words after the prefix where practical, while file-private helpers remain unprefixed `static` functions. Compile-time constants use typed C23 `static constexpr` declarations in `.c` files (or `constexpr` in headers) and typed enums rather than untyped preprocessor macros. GCC 14 and Clang 21 reject non-null pointer initializers in `constexpr` objects with `-std=c23 -Wpedantic -Werror`, including pointer members of structs. Immutable pointer-backed strings and tables therefore remain `static const`; use `constexpr` when the initializer is representable.

| Category | Convention | Examples |
| :--- | :--- | :--- |
| Types (`struct`, `enum`, `union`, handles) | `PascalCase` via `typedef`, no `_t` suffix | `Arena`, `ByteBuffer`, `ByteSlice`, `NodeId`, `ExecStatus` |
| Public module functions | `module_snake_case` (at most 2 words after prefix where practical) | `arena_alloc`, `byte_buffer_append`, `sel_normalize`, `term_flush` |
| File-private helpers | `static` function in `snake_case` | `rotate_left`, `rebalance_path`, `clamp_span` |
| Variables, parameters, struct fields | `snake_case` | `byte_len`, `line_count`, `primary_idx` |
| Enumerators and constants | `SCREAMING_SNAKE_CASE` with domain prefix | `MODE_NORMAL`, `MODE_SELECT`, `STATUS_OK`, `STATUS_ERR_IO` |
| Files and directories | `snake_case` `.h` and `.c` pairs per module | `src/<mod>/include/<mod>/*.h` (public), `src/<mod>/src/` (private headers and `.c`) |

---

## 3. Formatting & Code Purity

Source files use 4-space indentation with zero tab characters and a strict 100-column line limit. Braces follow K&R placement on all declarations and control-flow statements, placing the opening brace at the end of the function signature, `if`, `else`, `for`, `while`, or `switch` line. Braces are mandatory on every control-flow body, including single-statement branches.

Pointer asterisks and top-level qualifiers bind directly to the type rather than the identifier (`Arena* arena`, `const u8* data`, `Buffer* const buf`). Every declaration statement declares at most one variable; comma-chained variable declarations are forbidden.

Every `.c` and `.h` file under `src/` and `tests/` starts at byte zero with a metadata block comment containing non-empty `author`, `created`, and `modified` fields (`YYYY-MM-DD`, with `modified` not preceding `created`). Every header starts with `#pragma once`, compiles standalone, and forward-declares types that appear only behind pointers. Every `.c` implementation file includes headers in three grouped blocks separated by blank lines:

1. Its own matching `.h` header first, verifying standalone compilation.
2. Internal Novus module headers.
3. C23 standard library and POSIX system headers.

Every function definition, including `static` helpers, carries a `/** ... */` doc block immediately above it whose summary prose, `@param`, and `@return` descriptions start lowercase. Keep inline comments limited to non-obvious structural invariants, subtle POSIX or terminal protocol edge cases, or asymptotic guarantees that the type system cannot express. Never use em-dashes in source files, comments, or documentation.

```c
/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-28
 */
#include "core/byte_buffer.h"

#include "core/allocator.h"
#include "core/slice.h"
#include "core/types.h"

#include <string.h>

static constexpr u64 HEADER_ALIGN = 8;

/**
 * round a byte offset up to the next power-of-two alignment boundary.
 *
 * @param offset starting byte offset
 * @param align power-of-two alignment in bytes
 * @return aligned byte offset
 */
[[nodiscard]] static u64 align_up(u64 offset, u64 align) {
    u64 mask = align - 1U;
    return (offset + mask) & ~mask;
}

/**
 * allocate a padded copy of source into an allocator-backed byte buffer.
 *
 * @param allocator valid allocator owning the returned handle and bytes
 * @param source input byte slice to copy
 * @param out_buffer non-null output receiving the created buffer handle
 * @return execution status; STATUS_OK on success or an allocation or overflow error
 */
[[nodiscard]] ExecStatus build_aligned_copy(
    Allocator allocator,
    ByteSlice source,
    ByteBuffer** out_buffer
) {
    if (out_buffer == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_buffer = nullptr;

    u64 padded = align_up(source.len, HEADER_ALIGN);
    if (padded < source.len) {
        return STATUS_ERR_OVERFLOW;
    }

    ByteBuffer* buf = nullptr;
    TRY(byte_buffer_create(allocator, padded, &buf));
    ExecStatus status = byte_buffer_append(buf, source);
    if (status != STATUS_OK) {
        byte_buffer_destroy(buf);
        return status;
    }
    if (padded > source.len) {
        status = byte_buffer_resize(buf, padded);
        if (status != STATUS_OK) {
            byte_buffer_destroy(buf);
            return status;
        }
    }
    *out_buffer = buf;
    return STATUS_OK;
}
```

---

## 4. Architecture, Encapsulation & Ports

Novus exposes stateful module types as opaque forward-declared ADTs in public headers (`src/<mod>/include/<mod>/*.h`) rather than publishing struct layouts. Definitions and internal `*_internal.h` headers stay inside `src/<mod>/src/`. Callers construct handles through explicit create functions returning a `[[nodiscard]]` `ExecStatus` with an out-pointer and tear them down through null-safe destroy functions. This keeps layout changes local to one library, prevents callers from bypassing invariants, and lets `tools/check_encapsulation.py` verify encapsulation directly with the compiler ([ADR-0010](docs/adr/0010-opaque-adts-and-allocator-interface.md)).

The build splits into 14 acyclic per-layer Meson static libraries (`novus_core_base`, `novus_git`, `novus_text`, `novus_buffer`, `novus_regex`, `novus_selection`, `novus_syntax`, `novus_grammar`, `novus_term`, `novus_lsp`, `novus_ui`, `novus_config`, `novus_script`, and `novus_editor`), enforced by `tools/check_conventions.py --all --check-dag` ([ADR-0011](docs/adr/0011-acyclic-module-dag-and-ports-adapters.md), [ADR-0014](docs/adr/0014-workspace-bus-registries-overlays-and-mruby.md)). Cross-module includes of `*_internal.h` or `src/` paths are rejected. `novus_editor` exports only `src/editor/include/editor/app.h`; editor internals live in `src/editor/src/`, with document/view/split ownership decomposed into an opaque `Session`, status history into `MsgLog`, and internal extension points routed through `WsBus`, `CommandRegistry`, and `OverlayStack` ([ADR-0013](docs/adr/0013-session-decomposition-allocator-di-and-app-port.md), [ADR-0014](docs/adr/0014-workspace-bus-registries-overlays-and-mruby.md)). `src/main.c` delegates directly to `app_main`.

Parameter passing separates small immutable descriptors from stateful subsystems. Lightweight value types such as `ByteSlice`, `ByteRange`, `NodeId`, `Allocator`, selections, colors, and compact result structs pass and return by value. Stateful handles pass as an explicit first-argument pointer, with dynamic memory supplied through an injected `Allocator` (`allocator_heap()` or `allocator_from_arena()`). `ByteBuffer` replaces the legacy `HeapBuf` for growable byte storage.

Segregated vtable ports decouple layers and polymorphic engines without pulling concrete internals across boundaries ([ADR-0012](docs/adr/0012-buffer-observer-and-polymorphic-sources.md), [ADR-0013](docs/adr/0013-session-decomposition-allocator-di-and-app-port.md)):

- `TextSource` (`src/buffer/include/buffer/text_source.h`) lets `regex`, `grammar`, `term/layout`, and `lsp/mirror` read text independently of `PieceTree`.
- `HighlightProvider` (`src/syntax/include/syntax/highlight_provider.h`) unifies built-in lexers, tree-sitter grammars, and the composite editor highlighter.
- `LexerStrategy` (`src/syntax/src/lexer_strategy.h`) dispatches individual built-in language lexers inside `novus_syntax`.
- `BufferObserver` (`src/buffer/include/buffer/observer.h`) broadcasts change sets, undo steps, and saves directly from `Buffer`.
- `LspHostPort` (`src/lsp/include/lsp/host_port.h`), `ConfigPort` (`src/config/include/config/config_port.h`), and `ScriptPort` (`src/script/include/script/script_port.h`) invert `lsp`, `config`, and `script` onto segregated sub-ports implemented by `editor`.
- `WsBus` (`src/editor/src/ws_bus.h`), `CommandRegistry` (`src/editor/src/cmd_registry.h`), and `OverlayStack` (`src/editor/src/overlay.h`) decouple editor lifecycle subscribers, late-bound ex commands, and z-ordered floating UI layers inside `novus_editor`.
- `AppHostPort` (`src/editor/src/app_port.h`) isolates the event loop from POSIX TTY, clock, and heap calls so `test_app_loop` drives `app_run_with_host` headlessly.

Closed polymorphism across modal states, regex bytecode, syntax tokens, and lexer kinds uses typed C23 enums (`enum : u8`) and exhaustive `switch` dispatch without `default:` branches, so `-Wswitch-enum` flags unhandled variants at compile time. Any value arriving from outside the process (config files, terminal input, child output) is range-checked before converting to an enum. Stateful lifecycles such as LSP documents and servers use explicit FSM transition functions returning status or rejecting invalid events rather than mutating loose flag combinations.

Memory ownership flows strictly downward from the process composition root (`src/editor/src/app.c`, which supplies `allocator_heap()`) into `Workspace`, `Session`, per-buffer and per-view slab pools and paged text chunks, and the per-frame scratch arena that resets each loop iteration. Internal tree and graph nodes link children through 32-bit unsigned slab indices (`NodeId`, reserving `0` as `NODE_NULL`) rather than 64-bit pointers, cutting link width in half and enabling `O(1)` slab teardown.

```c
typedef struct ByteBuffer ByteBuffer;

[[nodiscard]] ExecStatus byte_buffer_create(
    Allocator allocator,
    u64 initial_capacity,
    ByteBuffer** out_buffer
);
void byte_buffer_destroy(ByteBuffer* buffer);

typedef enum : u8 {
    LEXER_PLAIN = 0,
    LEXER_C,
    LEXER_SHELL,
    LEXER_MARKDOWN,
    LEXER_DIFF,
    LEXER_JSON,
    LEXER_TOML,
    LEXER_PYTHON,
    LEXER_RUST,
    LEXER_GO,
    LEXER_JAVASCRIPT,
    LEXER_TYPESCRIPT,
    LEXER_YAML,
    LEXER_LUA,
    LEXER_MAKEFILE,
    LEXER_SQL,
} LexerKind;
```

---

## 5. Acceptable vs Forbidden C23 Constructs

Novus restricts C23 to predictable, bounds-checked patterns enforced by compiler flags, `.clang-tidy`, and `tools/check_conventions.py`.

| Domain | Acceptable in Novus | Forbidden in Novus |
| :--- | :--- | :--- |
| Strings and text | Length-delimited `ByteSlice` (`SLICE_LIT` for literals); scratch-allocated NUL termination only at POSIX path syscalls | Raw NUL-terminated `char*` in internal APIs; unsafe libc functions (`strcpy`, `strcat`, `sprintf`, `strtok`, `gets`) |
| Memory allocation | Injected `Allocator` vtable (`allocator_new`, `allocator_array`, `allocator_delete`), `ByteBuffer`, arenas (including inline fixed arenas), paged chunks, and 32-bit slab pools | Direct `malloc`, `calloc`, `realloc`, or `free` outside `src/core/src/mem.c` and `src/core/src/arena.c`; direct `allocator_heap()` use outside its declaration header, implementation, and application or test composition roots (`no-ambient-heap`, see §7) |
| Integer types and casts | Project aliases from `src/core/include/core/types.h` (`i8..i64`, `u8..u64`, `usize`, `isize`, `uptr`, `iptr`, `f32`, `f64`), `bool`, C++-style cast macros (`static_cast`, `reinterpret_cast`, `const_cast`), and `_Generic` narrowing (`narrow_u8`, `narrow_u16`, `narrow_u32`, `narrow_i32`) | Raw `stdint.h`, `size_t`, `int`, `long`, `short`, `unsigned`, or `ptrdiff_t` in internal APIs (permitted only at `main` and transient libc/POSIX boundaries); bare C-style casts |
| Control flow and size | Explicit loops with fixed-capacity stacks or worklists; forward-only `goto cleanup;`; no ternaries (`?:`); at most 65 body lines and 5 parameters per function | Recursion (including recursive-descent parsing); backward `goto`; `setjmp`/`longjmp`; ternary operators; 3+ stacked or multi-line boolean `if`/`while` conditions |
| Linkage and visibility | `static` on file-private helpers and `static constexpr` data; `-fvisibility=hidden` project-wide; explicit `[[gnu::visibility("default")]]` only on exported shared-module fixture symbols | File-private non-`static` globals or functions triggering `misc-use-internal-linkage` |
| Preprocessor | `#pragma once`, include directives, platform guards, `constexpr`, `static inline`, typed enums, shared helpers in `core/types.h`, `core/slice.h`, and `core/allocator.h` | Untyped numeric `#define` constants; hidden control-flow macros beyond `TRY`/`TRY_CLEANUP`; token-pasting metaprogramming |
| Shared state | Explicit ownership inside `Workspace`, `Session`, buffers, and views; POSIX signal-pipe flags and saved `termios` isolated in `src/term/src/tty_signal.c` | Mutable global variables and function-local mutable `static` variables across modules (`tty.c` carries zero mutable globals) |

Using length-delimited slices avoids repeated length scans, handles embedded NUL bytes losslessly, and keeps POSIX NUL termination isolated at OS wrappers. Tree balancing, regex compilation, and NFA execution maintain explicit bounded stacks (`2³² - 1` nodes fit within a small fixed ancestor array). For multi-resource acquisition, forward-only `goto cleanup;` paired with `TRY_CLEANUP` keeps error teardown linear without duplicating release code.

---

## 6. Error Handling, Invariants & Build Hygiene

Recoverable operational failures (I/O errors, malformed commands or config lines, invalid regex syntax, failing child filter pipes, allocation exhaustion) return `[[nodiscard]]` `ExecStatus` enums or small by-value result structs. Callers propagate errors with `TRY` and `TRY_CLEANUP` rather than inspecting `errno` across module boundaries; `errno` is translated immediately inside low-level OS wrappers. The `[[nodiscard]]` attribute belongs on the public header declaration so callers in every translation unit see it.

Programmer bugs (corrupted AVL counts, out-of-range slice bounds, unnormalized selections, null sentinel dereferences) are checked densely with `assert`, while compile-time checks use `static_assert` to lock layout invariants and enum bounds.

`meson.build` defaults to `c_std=c23`, `buildtype=release` (`-O3`), `b_ndebug=if-release` (`-DNDEBUG` in release, assertions active in debug and sanitizer builds), `warning_level=3`, `werror=true`, and `-fvisibility=hidden`, plus every supported strict warning flag:

- Common (GCC 14+ and Clang 20+): `-Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wcast-qual -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations -Wold-style-definition -Wredundant-decls -Wnested-externs -Wswitch-enum -Wdouble-promotion -Wfloat-equal -Wformat=2 -Wundef -Wnull-dereference -Wwrite-strings -Wpointer-arith -Wbad-function-cast -Wvla -Winit-self -Wimplicit-fallthrough -Wstrict-overflow=5`
- GCC-only: `-Wduplicated-cond -Wduplicated-branches -Wlogical-op -Walloc-zero -Wtrampolines`
- Clang-only: `-Wcomma -Wconditional-uninitialized -Wshorten-64-to-32 -Wshift-sign-overflow`

`-Wcast-align` and `-Wcast-align=strict` are omitted because `Arena` and `ByteBuffer` perform alignment-checked casts from `u8*` backing storage.

The minimum toolchain is GCC 14 or Clang 20. `meson.build` verifies C23 `constexpr`, fixed-width enums, `nullptr`, and `[[nodiscard]]` with a probe compile rather than trusting version strings. Narrowing conversions that `-Wconversion` flags go through the `_Generic` checked macros (`narrow_u8`, `narrow_u16`, `narrow_u32`, `narrow_i32`), which `assert` the value fits before narrowing with `static_cast`. Never suppress warnings with pragmas; fix the root cause.

Verification gates run on every change:

- `python3 tools/check_conventions.py --all --check-dag` checks hand-authored C and headers under `src/` and `tests/`, including headers, naming (`func-name`, banned parameters), function line and parameter caps, line length (`line-length`), nesting depth (`nesting-depth`), inline comments (`inline-comment`), banned constructs (including `no-ambient-heap`, no ternaries, and no complex conditions), and the 14-library acyclic DAG. The DAG inventory stays limited to production libraries under `src/`; tests may consume private interfaces. The exact `test_allocator()` body in `tests/unit/test_harness.h` is an optional test-side exception for `allocator_heap()`, while other test calls are rejected. `--script-paths` validates script, git-hook, and `meson.build` headers, and `--check-emdash` scans arbitrary staged files for U+2014 em-dashes.
- Local git hooks under `tools/git-hooks/` fail closed: `pre-commit` runs `--check-emdash`, `--script-paths`, `clang-format`, convention and DAG checks, `clang-tidy` against a Clang `compile_commands.json` (with `misc-include-cleaner`), and `tools/check_encapsulation.py` when public headers change; `commit-msg` enforces Conventional Commits without trailing periods, em-dashes, or `Co-Authored-By:` trailers.
- `python3 tools/check_encapsulation.py` compiles 72 probes (2 positive standalone-header probes, 45 opaque-type `sizeof` probes, and 25 private `*_internal.h` include probes) against the configured compiler.
- `.clang-tidy` enables `bugprone-*`, `clang-analyzer-*`, `cert-*`, `misc-*`, and `performance-*` (with `bugprone-*` and `clang-analyzer-*` as errors), including `bugprone-branch-clone`, `misc-use-internal-linkage`, and `bugprone-easily-swappable-parameters` (`MinimumLength: 3`). Build the compile database with matching Clang (`CC=clang-21` in CI).
- Unit tests, randomized fuzzers, `oom` (`FaultAllocator`), `app_loop` (`AppHostPort`), and Liskov contract suites run under AddressSanitizer and UndefinedBehaviorSanitizer (`--buildtype=debug -Db_sanitize=address,undefined -Db_lundef=false`). See [docs/testing.md](docs/testing.md) and [docs/building.md](docs/building.md).

---

## 7. External Library & Dependency Policy

### Retain Core Business Logic, Do Not Reinvent Commodity Wheels

All core text-editor domain logic stays 100% first-party inside Novus: custom allocators, paged byte stores, the hybrid-persistent AVL piece table, branching undo history, lossless UTF-8 and grapheme segmentation, multi-selection geometry, modal editing grammar, split workspace management, checkpointed syntax lexers, the streaming piece-table regex engine, and the terminal protocol and cell compositor.

General terminal libraries such as `ncurses` are strictly rejected. Terminal input decoding, `CSI u` disambiguation, synchronized output framing, and 24-bit cell diffing are core editor mechanics. Delegating them to a third-party screen library surrenders control over protocol sequences, adds global hidden state, and creates impedance mismatches with Novus's frame arena and double-buffered cell grid.

Outside the core editor domain, Novus avoids reinventing standardized commodity formats and low-level utility protocols. When a future feature requires parsing or emitting an incidental interchange format such as JSON (using a focused C parser like `yyjson` or `cJSON`), handling compression streams, or computing standard cryptographic hashes, adopting a clean, dedicated C library is preferred over writing a bespoke parser from scratch.

This boundary is about *interpreting data*, not *displaying text*. The JSON/TOML syntax lexers are first-party, because highlighting is core editor mechanics, and Novus's own configuration uses the first-party `rc` command language rather than an interchange format.

There is one deliberate exception. User-configured languages are highlighted by the tree-sitter runtime, because correct incremental parsing of arbitrary languages is a commodity problem with an established grammar ecosystem. Built-in lexers stay first-party, and everything around the runtime is still Novus code: the grammar registry, piece-table input, edit translation, budgeting, and the mapping of captures onto faces. The runtime's allocator hook is process-wide, so it is installed exactly once at startup, before any parser exists, and never changed afterwards. That is the only hidden global state it is allowed to carry. The Language Server client parses JSON with yyjson through its caller-supplied allocator interface. `languages.toml` is a second exception to the first-party configuration language: language definitions are declarative data, so they use TOML parsed by a vetted library, while options, keymaps and palettes stay in `rc`. Optional Ruby scripting embeds `mruby 4.1.1` inside `novus_script` (`-Dmruby=enabled`, disabled via `-Dmruby=disabled`) with `MRB_NO_STDIO`, a minimal gem set without IO or sockets, and `mrb_basic_alloc_func` overridden so every VM allocation goes through Novus's injected `Allocator` ([ADR-0014](docs/adr/0014-workspace-bus-registries-overlays-and-mruby.md)).

When launching non-shell external tools such as `git`, use `process_spawn_argv` (`src/core/include/core/proc.h`) rather than `process_spawn` so arguments pass directly through `argv` without shell interpolation.

### Library Admission Criteria

Any external C library proposed for integration must pass all four gates before entering the build:

| Gate | Requirement |
| :--- | :--- |
| Domain boundary | Solves a non-core commodity problem without dictating buffer, selection, modal, or terminal architecture |
| C interface and isolation | Exposes a pure C API with zero hidden global mutable state, zero interference with signals, standard I/O, or terminal modes, and supports custom allocator hooks or caller-owned buffers to cooperate with Novus arenas |
| Footprint and build | Maintains a small, self-contained C codebase without sprawling transitive dependencies and compiles cleanly inside Meson under project warning flags or isolated subproject rules |
| License | Uses a permissive open-source license (`MIT`, `BSD`, `ISC`, or `Apache-2.0`) compatible with zero-friction static linking |
