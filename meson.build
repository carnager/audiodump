project('audiodump', 'c',
    license: 'LGPL-2.1-or-later',
    default_options: [ 'buildtype=debugoptimized', 'c_std=gnu17', 'warning_level=2' ],
    version: '0.1.0',
    meson_version: '>=0.60.0',
)

cc = meson.get_compiler('c')

conf = configuration_data()
conf.set_quoted('PROJECT_NAME', meson.project_name())
conf.set_quoted('PROJECT_VERSION_STRING', meson.project_version())
conf.set('CONFIG_BIG_ENDIAN', host_machine.endian() == 'big' ? 1 : 0)
configure_file(output: 'config.h', configuration: conf)

add_project_arguments(
    '-D_GNU_SOURCE',
    '-Wno-unused-parameter', '-Wno-sign-compare', '-Wno-pointer-sign',
    '-Wno-missing-field-initializers',
    '-Werror=implicit-function-declaration',
    language: 'c')

inc = include_directories('.', 'src')

deps = [
    dependency('libavcodec', version: '>= 61.13.100'),
    dependency('libavformat'),
    dependency('libavutil'),
    dependency('libswresample'),
    dependency('libavfilter'),     # EBU R128 (ReplayGain) and deemphasis
    dependency('libcdio', version: '>= 2.0'),
    dependency('libcdio_paranoia', version: '>= 10.2'),
    dependency('libcurl', version: '>= 7.66.0'),
    dependency('jansson', version: '>= 2.11'),
    dependency('threads'),
    cc.find_library('m'),
]

daemon_deps = [
    dependency('libmicrohttpd', version: '>= 0.9.71'),
    dependency('libudev'),
]

# The ripping core: everything but the command line and the daemon, so the
# unit tests can link against it
core_sources = files(
    'src/accurip.c',
    'src/cover.c',
    'src/cue.c',
    'src/data.c',
    'src/disc.c',
    'src/discid.c',
    'src/encode.c',
    'src/fifo_frame.c',
    'src/fifo_packet.c',
    'src/fault.c',
    'src/http.c',
    'src/layout.c',
    'src/naming.c',
    'src/offset.c',
    'src/release.c',
    'src/rip.c',
    'src/riplog.c',
    'src/tags.c',
    'src/jsonout.c',
    'src/util.c',
)

core = static_library('audiodump-core', core_sources,
    include_directories: inc,
    dependencies: deps,
)

audiodump = executable('audiodump',
    files('src/main.c', 'src/conf.c', 'src/daemon.c'),
    include_directories: inc,
    link_with: core,
    dependencies: deps + daemon_deps,
    install: true,
)

configure_file(
    input: 'dist/audiodump.service.in',
    output: 'audiodump.service',
    configuration: { 'bindir': get_option('prefix') / get_option('bindir') },
    install_dir: get_option('prefix') / 'lib' / 'systemd' / 'user',
)

subdir('tests')
