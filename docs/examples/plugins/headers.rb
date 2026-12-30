# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

# file headers dated today: type @headers in a C or Ruby file and press Tab.
# ruby has no built-in lexer, so the Ruby header is offered once that language
# is declared, for example by :grammar-install ruby or `language ruby ext rb`.
module Headers
  # returns a C block comment with the cursor on the line below it.
  def self.c(author, snippet)
    date = snippet.time('%Y-%m-%d')
    "/*\n * author: #{author}\n * created: #{date}\n * modified: #{date}\n */\n#{snippet.cursor}"
  end

  # returns a Ruby comment header with the cursor after a blank line.
  def self.ruby(author, snippet)
    date = snippet.time('%Y-%m-%d')
    "# author: #{author}\n# created: #{date}\n# modified: #{date}\n\n#{snippet.cursor}"
  end
end

Novus.plugin(
  'headers',
  version: '1.0.0',
  description: 'File headers with the current date'
) do |plugin|
  # override with: Novus.plugin_option('headers', 'author', 'Ada')
  plugin.option('author', 'your name')

  Novus.snippet('headers', language: %w[c cpp], detail: 'file header') do |s|
    Headers.c(plugin.config('author'), s)
  end

  Novus.snippet('headers', language: 'ruby', detail: 'file header') do |s|
    Headers.ruby(plugin.config('author'), s)
  end
end
