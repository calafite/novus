# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-31

# frozen_string_literal: true

require 'fileutils'
require 'rbconfig'
require 'shellwords'

# builds the environment mapping passed to the mruby rake invocation.
def build_env(config_path, out_root, compiler, archiver, parser, cflags, ldflags)
  {
    'MRUBY_CONFIG' => config_path,
    'MRUBY_BUILD_DIR' => out_root,
    'MRB_CC' => compiler,
    'MRB_AR' => archiver,
    'MRB_YACC' => parser,
    'MRB_CFLAGS' => cflags,
    'MRB_LDFLAGS' => ldflags
  }
end

# constructs the rake or minirake command line for the target library.
def rake_command(rake_path, source_dir, target_lib)
  if File.basename(rake_path) == 'minirake'
    [RbConfig.ruby, rake_path, '-C', source_dir, target_lib]
  else
    [rake_path, '-C', source_dir, target_lib]
  end
end

# copies the built mruby archive and header to their meson output paths.
def copy_outputs(target_lib, target_header, output_lib, output_header)
  FileUtils.mkdir_p(File.dirname(output_lib))
  FileUtils.cp(target_lib, output_lib)
  FileUtils.cp(target_header, output_header)
end

# orchestrates the mruby build and installs the generated artifacts.
def run(argv)
  source_dir, config_path, out_root, output_lib, output_header,
    archiver, parser, cflags, ldflags, rake_path, *compiler_args = argv

  compiler = Shellwords.join(compiler_args)
  environment = build_env(config_path, out_root, compiler, archiver, parser, cflags, ldflags)
  target_lib = File.join(out_root, 'host', 'lib', 'libmruby.a')
  target_header = File.join(out_root, 'host', 'include', 'mruby.h')
  command = rake_command(rake_path, source_dir, target_lib)

  succeeded = system(environment, *command)
  abort('mruby build failed') unless succeeded

  copy_outputs(target_lib, target_header, output_lib, output_header)
end

run(ARGV)
