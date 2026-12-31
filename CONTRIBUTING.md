# Contributing to Novus

Thanks for taking an interest. Bug reports, fixes and focused features are welcome.
For security problems see [SECURITY.md](SECURITY.md) instead of opening an issue.
Everyone taking part is expected to follow the [code of conduct](CODE_OF_CONDUCT.md).

## Building

You need GCC 14+ or Clang 20+ (C23), [Meson](https://mesonbuild.com) 1.9.2+, Python 3 and Ninja, plus `ruby` and `bison` when building with the default `-Dmruby=enabled` option. Meson fetches the pinned dependencies and the Tree-sitter JSON test fixture on the first configure.

```sh
meson setup build
meson compile -C build
```

Optional features can be switched off to check that every combination still builds:

```sh
meson setup build-min -Dtreesitter=disabled -Dlsp=disabled -Dlanguages_toml=disabled -Dmruby=disabled
```

The build defaults to `buildtype=release` (`-O3`) and `b_ndebug=if-release` (`-DNDEBUG` on release
builds, assertions active in debug and sanitizer builds), with `warning_level=3` and `werror=true`.
A change must compile with zero warnings on both GCC and Clang.

## Running the tests

```sh
meson test -C build --print-errorlogs
```

Run the architecture and style verification gates directly or through Meson:

```sh
python3 tools/check_conventions.py --all --check-dag
python3 tools/check_encapsulation.py
meson test -C build conventions encapsulation
python3 -m unittest tests/test_source_headers.py tests/test_encapsulation.py tests/test_git_hooks.py
ruby tests/conventions/run.rb
```

`tools/check_conventions.py --all --check-dag` verifies source headers, conventions, function length, name, and parameter limits, line length, nesting depth, inline comments, and banned constructs (including `no-ambient-heap`) across hand-authored C and headers under `src/` and `tests/`. Generated files listed in `.clang-format-ignore` remain excluded. The acyclic module DAG inventory stays limited to all 14 static libraries under `src/` (including `novus_script`); tests may consume private interfaces by design. The only test-side ambient heap call allowed is the exact `test_allocator()` composition root in `tests/unit/test_harness.h`. Pass `--script-paths` to validate script, git-hook, and `meson.build` headers, or `--check-emdash` to scan arbitrary files for em-dashes. `tools/check_encapsulation.py` compiles 72 probes (2 positive standalone-header probes covering 53 public headers plus `AppConfig`, 45 opaque-type `sizeof` probes, and 25 private `*_internal.h` include probes) to verify encapsulation across all public include paths.

Hand-authored production C and header files under `src/` have a 1200 physical
line limit. The full Meson and CI convention checks and the staged pre-commit
check all use `tools/check_conventions.py`, so they share this limit. Existing
oversized production modules have explicit ceilings equal to their line counts
when this rule was introduced; these legacy ceilings prevent growth until each
module is split. New modules and the former `buffer.c` and `workspace.c` files
receive no grandfathering. Test C and headers are outside this file-size rule,
so the budget does not expand test style scope.

Run the suite under AddressSanitizer and UndefinedBehaviorSanitizer before sending code
changes. Unit tests and the randomized fuzzers are expected to be clean:

```sh
CC=clang meson setup build-asan --buildtype=debug -Db_sanitize=address,undefined -Db_lundef=false
meson test -C build-asan --print-errorlogs --timeout-multiplier 4
```

The heavy fuzzers can time out on a loaded machine; raise `--timeout-multiplier` rather than
disabling a test. New behavior needs a test, and a bug fix needs a test that fails without it.

## CI toolchain images

The CI build, `clang-tidy`, and conventions jobs run in prebuilt images defined by
`.github/ci/Dockerfile` and tagged with a hash of that file. To change the toolchain:

1. Edit the Dockerfile.
2. Run `python3 tools/check_ci_image.py`; each stale tag is reported with the new one.
3. Update the tags in `.github/workflows/ci.yml` and push to a branch of this repository (forks
   cannot publish images).
4. The first CI run can start before the `CI images` workflow has published. If it fails to
   pull an image, rerun it once publishing has finished.

## Commits and pull requests

- One logical change per commit, and every commit must build and pass the tests.
- Messages follow [Conventional Commits](https://www.conventionalcommits.org):
  `type(domain): short description`. The scope in parentheses is optional but encouraged; use a
  lowercase module or area name such as `lsp`, `ui`, `config` or `ci` (`feat(lsp): add rename`,
  `fix: clamp empty selection`). Allowed types: `feat`, `fix`, `refactor`, `chore`, `style`,
  `test`, `ci`, `docs`, `perf`, `build`. Use lowercase, imperative mood and no trailing period.
- The `commit-msg` hook in `tools/git-hooks/` rejects messages that do not match Conventional
  Commits, subjects ending in a period, em-dashes, and `Co-Authored-By:` trailers (case-insensitive).
  It is active once `core.hooksPath` is set (see Formatting below).
- Pull request titles use the same accepted types and optional lowercase scope as commit subjects,
  followed by a nonblank description. Titles must not end in a period or contain an em-dash.
- The pull request body has four required sections: `Change` explains what changes, why, and its
  scope; `Verification` records commands and outcomes or why checks were not run; `Compatibility`
  describes impact and migrations or says there are none; `Review checklist` contains the exact
  unchecked tasks shown in `.github/pull_request_template.md`. Authors check each task before
  review. Optional sections and links are welcome. The `PR format` workflow rechecks the title
  and body when a pull request is opened, edited, reopened, synchronized, marked ready, or changed
  to draft. Drafts are exempt while they remain drafts and are checked when marked ready. The
  real Dependabot bot is exempt so its maintenance pull requests stay green.
- To block merges on incomplete format, repository maintainers should mark the `PR format` check
  as required in branch protection.
- The `pre-commit` hook in `tools/git-hooks/` is fail-closed and requires `python3`, `clang-format`,
  and `clang-tidy` with a Clang `compile_commands.json` (`build-asan` or `build`, or
  `NOVUS_COMPDB_DIR`). On staged files it runs em-dash checks (`--check-emdash`), script/hook/build
  header checks (`--script-paths`), `clang-format`, conventions on staged C and headers under
  `src/` and `tests/`, the production-only DAG check (`--check-dag`), `clang-tidy` (including
  unused-header checks via `misc-include-cleaner`) on compiled `src/*.c` files, and
  `tools/check_encapsulation.py` when public headers under `src/*/include/` change. Generated
  files listed in `.clang-format-ignore` are skipped for formatting, convention, and tidy checks.
- CI runs clang-tidy (`.clang-tidy`) on the changed `src/*.c` files only, configuring its
  compile database with matching `clang-21`. `bugprone-*` and `clang-analyzer-*` findings fail the
  build, including `bugprone-branch-clone` and `bugprone-easily-swappable-parameters`
  (`MinimumLength: 3`). `misc-use-internal-linkage` is also enabled; keep file-private definitions
  `static`. Run it locally with `CC=clang meson setup build-tidy --buildtype=debug` followed by
  `clang-tidy -p build-tidy path/to/file.c`.
- Keep pull requests focused. Update the documentation under `docs/` and `CHANGELOG.md` when
  behavior changes.

## Coding rules

Novus is data-oriented C23 with a deliberately small language subset. In short:

**Language and warnings**

- Build with `-std=c23`, `-fvisibility=hidden`, `-Wall -Wextra -Werror`, and the full supported
  strict warning set in `meson.build`: `-Wpedantic -Wconversion -Wsign-conversion -Wshadow
  -Wcast-qual -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations
  -Wold-style-definition -Wredundant-decls -Wnested-externs -Wswitch-enum -Wdouble-promotion
  -Wfloat-equal -Wformat=2 -Wundef -Wnull-dereference -Wwrite-strings -Wpointer-arith
  -Wbad-function-cast -Wvla -Winit-self -Wimplicit-fallthrough -Wstrict-overflow=5`, plus
  GCC-only `-Wduplicated-cond -Wduplicated-branches -Wlogical-op -Walloc-zero -Wtrampolines` and
  Clang-only `-Wcomma -Wconditional-uninitialized -Wshorten-64-to-32 -Wshift-sign-overflow`.
  (`-Wcast-align` and `-Wcast-align=strict` are omitted because `Arena` and `ByteBuffer` perform
  alignment-checked casts from `u8*`.) Never silence a warning with a pragma; fix its cause.
  Shared test fixtures that export symbols explicitly annotate them with
  `[[gnu::visibility("default")]]`.
- Use the numeric type aliases from `src/core/include/core/types.h` (`i8..i64`, `u8..u64`,
  `usize`, `isize`, `uptr`, `iptr`, `f32`, `f64`) instead of raw `stdint.h` or `size_t` names
  outside `types.h`.
- Use the C++-style cast macros (`static_cast`, `reinterpret_cast`, `const_cast`) instead of raw
  C-style casts. Narrow integers through the `_Generic` checked narrowing macros (`narrow_u8`,
  `narrow_u16`, `narrow_u32`, `narrow_i32`) that assert the value fits.
- Use `static constexpr` for file-private constants, `constexpr` in headers, typed enums, and
  `static inline` instead of numeric `#define` constants. Preprocessor use is limited to includes,
  `#pragma once`, platform guards, and the shared helpers in `core/types.h`, `core/slice.h`, and
  `core/allocator.h`. GCC 14 and Clang 21 reject non-null pointer initializers in `constexpr`
  objects under `-std=c23 -Wpedantic -Werror`, including pointer members of structs. Keep immutable
  pointer-backed tables and strings `static const`; use `constexpr` where the initializer is
  representable.

**Naming**

- Types are `PascalCase` without a `_t` suffix (`Arena`, `ByteSlice`).
- Public functions are `module_snake_case` (`arena_alloc`), keeping at most two words after the
  module prefix where practical; file-private helpers are `static` `snake_case`. Variables,
  parameters and fields are `snake_case`. Avoid single-letter and banned abbreviated parameter
  names enforced by `tools/check_conventions.py`.
- Enumerators and constants are `SCREAMING_SNAKE_CASE` with a domain prefix (`MODE_NORMAL`).
- Files are `snake_case` `.c` and `.h` pairs inside per-layer modules under `src/<mod>/`, with
  public headers in `src/<mod>/include/<mod>/*.h` and implementation plus private headers in
  `src/<mod>/src/`.

**Formatting and documentation**

- Four spaces, no tabs, at most 100 columns, K&R braces, and braces on every control-flow body.
- The pointer star binds to the type (`Arena* arena`). Declare one variable per statement.
- Headers start with `#pragma once` and compile standalone; forward-declare types that appear
  only behind pointers.
- A `.c` file includes its own header first, then internal headers, then standard and POSIX
  headers, in three blank-line separated groups.
- Every function definition requires a `/** ... */` doc block immediately above it whose prose,
  `@param`, and `@return` descriptions start lowercase.
- Never use em-dash characters in source files or documentation.
- Keep inline comments limited to non-obvious invariants, protocol edge cases or complexity
  guarantees. Do not restate what the code does and do not leave commented-out code.

These rules are encoded in `.clang-format` (tested with clang-format 21). Formatting is being
adopted gradually: rather than reformatting the whole tree at once, a file is formatted in full
the first time it is touched, so edited files converge on the style without a disruptive sweep.
Generated tables in `.clang-format-ignore` are left alone. Install the pre-commit hook once so
touched files are formatted automatically, and use the helper to format or check by hand:

```sh
git config core.hooksPath tools/git-hooks   # format staged sources on commit
tools/format.sh path/to/file.c              # format specific files
tools/format.sh --check                      # report unformatted tracked sources
```

CI checks only the sources a change touches, so new and edited files must be formatted, while
untouched files stay as they are until a later change reaches them.

**Source headers**

CI validates headers only for added, copied, modified, or renamed `.c` and `.h` files under
`src/` and `tests/`. Deleted and untouched files are not checked. A header must start at byte zero
and contain non-empty `author`, `created`, and `modified` fields in the established block-comment
format. Both dates must be real `YYYY-MM-DD` calendar dates, and `modified` cannot precede
`created`. CI does not require today's date or a single author across existing files. Generated
files listed in `.clang-format-ignore` are excluded from this check as well as formatting. The
check uses the same changed-file scope as the formatting job; to reproduce a run locally, use
`python3 tools/check_source_headers.py <base-commit> <head-commit>`.

**Architecture, data and memory**

- Each directory under `src/` builds as its own Meson static library in a strict acyclic DAG
  ([ADR-0011](docs/adr/0011-acyclic-module-dag-and-ports-adapters.md)). Public headers live in
  `src/<mod>/include/<mod>/*.h`; private headers and sources live in `src/<mod>/src/`. Cross-module
  includes of `*_internal.h` or `src/` paths are rejected by `tools/check_conventions.py`.
  `novus_editor` exports only `src/editor/include/editor/app.h`; editor internals live in
  `src/editor/src/` ([ADR-0013](docs/adr/0013-session-decomposition-allocator-di-and-app-port.md)).
  Register new editor features through `WsBus` (`ws_bus.h`), `CommandRegistry`
  (`cmd_registry.h`), and `OverlayStack` (`overlay.h`) instead of adding hard-coded branches to
  `workspace.c`, `editor_dispatch.c`, or `render_frame.c`
  ([ADR-0014](docs/adr/0014-workspace-bus-registries-overlays-and-mruby.md)).
- Expose stateful subsystems as opaque forward-declared ADTs in public headers
  ([ADR-0010](docs/adr/0010-opaque-adts-and-allocator-interface.md)). Pair constructors returning
  `ExecStatus` and an out-pointer with null-safe destroy functions.
- Pass small value types by value and stateful subsystems as an explicit first-argument pointer.
- Do not call `malloc`, `calloc`, `realloc` or `free` outside the core allocator modules
  (`src/core/src/mem.c` and `src/core/src/arena.c`). Allocate through the injected `Allocator`
  vtable, typed allocation helpers (`allocator_new`, `allocator_array`, `allocator_delete`,
  `arena_new`, `arena_array`), arenas (including inline fixed arenas), paged chunks, or slab pools.
  The `no-ambient-heap` check allows `allocator_heap()` only in its declaration header
  (`src/core/include/core/allocator.h`), implementation (`src/core/src/allocator.c`), application
  composition root (`src/editor/src/app.c`), and the exact `test_allocator()` wrapper in
  `tests/unit/test_harness.h`.
- Test allocation failure paths and leaks with `FaultAllocator` (`tests/unit/fault_allocator.h`)
  and `tests/unit/test_oom.c`. Drive event-loop scenarios deterministically through `AppHostPort`
  (`src/editor/src/app_port.h`) and `app_run_with_host` as in `tests/unit/test_app_loop.c`.
- Use `ByteBuffer` (backed by an `Allocator`) for growable byte storage; `HeapBuf` has been
  removed.
- Internal text is a length-delimited `ByteSlice`, not a NUL-terminated `char*`. Construct literal
  slices with `SLICE_LIT`. Add a terminating NUL in scratch memory only at the POSIX call that
  needs a path. Avoid `strcpy`, `strcat`, `sprintf`, `strtok` and `gets`.
- No mutable globals and no function-local mutable statics. State lives in workspace, buffer or
  view structs. The only exceptions are the signal-handling flags and saved terminal state isolated
  in `src/term/src/tty_signal.c` (`tty.c` holds zero mutable globals).

**Control flow**

- No recursion, including recursive-descent parsers: use fixed-capacity stacks or explicit
  worklists with a nesting cap.
- No ternary operators (`?:`) and no stacked (3+ clauses) or multi-line boolean `if`/`while`
  conditions; split logic into guard clauses, named locals, or small helpers.
- Functions stay within 65 body lines and 5 parameters (checked by
  `tools/check_conventions.py`); bundle related arguments into parameter objects when a signature
  grows wider.
- `goto` is allowed only as a forward jump to a `cleanup:` block. No `setjmp` or `longjmp`.
- Closed sets of variants are `enum : u8` values dispatched with `switch` and no `default:`
  branch, so the compiler reports unhandled cases under `-Wswitch-enum`. Range-check values that
  come from outside the process (files, terminal input, child output) before converting them to an
  enum.

**Errors and invariants**

- Recoverable failures (I/O, bad user input, bad regex, failing child process) return a
  `[[nodiscard]]` `ExecStatus` enum or a small by-value result struct. Propagate errors cleanly
  with `TRY` and `TRY_CLEANUP`. Do not abort on recoverable failures.
- Programmer errors are checked densely with `assert`, and layout and limits with
  `static_assert`. Release builds (the default) compile out `assert` via `b_ndebug=if-release`;
  debug and sanitizer builds keep assertions active. Pass `-Db_ndebug=false` to keep assertions
  enabled in a release build.

**Dependencies**

- Editor mechanics (buffer, selections, regex, lexers, terminal protocol) stay first-party. A
  new third-party library must be small, pure C, free of hidden global state, usable with
  caller-owned memory, buildable under the project warning flags and permissively licensed.
  Discuss it in an issue first.
