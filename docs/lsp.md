# Language servers

Novus speaks the Language Server Protocol to give diagnostics, hover, navigation, completion, signature help, rename, code actions, formatting, inlay hints, semantic token highlighting and a symbol breadcrumb. It is optional at build time (`-Dlsp=enabled`, the default).

Servers are declared in [`languages.toml`](languages.md#language-servers) (or with the `:lsp` command). A working setup is, for C:

```toml
[language_server.clangd]
command = "clangd"
args = ["--background-index"]

[[language]]
name = "c"
extensions = ["c", "h"]
roots = ["compile_commands.json", ".git"]
language_servers = ["clangd"]
```

## Lifecycle

* A server starts when a buffer with a file name (an absolute path) of a configured language is opened. There is one server per language and project root, up to 8 at once (`lsp: too many running servers`).
* The root is the nearest parent directory holding one of the language's `roots` markers, else the nearest `.git`, else the file's directory.
* Start-up gets 60 seconds to finish the handshake. A crashed server is restarted after 2 seconds, at most 3 times. Quitting Novus asks servers to shut down and waits up to 1.5 seconds.
* Buffers up to 64 MiB are synchronised; a bigger one says `lsp: buffer too large to sync (over 64 MiB)`.
* Novus negotiates the position encoding with each server (`:lsp-info` shows it) and talks to all servers from a single thread, so a slow server never blocks typing, but its answers arrive when they arrive.

Commands:

| Command | Effect |
|---|---|
| `:lsp-info` | Scratch buffer: capability status for the originally focused named document, configured servers, running state, root, command, encoding, pending requests and the last 16 KiB of the server's standard error |
| `:lsp-restart [lang]` | Restart |
| `:lsp-stop [lang]` | Stop |

Start with `:lsp-info` whenever something does not work. Its capability section is a snapshot of the focused named document before the report scratch buffer opens. It distinguishes a missing configured server, a server that is not attached or still starting, and negotiated hover and inlay-hint support. It also reports when inlay display is disabled. Negotiated inlay support does not mean every individual hint has tooltip or location metadata. For a buffer's server connection, the report shows the one server Novus attached to that document; it does not predict results from other servers or select among multiple servers.

## Features and keys

| Feature | Key | Notes |
|---|---|---|
| Diagnostics | gutter and text marks; `Space d` list; `gn`, `]d` next; `gp`, `[d` previous | The status line shows a count (click it to open the list). Messages: `no diagnostics`. |
| Hover | `Space k` | Scroll with arrows and page keys; `Esc` closes. `no hover information` if none. |
| Go to definition / declaration / type / implementation | `gd` `gD` `gy` `gi` | One result jumps (recorded in the jump list, `Ctrl-o` goes back); several open a picker. `no usable locations`. |
| References | `gr` | Picker of locations. |
| Completion | automatic, or `Ctrl-x` / `Ctrl-Space` | See [Completion](completion.md). |
| Signature help | `Ctrl-k` (Insert), `Space K` (Normal), or automatic on trigger characters such as `(` or `,` | Shows the active parameter. |
| Rename | `Space r` | Prompt `rename:` with the current name. `rename: nothing to rename here`. |
| Code actions | `Space a` | Picker. `no code actions`. Actions that need a second round-trip are refused: `code action needs resolving, which is not supported`. |
| Format | `Space =` or `:fmt` | Leave Insert mode first (`leave insert mode before formatting`). `nothing to format`. Overlapping edits are rejected. |
| Inlay hints | shown inline, italic | Type and parameter labels use the theme's `type` and `variable` foregrounds; an unset semantic color falls back to `inlay_hint_fg`. The `inlay_hint_bg` background and italic styling still apply. Other or missing kinds keep `inlay_hint_fg`. `set noinlay_hints` turns them off. The displayed label is informational; `Space k` on the exact hint anchor shows a server-provided tooltip when present. Hint actions are not executed. At an exact hint anchor, normal `gd` follows the first usable label-part location in display order; otherwise it requests ordinary definition. |
| Semantic tokens | token highlighting | `set nosemantic_tokens` turns them off. |
| Breadcrumb | status line | Symbol chain at the cursor from `documentSymbol`. |

Edits from a server (rename, code actions, formatting) apply as one undo step.

## Hover formatting

Hover text is rendered from the server's markdown instead of being flattened to plain text. The popup shows:

- fenced code blocks in languages recognized by Novus's built-in lexers, with token colors from the active theme, broken hard at the popup width;
- `inline code` in the accent colour, `**bold**` and `*italic*`;
- `#` headings in bold and underlined;
- `-`, `*` and `+` bullet lists (shown as `•`) and numbered lists, with wrapped lines aligned under the text.

Prose is wrapped at 78 columns. Untagged fences, `plaintext`, and unrecognized language tags keep the existing code accent color. Inline code and inlay labels are not syntax-tokenized. Other markdown (links, tables, block quotes, HTML) is shown as written, and unbalanced markers stay literal. Legacy `MarkedString` entries and `plaintext` content are accepted too; plain text is not interpreted. Wrapping keeps grapheme clusters whole and counts wide characters as two columns. Fences follow CommonMark: a backtick fence cannot have a backtick in its info string, and a closing fence may have up to three spaces of indent and trailing blanks. Tabs are shown as spaces. Code syntax follows the bounded source line, so tab expansion does not skip lexing or strand multiline state; text past the source line limit remains unhighlighted. Output is capped at 400 lines and 16 KiB, separators included; when anything is cut the hover ends with a `[truncated]` line. The popup still scrolls 12 rows at a time. Completion and signature documentation are not formatted yet.

## Diagnostics display

Errors, warnings, information and hints get their own colours (`diag_error`, `diag_warning`, `diag_info`, `diag_hint`, see [Appearance](appearance.md#palette-slots)) and a mark in the gutter. The status line shows the number of problems in the buffer.

## Messages

Messages from servers and from Novus are prefixed with `lsp <language>:`, for example `lsp c: cannot start the server process`.

## Troubleshooting

See [Troubleshooting](troubleshooting.md#language-servers).
