# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

# collects marker items and sorts selected lines.
module TodoPicker
  # scans the buffer for TODO and FIXME lines.
  def self.collect_items(buffer)
    path = buffer.path
    items = []
    offset = 0
    buffer.each_line do |line, index|
      if line.include?('TODO') || line.include?('FIXME')
        line_number = index + 1
        items << {
          label: "#{line_number}: #{line.strip}",
          value: "#{offset}:#{line_number}",
          path: path,
          line: line_number
        }
      end
      offset += line.bytesize + 1
    end
    items
  end

  # sorts lines inside text while preserving any trailing newline.
  def self.sort_lines(text)
    trailing_newline = text.bytesize > 0 && text[-1] == "\n"
    if trailing_newline
      body = text[0...-1]
    else
      body = text
    end
    sorted = body.split("\n", -1).sort.join("\n")
    if trailing_newline
      "#{sorted}\n"
    else
      sorted
    end
  end

  # opens a picker for items or reports when none exist.
  def self.open_picker(items)
    if items.empty?
      Novus.message('no TODO or FIXME markers found')
      return
    end

    Novus.pick(items) do |chosen|
      offset_text, line_text = chosen.split(':', 2)
      Novus.view.cursor = offset_text.to_i
      Novus.message("line #{line_text}") if line_text
    end
  end
end

Novus.plugin(
  'todo_picker',
  version: '1.0.0',
  description: 'Pick TODO/FIXME comments and sort lines inside selections'
) do |plugin|
  plugin.map(:space, 't') do
    items = TodoPicker.collect_items(Novus.buffer)
    TodoPicker.open_picker(items)
  end

  plugin.command('sort-selections') do
    Novus.view.replace_selections do |text, selection|
      next nil if selection.empty?

      TodoPicker.sort_lines(text)
    end
  end
end
