# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

# mruby does not convert operands implicitly when joining strings, so events
# need explicit support. every other operand keeps the native behavior.
class String
  alias __novus_orig_plus +

  # joins this string with another one, or with the path of an event.
  def +(other)
    other = other.to_str if other.is_a?(Novus::Event)
    __novus_orig_plus(other)
  end
end
