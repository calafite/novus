# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

Novus.plugin(
  'word_count',
  version: '1.0.0',
  description: 'Count lines, words, and bytes in the active buffer'
) do |p|
  p.option('notify_on_save', 'false')

  report_counts = proc do |buf|
    lines = buf.line_count
    words = buf.text.split.length
    bytes = buf.bytesize
    Novus.message("#{lines}L #{words}W #{bytes}B")
  end

  p.command('wc') do
    report_counts.call(Novus.buffer)
  end

  p.on(:buf_saved) do |event|
    next unless p.config('notify_on_save') == 'true'

    target = event.buffer || Novus.buffer
    report_counts.call(target)
  end
end
