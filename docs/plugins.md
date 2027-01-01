# Plugins

Novus embeds [mruby 4.1.1](https://mruby.org) behind the optional `-Dmruby` build option (enabled by default). Plugins can define snippets, register ex commands, bind key chords, react to workspace lifecycle events, open fuzzy pickers, and edit buffers inside single undo transactions.

Contents: [Discovery and startup](#discovery-and-startup) | [Authoring a plugin](#authoring-a-plugin) | [Snippets](#snippets) | [Ruby API reference](#ruby-api-reference) | [Management commands](#management-commands) | [Reload, rollback, and sandbox](#reload-rollback-and-sandbox) | [Examples](#examples)

## Discovery and startup

When built with `-Dmruby=enabled`, Novus resolves the configuration directory from `$XDG_CONFIG_HOME/novus/` (falling back to `~/.config/novus/` when unset or empty).

At startup, unless `-u NONE` is passed, Novus runs configuration and scripting in this order:

1. Built-in defaults, `languages.toml`, and `rc`.
2. The [snippets folder](#the-snippets-folder) `snippets/` inside the config directory, if present.
3. Auto-discovered plugins under `plugins/` inside the config directory, loaded in lexicographic order:
   - single-file plugins matching `plugins/*.rb`,
   - directory plugins matching `plugins/<name>/init.rb`.
4. User script `init.rb` in the config directory, if present.

Because `init.rb` runs after `plugins/`, it can call `Novus.plugin_option` to configure already-loaded plugins. The embedded mruby VM initializes lazily on the first `:eval`, `:ruby-load`, `:plugin-load`, discovered plugin file, or snippets folder. When there is no snippets folder, plugin file, or `init.rb`, the VM is never allocated.

Subdirectories under `plugins/` without an `init.rb` are skipped, as are non-`.rb` files directly under `plugins/`.

## Authoring a plugin

Wrap plugin registration inside `Novus.plugin`. You may supply metadata as positional strings or as a hash:

```ruby
Novus.plugin('greeter', version: '1.0.0', description: 'Greet the current buffer') do |p|
  p.require_relative('helpers')
  p.option('prefix', 'Hello')

  p.command('greet') do
    Novus.message("#{p.config('prefix')}, #{Novus.buffer.name}")
  end

  p.map(:space, 'h', 'greet')

  p.on(:buf_saved) do |event|
    Novus.message("saved #{event.path}")
  end

  p.on_unload do
    # optional teardown beyond automatic command, hook, and keymap cleanup
  end
end
```

Positional form is equivalent: `Novus.plugin('greeter', '1.0.0', 'Greet the current buffer') { |p| ... }`. Version defaults to `'0.0.0'` and description defaults to `''`.

Key plugin handle methods:

- `p.option(key, default_value)`: returns the stored option value if already set (converting `'true'`/`'false'` back to booleans when `default_value` is a boolean), or stores and returns `default_value`. Options are stored as strings in the plugin manager.
- `p.config(key)`: returns the stored string value for `key`, or `nil` if unset. Always compare string values (for example `p.config('notify_on_save') == 'true'`).
- `p.set_option(key, value)`: stores or overwrites `key` with the string representation of `value`.
- `p.command(name) { |arg| ... }`: registers a dynamic ex command owned by this plugin.
- `p.map(mode, key, cmd = nil) { ... }`: binds a key chord owned by this plugin.
- `p.on(event_sym) { |event| ... }`: subscribes to a workspace event owned by this plugin.
- `p.on_unload { ... }`: registers a teardown block invoked when the plugin is unloaded or reloaded.
- `p.require_relative(rel_path)`: loads another Ruby file relative to the plugin root directory (the `.rb` suffix is optional). Loaded files are deduplicated per plugin.

Commands, key bindings, event subscriptions, and snippets registered through `p` or `Novus.*` while the plugin block runs are tracked under that plugin record and removed automatically on unload, reload, or load failure.

A plugin name must be unique across distinct source paths; loading a second file that declares an already-registered plugin name fails with a conflict error.

## Snippets

A snippet is accepted in Insert mode by typing `@` and its name, then `Tab` (see [completion](completion.md#snippets)).

```ruby
Novus.snippet('guard', language: %w[c cpp], detail: 'include guard') do |s|
  "#pragma once\n\n#{s.cursor}"
end

Novus.snippet_file('segtree', '~/cp/segtree.cpp')
Novus.snippet_dir('~/cp')
```

| Method | Behavior |
| :--- | :--- |
| `Novus.snippet(name, language: nil, detail: '') { \|s\| ... }` | Define `@name`. The block runs on every accept and returns the text to insert. |
| `Novus.snippet_file(name, path, language: Novus.language_for(path), detail: '')` | Define `@name` as the contents of a file. |
| `Novus.snippet_dir(path)` | Call `snippet_file` for every file directly inside a directory. |

The block argument is a `Novus::Expansion`:

| Method | Behavior |
| :--- | :--- |
| `time(format)` | Local time formatted with `strftime` directives. |
| `cursor` | Mark where the cursor should end up. Use it at most once; without it the cursor follows the text. |
| `path`, `file`, `stem` | Path of the current buffer, its file name, and the name without the last extension. `nil` in an unnamed buffer; a scratch buffer opened with a title reports the title. |
| `language` | Language of the current buffer, or `nil`. |

Rules:

- A name is made of ASCII letters, digits, and underscores.
- `language` is a language name or a list of them. With `nil`, the snippet is offered everywhere. Within one source, a language-specific snippet hides a global one of the same name.
- Language names are the ones buffers report. Without a declared `cpp` grammar, C++ files report `c`. Languages with no built-in lexer, such as `ruby`, are known only once [declared](languages.md#how-a-file-gets-its-language) or installed.
- Defining the same name and language again, from the same plugin or from your own code, replaces the definition. Definitions use one precedence order: user code first, then plugins, then the snippets folder; within a source, a language-specific definition beats a global one; otherwise the newest registration wins. Owners do not affect precedence. Unloading a winner reveals the next definition in that order.
- Each line after the first takes the indentation of the line the snippet was accepted on, and newlines follow the buffer's line-ending style.
- One expansion is at most 1 MiB, and one accept inserts at most 16 MiB across all cursors. A NUL byte is rejected.
- A block that raises, or returns something other than a `String`, leaves the buffer unchanged and shows the error.
- A block runs in the middle of an edit. It can read the editor and report messages, but editing, opening or saving buffers, moving cursors, running ex commands, and registering or removing anything raise `cannot change the editor while a snippet expands`. A block that never returns is stopped at its [time limit](#time-limits).

### File snippets

A file snippet is data, never code: its bytes are inserted as they are, minus one trailing newline (`LF` or `CRLF`). The file is read on every accept, so edits to it apply at once. A leading `~` names the home directory, and a relative path is resolved against the working directory at the time of reading.

`snippet_dir` names each snippet after its file without the last extension, turning `-` into `_`, so `seg-tree.cpp` becomes `@seg_tree` with the language of its extension. An unrecognised extension means every language. Subdirectories, hidden files (`.gitkeep`) and backups ending in `~` are ignored, and a file whose name is still not usable is reported and skipped. Two files that end up with the same name and language keep the one listed last.

### The snippets folder

If `snippets/` exists in the config directory (`~/.config/novus/snippets/`, possibly a symlink), Novus loads it with `snippet_dir` at startup. Every file in it is snippet text, including `.rb` files, which are inserted and never executed. It loads before plugins and `init.rb`, so either can override a file by defining the same name, with or without a `language`.

## Ruby API reference

### `Novus` module

| Method | Behavior |
| :--- | :--- |
| `Novus.plugin(name, version = '0.0.0', description = '', &block)` | Declare and load a plugin with scoped resource tracking and rollback. Accepts a `{ version:, description: }` hash in place of positional strings. |
| `Novus.plugin_option(name, key, value)` | Set an option on a loaded or errored plugin by name (string or symbol). |
| `Novus.require_relative(rel_path)` | Load a `.rb` file relative to the current plugin or script root directory. |
| `Novus.command(name, &block)` | Register a dynamic ex command. Receives the first argument as a string when provided. Built-in commands cannot be shadowed. |
| `Novus.on(event, &block)` | Subscribe to a workspace lifecycle event (symbol or string). |
| `Novus.map(mode, key, cmd = nil, &block)` | Bind `key` in `mode` to either an ex command string or a block (not both). Returns an integer `map_id`. |
| `Novus.unmap(map_id)` | Restore the binding that existed before `Novus.map` returned `map_id`. |
| `Novus.pick(items, &block)` | Open the fuzzy picker and pass the accepted item's `value` (or `label` if `value` is empty) to the block. |
| `Novus.message(text)` | Post a status message. |
| `Novus.error(text)` | Post an error message. |
| `Novus.exec(command)` | Execute an ex command line. |
| `Novus.buffer` | Return the focused `Novus::Buffer`. |
| `Novus.buffers` | Return an array of all open `Novus::Buffer` objects. |
| `Novus.view` | Return the focused `Novus::View`. |
| `Novus.open(path)` | Open or focus `path` and return its `Novus::Buffer`. |
| `Novus.scratch(title, text = "")` | Create and show a scratch buffer, returning its `Novus::Buffer`. |
| `Novus.snippet`, `Novus.snippet_file`, `Novus.snippet_dir` | Define snippets. See [Snippets](#snippets). |
| `Novus.time(format)` | Local time formatted with `strftime` directives. The format is at most 128 bytes and the result at most 256. |
| `Novus.read(path)` | Contents of a regular file of at most 1 MiB, as a string. |
| `Novus.list_dir(path)` | Sorted names in a directory; directory names end with `/`. |
| `Novus.language_for(path)` | Language a path would get from its name, or `nil`. The file need not exist. |
| `Novus.config_dir` | The config directory without a trailing slash, or `nil` when the environment names none. |

Legacy module-level helpers remain available for short one-liners: `Novus.buffer_text`, `Novus.buffer_path`, `Novus.buffer_line_count`, `Novus.buffer_insert(offset, text)`, `Novus.buffer_delete(start, length)`, `Novus.cursor_offset`, and `Novus.open_scratch(title, text)`.

Supported keymap modes for `Novus.map`: `:normal`, `:select`, `:insert`, `:goto`, `:match`, `:space`, `:window`, `:git`, `:next`, `:prev`. Key syntax matches [`:map`](configuration.md#key-remapping), so `p.map(:space, 't')` and `p.map(:normal, '<Space>t')` bind the same chord.

Each entry passed to `Novus.pick` may be a plain `String` or a `Hash` with symbol or string keys:

| Key | Type | Notes |
| :--- | :--- | :--- |
| `label` | `String` | Required display text matched by the fuzzy filter. |
| `value` | `String` | Optional payload passed to the callback (falls back to `label`). |
| `path` | `String` | Optional path shown alongside the item. |
| `line` | `Integer` | Optional non-negative 1-based line number metadata. |

### `Novus::Buffer`

| Method | Behavior |
| :--- | :--- |
| `id` | Numeric buffer identifier. |
| `path` | Full buffer path string, or empty for unnamed scratch buffers. |
| `name` | Basename of `path`, or `'[scratch]'` when empty. |
| `language` | Language name used to match snippets, or `nil`. |
| `text` | Full UTF-8 contents as a string. |
| `dirty?` | `true` when the buffer has unsaved edits. |
| `bytesize`, `length` | Total byte length. |
| `line_count` | Number of lines. |
| `line(idx)` | Zero-based line contents excluding trailing LF. |
| `each_line { \|text, idx\| ... }` | Yield each line and zero-based index, or return an array of lines without a block. |
| `slice(start, len)` | Return `len` bytes starting at byte offset `start`. |
| `insert(offset, str)` | Insert `str` at byte offset `offset`. Batched when inside `transaction`. |
| `delete(start, len)` | Delete `len` bytes starting at `start`. Batched when inside `transaction`. |
| `replace(start, end_off, str)` | Replace `[start, end_off)` with `str`. Batched when inside `transaction`. |
| `apply_edits(edits)` | Apply an array of `[start, end, text]` pre-edit tuples as one undo group. |
| `transaction { \|buf\| ... }` | Queue `insert`, `delete`, and `replace` calls inside the block and commit them as one undo group. |
| `save(force = false)` | Save the buffer to disk. |

### `Novus::View`

| Method | Behavior |
| :--- | :--- |
| `id` | Numeric view identifier. |
| `buffer` | `Novus::Buffer` displayed in this view. |
| `cursor` | Primary selection head byte offset. |
| `cursor=(offset)` | Collapse to a single cursor clamped to the buffer length. An offset inside a character moves to its start. |
| `selections` | Array of `Novus::Selection` objects. |
| `set_selections(array)` | Replace selections from `Novus::Selection` objects or `[anchor, head]` pairs (non-empty). Offsets are clamped and moved to the start of a character as for `cursor=`. |
| `replace_selections { \|text, sel\| ... }` | Apply returned replacement strings for every selection in one undo group; returning `nil` leaves a selection unchanged. |

### `Novus::Selection`

| Method | Behavior |
| :--- | :--- |
| `buffer_id` | Owning buffer identifier. |
| `anchor`, `head` | Directed selection endpoints in byte offsets. |
| `start`, `end` | Ordered endpoints (`start <= end`). |
| `length` | Byte span (`end - start`). |
| `empty?` | `true` when `anchor == head`. |
| `text` | Current buffer slice covering `[start, end)`. |

### `Novus::Event`

| Method | Behavior |
| :--- | :--- |
| `kind` | Event symbol. |
| `buffer_id` | Related buffer id, or `0` when absent. |
| `view_id` | Related view id, or `0` when absent. |
| `path` | Associated path string (empty when none). |
| `buffer` | `Novus::Buffer` for `buffer_id`, or `nil` when `buffer_id == 0`. |
| `to_s`, `to_str` | Return `path`. |

Supported events: `:buf_opened`, `:buf_reloaded`, `:buf_saved`, `:buf_closed`, `:focus_changed`, `:theme_changed`, `:options_changed`, `:dirty_changed`, `:cursor_moved`.

Buffer and focus events run once the change they report is complete, so a hook may open, close or edit buffers. During `:buf_closed` the closed buffer can still be read through `event.buffer`.

### `Novus::Plugin`

Exposed as the block argument to `Novus.plugin`: `id`, `name`, `version`, `description`, `command`, `map`, `on`, `on_unload`, `option`, `config`, `set_option`, and `require_relative`.

## Management commands

| Command | Arguments | Effect |
| :--- | :--- | :--- |
| `:plugins` | | Open or refresh the `*plugins*` scratch buffer listing each plugin's name, version, state (`LOADING`, `LOADED`, `ERROR`), counts of commands, hooks, and maps, source path, and last error if failed. |
| `:plugin-load` | `<path>` | Load a `.rb` file or a directory containing `init.rb`. |
| `:plugin-unload` | `<name>` | Invoke `on_unload` callbacks (for loaded plugins), then remove tracked keymaps, event hooks, snippets, and commands. |
| `:plugin-reload` | `<name>` | Unload and reload the plugin from its recorded source path while preserving stored options. |
| `:inspect plugins` | | Show the same `[plugins]` summary section inside `*inspect*` (also included in `:inspect all`). |
| `:eval` | `<ruby>` | Evaluate Ruby source verbatim inside the embedded mruby VM. |
| `:ruby-load` | `<path>` | Load and evaluate a Ruby script file (alias of the same loader path used by `:plugin-load`). The loaded file inherits the author of the code that invoked the command. |

With `-Dmruby=disabled`, these commands remain registered: `:eval`, `:ruby-load`, and `:plugin-load` report `mruby support is disabled`, `:plugins` and `:inspect plugins` show `count: 0`, and `:plugin-unload` and `:plugin-reload` report `unknown plugin`.

## Reload, rollback, and sandbox

### Atomic rollback

If an exception escapes the `Novus.plugin` block, every command, event hook, key binding, and snippet registered inside that block is removed before the error returns. `on_unload` callbacks are not run for a plugin that never finished loading. The plugin stays recorded with state `ERROR` and its formatted error message visible in `:plugins` and `:inspect plugins`.

### Hot-reload

`:plugin-reload <name>` unloads the active plugin (running `on_unload` hooks and removing its commands, hooks, keymaps, and snippets) and reloads its source file from disk. Stored options carry across the reload so user overrides set via `Novus.plugin_option` remain intact without re-applying defaults, and event hooks are not duplicated.

Reload evaluates the recorded source as a user file or a plugin file, according to where it was declared. A plugin declared by user code retains user precedence, including through nested plugins, `require_relative`, and `:ruby-load`. Reload does not depend on the declaring plugin remaining loaded.

### Time limits

Ruby runs on the editor's only thread, so code that never finishes would freeze it. Novus stops it after a set amount of processor time:

| Code | Limit |
| :--- | :--- |
| Snippet blocks and event hooks | 2 seconds |
| Commands, key maps, pickers, `:eval`, and loading a file | 10 seconds |

- Only processor time counts. Shell commands started with `Novus.exec` run in the background and never count.
- The code raises `Novus::Timeout`. It is not a `StandardError`, so a plain `rescue` does not catch it. `ensure` blocks get a moment to clean up. Rescuing it does not help: the code is stopped again, and counts as failed.
- A stopped snippet changes nothing, and a plugin stopped while loading is rolled back.
- An event hook that uses up its own limit is removed, because some events fire on every key. A hook that times out under an enclosing call’s earlier deadline remains subscribed. Reload the plugin to restore a removed hook, or restart Novus for a hook from `init.rb`.
- Code called from a timed block shares its limit.
- The limit is checked every 128 Ruby instructions, so a long built-in call, such as sorting a huge array, finishes first, and code made of slow calls can run somewhat over.
- If code returns after its deadline but before the next 128-instruction sample, its result is kept.

### Sandbox guarantees

- mruby 4.1.1 is compiled with `MRB_NO_STDIO` and a minimal gem set: `mruby-compiler`, `mruby-eval`, `mruby-metaprog`, `mruby-string-ext`, `mruby-array-ext`, `mruby-hash-ext`, `mruby-enumerator`, `mruby-numeric-ext`, `mruby-sprintf`, `mruby-error`, `mruby-proc-ext`, and `mruby-symbol-ext`.
- `mruby-io`, `mruby-socket`, `mruby-process`, `mruby-sleep`, and `mruby-regexp` are not linked, so plugins have no direct network, subprocess, or sleep primitives. Their direct filesystem primitives, `Novus.read` and `Novus.list_dir`, are read-only and size-capped ([ADR-0015](adr/0015-read-only-file-primitives-for-snippets.md)). Plugins are still trusted code: `Novus.exec` runs any ex command, including ones that write files or run shell commands.
- `require_relative` canonicalizes the target path and rejects absolute paths, `..` traversal, and symlinks that resolve outside the plugin's canonical root directory.
- Every mruby allocation routes through Novus's injected `Allocator` (`mrb_basic_alloc_func`), keeping scripting memory visible to leak and OOM checks.

## Examples

Three complete plugins ship under `docs/examples/plugins/` and are loaded and exercised by the `plugins` and `script_snippets` unit test suites:

- [word_count.rb](examples/plugins/word_count.rb): declares a `notify_on_save` option, adds `:wc` to count lines, words, and bytes, and reports counts on `:buf_saved` when `notify_on_save` is `'true'`.
- [todo_picker.rb](examples/plugins/todo_picker.rb): maps `Space t` to scan the active buffer for `TODO`/`FIXME` lines and jump via `Novus.pick`, and adds `:sort-selections` using `Novus.view.replace_selections` as a single undo step.
- [headers.rb](examples/plugins/headers.rb): defines `@headers` for C and Ruby files with today's date, with the author name as a plugin option.
