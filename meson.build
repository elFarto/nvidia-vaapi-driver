project(
    'nvidia-vaapi-driver',
    'c',
    version: '0.1',
    default_options: [
        'prefix=/usr',
        'c_std=c11',
        'warning_level=2',
    ],
    license: 'MIT',
    meson_version: '>= 0.58.0',
)

cc = meson.get_compiler('c')

deps = [
    cc.find_library('m'),
    cc.find_library('dl', required : false),
    dependency('egl'),
    dependency('ffnvcodec', version: '>= 13.0.19.0'),
    dependency('libdrm', version: '>=2.4.60').partial_dependency(compile_args: true),
    dependency('threads'),
]
libva_deps = dependency('libva', version: '>= 1.8.0').partial_dependency(compile_args: true)
deps += [libva_deps]

gst_codecs_deps = dependency('gstreamer-codecparsers-1.0', required: false)

if cc.get_argument_syntax() == 'gcc'
    add_project_arguments(
        cc.get_supported_arguments([
            '-Wno-missing-field-initializers',
            '-Wno-unused-parameter',
            '-Werror=format',
            '-Werror=format-security',
            '-Werror=incompatible-pointer-types',
            '-Werror=init-self',
            '-Werror=int-conversion',
            '-Werror=missing-declarations',
            '-Werror=missing-prototypes',
            '-Werror=pointer-arith',
            '-Werror=undef',
            '-Werror=vla',
            '-Wsuggest-attribute=format',
            '-Wwrite-strings',
        ]),
        language: ['c'],
    )
endif

sources = [
    'src/av1.c',
    'src/backend-common.c',
    'src/export-buf.c',
    'src/egl-import.c',
    'src/encode.c',
    'src/surface-import.c',
    'src/direct/direct-export-buf.c',
    'src/direct/direct-import.c',
    'src/direct/direct-encode.c',
    'src/direct/nv-driver.c',
    'src/h264.c',
    'src/hevc.c',
    'src/jpeg.c',
    'src/kernels.c',
    'src/mpeg2.c',
    'src/mpeg4.c',
    'src/stats.c',
    'src/vabackend.c',
    'src/vc1.c',
    'src/vp8.c',
    'src/list.c',
]

if gst_codecs_deps.found()
    sources += ['src/vp9.c']
    deps += [gst_codecs_deps]
endif

nvidia_incdir = include_directories('nvidia-include')
nvidia_install_dir = libva_deps.get_variable(pkgconfig: 'driverdir')

nvidia_drv_video = shared_library(
    'nvidia_drv_video',
    name_prefix: '',
    sources: sources,
    dependencies: deps,
    include_directories: nvidia_incdir,
    install: true,
    install_dir: nvidia_install_dir,
    gnu_symbol_visibility: 'hidden',
)

# AV1 streams can code their frames smaller than the sequence maximum
# (frame_size_override_flag), which is what hardware encoders emit for 1080p
# and 2160p since they pad to 16-pixel blocks. The driver has to hand NVDEC the
# real frame size, and each reference's real size, or everything after a
# keyframe decodes wrong. The test generates its own fixture and compares a
# hardware decode against libdav1d; it skips itself when ffmpeg lacks the
# SVT-AV1 encoder or the dav1d decoder.
ffmpeg_prog = find_program('ffmpeg', required : false)
if ffmpeg_prog.found()
    test(
        'av1_frame_size_override',
        find_program('tests/test_av1_frame_size_override.sh'),
        timeout : 120,
        depends: nvidia_drv_video,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '0',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'LD_LIBRARY_PATH': meson.project_build_root(),
        },
    )

    # AV1 frames that change size between frames, decoded by a client that
    # releases each frame at once, as the ffmpeg CLI does. Skips itself
    # without SVT-AV1 or dav1d.
    test(
        'av1_resize_hang',
        find_program('tests/test_av1_resize_hang.sh'),
        timeout : 120,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'LD_LIBRARY_PATH': meson.project_build_root(),
        },
    )

    # AV1 with film grain, which writes the grained frame to a second surface.
    # Compares a hardware decode against libdav1d; skips itself without
    # SVT-AV1 or dav1d, or if the encoder added no grain.
    test(
        'av1_film_grain',
        find_program('tests/test_av1_film_grain.sh'),
        timeout : 120,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'LD_LIBRARY_PATH': meson.project_build_root(),
        },
    )

    # Decoding into more than 32 distinct surfaces, which NVDEC can't address
    # at once, so picture indices have to be reused (#397). Compares a hardware
    # decode against FFmpeg's software decoder; skips itself without libx264.
    test(
        'picture_index_reuse',
        find_program('tests/test_picture_index_reuse.sh'),
        timeout : 120,
        depends: nvidia_drv_video,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '0',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'LD_LIBRARY_PATH': meson.project_build_root(),
        },
    )

    test(
        'render_node_selection',
        find_program('tests/test_render_node_selection.sh'),
        timeout : 120,
        depends: nvidia_drv_video,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '0',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'LD_LIBRARY_PATH': meson.project_build_root(),
        },
    )
endif

libva_drm_dep = dependency('libva-drm', required : false)
if libva_drm_dep.found()
    test_detached_backing_reimport = executable(
        'test_detached_backing_reimport',
        'tests/test_detached_backing_reimport.c',
        dependencies : [
            dependency('libva', version: '>= 1.8.0'),
            libva_drm_dep,
            dependency('libdrm', version: '>=2.4.60').partial_dependency(compile_args: true),
        ],
        build_by_default : false,
    )

    test(
        'detached_backing_reimport',
        test_detached_backing_reimport,
        timeout : 60,
        depends: nvidia_drv_video,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '0',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'NVD_BACKEND': 'direct',
            'NVD_MAX_DETACHED_BACKING_IMAGES': '16',
        },
    )

    test(
        'detached_backing_reimport_zero_cache',
        test_detached_backing_reimport,
        timeout : 60,
        depends: nvidia_drv_video,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '0',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'NVD_BACKEND': 'direct',
            'NVD_MAX_DETACHED_BACKING_IMAGES': '0',
        },
    )
endif

meson.add_devenv(environment({
    'NVD_LOG': '1',
    'LIBVA_DRIVER_NAME': 'nvidia',
    'LIBVA_DRIVERS_PATH': meson.project_build_root(),
}))

sh_prog = find_program('sh')
nvidia_drv_video_path = join_paths(meson.project_build_root(), 'nvidia_drv_video.so')

if host_machine.system() == 'linux'
    private_test_args = ['-ffunction-sections', '-fdata-sections']
    private_test_link_args = ['-Wl,--gc-sections']
    if cc.get_id() == 'clang' and get_option('b_sanitize').contains('address')
        # ASan metadata must not retain the untested driver's global vtables.
        private_test_args += ['-fsanitize-address-globals-dead-stripping']
        private_test_link_args += cc.get_supported_link_arguments(['-Wl,-z,start-stop-gc'])
    endif
    direct_import_test = executable(
        'test-direct-import',
        'tests/test-direct-import.c',
        dependencies: deps,
        include_directories: nvidia_incdir,
        c_args: private_test_args,
        link_args: private_test_link_args,
    )
    test('direct-import-ownership', direct_import_test, suite: ['unit'])
    vaapi_compat_test = executable(
        'test-vaapi-compat',
        'tests/test-vaapi-compat.c',
        dependencies: deps,
        include_directories: nvidia_incdir,
        c_args: private_test_args,
        link_args: private_test_link_args,
    )
    test('vaapi-compat-validation', vaapi_compat_test, suite: ['unit'])
endif

test(
    'driver-artifact-smoke',
    sh_prog,
    suite: ['unit'],
    depends: nvidia_drv_video,
    args: [
        files('tests/driver-artifact-smoke.sh'),
        nvidia_drv_video_path,
    ],
)

test(
    'driver-exported-symbol-smoke',
    sh_prog,
    suite: ['unit'],
    depends: nvidia_drv_video,
    args: [
        files('tests/driver-exported-symbol-smoke.sh'),
        nvidia_drv_video_path,
    ],
)

if get_option('runtime_tests')
    encode_opt_in_test = executable(
        'test-encode-opt-in',
        'tests/test-encode-opt-in.c',
        dependencies: [dependency('libva'), dependency('libva-drm'), cc.find_library('dl')],
        c_args: ['-D_GNU_SOURCE'],
    )
    foreach mode : ['unset', '0', 'false', '', '1', 'mixed']
        test(
            'encode-opt-in-' + (mode == '' ? 'empty' : mode), encode_opt_in_test,
            args: [mode],
            depends: nvidia_drv_video,
            env: environment({
                'LIBVA_DRIVER_NAME': 'nvidia',
                'LIBVA_DRIVERS_PATH': meson.project_build_root(),
                'NVD_BACKEND': 'direct',
                'NVD_ENABLE_NVENC': '0',
            }),
            suite: ['runtime'], timeout: 60, is_parallel: false,
        )
    endforeach
    foreach mode : ['0', '1']
        test(
            'single-buffer-opt-in-' + mode, encode_opt_in_test,
            args: [mode],
            depends: nvidia_drv_video,
            env: environment({
                'LIBVA_DRIVER_NAME': 'nvidia',
                'LIBVA_DRIVERS_PATH': meson.project_build_root(),
                'NVD_BACKEND': 'direct',
                'NVD_SINGLE_BUFFER': '1',
            }),
            suite: ['runtime'], timeout: 60, is_parallel: false,
        )
    endforeach
    surface_reimport_test = executable(
        'test-surface-reimport',
        'tests/test-surface-reimport.c',
        dependencies: [dependency('libva'), dependency('libva-drm')],
        c_args: ['-D_GNU_SOURCE'],
    )
    test(
        'surface-reimport', surface_reimport_test,
        depends: nvidia_drv_video,
        env: environment({
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '1',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'NVD_BACKEND': 'direct',
            'NVD_DRM_PRIME_ASSUME_LINEAR': '0',
        }),
        suite: ['runtime'], timeout: 120, is_parallel: false,
    )
    test(
        'surface-reimport-detached', surface_reimport_test,
        args: ['--destroy-original'],
        depends: nvidia_drv_video,
        env: environment({
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '1',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'NVD_BACKEND': 'direct',
            'NVD_DRM_PRIME_ASSUME_LINEAR': '0',
        }),
        suite: ['runtime'], timeout: 120, is_parallel: false,
    )
    encode_crop_test = executable(
        'test-encode-crop',
        'tests/test-encode-crop.c',
        dependencies: [dependency('libva'), dependency('libva-drm')],
        c_args: ['-D_GNU_SOURCE'],
    )
    test(
        'encode-crop', sh_prog,
        args: [files('tests/encode-crop.sh'), encode_crop_test],
        depends: nvidia_drv_video,
        env: environment({
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '1',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'NVD_BACKEND': 'direct',
        }),
        suite: ['runtime'], timeout: 120, is_parallel: false,
    )
    encode_reconfigure_test = executable(
        'test-encode-reconfigure',
        'tests/test-encode-reconfigure.c',
        dependencies: [dependency('libva'), dependency('libva-drm')],
        c_args: ['-D_GNU_SOURCE'],
    )
    foreach codec : ['h264', 'hevc']
        test(
            'encode-reconfigure-' + codec,
            encode_reconfigure_test,
            args: [codec],
            depends: nvidia_drv_video,
            env: environment({
                'LIBVA_DRIVER_NAME': 'nvidia',
                'NVD_ENABLE_NVENC': '1',
                'LIBVA_DRIVERS_PATH': meson.project_build_root(),
                'NVD_BACKEND': 'direct',
            }),
            suite: ['runtime'],
            timeout: 120,
            is_parallel: false,
        )
    endforeach
    test(
        'packed-headers-disabled',
        encode_reconfigure_test,
        args: ['h264', '--packed-headers-disabled'],
        depends: nvidia_drv_video,
        env: environment({
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '1',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'NVD_BACKEND': 'direct',
            'NVD_DISABLE_CLIENT_PACKED_HEADERS': '1',
            'NVD_ENABLE_CLIENT_PACKED_HEADERS': '0',
        }),
        suite: ['runtime'],
        timeout: 30,
        is_parallel: false,
    )
    test(
        'driver-runtime-vaapi-smoke',
        sh_prog,
        args: [files('tests/driver-runtime-vaapi-smoke.sh')],
        depends: nvidia_drv_video,
        env: environment({
            'LIBVA_DRIVER_NAME': 'nvidia',
            'NVD_ENABLE_NVENC': '1',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
        }),
        suite: ['runtime'],
        timeout: 300,
    )
endif
