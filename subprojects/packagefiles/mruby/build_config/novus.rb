# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

MRuby::Build.new('host', ENV.fetch('MRUBY_BUILD_DIR')) do |conf|
  cc_cmd = ENV.fetch('MRB_CC', 'cc')
  if cc_cmd.include?('clang')
    conf.toolchain :clang
  else
    conf.toolchain :gcc
  end

  conf.cc.command = cc_cmd
  conf.linker.command = cc_cmd
  conf.archiver.command = ENV.fetch('MRB_AR', 'ar')
  conf.yacc.command = ENV.fetch('MRB_YACC', 'bison')

  require 'shellwords'
  cflags = Shellwords.split(ENV.fetch('MRB_CFLAGS', ''))
  ldflags = Shellwords.split(ENV.fetch('MRB_LDFLAGS', ''))
  conf.cc.flags.concat(cflags)
  conf.linker.flags.concat(ldflags)
  conf.cc.flags << '-fPIC'
  conf.cc.flags << '-w'
  conf.cc.defines << 'MRB_NO_STDIO'

  conf.gem core: 'mruby-compiler'
  conf.gem core: 'mruby-eval'
  conf.gem core: 'mruby-metaprog'
  conf.gem core: 'mruby-string-ext'
  conf.gem core: 'mruby-array-ext'
  conf.gem core: 'mruby-hash-ext'
  conf.gem core: 'mruby-enumerator'
  conf.gem core: 'mruby-numeric-ext'
  conf.gem core: 'mruby-sprintf'
  conf.gem core: 'mruby-error'
  conf.gem core: 'mruby-proc-ext'
  conf.gem core: 'mruby-symbol-ext'
end
