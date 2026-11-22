# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

if thread_dep.found()
  xnvmeperf_sources = [files('xnvmeperf.c'), xnvme_vcs_h]
  xnvmeperf_deps = [thread_dep]

  xnvmeperf_cuda_args = []
  if conf_data.get('XNVME_BE_UPCIE_CUDA_ENABLED')
    xnvmeperf_sources += files('xnvmeperf_cuda.cu')
    xnvmeperf_deps += [cuda_dep]
    xnvmeperf_cuda_args = cuda_arch_args
  endif

  # The ROCm twin of the bounce path and roofline: plain C against the HIP
  # runtime, as the library's HIP backend is. Only when CUDA is off, so a host
  # with both runtimes gets one set of definitions, the CUDA one.
  if conf_data.get('XNVME_BE_UPCIE_HIP_ENABLED') and not conf_data.get('XNVME_BE_UPCIE_CUDA_ENABLED')
    xnvmeperf_sources += files('xnvmeperf_hip.c')
    xnvmeperf_deps += [hip_dep]
  endif

  # The GPU-issued modes for HIP: meson has no HIP language, so hipcc builds the object, kernels
  # and host code, as for the HIP example
  xnvmeperf_c_args = []
  if conf_data.get('XNVME_BE_UPCIE_HIP_ENABLED')
    xnvmeperf_hipcc = find_program('hipcc', dirs: ['/opt/rocm/bin'])
    xnvmeperf_sources += custom_target(
      'xnvmeperf_hip_run.o',
      input: 'xnvmeperf_hip_run.hip',
      output: 'xnvmeperf_hip_run.o',
      depfile: 'xnvmeperf_hip_run.o.d',
      command: [
        xnvmeperf_hipcc, '-c', '-fPIC', '--offload-arch=' + get_option('hip_offload_arch'),
        '-O2', '-DXNVMEPERF_HIP_RUN',
        '-I', meson.project_source_root() / 'include',
        '-MD', '-MF', '@DEPFILE@',
        '@INPUT@', '-o', '@OUTPUT@',
      ],
    )
    xnvmeperf_deps += [hip_dep]
    xnvmeperf_c_args += ['-DXNVMEPERF_HIP_RUN']
  endif

  # Every program builds every source: xnvmeperf_cuda.cu calls fill_pattern() and
  # print_intermediate_result() of xnvmeperf.c, and perf_xfer.c the GPU copy path.
  foreach prog : [
    ['xnvme-perf-storage', 'perf_storage.c'],
    ['xnvme-perf-buf', 'perf_buf.c'],
    ['xnvme-perf-xfer', 'perf_xfer.c'],
  ]
    libexec_names += prog[0]
    executable(
      prog[0],
      xnvmeperf_sources + files(prog[1]),
      include_directories: [conf_inc, xnvme_inc, xnvme_priv_inc],
      link_args: link_args_hardening,
      pie: get_option('hardening'),
      link_with: xnvmelib,
      install_rpath: xnvmelib_rpath,
      dependencies: xnvmeperf_deps,
      cuda_args: xnvmeperf_cuda_args,
      c_args: xnvmeperf_c_args,
      install: true,
      install_dir: xnvme_libexecdir,
    )
  endforeach
else
  warning('No support for threads, skipping xnvmeperf')
endif
