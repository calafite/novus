# Novus C23 Development Guide

## 1. Engineering Philosophy

Novus is written in data-oriented C23 (`-std=c23`) built around transparent data structures, explicit arena and 32-bit slab ownership, length-delimited byte slices, strict fixed-width integer safety, self-documenting code free of redundant comments, and first-party ownership of all core editor mechanics paired with pragmatic library reuse for non-core commodity formats.

Every subsystem owns flat, cache-conscious data layouts rather than deep pointer graphs or class hierarchies. Lifetimes are explicit at function boundaries: callers pass the state they mutate and the arena from which temporary results are carved. The goal is code that reads directly from top to bottom, compiles cleanly under strict static checks, and runs deterministically under sanitizers.

---

## 2. Naming Conventions

Identifier naming encodes scope, mutability boundaries, and module ownership without relying on IDE tooltips. Types avoid the `_t` suffix because POSIX reserves `*_t` across standard headers. Public functions carry a short subsystem prefix instead of a redundant global project prefix, while file-private helpers remain unprefixed `static` functions. Compile-time constants use typed C23 `constexpr` declarations or typed enums rather than untyped preprocessor macros.

| Category | Convention | Examples |
| :--- | :--- | :--- |
| Types (`struct`, `enum`, `union`, handles) | `PascalCase` via `typedef`, no `_t` suffix | `Arena`, `PieceTree`, `ByteSlice`, `NodeId`, `ExecStatus` |
| Public module functions | `module_snake_case` | `arena_alloc`, `piece_insert`, `sel_normalize`, `term_flush` |
| File-private helpers | `static` function in `snake_case` | `rotate_left`, `rebalance_path`, `clamp_span` |
| Variables, parameters, struct fields | `snake_case` | `byte_len`, `line_count`, `primary_idx` |
| Enumerators and constants | `SCREAMING_SNAKE_CASE` with domain prefix | `MODE_NORMAL`, `MODE_SELECT`, `STATUS_OK`, `STATUS_ERR_IO` |
| Files and directories | `snake_case` `.h` and `.c` pairs per module | `src/core/`, `src/text/`, `src/buffer/`, `src/selection/`, `src/regex/`, `src/syntax/`, `src/term/`, `src/editor/` |

---

## 3. Formatting & Code Purity

Source files use 4-space indentation with zero tab characters and a strict 100-column line limit. Braces follow K&R placement on all declarations and control-flow statements, placing the opening brace at the end of the function signature, `if`, `else`, `for`, `while`, or `switch` line. Braces are mandatory on every control-flow body, including single-statement branches, so later additions cannot introduce silent dangling-statement bugs.

Pointer asterisks and top-level qualifiers bind directly to the type rather than the identifier (`Arena* arena`, `const uint8_t* data`, `Buffer* const buf`). Because C grammar binds `*` to each individual declarator rather than the shared type specifier, every declaration statement may declare at most one variable; comma-chained variable declarations are forbidden.

Every header starts with `#pragma once` and uses forward declarations whenever only pointers to an external type appear in its signatures. Every `.c` implementation file includes headers in three grouped blocks separated by blank lines:

1. Its own matching `.h` header first, ensuring every header compiles standalone without hidden include dependencies.
2. Internal Novus module headers.
3. C23 standard library and POSIX system headers.

Code must remain pure with zero useless, narrative, or explanatory "what" comments and zero commented-out dead code. Clear identifier names, narrow parameter types, and short functions should express intent directly. Comments are permitted solely to document non-obvious structural invariants, subtle POSIX or terminal protocol edge cases, or asymptotic guarantees that the type system cannot state on its own.

```c
#include "core/arena.h"

#include "core/slice.h"

#include <string.h>

constexpr uint64_t ARENA_DEFAULT_ALIGN = 8;

static uint64_t align_up(uint64_t offset, uint64_t align) {
    uint64_t mask = align - 1;
    return (offset + mask) & ~mask;
}

[[nodiscard]] ExecStatus arena_copy_slice(Arena* arena, ByteSlice src, ByteSlice* out) {
    uint64_t aligned = align_up(arena->used, ARENA_DEFAULT_ALIGN);
    if (src.len > arena->cap || aligned > arena->cap - src.len) {
        return STATUS_ERR_OOM;
    }

    uint8_t* dst = arena->base + aligned;
    if (src.len > 0) {
        memcpy(dst, src.ptr, (size_t)src.len);
    }

    arena->used = aligned + src.len;
    *out = (ByteSlice){ .ptr = dst, .len = src.len };
    return STATUS_OK;
}
```

---

## 4. Struct Design & Data-Oriented Architecture

Novus defines struct layouts openly in module headers rather than hiding types behind opaque `.c` allocations and accessor functions. Transparent structs let callers place values on the stack, embed child structures directly inside parent records without extra heap indirection, store elements contiguously in flat arrays, and inspect fields directly in unit and property tests.

Parameter passing separates small immutable descriptors from stateful subsystems. Lightweight value types such as slices, byte spans, 32-bit node handles, selections, 24-bit colors, and compact result pairs pass and return by value. Larger stateful structures such as arenas, piece trees, buffers, views, terminal state, and workspaces pass as an explicit first-argument pointer, accompanied by an explicit allocator pointer whenever an operation allocates storage.

Closed polymorphism across modal states, regex bytecode instructions, built-in syntax lexers, and UI overlays uses typed C23 enums with explicit underlying integer widths (`enum : uint8_t`) and `switch` dispatch instead of function-pointer vtable hierarchies. With no `default:` branch in exhaustive switches, `-Wswitch` catches unhandled variants at compile time and allows the compiler to inline hot paths.

An exhaustive switch is only sound for valid enumerators, and C does not stop an enum from holding any value of its underlying type. Any value that originates outside the process (config files, terminal input, child process output) is range-checked at the boundary before it is converted to an enum type.

Memory ownership flows strictly downward from the process to the workspace, down to per-buffer and per-view slab pools and paged text chunks, and finally to the per-frame scratch arena that resets once rendering completes. Internal tree and graph nodes link children through 32-bit unsigned slab indices, reserving `0` as the null sentinel, instead of 64-bit pointers. Halving link width packs more sibling nodes per cache line during `O(log n)` traversals and allows buffer teardown to free an entire slab array in `O(1)` time without walking nodes.

```c
typedef struct {
    const uint8_t* ptr;
    uint64_t len;
} ByteSlice;

typedef struct {
    uint32_t raw;
} NodeId;

constexpr NodeId NODE_NULL = { .raw = 0 };

typedef struct {
    uint64_t src_offset;
    uint64_t subtree_bytes;
    uint64_t subtree_lines;
    NodeId left;
    NodeId right;
    uint32_t piece_len;
    uint32_t piece_lines;
    uint32_t gen_stamp;
    uint8_t height;
    uint8_t source_kind;
} PieceNode;

static_assert(sizeof(PieceNode) == 48);

typedef enum : uint8_t {
    LEXER_PLAIN = 0,
    LEXER_C,
    LEXER_SHELL,
    LEXER_MARKDOWN,
    LEXER_DIFF,
    LEXER_DATA,
} LexerKind;

uint32_t lex_line(LexerKind kind, uint32_t state, ByteSlice line, TokenSpan* out, uint32_t cap) {
    switch (kind) {
    case LEXER_PLAIN:
        return 0;
    case LEXER_C:
        return lex_c_line(state, line, out, cap);
    case LEXER_SHELL:
        return lex_shell_line(state, line, out, cap);
    case LEXER_MARKDOWN:
        return lex_markdown_line(state, line, out, cap);
    case LEXER_DIFF:
        return lex_diff_line(state, line, out, cap);
    case LEXER_DATA:
        return lex_data_line(state, line, out, cap);
    }
    return 0;
}
```

---

## 5. Acceptable vs Forbidden C23 Constructs

Because C offers sharp primitives alongside legacy hazards, Novus restricts the language subset to predictable, bounds-checked patterns across every subsystem.

| Domain | Acceptable in Novus | Forbidden in Novus |
| :--- | :--- | :--- |
| Strings and text | Length-delimited slices everywhere internally; scratch-allocated NUL termination only at POSIX path syscalls | Raw NUL-terminated `char*` in internal APIs; unsafe libc functions (`strcpy`, `strcat`, `sprintf`, `strtok`, `gets`) |
| Memory allocation | Arenas, paged chunks, and 32-bit slab pools passed explicitly via context pointers | Direct calls to `malloc`, `calloc`, `realloc`, or `free` outside `src/core/` allocators |
| Integer types | Explicit fixed-width types (`uint8_t`, `int8_t`, `uint16_t`, `int16_t`, `uint32_t`, `int32_t`, `uint64_t`, `int64_t`), `uintptr_t` (solely for pointer alignment math), and `bool` | Ambiguous `int`, `long`, `short`, `unsigned`, `size_t`, `ssize_t`, and `ptrdiff_t` in structs and internal APIs (permitted only at `main` and as transient casts at libc/POSIX boundary call sites inside `.c` files) |
| Iteration and jumps | Explicit loops with fixed-capacity stack arrays or explicit worklists (including parsers: the regex and command parsers use explicit stacks with nesting caps); forward-only `goto cleanup;` teardown blocks | Unbounded call-stack recursion, including recursive-descent parsing; backward `goto`; `setjmp` and `longjmp` |
| Preprocessor | `#pragma once`, include directives, header guards for platform features, C23 `constexpr`, `static inline`, typed enums | Untyped numeric `#define` constants; control-flow macros hiding `return`; token-pasting metaprogramming |
| Shared state | State owned explicitly by workspace, buffer, or view structs; at the signal boundary only: `volatile sig_atomic_t` flags, the signal pipe fd, and the saved `termios` plus precomputed terminal-restore bytes used by crash handlers | Mutable global variables and function-local `static` mutable variables across modules |

Using length-delimited slices eliminates repeated length scans, prevents off-by-one truncation around embedded NUL bytes in binary or malformed files, and enforces lossless byte fidelity. When POSIX system calls such as `open`, `stat`, or `rename` require a NUL-terminated path, the boundary wrapper copies the slice into a temporary scratch buffer, appends the trailing zero byte, executes the call, and discards the temporary string at the end of the frame.

Tree balancing, regex compilation, and NFA execution must never depend on unbounded call-stack depth. Traversals maintain explicit fixed-capacity ancestor arrays sized for maximum tree height (`2³² - 1` nodes fit comfortably inside a small bounded stack) or scratch-allocated worklists. For functions that open multiple file descriptors or acquire transient system resources, forward-only `goto cleanup;` to a single cleanup label at the bottom of the function keeps error teardown linear without duplicating release logic.

---

## 6. Error Handling, Invariants & Build Hygiene

Novus separates recoverable operational failures from programmer bugs. Operational failures include I/O errors when reading or saving files, malformed user commands or configuration lines, invalid regular expression syntax, and failing child filter pipes. Internal functions report these conditions through `[[nodiscard]]` status enums or small by-value result structs pairing an optional output with a status code. The attribute belongs on the function declaration in the public header, because that is the declaration callers in other translation units see; repeating it on the definition is harmless but not sufficient. Callers handle errors explicitly at the call site rather than inspecting `errno` across internal module boundaries; `errno` is captured and translated immediately inside low-level OS wrappers.

Programmer bugs include corrupted AVL subtree counts, out-of-range slice bounds, unnormalized overlapping selections, and null sentinel dereferences. Module boundaries and state transitions check these structural invariants densely using `assert`, while compile-time checks use `static_assert` to lock node sizes, alignment constraints, and enum limits.

Every target must compile cleanly with zero warnings under strict C23 compiler flags:

```text
-std=c23 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror
```

The minimum toolchain is GCC 14 or Clang 20, the first releases with C23 `constexpr` and enums with a fixed underlying type. Vendor compilers such as Apple Clang track upstream with a lag, so `meson.build` verifies these features with probe compiles (`cc.compiles`) and fails configuration with a clear message, rather than trusting version strings.

All unit tests and randomized property fuzzers run routinely under AddressSanitizer and UndefinedBehaviorSanitizer (`-Db_sanitize=address,undefined`). Warnings or sanitizer findings block progress until fixed at their root cause; pragmas never suppress them.

Casts are not a fix for a warning that flags a real loss of range. Integer promotion means `-Wconversion` legitimately requires narrowing at some sites, such as storing `uint8_t` arithmetic results. Those sites go through small checked helpers in `src/core/` (for example `u8_from_u32`) that `assert` the value fits and then narrow. Bare casts are reserved for conversions that cannot lose information, such as sign reinterpretation at POSIX boundaries after a range check.

---

## 7. External Library & Dependency Policy

### Retain Core Business Logic, Do Not Reinvent Commodity Wheels

All core text-editor domain logic stays 100% first-party inside Novus: custom allocators, paged byte stores, the hybrid-persistent AVL piece table, branching undo history, lossless UTF-8 and grapheme segmentation, multi-selection geometry, modal editing grammar, split workspace management, checkpointed syntax lexers, the streaming piece-table regex engine, and the terminal protocol and cell compositor.

General terminal libraries such as `ncurses` are strictly rejected. Terminal input decoding, `CSI u` disambiguation, synchronized output framing, and 24-bit cell diffing are core editor mechanics. Delegating them to a third-party screen library surrenders control over protocol sequences, adds global hidden state, and creates impedance mismatches with Novus's frame arena and double-buffered cell grid.

Outside the core editor domain, Novus avoids reinventing standardized commodity formats and low-level utility protocols. When a future feature requires parsing or emitting an incidental interchange format such as JSON (using a focused C parser like `yyjson` or `cJSON`), handling compression streams, or computing standard cryptographic hashes, adopting a clean, dedicated C library is preferred over writing a bespoke parser from scratch.

This boundary is about *interpreting data*, not *displaying text*. The JSON/TOML syntax lexers are first-party, because highlighting is core editor mechanics, and Novus's own configuration uses the first-party `rc` command language rather than an interchange format.

There is one deliberate exception. User-configured languages are highlighted by the tree-sitter runtime, because correct incremental parsing of arbitrary languages is a commodity problem with an established grammar ecosystem. Built-in lexers stay first-party, and everything around the runtime is still Novus code: the grammar registry, piece-table input, edit translation, budgeting, and the mapping of captures onto faces. The runtime's allocator hook is process-wide, so it is installed exactly once at startup, before any parser exists, and never changed afterwards. That is the only hidden global state it is allowed to carry. The Language Server client parses JSON with yyjson through its caller-supplied allocator interface. `languages.toml` is a second exception to the first-party configuration language: language definitions are declarative data, so they use TOML parsed by a vetted library, while options, keymaps and palettes stay in `rc`.

### Library Admission Criteria

Any external C library proposed for integration must pass all four gates before entering the build:

| Gate | Requirement |
| :--- | :--- |
| Domain boundary | Solves a non-core commodity problem without dictating buffer, selection, modal, or terminal architecture |
| C interface and isolation | Exposes a pure C API with zero hidden global mutable state, zero interference with signals, standard I/O, or terminal modes, and supports custom allocator hooks or caller-owned buffers to cooperate with Novus arenas |
| Footprint and build | Maintains a small, self-contained C codebase without sprawling transitive dependencies and compiles cleanly inside Meson under project warning flags or isolated subproject rules |
| License | Uses a permissive open-source license (`MIT`, `BSD`, `ISC`, or `Apache-2.0`) compatible with zero-friction static linking |
