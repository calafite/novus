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

On success the message line shows `"name" 12L, 340B saved` (`written` for `:w`). If directory sync fails after replacement, the message says the file may not survive a power loss.

How the file is written: when the target is new or a regular file with a single hard link and no extended attributes, Novus writes a temporary file (`.novus-tmp-XXXXXX`) in the same directory, copies the permissions and owner from an existing target, and flushes it before publication. New files are published only if the name is still unused. Existing files are checked again immediately before replacement; a concurrent writer can still change the file in the small interval between that check and the rename. If the directory sync fails after replacement, the save succeeds and reports that the file may not survive a power loss. Hard-linked files and files with extended attributes are rewritten in place after a synced recovery copy is made next to the file or in the persistent Novus state directory. If neither location works, saving is refused unless forced. A forced save to a write-only target keeps the existing write-only behavior when its bytes cannot be read for a recovery copy. If the in-place write fails, the error names the retained recovery copy when one was made. A symbolic link is followed: the link stays a link and its target is replaced. Nonregular targets are rejected, including on a forced save.

Conflicts: Novus remembers the file's identity, size, and modification and change times when it was read. If the file changed on disk meanwhile, saving is refused with `file changed on disk: Ctrl-S again to overwrite`; press `Ctrl-S` again to overwrite, or use `:w!`. A forced save skips the existing-file comparison, but still refuses nonregular targets. If the opened path is retargeted during an atomic save, Novus reports a conflict even when forced. A new file that finds a name occupied at publication time fails without replacing it. A file-tree move does the same when atomic no-replace rename is supported. If the file system supports neither safe no-replace operation, Novus reports `safe file publication is unsupported`; `:w!` permits the explicit forced replacement fallback for saves. Other errors include `save failed: path not found` (the directory does not exist), `not a regular file`, and `save failed: I/O error`.

After publication, Novus records metadata from the descriptor it wrote. Known limits: if another process retargets a symbolic link in the path during a forced save, the previous target can be overwritten, when the file system lacks atomic no-replace operations or the file is saved in place; another process can replace Novus's private temporary name; a write between the last write and descriptor metadata read can be accepted as the baseline; on file systems without atomic no-replace rename, a tree move can overwrite a destination created after the existence check; and a replacement after an in-place save checks the target path can go undetected.

Before a file-tree move, rename, or delete, close any affected buffer opened through a symbolic link or a path containing `..` when Novus asks. This prevents the operation from changing what that buffer points to.

Case-only tree renames of a file with multiple hard links are refused when the destination already exists. This prevents reporting a successful move when both names are separate links on a case-sensitive file system.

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
