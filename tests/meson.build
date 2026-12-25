gtest_ver = '>=1.14.0'
gtest_dep = dependency('gtest', 
                       fallback : ['gtest', 'gtest_dep'], 
                       version : gtest_ver)
gmock_dep = dependency('gmock', 
                       fallback : ['gtest', 'gmock_dep'], 
                       version : gtest_ver)

tests_deps = [
    gtest_dep,
    gmock_dep,
]

tests_src = [
    'support/main.cpp',
    'support/util.cpp',

    'tests/access.cpp',
    'tests/audio.cpp',
    'tests/block_cache.cpp',
    'tests/cajun.cpp',
    'tests/calltip_provider.cpp',
    'tests/character_count.cpp',
    'tests/charset.cpp',
    'tests/collab_core.cpp',
    'tests/color.cpp',
    'tests/dialogue_lexer.cpp',
    'tests/format.cpp',
    'tests/fs.cpp',
    'tests/hotkey.cpp',
	'tests/hdr_tonemap.cpp',
    'tests/iconv.cpp',
    'tests/ifind.cpp',
    'tests/inline_string_encoding.cpp',
    'tests/karaoke_matcher.cpp',
    'tests/keyframe.cpp',
    'tests/language_match.cpp',
    'tests/line_iterator.cpp',
    'tests/line_wrap.cpp',
    'tests/lua_lfs.cpp',
    'tests/mru.cpp',
    'tests/option.cpp',
    'tests/path.cpp',
    'tests/signals.cpp',
    'tests/split.cpp',
    'tests/syntax_highlight.cpp',
    'tests/thesaurus.cpp',
    'tests/time.cpp',
    'tests/type_name.cpp',
    'tests/unicode.cpp',
    'tests/util.cpp',
    'tests/update_checker.cpp',
    'tests/uuencode.cpp',
    'tests/vfr.cpp',
    'tests/word_split.cpp',
    'tests/ycbcr.cpp',
]

tests_inc = include_directories('support')

tests_args = []

# force UTF8 for MSVC
if host_machine.system() == 'windows'
    tests_args += ['/utf-8']
elif host_machine.system() == 'darwin'
    tests_args += ['-DGTEST_HAS_POSIX_RE=0']
endif

runner = executable(
    'gtest-main',
    tests_src,
    include_directories: [tests_inc, libaegisub_inc],
    dependencies: [tests_deps, deps],
    cpp_args: tests_args + conf_defines,
    link_with: libaegisub,
)

# setup test env
if host_machine.system() == 'windows'
    setup_sh = find_program('setup.bat')
else
    setup_sh = find_program('setup.sh')
endif

test_setup = custom_target('setup-test-data',
    output: 'applied_test_setup',
    command: setup_sh,
)

test('gtest main', runner, env: {'AEGISUB_TEST_DATA_DIR': meson.current_source_dir()}, depends: test_setup)

# Exercise real lyric readers without launching the application's UI.
lyric_runner = executable('lyric-reader-tests',
    'support/main.cpp', 'support/lyric_reader_stubs.cpp',
    'tests/lyric_readers.cpp',
    '../src/subtitle_format_lrc.cpp', '../src/subtitle_format_ttml.cpp',
    '../src/text_file_reader.cpp', '../src/text_file_writer.cpp',
    include_directories: [tests_inc, libaegisub_inc],
    dependencies: [tests_deps, deps],
    cpp_args: tests_args + conf_defines,
    link_with: libaegisub,
)
test('lyric readers', lyric_runner)

# Exercise real collaboration 3-way merge, conflict detection, lock mutex, AssFile diff/apply, and host failover state machine.
collab_sync_runner = executable('collab-sync-tests',
    'support/main.cpp', 'support/collab_sync_stubs.cpp',
    'tests/collab_sync_behavior.cpp',
    '../src/collab_state.cpp', '../src/collab_engine.cpp',
    include_directories: [tests_inc, libaegisub_inc],
    dependencies: [tests_deps, deps],
    cpp_args: tests_args + conf_defines,
    link_with: libaegisub,
)
test('collab sync behavior', collab_sync_runner)

test('luajit-52', executable('luajit-52', 'tests/luajit_52.c', dependencies: luajit))

python = import('python').find_installation()
test('source regressions', python,
     args: [meson.project_source_root() / 'tools' / 'run_source_regressions.py'])
