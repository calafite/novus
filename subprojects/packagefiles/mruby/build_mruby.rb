# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

require 'fileutils'

src_dir, config_path, out_root, out_lib, out_hdr, cc_cmd, ar_cmd, yacc_cmd, cflags, ldflags, rake_cmd = ARGV

env = {
  'MRUBY_CONFIG' => config_path,
  'MRUBY_BUILD_DIR' => out_root,
  'MRB_CC' => cc_cmd,
  'MRB_AR' => ar_cmd,
  'MRB_YACC' => yacc_cmd,
  'MRB_CFLAGS' => cflags,
  'MRB_LDFLAGS' => ldflags,
}

target_lib = File.join(out_root, 'host', 'lib', 'libmruby.a')
target_hdr = File.join(out_root, 'host', 'include', 'mruby.h')

cmd = if File.basename(rake_cmd) == 'minirake'
        [RbConfig.ruby, rake_cmd, '-C', src_dir, target_lib]
      else
        [rake_cmd, '-C', src_dir, target_lib]
      end

ok = system(env, *cmd)
abort('mruby build failed') unless ok

FileUtils.mkdir_p(File.dirname(out_lib))
FileUtils.cp(target_lib, out_lib)
FileUtils.cp(target_hdr, out_hdr)
