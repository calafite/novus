# Configuration

Novus is configured with two plain-text files:

| File | What it holds | Syntax |
|---|---|---|
| `rc` | Options, key bindings, theme and palette | One [ex command](commands.md) per line |
| `languages.toml` | Language definitions: file detection, indentation, comments, grammars, language servers, formatters | [TOML](languages.md) |

Contents: [Locations](#locations) | [Command line](#command-line) | [Load order and errors](#load-order-and-errors) | [rc syntax](#rc-syntax) | [Options](#options) | [Key remapping](#key-remapping) | [Themes](#themes-and-the-palette) | [Reloading](#reloading) | [Example rc](#a-complete-example-rc)

## Locations

Both files live in one directory:

| Condition | Directory |
|---|---|
| `$XDG_CONFIG_HOME` is set and not empty | `$XDG_CONFIG_HOME/novus/` |
| otherwise | `~/.config/novus/` (from `$HOME`) |

So the defaults are `~/.config/novus/rc` and `~/.config/novus/languages.toml`. Tree-sitter highlight queries are looked up in the same directory as `queries/<language>/highlights.scm` ([Languages](languages.md#tree-sitter-grammars)). When built with `-Dmruby=enabled`, Ruby plugins under `~/.config/novus/plugins/` (`*.rb` and `<name>/init.rb`) and `~/.config/novus/init.rb` are loaded from the same directory ([Plugins](plugins.md)).

Neither file is required. If neither `$XDG_CONFIG_HOME` nor `$HOME` is set, no default files are read.

## Command line

```text
novus [-u <rc>|NONE] [-L <languages.toml>|NONE] [--] [file...]
```

| Flag | Effect |
|---|---|
| `-u <path>` | Read this file instead of the default `rc`. A missing file is a fatal error: `novus: not found`. |
| `-u NONE` | Read no `rc`, and skip the default `languages.toml` unless `-L <path>` is also passed. |
| `-L <path>`, `--languages <path>` | Read this file instead of the default `languages.toml`, even when combined with `-u NONE`. A file that cannot be read is reported through [`:config-errors`](#reloading). |
| `-L NONE`, `--languages NONE` | Read no `languages.toml`. |
| `--` | End of flags: every later argument is a file name, even if it starts with `-`. |
| `file...` | Files to open, one buffer each. The first is shown. |

Unknown options are rejected with a short error and exit status 2. `--help`, `-h` and `--version` print to standard output and work without a terminal. Interactive editing needs a terminal on standard input and standard output.

## Load order and errors

At start-up (and on `:config-reload`) Novus:

1. sets the built-in defaults,
2. reads `languages.toml`,
3. executes the `rc` file line by line.

On initial start-up (unless `-u NONE` is passed), Novus then discovers and loads Ruby plugins from `plugins/` in lexicographic order and runs `init.rb` if present ([Plugins](plugins.md)). Because `init.rb` runs after `plugins/`, it can configure plugin options via `Novus.plugin_option`. `:config-reload` only reloads `languages.toml` and `rc`; use `:plugin-reload <name>` to reload a plugin.

Because `rc` runs last, language commands in it (`:language`, `:grammar`, `:highlights`, `:lsp`, `:lsp_root`) override the same settings from `languages.toml`.

Both files skip failing items and continue loading the rest of the file. Every problem is recorded (up to 64 total across both files) for `:config-errors`:

* **`languages.toml`**: a broken entry is skipped and the rest of the file still loads. Each error includes file, line and key path, for example `/home/me/.config/novus/languages.toml:17: language.bogus.extentions: unknown key; did you mean extensions?`. A misspelled key suggests the closest known key when one is at most two edits away; nothing is suggested for keys further off. The column of the value is recorded too, so `:config-errors` can jump straight to it.
* **`rc`**: a failing line is skipped and the rest of the file continues to run. Each error includes file and line number, for example `/home/me/.config/novus/rc:12: unknown option`. rc errors have no column, so they jump to the start of the line.

Each problem is either an error or a warning. A warning (for example, listing several language servers for one language, where only the first is used) does not skip the entry. In `:config-errors` an error is prefixed with `✗` and a warning with `▲`; with `set noicons` the prefixes are the plain letters `E` and `W`. Warnings fill at most 48 of the 64 slots, so a flood of warnings never hides errors.

When there are problems in either file, the start-up message counts them, for example `config: 1 error, :config-errors; first: ...` or `config: 2 errors, 1 warning, :config-errors; first: ...`. A config with only warnings gets a plain message instead of an error one, and `:config-reload` still says `config reloaded` (followed by the warning count). Run `:config-errors` to open the problems in a jumpable location picker. When more problems were found than fit in the list, its last row says `... and N more`.

Messages produced by successful `rc` commands (such as `unmapped normal <F2>`) may be visible when the editor starts, which is harmless.

## rc syntax

Each line is an ex command, see [Commands](commands.md#syntax). Blank lines and lines beginning with `#` are comments. There are no trailing comments, no conditionals and no variables. Arguments containing spaces need quotes.

```text
# comment
set tabstop 2
map normal <C-d> :w
palette keyword #ff8800
```

(In `rc`, `#` inside an argument is fine; it is only a comment marker at the start of a line.)

## Options

`:set <option> [value]` changes an option. Options apply immediately and globally, except where noted. Boolean options accept `true`/`on`/`1` and `false`/`off`/`0`; with no value they turn on, and the `no` prefix turns them off:

```text
set wrap            # on
set wrap false      # off
set nowrap          # off
```

An invalid value leaves the option unchanged and reports why. Bad option names report `unknown option`.

| Option | Type / range | Default | Effect |
|---|---|---|---|
| `tabstop` | integer 1 to 32 | `4` | Display width of a tab and the fallback indent width. Applies to all open buffers and later opens; a `languages.toml` unit keeps its width when the value comes from `rc`. |
| `expandtab` | boolean | `true` | `Tab` and indentation use spaces. `noexpandtab` uses tab characters. |
| `fileformat` (alias `ff`) | `unix` or `dos` | from file | Line ending the **focused buffer** is saved with. A file is loaded as `dos` when most of its line ends are CRLF. |
| `bom` / `nobom` | boolean | from file | Whether the **focused buffer** is saved with a UTF-8 byte order mark. |
| `number` | boolean | `true` | Show line numbers. |
| `relativenumber` | boolean | `true` | Show numbers relative to the cursor line (the cursor line shows its absolute number). |
| `wrap` | boolean | `true` | Soft-wrap long lines. `F2` toggles it for one window. |
| `wordwrap` | boolean | `true` | When wrapping, break at word boundaries. |
| `width_mode` | `unicode` or `legacy` | probed from the terminal | How the display width of emoji and wide characters is counted. Setting it disables the automatic probe. Use `legacy` if your terminal disagrees about widths. |
| `syntax` | language name, `auto`, `off` | `auto` | Show the focused buffer's highlighting language. With no value the message line says `syntax: <name>`. With a value it forces that grammar or built-in lexer; `auto` returns to detection by file name; `off` disables highlighting. Unknown names report `unknown syntax`. |
| `undolimit` | integer or `unlimited` | `unlimited` | Maximum number of undo steps kept per buffer (`0` also means unlimited). |
| `filter_jobs` | integer 1 to 128 | number of CPUs (at most 128) | Maximum number of shell processes a [filter](editing.md#shell-filters) runs at once. |
| `auto_pairs` | boolean | `true` | Balance brackets and quotes in Insert mode, see [auto-pairs](editing.md#auto-pairs). |
| `auto_completion` | boolean | `true` | Open the completion popup by itself while typing. When off, `Ctrl-x` still opens it manually, and so do [trigger characters](completion.md#opening) declared by a language server. |
| `completion_delay` | integer 0 to 5000 (ms) | `150` | Idle time after typing before the popup opens by itself. |
| `completion_min_chars` | integer 0 to 32 | `2` | Characters of a word needed before words from open buffers are offered automatically. |
| `cursorline` | boolean | `true` | Highlight the line of the primary cursor. |
| `indent_guides` | boolean | `true` | Draw vertical guides in leading whitespace. |
| `inlay_hints` | boolean | `true` | Show type and parameter hints from the language server. |
| `semantic_tokens` | boolean | `true` | Highlight tokens using semantic tokens from the language server. |
| `git_signs` | boolean | `true` | Mark added, modified and removed lines in the gutter, see [Git signs](appearance.md#git-signs). |
| `git_sign_baseline` | `index` or `head` | `index` | What the git marks compare the saved file with: the git index or the `HEAD` commit. |
| `icons` | boolean | `true` | Use Nerd Font glyphs. `false` switches every glyph to an ASCII stand-in. |
| `clock` | boolean | `true` | Show the time in the status line. |
| `tabline` | `always`, `multiple`, `never` | `multiple` | When the tab bar is shown: always, only with two or more buffers, or never. |
| `statusline` | `powerline` or `plain` | `powerline` | Status line style. |
| `tree_width` | integer 12 to 80 | `30` | Width of the [file tree](file-tree.md) sidebar in columns. |
| `tree_hidden` | boolean | `false` | List dotfiles and files ignored by `.gitignore` in the tree. |
| `tree_follow` | boolean | `true` | The tree reveals and selects the focused buffer's file. |
| `clipboard` | boolean | `false` | Copy to the system clipboard with plain `y` as well, see [Registers](editing.md#registers). |
| `mouse` | boolean | `true` | React to mouse events, see [Mouse](mouse.md). |
| `which_key` | boolean | `true` | Show a floating popup listing available keys or registers when a prefix (`g`, `m`, `Space`, `Ctrl-w`, `]`, `[`, `"`) is pending. |

Notes:

* `fileformat` and `bom` describe the buffer, not a global preference; set them after opening the file.
* The `no` prefix form takes no value: `set nowrap false` is an error.
* The presentation options (`cursorline`, `indent_guides`, `inlay_hints`, `semantic_tokens`, `git_signs`, `git_sign_baseline`, `icons`, `clock`, `tabline`, `statusline`, `tree_*`, `mouse`, `which_key`) are described in [Appearance](appearance.md).

## Key remapping

```text
:map <mode> <lhs> <rhs>
:unmap <mode> <lhs>
```

**Modes** (the name of a key map): `normal`, `select`, `insert`, `goto`, `match`, `space`, `window`, `git`, `next`, `prev`.

* `normal` bindings apply in Normal mode and, because Select mode falls back to them, in Select mode too. A `select` binding wins over a `normal` one while in Select mode.
* `goto`, `match`, `space`, `window`, `next` and `prev` are the menus opened by `g`, `m`, `Space`, `Ctrl-w`, `]` and `[`. Their *lhs* is the single key pressed after the prefix.
* `git` is the menu opened by `Space g`. Its *lhs* is also a single key, so `map git x :w` binds `Space g x`.
* `insert` bindings apply in Insert mode.

**Left-hand side** (*lhs*):

| Form | Meaning |
|---|---|
| A single character such as `x`, `Z`, `;`, `é` | That key |
| `<C-x>` | Ctrl and x |
| `<A-x>` | Alt and x |
| `<S-x>` | Shift and x (only needed for named keys; `X` is already shift-x) |
| `<C-A-x>` and other combinations | Prefixes `C-`, `A-`, `S-` can be stacked |
| `<space>`, `<esc>`, `<cr>` or `<enter>`, `<tab>`, `<bs>` or `<backspace>`, `<del>` or `<delete>`, `<ins>` or `<insert>` | Named keys |
| `<up>` `<down>` `<left>` `<right>` `<home>` `<end>` `<pgup>` or `<pageup>` `<pgdn>` or `<pagedown>` | Navigation keys |
| `<f1>` to `<f12>` | Function keys |
| `<lt>` | The `<` character |

Names are case-insensitive. A two-key *lhs* in the `normal` or `select` mode is a shortcut for a binding in a menu: `gz` means "`z` in the goto menu", `<space>f` means "`f` in the space menu", `mm`, `<C-w>v`, `]b` and `[b` work the same way. Only the prefixes `g`, `m`, `Space`, `Ctrl-w`, `]` and `[` are accepted, and the second key must be a single key. A bad lhs reports `invalid key binding`.

**Right-hand side** (*rhs*):

* An action name from the [action list](keybindings.md#full-action-list), for example `goto_line_end`. Unknown names report `unknown action`.
* Or an ex command beginning with `:`, taken as the rest of the line, quotes included. `:map normal <C-d> :w` saves with Ctrl-d. A bound command runs as if typed at the prompt.

Binding a key that already has a binding replaces it. Examples:

```text
map normal <C-d> :w
map normal <A-j> move_down
map normal gz goto_line_end
map select <C-y> yank
map space x :tree-toggle
map space v :vs
map insert <C-e> lsp_complete
unmap normal <F2>
```

`:unmap` reports `mapping not found` when nothing was bound. To see what keys exist and what they are called, open `:?`.

Keys that the terminal cannot distinguish cannot be told apart by Novus either: for example, `Ctrl-i` and `Tab` are the same key on most terminals, and `Ctrl-[` is `Esc`. Alt combinations rely on the terminal sending an escape prefix or the kitty keyboard protocol, which Novus enables when the terminal supports it.

## Themes and the palette

```text
theme gruvbox
palette keyword #ff8800
palette nord
```

`:theme <preset>` and `:palette <preset>` both load a preset. `:palette <slot> <color>` changes one slot of the current theme, where a colour is `#RRGGBB` or `default` (the terminal's own colour). Presets: `dark`, `default`, `gruvbox`, `light`, `nord`, `terminal`. The start-up theme is `default`. All slots are listed in [Appearance](appearance.md#palette-slots).

A preset replaces the whole theme, so put `palette` overrides after the `theme` line.

## Reloading

| Command | Effect |
|---|---|
| `:config-reload` | Resets options, key bindings, theme, language and server configuration to the built-in defaults, then re-reads `languages.toml` and `rc`. Running language servers whose configuration changed are restarted. |
| `:config-errors` | Opens a location picker listing configuration errors from `languages.toml` and `rc` so `Enter` jumps to the file, line and column (`Ctrl-v` and `Ctrl-s` open it in a split). Each item starts with a severity glyph. |

The width mode override and the loaded tree-sitter grammars survive a reload.

## A complete example rc

This file sets every option once and shows the main kinds of commands. It was loaded in Novus as is; no line fails. Copy only what you need: most of the values are simply the defaults.

```text
# ~/.config/novus/rc
#
# One ex command per line. Blank lines and lines starting with # are ignored.
# Failing lines are recorded in :config-errors and the rest of the file still runs.
# There are no trailing comments: put a comment on a line of its own.

# --- editing -------------------------------------------------------------
set tabstop 4
set expandtab true
set undolimit unlimited
set auto_pairs true
set filter_jobs 4

# --- display -------------------------------------------------------------
set number true
set relativenumber false
set wrap true
set wordwrap true
set cursorline true
set indent_guides true
set inlay_hints true
set semantic_tokens true
set tabline multiple
set statusline powerline
set clock false
set icons true
set tree_width 34
set tree_hidden false
set tree_follow true
set mouse true
set which_key true

# --- completion ----------------------------------------------------------
set auto_completion true
set completion_delay 150
set completion_min_chars 2

# --- theme ---------------------------------------------------------------
theme gruvbox
palette comment #7c6f64
palette cursorline_bg #32302f
palette diag_error #fb4934

# --- keys ----------------------------------------------------------------
map normal <C-d> :w
map normal <A-j> move_down
map normal <A-k> move_up
map normal gz goto_line_end
map normal <space> prefix_space
map select <C-y> yank
map space x :tree-toggle
map space v :vs
map insert <C-e> lsp_complete
unmap normal <F2>
```
