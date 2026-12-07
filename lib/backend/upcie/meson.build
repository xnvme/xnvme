# SPDX-FileCopyrightText: Simon A. F. Lund
# SPDX-License-Identifier: BSD-3-Clause

xnvmelib_upcie_source = files(
  'xnvme_be_upcie_admin.c',
  'xnvme_be_upcie_async.c',
  'xnvme_be_upcie_async_cuda.c',
  'xnvme_be_upcie_async_hip.c',
  'xnvme_be_upcie_configs.c',
  'xnvme_be_upcie_cplane.c',
  'xnvme_be_upcie_cplane_client.c',
  'xnvme_be_upcie_cplane_serve.c',
  'xnvme_be_upcie_cplane_serve_conn.c',
  'xnvme_be_upcie_cplane_serve_ioqpair.c',
  'xnvme_be_upcie_cplane_serve_mem.c',
  'xnvme_be_upcie_cplane_share.c',
  'xnvme_be_upcie_cuda_gpu.c',
  'xnvme_be_upcie_dev.c',
  'xnvme_be_upcie_dev_cuda.c',
  'xnvme_be_upcie_dev_hip.c',
  'xnvme_be_upcie_hip_cqmirror.c',
  'xnvme_be_upcie_hip_gpu.c',
  'xnvme_be_upcie_ipc_client.c',
  'xnvme_be_upcie_ipc_serve.c',
  'xnvme_be_upcie_mem.c',
  'xnvme_be_upcie_mem_cuda.c',
  'xnvme_be_upcie_mem_hip.c',
  'xnvme_be_upcie_qinfo.c',
  'xnvme_be_upcie_sync.c',
  'xnvme_be_upcie_vfio.c',
)
xnvmelib_source += xnvmelib_upcie_source

if conf_data.get('XNVME_BE_UPCIE_CUDA_ENABLED')
  xnvmelib_source += files('xnvme_be_upcie_cuda_cqmirror.cu')
endif

# meson has no HIP language, so hipcc builds the kernel's object
if conf_data.get('XNVME_BE_UPCIE_HIP_ENABLED')
  hipcc = find_program('hipcc', dirs: ['/opt/rocm/bin'])
  xnvmelib_source += custom_target(
    'xnvme_be_upcie_hip_cqmirror.o',
    input: 'xnvme_be_upcie_hip_cqmirror.hip',
    output: 'xnvme_be_upcie_hip_cqmirror.o',
    depend_files: 'xnvme_be_upcie_hip_cqmirror.h',
    command: [
      hipcc, '-c', '-fPIC', '--offload-arch=' + get_option('hip_offload_arch'), '-O2',
      '-I', meson.current_source_dir(),
      '@INPUT@', '-o', '@OUTPUT@',
    ],
  )
endif

xnvmelib_inc += include_directories('.')
