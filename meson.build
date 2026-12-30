project('nvidia-vaapi-driver', 'c',
  version: '0.1',
  license: 'MIT',
  meson_version: '>=1.3',
  default_options: ['prefix=/usr', 'c_std=c23', 'warning_level=2', 'buildtype=debugoptimized'],
)

cc = meson.get_compiler('c')
fs = import('fs')
root = meson.project_source_root()
gpu_doc = fs.relative_to(get_option('open_gpu_doc'), root)
kernel = fs.relative_to(get_option('open_gpu_kernel_modules'), root)
nv_headers = include_directories(
  gpu_doc,
  kernel / 'src/common/sdk/nvidia/inc',
  kernel / 'kernel-open/common/inc',
  kernel / 'src/nvidia/arch/nvalloc/unix/include',
  kernel / 'src/common/unix/common/inc',
  kernel / 'src/nvidia-modeset/kapi/interface',
  kernel / 'src/nvidia-modeset/interface',
  kernel / 'kernel-open/nvidia-drm',
)
headers = include_directories('src/trace', 'src/common')

python = find_program('python3')
bash = find_program('bash')
build_info = custom_target('build-info',
  input: 'src/trace/build_info.py',
  output: 'build_info.h',
  command: [python, '@INPUT@', '@OUTPUT@', root, gpu_doc, kernel],
  build_always_stale: true,
  build_by_default: false,
)
rmtrace_info = executable('rmtrace-info', 'src/trace/inventory.c', build_info,
  build_by_default: false,
  include_directories: nv_headers,
  c_args: ['-D_GNU_SOURCE'],
)

# Both clients share the RM mapping and NVDEC submission tracker.
trace_core = static_library('trace-core', 'src/trace/rmtrace.c', 'src/trace/submission.c',
  build_by_default: false,
  include_directories: nv_headers,
  # Interpose both open and open64 (and their mmap/openat counterparts).
  c_args: ['-U_FILE_OFFSET_BITS'],
  override_options: ['prefix=/usr', 'c_std=c23'],
  pic: true,
)
dl = cc.find_library('dl')
cuvid_tracer = shared_module('rmtrace-cuvid', 'src/trace/cuvid.c',
  name_prefix: '', link_whole: trace_core, dependencies: dl, build_by_default: false,
)
trace_deps = [rmtrace_info, cuvid_tracer]
configure_file(input: 'src/trace/cuda_devices.py', output: 'cuda_devices.py', copy: true)

groups = get_option('test_groups')
hardware = 'compat' in groups or 'regression' in groups
gst_parsers = dependency('gstreamer-codecparsers-1.0',
  required: 'fixture' in groups or 'regression' in groups)
egl = dependency('egl', required: hardware)
gl = dependency('gl', required: hardware)

# Optional X11 reference tools for comparing the two driver paths.
vdpau = dependency('vdpau', required: get_option('vdpau'))
x11 = dependency('x11', required: get_option('vdpau'))
if vdpau.found() and x11.found()
  trace_deps += shared_module('rmtrace', 'src/trace/vdpau.c',
    name_prefix: '', link_whole: trace_core, build_by_default: false,
    dependencies: [
      dl,
      vdpau.partial_dependency(compile_args: true, includes: true),
      x11.partial_dependency(compile_args: true, includes: true),
    ],
  )
endif
if vdpau.found() and x11.found() and gst_parsers.found()
  executable('mpeg1_vdpau_ref',
    'tests/mpeg1_vdpau.c', 'tests/mpeg2_ts.c',
    include_directories: [headers, nv_headers],
    dependencies: [vdpau, x11, gst_parsers],
    build_by_default: false,
  )
endif

# Keep the old launcher name for existing checkouts and scripts.
foreach launcher : ['trace-nvdec', 'trace-vdpau']
  launcher_target = custom_target(launcher,
    input: 'src/trace/trace-vdpau.py',
    output: launcher,
    command: [find_program('install'), '-m', '755', '@INPUT@', '@OUTPUT@'],
    depends: trace_deps,
    build_by_default: false,
  )
  if launcher == 'trace-nvdec'
    trace_launcher = launcher_target
  endif
endforeach

abi = executable('rm-abi', 'tests/rm_abi.c',
  include_directories: [headers, nv_headers],
  build_by_default: false,
)
egl_tools = []
if egl.found()
  egl_tools += executable('egl-modifiers', 'tests/egl_modifiers.c',
    c_args: ['-D_GNU_SOURCE'],
    dependencies: [egl, dependency('libdrm')],
    build_by_default: false,
  )
endif
libva = dependency('libva', version: '>=1.23')
va_config = declare_dependency(
  include_directories: [include_directories('src/va', 'src/va/va', 'src/common'), nv_headers],
  compile_args: ['-D_GNU_SOURCE'],
  dependencies: [libva, dependency('libdrm'), dependency('threads')],
)

# Compile once. The module needs every object, including the libva entry point.
# Tests and tools link only the archive members they reference.
va_core = static_library('va-core',
  'src/va/rm/backend.c',
  'src/va/rm/channel.c',
  'src/va/rm/device.c',
  'src/va/rm/memory.c',
  'src/va/rm/profile.c',
  'src/va/rm/decode_caps.c',
  'src/va/rm/semaphore.c',
  'src/va/rm/transport.c',
  'src/va/drm/layout.c',
  'src/va/video/plan.c',
  'src/va/video/presentation.c',
  'src/va/drm/device.c',
  'src/va/drm/dmabuf.c',
  'src/va/video/surface.c',
  'src/va/video/fence.c',
  'src/va/video/aux.c',
  'src/va/video/decoder.c',
  'src/va/video/input.c',
  'src/va/video/job.c',
  'src/va/video/job_worker.c',
  'src/va/video/submit.c',
  'src/va/nvdec/layout.c',
  'src/va/nvdec/nvdec.c',
  'src/va/nvdec/mspdec.c',
  'src/va/nvdec/classes.c',
  'src/va/nvdec/copy.c',
  'src/va/nvdec/mpeg2_nvdec.c',
  'src/va/nvdec/mpeg4_nvdec.c',
  'src/va/nvdec/mpeg4_mspdec.c',
  'src/va/nvdec/vc1_nvdec.c',
  'src/va/nvdec/h264.c',
  'src/va/nvdec/h264_mspdec.c',
  'src/va/nvdec/h264_nvdec.c',
  'src/va/nvdec/h264_new_nvdec.c',
  'src/va/nvdec/hevc_nvdec.c',
  'src/va/nvdec/vc1_mspdec.c',
  'src/va/nvdec/mpeg2_mspdec.c',
  'src/va/nvdec/vp8_nvdec.c',
  'src/va/nvdec/vp9_nvdec.c',
  'src/va/nvdec/av1_nvdec.c',
  'src/common/vp9_probs.c',
  'src/common/av1_cdf.c',
  'src/common/av1_grain.c',
  'src/common/bitreader.c',
  'src/va/va/decode/bitstream.c',
  'src/va/va/decode/mpeg2.c',
  'src/va/va/decode/mpeg4.c',
  'src/va/va/decode/mpeg4_packet.c',
  'src/va/va/decode/vc1.c',
  'src/va/va/decode/h264.c',
  'src/va/va/decode/hevc.c',
  'src/va/va/decode/vp8.c',
  'src/va/va/decode/vp9.c',
  'src/va/va/decode/av1.c',
  'src/va/va/buffer.c',
  'src/va/va/context.c',
  'src/va/va/submit.c',
  'src/va/va/pool.c',
  'src/va/va/config.c',
  'src/va/va/driver.c',
  'src/va/va/export.c',
  'src/va/va/export_desc.c',
  'src/va/va/image.c',
  'src/va/va/gpu_select.c',
  'src/va/va/log.c',
  'src/va/va/quarantine.c',
  'src/va/va/surface.c',
  'src/va/va/vtable.c',
  dependencies: va_config,
  gnu_symbol_visibility: 'hidden',
  pic: true,
)
va_driver = shared_module('nvidia_drv_video',
  link_whole: va_core,
  dependencies: va_config,
  name_prefix: '',
  install: true,
  install_dir: libva.get_variable(pkgconfig: 'driverdir'),
)
alias_target('va', va_driver)
va_env = environment({
  'NVD_LOG': 'debug',
  'LIBVA_DRIVER_NAME': 'nvidia',
  'LIBVA_DRIVERS_PATH': meson.project_build_root(),
})
meson.add_devenv(va_env)

va_dep = declare_dependency(link_with: va_core, dependencies: va_config)
rm_tools = []
foreach name : ['rm-smoke', 'rm-timeout', 'rm-copy-local']
  rm_tools += executable(name, 'tests/' + name.replace('-', '_') + '.c',
    include_directories: headers,
    dependencies: va_dep,
    build_by_default: false,
  )
endforeach
msppp_probe = executable('msppp_probe', 'tests/msppp_probe.c',
  dependencies: va_dep, build_by_default: false,
)
alias_target('tools', egl_tools, rm_tools, msppp_probe)

test('rm-abi', abi, suite: 'unit')
test('rm-layers', executable('rm-layers', 'tests/rm_layers.c',
  include_directories: headers,
  dependencies: va_dep,
  build_by_default: false,
), suite: 'unit')
foreach name : [
  'va-profiles', 'va-mpeg4', 'va-vc1', 'va-h264', 'va-hevc', 'va-vp8', 'va-vp9', 'va-av1',
  'bitreader', 'va-gpu-select', 'va-surfaces', 'va-pools', 'va-export',
]
  test(name, executable(name, 'tests/' + name.replace('-', '_') + '.c',
    dependencies: va_dep,
    build_by_default: false,
  ), suite: 'unit')
endforeach
test('trace-kepler', executable('trace-kepler', 'tests/trace_kepler.c', link_with: trace_core, build_by_default: false), suite: 'unit')
test('trace-nvdec', python, args: files('tests/test_trace_vdpau.py'), suite: 'unit')
mpeg2_sources = files('tests/va_mpeg2.c')
mpeg2_deps = [va_dep]
if gst_parsers.found()
  mpeg2_sources += files('tests/mpeg2_ts.c')
  mpeg2_deps += gst_parsers
endif
va_mpeg2 = executable('va-mpeg2', mpeg2_sources,
  dependencies: mpeg2_deps,
  c_args: gst_parsers.found() ? ['-DHAVE_MPEG2_TS'] : [],
  build_by_default: false,
)
test('va-mpeg2', va_mpeg2, suite: 'unit')
gbm_dep = dependency('gbm', required: false)
if gbm_dep.found()
  import_client = shared_module('va-import-client', 'tests/va_import.c',
    dependencies: [gbm_dep, libva, dependency('libdrm'), dl],
    c_args: ['-D_GNU_SOURCE'],
    build_by_default: false,
  )
endif

if gl.found() and egl.found()
  egl_client = shared_module('va-mpeg2-egl', 'tests/va_mpeg2_egl.c',
    dependencies: [gl, egl, dependency('libdrm'), libva,
                   cc.find_library('dl')],
    c_args: ['-D_GNU_SOURCE'],
    build_by_default: false,
  )
  vaapi_drm = dependency('libva-drm', required: false)
  if vaapi_drm.found() and gst_parsers.found()
    h264_client = executable('va-h264-422-egl', 'tests/va_h264_422_egl.c',
      dependencies: [gl, egl, dependency('libdrm'), libva,
                     vaapi_drm, gst_parsers],
      c_args: ['-D_GNU_SOURCE'],
      build_by_default: false,
    )
  endif
endif

test('playback-runner', python, args: ['-B', files('tests/playback/test_playback.py')], suite: 'unit')
subdir('tests/fixtures')
subdir('tests')
subdir('tests/playback')
