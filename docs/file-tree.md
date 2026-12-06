# File tree

A sidebar on the left that shows the directory tree of the working directory. All keys are in [Key bindings](keybindings.md#file-tree).

## Opening and focus

| Key / command | Effect |
|---|---|
| `Space e` | Show the tree, or move focus between the tree and the editor |
| `:tree [dir]` | Show the tree and focus it; with *dir*, root it there (`directory not found`, `not a directory`) |
| `:tree-toggle` | Show or hide it |
| `:tree-focus` | Show and focus it |
| `:tree-refresh` | Rescan the disk |

The root is the directory Novus was started in. The width is the `tree_width` option (default 30, range 12 to 80). On a terminal that is too narrow the tree does not open: `terminal too narrow for the file tree`. While the tree has focus its status row shows ` TREE  a r d R`.

## Using it

Move with `j`/`k` (or arrows), `gg` and `G`. `l` or `Right` opens a file (focus returns to the editor) and expands a directory; `Enter` opens a file or toggles a directory; `h` or `Left` collapses a directory or goes to its parent. `Esc` or `Space e` returns to the editor. `a` adds a file (end the name with `/` for a directory), `r` renames or moves, `d` deletes after `delete <name>? [y/N]:`, and `R` refreshes. The prompts are `add:` and `rename to:`.

Adding, renaming and deleting refuse files that are open with unsaved changes. Messages include `name unchanged`, `delete cancelled` and `cannot move a directory into itself`.

## What is listed

* Directories first, then files, sorted without regard to case; digit runs compare as numbers (`a2` before `a10`).
* `.git` is always hidden.
* Dotfiles, and files excluded by `.gitignore`, are hidden unless `set tree_hidden` is on. Each directory's own `.gitignore` applies below it.
* At most 65536 entries and 64 levels; beyond that `the tree is too large or too deep to expand`.

## Following the current file

With `tree_follow` on (the default), switching buffers reveals and selects that file in the tree. Turn it off with `set notree_follow`.

## Mouse

Click a row to select and activate it; the wheel scrolls three rows. See [Mouse](mouse.md).
