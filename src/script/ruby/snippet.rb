# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-30

# frozen_string_literal: true

# snippet definitions and the read-only host primitives they build on.
module Novus
  # the language half of the buffer handle.
  class Buffer
    # returns the language name used to match snippets, or nil when the
    # buffer is unclassified.
    def language
      Novus.__language(@id)
    end
  end

  # the argument of a snippet block, describing where the text will go.
  class Expansion
    # stands for the cursor until the text is split. it holds a NUL, which the
    # editor rejects in snippet text, so file contents cannot collide with it.
    CURSOR = "\0novus:cursor\0"

    # formats the local time with strftime directives.
    def time(format)
      Novus.time(format)
    end

    # returns the mark for where the cursor should end up.
    def cursor
      CURSOR
    end

    # returns the path of the current buffer, or nil for a scratch buffer.
    def path
      name = Novus.buffer.path
      name unless name.nil? || name.empty?
    end

    # returns the file name of the current buffer, or nil for a scratch buffer.
    def file
      path&.split('/')&.last
    end

    # returns the file name without its last extension, or nil.
    def stem
      name = file
      name && Novus.__stem(name)
    end

    # returns the language of the current buffer, or nil.
    def language
      Novus.buffer.language
    end

    # runs the block and returns the text and the byte offset of the cursor.
    def render(&block)
      text = block.call(self)
      raise TypeError, 'snippet block must return a String' unless text.is_a?(String)

      split_cursor(text)
    end

    private

    # cuts the cursor mark out of the text and returns both parts of the result.
    def split_cursor(text)
      before, after = text.split(CURSOR, 2)
      return [text, text.bytesize] if after.nil?
      raise 'a snippet can mark only one cursor position' if after.include?(CURSOR)

      [before + after, before.bytesize]
    end
  end

  # defines a snippet accepted by typing @name. language is a language name or
  # a list of them, and nil offers it everywhere. the block receives an
  # Expansion and returns the text to insert. a newer definition of the same
  # name and language wins.
  def self.snippet(name, language: nil, detail: '', &block)
    raise ArgumentError, 'snippet needs a block' unless block

    languages = [language || ''].flatten.map(&:to_s)
    callback = __snippet_block(&block)
    __snippet(name.to_s, languages, detail.to_s, &callback)
  end

  # prepares the callback before registration so its closure can be detached first.
  def self.__snippet_block(&block)
    proc { Expansion.new.render(&block) }
  end

  # defines a snippet holding the text of a file, which is read on every
  # accept and inserted literally, minus one trailing newline. the language
  # follows the file extension unless given. a relative path is resolved
  # against the working directory at the time of reading.
  def self.snippet_file(name, path, language: language_for(path), detail: '')
    snippet(name, language: language, detail: detail) { __file_text(path) }
  end

  # the bytes a snippet name may hold.
  NAME_BYTES = 'abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_'.bytes.freeze

  # defines one snippet per file in a directory, named after the file without
  # its extension, with - turned into _. subdirectories, hidden files and
  # backups ending in ~ are ignored, and files whose name is still unusable are
  # reported and skipped.
  def self.snippet_dir(directory)
    list_dir(directory).each do |entry|
      __snippet_entry(directory, entry) unless __ignored_entry?(entry)
    end
    nil
  end

  # reports whether a directory entry is a directory, hidden, or a backup.
  def self.__ignored_entry?(entry)
    entry.start_with?('.') || entry.end_with?('/', '~')
  end

  # defines the snippet of one directory entry, or reports an unusable name.
  def self.__snippet_entry(directory, entry)
    name = __stem(entry).tr('-', '_')
    unless name.bytes.all? { |byte| NAME_BYTES.include?(byte) }
      return error("snippet_dir: skipped #{entry}: invalid name")
    end

    snippet_file(name, "#{directory}/#{entry}")
  end

  # reads a file as snippet text, without its last newline.
  def self.__file_text(path)
    text = read(path)
    raise "#{path}: file contains NUL" if text.include?("\0")

    if text.end_with?("\r\n")
      text.byteslice(0, text.bytesize - 2)
    elsif text.end_with?("\n")
      text.byteslice(0, text.bytesize - 1)
    else
      text
    end
  end

  # returns a file name without its last extension.
  def self.__stem(file)
    dot = file.rindex('.')
    dot&.positive? ? file[0, dot] : file
  end

  # returns the names in a directory in sorted order. names of directories
  # end with a slash.
  def self.list_dir(path)
    __list_dir(path).split("\0")
  end
end
