# Register the full inventory without consulting previously generated files.
# Procedural recipes share intermediates, so expose their outputs as a group.
streams = fs.read('streams.txt').strip().split()
browser = run_command(python, '-c',
  '''import re,sys; print(*re.findall('option value="([^"]+)"', open(sys.argv[1]).read()))''',
  files('../../samples/codec-test.html'), check: true).stdout().strip().split()
browser_deps = [media['vp8-ip.ivf'], media['vp9-inter-12bit.ivf'], media['av1-inter-10bit.ivf'], media['vc1-ip.vc1']]
run_target('codec-test', command: [find_program('sh'), files('../../samples/gencodec-test.sh'),
    meson.project_build_root() / 'codec-test'],
  env: ['NV_TEST_MEDIA=' + meson.project_build_root() / 'tests/fixtures'], depends: browser_deps)
all_media = []
foreach name, clip : media
  all_media += clip
endforeach
foreach family : ['mpeg2', 'mpeg4', 'h264', 'hevc', 'vc1', 'vp8', 'av1', 'browser']
  outputs = []
  inputs = []
  recipes = files('../../samples/va/common.sh')
  if family == 'browser'
    outputs = browser
    inputs = browser_deps
    recipes += files('../../samples/gencodec-test.sh', '../../samples/codec-test.html')
  else
    foreach stream : streams
      codec = stream.split('-')[0]
      if codec == family or (family == 'vc1' and codec == 'wmv3') or (family == 'mpeg4' and codec == 'h263')
        outputs += stream
      endif
    endforeach
    if family == 'mpeg2'
      recipes += files('../../samples/va/mpeg2.py')
    else
      recipes += files('../../samples/va/' + family + '.sh')
    endif
    if family == 'mpeg4'
      inputs += media['mpeg4-ipb.m4v']
      recipes += files('../gen-mpeg4-rvlc.py')
    elif family == 'vc1'
      recipes += files('../gen-vc1-b.py', '../gen-vc1-interlace.py', '../gen-vc1-range.py')
    elif family == 'h264'
      recipes += files('../gen-h264-bff.py')
    endif
  endif
  batch = custom_target('playback-' + family, output: outputs,
    command: [bash, files('../../samples/genplayback.sh'),
              meson.project_build_root(), family, '@OUTPUT@'],
    depends: inputs, depend_files: recipes, build_by_default: false)
  all_media += batch
  foreach i : range(outputs.length())
    assert(not media.has_key(outputs[i]), 'Duplicate playback sample ' + outputs[i])
    media += {outputs[i]: batch[i]}
  endforeach
endforeach
alias_target('playback-samples', all_media)

runner = files('playback.py')
samples = get_option('playback_samples')
if samples == ['all']
  samples = media.keys()
endif

foreach app : get_option('playback_apps')
  foreach route : get_option('playback_routes')
    foreach variant : get_option('playback_envs')
      # Chrome and Chromium share the single-object Vulkan import path.
      settings = variant.split('+')
      if app == 'chrome' and 'NVD_SPLIT_PLANES=1' in settings
        continue
      endif
      label = settings[0]
      foreach sample : samples
        name = '-'.join([app, route, label, sample])
        input = media.has_key(sample) ? [media[sample]] : []
        test(name, python,
          args: runner + [app, route, variant, sample, va_driver.full_path()] + input,
          depends: va_driver,
          suite: ['playback', app, route, label, sample.split('-')[0]],
          is_parallel: false,
          timeout: 90,
        )
      endforeach
    endforeach
  endforeach
endforeach
