# Appearance

Contents: [Options](#display-options) | [Status line](#status-line) | [Tab bar](#tab-bar) | [Gutter and text](#gutter-and-text) | [Themes](#themes) | [Palette slots](#palette-slots) | [Plain terminals](#plain-terminals)

## Display options

All are set with `:set` ([Configuration](configuration.md#options)).

| Option | Default | Effect |
|---|---|---|
| `number` | on | Line number column |
| `relativenumber` | on | Numbers relative to the cursor line; the cursor line shows its absolute number |
| `cursorline` | on | Highlight the cursor's line |
| `indent_guides` | on | Vertical guides in leading whitespace |
| `inlay_hints` | on | Language server hints, dimmed |
| `semantic_tokens` | on | Language server semantic token highlighting |
| `wrap`, `wordwrap` | on, on | Soft wrapping, breaking at word boundaries |
| `icons` | on | Nerd Font glyphs; off uses ASCII |
| `clock` | on | Time in the status line |
| `which_key` | on | Floating popup for pending prefix keys and registers |
| `git_signs` | on | Gutter marks for lines added, modified or removed against the selected Git baseline ([Git signs](#git-signs)) |
| `tabline` | `multiple` | `always`, `multiple` (only with two or more buffers), `never` |
| `statusline` | `powerline` | `powerline` or `plain` |
| `tree_width` | 30 | File tree width, 12 to 80 |
| `width_mode` | auto | `unicode` or `legacy`, how wide emoji and wide characters count |

The default look uses Nerd Font glyphs (powerline separators and file icons). Without such a font, use `set noicons` and `set statusline plain`.

## Status line

Each window has a status row. The focused one is highlighted. The powerline style shows, left to right:

```text
 NORMAL   branch  2   path > symbol   message          lang  1  50%  12:5  09:05
```

* the mode block (`NORMAL`, `INSERT`, `SELECT`, `COMMAND`; the plain style abbreviates them, for example `NOR`), coloured per mode;
* the git branch (read from `.git/HEAD`; a detached head shows 7 characters of the commit; worktrees work);
* error and warning counts;
* the file path (`[+]` when modified) and the symbol breadcrumb from the language server;
* the message line text (errors in red) or the pending keys, using the room that is left, at most half the row;
* the language, the number of selections, the scroll percentage, `line:col`, the clock, and `CRLF` / `BOM` when the file has them.

On a narrow window segments are dropped from least to most important, in this order: clock, scroll percentage, breadcrumb symbol, language, selection count, git branch, diagnostics, path, and last the encoding marker. The mode block and `line:col` always stay.

`set statusline plain` gives a single-colour row without separators:

```text
 NOR a.txt | 1:1 | 1 sel |
```

## Tab bar

One tab per buffer: icon, name (at most 24 cells, shortened with an ellipsis), diagnostic count, a dot when modified, and a close mark. The row scrolls to keep the active tab visible and shows `‹` and `›` at the edges when tabs are hidden. With `set tabline multiple` (default) it appears only when two or more buffers are open.

## Gutter and text

The gutter shows line numbers, and a letter for the worst diagnostic on a line (`E` for errors). Wrapped lines continue on screen rows without a number. Selections are drawn with the selection colours; the primary cursor and the other cursors have separate colours. Highlighting colours come from the language ([Languages](languages.md)) and, when enabled, semantic tokens from a language server.

## Git signs

For a file inside a git repository the gutter marks lines that differ from the selected baseline: `+` for added lines, `~` for modified lines and `_` on the line above a deletion. The default is `index`, which compares the saved file with the git index. Use `:set git_sign_baseline head` to compare the saved file with `HEAD`, including the net effect of staged and unstaged changes together; use `:set git_sign_baseline index` to return to the default. These are alternative coordinate spaces, so the gutter shows one baseline at a time rather than mixing staged and unstaged hunks. If the repository has no `HEAD` commit, the head baseline shows no signs until a commit exists. The marks come from `git diff -U0` run in the background after the file is opened, saved or its window regains focus, so typing is never blocked. They show the saved file, so unsaved edits appear after the next save. Outside a repository, or when `git` is not installed, nothing is drawn and no error is shown.

A diagnostic on the same line takes the gutter instead. The colours are the `git_add`, `git_change` and `git_delete` slots (by default the diff colours of each theme). `set nogit_signs` turns the marks off. Use `]g` and `[g` to jump between changed hunks ([Keybindings](keybindings.md)).

## Themes

| Command | Effect |
|---|---|
| `:theme <preset>` | Load a preset |
| `:palette <preset>` | The same |
| `:palette <slot> <#RRGGBB or default>` | Change one slot |

Presets: `dark`, `default`, `gruvbox`, `light`, `nord`, `terminal`. `default` is used at start-up. A preset replaces the whole theme, so put single-slot changes after it in `rc`:

```text
theme nord
palette keyword #ff8800
palette cursorline_bg default
```

`default` as a colour means the terminal's default colour. Errors: `unknown theme preset`, `unknown palette slot`, `invalid color (expected #RRGGBB or default)`.

## Palette slots

Slots with two names are aliases.

| Group | Slots |
|---|---|
| Base | `bg`, `fg`, `cursorline_bg`, `indent_guide` |
| Gutter | `gutter_fg`, `gutter_bg`, `gutter_active_fg` |
| Selections | `sel_primary` (`selection_bg`), `selection_fg`, `sel_secondary` (`secondary_selection_bg`), `secondary_selection_fg` |
| Cursors | `cursor` (`cursor_bg`), `cursor_fg`, `cursor_secondary` (`secondary_cursor_bg`), `secondary_cursor_fg` |
| Windows | `border` (`border_fg`), `border_bg` |
| Command line | `command_fg`, `command_bg`, `message_error` |
| Status line | `status_fg` and `status_bg` (focused and unfocused together), `status_focused_fg`, `status_focused_bg`, `status_unfocused_fg`, `status_unfocused_bg`, `status_mid_fg`, `status_mid_bg`, `status_git`, `status_symbol`, `status_clock_fg`, `status_clock_bg`, `mode_normal`, `mode_insert`, `mode_select`, `mode_command`, `mode_fg` |
| Tab bar | `tabline_bg`, `tabline_fg`, `tab_active_fg`, `tab_active_bg`, `tab_inactive_fg`, `tab_inactive_bg`, `tab_modified`, `tab_close` |
| Picker | `picker_fg`, `picker_bg`, `picker_border_fg`, `picker_sel_fg`, `picker_sel_bg`, `picker_match_fg` |
| Syntax | `keyword`, `type`, `function`, `string`, `number`, `comment`, `operator`, `constant`, `variable`, `property`, `heading`, `emphasis`, `strong`, `link`, `code` |
| Diff | `diff_add`, `diff_del`, `diff_hunk`, `diff_header` |
| Git signs | `git_add`, `git_change`, `git_delete` |
| Diagnostics | `diag_error`, `diag_warning`, `diag_info`, `diag_hint` |
| Inlay hints | `inlay_hint_fg` is the fallback foreground; `inlay_hint_bg` and italic styling apply to all. Type labels use `type`, parameter labels use `variable` |
| File tree | `tree_bg`, `tree_fg`, `tree_dir_fg`, `tree_file_fg`, `tree_selected_bg`, `tree_selected_fg`, `tree_open_fg`, `tree_current_fg`, `tree_modified_fg`, `tree_error_fg`, `tree_warning_fg`, `tree_guide_fg` |

## Plain terminals

For a terminal without a Nerd Font or powerline glyphs:

```text
set noicons
set statusline plain
```

If emoji or wide characters misalign the layout, try `set width_mode legacy`. By default Novus asks the terminal; setting the option turns that off.
