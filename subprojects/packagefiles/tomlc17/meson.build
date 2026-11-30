project(
    'tomlc17',
    'c',
    version: 'R261116',
    license: 'MIT',
    default_options: [
        'c_std=c17',
        'warning_level=0',
        'werror=false',
    ],
)

tomlc17_lib = static_library(
    'tomlc17',
    'src/tomlc17.c',
    include_directories: include_directories('src'),
    override_options: ['c_std=c17', 'warning_level=0', 'werror=false'],
)

tomlc17_dep = declare_dependency(
    link_with: tomlc17_lib,
    include_directories: include_directories('src', is_system: true),
)
meson.override_dependency('tomlc17', tomlc17_dep)
