# Files and buffers

Contents: [Opening](#opening-files) | [Saving](#saving) | [Buffers](#buffers) | [Splits](#splits) | [Line endings and encoding](#line-endings-bom-and-encoding) | [Regular expressions](#regular-expressions) | [Scratch buffers](#scratch-buffers)

## Opening files

Files named on the command line each get a buffer; the first one is shown. Inside the editor:

| Way | Effect |
|---|---|
| `Space f` or `:files [dir]` | Fuzzy file picker (see below) |
| `Space b` or `:buffers` | Buffer picker |
| `:e <path>` | Open a file (opening a name that does not exist starts a new file: `"x" [New]`) |
| `Space e` | The [file tree](file-tree.md) |

The file picker lists files under the working directory (or the given directory), up to 32 levels deep and 65536 files. It skips `.git`, `.cache`, symlinked directories and entries excluded by `.gitignore` files (each directory's `.gitignore` applies below it). Matching is fuzzy; a query with an uppercase letter is case-sensitive, otherwise case is ignored. The title shows `Files (shown/total)`.

Opening a file that is already open switches to that buffer. Bytes that are not valid UTF-8 are kept as they are and written back unchanged.

## Saving

| Key / command | Effect |
|---|---|
| `Ctrl-s` | Save the buffer in Normal, Select and Insert modes. After `Ctrl-w`, it splits the window horizontally. |
| `:w`, `:w <path>` | Save, or save under a new name |
| `:wa` | Save all modified buffers |
| `:wq`, `:x` | Save and close the window |

On success the message line shows `"name" 12L, 340B saved` (`written` for `:w`).

How the file is written: when the target is new or a regular file with a single hard link and no extended attributes, Novus writes a temporary file (`.novus-tmp-XXXXXX`) in the same directory, copies the permissions and owner from an existing target, flushes it, and renames it over the target. A new file keeps the temporary file's metadata. Novus attempts to sync the directory but currently does not report a sync failure, so durability after a crash is not guaranteed. Hard-linked files and files with extended attributes are rewritten in place. For an existing file, Novus also falls back to an in-place write if temporary file creation fails because of permissions or a read-only filesystem, or ownership cannot be preserved on the temporary file. Other temporary-file errors stop the save. An interrupted or failed in-place write can leave a partial file. A symbolic link is followed: the link stays a link and its target is replaced. A target found to be nonregular at the initial check is rejected, including on a forced save.

Conflicts: Novus remembers the file's state when it was read. If the file changed on disk meanwhile, saving is refused with `file changed on disk: Ctrl-S again to overwrite`; press `Ctrl-s` again, or use `:w!`, to overwrite. The check and the write are separate, so another program can still change or create the target after the check and have its changes overwritten. Other errors include `save failed: path not found` (the directory does not exist) and `save failed: I/O error`.

If the language has `format_on_save`, `:w` formats first ([Languages](languages.md#formatting)).

## Buffers

A buffer is an open file (or scratch text). Windows show buffers; closing a window does not close its buffer.

| Key / command | Effect |
|---|---|
| `Space b`, `:ls` | Pick a buffer |
| `:bn`, `:bp`, `]b`, `[b` | Next, previous |
| `:b <n or name>` | Go to a buffer by number or by part of its name |
| `:bd`, `:bd!` | Close the buffer (`!` discards changes) |
| `:e!` | Reload the current file, discarding changes |

The tab bar shows the buffers (see [Appearance](appearance.md#tab-bar)); a dot marks modified ones. Closing a modified buffer says `unsaved changes: use :bd! to force`; reloading says `unsaved changes: use :e! to reload`.

## Splits

`:vs [path]` and `:sp [path]` (or `Ctrl-w v`, `Ctrl-w s`) divide the window; `Ctrl-w h/j/k/l` move between windows; `Ctrl-w q` closes one; `:only` keeps one. Each window has its own selections and scroll position, and windows can show the same buffer. Drag a border with the mouse to resize ([Mouse](mouse.md)). See [Key bindings](keybindings.md#window-menu-ctrl-w).

## Line endings, BOM and encoding

Text is UTF-8. When a file is read:

* a UTF-8 byte order mark is detected, removed from the text and written back on save;
* the line ending is detected: CRLF if there are more CRLF than bare LF endings (a tie follows the first line), otherwise LF. Inside the editor the text always uses LF, and the original ending is restored on save.

Change either for the focused buffer with `:set fileformat unix|dos` (alias `ff`) and `:set bom` / `:set nobom`. The status line shows `CRLF` and `BOM` when they apply. Other encodings (UTF-16, Latin-1) are not converted; such files show their raw bytes.

## Regular expressions

Used by `/`, `?`, `s`, `S`, `K`, `Alt-K` and `:s`.

| Syntax | Meaning |
|---|---|
| `a` `\.` | A literal; backslash makes a metacharacter literal |
| `.` | Any character except a line break |
| `[abc]` `[a-z]` `[^abc]` | Character class, range, negation |
| `\d` `\w` `\s` and `\D` `\W` `\S` | Digit, word character, whitespace and their opposites (also inside classes) |
| `\n` `\t` `\r` `\f` `\v` `\xHH` | Line feed, tab, carriage return, form feed, vertical tab, a byte by hex |
| `^` `$` | Start and end of a line |
| `\b` `\B` | Word boundary, not a word boundary |
| `*` `+` `?` | Zero or more, one or more, optional |
| `{n}` `{n,}` `{n,m}` | Counted repeats (up to 1000) |
| `*?` `+?` `??` `{n,m}?` | Lazy versions |
| `a\|b` | Alternation |
| `( )` | Capture group (up to 9) |
| `(?: )` | Non-capturing group |

Matching is leftmost-first like Perl, and case-sensitive. Not supported: back-references, lookahead and lookbehind, `(?i)` and other flags, Unicode classes. Limits: pattern 64 KiB, nesting depth 64. A bad pattern reports `invalid pattern: <reason> (at byte N)`, for example `unsupported group syntax`.

## Scratch buffers

`:enew` opens an empty buffer with no file name. `:lsp-info` and `:messages` show their output in scratch buffers too. Give one a name with `:w <path>` to keep its text.
