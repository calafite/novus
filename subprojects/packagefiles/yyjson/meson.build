project(
    'yyjson',
    'c',
    version: '0.13.0',
    license: 'MIT',
    default_options: [
        'c_std=c11',
        'warning_level=0',
        'werror=false',
    ],
)

yyjson_lib = static_library(
    'yyjson',
    'src/yyjson.c',
    include_directories: include_directories('src'),
    override_options: ['c_std=c11', 'warning_level=0', 'werror=false'],
)

yyjson_dep = declare_dependency(
    link_with: yyjson_lib,
    include_directories: include_directories('src', is_system: true),
)
meson.override_dependency('yyjson', yyjson_dep)
