# author: Walter Linhares
# created: 2026-12-29
# modified: 2026-12-29

# frozen_string_literal: true

require 'etc'
require_relative 'support'

workers = ENV.fetch('MT_CPU', Etc.nprocessors).to_i
workers = 1 if workers < 1
Minitest.parallel_executor = Minitest::Parallel::Executor.new(workers)

Dir.glob(File.join(__dir__, '*_test.rb')).sort.each do |test_file|
  require test_file
end
