# Building

Build options, dependencies and install layout. The shortest build instructions are in [README.md](../README.md) and the contributor workflow is in [CONTRIBUTING.md](../CONTRIBUTING.md); this page explains the options behind them. How CI uses them is in [testing](testing.md).

## Requirements

GCC 14 or newer, or Clang 20 or newer; [Meson](https://mesonbuild.com) 1.9.2 or newer; Python 3; Ninja; Linux (the code targets POSIX, but no other system is built or tested). When the default `-Dmruby=enabled` option is active, `ruby` and `bison` are also required to build the embedded `mruby` runtime. The Meson floor matches the version exercised by the release workflow. The enabled Tree-sitter build configures the pinned JSON grammar test fixture, so that wrap is fetched with the other dependencies. `meson.build` checks that the compiler supports C23 `constexpr`, fixed-width enums, `nullptr` and `[[nodiscard]]` with a probe compile and stops with a clear message if not, instead of trusting version strings.

Defaults set in `meson.build`: `c_std=c23`, `buildtype=release` (`-O3`), `b_ndebug=if-release` (`-DNDEBUG` on release builds, assertions active in debug and sanitizer builds), `warning_level=3`, `werror=true`, and `-fvisibility=hidden`, plus the strict warning flags supported by the active compiler:

- Common (GCC 14+ and Clang 20+): `-Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wcast-qual -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations -Wold-style-definition -Wredundant-decls -Wnested-externs -Wswitch-enum -Wdouble-promotion -Wfloat-equal -Wformat=2 -Wundef -Wnull-dereference -Wwrite-strings -Wpointer-arith -Wbad-function-cast -Wvla -Winit-self -Wimplicit-fallthrough -Wstrict-overflow=5`
- GCC-only: `-Wduplicated-cond -Wduplicated-branches -Wlogical-op -Walloc-zero -Wtrampolines`
- Clang-only: `-Wcomma -Wconditional-uninitialized -Wshorten-64-to-32 -Wshift-sign-overflow`

`-Wcast-align` and `-Wcast-align=strict` are omitted because `Arena` and `ByteBuffer` intentionally perform alignment-checked casts from `u8*` backing storage.

A change must build without warnings. Shared modules that must export symbols (such as `tests/fixtures/abi_fixture.c`) annotate them with `[[gnu::visibility("default")]]`.

GCC 14 and Clang 21 reject non-null pointer initializers in C23 `constexpr` objects with
`-Wpedantic -Werror`, including pointer members of structs. Immutable pointer-backed strings,
language defaults, and protected-opener tables use `static const`; pointer-free representable
constants use `static constexpr`.

## Feature options

Defined in `meson.options`. All are Meson `feature` options, default `enabled`, so each also accepts `auto` and `disabled`.

| Option | Controls | Dependency pulled in | When disabled |
| :--- | :--- | :--- | :--- |
| `-Dtreesitter` | Tree-sitter grammar loading | tree-sitter runtime | `src/grammar/src/stub.c` is built; the `language`, `grammar` and `highlights` directives report that support was not built |
| `-Dlsp` | Language server client | yyjson | `src/lsp/src/stub.c` is built; no LSP features |
| `-Dlanguages_toml` | The `languages.toml` file | tomlc17 | `src/config/src/toml_stub.c` is built; `languages.toml` is not read |
| `-Dmruby` | Embedded mruby scripting runtime (`:eval`, `:ruby-load`, `init.rb`) | mruby 4.1.1 (needs `ruby` and `bison`) | `src/script/src/stub.c` is built; script evaluation returns `STATUS_ERR_NOT_FOUND` |

`enabled` makes configuration fail if the dependency cannot be built; `auto` degrades to the disabled behaviour. Disabled features still compile: the stubs keep the rest of the code unchanged ([ADR-0005](adr/0005-tree-sitter-optional-via-dlopen.md), [ADR-0008](adr/0008-third-party-dependency-admission.md), [ADR-0014](adr/0014-workspace-bus-registries-overlays-and-mruby.md)).

```sh
meson setup build-min -Dtreesitter=disabled -Dlsp=disabled -Dlanguages_toml=disabled -Dmruby=disabled
```

Reconfigure an existing build directory with `meson configure build -Dlsp=disabled`.

## Dependencies are Meson wraps

The dependencies are not system packages. `subprojects/` holds pinned wrap files, fetched and verified by hash on the first `meson setup`, which therefore needs network access once:

| Wrap | Version | Used for |
| :--- | :--- | :--- |
| `tree-sitter.wrap` | 0.25.9 | Grammar runtime |
| `yyjson.wrap` | 0.13.0 | JSON for the LSP client |
| `tomlc17.wrap` | R261116 | `languages.toml` |
| `mruby.wrap` | 4.1.1 | Embedded Ruby scripting runtime (built out of tree via `custom_target` with `MRB_NO_STDIO`, `MRB_USE_DEBUG_HOOK` and vendored Prism) |
| `tree-sitter-json.wrap` | 0.24.8 | Test fixture only (a grammar built as a shared module for the grammar tests) |

Each wrap has a `patch_directory` under `subprojects/packagefiles/` that supplies a `meson.build` for the upstream source. Downloads are cached in `subprojects/packagecache`; copy that directory to build offline. Meson copies the `packagefiles` overlay only when it first unpacks a dependency, so after pulling a change to one, run `meson subprojects packagefiles --apply`. To bump a dependency, change the wrap's URL and hash together and re-run the tests; a new dependency must pass the gates in [ADR-0008](adr/0008-third-party-dependency-admission.md).

The Unicode tables in `src/text/src/ucd_tables.c` are generated data; the generator is `tools/gen_ucd.py` ([DESIGN.md](../DESIGN.md), "Lossless UTF-8 & Embedded Unicode Tables").

## Verification gates

Besides the C unit tests and fuzzers, Meson registers a `gates` test suite that enforces coding conventions, the acyclic module DAG, and public header encapsulation:

```sh
meson test -C build --suite gates --print-errorlogs
meson test -C build conventions encapsulation
```

The `conventions` gate runs `tools/check_conventions.py --all --check-dag` (including the `no-ambient-heap` rule restricting `allocator_heap()` to its declaration in `src/core/include/core/allocator.h`, its implementation in `src/core/src/allocator.c`, the composition root `src/editor/src/app.c`, and the `test_allocator()` wrapper in `tests/unit/test_harness.h`). The `encapsulation` gate runs `tools/check_encapsulation.py` against the configured compiler to verify 72 probes: every public header compiles standalone (53 headers plus `AppConfig`), `sizeof` on 45 opaque types fails as incomplete, and 25 private `*_internal.h` headers are inaccessible through public include directories.

Targeted unit suites cover allocator failure injection and headless event-loop execution:

```sh
meson test -C build oom app_loop --print-errorlogs
```

`oom` sweeps allocation failures using `FaultAllocator` (`tests/unit/test_oom.c`). `app_loop` drives `app_run_with_host` through `AppHostPort` without a real terminal (`tests/unit/test_app_loop.c`).

Formatting is clean across the tracked tree and can be checked repo-wide, and `clang-tidy` can be run across all translation units once `build/compile_commands.json` exists:

```sh
tools/format.sh --check
find src -name '*.c' -print0 | xargs -0 clang-tidy -p build --quiet
```

## Debug and release builds

```sh
meson setup build                                                        # release (default), -O3 -DNDEBUG
meson setup build-debug --buildtype=debug                                # debug, assertions on
meson setup build-asan --buildtype=debug -Db_sanitize=address,undefined -Db_lundef=false
meson compile -C build
```

| | Release (default) | Debug |
| :--- | :--- | :--- |
| Symbols and low optimisation | no (`-O3`) | yes |
| `assert` | compiled out via `b_ndebug=if-release` (`-DNDEBUG`); pass `-Db_ndebug=false` to keep assertions in a release build | active |
| Intended use | default build, installed binary | development, tests, sanitizers |

Sanitizer builds: `--buildtype=debug -Db_sanitize=address,undefined -Db_lundef=false` (see [debugging](debugging.md)).

## Install

```sh
meson setup build --buildtype=release --prefix=$HOME/.local
meson install -C build
```

Installed under the prefix:

| Path | Content |
| :--- | :--- |
| `bin/novus` | The executable |
| `share/man/man1/novus.1` | The man page (`man novus`) |
| `share/doc/novus/` | README-linked project documents, third-party notices, license texts and the `docs/` tree |

Use `--destdir` (`meson install -C build --destdir /tmp/stage`) to stage files for packaging. Tagged releases publish Linux x86_64 and ARM64 (`aarch64`) tarballs with checksums from `.github/workflows/release.yml`. They are built by `.github/workflows/linux-packages.yml` in a pinned `manylinux_2_28` container with GCC 14, so the binary needs only glibc 2.28, and tested on Ubuntu runners of the same CPU type.
