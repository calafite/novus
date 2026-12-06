# Novus

Novus is a modal terminal text editor written in C23. It follows the Helix model: you select first and then act, with many selections at once. It has a piece-table buffer with branching undo, a regex engine of its own, built-in lexers, optional tree-sitter highlighting from grammars you supply, and a language server client.

![Novus editing a Rust file, with the file tree, relative line numbers and the powerline status bar](docs/images/screenshot.png)

Highlights:

* Selection-first editing with multiple selections, text objects, surround and register support.
* Splits, tabs, a fuzzy file picker, a file tree, a command line with completion, and mouse support.
* Highlighting for C, shell, Markdown, diff, JSON and TOML out of the box; tree-sitter grammars for the rest.
* Language servers: diagnostics, hover, go-to, completion, rename, code actions, formatting, inlay hints.
* Atomic saves, CRLF and BOM preservation, conflict detection.
* A text configuration (`rc`, `languages.toml`) that reloads without restarting.

## Requirements

* GCC 13 or newer, or Clang 20 or newer (C23)
* [Meson](https://mesonbuild.com) 1.1 or newer, and Ninja
* A POSIX system (Linux) and a terminal with true colour. A [Nerd Font](https://www.nerdfonts.com) is optional (`set noicons` works without one).

The dependencies (tomlc17, tree-sitter, yyjson) are fetched by Meson as wraps on the first configure, so it needs network access once.

## Build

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

```sh
meson setup build-min -Dtreesitter=disabled -Dlsp=disabled -Dlanguages_toml=disabled
```

Release build:

```sh
meson setup build-release --buildtype=release
meson compile -C build-release
```

Do not add `-Db_ndebug=true`: warnings are errors, and it leaves variables unused. Assertions stay on in a release build.

There is no `meson install`: the project defines no install target. Copy `build/novus` somewhere on your `PATH`, for example `install -m755 build/novus ~/.local/bin/`.

## Run

```text
novus [-u <rc>|NONE] [-L <languages.toml>] [--] [file...]
```

| Flag | Effect |
|---|---|
| `-u <rc>` | Use this `rc` file instead of the default |
| `-u NONE` | Read neither `rc` nor `languages.toml` |
| `-L <file>`, `--languages <file>` | Use this languages file |
| `--` | The rest are file names |

Novus must run in a terminal.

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
| Save | `Ctrl-s` |
| Quit | `Ctrl-q` or `:q` |
| Search | `/`, then `n` and `N` |
| Select all matches | `%` then `s`, pattern, `Enter` |
| Replace | select, then `:s/old/new/g` |
| Open a file | `Space f` |
| File tree | `Space e` |
| Splits | `:vs`, `:sp`, `Ctrl-w h/j/k/l` |
| Key and command help | `:?` |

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
| [Languages](docs/languages.md) | `languages.toml`, detection, grammars, formatters, worked examples |
| [Language servers](docs/lsp.md) | Features, lifecycle and keys |
| [Completion](docs/completion.md) | Sources, popup, command-line completion |
| [File tree](docs/file-tree.md) | The sidebar |
| [Appearance](docs/appearance.md) | Display options, status line, themes and palette slots |
| [Mouse](docs/mouse.md) | Mouse actions |
| [Files and buffers](docs/files-and-buffers.md) | Opening, saving, buffers, splits, encodings, regular expressions |
| [Troubleshooting](docs/troubleshooting.md) | Common problems |

## Tests

```sh
meson test -C build
```
