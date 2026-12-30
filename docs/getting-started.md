# Getting started

A guided first session. It assumes Novus is [built](../README.md#build). Interactive use needs a terminal; `--help` and `--version` work without one.

## 1. Open a file

```sh
novus notes.txt
```

A missing file starts empty and is created on the first save. The bottom row shows the mode (`NORMAL`), the file name, and `line:col`. Novus starts in **Normal mode**, where keys are commands, not text.

## 2. Move

| Keys | Moves |
|---|---|
| `h` `j` `k` `l` or arrows | Left, down, up, right |
| `w` `b` `e` | Word forward, back, to the end |
| `gg` `ge` | First and last line |
| `gh` `gl` | Start and end of the line |
| `12gg` | Line 12 (a number before a command is a count) |

## 3. Select, then act

Novus works on selections. Motions select; operators act on the selection.

1. Press `w`: the next word is selected.
2. Press `d`: it is deleted.
3. Press `u`: undo. `U` redoes.
4. Press `x`: the whole line is selected. `d` deletes it, `y` copies it, `p` pastes after it.

`v` toggles Select mode, where motions extend the selection instead of replacing it. `Esc` goes back to Normal.

## 4. Type text

| Key | Starts typing |
|---|---|
| `i` / `a` | Before / after the selection |
| `I` / `A` | At the start / end of the line |
| `o` / `O` | On a new line below / above |
| `c` | Replacing the selection |

Press `Esc` to return to Normal mode. In Insert mode brackets and quotes close themselves ([auto-pairs](editing.md#auto-pairs)).

## 5. Save and quit

| Keys | Effect |
|---|---|
| `Ctrl-s` | Save in Normal, Select and Insert modes. After `Ctrl-w`, it splits the window horizontally. |
| `:w` | Save |
| `Ctrl-q` or `:q` | Quit; with unsaved changes it asks first (`Ctrl-q` again, or `:q!`) |
| `:wq` | Save and quit |

## 6. Search

`/` prompts for a pattern and jumps to the first match; `n` and `N` go to the next and previous. For a search-and-replace, select a region (`%` selects everything), then run `:s/old/new/g`.

Selecting every match is the multi-cursor workflow: `%`, then `s`, type `TODO`, `Enter`. Now every TODO is selected; press `c` to change all of them at once. `,` goes back to a single selection.

## 7. Windows, files and the tree

| Keys | Effect |
|---|---|
| `Space f` | Fuzzy-find a file |
| `Space b` | Switch buffer |
| `Space e` | Toggle the file tree |
| `:vs` / `:sp` | Split the window |
| `Ctrl-w h/j/k/l` | Move between windows |

## 8. Ask for help

`:?` opens a searchable list of every key and command; type to filter, `Enter` to run. [Key bindings](keybindings.md) lists the same thing. Run `:languages` to see built-in lexers and the optional grammar catalog.

An empty launch shows a short help and quit hint. Add `set nofirst_run_hint` to
your `rc` file to hide it.

## Next steps

* Put your preferences in an `rc` file: [Configuration](configuration.md).
* Teach Novus your languages and language servers: [Languages](languages.md).
* Learn the editing model properly: [Editing](editing.md).
