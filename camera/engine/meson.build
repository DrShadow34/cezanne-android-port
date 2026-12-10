# czcam: the camera engine over libcamera (NDK build, next to libcamera)
project('czcam', ['c', 'cpp'], default_options : ['cpp_std=c++20', 'warning_level=2'])

root = get_option('libcamera_root')
lc = declare_dependency(
    compile_args : ['-I' + root / 'vendor/include/libcamera'],
    link_args : ['-L' + root / 'vendor/lib64', '-lcamera', '-lcamera-base'])
liblog = meson.get_compiler('c').find_library('log')

# zstd for the raw burst store, from the Lineage tree's external/zstd (static, hidden)
zroot = get_option('zstd_root')
zsrc = run_command('sh', '-c', 'ls ' + zroot + '/lib/common/*.c ' + zroot + '/lib/compress/*.c ' +
                   zroot + '/lib/decompress/*.c', check : true).stdout().strip().split('\n')
zstd = static_library('czzstd', zsrc,
    c_args : ['-DZSTD_DISABLE_ASM', '-fvisibility=hidden', '-O3', '-w'],
    include_directories : include_directories(zroot / 'lib', is_system : true))
zstd_dep = declare_dependency(link_with : zstd,
    compile_args : ['-isystem', zroot / 'lib'])

czcam = shared_library('czcam', 'czcam.cpp', 'burst.cpp',
    dependencies : [lc, liblog, zstd_dep],
    install : true)

executable('czburst-test', 'czburst-test.cpp',
    link_with : czcam,
    install : true)

executable('czcam-test', 'czcam-test.c',
    link_with : czcam,
    install : true)

install_headers('czcam.h')

# a Camera2 NDK client for testing the whole stack (cameraserver + HAL)
cc = meson.get_compiler('cpp')
executable('camtest', 'camtest.cpp',
    dependencies : [cc.find_library('camera2ndk'), cc.find_library('mediandk'),
                    cc.find_library('nativewindow'), cc.find_library('android')],
    install : true)

executable('rectest', 'rectest.cpp',
    dependencies : [cc.find_library('aaudio')],
    install : true)
