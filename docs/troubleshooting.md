# Troubleshooting

Contents: [Start-up](#start-up) | [Configuration](#configuration) | [Language servers](#language-servers) | [Highlighting](#highlighting) | [Display](#display) | [Keys](#keys) | [Building](#building)

## Start-up

| Symptom | Cause and fix |
|---|---|
| `novus: stdin and stdout must be a terminal` | Novus needs a real terminal; do not pipe or redirect it. |
| `novus: not found` | The file given to `-u` does not exist. |
| Starts with a message `config: N errors, :config-errors; first: ...` | `languages.toml` or `rc` has errors. Run `:config-errors`. |

## Configuration

* **Lines in `rc` failed.** A failing line is skipped and the rest of `rc` continues to load. Each failure (`unknown option`, `unknown action`, `invalid key binding`, `mapping not found`, ...) is recorded with its file and line number in `:config-errors`.
* **A trailing `# comment` breaks a line.** Comments must be on their own line.
* **`-u myrc` still reads `languages.toml`.** Use `-L NONE` to skip `languages.toml`, or `-L <path>` to choose another file. `-u NONE` skips `rc` and the default `languages.toml` unless `-L <path>` is also passed.
* **Settings from `languages.toml` are ignored.** An entry with an error is skipped as a whole; `:config-errors` says why. Typical: misspelt key (`extentions`), unknown server name, a grammar file that does not exist.
* **I changed the config.** Run `:config-reload`. A changed tree-sitter grammar path needs a restart.
* **Where is the config?** `$XDG_CONFIG_HOME/novus/` or `~/.config/novus/`.

## Language servers

1. Run `:lsp-info`. If the language is not listed under "configured", the server is not attached: check `name`, `extensions` and `language_servers` in [`languages.toml`](languages.md).
2. State `running` with errors in the log at the end of the output: read the server's own messages.
3. `server exited`: the server command could not be started or exited immediately. Check the configured command, arguments and `PATH`, then inspect `:lsp-info`.
4. No server for a buffer: only files with a name on disk are sent, and the server starts when the file is opened. `:lsp-restart` retries after the 3 automatic restarts are used up.
5. clangd reports missing headers: it has no `compile_commands.json`. See [the C example](languages.md#c-and-c-with-clangd).
6. Wrong project root: `:lsp-info` shows the root; list the right marker files in `roots`.
7. rust-analyzer or pyright seem idle at first: they index the project; give them time.
8. Formatting does nothing: `leave insert mode before formatting`, or `nothing to format` (the server has no formatter; configure `formatter`).

## Highlighting

* No colour at all: the language is `plain`. Check `:set syntax` and the file extension; declare the language in `languages.toml`.
* A grammar is configured but nothing is coloured: check the highlight query exists (`queries/<name>/highlights.scm` in the config directory, or `highlights = ...`).
* `ABI version N outside supported A..B`: rebuild the grammar against a tree-sitter version in that range.
* `missing symbol tree_sitter_<name>`: the library exports a different language name; the name is the language name with `-` replaced by `_`.
* `tree-sitter support not built`: Novus was built with `-Dtreesitter=disabled`.

## Display

* Boxes or question marks instead of icons: install a Nerd Font, or `set noicons` and `set statusline plain`.
* Wide characters or emoji misalign the text: `set width_mode legacy` (or `unicode`).
* Colours look wrong: Novus emits RGB colour sequences, including for `theme terminal`. Use a terminal that supports true colour.
* Mouse selection is taken by Novus: hold Shift to use the terminal's own, or `set nomouse`.

## Keys

* `Esc` feels slow: Novus waits a short moment to tell `Esc` from an Alt or arrow key sequence.
* A key does nothing: the terminal may not send it. `Ctrl-i` is `Tab`, `Ctrl-m` is `Enter`, `Ctrl-[` is `Esc`; some terminals send no distinct code for other Ctrl combinations. Use `:?` to find the binding, and `:map` to move it.
* Clipboard: yanking to the `+` register uses the OSC 52 escape sequence; enable it in your terminal. In tmux, `set -s set-clipboard on` is needed: the default, `external`, silently drops copies from programs inside tmux. Plain `y` stays inside Novus unless you `set clipboard`.

## Building

* Missing compiler: GCC 14 or newer, or Clang 20 or newer, is required (C23).
