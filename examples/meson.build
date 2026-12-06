# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

examples_source = [
  'xnvme_dev.c',
  'xnvme_enum.c',
  'xnvme_hello.c',
  'xnvme_io_async.c',
  'xnvme_single_async.c',
  'xnvme_single_async_reap.c',
  'xnvme_single_async_efd.c',
  'xnvme_single_sync.c',
  'zoned_io_async.c',
  'zoned_io_sync.c',
]

foreach example_source : examples_source
  executable(
    'xnvme-example-' + fs.stem(example_source).replace('xnvme_', '').replace('_', '-'),
    example_source,
    include_directories: [conf_inc, xnvme_inc],
    link_with: xnvmelib,
    link_args: link_args_hardening,
    pie: get_option('hardening'),
    install_rpath: xnvmelib_rpath,
    install: true,
    install_dir: xnvme_libexecdir,
  )
endforeach

if xnvme_cuda_dep.found()
  foreach example : ['xnvme_cuda_initiated.cu', 'xnvme_cuda_assisted.c']
    executable(
      'xnvme-example-' + fs.stem(example).replace('xnvme_', '').replace('_', '-'),
      'gpu' / example,
      include_directories: [conf_inc, xnvme_inc],
      link_with: xnvmelib,
      dependencies: [xnvme_cuda_dep],
      cuda_args: ['-arch=all-major'],
      link_args: link_args_hardening,
      pie: get_option('hardening'),
      install_rpath: xnvmelib_rpath,
      install: true,
      install_dir: xnvme_libexecdir,
    )
  endforeach
endif
