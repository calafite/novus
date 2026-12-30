# Completion

Insert mode offers candidates in a popup of up to 10 rows. Controls: [Key bindings](keybindings.md#completion-popup).

## Sources

| Source | Offers | When |
|---|---|---|
| Snippets | [Snippets](plugins.md#snippets) defined for the buffer's language, listed first | Typing `@` at a word boundary, followed by the beginning of a name |
| Language server | Whatever the server returns, with kind and detail | Typing a word, or a trigger character the server declares (immediately) |
| Path | Files and directories | The word under the cursor contains a `/` and does not begin with `//`. Relative paths resolve against the buffer's directory, then the working directory; `~/` is the home directory. Names starting with `.` are listed only when you have typed the dot. The popup opens right after typing `/`. |
| Words | Words from all open buffers | Always available, at most 4096 candidates |

Candidates are filtered by what you have typed; accepting one replaces the typed prefix.

## Snippets

Type `@` and the beginning of a name. The popup opens as soon as you type `@` when `auto_completion` is on and a snippet is available; with it off, open the popup manually. Snippets rank above other candidates.

`Tab` accepts the selected snippet and a double-click does too; a single click only selects. `Enter` does not accept a snippet: it closes the popup and inserts a newline, so that typing a Ruby variable such as `@header` and pressing `Enter` never expands `@headers`. One undo removes the whole expansion, at every cursor.

## Opening

* Automatically (`auto_completion`, default on): after you pause for `completion_delay` milliseconds (150) with at least `completion_min_chars` (2) characters typed. A `/` in a path opens it at once.
* On a trigger character: when the language server declares the character you type, the popup opens at once, even with `auto_completion` off.
* Manually: `Ctrl-x` or `Ctrl-Space`.
* `Esc` closes the popup without leaving Insert mode. Click an entry to select it and double-click to accept ([Mouse](mouse.md)).

```text
set auto_completion false
set completion_delay 300
set completion_min_chars 3
```

## The command line

The `:` prompt completes too, with `Tab` and `Shift-Tab`. It knows:

* command names and, per command, their arguments: option names and values for `:set`, key map modes and action names for `:map`, palette slots and presets, theme presets, language names, buffers for `:b`/`:bd`, and the `ext`, `name` and `shebang` words of `:language`;
* file paths wherever a path is expected (`:e`, `:w`, `:files`, `:tree`, `:grammar`, `:highlights`).

A popup above the prompt lists the candidates; `Ctrl-n` and `Ctrl-p` move the highlight, `Enter` accepts it.
