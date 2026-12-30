generator = files('media.py')
catalog = run_command(python, generator, 'list', check: true).stdout().strip().split('\n')
media = {}
references = {}
compat = []
vdpau_refs = []
foreach row : catalog
  fields = row.split()
  name = fields[0]
  id = name.split('.')[0]
  recipes = []
  if name.startswith('vp9-')
    recipes += files('../../samples/va/vp9-reference.py')
  endif
  clip = custom_target('fixture-' + id,
    output: name, command: [python, generator, 'generate', '@OUTPUT@'],
    depend_files: recipes, build_by_default: false)
  media += {name: clip}
  if fields[1] == 'compat'
    compat += clip
  endif
  if id in ['mpeg2-ip', 'mpeg2-ipb', 'mpeg4-ip', 'mpeg4-ipb', 'vc1-ip', 'h264-ip', 'hevc-ip',
            'vp9-key', 'vp9-inter', 'vp9-display-order', 'vp9-segmentation', 'vp9-tiles']
    vendor_ref = custom_target('vdpau-' + id, input: clip, output: id + '.vdpau.nv12',
      command: [python, generator, 'vdpau', '@INPUT@', '@OUTPUT@'], build_by_default: false)
    vdpau_refs += vendor_ref
    if name.startswith('mpeg2-')
      references += {name: vendor_ref}
    endif
  endif
  if name.startswith('mpeg2-')
    if 'fixture' in groups
      test('va-' + id, va_mpeg2, args: [clip], suite: 'fixture')
    endif
  else
    ref = custom_target('reference-' + id,
      input: clip, output: id + '.' + fields[2],
      command: [python, generator, 'reference', '@INPUT@', '@OUTPUT@'],
      build_by_default: false)
    references += {name: ref}
  endif
endforeach
alias_target('compat-samples', compat)
alias_target('vdpau-references', vdpau_refs)
configure_file(output: 'compat.txt', command: [python, generator, 'compat'], capture: true)
run_target('trace-compat', command: [python, trace_launcher, '--auto-output'], depends: compat)
