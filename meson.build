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
    dependency('ffnvcodec', version: '>= 11.1.5.1'),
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
    'src/direct/direct-export-buf.c',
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

shared_library(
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
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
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

    # AV1 frames split into several tile groups, each sent as its own slice
    # data buffer. Compares a hardware decode against libdav1d; skips itself
    # without libaom or dav1d, or if the encoder wrote one tile group per frame.
    test(
        'av1_tile_groups',
        find_program('tests/test_av1_tile_groups.sh'),
        timeout : 120,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'LD_LIBRARY_PATH': meson.project_build_root(),
        },
    )

    # AV1 with superres, where references are coded narrower than they are
    # shown. Compares a hardware decode against libdav1d; skips itself without
    # SVT-AV1 or dav1d, or if the encoder did not use the tools it needs.
    test(
        'av1_superres',
        find_program('tests/test_av1_superres.sh'),
        timeout : 120,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'LD_LIBRARY_PATH': meson.project_build_root(),
        },
    )

    # HEVC 4:4:4 at 10 and 12 bits, which FFmpeg must not decode into an
    # 8-bit surface. Compares against FFmpeg's software decoder; skips itself
    # without a high bit depth libx265.
    test(
        'hevc_444_high_bit_depth',
        find_program('tests/test_hevc_444_high_bit_depth.sh'),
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
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'LD_LIBRARY_PATH': meson.project_build_root(),
        },
    )

    # Frames with an odd width or height, read back with vaGetImage. Compares a
    # hardware decode against FFmpeg's software decoder; skips itself without
    # libvpx-vp9.
    if gst_codecs_deps.found()
        test(
            'odd_size_readback',
            find_program('tests/test_odd_size_readback.sh'),
            timeout : 120,
            env : {
                'LIBVA_DRIVER_NAME': 'nvidia',
                'LIBVA_DRIVERS_PATH': meson.project_build_root(),
                'LD_LIBRARY_PATH': meson.project_build_root(),
            },
        )
    endif

    test(
        'render_node_selection',
        find_program('tests/test_render_node_selection.sh'),
        timeout : 120,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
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
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
            'LIBVA_DRIVERS_PATH': meson.project_build_root(),
            'NVD_BACKEND': 'direct',
            'NVD_MAX_DETACHED_BACKING_IMAGES': '16',
        },
    )

    test(
        'detached_backing_reimport_zero_cache',
        test_detached_backing_reimport,
        timeout : 60,
        env : {
            'LIBVA_DRIVER_NAME': 'nvidia',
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
