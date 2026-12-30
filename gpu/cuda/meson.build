# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

xnvme_cuda_lib = library(
  'xnvme-cuda',
  'xnvme_cuda.cu',
  include_directories: [xnvme_inc],
  dependencies: [cuda_dep, upcie_dep],
  link_with: xnvmelib,
  cuda_args: ['-arch=all-major'],
  version: meson.project_version(),
  install_dir: xnvmelib_libdir,
  install_rpath: xnvmelib_rpath,
  install: true,
)
install_headers('xnvme_cuda.h')

xnvme_cuda_dep = declare_dependency(
  link_with: xnvme_cuda_lib,
  include_directories: include_directories('.'),
  dependencies: [cuda_dep],
)

pconf.generate(
  xnvme_cuda_lib,
  install_dir: xnvmelib_libdir + '/pkgconfig',
  version: meson.project_version(),
  requires: ['xnvme'],
  name: 'xNVMe CUDA',
  filebase: 'xnvme-cuda',
  description: 'NVMe queues of xNVMe driven from CUDA kernels',
)
