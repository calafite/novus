# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

Novus.plugin(
  'todo_picker',
  version: '1.0.0',
  description: 'Pick TODO/FIXME comments and sort lines inside selections'
) do |p|
  p.map(:space, 't') do
    buf = Novus.buffer
    path = buf.path
    items = []
    offset = 0
    buf.each_line do |line, idx|
      if line.include?('TODO') || line.include?('FIXME')
        line_no = idx + 1
        items << {
          label: "#{line_no}: #{line.strip}",
          value: "#{offset}:#{line_no}",
          path: path,
          line: line_no
        }
      end
      offset += line.bytesize + 1
    end
    if items.empty?
      Novus.message('no TODO or FIXME markers found')
    else
      Novus.pick(items) do |chosen|
        offset_s, line_s = chosen.split(':', 2)
        Novus.view.cursor = offset_s.to_i
        Novus.message("line #{line_s}") if line_s
      end
    end
  end

  p.command('sort-selections') do
    Novus.view.replace_selections do |text, sel|
      next nil if sel.empty?

      trailing_nl = text.bytesize > 0 && text[-1] == "\n"
      body = trailing_nl ? text[0...-1] : text
      sorted = body.split("\n", -1).sort.join("\n")
      trailing_nl ? "#{sorted}\n" : sorted
    end
  end
end
