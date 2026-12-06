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

if conf_data.get('XNVME_BE_UPCIE_HIP_ENABLED')
  executable(
    'xnvme-example-hip-mem-map',
    'xnvme_hip_mem_map.c',
    include_directories: [conf_inc, xnvme_inc],
    link_with: xnvmelib,
    dependencies: [hip_dep],
    link_args: link_args_hardening,
    pie: get_option('hardening'),
    install_rpath: xnvmelib_rpath,
    install: true,
    install_dir: xnvme_libexecdir,
  )

  # meson has no HIP language, so hipcc builds the example's object, kernel and host code
  hipcc = find_program('hipcc', dirs: ['/opt/rocm/bin'])
  executable(
    'xnvme-example-hip',
    custom_target(
      'xnvme_hip.o',
      input: 'xnvme_hip.hip',
      output: 'xnvme_hip.o',
      depfile: 'xnvme_hip.o.d',
      command: [
        hipcc, '-c', '-fPIC', '--offload-arch=' + get_option('hip_offload_arch'), '-O2',
        '-I', meson.project_source_root() / 'include',
        '-MD', '-MF', '@DEPFILE@',
        '@INPUT@', '-o', '@OUTPUT@',
      ],
    ),
    link_with: xnvmelib,
    dependencies: [hip_dep],
    link_args: link_args_hardening,
    pie: get_option('hardening'),
    install_rpath: xnvmelib_rpath,
    install: true,
    install_dir: xnvme_libexecdir,
  )
endif

if conf_data.get('XNVME_BE_UPCIE_CUDA_ENABLED')
  foreach example: ['xnvme_cuda', 'xnvme_cuda_mem_map']
    executable(
      'xnvme-example-' + example.replace('xnvme_', '').replace('_', '-'),
      example + '.cu',
      include_directories: [conf_inc, xnvme_inc],
      link_with: xnvmelib,
      dependencies: [cuda_dep],
      cuda_args: cuda_arch_args,
      link_args: link_args_hardening,
      pie: get_option('hardening'),
      install_rpath: xnvmelib_rpath,
      install: true,
      install_dir: xnvme_libexecdir,
    )
  endforeach
endif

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
