# czvd: libczvd.so (FFmpeg + libva + libdrm linked in, their symbols
# hidden) and czvd-test
project('czvd', 'c', version: '0.1.0', meson_version: '>= 0.60.0',
	default_options: ['c_std=gnu11', 'warning_level=2', 'buildtype=release'])
cc = meson.get_compiler('c')
add_project_arguments('-Wno-unused-parameter', '-Wno-missing-field-initializers', language: 'c')
avcodec = dependency('libavcodec', static: true)
avutil = dependency('libavutil', static: true)
avformat = dependency('libavformat', static: true)
log = cc.find_library('log')

czvd = shared_library('czvd', 'czvd.c',
	dependencies: [avcodec, avutil, log],
	c_args: ['-fvisibility=hidden'],
	link_args: ['-Wl,--exclude-libs,ALL', '-Wl,-z,defs'],
	install: true)
install_headers('czvd.h')
executable('czvd-test', 'czvd-test.c',
	link_with: czvd,
	dependencies: [avformat, avcodec, avutil],
	install: true)

# MediaCodec (Codec2 HAL) test client, NDK only
executable('mctest', 'mctest.c',
	dependencies: [cc.find_library('mediandk'), cc.find_library('android')],
	install: true)

# V4L2 encoder test client (cezanne-venc directly, no Codec2)
executable('venctest', 'venctest.c',
	install: true)
