# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

module Novus
  class Buffer
    # initializes the buffer handle and clears any pending edits.
    def initialize(id)
      @id = id.to_i
      @tx_edits = nil
    end
    # returns the buffer identifier.
    def id
      @id
    end
    # returns the final path component or the scratch label.
    def name
      path_value = path
      return '[scratch]' if path_value.empty?
      slash_index = path_value.rindex('/')
      return path_value if slash_index.nil?
      path_value[(slash_index + 1)..-1]
    end
    # returns the buffer size in bytes.
    def length
      bytesize
    end
    # inserts text now or queues it in the active transaction.
    def insert(offset, text)
      if @tx_edits
        @tx_edits << [offset, offset, text.to_s]
      else
        apply_edits([[offset, offset, text.to_s]])
      end
      nil
    end
    # deletes a byte range now or queues it in the active transaction.
    def delete(start, length)
      stop = start + length
      if @tx_edits
        @tx_edits << [start, stop, '']
      else
        apply_edits([[start, stop, '']])
      end
      nil
    end
    # replaces a byte range now or queues it in the active transaction.
    def replace(start, end_off, text)
      if @tx_edits
        @tx_edits << [start, end_off, text.to_s]
      else
        apply_edits([[start, end_off, text.to_s]])
      end
      nil
    end
    # groups edits and applies them once when the block completes.
    def transaction
      return yield(self) unless @tx_edits.nil?
      @tx_edits = []
      begin
        result = yield(self)
        pending = @tx_edits
        @tx_edits = nil
        apply_edits(pending) unless pending.empty?
        result
      ensure
        @tx_edits = nil
      end
    end
    # returns all lines or yields each line with its index.
    def each_line
      count = line_count
      line_index = 0
      unless block_given?
        lines = []
        while line_index < count
          lines << line(line_index)
          line_index += 1
        end
        return lines
      end
      while line_index < count
        yield(line(line_index), line_index)
        line_index += 1
      end
      self
    end
  end
  class Selection
    # initializes an immutable snapshot of one buffer selection.
    def initialize(buffer_id, anchor, head)
      @buffer_id = buffer_id.to_i
      @anchor = anchor.to_i
      @head = head.to_i
    end
    # returns the buffer identifier.
    def buffer_id
      @buffer_id
    end
    # returns the selection anchor.
    def anchor
      @anchor
    end
    # returns the selection head.
    def head
      @head
    end
    # returns the lower selection endpoint.
    def start
      if @anchor < @head
        @anchor
      else
        @head
      end
    end
    # returns the upper selection endpoint.
    def end
      if @anchor < @head
        @head
      else
        @anchor
      end
    end
    # returns the selection size in bytes.
    def length
      self.end - self.start
    end
    # reports whether both selection endpoints are equal.
    def empty?
      @anchor == @head
    end
    # returns the selected buffer text.
    def text
      Buffer.new(@buffer_id).slice(self.start, length)
    end
  end
  class View
    # initializes the view handle.
    def initialize(id)
      @id = id.to_i
    end
    # returns the view identifier.
    def id
      @id
    end
    # replaces each selection with the block result.
    def replace_selections
      selection_list = selections
      return self if selection_list.empty?
      edits = []
      selection_list.each do |selection|
        replacement = yield(selection.text, selection)
        edits << [selection.start, selection.end, replacement.to_s] unless replacement.nil?
      end
      buffer.apply_edits(edits) unless edits.empty?
      self
    end
  end
  class Event
    # initializes an event snapshot from host values.
    def initialize(kind, buffer_id, view_id, path)
      @kind = kind
      @buffer_id = buffer_id.to_i
      @view_id = view_id.to_i
      @path = path.to_s
    end
    # returns the event kind.
    def kind
      @kind
    end
    # returns the buffer identifier.
    def buffer_id
      @buffer_id
    end
    # returns the view identifier.
    def view_id
      @view_id
    end
    # returns the event path.
    def path
      @path
    end
    # returns the event buffer when one is available.
    def buffer
      return nil if @buffer_id == 0
      Buffer.new(@buffer_id)
    end
    # returns the event path as a string.
    def to_s
      @path
    end
    # returns the event path for string coercion.
    def to_str
      @path
    end
  end
  class Plugin
    # initializes the plugin metadata snapshot.
    def initialize(id, name, version, description)
      @id = id.to_i
      @name = name.to_s
      @version = version.to_s
      @description = description.to_s
    end
    # returns the plugin identifier.
    def id
      @id
    end
    # returns the plugin name.
    def name
      @name
    end
    # returns the plugin version.
    def version
      @version
    end
    # returns the plugin description.
    def description
      @description
    end
    # registers a command through the host API.
    def command(command_name, &block)
      Novus.command(command_name, &block)
    end
    # registers a key mapping through the host API.
    def map(mode, key, command = nil, &block)
      Novus.map(mode, key, command, &block)
    end
    # registers an event callback through the host API.
    def on(event_symbol, &block)
      Novus.on(event_symbol, &block)
    end
  end
end
class String
  alias __novus_orig_plus +
  # concatenates event paths using their string representation.
  def +(other)
    if other.is_a?(Novus::Event)
      __novus_orig_plus(other.to_str)
    else
      __novus_orig_plus(other)
    end
  end
end
