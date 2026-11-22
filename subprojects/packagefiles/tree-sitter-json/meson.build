project(
    'tree-sitter-json',
    'c',
    version: '0.24.8',
    license: 'MIT',
    default_options: [
        'c_std=c11',
        'warning_level=0',
        'werror=false',
    ],
)

json_module = shared_module(
    'tree-sitter-json',
    'src/parser.c',
    include_directories: include_directories('src'),
    name_prefix: '',
)

json_parser_source = files('src/parser.c')
json_parser_inc = include_directories('src')
