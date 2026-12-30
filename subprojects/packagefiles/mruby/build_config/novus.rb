# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

# frozen_string_literal: true

require 'shellwords'

MRUBY_GEMS = %w[
  mruby-compiler
  mruby-eval
  mruby-metaprog
  mruby-string-ext
  mruby-array-ext
  mruby-hash-ext
  mruby-enumerator
  mruby-numeric-ext
  mruby-sprintf
  mruby-error
  mruby-proc-ext
  mruby-symbol-ext
].freeze

MRuby::Build.new('host', ENV.fetch('MRUBY_BUILD_DIR')) do |config|
  compiler = ENV.fetch('MRB_CC', 'cc')
  if compiler.include?('clang')
    config.toolchain :clang
  else
    config.toolchain :gcc
  end

  config.cc.command = compiler
  config.linker.command = compiler
  config.archiver.command = ENV.fetch('MRB_AR', 'ar')
  config.yacc.command = ENV.fetch('MRB_YACC', 'bison')

  cflags = Shellwords.split(ENV.fetch('MRB_CFLAGS', ''))
  ldflags = Shellwords.split(ENV.fetch('MRB_LDFLAGS', ''))
  config.cc.flags.concat(cflags)
  config.linker.flags.concat(ldflags)
  config.cc.flags << '-fPIC'
  config.cc.flags << '-w'
  config.cc.defines << 'MRB_NO_STDIO'
  # changes the layout of mrb_state, so meson.build passes it to users of the header too.
  config.cc.defines << 'MRB_USE_DEBUG_HOOK'

  MRUBY_GEMS.each do |gem_name|
    config.gem core: gem_name
  end
end
