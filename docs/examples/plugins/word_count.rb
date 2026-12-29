# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

# reports buffer line, word, and byte counts.
module WordCount
  # formats and posts counts for the given buffer.
  def self.report(buffer)
    lines = buffer.line_count
    words = buffer.text.split.length
    bytes = buffer.bytesize
    Novus.message("#{lines}L #{words}W #{bytes}B")
  end
end

Novus.plugin(
  'word_count',
  version: '1.0.0',
  description: 'Count lines, words, and bytes in the active buffer'
) do |plugin|
  plugin.option('notify_on_save', 'false')

  plugin.command('wc') do
    WordCount.report(Novus.buffer)
  end

  plugin.on(:buf_saved) do |event|
    next unless plugin.config('notify_on_save') == 'true'

    target = event.buffer || Novus.buffer
    WordCount.report(target)
  end
end
