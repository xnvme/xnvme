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
    # meson has no HIP language, so hipcc builds the GPU-issued kernels' object
    xnvmeperf_sources += custom_target(
      'xnvmeperf_hip_kernels.o',
      input: 'xnvmeperf_hip.hip',
      output: 'xnvmeperf_hip_kernels.o',
      depend_files: files(
        'xnvmeperf.h',
        '../../include/libxnvme.h',
        '../../include/libxnvme_hip.h',
        '../../include/libxnvme_spec.h',
      ),
      command: [
        hipcc,
        '-c', '-fPIC', '-O2', '-std=c++17',
        '--offload-arch=' + get_option('hip_offload_arch'),
        '-include', 'xnvme_config.h',
        '-I', meson.project_build_root(),
        '-I', meson.project_source_root() / 'include',
        '-I', meson.current_source_dir(),
        '@INPUT@', '-o', '@OUTPUT@',
      ],
    )
    xnvmeperf_deps += [hip_dep]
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
      install: true,
      install_dir: xnvme_libexecdir,
    )
  endforeach

  # Mediation of NVMe reads, on the NVMe driver of the upcie backend through its private headers;
  # it times with the TSC, so x86_64 only
  if conf_data.get('XNVME_BE_UPCIE_ENABLED') and host_machine.cpu_family() == 'x86_64'
    libexec_names += 'xnvme-perf-mediate'
    executable(
      'xnvme-perf-mediate',
      [files('perf_mediate.c'), xnvme_vcs_h],
      include_directories: xnvmelib_inc,
      link_args: link_args_hardening,
      pie: get_option('hardening'),
      link_with: xnvmelib,
      install_rpath: xnvmelib_rpath,
      dependencies: [thread_dep, upcie_ipc_dep],
      install: true,
      install_dir: xnvme_libexecdir,
    )
  endif
else
  warning('No support for threads, skipping xnvmeperf')
endif
