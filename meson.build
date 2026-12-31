# author: Walter Linhares
# created: 2026-09-04
# modified: 2026-12-31

project(
    'novus',
    'c',
    version: '0.3.1',
    meson_version: '>=1.9.2',
    default_options: [
        'c_std=c23',
        'buildtype=release',
        'b_ndebug=if-release',
        'warning_level=3',
        'werror=true',
    ],
)

cc = meson.get_compiler('c')

c23_probe = '''
#include <stddef.h>
#include <stdint.h>

typedef enum : uint8_t {
    PROBE_ZERO = 0,
    PROBE_ONE = 1,
} ProbeKind;

constexpr uint32_t PROBE_CONST = 42;

[[nodiscard]] static bool probe_check(void* ptr) {
    return ptr == nullptr && PROBE_CONST == 42;
}

int main(void) {
    ProbeKind kind = PROBE_ONE;
    void* ptr = nullptr;
    if (kind == PROBE_ONE && probe_check(ptr)) {
        return 0;
    }
    return 1;
}
'''

if not cc.compiles(c23_probe, args: ['-std=c23'], name: 'C23 language support')
    error('Novus requires a C23 compiler supporting constexpr, fixed-width enums, nullptr, and [[nodiscard]] (GCC 14+ or Clang 20+).')
endif

project_c_args = cc.get_supported_arguments([
    '-Wpedantic',
    '-Wconversion',
    '-Wsign-conversion',
    '-Wshadow',
    '-Wcast-qual',
    '-Wstrict-prototypes',
    '-Wmissing-prototypes',
    '-Wmissing-declarations',
    '-Wold-style-definition',
    '-Wredundant-decls',
    '-Wnested-externs',
    '-Wswitch-enum',
    '-Wdouble-promotion',
    '-Wfloat-equal',
    '-Wformat=2',
    '-Wundef',
    '-Wnull-dereference',
    '-Wwrite-strings',
    '-Wpointer-arith',
    '-Wbad-function-cast',
    '-Wvla',
    '-Winit-self',
    '-Wimplicit-fallthrough',
    '-Wduplicated-cond',
    '-Wduplicated-branches',
    '-Wlogical-op',
    '-Walloc-zero',
    '-Wtrampolines',
    '-Wstrict-overflow=5',
    '-Wcomma',
    '-Wconditional-uninitialized',
    '-Wshorten-64-to-32',
    '-Wshift-sign-overflow',
    '-fvisibility=hidden',
]) + ['-D_POSIX_C_SOURCE=200809L']

add_project_arguments(project_c_args, language: 'c')

inc_src = include_directories('src')
inc_core_public = include_directories('src/core/include')
inc_git_public = include_directories('src/git/include')
inc_text_public = include_directories('src/text/include')
inc_text_private = include_directories('src/text/src')
inc_buffer_public = include_directories('src/buffer/include')
inc_buffer_private = include_directories('src/buffer/src')
inc_regex_public = include_directories('src/regex/include')
inc_regex_private = include_directories('src/regex/src')
inc_selection_public = include_directories('src/selection/include')
inc_syntax_public = include_directories('src/syntax/include')
inc_syntax_private = include_directories('src/syntax/src')
inc_grammar_public = include_directories('src/grammar/include')
inc_grammar_private = include_directories('src/grammar/src')
inc_term_public = include_directories('src/term/include')
inc_ui_public = include_directories('src/ui/include')
inc_lsp_public = include_directories('src/lsp/include')
inc_lsp_private = include_directories('src/lsp/src')
inc_config_public = include_directories('src/config/include')
inc_config_private = include_directories('src/config/src')
inc_script_public = include_directories('src/script/include')
inc_editor_public = include_directories('src/editor/include')
inc_editor_private = include_directories('src/editor/src')

novus_core_base = static_library(
    'novus_core_base',
    [
        'src/core/src/allocator.c',
        'src/core/src/arena.c',
        'src/core/src/byte_buffer.c',
        'src/core/src/clock.c',
        'src/core/src/dl.c',
        'src/core/src/fs.c',
        'src/core/src/mem.c',
        'src/core/src/pages.c',
        'src/core/src/proc.c',
        'src/core/src/scheduler.c',
        'src/core/src/slab.c',
        'src/core/src/slice.c',
    ],
    include_directories: inc_core_public,
)

novus_core_base_dep = declare_dependency(
    link_with: novus_core_base,
    include_directories: inc_core_public,
)

novus_git = static_library(
    'novus_git',
    [
        'src/git/src/gitdiff.c',
    ],
    include_directories: inc_git_public,
    dependencies: [novus_core_base_dep],
)

novus_git_dep = declare_dependency(
    link_with: novus_git,
    include_directories: inc_git_public,
    dependencies: [novus_core_base_dep],
)

novus_text = static_library(
    'novus_text',
    [
        'src/text/src/ucd_tables.c',
        'src/text/src/utf8.c',
        'src/text/src/grapheme.c',
        'src/text/src/width.c',
    ],
    include_directories: [inc_text_public, inc_text_private],
    dependencies: [novus_core_base_dep],
)

novus_text_dep = declare_dependency(
    link_with: novus_text,
    include_directories: inc_text_public,
    dependencies: [novus_core_base_dep],
)

novus_text_test_dep = declare_dependency(
    link_with: novus_text,
    include_directories: [inc_text_public, inc_text_private],
    dependencies: [novus_core_base_dep],
)

novus_buffer = static_library(
    'novus_buffer',
    [
        'src/buffer/src/change.c',
        'src/buffer/src/store.c',
        'src/buffer/src/piece_tree.c',
        'src/buffer/src/piece_tree_avl.c',
        'src/buffer/src/piece_tree_batch.c',
        'src/buffer/src/piece_tree_query.c',
        'src/buffer/src/undo.c',
        'src/buffer/src/buffer.c',
        'src/buffer/src/buffer_batch.c',
        'src/buffer/src/buffer_file.c',
        'src/buffer/src/buffer_save.c',
        'src/buffer/src/buffer_text_source.c',
        'src/buffer/src/text_source.c',
    ],
    include_directories: [inc_buffer_public, inc_buffer_private],
    dependencies: [novus_core_base_dep, novus_text_dep],
)

novus_buffer_dep = declare_dependency(
    link_with: novus_buffer,
    include_directories: inc_buffer_public,
    dependencies: [novus_core_base_dep, novus_text_dep],
)

novus_buffer_test_dep = declare_dependency(
    link_with: novus_buffer,
    include_directories: [inc_buffer_public, inc_buffer_private],
    dependencies: [novus_core_base_dep, novus_text_dep],
)

novus_regex = static_library(
    'novus_regex',
    [
        'src/regex/src/parse.c',
        'src/regex/src/compile.c',
        'src/regex/src/pikevm.c',
        'src/regex/src/regex.c',
    ],
    include_directories: [inc_regex_public, inc_regex_private],
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep],
)

novus_regex_dep = declare_dependency(
    link_with: novus_regex,
    include_directories: inc_regex_public,
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep],
)

novus_selection = static_library(
    'novus_selection',
    [
        'src/selection/src/selection.c',
        'src/selection/src/cursor.c',
        'src/selection/src/edit.c',
        'src/selection/src/scan.c',
        'src/selection/src/word.c',
        'src/selection/src/motion.c',
        'src/selection/src/geometry.c',
        'src/selection/src/textobj.c',
        'src/selection/src/surround.c',
    ],
    include_directories: inc_selection_public,
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep],
)

novus_selection_dep = declare_dependency(
    link_with: novus_selection,
    include_directories: inc_selection_public,
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep],
)

novus_syntax = static_library(
    'novus_syntax',
    [
        'src/syntax/src/state_table.c',
        'src/syntax/src/language_defaults.c',
        'src/syntax/src/lex.c',
        'src/syntax/src/lex_c.c',
        'src/syntax/src/lex_diff.c',
        'src/syntax/src/lex_generic.c',
        'src/syntax/src/lex_generic_langs.c',
        'src/syntax/src/lex_json.c',
        'src/syntax/src/lex_markdown.c',
        'src/syntax/src/lex_shell.c',
        'src/syntax/src/lex_toml.c',
        'src/syntax/src/syntax.c',
    ],
    include_directories: [inc_syntax_public, inc_syntax_private],
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep],
)

novus_syntax_dep = declare_dependency(
    link_with: novus_syntax,
    include_directories: inc_syntax_public,
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep],
)

novus_syntax_test_dep = declare_dependency(
    link_with: novus_syntax,
    include_directories: [inc_syntax_public, inc_syntax_private],
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep],
)

dl_dep = cc.find_library('dl', required: false)

ts_feature = get_option('treesitter')
ts_sub = subproject('tree-sitter', required: ts_feature)
ts_dep = ts_sub.found() ? ts_sub.get_variable('tree_sitter_dep') : dependency('', required: false)

grammar_sources = [
    'src/grammar/src/catalog.c',
    'src/grammar/src/registry.c',
]
if ts_dep.found()
    grammar_sources += [
        'src/grammar/src/ast_select.c',
        'src/grammar/src/highlight.c',
        'src/grammar/src/load.c',
        'src/grammar/src/parse.c',
    ]
else
    grammar_sources += ['src/grammar/src/stub.c']
endif

novus_grammar = static_library(
    'novus_grammar',
    grammar_sources,
    include_directories: [inc_grammar_public, inc_grammar_private],
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_syntax_dep, ts_dep, dl_dep],
)

novus_grammar_dep = declare_dependency(
    link_with: novus_grammar,
    include_directories: inc_grammar_public,
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_syntax_dep, ts_dep, dl_dep],
)

novus_grammar_test_dep = declare_dependency(
    link_with: novus_grammar,
    include_directories: [inc_grammar_public, inc_grammar_private],
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_syntax_dep, ts_dep, dl_dep],
)

toml_feature = get_option('languages_toml')
toml_sub = subproject('tomlc17', required: toml_feature)
toml_dep = toml_sub.found() ? toml_sub.get_variable('tomlc17_dep') : dependency('', required: false)

config_sources = [
    'src/config/src/toml_doc.c',
    'src/config/src/langconf.c',
    'src/config/src/config.c',
    'src/config/src/format.c',
]
if toml_dep.found()
    config_sources += ['src/config/src/toml_lib.c']
else
    config_sources += ['src/config/src/toml_stub.c']
endif

lsp_feature = get_option('lsp')
yy_sub = subproject('yyjson', required: lsp_feature)
yy_dep = yy_sub.found() ? yy_sub.get_variable('yyjson_dep') : dependency('', required: false)

lsp_sources = [
    'src/lsp/src/encoding.c',
    'src/lsp/src/jsonw.c',
    'src/lsp/src/frame.c',
    'src/lsp/src/mirror.c',
    'src/lsp/src/diag.c',
    'src/lsp/src/overlay.c',
    'src/lsp/src/doc.c',
    'src/lsp/src/uri.c',
    'src/lsp/src/ui.c',
]
if yy_dep.found()
    lsp_sources += [
        'src/lsp/src/json.c',
        'src/lsp/src/server.c',
        'src/lsp/src/host_lifecycle.c',
        'src/lsp/src/host_sync.c',
        'src/lsp/src/host_dispatch.c',
        'src/lsp/src/markup.c',
        'src/lsp/src/feature.c',
        'src/lsp/src/feature_nav.c',
        'src/lsp/src/feature_complete.c',
        'src/lsp/src/feature_edit.c',
        'src/lsp/src/feature_overlay.c',
    ]
else
    lsp_sources += ['src/lsp/src/stub.c']
endif

novus_term = static_library(
    'novus_term',
    [
        'src/term/src/osc52.c',
        'src/term/src/input.c',
        'src/term/src/grid.c',
        'src/term/src/layout.c',
        'src/term/src/layout_paint.c',
        'src/term/src/tty_signal.c',
        'src/term/src/tty.c',
    ],
    include_directories: inc_term_public,
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep],
)

novus_term_dep = declare_dependency(
    link_with: novus_term,
    include_directories: inc_term_public,
    dependencies: [novus_core_base_dep, novus_text_dep],
)

novus_lsp = static_library(
    'novus_lsp',
    lsp_sources,
    include_directories: [inc_lsp_public, inc_lsp_private],
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, yy_dep],
    c_args: ['-DNOVUS_VERSION="' + meson.project_version() + '"'],
)

novus_lsp_dep = declare_dependency(
    link_with: novus_lsp,
    include_directories: inc_lsp_public,
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, yy_dep],
)

novus_lsp_test_dep = declare_dependency(
    link_with: novus_lsp,
    include_directories: [inc_lsp_public, inc_lsp_private],
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, yy_dep],
)

novus_ui = static_library(
    'novus_ui',
    [
        'src/ui/src/ui_options.c',
        'src/ui/src/icons.c',
        'src/ui/src/paint.c',
        'src/ui/src/githead.c',
        'src/ui/src/hit_map.c',
        'src/ui/src/theme.c',
        'src/ui/src/tabline.c',
        'src/ui/src/statusline.c',
        'src/ui/src/gitignore.c',
        'src/ui/src/file_tree.c',
        'src/ui/src/tree_view.c',
    ],
    include_directories: inc_ui_public,
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_syntax_dep, novus_term_dep],
)

novus_ui_dep = declare_dependency(
    link_with: novus_ui,
    include_directories: inc_ui_public,
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_syntax_dep, novus_term_dep],
)

novus_config = static_library(
    'novus_config',
    config_sources,
    include_directories: [inc_config_public, inc_config_private],
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep, novus_grammar_dep, novus_lsp_dep, novus_term_dep, novus_ui_dep, toml_dep],
)

novus_config_dep = declare_dependency(
    link_with: novus_config,
    include_directories: inc_config_public,
    dependencies: [novus_core_base_dep, novus_text_dep, novus_buffer_dep, novus_grammar_dep, novus_lsp_dep, novus_term_dep, novus_ui_dep, toml_dep],
)

mruby_feature = get_option('mruby')
mruby_sub = subproject('mruby', required: mruby_feature)
mruby_dep = mruby_sub.found() ? mruby_sub.get_variable('mruby_dep') : dependency('', required: false)

script_sources = []
script_includes = [inc_script_public]
if mruby_dep.found()
    prelude_python = find_program('python3')
    generated_prelude = custom_target(
        'mruby_prelude',
        input: files(
            'src/script/ruby/prelude.rb',
            'src/script/ruby/snippet.rb',
            'src/script/ruby/string.rb',
        ),
        output: 'mruby_prelude.h',
        command: [
            prelude_python,
            files('tools/generate_prelude.py'),
            '--output',
            '@OUTPUT@',
            '@INPUT@',
        ],
        depend_files: files('tools/generate_prelude.py'),
    )
    script_includes += [include_directories('.')]
    script_sources += [
        generated_prelude,
        'src/script/src/mruby_vm.c',
        'src/script/src/mruby_budget.c',
        'src/script/src/mruby_api.c',
        'src/script/src/mruby_host.c',
        'src/script/src/mruby_snippet.c',
    ]
else
    script_sources += ['src/script/src/stub.c']
endif

novus_script = static_library(
    'novus_script',
    script_sources,
    include_directories: script_includes,
    dependencies: [novus_core_base_dep, mruby_dep],
)

novus_script_dep = declare_dependency(
    link_with: novus_script,
    include_directories: inc_script_public,
    dependencies: [novus_core_base_dep, mruby_dep],
)

novus_editor = static_library(
    'novus_editor',
    [
        'src/editor/src/config_bridge.c',
        'src/editor/src/registers.c',
        'src/editor/src/keymap.c',
        'src/editor/src/edit_ops.c',
        'src/editor/src/command.c',
        'src/editor/src/insert.c',
        'src/editor/src/session.c',
        'src/editor/src/workspace_language.c',
        'src/editor/src/workspace_buffers.c',
        'src/editor/src/workspace_views.c',
        'src/editor/src/split_tree.c',
        'src/editor/src/workspace.c',
        'src/editor/src/ws_bus.c',
        'src/editor/src/overlay.c',
        'src/editor/src/job.c',
        'src/editor/src/filter_exec.c',
        'src/editor/src/filter.c',
        'src/editor/src/relex.c',
        'src/editor/src/search.c',
        'src/editor/src/structural.c',
        'src/editor/src/msgbuf.c',
        'src/editor/src/feedback.c',
        'src/editor/src/grammar_cmd.c',
        'src/editor/src/grammar_install.c',
        'src/editor/src/lsp_bridge.c',
        'src/editor/src/lsp_cmd.c',
        'src/editor/src/plugin_cmd.c',
        'src/editor/src/plugin_mgr.c',
        'src/editor/src/script_bridge.c',
        'src/editor/src/script_hooks.c',
        'src/editor/src/script_snippets.c',
        'src/editor/src/githunk.c',
        'src/editor/src/gitsigns.c',
        'src/editor/src/jump.c',
        'src/editor/src/textedit.c',
        'src/editor/src/toggle_comment.c',
        'src/editor/src/comp_types.c',
        'src/editor/src/snippet.c',
        'src/editor/src/snippet_text.c',
        'src/editor/src/snippet_accept.c',
        'src/editor/src/comp_paths.c',
        'src/editor/src/words.c',
        'src/editor/src/complete.c',
        'src/editor/src/comp_accept.c',
        'src/editor/src/autopair.c',
        'src/editor/src/popup.c',
        'src/editor/src/popup_render.c',
        'src/editor/src/popup_which_key.c',
        'src/editor/src/tree.c',
        'src/editor/src/tree_ops.c',
        'src/editor/src/ex_complete.c',
        'src/editor/src/ex_parse.c',
        'src/editor/src/ex_options.c',
        'src/editor/src/cmd_registry.c',
        'src/editor/src/ex_commands.c',
        'src/editor/src/inspect.c',
        'src/editor/src/ex_rc.c',
        'src/editor/src/editor_dispatch.c',
        'src/editor/src/editor.c',
        'src/editor/src/picker.c',
        'src/editor/src/picker_match.c',
        'src/editor/src/picker_preview.c',
        'src/editor/src/picker_scan.c',
        'src/editor/src/grep.c',
        'src/editor/src/keyhelp.c',
        'src/editor/src/mouse.c',
        'src/editor/src/highlight_composite.c',
        'src/editor/src/render_gutter.c',
        'src/editor/src/render_spans.c',
        'src/editor/src/render_status.c',
        'src/editor/src/render_chrome.c',
        'src/editor/src/render_frame.c',
        'src/editor/src/app.c',
    ],
    include_directories: [inc_editor_public, inc_editor_private],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_dep, novus_config_dep, novus_script_dep],
    c_args: ['-DNOVUS_VERSION="' + meson.project_version() + '"'],
)

novus_editor_dep = declare_dependency(
    link_with: novus_editor,
    include_directories: inc_editor_public,
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_dep, novus_config_dep, novus_script_dep],
)

novus_editor_test_dep = declare_dependency(
    link_with: novus_editor,
    include_directories: [inc_editor_public, inc_editor_private],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_dep, novus_config_dep, novus_script_dep],
)

novus_exe = executable(
    'novus',
    ['src/main.c'],
    dependencies: [novus_editor_dep],
    install: true,
)

test('cli', find_program('python3'), args: [files('tests/unit/test_cli.py'), novus_exe])

docdir = get_option('datadir') / 'doc' / 'novus'
version_data = configuration_data()
version_data.set('VERSION', meson.project_version())
manpage = configure_file(input: 'docs/novus.1', output: 'novus.1', configuration: version_data)
install_man(manpage)
install_data('README.md', 'LICENSE', 'CHANGELOG.md', 'CONTRIBUTING.md', 'CODE_OF_CONDUCT.md', 'SECURITY.md', 'DEVELOPMENT.md', 'THIRD_PARTY_NOTICES', install_dir: docdir)
install_subdir('docs', install_dir: docdir, exclude_files: ['novus.1'])
install_subdir('licenses', install_dir: docdir)

test_core = executable(
    'test_core',
    ['tests/unit/test_core.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_oom = executable(
    'test_oom',
    ['tests/unit/test_oom.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_text_dep, novus_buffer_test_dep, novus_regex_dep, novus_selection_dep, novus_lsp_dep, dl_dep],
)

test_git = executable(
    'test_git',
    ['tests/unit/test_git.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_test_dep],
)

test_proc = executable(
    'test_proc',
    ['tests/unit/test_proc.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_text = executable(
    'test_text',
    ['tests/unit/test_text.c'],
    dependencies: [novus_text_test_dep],
)

test_change = executable(
    'test_change',
    ['tests/unit/test_change.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_test_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_piece_tree = executable(
    'test_piece_tree',
    ['tests/unit/test_piece_tree.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_test_dep],
)

test_buffer = executable(
    'test_buffer',
    ['tests/unit/test_buffer.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_test_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

fuzz_buffer = executable(
    'fuzz_buffer',
    ['tests/fuzz/fuzz_buffer.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_test_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_selection = executable(
    'test_selection',
    ['tests/unit/test_selection.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

fuzz_selection = executable(
    'fuzz_selection',
    ['tests/fuzz/fuzz_selection.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_test_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_motion = executable(
    'test_motion',
    ['tests/unit/test_motion.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

fuzz_motion = executable(
    'fuzz_motion',
    ['tests/fuzz/fuzz_motion.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_textobj = executable(
    'test_textobj',
    ['tests/unit/test_textobj.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_surround = executable(
    'test_surround',
    ['tests/unit/test_surround.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_term = executable(
    'test_term',
    ['tests/unit/test_term.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

layout_test_dep = declare_dependency(sources: ['tests/unit/layout_test_support.c'])

test_layout = executable(
    'test_layout',
    ['tests/unit/test_layout.c'],
    include_directories: [inc_src],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, layout_test_dep],
)

test_app_loop = executable(
    'test_app_loop',
    ['tests/unit/test_app_loop.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_term_dep],
)

test_editor = executable(
    'test_editor',
    ['tests/unit/test_editor.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_editor_insert = executable(
    'test_editor_insert',
    ['tests/unit/test_editor_insert.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_workspace = executable(
    'test_workspace',
    ['tests/unit/test_workspace.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_workspace_ui = executable(
    'test_workspace_ui',
    ['tests/unit/test_workspace_ui.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_ws_bus = executable(
    'test_ws_bus',
    ['tests/unit/test_ws_bus.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep],
)

test_cmd_registry = executable(
    'test_cmd_registry',
    ['tests/unit/test_cmd_registry.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep],
)

test_snippet = executable(
    'test_snippet',
    ['tests/unit/test_snippet.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep],
)

test_overlay = executable(
    'test_overlay',
    ['tests/unit/test_overlay.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_term_dep],
)

test_inspect = executable(
    'test_inspect',
    ['tests/unit/test_inspect.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep],
)

fuzz_editor = executable(
    'fuzz_editor',
    ['tests/fuzz/fuzz_editor.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

fuzz_workspace = executable(
    'fuzz_workspace',
    ['tests/fuzz/fuzz_workspace.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_editor_render = executable(
    'test_editor_render',
    ['tests/unit/test_editor_render.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_command_lang = executable(
    'test_command_lang',
    ['tests/unit/test_command_lang.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_mouse = executable(
    'test_mouse',
    ['tests/unit/test_mouse.c'],
    c_args: ['-D_XOPEN_SOURCE=600'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_test_dep, ts_dep, yy_dep, toml_dep, dl_dep],
)

test_keyhelp = executable(
    'test_keyhelp',
    ['tests/unit/test_keyhelp.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_encoding = executable(
    'test_encoding',
    ['tests/unit/test_encoding.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_ui_render = executable(
    'test_ui_render',
    ['tests/unit/test_ui_render.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_test_dep],
)

test_file_tree = executable(
    'test_file_tree',
    ['tests/unit/test_file_tree.c'],
    include_directories: inc_buffer_private,
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_test_dep],
)

test_autopairs = executable(
    'test_autopairs',
    ['tests/unit/test_autopairs.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, ts_dep, yy_dep, toml_dep, dl_dep],
)

test_insert_tab = executable(
    'test_insert_tab',
    ['tests/unit/test_insert_tab.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, ts_dep, yy_dep, dl_dep],
)

test_completion = executable(
    'test_completion',
    ['tests/unit/test_completion.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, ts_dep, yy_dep, dl_dep],
)

test_picker = executable(
    'test_picker',
    ['tests/unit/test_picker.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_grep = executable(
    'test_grep',
    ['tests/unit/test_grep.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_githunk = executable(
    'test_githunk',
    ['tests/unit/test_githunk.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_search = executable(
    'test_search',
    ['tests/unit/test_search.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_structural = executable(
    'test_structural',
    ['tests/unit/test_structural.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_filter = executable(
    'test_filter',
    ['tests/unit/test_filter.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_syntax = executable(
    'test_syntax',
    ['tests/unit/test_syntax.c'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_test_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_lexers = executable(
    'test_lexers',
    ['tests/unit/test_lexers.c'],
    c_args: ['-DTEST_SOURCE_DIR="' + meson.project_source_root() + '"'],
    dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_test_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

fuzz_syntax = executable(
    'fuzz_syntax',
    ['tests/fuzz/fuzz_syntax.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_test_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test_regex = executable(
    'test_regex',
    ['tests/unit/test_regex.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

fuzz_regex = executable(
    'fuzz_regex',
    ['tests/fuzz/fuzz_regex.c'],
    dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep],
)

test('core', test_core)
test('oom', test_oom)
test('proc', test_proc, timeout: 60, priority: 60)
test('git', test_git, priority: 60)
test('text', test_text)
test('change', test_change)
test('piece_tree', test_piece_tree)
test('buffer', test_buffer)
test('fuzz_buffer', fuzz_buffer, timeout: 300, priority: 100)
test('selection', test_selection)
test('fuzz_selection', fuzz_selection, timeout: 300, priority: 100)
test('motion', test_motion)
test('fuzz_motion', fuzz_motion, timeout: 300, priority: 100)
test('textobj', test_textobj)
test('surround', test_surround)
test('term', test_term)
test('layout', test_layout, timeout: 120, priority: 60)
test('app_loop', test_app_loop)
test('editor', test_editor)
test('editor_insert', test_editor_insert)
test('editor_render', test_editor_render)
test('workspace', test_workspace)
test('workspace_ui', test_workspace_ui)
test('ws_bus', test_ws_bus)
test('cmd_registry', test_cmd_registry)
test('snippet', test_snippet)
test('overlay', test_overlay)
test('inspect', test_inspect)
test('command_lang', test_command_lang)
test('mouse', test_mouse)
test('keyhelp', test_keyhelp)
test('encoding', test_encoding)
test('ui_render', test_ui_render)
test('file_tree', test_file_tree, priority: 60)
test('autopairs', test_autopairs)
test('insert_tab', test_insert_tab)
test('completion', test_completion, timeout: 120, priority: 60)
test('picker', test_picker)
test('grep', test_grep)
test('githunk', test_githunk)
test('search', test_search)
test('structural', test_structural)
test('filter', test_filter, timeout: 120, priority: 60)
test('fuzz_editor', fuzz_editor, timeout: 300, priority: 100)
test('fuzz_workspace', fuzz_workspace, timeout: 300, priority: 100)
test('syntax', test_syntax)
test('lexers', test_lexers)
test('fuzz_syntax', fuzz_syntax, timeout: 300, priority: 100)
test('regex', test_regex)
test('fuzz_regex', fuzz_regex, timeout: 300, priority: 100)

python3 = find_program('python3')
test(
    'conventions',
    python3,
    args: [files('tools/check_conventions.py'), '--all', '--check-dag'],
    workdir: meson.project_source_root(),
    suite: 'gates',
    timeout: 60,
)
test(
    'encapsulation',
    python3,
    args: [files('tools/check_encapsulation.py')],
    env: {'CC': ' '.join(cc.cmd_array())},
    workdir: meson.project_source_root(),
    suite: 'gates',
    timeout: 120,
)

if yy_dep.found()
    test_lsp_proto = executable(
        'test_lsp_proto',
        ['tests/unit/test_lsp_proto.c'],
        dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_test_dep, yy_dep, dl_dep],
    )
    test('lsp_proto', test_lsp_proto)

    test_markup = executable(
        'test_markup',
        ['tests/unit/test_markup.c'],
        dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_dep, dl_dep],
    )
    test('markup', test_markup)

    fake_lsp = executable(
        'fake_lsp',
        ['tests/fixtures/fake_lsp.c'],
        dependencies: [novus_core_base_dep, yy_dep],
        include_directories: include_directories('tests'),
    )

    test_lsp = executable(
        'test_lsp',
        ['tests/unit/test_lsp.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_test_dep, ts_dep, yy_dep, dl_dep],
    )
    test('lsp', test_lsp, args: [fake_lsp], depends: [fake_lsp], timeout: 180, priority: 80)

    test_lsp_features = executable(
        'test_lsp_features',
        ['tests/unit/test_lsp_features.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, novus_lsp_test_dep, ts_dep, yy_dep, dl_dep],
    )
    test(
        'lsp_features',
        test_lsp_features,
        args: [fake_lsp],
        depends: [fake_lsp],
        timeout: 180,
        priority: 80,
    )

    if toml_dep.found()
        test_languages_toml = executable(
            'test_languages_toml',
            ['tests/unit/test_languages_toml.c'],
            include_directories: inc_buffer_private,
            dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, ts_dep, yy_dep, toml_dep, dl_dep],
        )
        test(
            'languages_toml',
            test_languages_toml,
            args: [fake_lsp],
            depends: [fake_lsp],
            timeout: 180,
            priority: 80,
        )
    endif
else
    test_lsp_off = executable(
        'test_lsp_off',
        ['tests/unit/test_lsp_off.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, dl_dep],
    )
    test('lsp_off', test_lsp_off)
endif

if ts_dep.found()
    ts_json = subproject('tree-sitter-json')
    json_module = ts_json.get_variable('json_module')

    abi_fixture = shared_module(
        'abi_fixture',
        ['tests/fixtures/abi_fixture.c'],
        include_directories: inc_core_public,
        name_prefix: '',
    )

    alias_fixture = shared_module(
        'alias_fixture',
        ts_json.get_variable('json_parser_source'),
        include_directories: ts_json.get_variable('json_parser_inc'),
        c_args: ['-Dtree_sitter_json=tree_sitter_jsonalt', '-w'],
        name_prefix: '',
    )

    go_fixture = shared_module(
        'go_fixture',
        ts_json.get_variable('json_parser_source'),
        include_directories: ts_json.get_variable('json_parser_inc'),
        c_args: ['-Dtree_sitter_json=tree_sitter_go', '-w'],
        name_prefix: '',
    )

    tsx_fixture = shared_module(
        'tsx_fixture',
        ts_json.get_variable('json_parser_source'),
        include_directories: ts_json.get_variable('json_parser_inc'),
        c_args: ['-Dtree_sitter_json=tree_sitter_tsx', '-w'],
        name_prefix: '',
    )

    typescript_fixture = shared_module(
        'typescript_fixture',
        ts_json.get_variable('json_parser_source'),
        include_directories: ts_json.get_variable('json_parser_inc'),
        c_args: ['-Dtree_sitter_json=tree_sitter_typescript', '-w'],
        name_prefix: '',
    )

    python_fixture = shared_module(
        'python_fixture',
        ts_json.get_variable('json_parser_source'),
        include_directories: ts_json.get_variable('json_parser_inc'),
        c_args: ['-Dtree_sitter_json=tree_sitter_python', '-w'],
        name_prefix: '',
    )

    test_grammar = executable(
        'test_grammar',
        ['tests/unit/test_grammar.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_test_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_test_dep, novus_term_dep, novus_ui_dep, ts_dep, dl_dep],
    )

    test_grammar_select = executable(
        'test_grammar_select',
        ['tests/unit/test_grammar_select.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_test_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_test_dep, novus_term_dep, novus_ui_dep, ts_dep, dl_dep],
    )

    test_grammar_install = executable(
        'test_grammar_install',
        ['tests/unit/test_grammar_install.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, ts_dep, dl_dep],
    )

    fuzz_grammar = executable(
        'fuzz_grammar',
        ['tests/fuzz/fuzz_grammar.c'],
        dependencies: [novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_test_dep, novus_term_dep, novus_ui_dep, ts_dep, dl_dep],
    )

    grammar_test_args = [
        json_module,
        files('tests/fixtures/json-highlights.scm'),
    ]

    test(
        'grammar',
        test_grammar,
        args: grammar_test_args + [abi_fixture, alias_fixture],
        depends: [json_module, abi_fixture, alias_fixture],
        timeout: 120,
        priority: 80,
    )
    test(
        'grammar_select',
        test_grammar_select,
        args: grammar_test_args,
        depends: [json_module],
        timeout: 120,
        priority: 80,
    )
    test(
        'grammar_install',
        test_grammar_install,
        args: [
            ts_json.get_variable('json_parser_source'),
            files('tests/fixtures/json-highlights.scm'),
            go_fixture,
            tsx_fixture,
            typescript_fixture,
            python_fixture,
        ],
        depends: [go_fixture, tsx_fixture, typescript_fixture, python_fixture],
        timeout: 120,
        priority: 80,
    )
    test(
        'fuzz_grammar',
        fuzz_grammar,
        args: grammar_test_args,
        depends: [json_module],
        timeout: 300,
        priority: 100,
    )
else
    test_grammar_off = executable(
        'test_grammar_off',
        ['tests/unit/test_grammar_off.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, dl_dep],
    )
    test('grammar_off', test_grammar_off)
endif

if not toml_dep.found()
    test_languages_toml_off = executable(
        'test_languages_toml_off',
        ['tests/unit/test_languages_toml_off.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_git_dep, novus_text_dep, novus_buffer_dep, novus_regex_dep, novus_selection_dep, novus_syntax_dep, novus_grammar_dep, novus_term_dep, novus_ui_dep, ts_dep, yy_dep, dl_dep],
    )
    test('languages_toml_off', test_languages_toml_off)
endif

if mruby_dep.found()
    test_script = executable(
        'test_script',
        ['tests/unit/test_script.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_buffer_dep, novus_script_dep],
    )
    test('script', test_script, priority: 60)
    test_plugins = executable(
        'test_plugins',
        ['tests/unit/test_plugins.c'],
        c_args: ['-DNOVUS_SOURCE_DIR="' + meson.project_source_root() + '"'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_buffer_dep, novus_script_dep],
    )
    test('plugins', test_plugins, priority: 60)
    test_script_snippets = executable(
        'test_script_snippets',
        ['tests/unit/test_script_snippets.c'],
        c_args: ['-DNOVUS_SOURCE_DIR="' + meson.project_source_root() + '"'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_buffer_dep, novus_script_dep],
    )
    test('script_snippets', test_script_snippets, priority: 60)
    test(
        'prelude_generator',
        prelude_python,
        args: [files('tests/test_generate_prelude.py')],
        workdir: meson.project_source_root(),
    )
else
    test_script_off = executable(
        'test_script_off',
        ['tests/unit/test_script_off.c'],
        dependencies: [novus_editor_test_dep, novus_core_base_dep, novus_script_dep],
    )
    test('script_off', test_script_off)
endif
