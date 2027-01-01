# Novus

[![CI](https://github.com/calafite/novus/actions/workflows/ci.yml/badge.svg?branch=master)](https://github.com/calafite/novus/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/calafite/novus?include_prereleases&style=flat-square)](https://github.com/calafite/novus/releases)
[![License: MIT](https://img.shields.io/github/license/calafite/novus?style=flat-square)](LICENSE)
[![C23](https://img.shields.io/badge/C-23-blue?style=flat-square)](https://en.cppreference.com/w/c/23)
[![Platform: Linux](https://img.shields.io/badge/platform-Linux-lightgrey?style=flat-square)](#requirements)
[![Built with Meson](https://img.shields.io/badge/built%20with-Meson-39207f?style=flat-square)](https://mesonbuild.com)

Novus is a young, Linux-only modal terminal text editor written in C23. It is for people who prefer selecting text first and then applying an action, with several selections at once. It includes built-in lexers, optional tree-sitter highlighting, and a language server client. The project is under active development; expect rough edges.

![Novus editing a Rust file, with the file tree, relative line numbers and the powerline status bar](docs/images/screenshot.png)

Highlights:

* Selection-first editing with multiple selections, text objects, surround and register support.
* Splits, tabs, a fuzzy file picker with syntax-highlighted preview, live workspace grep (`Space /`), a file tree, a command line with completion, and mouse support.
* Tree-sitter structural selections (`Alt-o`/`Alt-i`), AST text objects (`maf`/`mif`/`mac`/`mic`/`maa`/`mia`), and function/class motions (`]f`/`[f`/`]c`/`[c`).
* Interactive git hunk preview, stage, and revert (`Space g p/s/r`).
* Highlighting for C, shell, Markdown, diff, JSON, TOML, Python, Rust, Go, JavaScript, TypeScript, YAML, Lua, Makefile and SQL out of the box; `:grammar-install` for [built-in catalog grammars](docs/languages.md#built-in-catalog-grammar-install) and custom tree-sitter grammars for the rest.
* Language servers: diagnostics, hover, go-to, completion, rename, code actions, formatting, inlay hints, semantic tokens.
* Safe file publication, CRLF and BOM preservation, conflict detection.
* A text configuration (`rc`, `languages.toml`) that reloads without restarting, plus an optional embedded `mruby 4.1.1` [plugin system](docs/plugins.md) (`plugins/`, `init.rb`, `:plugins`, `:eval`) and live `:inspect` diagnostics.

## Requirements

* GCC 14 or newer, or Clang 20 or newer (C23)
* [Meson](https://mesonbuild.com) 1.9.2 or newer, Python 3, and Ninja
* `ruby` and `bison` (for the optional embedded `mruby` scripting runtime; not needed with `-Dmruby=disabled`)
* Linux, and a terminal with true colour. A [Nerd Font](https://www.nerdfonts.com) is optional (`set noicons` works without one).

Prebuilt Linux release binaries for x86_64 and ARM64 (`aarch64`) require glibc 2.28 or newer (Debian 10, Ubuntu 20.04, RHEL 8 and later).

The pinned dependencies and the Tree-sitter JSON test fixture are fetched by Meson on the first configure, so the build needs network access once.

## Build

`meson setup build` defaults to `release` (`-O3`, with `assert` compiled out via `b_ndebug=if-release`):

```sh
meson setup build
meson compile -C build
./build/novus
```

Feature switches (all enabled by default):

| Option | Controls |
|---|---|
| `-Dtreesitter=disabled` | Tree-sitter grammar loading |
| `-Dlsp=disabled` | The language server client |
| `-Dlanguages_toml=disabled` | The `languages.toml` file |
| `-Dmruby=disabled` | The embedded mruby scripting runtime |

```sh
meson setup build-min -Dtreesitter=disabled -Dlsp=disabled -Dlanguages_toml=disabled -Dmruby=disabled
```

Debug and sanitizer builds:

```sh
meson setup build-debug --buildtype=debug
CC=clang meson setup build-asan --buildtype=debug -Db_sanitize=address,undefined -Db_lundef=false
```

Debug and sanitizer builds keep `assert` checks active. To keep assertions enabled in a release build, pass `-Db_ndebug=false`.

## Install

```sh
meson setup build --buildtype=release --prefix=$HOME/.local
meson install -C build
```

This installs `bin/novus`, the man page (`man novus`) and the documentation under
`share/doc/novus`. Use `--destdir` to stage the files for packaging. Prebuilt Linux x86_64
and ARM64 tarballs with checksums are attached to each [release](https://github.com/calafite/novus/releases).

To install a prebuilt Linux release, download and extract the tarball for your CPU
(`uname -m` prints its name), then add the extracted `usr/bin` directory to `PATH`:

```sh
version=0.3.1
arch="$(uname -m)"
tar -xzf "novus-${version}-linux-${arch}.tar.gz"
export PATH="$PWD/novus-${version}-linux-${arch}/usr/bin:$PATH"
novus --version
```

The release archive keeps the man page under `usr/share/man` and the linked guides
under `usr/share/doc/novus`.

## Run

```text
novus [-u <rc>|NONE] [-L <languages.toml>|NONE] [--] [file...]
```

| Flag | Effect |
|---|---|
| `-u <rc>` | Use this `rc` file instead of the default |
| `-u NONE` | Skip `rc`, and skip the default `languages.toml` unless `-L <file>` is also passed |
| `-L <file>`, `--languages <file>` | Use this languages file (works with `-u NONE`) |
| `-L NONE`, `--languages NONE` | Skip `languages.toml` |
| `--` | The rest are file names |

The interactive editor needs a terminal. `--help`, `-h` and `--version` work without one.

## Quick start

Novus starts in Normal mode, where keys are commands.

| Do this | Keys |
|---|---|
| Move | `h` `j` `k` `l`, `w` `b` `e`, `gg` `ge`, `12gg` |
| Select a word, delete it | `w` then `d` |
| Select a line | `x` |
| Extend selections | `v` (Select mode), `Esc` back |
| Type text | `i` `a` `o`, then `Esc` |
| Undo, redo | `u`, `U` |
| Save | `Ctrl-s` in Normal, Select and Insert modes |
| Quit | `Ctrl-q` or `:q` |
| Search | `/`, then `n` and `N` |
| Select all matches | `%` then `s`, pattern, `Enter` |
| Replace | select, then `:s/old/new/g` |
| Open a file | `Space f` |
| File tree | `Space e` |
| Splits | `:vs`, `:sp`, `Ctrl-w h/j/k/l` |
| Key and command help | `:?` |
| Language catalog | `:languages` |

More in [Getting started](docs/getting-started.md).

## Configuration files

| File | Purpose |
|---|---|
| `~/.config/novus/rc` | Options, key maps, theme (ex commands, one per line) |
| `~/.config/novus/languages.toml` | Languages, language servers, formatters, grammars |

If `$XDG_CONFIG_HOME` is set it replaces `~/.config`. A tiny `rc`:

```text
set tabstop 2
set relativenumber false
theme nord
map normal <C-d> :w
```

## Documentation

| Page | Contents |
|---|---|
| [Getting started](docs/getting-started.md) | A guided first session |
| [Editing](docs/editing.md) | Modes, selections, motions, text objects, registers, undo, auto-pairs, search |
| [Key bindings](docs/keybindings.md) | Every default key |
| [Commands](docs/commands.md) | Every `:` command |
| [Configuration](docs/configuration.md) | Files, flags, options, key remapping, example `rc` |
| [Plugins](docs/plugins.md) | Ruby plugin discovery, API reference, management commands, sandbox, examples |
| [Languages](docs/languages.md) | `languages.toml`, detection, grammars, formatters, worked examples |
| [Language servers](docs/lsp.md) | Features, lifecycle and keys |
| [Completion](docs/completion.md) | Sources, popup, command-line completion |
| [File tree](docs/file-tree.md) | The sidebar |
| [Appearance](docs/appearance.md) | Display options, status line, themes and palette slots |
| [Mouse](docs/mouse.md) | Mouse actions |
| [Files and buffers](docs/files-and-buffers.md) | Opening, saving, buffers, splits, encodings, regular expressions |
| [Troubleshooting](docs/troubleshooting.md) | Common problems |

### Knowledge base for contributors

| Page | Contents |
|---|---|
| [Architecture decision records](docs/adr/README.md) | Why the design is the way it is, with rejected alternatives |
| [C4 diagrams](docs/architecture/c4.md) | System context, containers and components as Mermaid |
| [arc42 map](docs/architecture/arc42-map.md) | Where each architecture concern is documented |
| [Building](docs/building.md) | Meson options, wraps, debug and release builds, install |
| [Testing](docs/testing.md) | Unit tests, fuzzers, the fake language server, sanitizer and CI matrix |
| [Debugging](docs/debugging.md) | `:messages`, `:lsp-info`, sanitizers, reproducing terminal issues |
| [Glossary](docs/glossary.md) | Domain terms |
| [Development guide](DEVELOPMENT.md) | C23 conventions, encapsulation, ports, and build hygiene |
| [Changelog](CHANGELOG.md) | Release notes and change history |

## Tests

```sh
meson test -C build
```

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for building, testing and coding conventions. Report
security issues privately as described in [SECURITY.md](SECURITY.md).

## License

Novus is released under the [MIT License](LICENSE).
