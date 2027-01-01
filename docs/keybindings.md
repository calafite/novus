# Key bindings

Every default binding of Novus, grouped by mode or menu. The tables are taken from the keymap table in `src/editor/src/keymap.c`; the **action** column is the name you use with `:map` (see [Configuration](configuration.md#key-remapping)).

Inside the editor, `:?` opens the same information as a searchable list: every key binding with its action and a one-line description, every ex command, and the file tree keys. Typing narrows the list and `Enter` runs the selected action or command (commands that need arguments are placed in the `:` prompt instead).

Notation: `Ctrl-x` is Control plus x, `Alt-x` is Alt (Meta) plus x, `Space` is the space bar. Digits typed in Normal or Select mode are a [count](editing.md#counts) and are not bindings.

Contents: [Normal](#normal-mode) | [Goto](#goto-menu-g) | [Match](#match-menu-m) | [Space](#space-menu) | [Git](#git-menu-space-g) | [Window](#window-menu-ctrl-w) | [Next](#next-menu) | [Prev](#prev-menu) | [Insert](#insert-mode) | [Completion popup](#completion-popup) | [Hover popup](#hover-popup) | [Command line](#command-line-and-prompts) | [Picker](#picker) | [File tree](#file-tree)

## Normal mode

Select mode (toggled with `v`) uses the same bindings: Novus looks a key up in the `select` keymap first and falls back to the `normal` keymap. No `select`-specific bindings exist by default. What changes in Select mode is the behavior of motions, which extend the selection instead of replacing it (see [Editing](editing.md#selections)).

### Movement

| Key | Action | Description |
|---|---|---|
| `h`, `Left` | `move_left` | Move each cursor one grapheme left |
| `l`, `Right` | `move_right` | Move each cursor one grapheme right |
| `k`, `Up` | `move_up` | Move each cursor one line up |
| `j`, `Down` | `move_down` | Move each cursor one line down |
| `PageUp` | `page_up` | Scroll the cursor up by a page |
| `PageDown` | `page_down` | Scroll the cursor down by a page |
| `Home` | `goto_line_start` | Go to the start of the line |
| `End` | `goto_line_end` | Go to the end of the line |
| `w` | `word_next_start` | Select to the start of the next word |
| `e` | `word_next_end` | Select to the end of the next word |
| `b` | `word_prev_start` | Select back to the start of the previous word |
| `W` | `long_word_next_start` | Select to the start of the next WORD |
| `E` | `long_word_next_end` | Select to the end of the next WORD |
| `B` | `long_word_prev_start` | Select back to the start of the previous WORD |
| `f` *char* | `find_next` | Select up to and including the next typed character |
| `t` *char* | `till_next` | Select up to the next typed character |
| `F` *char* | `find_prev` | Select back to and including the previous typed character |
| `T` *char* | `till_prev` | Select back to the previous typed character |
| `x` | `select_line` | Select the whole line, extending down on repeat |
| `%` | `select_all` | Select the whole buffer |
| `Ctrl-o` | `jump_back` | Jump back in the jump list |
| `Ctrl-i`, `Tab` | `jump_forward` | Jump forward in the jump list |

### Selections

| Key | Action | Description |
|---|---|---|
| `;` | `collapse` | Collapse each selection to its cursor |
| `Alt-;` | `flip` | Swap the anchor and head of each selection |
| `,` | `keep_primary` | Keep only the primary selection |
| `C` | `copy_down` | Copy the selection to the line below |
| `Alt-C` | `copy_up` | Copy the selection to the line above |
| `v` | `toggle_select` | Toggle sticky Select mode |
| `s` | `select_regex` | Select the matches of a regex within the selection |
| `S` | `split_regex` | Split the selection on a regex |
| `K` | `keep_matching` | Keep selections that match a regex |
| `Alt-K` | `remove_matching` | Remove selections that match a regex |
| `Alt-o` | `ast_expand` | Expand selection to enclosing tree-sitter syntax node (also in Select mode) |
| `Alt-i` | `ast_shrink` | Shrink selection to previous or inner tree-sitter syntax node (also in Select mode) |

### Editing

| Key | Action | Description |
|---|---|---|
| `d` | `delete` | Delete the selection (the text is also yanked) |
| `c` | `change` | Delete the selection and enter Insert mode |
| `y` | `yank` | Copy the selection to the register |
| `p` | `paste_after` | Paste after the selection |
| `P` | `paste_before` | Paste before the selection |
| `r` *char* | `replace` | Replace each selected character with a typed one |
| `u` | `undo` | Undo the last change |
| `U` | `redo` | Redo the last undone change |
| `>` | `indent` | Indent the selected lines |
| `<` | `dedent` | Dedent the selected lines |
| `"` *reg* | `select_register` | Choose the register for the next command |
| `\|` | `pipe` | Replace the selection with a shell command's output |
| `!` | `insert_output` | Insert a shell command's output before the selection |
| `Alt-!` | `append_output` | Insert a shell command's output after the selection |

### Entering Insert mode

| Key | Action | Description |
|---|---|---|
| `i` | `insert` | Insert before the selection |
| `a` | `append` | Insert after the selection |
| `I` | `insert_line_start` | Insert at the start of the line |
| `A` | `append_line_end` | Insert at the end of the line |
| `o` | `open_below` | Open a new line below and insert |
| `O` | `open_above` | Open a new line above and insert |

### Search, files, prompts and menus

| Key | Action | Description |
|---|---|---|
| `/` | `search_forward` | Search forward |
| `?` | `search_backward` | Search backward |
| `n` | `search_next` | Go to the next search match |
| `N` | `search_prev` | Go to the previous search match |
| `*` | `search_selection` | Search for the selected text |
| `:` | `enter_command` | Open the command prompt |
| `g` | `prefix_goto` | Open the goto menu |
| `m` | `prefix_match` | Open the match menu |
| `Space` | `prefix_space` | Open the space menu |
| `Ctrl-w` | `prefix_window` | Open the window menu |
| `]` | `prefix_next` | Open the next menu |
| `[` | `prefix_prev` | Open the previous menu |
| `Ctrl-s` | `save` | Save the buffer |
| `Ctrl-q` | `quit` | Quit the editor, asking about unsaved changes |
| `F2` | `toggle_wrap` | Toggle soft wrapping in this view |
| `Ctrl-c` | `cancel` | Cancel the running search, filter or job |
| `Esc` | `escape` | Leave the current mode or cancel a pending key |

## Goto menu (`g`)

Press `g`, then one of these keys. With a count, `g g` goes to that line number (`12 g g` jumps to line 12).

| Key | Action | Description |
|---|---|---|
| `g` | `goto_line` | Go to the first line, or to line N with a count |
| `e` | `goto_last_line` | Go to the last line |
| `h` | `goto_line_start` | Go to the start of the line |
| `l` | `goto_line_end` | Go to the end of the line |
| `s` | `goto_first_nonblank` | Go to the first non-blank character of the line |
| `j` | `visual_down` | Move down by one visual row |
| `k` | `visual_up` | Move up by one visual row |
| `n` | `diag_next` | Go to the next diagnostic |
| `p` | `diag_prev` | Go to the previous diagnostic |
| `d` | `lsp_definition` | Go to the definition |
| `D` | `lsp_declaration` | Go to the declaration |
| `y` | `lsp_type_definition` | Go to the type definition |
| `r` | `lsp_references` | List the references |
| `i` | `lsp_implementation` | Go to the implementation |

The `lsp_*` entries need a running language server, see [Language servers](lsp.md).

## Match menu (`m`)

| Key | Action | Description |
|---|---|---|
| `m` | `match_bracket` | Jump to the matching bracket |
| `i` *obj* | `textobj_inside` | Select inside a text object |
| `a` *obj* | `textobj_around` | Select around a text object |
| `s` *char* | `surround_add` | Surround the selection with a pair |
| `d` *char* | `surround_delete` | Delete the surrounding pair |
| `r` *old* *new* | `surround_replace` | Replace the surrounding pair |

Text objects and surround characters are listed in [Editing](editing.md#text-objects-and-surround). With a tree-sitter grammar loaded, `maf`/`mif`, `mac`/`mic`, and `maa`/`mia` select around or inside the enclosing function, class, or parameter node.

## Space menu

| Key | Action | Description |
|---|---|---|
| `f` | `picker_files` | Open the file picker |
| `b` | `picker_buffers` | Open the buffer picker |
| `/` | `picker_grep` | Open live workspace grep |
| `d` | `picker_diagnostics` | Open the diagnostics picker |
| `e` | `tree_focus` | Show and focus the file tree, or return focus |
| `g` | `prefix_git` | Open the git hunk menu |
| `w` | `prefix_window` | Open the window menu |
| `k` | `lsp_hover` | Show hover information |
| `K` | `lsp_signature` | Show the signature help |
| `r` | `lsp_rename` | Rename the symbol |
| `a` | `lsp_code_action` | List the code actions |
| `=` | `lsp_format` | Format the buffer |

## Git menu (`Space g`)

Press `Space g`, then one of these keys.

| Key | Action | Description |
|---|---|---|
| `p` | `git_preview` | Preview the git hunk at the cursor |
| `s` | `git_stage` | Stage the git hunk at the cursor |
| `r` | `git_revert` | Revert the git hunk at the cursor |

## Window menu (`Ctrl-w`)

Reachable as `Ctrl-w` or `Space w`. Each key works plain or with Ctrl held, so `Ctrl-w Ctrl-v` and `Ctrl-w v` are the same.

| Key | Action | Description |
|---|---|---|
| `v`, `Ctrl-v` | `win_vsplit` | Split the window vertically |
| `s`, `Ctrl-s` | `win_hsplit` | Split the window horizontally |
| `h`, `Ctrl-h` | `win_left` | Focus the window to the left |
| `j`, `Ctrl-j` | `win_down` | Focus the window below |
| `k`, `Ctrl-k` | `win_up` | Focus the window above |
| `l`, `Ctrl-l` | `win_right` | Focus the window to the right |
| `w`, `Ctrl-w` | `win_next` | Focus the next window |
| `q`, `Ctrl-q` | `win_close` | Close the window |
| `o`, `Ctrl-o` | `win_only` | Close every other window |

## Next menu

Press `]`, then one of these keys.

| Key | Action | Description |
|---|---|---|
| `b` | `buffer_next` | Go to the next buffer |
| `d` | `diag_next` | Go to the next diagnostic |
| `g` | `git_hunk_next` | Go to the next changed hunk |
| `f` | `next_func` | Go to the next function (tree-sitter) |
| `c` | `next_class` | Go to the next class or type (tree-sitter) |

## Prev menu

Press `[`, then one of these keys.

| Key | Action | Description |
|---|---|---|
| `b` | `buffer_prev` | Go to the previous buffer |
| `d` | `diag_prev` | Go to the previous diagnostic |
| `g` | `git_hunk_prev` | Go to the previous changed hunk |
| `f` | `prev_func` | Go to the previous function (tree-sitter) |
| `c` | `prev_class` | Go to the previous class or type (tree-sitter) |

## Insert mode

| Key | Action | Description |
|---|---|---|
| `Esc` | `escape` | Leave Insert mode |
| `Enter` | `insert_newline` | Insert a line break (expands between a bracket pair, see [auto-pairs](editing.md#auto-pairs)) |
| `Tab` | `insert_tab` | Insert a tab or indentation |
| `Backspace` | `delete_backward` | Delete the character before the cursor (both halves of an empty pair) |
| `Delete` | `delete_forward` | Delete the character after the cursor |
| `Left`, `Right`, `Up`, `Down` | `move_left` ... | Move the cursor (closes the current undo group) |
| `Home`, `End` | `goto_line_start`, `goto_line_end` | Start or end of the line |
| `Ctrl-s` | `save` | Save the buffer |
| `Ctrl-q` | `quit` | Quit the editor, asking about unsaved changes |
| `F2` | `toggle_wrap` | Toggle soft wrapping in this view |
| `Ctrl-x`, `Ctrl-Space` | `lsp_complete` | Open the completion popup |
| `Ctrl-k` | `lsp_signature` | Show the signature help |

Any other printable key inserts itself. Pasting from the terminal (bracketed paste) inserts the text literally, without auto-pairs. Pasting outside Insert mode is ignored with the message `paste ignored outside insert mode`. So is pasting while the file tree has the keyboard, with `paste ignored in the file tree`.

## Completion popup

While the popup is open in Insert mode:

| Key | Effect |
|---|---|
| `Ctrl-n`, `Down` | Next candidate |
| `Ctrl-p`, `Up` | Previous candidate |
| `Tab`, `Enter` | Accept the selected candidate |
| `Esc` | Close the popup and stay in Insert mode |

Other keys edit the text and narrow the list. See [Completion](completion.md).

## Hover popup

After `Space k`:

| Key | Effect |
|---|---|
| `Down`, `Up` | Scroll by one line |
| `PageDown`, `Ctrl-d` | Scroll by half a page |
| `PageUp`, `Ctrl-u` | Scroll back by half a page |
| `Esc` | Close |

Any other key closes the popup and is then handled normally.

## Command line and prompts

The `:` prompt and the other single-line prompts (`/`, `?`, `s`, `S`, `K`, `Alt-K`, `|`, `!`, `Alt-!`, LSP rename, file tree add and rename) share one set of editing keys.

| Key | Effect |
|---|---|
| `Enter` | Run or confirm |
| `Esc`, `Ctrl-c` | Cancel (`Esc` first hides an open candidate popup) |
| `Backspace`, `Ctrl-h` | Delete the character before the cursor |
| `Delete` | Delete the character under the cursor |
| `Left`, `Right` | Move the cursor |
| `Home`, `Ctrl-a` | Start of the line |
| `End`, `Ctrl-e` | End of the line |
| `Ctrl-u` | Delete from the cursor back to the start |
| `Ctrl-w` | Delete the word before the cursor |
| `Up`, `Down` | Step through recent entries in command, search/regex, and filter prompts (restoring the draft when returning past the newest entry) |

Only in the `:` prompt:

| Key | Effect |
|---|---|
| `Tab` | Complete the word under the cursor, cycling through candidates |
| `Shift-Tab` | Cycle backwards |
| `Ctrl-n`, `Ctrl-p` | Move the highlight in the candidate popup |
| `Enter` | With a highlighted candidate, accept it; otherwise run the line |

Command, search/regex, and filter prompts each keep up to 32 recent entries. Search prompts preview the match while you type and restore the selections on `Esc`.

## Picker

The picker (`Space f`, `Space b`, `Space d`, `:?`, location lists) filters as you type.

| Key | Effect |
|---|---|
| Printable keys | Edit the query (fuzzy match, smart case: an uppercase letter makes it case-sensitive) |
| `Enter` | Open the selected entry |
| `Ctrl-v` | Open in a new vertical split |
| `Ctrl-s` | Open in a new horizontal split |
| `Down`, `Ctrl-n`, `Ctrl-j` | Next entry |
| `Up`, `Ctrl-p`, `Ctrl-k` | Previous entry |
| `PageDown`, `PageUp` | Move by a page |
| `Backspace`, `Ctrl-h`, `Delete` | Delete in the query |
| `Left`, `Right`, `Home`, `End`, `Ctrl-a`, `Ctrl-e` | Move in the query |
| `Ctrl-u` | Clear the query before the cursor |
| `Ctrl-w` | Delete the word before the cursor |
| `Esc`, `Ctrl-c` | Close the picker |

## File tree

Keys apply while the tree has focus (`Space e`, `:tree`). A count may precede `j`, `k`, and the arrow keys.

| Key | Effect |
|---|---|
| `j`, `Down` | Move the selection down |
| `k`, `Up` | Move the selection up |
| `l`, `Right` | Open the file, or expand the directory (on an expanded directory: enter it) |
| `Enter` | Open the file, or toggle the directory |
| `h`, `Left` | Collapse the directory, or go to its parent |
| `g g`, `Home` | First entry |
| `G`, `End` | Last entry |
| `PageDown`, `PageUp` | Move by half the tree height |
| `a` | Add a file or directory (a trailing `/` makes a directory) |
| `r` | Rename or move the selected entry |
| `d` | Delete the selected entry (asks `[y/N]`) |
| `R` | Rescan the tree |
| `:` | Open the command prompt |
| `Space e` | Return focus to the editor |
| `Esc` | Return focus to the editor |

See [File tree](file-tree.md) for details.

## Full action list

Every name accepted as the right-hand side of `:map`, in table order:

`move_left`, `move_right`, `move_up`, `move_down`, `page_up`, `page_down`, `word_next_start`, `word_next_end`, `word_prev_start`, `long_word_next_start`, `long_word_next_end`, `long_word_prev_start`, `find_next`, `till_next`, `find_prev`, `till_prev`, `select_line`, `goto_line`, `goto_last_line`, `goto_line_start`, `goto_line_end`, `goto_first_nonblank`, `visual_down`, `visual_up`, `select_all`, `collapse`, `keep_primary`, `flip`, `copy_down`, `copy_up`, `match_bracket`, `textobj_inside`, `textobj_around`, `surround_add`, `surround_delete`, `surround_replace`, `delete`, `change`, `yank`, `paste_after`, `paste_before`, `undo`, `redo`, `replace`, `indent`, `dedent`, `insert`, `append`, `insert_line_start`, `append_line_end`, `open_below`, `open_above`, `toggle_select`, `escape`, `prefix_goto`, `prefix_match`, `prefix_space`, `prefix_window`, `prefix_next`, `prefix_prev`, `prefix_git`, `buffer_next`, `buffer_prev`, `win_vsplit`, `win_hsplit`, `win_left`, `win_down`, `win_up`, `win_right`, `win_next`, `win_close`, `win_only`, `select_register`, `insert_newline`, `insert_tab`, `delete_backward`, `delete_forward`, `save`, `quit`, `toggle_wrap`, `enter_command`, `picker_files`, `picker_buffers`, `picker_grep`, `picker_diagnostics`, `diag_next`, `diag_prev`, `git_hunk_next`, `git_hunk_prev`, `git_preview`, `git_stage`, `git_revert`, `lsp_hover`, `lsp_definition`, `lsp_declaration`, `lsp_type_definition`, `lsp_references`, `lsp_implementation`, `lsp_complete`, `lsp_signature`, `lsp_format`, `lsp_rename`, `lsp_code_action`, `jump_back`, `jump_forward`, `tree_focus`, `search_forward`, `search_backward`, `search_next`, `search_prev`, `search_selection`, `select_regex`, `split_regex`, `keep_matching`, `remove_matching`, `cancel`, `pipe`, `insert_output`, `append_output`, `ast_expand`, `ast_shrink`, `next_func`, `prev_func`, `next_class`, `prev_class`.

A binding can also run an ex command: `:map normal <C-d> :w` (see [Configuration](configuration.md#key-remapping)).
