# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

# editor object model for plugins and the user's startup script. the host
# defines the native methods first; this file adds the parts written in Ruby.
module Novus
  # handle to an open buffer. it stores only the host identifier, so text and
  # path are always read live. offsets and lengths are in bytes.
  class Buffer
    # host identifier of the buffer.
    attr_reader :id

    # size of the buffer in bytes.
    alias length bytesize

    # wraps a host identifier with no transaction open.
    def initialize(id)
      @id = id.to_i
      @pending = nil
    end

    # returns the last path component, or a placeholder for unnamed buffers.
    def name
      full_path = path
      return '[scratch]' if full_path.empty?

      slash = full_path.rindex('/')
      return full_path if slash.nil?

      full_path[(slash + 1)..]
    end

    # inserts text before the byte at offset.
    def insert(offset, text)
      replace(offset, offset, text)
    end

    # deletes length bytes beginning at start.
    def delete(start, length)
      replace(start, start + length, '')
    end

    # replaces the bytes from start up to, but excluding, stop. the edit is
    # queued while a transaction is open and applied at once otherwise.
    def replace(start, stop, text)
      edit = [start, stop, text.to_s]
      if @pending
        @pending << edit
      else
        apply_edits([edit])
      end
      nil
    end

    # applies every edit made in the block together and returns the block
    # result. a nested call joins the open transaction. if the block raises,
    # its edits are discarded.
    def transaction(&block)
      return yield(self) if @pending

      result, edits = collect_edits(&block)
      apply_edits(edits) unless edits.empty?
      result
    end

    # yields each line with its zero-based index and returns the buffer.
    # without a block, returns every line in an array.
    def each_line
      return Array.new(line_count) { |index| line(index) } unless block_given?

      line_count.times { |index| yield(line(index), index) }
      self
    end

    private

    # runs the block with queueing enabled and returns its result with the
    # queued edits. the queue is closed even when the block raises.
    def collect_edits
      @pending = []
      result = yield(self)
      [result, @pending]
    ensure
      @pending = nil
    end
  end

  # snapshot of one selection. the anchor stays fixed while the head moves, so
  # the head may come before the anchor.
  class Selection
    # buffer identifier and the two directed endpoints, in bytes.
    attr_reader :buffer_id, :anchor, :head

    # records the endpoints exactly as the host reports them.
    def initialize(buffer_id, anchor, head)
      @buffer_id = buffer_id.to_i
      @anchor = anchor.to_i
      @head = head.to_i
    end

    # returns the lower endpoint.
    def start
      [@anchor, @head].min
    end

    # returns the upper endpoint, which is excluded from the selection.
    def end
      [@anchor, @head].max
    end

    # returns the size of the selection in bytes.
    def length
      self.end - start
    end

    # reports whether the selection covers no text.
    def empty?
      @anchor == @head
    end

    # reads the selected text from the live buffer.
    def text
      Buffer.new(@buffer_id).slice(start, length)
    end
  end

  # handle to an editor view, which shows one buffer and owns its selections.
  class View
    # host identifier of the view.
    attr_reader :id

    # wraps a host identifier.
    def initialize(id)
      @id = id.to_i
    end

    # yields the text and the selection for each selection, then replaces them
    # all in one edit. a nil block result leaves that selection unchanged.
    def replace_selections
      edits = []
      selections.each do |selection|
        replacement = yield(selection.text, selection)
        next if replacement.nil?

        edits << [selection.start, selection.end, replacement.to_s]
      end
      buffer.apply_edits(edits) unless edits.empty?
      self
    end
  end

  # snapshot of a workspace event. it converts to its path, so callbacks can
  # treat the event as a string.
  class Event
    # event name, host identifiers and file path.
    attr_reader :kind, :buffer_id, :view_id, :path

    # explicit and implicit string conversions both give the path.
    alias to_s path
    alias to_str path

    # records the values reported by the host.
    def initialize(kind, buffer_id, view_id, path)
      @kind = kind
      @buffer_id = buffer_id.to_i
      @view_id = view_id.to_i
      @path = path.to_s
    end

    # returns the related buffer, or nil when the event has none.
    def buffer
      return nil if @buffer_id.zero?

      Buffer.new(@buffer_id)
    end
  end

  # plugin handle passed to the declaration block. the host ties everything
  # registered during that block to the plugin and removes it on unload.
  class Plugin
    # host identifier and the declared metadata.
    attr_reader :id, :name, :version, :description

    # records the metadata from the plugin declaration.
    def initialize(id, name, version, description)
      @id = id.to_i
      @name = name.to_s
      @version = version.to_s
      @description = description.to_s
    end

    # registers an editor command that runs the block.
    def command(name, &block)
      Novus.command(name, &block)
    end

    # maps a key in a mode to an editor command or to the block.
    def map(mode, key, command = nil, &block)
      Novus.map(mode, key, command, &block)
    end

    # runs the block each time the named event occurs.
    def on(event, &block)
      Novus.on(event, &block)
    end
  end
end
