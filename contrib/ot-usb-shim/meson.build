libusb_dep = dependency('libusb-1.0', required: true)
shared_library('ot_libusb_shim',
  files('libot_libusb_shim.c'),
  dependencies: [
    libusb_dep.partial_dependency(compile_args: true, includes: true),
    threads,
  ],
  install: false,
)
