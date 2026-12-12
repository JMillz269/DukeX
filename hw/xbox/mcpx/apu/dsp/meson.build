# The JIT engine is a Rust library (dsp56300). There is no iOS build of it
# yet, and its JIT needs executable memory that iOS only gives through the
# app's own JIT path, so iOS builds the C interpreter only.
if host_is_ios
  dsp56300_emu_ffi = dependency('', required: false)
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
