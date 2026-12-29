# Debugging

How to investigate a failure in Novus: what the editor tells you, how to read sanitizer output, and how to reproduce terminal problems. For user-facing symptoms and fixes, start with [troubleshooting](troubleshooting.md). For running tests, see [testing](testing.md).

## Ask the editor first

| Command | Shows |
| :--- | :--- |
| `:messages` | A scratch buffer with up to the last 64 status and error messages, oldest first. Errors are prefixed `error: `. Prints `no messages` when empty. |
| `:config-errors` | Every failed line of `rc` and `languages.toml`, with file and line. |
| `:lsp-info` | Configured and running language servers: root, command, position encoding, pending requests, and the last 16 KiB of the server's standard error. |
| `:lsp-restart [lang]` | Restart a server (the editor restarts a crashed server automatically up to 3 times). |
| `:?` | The live keybinding help, generated from the current keymap, to check whether a key is bound. |

Messages disappear from the status line quickly. If something flashed past, open `:messages`.

## Language server problems

1. `:lsp-info`. If the language is not listed under "configured", the server is not attached ([languages](languages.md)).
2. Read the end of the output: the server's own stderr is there.
3. To see the exact traffic, run the server through a wrapper that logs stdin and stdout, or use `tests/fixtures/fake_lsp.c` (built as `fake_lsp` when `-Dlsp` is enabled) as a stand-in server with `--log=PATH` and `--doc=PATH` ([testing](testing.md)).
4. Remember that the client is single-threaded and non-blocking ([ADR-0007](adr/0007-single-threaded-event-loop-and-lsp-client.md)): a slow answer arrives late, it does not freeze typing. Answers for an older document version are remapped or discarded.

## Reproduce with a clean configuration

Rule out your configuration before anything else:

```sh
novus -u NONE -L NONE file.txt
```

`-u NONE` skips `rc`, and `-L NONE` skips `languages.toml`. If the problem disappears, bisect your config files.

## Sanitizer builds

Build with AddressSanitizer and UndefinedBehaviorSanitizer:

```sh
CC=clang meson setup build-asan --buildtype=debug -Db_sanitize=address,undefined -Db_lundef=false
meson compile -C build-asan
```

CI uses these runtime options, and they work well locally:

```sh
export ASAN_OPTIONS=detect_leaks=1:abort_on_error=0:strict_string_checks=1
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
```

- `halt_on_error=1` stops at the first undefined-behaviour report instead of continuing, and `print_stacktrace=1` prints where.
- Novus draws on the terminal, so sanitizer output written to stderr is hidden or corrupts the screen. Send reports to files with the sanitizer's own option, for example `ASAN_OPTIONS=...:log_path=/tmp/novus-asan` and `UBSAN_OPTIONS=...:log_path=/tmp/novus-ubsan`; each report goes to `<log_path>.<pid>`.
- Crashes are caught by a handler that restores the terminal and re-raises the signal (see "Terminal Restoration" in [DESIGN.md](../DESIGN.md)), so an `assert` failure or `SIGSEGV` leaves a usable shell. A debugger still sees the original signal.
- Warnings and sanitizer findings block a change until fixed at the root cause; do not suppress them ([DEVELOPMENT.md](../DEVELOPMENT.md) section 6).

In a debug build, `assert` checks are active and encode the structural invariants: AVL subtree counts, slice bounds, normalized selections. A failed assert names the invariant that broke. Release builds (the default) compile them out via `b_ndebug=if-release` (`-DNDEBUG`); pass `-Db_ndebug=false` to keep assertions enabled in release mode ([building](building.md)).

## Reproduce a failing test

```sh
meson test -C build <name> --print-errorlogs
meson test -C build <name> --gdb
```

The fuzzers use fixed seeds, so a failure is repeatable ([testing](testing.md)). Logs are in `build/meson-logs/testlog.txt`.

## Debugger

Novus needs a terminal on stdin and stdout, so run it in one terminal and attach from another:

```sh
gdb -p "$(pgrep -n novus)"
```

or start it under `gdb` or `lldb` directly in a terminal you do not need for output. Build with `--buildtype=debug` (the default is release) for symbols.

## Reproduce terminal issues

Most terminal bugs depend on the terminal, the multiplexer and the font, not on the buffer. Collect:

1. The terminal and version, whether tmux or screen is in between, and `echo $TERM`.
2. Whether it reproduces outside the multiplexer and with `-u NONE -L NONE`.
3. Which of these Novus negotiates at startup: grapheme-cluster mode (`DECRQM ?2027`), a cursor-position width probe (`CSI 6n`), and the Kitty keyboard protocol (`CSI ? u`) ([DESIGN.md](../DESIGN.md), "Display Width Agreement" and "Terminal Rendering & Input Protocols").

Checks by symptom:

| Symptom | Try |
| :--- | :--- |
| Wide characters or emoji misalign text, cursor drifts | `:set width_mode legacy` or `unicode` to override the probe |
| Wrong colours | A terminal with true colour, or `theme terminal` |
| Icons show as boxes | A Nerd Font, or `:set noicons` |
| A key does nothing | The terminal may not send a distinct code (`Ctrl-i` is `Tab`); see what bytes arrive with `cat -v` or `showkey -a` in the same terminal |
| Clipboard yank or paste fails | OSC 52 must be enabled in the terminal; in tmux, `set -g set-clipboard on` |
| Mouse selection is taken by Novus | Hold Shift, or `:set nomouse` |
| Screen is left in a strange state after a crash | `reset` or `stty sane`. This should not happen, because crash handlers restore the terminal; report it with the signal and the terminal |

To capture what Novus writes, run it under `script` and inspect the typescript for the escape sequences, or compare the same session in a second terminal. The render tests (`editor_render`, `ui_render`, `term` in [testing](testing.md)) show how a frame is checked without a terminal; a reproducer expressed as a test is the most useful bug report.
