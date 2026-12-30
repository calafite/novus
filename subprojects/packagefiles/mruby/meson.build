# author: Walter Linhares
# created: 2026-12-28
# modified: 2026-12-29

project(
    'mruby',
    'c',
    version: '4.1.1',
    license: 'MIT',
    default_options: [
        'c_std=c11',
        'warning_level=0',
        'werror=false',
    ],
)

ruby = find_program('ruby', required: true)
bison = find_program('bison', required: true)
rake = find_program('rake', required: false)
ar_prog = find_program('ar', required: true)
cc = meson.get_compiler('c')
m_dep = cc.find_library('m', required: false)

buildtype = get_option('buildtype')
mrb_cflags = []
mrb_ldflags = []

if buildtype == 'release'
    mrb_cflags += ['-O3', '-DNDEBUG']
elif buildtype == 'minsize'
    mrb_cflags += ['-Os', '-DNDEBUG']
elif buildtype == 'debugoptimized'
    mrb_cflags += ['-O2', '-g']
else
    mrb_cflags += ['-O0', '-g']
endif

sanitize_opt = get_option('b_sanitize')
sanitize_list = []
if sanitize_opt != 'none' and sanitize_opt != ''
    sanitize_list = sanitize_opt.split(',')
endif

if sanitize_list.length() > 0
    san_flag = '-fsanitize=' + ','.join(sanitize_list)
    mrb_cflags += [san_flag, '-fno-omit-frame-pointer']
    mrb_ldflags += [san_flag]
endif

if rake.found()
    rake_path = rake.full_path()
else
    rake_path = meson.current_source_dir() / 'minirake'
endif

mrb_out_root = meson.current_build_dir() / 'mruby_out'
mrb_inc_dir = mrb_out_root / 'host' / 'include'
mrb_config = meson.current_source_dir() / 'build_config' / 'novus.rb'
mrb_helper = meson.current_source_dir() / 'build_mruby.rb'

cc_cmd = cc.cmd_array()[0]
cc_extra = []
foreach arg : cc.cmd_array()
    if arg != cc_cmd
        cc_extra += [arg]
    endif
endforeach
mrb_cflags = cc_extra + mrb_cflags

mruby_lib = custom_target(
    'mruby_lib',
    output: ['libmruby.a', 'mruby.h'],
    command: [
        ruby,
        mrb_helper,
        meson.current_source_dir(),
        mrb_config,
        mrb_out_root,
        '@OUTPUT0@',
        '@OUTPUT1@',
        cc_cmd,
        ar_prog.full_path(),
        bison.full_path(),
        ' '.join(mrb_cflags),
        ' '.join(mrb_ldflags),
        rake_path,
    ],
    depend_files: files('build_config/novus.rb', 'build_mruby.rb'),
    build_by_default: true,
    console: false,
)

mruby_dep = declare_dependency(
    sources: [mruby_lib[1]],
    compile_args: ['-isystem', mrb_inc_dir, '-DMRB_USE_DEBUG_HOOK'],
    link_args: [mruby_lib[0].full_path()],
    dependencies: [m_dep],
)
meson.override_dependency('mruby', mruby_dep)
