project(
    'tree-sitter',
    'c',
    version: '0.25.9',
    license: 'MIT',
    default_options: [
        'c_std=c11',
        'warning_level=0',
        'werror=false',
    ],
)

cc = meson.get_compiler('c')

ts_args = ['-D_POSIX_C_SOURCE=200112L', '-D_DEFAULT_SOURCE', '-D_BSD_SOURCE', '-D_DARWIN_C_SOURCE']

ts_lib = static_library(
    'tree-sitter',
    'lib/src/lib.c',
    include_directories: include_directories('lib/src', 'lib/src/wasm', 'lib/include'),
    c_args: ts_args,
    override_options: ['c_std=c11', 'warning_level=0', 'werror=false'],
)

tree_sitter_dep = declare_dependency(
    link_with: ts_lib,
    include_directories: include_directories('lib/include', is_system: true),
)
meson.override_dependency('tree-sitter', tree_sitter_dep)
