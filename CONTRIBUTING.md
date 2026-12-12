# Contributing to Novus

Thanks for taking an interest. Bug reports, fixes and focused features are welcome.
For security problems see [SECURITY.md](SECURITY.md) instead of opening an issue.

## Building

You need GCC 14+ or Clang 20+ (C23), [Meson](https://mesonbuild.com) 1.1+ and Ninja. The
dependencies (tree-sitter, yyjson, tomlc17) are fetched as Meson wraps on the first configure.

```sh
meson setup build
meson compile -C build
```

Optional features can be switched off to check that every combination still builds:

```sh
meson setup build-min -Dtreesitter=disabled -Dlsp=disabled -Dlanguages_toml=disabled
```

The build uses `warning_level=3` and `werror=true`. A change must compile with zero warnings on
both GCC and Clang.

## Running the tests

```sh
meson test -C build --print-errorlogs
```

Run the suite under AddressSanitizer and UndefinedBehaviorSanitizer before sending code
changes. Unit tests and the randomized fuzzers are expected to be clean:

```sh
CC=clang meson setup build-asan -Db_sanitize=address,undefined -Db_lundef=false
meson test -C build-asan --print-errorlogs --timeout-multiplier 4
```

The heavy fuzzers can time out on a loaded machine; raise `--timeout-multiplier` rather than
disabling a test. New behavior needs a test, and a bug fix needs a test that fails without it.

## Commits and pull requests

- One logical change per commit, and every commit must build and pass the tests.
- Messages follow [Conventional Commits](https://www.conventionalcommits.org):
  `type(domain): short description`. The scope in parentheses is optional but encouraged; use a
  lowercase module or area name such as `lsp`, `ui`, `config` or `ci` (`feat(lsp): add rename`,
  `fix: clamp empty selection`). Allowed types: `feat`, `fix`, `refactor`, `chore`, `style`,
  `test`, `ci`, `docs`, `perf`, `build`. Use lowercase, imperative mood and no trailing period.
- The `commit-msg` hook in `tools/git-hooks/` rejects messages that do not match. It is active
  once `core.hooksPath` is set (see Formatting below).
- CI runs clang-tidy (`.clang-tidy`) on the changed `src/*.c` files only. `bugprone-*` and
  `clang-analyzer-*` findings fail the build; run it locally with
  `clang-tidy -p build path/to/file.c` after `meson setup build`.
- Keep pull requests focused. Update the documentation under `docs/` and `CHANGELOG.md` when
  behavior changes.

## Coding rules

Novus is data-oriented C23 with a deliberately small language subset. In short:

**Language and warnings**

- Build with `-std=c23`. Code must be clean under `-Wall -Wextra -Wpedantic -Wconversion -Wshadow
  -Werror`. Never silence a warning with a pragma; fix its cause.
- Do not use a cast to hide a real loss of range. Narrow through the small checked helpers in
  `src/core/` that assert the value fits.
- Use `constexpr`, typed enums and `static inline` instead of numeric `#define` constants.
  Preprocessor use is limited to includes, `#pragma once` and platform guards.

**Naming**

- Types are `PascalCase` without a `_t` suffix (`Arena`, `ByteSlice`).
- Public functions are `module_snake_case` (`arena_alloc`); file-private helpers are `static`
  `snake_case`. Variables, parameters and fields are `snake_case`.
- Enumerators and constants are `SCREAMING_SNAKE_CASE` with a domain prefix (`MODE_NORMAL`).
- Files are `snake_case` `.c` and `.h` pairs, grouped by module directory under `src/`.

**Formatting**

- Four spaces, no tabs, at most 100 columns, K&R braces, and braces on every control-flow body.
- The pointer star binds to the type (`Arena* arena`). Declare one variable per statement.
- Headers start with `#pragma once` and compile standalone; forward-declare types that appear
  only behind pointers.
- A `.c` file includes its own header first, then internal headers, then standard and POSIX
  headers, in three blank-line separated groups.
- Comment only non-obvious invariants, protocol edge cases or complexity guarantees. Do not
  restate what the code does and do not leave commented-out code.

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

**Data and memory**

- Define structs openly in headers. Pass small value types by value and stateful subsystems as
  an explicit first-argument pointer.
- Do not call `malloc`, `calloc`, `realloc` or `free` outside the allocators in `src/core/`.
  Allocate from arenas, paged chunks or slab pools that the caller passes in.
- Internal text is a length-delimited `ByteSlice`, not a NUL-terminated `char*`. Add the
  terminating NUL in scratch memory only at the POSIX call that needs a path. Avoid `strcpy`,
  `strcat`, `sprintf`, `strtok` and `gets`.
- Use fixed-width integer types (`uint32_t`, `int64_t`, ...) and `bool`. Plain `int`, `long`,
  `size_t` and friends are acceptable only in `main` and as transient casts at libc boundaries.
- No mutable globals and no function-local mutable statics. State lives in workspace, buffer or
  view structs. The only exceptions are the signal-handling flags and saved terminal state.

**Control flow**

- No recursion, including recursive-descent parsers: use fixed-capacity stacks or explicit
  worklists with a nesting cap.
- `goto` is allowed only as a forward jump to a `cleanup:` block. No `setjmp` or `longjmp`.
- Closed sets of variants are `enum : uint8_t` values dispatched with `switch` and no `default:`
  branch, so the compiler reports unhandled cases. Range-check values that come from outside the
  process (files, terminal input, child output) before converting them to an enum.

**Errors and invariants**

- Recoverable failures (I/O, bad user input, bad regex, failing child process) return a
  `[[nodiscard]]` status enum or a small by-value result struct. Do not abort on them.
- Programmer errors are checked densely with `assert`, and layout and limits with
  `static_assert`. Assertions stay enabled in release builds.

**Dependencies**

- Editor mechanics (buffer, selections, regex, lexers, terminal protocol) stay first-party. A
  new third-party library must be small, pure C, free of hidden global state, usable with
  caller-owned memory, buildable under the project warning flags and permissively licensed.
  Discuss it in an issue first.
