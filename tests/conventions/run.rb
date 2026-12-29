# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require_relative 'support'

Dir.glob(File.join(__dir__, '*_test.rb')).sort.each do |test_file|
  require test_file
end
