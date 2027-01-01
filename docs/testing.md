# Testing

How Novus is tested and how to run the tests. For the rules a new test must follow, see [CONTRIBUTING.md](../CONTRIBUTING.md) ("Running the tests"). For the testing conventions in the coding guide, see [DEVELOPMENT.md](../DEVELOPMENT.md).

## Strategy

| Layer | What it checks | Where |
| :--- | :--- | :--- |
| Unit tests | Deterministic behaviour of one subsystem | `tests/unit/test_*.c` |
| OOM sweep suite | Allocation-failure and leak checks via `FaultAllocator` (`tests/unit/fault_allocator.h`) | `tests/unit/test_oom.c` |
| Headless app loop | Full event loop driven through `AppHostPort` (`src/editor/src/app_port.h`) without a real TTY | `tests/unit/test_app_loop.c` |
| Liskov contract suites | Shared substitutability checks for `Allocator`, `TextSource`, and `HighlightProvider` | `tests/unit/contract_test_util.h` |
| Randomized fuzzers | Seeded property tests that compare an implementation with a simpler reference (for example the piece table with a flat byte array), or check invariants and undo round trips | `tests/fuzz/fuzz_*.c` |
| Scripted-server tests | The LSP client against a fake language server | `tests/unit/test_lsp*.c` with `tests/fixtures/fake_lsp.c` |
| Architecture gates | Coding conventions, acyclic module DAG, and 72 public-header encapsulation probes (`gates` suite) | `tools/check_conventions.py`, `tools/check_encapsulation.py` |
| Fixtures | Helpers built only for tests, such as the `abi_fixture` and JSON grammar shared modules | `tests/fixtures/` |
| Build matrix (CI) | Sanitizers, two compilers, release mode, every optional feature switched off, gates, and `clang-tidy` | `.github/workflows/ci.yml` |

Where a fuzzer has a reference, it is a simpler way to get the same answer, so a difference usually points to a bug in the optimized code. `fuzz_buffer` and `fuzz_selection` use flat arrays, `fuzz_regex` a small separate matcher, `fuzz_syntax` a full lex, and `fuzz_grammar` a fresh parse. `fuzz_motion`, `fuzz_editor` and `fuzz_workspace` mainly check invariants and that undo restores the original text. The design behind these structures is described in [DESIGN.md](../DESIGN.md).

## The unit harness

Each unit test is its own executable declared in `meson.build`. There is no external test framework: `tests/unit/test_harness.h` provides

- `TEST_ASSERT(cond)`, which prints `FAIL file:line: expr` and aborts;
- `TestCase` (a name and a `void (*)(void)` function) and `test_run_all(cases, count)`, which runs each case, prints `PASS <name>`, and ends with `Ran N tests successfully.`;
- `test_fmt`, a bounds-checked `snprintf` wrapper.

Per-subsystem helper headers sit next to it (`contract_test_util.h`, `editor_test_util.h`, `fault_allocator.h`, `grammar_test_util.h`, `lex_test_util.h`, `regex_test_util.h`, `selection_test_util.h`, `syntax_test_util.h`). A test is a plain `main` that builds a `TestCase` array and calls `test_run_all`. A failing assertion aborts the process, so under a sanitizer build the failure and any sanitizer report appear together.

To add a test, create `tests/unit/test_<name>.c`, then add an `executable(...)` and a `test(...)` entry in `meson.build` next to its neighbours. Heavy tests carry an explicit `timeout:` on the `test(...)` line.

## Fuzzers

The fuzzers are ordinary Meson tests, not libFuzzer targets. They run a fixed number of cases from seeds that are constants in the source (for example `FUZZ_SEEDS` and `FUZZ_CASES_PER_SEED`), so a run is reproducible and a failure reproduces on the next run.

| Test name | Source | Subject |
| :--- | :--- | :--- |
| `fuzz_buffer` | `tests/fuzz/fuzz_buffer.c` | Piece tree, undo and change sets against a flat buffer |
| `fuzz_selection` | `tests/fuzz/fuzz_selection.c` | Selection normalization, change-set position mapping, UTF-8 decoding of garbage, and selection edits with undo |
| `fuzz_motion` | `tests/fuzz/fuzz_motion.c` | Random motion sequences |
| `fuzz_editor` | `tests/fuzz/fuzz_editor.c` | Editor behaviour under random input |
| `fuzz_workspace` | `tests/fuzz/fuzz_workspace.c` | Workspace (buffers, views, splits) under random operations |
| `fuzz_syntax` | `tests/fuzz/fuzz_syntax.c` | Syntax lexing |
| `fuzz_regex` | `tests/fuzz/fuzz_regex.c` | Regex engine, with a reference instruction set in the test |
| `fuzz_grammar` | `tests/fuzz/fuzz_grammar.c` | Tree-sitter grammar integration (built only when tree-sitter is enabled) |

Run one:

```sh
meson test -C build fuzz_buffer --print-errorlogs
```

Each has a 300-second timeout in `meson.build`. On a slow or loaded machine, raise `--timeout-multiplier` instead of disabling the test.

To reproduce a failure, rerun the same test. The seeds are constants in the fuzzer source (for example `FUZZ_SEEDS` and `FUZZ_CASES_PER_SEED`), so the failing seed and case are deterministic; change those constants locally to narrow a failure, and do not commit the change.

## The fake language server fixture

`tests/fixtures/fake_lsp.c` is a scripted language server. It speaks `Content-Length` framed JSON-RPC on stdio, rebuilds the document from what it receives, and can be steered by command-line options and a control file. The LSP tests (`lsp`, `lsp_features`, `languages_toml`) receive its path as an argument and start it as the server, then compare its copy of the document, its log of received messages, and the answers it was scripted to give with what the editor did.

Useful options (the complete list is in the comment at the top of the file):

| Option | Effect |
| :--- | :--- |
| `--enc=utf-8\|utf-16\|none` | Position encoding to advertise |
| `--sync=full\|incremental\|none` | Document sync mode to advertise |
| `--log=PATH` | Append every received body, one per line |
| `--doc=PATH` | Rewrite the reconstructed document after every change |
| `--ctl=PATH` | A script of commands (`diag`, `publish`, `request`, `crash`, `delay`, ...), run and deleted when it appears |
| `--resp=DIR` | Answer a request for METHOD with the content of `DIR/METHOD` |
| `--caps=LIST` | Features to advertise |

The fixture needs yyjson, so it exists only when `-Dlsp` is enabled. It also works as a manual debugging aid: configure a language with `fake_lsp` as the server and read the `--log` file ([debugging](debugging.md)).

## Running the tests

`meson setup build` defaults to `release` (`-O3`, `-DNDEBUG`). Pass `--buildtype=debug` when you want assertions enabled during development.

```sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
```

Useful variants:

| Goal | Command |
| :--- | :--- |
| List every test | `meson test -C build --list` |
| Run named tests | `meson test -C build buffer piece_tree` |
| Run OOM and headless loop tests | `meson test -C build oom app_loop --print-errorlogs` |
| Run architecture gates | `meson test -C build --suite gates --print-errorlogs` |
| Run in parallel | `meson test -C build --num-processes 4` |
| Give slow machines more time | `meson test -C build --timeout-multiplier 4` |
| See output of passing tests | `meson test -C build -v` |
| Logs | `build/meson-logs/testlog.txt` |

The `gates` suite runs `conventions` (`tools/check_conventions.py --all --check-dag`) and `encapsulation` (`tools/check_encapsulation.py`, 72 compiler probes covering standalone public headers, opaque-type `sizeof` failures, and blocked `*_internal.h` includes).

Newer unit tests cover the `0.3.0` subsystems and features: `ws_bus` (`WsBus` reentrancy and tombstoning), `cmd_registry` (57 built-in commands, dynamic replacement protection, prefix completion), `overlay` (`OverlayStack` dispatch and render z-order), `inspect` (`:inspect` sections including `plugins`), `script` / `script_off` (embedded `mruby` runtime vs stub build), `plugins` (plugin discovery, sandboxed `require_relative`, rollback, hot-reload, and the example plugins under `docs/examples/plugins/`), `grep` (workspace live grep), `grammar_select` (tree-sitter AST expand/shrink, text objects, and motions when `-Dtreesitter=enabled`), and `githunk` (git hunk preview, stage, and revert via `process_spawn_argv`). `script_snippets` covers the Ruby snippet API by typing its triggers: errors, the mutation guard, file snippets, and startup loading.

Tests set the terminal type through the environment in CI (`TERM=xterm-256color`). Set it yourself if a render test depends on it.

## Sanitizers

Run the suite under AddressSanitizer and UndefinedBehaviorSanitizer before sending code changes:

```sh
CC=clang meson setup build-asan --buildtype=debug -Db_sanitize=address,undefined -Db_lundef=false
meson test -C build-asan --print-errorlogs --timeout-multiplier 4
```

CI sets these options for the sanitizer job:

```sh
ASAN_OPTIONS=detect_leaks=1:abort_on_error=0:strict_string_checks=1
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
```

See [debugging](debugging.md) for reading sanitizer reports.

## CI build matrix

Defined in `.github/workflows/ci.yml`. All build jobs run `meson setup`, `meson compile`, then `meson test --print-errorlogs --num-processes 4` with a per-job `--timeout-multiplier`.

| Job | Compiler | Configure arguments | Timeout multiplier |
| :--- | :--- | :--- | :--- |
| gcc-14 debug | GCC 14 | `--buildtype=debug` | 1 |
| clang-20 debug | Clang 20 | `--buildtype=debug` | 1 |
| clang-20 asan+ubsan | Clang 20 | `--buildtype=debug -Db_sanitize=address,undefined -Db_lundef=false` | 4 |
| gcc-14 release | GCC 14 | `--buildtype=release -Db_ndebug=true` | 1 |
| gcc-14 minimal (no optional features) | GCC 14 | `--buildtype=debug -Dtreesitter=disabled -Dlsp=disabled -Dlanguages_toml=disabled -Dmruby=disabled` | 1 |

Additional CI jobs run alongside the build matrix:

- `clang-format (changed files)` checks formatting and source metadata headers on added or modified files under `src/` and `tests/`.
- `conventions and encapsulation` runs the gate unit tests, `tools/check_conventions.py --all --check-dag`, and `tools/check_encapsulation.py` (72 probes).
- `packages` builds the x86_64 and ARM64 release tarballs with the same workflow that a tagged release uses, runs the tests against that build and checks the archive contents and the oldest glibc it needs.
- `clang-tidy (changed files)` configures its compilation database with `clang-21` (`--buildtype=debug`) and runs `clang-tidy-21` on changed `src/*.c` files.

The build, `clang-tidy`, and conventions jobs run in prebuilt [toolchain images](../CONTRIBUTING.md#ci-toolchain-images), which carry `ruby` and `bison` so the optional `mruby` subproject can configure and compile. The minimal job matters because disabled features compile stub sources and swap some tests: with `-Dlsp=disabled`, `lsp_off` replaces the LSP tests; with `-Dtreesitter=disabled`, `grammar_off` replaces the grammar tests (including `grammar_select`); with `-Dlanguages_toml=disabled`, `languages_toml_off` is built; with `-Dmruby=disabled`, `script_off` replaces `script`. All stubs and their tests must keep building ([ADR-0008](adr/0008-third-party-dependency-admission.md), [ADR-0014](adr/0014-workspace-bus-registries-overlays-and-mruby.md)). Wraps are cached in CI under `subprojects/packagecache`.

The build options themselves are described in [building](building.md).
