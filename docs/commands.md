# Commands

Ex commands are what you type at the `:` prompt and what the [`rc` file](configuration.md) is made of. The `rc` file is parsed by exactly the same code as the prompt, so every command here works in both places.

Contents: [Syntax](#syntax) | [Files and quitting](#files-and-quitting) | [Buffers](#buffers) | [Windows](#windows) | [Search and filters](#search-and-filters) | [Pickers and tree](#pickers-and-the-file-tree) | [Git](#git) | [Options, keys and themes](#options-keys-and-themes) | [Languages and servers](#languages-and-servers) | [Scripting](#scripting) | [Configuration](#configuration-commands) | [Help](#help)

## Syntax

```text
:command[!] arg1 arg2 ...
```

* A leading `:` is optional (useful in `rc` files, where both `set tabstop 2` and `:set tabstop 2` work).
* Blank lines and lines starting with `#` are ignored. There are no trailing comments: `#` only starts a comment at the beginning of a line.
* `!` directly after the command name is the "force" form. Commands that do not accept it reject it with a usage message.
* Arguments are separated by spaces or tabs, at most 32 of them. Quoting:
  * `'single quotes'` keep everything literally.
  * `"double quotes"` understand the escapes `\n`, `\t`, `\r`, `\"` and `\\`.
  * Outside quotes a backslash makes the next character literal (`\ ` for a space).
  * An unterminated quote reports `unclosed quote`.
* There are no line ranges and no `:12` line jumps (use `12gg`).
* `Up` and `Down` recall up to 32 recent entries per prompt category (commands, search/regex, and shell filters), keeping the current unsent draft when stepping back down.
* `:s` is parsed separately, see [`:s`](#s).

Press `Tab` in the prompt to complete command names, option names and values, key map modes, action names, palette slots, theme presets, language names, buffers and file paths; a candidate popup opens above the prompt as you type. See [Key bindings](keybindings.md#command-line-and-prompts).

After a command succeeds the message line usually confirms it. The exact text is given per command below. Failures show a red message and the command is abandoned. Unknown commands report `unknown command`.

## Files and quitting

| Command | Aliases | Arguments | Effect |
|---|---|---|---|
| `:w[!]` | `:write` | `[path]` | Save the buffer. With a path, save under that name (the buffer is renamed). `!` overwrites a file that changed on disk. |
| `:wa[!]` | `:wall` | | Save every modified buffer that has a file name. Message: `all saved`. |
| `:q[!]` | `:quit` | | Close the focused window. When it is the last window, quit; refuses while any buffer is modified unless `!`. |
| `:qa[!]` | `:qall` | | Quit. Refuses while any buffer is modified unless `!`. |
| `:wq[!]` | `:x` | `[path]` | Save, then close the window (quit when it is the last one). |
| `:wqa[!]` | `:xa` | | Save every modified buffer, then quit. |
| `:e[!]` | `:edit` | `[path]` | Open a file in the focused window. Without an argument, reload the current file from disk (refused while modified unless `!`). |
| `:enew` | | | Open an empty buffer (a scratch buffer with no file name). |

Messages:

| Situation | Message |
|---|---|
| `:w` succeeded | `"src/main.c" 120L, 3.4KiB written` |
| `Ctrl-s` succeeded | `"src/main.c" 120L, 3.4KiB saved` |
| `:e path` opened an existing file | `"src/main.c" 120L, 3.4KiB opened` |
| `:e path` for a file that does not exist | `"new.txt" [New]` (the file is created by the first save) |
| `:e` reloaded | `"src/main.c" 120L, 3.4KiB reloaded` |
| the file changed on disk since it was loaded | `file changed on disk: use :w! to overwrite` (`Ctrl-s` says `file changed on disk: Ctrl-S again to overwrite`) |
| unsaved changes when quitting | `unsaved changes: use :q! to quit` (`Ctrl-q` says `unsaved changes: Ctrl-Q again to quit`) |
| directory does not exist | `save failed: path not found` |
| no name for the buffer | `no file name` |
| the path is open in another buffer | `file already open in another buffer` |
| not a regular file | `not a regular file` |

`:w` on a language with `format_on_save = true` formats first and saves when the formatter finishes, see [Languages](languages.md#formatting).

Details of saving are in [Files and buffers](files-and-buffers.md#saving).

## Buffers

| Command | Aliases | Arguments | Effect |
|---|---|---|---|
| `:b` | `:buffer` | `[target]` | Switch the window to a buffer. *target* is a buffer number (as shown by `:ls` and the tabline order) or part of a file name. Without an argument nothing happens. |
| `:bn` | `:bnext` | | Next buffer (`]b`). |
| `:bp` | `:bprev` | | Previous buffer (`[b`). |
| `:bd[!]` | `:bdelete` | `[target]` | Close a buffer (the focused one by default). Refuses a modified buffer unless `!`. Message: `buffer closed`. |
| `:buffers` | `:ls` | | Open the buffer picker. |

Switching reports `buffer 2/3: "path"`. A name matching several buffers reports `ambiguous buffer match`; none, `buffer not found`.

## Windows

| Command | Aliases | Arguments | Effect |
|---|---|---|---|
| `:vs` | `:vsplit` | `[path]` | Split the focused window into two side by side. Optionally show *path* in the new window. |
| `:sp` | `:split` | `[path]` | Split into two stacked windows. |
| `:only` | | | Close every other window. Message: `other windows closed`. |

`:q` closes the focused window (`window closed`). The same operations exist as keys under [`Ctrl-w`](keybindings.md#window-menu-ctrl-w).

## Search and filters

### `:s`

```text
:s/pattern/replacement/[g]
```

Substitute inside the current selections (`%` selects the whole buffer first). Without `g` the first match in each selection is replaced, with `g` every match. The delimiter may be any ASCII punctuation character: `:s#/tmp#/var/tmp#g`. A backslash before the delimiter makes it literal. An empty pattern reuses the last search pattern.

In the replacement `$0` to `$9` insert the match and capture groups, `$$` a dollar sign, `\n` a line break, `\t` a tab and `\\` a backslash. The pattern syntax is described under [regular expressions](files-and-buffers.md#regular-expressions).

Results: `N substitutions` (or `1 substitution`), `no matches`, `invalid pattern: ...`, `unknown substitute flag`. The full form `:substitute/.../.../` is accepted too.

### Filters

| Command | Arguments | Effect |
|---|---|---|
| `:pipe` | `<cmd>` | Replace each selection with the output of `sh -c <cmd>` run with the selection as input. |
| `:insert-output` | `<cmd>` | Run the command (no input) and insert its output before each selection. |
| `:append-output` | `<cmd>` | The same, after each selection. |

The rest of the line is the shell command, taken literally (no quote processing). These are the commands behind `|`, `!` and `Alt-!`. Messages: `no command`, `filter already running: Ctrl-c cancels it`, `filter failed (exit N): <first line of stderr>`. See [Editing](editing.md#shell-filters).

### Line comments

| Command | Effect |
|---|---|
| `:toggle-comment` | Add the active language's line-comment prefix to selected nonblank lines, or remove it when every selected nonblank line is already commented. One undo step covers all selections. |

`:toggle-comment` uses configured `comment` prefixes first, including custom overrides. When a language has no explicit prefix, built-in C and Rust use `//`, and Python and shell use `#`. A configured empty string disables the command; other languages without a configured prefix report `no line comment prefix for language`. Blank lines are skipped. Selection endpoints are line-aware, and the operation creates one undo step.

### Formatting

| Command | Aliases | Effect |
|---|---|---|
| `:format` | `:fmt` | Format the buffer with the language's formatter or, when there is none (or it is not preferred), the language server. Messages: `formatted`, `already formatted`. |

Details in [Languages](languages.md#formatting). `Space =` formats through the language server only.

## Pickers and the file tree

| Command | Arguments | Effect |
|---|---|---|
| `:files` | `[dir]` | Open the file picker, optionally rooted at *dir*, respecting `.gitignore` (`directory not found` if missing). |
| `:grep` | `[pattern]` | Open live workspace grep (`Space /`), scanning files asynchronously with a 512 KiB per-file limit and 2,000-match cap. The remainder of the line is taken verbatim as *pattern*. |
| `:tree` | `[dir]` | Show and focus the file tree. With *dir* the tree is rooted there. |
| `:tree-toggle` | | Show or hide the tree (`tree closed`). |
| `:tree-focus` | | Show and focus the tree. |
| `:tree-refresh` | | Rescan the tree (`tree refreshed`; `the file tree is not shown` when hidden). |

Pickers show a syntax-highlighted preview of the selected file or match (capped at 64 KiB). See [File tree](file-tree.md).

## Git

| Command | Effect |
|---|---|
| `:git-preview` | Open a floating unified diff preview popup for the git hunk under the primary cursor (`Space g p`). Press `Esc` to dismiss. |
| `:git-stage` | Stage only the git hunk covering the primary cursor line into the index (`Space g s`). |
| `:git-revert` | Revert only the git hunk covering the primary cursor line (`Space g r`). |

These commands invoke `git` directly via `argv` without shell interpolation and refresh the buffer's gutter signs after staging or reverting.

The hunks come from the saved file, so these commands ask you to save first when the buffer has unsaved changes, and report when the file changed on disk.

## Options, keys and themes

These are documented in [Configuration](configuration.md) and [Appearance](appearance.md). In short:

| Command | Arguments | Effect |
|---|---|---|
| `:set` | `<option> [value]` | Change an option. Message: the option name, plus ` = value` if one was given. |
| `:map` | `<mode> <lhs> <rhs>` | Bind a key to an action name, or to an ex command when *rhs* starts with `:`. Message: `mapped <args>`. |
| `:unmap` | `<mode> <lhs>` | Remove a binding. `mapping not found` if there was none. Message: `unmapped <args>`. |
| `:palette` | `<slot> <color>` or `<preset>` | Set one colour (`#RRGGBB` or `default`) or load a whole preset. |
| `:theme` | `<preset>` | Load a theme preset: `dark`, `default`, `gruvbox`, `light`, `nord`, `terminal`. Message: `theme <preset>`. |

Examples:

```text
:set tabstop 2
:set nowrap
:map normal <C-d> :w
:map normal gz goto_line_end
:palette keyword #ff8800
:theme gruvbox
```

## Languages and servers

| Command | Arguments | Effect |
|---|---|---|
| `:language` | `<name> ext <ext...> [name <file...>] [shebang <interp...>]` | Declare a language and its detection rules. `ext` takes extensions with or without the leading dot. |
| `:languages` | | Open a report of built-in lexers and the optional Tree-sitter grammar catalog. Shared names appear once; catalog entries link to `:grammar-install <lang>`. The report does not inspect or load installed grammars. |
| `:grammar` | `<lang> <path>` | Load a tree-sitter grammar library (`.so`) for *lang*. `~/` is expanded. |
| `:grammar-install` | `[lang]` | With no argument, open a picker listing the [built-in catalog grammars](languages.md#built-in-catalog-grammar-install) and their status (`loaded`, `installed`, or `available`); `Enter` installs the selected grammar. With *lang*, asynchronously download, verify, compile and load it into `~/.config/novus/grammars/`. `Ctrl-c` cancels a running install. When tree-sitter support is not built, `:grammar-install` prints the catalog names. |
| `:highlights` | `<lang> <path>` | Set the highlight query file for *lang*. |
| `:lsp` | `<lang> <command...>` | Register the language server command for *lang*. |
| `:lsp_root` | `<lang> <marker...>` | Set up to 8 root marker file names for *lang*'s server. |
| `:lsp-info` | | Open a scratch buffer describing configured and running servers, including recent stderr output. |
| `:lsp-restart` | `[lang]` | Restart the server(s). |
| `:lsp-stop` | `[lang]` | Stop the server(s). |

Most people declare languages in [`languages.toml`](languages.md) instead; these commands are the same thing in command form and are applied after that file, so they override it. Example:

```text
:language zig ext zig
:grammar zig ~/.config/novus/grammars/zig.so
:lsp zig zls
```

## Scripting

Available when built with `-Dmruby=enabled` (the default). The embedded mruby 4.1.1 VM initializes lazily on the first `:eval`, `:ruby-load`, `:plugin-load`, or discovered plugin / `init.rb` file under `$XDG_CONFIG_HOME/novus/` (or `~/.config/novus/`). See [Plugins](plugins.md) for the Ruby API reference, plugin discovery, and sandbox rules.

| Command | Arguments | Effect |
|---|---|---|
| `:eval` | `<ruby>` | Evaluate Ruby source verbatim inside the embedded mruby VM. |
| `:ruby-load` | `<path>` | Read and evaluate a Ruby script file or plugin directory from disk. |
| `:plugins` | | Open or refresh the `*plugins*` status buffer listing loaded and errored plugins. |
| `:plugin-load` | `<path>` | Load a `.rb` plugin file or a directory containing `init.rb`. |
| `:plugin-unload` | `<name>` | Invoke `on_unload` callbacks and remove a plugin's keymaps, hooks, and commands. |
| `:plugin-reload` | `<name>` | Unload and reload a plugin from disk while preserving its stored options. |

When built with `-Dmruby=disabled`, these commands remain registered: `:eval`, `:ruby-load`, and `:plugin-load` report `mruby support is disabled`, `:plugins` shows `count: 0`, and `:plugin-unload` and `:plugin-reload` report `unknown plugin`.

## Configuration commands

| Command | Effect |
|---|---|
| `:config-reload` | Reset options, key map, theme, language and server configuration to the built-in defaults and read `languages.toml` and the `rc` file again. Message: `config reloaded`, or the count of errors. |
| `:config-errors` | Open a location picker listing the configuration errors found in `languages.toml` and `rc` (`no configuration errors` when there are none). `Enter` jumps to the file and line; `Ctrl-v` and `Ctrl-s` open it in a split. |

Failing lines in `rc` are recorded with file and line number and loading continues through the rest of the file. See [Configuration](configuration.md#load-order-and-errors).

## Help

| Command | Effect |
|---|---|
| `:?` | Open the key and command reference picker: every key binding, every ex command and the tree keys. `Enter` on a binding runs it; `Enter` on a command pre-fills the `:` prompt. |
| `:messages` | Open a scratch buffer showing up to the last 64 status and error messages in chronological order, prefixing errors with `error: ` (`no messages` when empty). |
| `:inspect` | Open a read-only `*inspect*` scratch buffer displaying live editor state. Optional section argument: `all` (default), `buffers`, `commands`, `bus`, `overlays`, `lsp`, `grammars`, or `plugins`. |
