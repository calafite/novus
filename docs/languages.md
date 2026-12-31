# Languages

Novus ships built-in highlighting for twenty-five languages and detection, comment,
and indentation defaults for the full table below. More precise highlighting,
language servers, formatters, indentation overrides and auto-pairs are described
in `languages.toml`, next to the [`rc` file](configuration.md#locations):

```text
~/.config/novus/languages.toml        (or $XDG_CONFIG_HOME/novus/languages.toml)
```

Contents: [Built-in languages](#built-in-languages) | [Schema](#schema) | [Limits](#limits) | [Detection](#how-a-file-gets-its-language) | [Language servers](#language-servers) | [Formatting](#formatting) | [Tree-sitter grammars](#tree-sitter-grammars) | [Examples](#examples) | [Pitfalls](#pitfalls) | [Command form](#the-same-thing-as-commands)

## First-run language discovery

Run `:languages` to open a clean scratch report of selectable built-in lexers and the built-in
Tree-sitter grammar catalog. Entries available in both places appear once and identify the
built-in lexer as a fallback. Catalog entries show the `:grammar-install <name>` command. The
report lists catalog entries even when Tree-sitter support was disabled at build time and says
that the optional support is disabled. It does not inspect installed grammar files, load shared
libraries, download sources, or write configuration.

## Built-in languages

The table below is the source for built-in file detection, comment toggling,
indentation, and highlighting. The lexer column is `plain` when Novus recognises
the language but has no built-in highlighter. Exact names win over extensions,
which win over shebang interpreters.
The value `none` marks an absent field.

| Name | Extensions | Exact names | Shebangs | Comment | Indent | Lexer | Grammar |
|---|---|---|---|---|---|---|---|
| `c` | `c`, `h`, `cc`, `cpp`, `cxx`, `hh`, `hpp`, `hxx` | none | none | `//` | 4 spaces, tab width 4 | C | none |
| `java` | `java` | none | none | `//` | 4 spaces, tab width 4 | plain | `java` |
| `csharp` | `cs` | none | none | `//` | 4 spaces, tab width 4 | plain | none |
| `kotlin` | `kt`, `kts` | none | none | `//` | 4 spaces, tab width 4 | plain | none |
| `swift` | `swift` | none | none | `//` | 4 spaces, tab width 4 | plain | none |
| `zig` | `zig` | none | none | `//` | 4 spaces, tab width 4 | generic | none |
| `odin` | `odin` | none | none | `//`; block `/* ... */` | tabs, width 4 | generic | none |
| `gleam` | `gleam` | none | none | `//` | 2 spaces, tab width 2 | generic | none |
| `pascal` | `pas`, `pp`, `lpr`, `dpr` | none | none | `//`; block `{ ... }` | 2 spaces, tab width 2 | generic | none |
| `agda` | `agda` | none | none | `--`; block `{- ... -}` | 2 spaces, tab width 2 | generic | none |
| `ada` | `adb`, `ads` | none | none | `--` | 3 spaces, tab width 3 | generic | none |
| `fortran` | `f90`, `f95`, `f03`, `f08`, `f`, `for` | none | none | `!` | 2 spaces, tab width 2 | generic | none |
| `scheme` | `scm`, `ss`, `sld` | none | `guile`, `chibi-scheme` | `;`; block #&#124; ... &#124;# | 2 spaces, tab width 2 | generic | none |
| `ruby` | `rb`, `rake`, `gemspec` | `Gemfile`, `Rakefile` | `ruby*` | `#` | 2 spaces, tab width 2 | plain | `ruby` |
| `php` | `php`, `phtml` | none | none | `//` | 4 spaces, tab width 4 | plain | none |
| `haskell` | `hs`, `lhs` | none | none | `--`; block `{- ... -}` | 4 spaces, tab width 4 | plain | none |
| `ocaml` | `ml`, `mli` | none | none | block `(* ... *)` | 2 spaces, tab width 2 | plain | none |
| `elixir` | `ex`, `exs` | none | none | `#` | 2 spaces, tab width 2 | plain | none |
| `scala` | `scala`, `sc` | none | none | `//` | 4 spaces, tab width 4 | plain | none |
| `dart` | `dart` | none | none | `//` | 2 spaces, tab width 2 | plain | none |
| `lua` | `lua` | none | `lua*`, `luajit` | `--` | 2 spaces, tab width 2 | generic | `lua` |
| `python` | `py`, `pyi`, `pyw` | `SConstruct`, `SConscript` | `python*`, `pypy*` | `#` | 4 spaces, tab width 4 | generic | `python` |
| `rust` | `rs` | none | none | `//`; block `/* ... */` | 4 spaces, tab width 4 | generic | `rust` |
| `go` | `go` | none | none | `//`; block `/* ... */` | tabs, width 4 | generic | `go` |
| `javascript` | `js`, `mjs`, `cjs`, `jsx` | none | `node`, `nodejs`, `deno`, `bun` | `//`; block `/* ... */` | 2 spaces, tab width 2 | generic | `javascript` |
| `typescript` | `ts`, `mts`, `cts`, `tsx` | none | `ts-node`, `tsx` | `//`; block `/* ... */` | 2 spaces, tab width 2 | generic | `typescript` |
| `html` | `html`, `htm` | none | none | block `<!-- ... -->` | 2 spaces, tab width 2 | plain | `html` |
| `css` | `css` | none | none | block `/* ... */` | 2 spaces, tab width 2 | plain | `css` |
| `scss` | `scss`, `sass` | none | none | `//`; block `/* ... */` | 2 spaces, tab width 2 | plain | none |
| `vue` | `vue` | none | none | block `<!-- ... -->` | 2 spaces, tab width 2 | plain | none |
| `svelte` | `svelte` | none | none | block `<!-- ... -->` | 2 spaces, tab width 2 | plain | none |
| `sql` | `sql` | none | none | `--`; block `/* ... */` | 4 spaces, tab width 4 | generic | none |
| `shell` | `sh`, `bash`, `ksh`, `zsh` | `.bash_aliases`, `.bash_login`, `.bash_logout`, `.bash_profile`, `.bashrc`, `.envrc`, `.kshrc`, `.profile`, `.zlogin`, `.zprofile`, `.zshenv`, `.zshrc`, `APKBUILD`, `PKGBUILD` | `sh`, `bash`, `dash`, `ksh`, `zsh`, `ash`, `mksh`, `pdksh` | `#` | 2 spaces, tab width 2 | dedicated | none |
| `fish` | `fish` | none | `fish` | `#` | 2 spaces, tab width 2 | plain | none |
| `nix` | `nix` | none | none | `#`; block `/* ... */` | 2 spaces, tab width 2 | plain | none |
| `dockerfile` | `dockerfile` | `Dockerfile`, `Containerfile` | none | `#` | 2 spaces, tab width 2 | plain | none |
| `cmake` | `cmake` | `CMakeLists.txt` | none | `#` | 2 spaces, tab width 2 | generic | none |
| `meson` | `build`, `wrap` | `meson.build`, `meson.options`, `meson_options.txt` | none | `#` | 2 spaces, tab width 2 | plain | none |
| `toml` | `toml` | none | none | `#` | 2 spaces, tab width 2 | dedicated | none |
| `yaml` | `yaml`, `yml` | none | none | `#` | 2 spaces, tab width 2 | generic | `yaml` |
| `json` | `json`, `jsonc` | none | none | none | 2 spaces, tab width 2 | dedicated | none |
| `xml` | `xml`, `xsd`, `xsl`, `xslt` | none | none | block `<!-- ... -->` | 2 spaces, tab width 2 | plain | none |
| `latex` | `tex`, `latex` | none | none | `%` | 4 spaces, tab width 4 | plain | none |
| `markdown` | `md`, `markdown` | none | none | block `<!-- ... -->` | 2 spaces, tab width 2 | dedicated | none |
| `protobuf` | `proto` | none | none | `//` | 2 spaces, tab width 2 | plain | none |
| `terraform` | `tf`, `tfvars` | none | none | `#`; block `/* ... */` | 2 spaces, tab width 2 | plain | none |
| `graphql` | `graphql`, `gql` | none | none | `#` | 2 spaces, tab width 2 | plain | none |
| `perl` | `pl`, `pm` | none | `perl*` | `#` | 4 spaces, tab width 4 | plain | none |
| `r` | `r`, `R` | none | none | `#` | 2 spaces, tab width 2 | plain | none |
| `julia` | `jl` | none | none | `#`; block `#= ... =#` | 4 spaces, tab width 4 | generic | none |
| `makefile` | `mk`, `mak` | `GNUmakefile`, `Makefile`, `makefile` | none | `#` | tabs, width 4 | generic | none |
| `diff` | `diff`, `patch` | none | none | none | 4 spaces, tab width 4 | dedicated | none |

Unknown files are `plain`. Force highlighting for the focused buffer with `:set syntax <name>`. This command accepts lexer names and the aliases `bash`, `c++`, `cpp`, `jsonc`, `js`, `ksh`, `make`, `md`, `patch`, `py`, `rs`, `sh`, `ts`, `yml` and `zsh`; metadata-only language names such as `fish` are not lexer names. `:set syntax auto` returns to detection and `:set syntax off` disables highlighting.

`.jsx` files use the JavaScript language and `.tsx` files use TypeScript for
settings and comments. A `.tsx` file tries the optional `tsx` grammar before
the TypeScript grammar. An explicit extension list for a language restricts
its installed grammar to matching files too.

The generic lexer is a stand-in, not a parser: it highlights line by line (a regular expression literal in JavaScript or a `${}` hole in a template string is not understood). It never competes with the better options: an installed tree-sitter grammar for the file wins over it, and the dedicated lexers (C, shell, Markdown, diff, JSON, TOML) are tried before it, by name, extension and `#!` line. A grammar installed with `:grammar-install` therefore replaces the generic highlighting of that language as soon as it loads.

Zig highlighting follows the 0.17.1 release tokenizer and includes keywords also
present in the current development tokenizer. Zig syntax changes between
releases, so this built-in lexer is a best-effort highlighter.

The built-in names are also language names for `languages.toml`: an entry named `c` attaches a language server, formatter or indentation to the built-in C lexer.

`:toggle-comment` uses the line or block form shown above. For block-only
languages it wraps each selected line. A complete wrapper on a selected line is
removed on the next toggle. Lines containing an unmatched or interior block
delimiter are left unchanged, and a message identifies skipped lines even when
other selected lines were changed. Toggling a line inside an existing multiline
block comment is not detected and can add a nested wrapper.

## Schema

`languages.toml` has two kinds of tables: `[[language]]` (an array of tables, one per language) and `[language_server.<name>]`.

### `[[language]]`

| Key | Type | Meaning |
|---|---|---|
| `name` | string, required | 1 to 32 letters, digits, `-` or `_`. Names the language in the status line and links it to a server, grammar or built-in lexer. |
| `extensions` | array of strings | File extensions without the dot (a leading dot is accepted and ignored). |
| `filenames` | array of strings | Exact file names, such as `Makefile` or `go.mod`. |
| `shebangs` | array of strings | Interpreter names matched against a `#!` first line (`python3` matches `#!/usr/bin/env python3`). |
| `roots` | array of strings | Project root marker files for the language server, see [Roots](#roots). |
| `comment` | string, 0 to 15 bytes | Line-comment prefix such as `"//"`. When omitted, the built-in line or block comment form from the language table applies. An explicit empty string disables `:toggle-comment`; formats without a comment form have no inferred prefix. |
| `indent` | table | `tab_width` (integer 1 to 32) and `unit` (a string of 1 to 8 spaces, or one tab `"\t"`). Sets how `Tab`, `>` and `<` indent this language; a tab unit means tab characters. `tab_width` is the display width of a tab. When omitted, both values come from the built-in language table when the language is listed there. |
| `auto_pairs` | table | `opener = "closer"` pairs, each a single ASCII graphic character, distinct openers, at most 16. Replaces the default pair list for this language. A quote pair has the same character on both sides. |
| `grammar` | string | Path to a compiled tree-sitter grammar (`.so`). `~/` is expanded. |
| `highlights` | string | Path to the highlight query (`highlights.scm`). `~/` is expanded. |
| `language_servers` | array of strings | Names of tables under `[language_server]`. Only the first is used; extra entries give a warning in `:config-errors`. |
| `formatter` | table | `command` (required) and `args` (array). The buffer is sent to its standard input and the formatted text read from its standard output. |
| `format_on_save` | boolean | Format when saving with `:w`. Default `false`. |
| `prefer_formatter` | boolean | Use the external formatter even if the language server can format. Default `false`. |

Every key is optional except `name`. Unknown keys are errors, reported with the file, line and path, for example `languages.toml:17: language.bogus.extentions: unknown key`; the entry containing the error is skipped and the others still load.

### `[language_server.<name>]`

| Key | Type | Meaning |
|---|---|---|
| `command` | string, required | The executable (looked up on `PATH`). |
| `args` | array of strings | Arguments. |
| `config` | table | Sent to the server as `initializationOptions`, and returned for `workspace/configuration` requests by section path. Any TOML values; nested tables are fine. |

The name is 1 to 32 letters, digits, `-` or `_` (`rust-analyzer` is fine). A server must be defined before a language refers to it in `language_servers` (the order of tables in the file does not matter, but an unknown name is an error: `unknown language server <name>`).

Commands are not run through a shell. `command` and each of `args` are passed as separate words, so no quoting is needed.

## Limits

| What | Limit |
|---|---|
| File size | 1 MiB |
| Languages (`[[language]]` plus those declared by commands) | 64 declared languages, 96 configuration entries |
| Language servers | 64 definitions, 8 running at once, 32 configured languages |
| Items in one array | 32 |
| Extension, file name or shebang rule | 31 bytes; at most 512 rules in total |
| Path or command string | 4096 bytes |
| Root markers | 8 per language, 64 bytes each |
| Errors kept | 64 |
| TOML nesting | 16 levels, 65536 values |

## How a file gets its language

For a file name `path`, Novus tests, in order:

1. **File name**: an exact match with a `filenames` entry.
2. **Extension**: the text after the last dot of the file name (a name that only has a leading dot has no extension) against `extensions`.
3. **Shebang**: if the first line starts with `#!`, the interpreter's base name (after `env` and its options) against `shebangs`.
4. Otherwise the built-in language table identifies editing defaults. Highlighting uses that row's lexer or its installed grammar, and falls back to `plain` when neither is available.

Two things are decided separately:

* **Highlighting** uses the grammar named by the winning language row only when that grammar is loaded. An installed grammar for a different language cannot override the result. If detection falls back to a built-in shebang match, an explicit `shebangs` list still limits the grammar: for example, `shebangs = ["python3"]` lets an extensionless `#!/usr/bin/env python3.2` script keep Python's built-in highlighting without attaching the installed grammar. This limit does not block an explicit filename or extension match.
* **Everything else** (indentation, auto-pairs, formatter, language server) uses the winning language name, whether or not it has a grammar.

Use `:set syntax` to see which one the focused buffer has, and `:lsp-info` to see which servers run. Detection runs again after `:config-reload`.

## Language servers

A server starts when the first buffer of its language is opened (or becomes the language after a reload) and stops when Novus quits. Details of what you get are in [Language servers](lsp.md).

### Roots

One server process runs per language and project root. The root is found from the file's directory upwards: the nearest directory containing one of the language's `roots` markers; failing that, the nearest directory containing `.git`; failing that, the file's own directory. A language server that needs the real project root (clangd with `compile_commands.json`, rust-analyzer with `Cargo.toml`) therefore should list those files in `roots`.

Only buffers that have a file name on disk are sent to a server.

### Crashes

A server that exits unexpectedly is restarted on demand after a 2 second pause, up to 3 times; after that it stays down until you run `:lsp-restart`. The server's recent standard error output (the last 16 KiB) is kept and shown by `:lsp-info`.

## Formatting

`:format` (alias `:fmt`) formats the whole buffer; `Space =` asks the language server. The formatting route is:

* the external `formatter`, when the language has one and either `prefer_formatter` is true or the language server cannot format;
* otherwise the language server (`textDocument/formatting`).

An external formatter runs as `command args...` with the buffer on its standard input. It must exit with status 0 and print the formatted text; the buffer is replaced by the smallest edit that produces the output, so the cursor mostly stays put. The messages are `formatted`, `already formatted` or `formatted (N edits)` (language server), and failures show the formatter's first line of error output. If the buffer changes while the formatter runs the result is discarded (`format discarded: the buffer changed meanwhile`).

With `format_on_save = true`, **`:w`** (and `:wq`) formats first and saves when the formatter finishes. Waiting is bounded: after 5 seconds the file is saved unformatted. `Ctrl-s`, `:wa` and `:w <path>` do not format. Format-on-save applies when the language has an external formatter or a language server that can format.

## Tree-sitter grammars

For accurate highlighting you can install a grammar from the built-in catalog or load a compiled shared library yourself.

### Built-in catalog (`:grammar-install`)

Novus ships a pinned catalog of twelve grammars: `css`, `go`, `html`, `java`, `javascript`, `lua`, `python`, `ruby`, `rust`, `tsx`, `typescript`, and `yaml`.

* Run `:grammar-install` with no arguments to open the catalog picker (or list the catalog names when tree-sitter support is not built).
* Run `:grammar-install <lang>` to fetch the pinned source tarball (`curl` or `wget`), verify its SHA-256 checksum, compile it with `${CC:-cc}`, install the shared library into `~/.config/novus/grammars/<lang>.so` and the query into `~/.config/novus/queries/<lang>/highlights.scm`, and start highlighting open buffers right away. While running, the status line shows `installing <lang>`, and `Ctrl-c` cancels it.

Installed catalog grammars are loaded automatically at startup (unless `-u NONE` is passed without `-L`) with their default extensions and shebangs. If `languages.toml` or `rc` already declares detection rules or a `highlights` path for that language, those settings are kept.

### Manual installation

For languages outside the catalog, you provide a shared library named like the language:

1. Obtain or build the grammar as a shared object that exports `tree_sitter_<name>` where `<name>` is the language name with `-` replaced by `_`. For a typical grammar repository: `cc -shared -fPIC -O2 -I src -o zig.so src/parser.c src/scanner.c` (include the scanner file if the grammar has one; use `c++` for `scanner.cc`).
2. Get the highlight query: `highlights.scm` from the grammar or editor-support repositories. Put it at `~/.config/novus/queries/<name>/highlights.scm`, or point at it with `highlights = "..."`.
3. Add the language:

```toml
[[language]]
name = "zig"
extensions = ["zig"]
grammar = "~/.config/novus/grammars/zig.so"
# highlights defaults to ~/.config/novus/queries/zig/highlights.scm
```

A grammar built for a newer or older tree-sitter ABI than the one linked into Novus is rejected with a message such as `ABI version 15 outside supported 13..14`. A missing library says `no such file <path>`; a library without the symbol says `missing symbol tree_sitter_<name>`; a query error says `... at offset N (line L, column C)`. These appear in `:config-errors` (when loaded from `languages.toml`) or on the message line.

Capture names in a query map to the theme by their first dotted part, so `@keyword.control` is styled like `@keyword`. The names that produce colour are: `comment`, `string`, `character`, `number`, `float`, `constant`, `constant.numeric`, `boolean`, `keyword`, `conditional`, `repeat`, `include`, `exception`, `storage`, `define`, `preproc`, `tag`, `type`, `constructor`, `namespace`, `module`, `function`, `method`, `macro`, `variable`, `parameter`, `property`, `field`, `attribute`, `label`, `operator`, `markup.heading`, `markup.italic`, `markup.bold`, `markup.link`, `markup.raw`, `diff.plus`, `diff.minus`, `diff.delta`. Captures named `punctuation...`, or starting with `_`, and unknown names are not styled. The predicates `#eq?`, `#match?`, `#any-of?` and their `not-` forms are supported; a pattern using another predicate is ignored, and a note on the message line says how many patterns were ignored.

A grammar is native code that runs inside the editor. Only load grammars you trust. A grammar that is already loaded is not replaced by `:config-reload`; restart the editor after changing a `grammar` path.

Builds made with `-Dtreesitter=disabled` say `tree-sitter support not built` and keep using the built-in lexers.

## Examples

Each example is a complete `languages.toml`, and they can be combined in one file. The servers and formatters have to be installed separately. All of these load without errors; the tables themselves are checked by Novus (run `:config-errors` after loading). Only the C example was run against a live server for this guide.

### C and C++ with clangd

```toml
[language_server.clangd]
command = "clangd"
args = ["--background-index"]

[[language]]
name = "c"
extensions = ["c", "h"]
roots = ["compile_commands.json", ".clangd", ".git"]
comment = "//"
indent = { tab_width = 4, unit = "    " }
language_servers = ["clangd"]
formatter = { command = "clang-format", args = ["--assume-filename=file.c"] }

[[language]]
name = "cpp"
extensions = ["cc", "cpp", "cxx", "hh", "hpp", "hxx"]
roots = ["compile_commands.json", ".clangd", ".git"]
indent = { tab_width = 4, unit = "    " }
language_servers = ["clangd"]
```

Notes:

* The built-in lexer calls both languages `c`. Declaring `cpp` separately with its own extensions lets the two have different settings while both keep the C-style highlighting.
* clangd needs to know the compiler flags. It reads **`compile_commands.json`** from the project root or its `build/` directory. With CMake use `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` and link or copy the file to the project root; with Meson it is created in the build directory (`build/compile_commands.json`); `bear -- make` works for Make. Without it clangd guesses and diagnostics will be wrong about includes. A `.clangd` file can also hold flags.
* Keep `.git` or `compile_commands.json` in `roots` so the server is started in the project root rather than in a subdirectory.
* With the formatter set and clangd able to format, clangd formats unless you set `prefer_formatter = true`.

### Rust with rust-analyzer

```toml
[language_server.rust-analyzer]
command = "rust-analyzer"
config = { check = { command = "clippy" }, cargo = { allFeatures = true } }

[[language]]
name = "rust"
extensions = ["rs"]
roots = ["Cargo.toml", "rust-project.json"]
comment = "//"
indent = { tab_width = 4, unit = "    " }
language_servers = ["rust-analyzer"]
formatter = { command = "rustfmt", args = ["--emit=stdout", "--edition=2021"] }
format_on_save = true
# For tree-sitter highlighting add:
# grammar = "~/.config/novus/grammars/rust.so"
```

rust-analyzer needs `cargo` and the Rust source on the machine; set `roots` to the workspace's top-level `Cargo.toml` markers, not just any crate. The first start indexes the project and can take a while: the status line shows the server working through its messages.

### Python with pyright

```toml
[language_server.pyright]
command = "pyright-langserver"
args = ["--stdio"]

[[language]]
name = "python"
extensions = ["py", "pyi"]
shebangs = ["python", "python3"]
roots = ["pyproject.toml", "setup.py", "setup.cfg", ".git"]
comment = "#"
indent = { tab_width = 4, unit = "    " }
language_servers = ["pyright"]
formatter = { command = "black", args = ["-q", "-"] }
prefer_formatter = true
```

Python is highlighted by the generic lexer until you add a `grammar` and `highlights`, which take over for more accurate colour. Replace pyright by `pylsp` (`command = "pylsp"`) or `ruff` (`command = "ruff"`, `args = ["server"]`) if you prefer. `black -q -` reads standard input and writes standard output, which is what a formatter must do; `ruff format -` and `autopep8 -` work the same way.

### Go with gopls

```toml
[language_server.gopls]
command = "gopls"

[[language]]
name = "go"
extensions = ["go"]
filenames = ["go.mod", "go.sum"]
roots = ["go.work", "go.mod"]
comment = "//"
indent = { tab_width = 4, unit = "\t" }
language_servers = ["gopls"]
formatter = { command = "gofmt" }
format_on_save = true
auto_pairs = { "(" = ")", "[" = "]", "{" = "}", '"' = '"', "`" = "`" }
```

Go uses tabs, so `unit = "\t"` makes `Tab`, `>` and `<` insert tabs in Go files only. `gofmt` with no arguments formats standard input. List `go.work` first in `roots` to get one server for a multi-module workspace.

### TypeScript

```toml
[language_server.typescript]
command = "typescript-language-server"
args = ["--stdio"]

[[language]]
name = "typescript"
extensions = ["ts", "tsx", "mts", "cts"]
roots = ["tsconfig.json", "package.json", ".git"]
comment = "//"
indent = { tab_width = 2, unit = "  " }
language_servers = ["typescript"]
formatter = { command = "prettier", args = ["--stdin-filepath", "file.ts"] }
```

`prettier` chooses its parser from the file name, so pass `--stdin-filepath` with a name that has the right extension. For plain JavaScript add a second `[[language]]` named `javascript` that refers to the same server.

## Pitfalls

* **`compile_commands.json` missing**: clangd reports errors for headers that exist. Put the file in the root (see above). `:lsp-info` shows the root Novus chose.
* **Server not on `PATH`**: Novus reports `server exited` when the configured command cannot be started. Check `command` with `which`, or give an absolute path.
* **Unknown server name**: `language_servers = ["rust_analyzer"]` while the table is `[language_server.rust-analyzer]` gives `unknown language server rust_analyzer`; the whole `[[language]]` entry is skipped.
* **Two names for one language**: names are exact. A declared language `cpp` is not the built-in `c` lexer; give extensions to the one you want.
* **Extensions with a dot**: `extensions = [".rs"]` works (the dot is stripped); `"*.rs"` does not.
* **The first matching rule wins**: a `filenames` match beats an `extensions` match, which beats a `shebangs` match. Within a kind, the first declared language wins.
* **A grammar without a query** highlights nothing. Check that `queries/<name>/highlights.scm` exists, or set `highlights`.
* **Settings in `rc` override the file**: `:lsp` in `rc` replaces the server chosen in `languages.toml` for that language.
* **Only the first of `language_servers` runs.** There is no way to run two servers for one language.
* **Config is read at start-up**: edit the file, then `:config-reload`. Servers whose command or settings changed are restarted. A changed `grammar` path needs a restart.

## The same thing as commands

Everything in `languages.toml` that concerns detection, grammars and servers can also be written in `rc` (or typed at the prompt):

```text
language rust ext rs
language go ext go name go.mod
grammar rust ~/.config/novus/grammars/rust.so
highlights rust ~/.config/novus/queries/rust/highlights.scm
lsp rust rust-analyzer
lsp_root rust Cargo.toml rust-project.json
```

`rc` runs after `languages.toml`, so these override it. Indentation, auto-pairs, formatters and `format_on_save` can only be set in `languages.toml`. See [Commands](commands.md#languages-and-servers).
