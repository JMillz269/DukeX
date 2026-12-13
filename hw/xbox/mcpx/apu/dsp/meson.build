# The JIT engine is a Rust library (dsp56300). On iOS it needs a patch to run
# from the app's JIT mapping, so ios/ci/build-dsp56300.sh builds it ahead of
# meson. Without that build, iOS uses the C interpreter only.
if host_is_ios
  dsp56300_ios = meson.project_source_root() / 'build-ios-dsp56300'
  if fs.exists(dsp56300_ios / 'lib' / 'libdsp56300_emu_ffi.a')
    dsp56300_emu_ffi = declare_dependency(
      link_args: [dsp56300_ios / 'lib' / 'libdsp56300_emu_ffi.a', '-liconv'],
      include_directories: include_directories('../../../../../build-ios-dsp56300/include'),
    )
  else
    warning('dsp56300 is not built for iOS: DSP interpreter only')
    dsp56300_emu_ffi = dependency('', required: false)
  endif
else
  dsp56300_emu_ffi = dependency('dsp56300-emu-ffi', fallback: ['dsp56300', 'dsp56300_dep'])
endif
have_dsp_jit = dsp56300_emu_ffi.found()

subdir('interp')

libdsp_sources = files(['dsp.c', 'dsp_c.c', 'dsp_dma.c'])
if have_dsp_jit
  libdsp_sources += files('dsp_jit.c')
endif

libdsp = static_library(
  'dsp',
  libdsp_sources + genh,
  c_args: have_dsp_jit ? ['-DXEMU_HAVE_DSP_JIT=1'] : [],
  dependencies: [dsp56300_emu_ffi],
)

dsp = declare_dependency(
  objects: [
    libdsp.extract_all_objects(recursive: false),
    libdsp_cpu_interp.extract_all_objects(recursive: false),
  ],
  dependencies: [dsp56300_emu_ffi],
)

mcpx_ss.add(dsp, files('gp_ep.c'))
