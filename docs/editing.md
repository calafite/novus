# Editing

Novus is a modal editor in the Helix tradition: you select first, then act. A motion makes a selection and an operator such as `d` or `c` acts on whatever is selected. Everything works on many selections at once.

All keys are listed in [Key bindings](keybindings.md). This page explains how they behave.

Contents: [Modes](#modes) | [Selections](#selections) | [Counts](#counts) | [Motions](#motions) | [Text objects and surround](#text-objects-and-surround) | [Multiple selections](#multiple-selections) | [Changing text](#changing-text) | [Registers](#registers) | [Undo and redo](#undo-and-redo) | [Insert mode](#insert-mode) | [Auto-pairs](#auto-pairs) | [Search and replace](#search-and-replace) | [Shell filters](#shell-filters) | [Jump list](#jump-list)

## Modes

The mode is shown at the left of the status line.

| Mode | Shown as | Enter with | Leave with |
|---|---|---|---|
| Normal | `NORMAL` | start-up, `Esc` from the other modes | |
| Select | `SELECT` | `v` | `v` or `Esc` |
| Insert | `INSERT` | `i` `a` `I` `A` `o` `O` `c` | `Esc` |
| Command | `COMMAND` | `:` `/` `?` `s` `S` `K` `Alt-K` `\|` `!` `Alt-!` | `Enter` or `Esc` |
| Picker | `NORMAL` (the picker overlay is drawn on top) | `Space f`, `Space b`, `Space d`, `:?` | `Enter` or `Esc` |

Prefix menus are not modes of their own: after `g`, `m`, `Space`, `Ctrl-w`, `"`, `f`, `t`, `F`, `T`, `r`, `mi`, `ma`, `ms`, `md` or `mr` the editor waits for the next key (the pending keys are shown in the status line). `Esc` cancels a pending key.

## Selections

A selection is a range of text with an anchor (the end that stays put) and a head (the end the motions move). The cursor is the one-character cell at the head. A selection is never empty in Normal mode: a plain cursor is a selection one character wide.

* In **Normal** mode a motion replaces each selection: `h` `j` `k` `l` select a single character, `w` selects the span the motion crossed, `x` selects the whole line.
* In **Select** mode (`v`, "sticky extend") the anchor stays where it is and every motion moves only the head, so selections grow. `v` or `Esc` returns to Normal mode.
* `;` collapses each selection to its cursor. `Alt-;` flips anchor and head so you can extend from the other end. `,` keeps only the primary selection and drops the others.

Selections that overlap are merged into one. Selections that only touch stay separate. After an edit, selections that end up at the same position (for example two cursors left by deleting two adjacent matches) are merged, so the selection count can drop.

## Counts

Digits typed in Normal or Select mode set a count for the next command. `0` is only part of a count after another digit. The count caps at 100000.

| Example | Effect |
|---|---|
| `3j` | Move down three lines |
| `5w` | Select across five words |
| `12gg` | Go to line 12 |
| `2u` | Undo two changes |
| `2mi(` | Select the second enclosing `( )` pair |
| `3>` | Indent by three levels |
| `3PageDown` | Move by three pages |

## Motions

| Keys | Selects / moves |
|---|---|
| `h` `j` `k` `l`, arrows | One character left, down, up, right. `j` and `k` remember the column. |
| `w` `e` `b` | To the next word start, next word end, previous word start. Words are runs of letters, digits and underscore, or runs of punctuation. |
| `W` `E` `B` | The same, with WORDs (runs of anything that is not whitespace). |
| `f`*c* `t`*c* | Forward to (`f`, inclusive) or up to (`t`, exclusive) the next typed character *c*. |
| `F`*c* `T`*c* | The same, backward. |
| `x` | The current line. Pressing `x` again extends down by another line. |
| `%` | The whole buffer. |
| `gg` | First line (or line *N* with a count). `ge` last line. |
| `gh` `gl` `gs` | Start of line, end of line, first non-blank character. |
| `gj` `gk` | Down and up by one visual row of a wrapped line. |
| `Home` `End` | Start and end of the line. |
| `PageUp` `PageDown` | Up and down by a page. |
| `mm` | Jump to the matching bracket. |
| `n` `N` `*` | Next search match, previous, search for the selection. |
| `]f` `[f` | Next and previous function ([tree-sitter](#syntax-tree-selections)). |
| `]c` `[c` | Next and previous class or type (tree-sitter). |
| `Ctrl-o` `Ctrl-i` | Back and forward in the [jump list](#jump-list). |

Typing `f` or `t` waits for one more key; `Enter` and `Tab` can be given as the target character.

## Text objects and surround

Press `m` and then one of these.

| Keys | Effect |
|---|---|
| `mi`*obj* | Select inside the text object *obj* |
| `ma`*obj* | Select around it (including the delimiters) |
| `ms`*c* | Surround every selection with the pair for *c* |
| `md`*c* | Delete the nearest surrounding pair of *c* |
| `mr`*old* *new* | Replace the surrounding pair *old* with the pair *new* |
| `mm` | Jump to the matching bracket |

Text object characters:

| Character | Object |
|---|---|
| `w` | word |
| `W` | WORD |
| `p` | paragraph |
| `(` `)` or `b` | parentheses |
| `[` `]` | square brackets |
| `{` `}` or `B` | braces |
| `<` `>` | angle brackets |
| `"` `'` `` ` `` | quotes (same character opens and closes) |
| `f` | function ([tree-sitter](#syntax-tree-selections)) |
| `c` | class or type (tree-sitter) |
| `a` | parameter (tree-sitter) |

A count selects that many levels out: `2mi(` selects inside the second enclosing pair. The search for a pair looks at most 1 MiB away. Surround accepts the same bracket and quote characters (ASCII only); anything else reports `surround needs an ASCII bracket or quote`. Failures report `unknown text object` or `no surrounding pair`.

Example: with the cursor on `two` in `f(one, two)`, `mi(` selects `one, two`; `ma(` selects `(one, two)`; `ms"` wraps the current selection in double quotes.

### Syntax tree selections

With a [tree-sitter grammar](languages.md) loaded for the buffer, selections can follow the structure of the code:

| Keys | Effect |
|---|---|
| `Alt-o` | Grow the primary selection to the enclosing syntax node. Repeat to keep growing. |
| `Alt-i` | Shrink back to the previous selection, or to the first inner node when there is none. |
| `mif` `mic` `mia` | Select inside the function, class or type, or parameter. |
| `maf` `mac` `maa` | Select all of it. |
| `]f` `[f` `]c` `[c` | Go to the next or previous function, or class or type. |

These need a grammar: with only a built-in lexer they do nothing and show no message. Counts do not apply to the `f`, `c` and `a` objects.

## Multiple selections

Novus keeps a list of selections, one of which is the primary one (the status line shows how many there are). Most commands act on every selection. Ways to get several selections:

| Keys | Effect |
|---|---|
| `C` | Copy the selection to the next line (a new cursor below). `Alt-C` copies upward. |
| `s` | Prompt for a regex and select every match inside the current selections. |
| `S` | Prompt for a regex and split the selections around its matches. |
| `K` | Keep only the selections that contain a match. |
| `Alt-K` | Remove the selections that contain a match. |
| Alt-click | Add a cursor at the mouse position (see [Mouse](mouse.md)). |

The prompts for `s`, `S`, `K`, `Alt-K` preview as you type; `Esc` restores the selections you started with and `Enter` confirms. If the result would leave no selection it is discarded (`no matches`, or `all selections match` for `Alt-K`).

A typical use: `%` to select everything, `s` then `TODO` to select every TODO, `c` to change them all at once.

## Changing text

| Keys | Effect |
|---|---|
| `d` | Delete the selections (the text goes to the register). |
| `c` | Delete the selections and enter Insert mode. |
| `y` | Yank. The message line says `yanked 1 selection` or `yanked selections`. |
| `p` `P` | Paste after or before each selection. |
| `r`*c* | Replace every character of each selection with *c* (line breaks are kept). |
| `>` `<` | Indent or dedent the lines the selections touch. |
| `i` `a` | Insert before or after the selection. |
| `I` `A` | Insert at the start or end of the line. |
| `o` `O` | Open a new line below or above. |

Indentation uses the `tabstop` and `expandtab` options (or the language's `indent` setting, see [Languages](languages.md)).

## Registers

Press `"` and then a register name before a yank, delete or paste to use that register. For example `"a` `y` yanks the selection into register `a`, and `"a` `p` pastes it.

| Register | Meaning |
|---|---|
| `"` | The default register (also what `""` selects) |
| `a` to `z` | Named registers |
| `+` | System clipboard. Yanking sends the text to the terminal with the OSC 52 escape sequence, so it needs a terminal that supports it. Novus cannot read the clipboard back: pasting from `+` pastes the last text yanked inside Novus. |
| `/` | The last search pattern |

With `set clipboard`, plain `y` copies to the system clipboard too. Deleting and changing text do not.

In tmux, `set -s set-clipboard on` is needed: the default, `external`, silently drops copies from programs inside tmux. To paste from other programs, use your terminal's paste key, often `Ctrl-Shift-v`.

Other names report `invalid register`. Pasting from an empty register says `register is empty`.

With several selections each selection yanks its own text. Pasting pairs them one to one when the register holds as many values as there are selections; otherwise every selection receives the first value. A yanked value that ends in a line break is pasted as whole lines (below the line with `p`, above with `P`).

`d` and `c` write the register as well, so `d` then `p` moves text.

## Undo and redo

`u` undoes and `U` redoes. A count repeats (`3u`). The history is a branching tree kept in memory for the session; the `undolimit` option caps how many changes are kept ([Configuration](configuration.md#options)). After an undo the selections are restored to where they were. At the ends of the history the message line says `already at oldest change` or `already at newest change`; otherwise it says `undo` or `redo`.

One command is one undo step, including commands that change many selections. An Insert-mode session is one undo step: it is closed by `Esc`, by moving the cursor with an arrow key, by saving, and after one second without typing.

Novus has no dot-repeat command.

## Insert mode

Typing inserts text at every cursor. The keys are listed in [Key bindings](keybindings.md#insert-mode). Notes:

* `Enter` inserts a line break and does not copy the previous line's indentation (except between a bracket pair, see below). Use `>` to indent afterwards.
* `Tab` inserts spaces up to the next tab stop when `expandtab` is on (the default), otherwise a tab character.
* `Backspace` deletes one character, or both halves of an empty auto-pair.
* The completion popup opens by itself while you type, see [Completion](completion.md).
* `Ctrl-s` saves without leaving Insert mode.
* Bracketed paste inserts the text exactly as given. Auto-pairs and completion are bypassed.

`i` keeps each selection selected and inserts in front of it, so typed text never replaces the selection. `a` inserts after it. `c` first deletes the selection.

## Auto-pairs

With `auto_pairs` on (the default) Insert mode balances brackets and quotes. The pair list is `()` `[]` `{}` `""` `''` and `` `` ``, unless the language replaces it with its own `auto_pairs` table ([Languages](languages.md#schema)). Everything below happens at every cursor and inside the current undo step.

| You type | Situation | Result |
|---|---|---|
| An opener `(` `[` `{` | always | Both characters are inserted, cursor between them |
| A quote `"` `'` `` ` `` | next character is end of line, whitespace, or a closer, **and** the previous character is not a word character | Both quotes are inserted, cursor between them |
| A quote | otherwise (for example `don` then `'`) | A single quote |
| A closer `)` `]` `}` or a closing quote | the next character is the same closer | The closer is skipped over, nothing is inserted |
| `Enter` | cursor between `(` `)`, `[` `]` or `{` `}` | Three lines: the opener's line, an indented blank line with the cursor, and the closer on its own line at the original indentation |
| `Backspace` | cursor between an opener and its closer, nothing inside | Both characters are deleted |
| An opener | you entered Insert mode from Select mode and every selection is non-empty | Every selection is surrounded by the pair instead of replaced |

Notes:

* Only ASCII characters take part. Pasted text never does.
* The blank line created by `Enter` uses one indent unit (spaces when `expandtab` is on, otherwise a tab).
* Quotes do not trigger the three-line `Enter` expansion.
* `set noauto_pairs` turns all of it off, and `Enter` inserts a plain line break.

## Search and replace

`/` and `?` prompt for a regular expression and search forward or backward from the selection; the match is selected and previewed as you type. `n` and `N` repeat in the same or the opposite direction, `*` searches for the primary selection's text (regex special characters are escaped; it reports `no selection to search for` when the selection is empty, so select a word first with `miw`). A search that wraps around says `search wrapped`; no hit says `no match`; a bad pattern says `invalid pattern: <reason> (at byte N)`.

Searching is case sensitive. There is no flag to change that and no `(?i)`.

The full syntax is in [Files and buffers](files-and-buffers.md#regular-expressions). `:s/pattern/replacement/[g]` substitutes inside the current selections, so select first (`%` for the whole buffer):

```text
%
:s/foo/bar/g
```

The status line then reports `N substitutions` (or `1 substitution`). Without `g` only the first match inside each selection is replaced. In the replacement, `$0` is the whole match, `$1` to `$9` are capture groups, `$$` is a literal dollar sign, and `\n`, `\t` and `\\` are a line break, a tab and a backslash. A different delimiter works too: `:s#/usr#/opt#g`.

Long searches and substitutions run in small steps so the editor stays responsive; `Ctrl-c` cancels one.

## Shell filters

| Keys | Prompt | Effect |
|---|---|---|
| `\|` | `pipe:` | Send each selection to `sh -c <command>` and replace it with the output |
| `!` | `insert-output:` | Run the command once per selection and insert its output before the selection |
| `Alt-!` | `append-output:` | The same, inserting after the selection |

Each selection is processed by its own process (up to `filter_jobs` at a time). If any process exits with a non-zero status the whole batch is discarded and the first line of its error output is shown (`filter failed (exit 1): ...`). The result is applied as a single undo step. Only one filter runs at a time; `Ctrl-c` cancels it. The ex commands `:pipe`, `:insert-output` and `:append-output` do the same from the command line.

Example: select a paragraph and press `|`, then type `sort -u`.

## Jump list

Jumps made by the goto commands and by language server navigation are recorded. `Ctrl-o` goes back, `Ctrl-i` (or `Tab`) goes forward. At the ends the message line says `no older jump` or `no newer jump`.
