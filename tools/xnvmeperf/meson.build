# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

if thread_dep.found()
  xnvmeperf_sources = [files('xnvmeperf.c'), xnvme_vcs_h]
  xnvmeperf_deps = [thread_dep]

  # The bounce path, the roofline and the GPU buffers of io_uring_dmabuf: plain
  # C against the CUDA or HIP runtime. HIP only when CUDA is off, so a host
  # with both runtimes gets one set of definitions, the CUDA one.
  if conf_data.get('XNVME_CUDA_ENABLED')
    xnvmeperf_sources += files('xnvmeperf_cuda.c')
    xnvmeperf_deps += [cuda_dep]
  elif conf_data.get('XNVME_HIP_ENABLED')
    xnvmeperf_sources += files('xnvmeperf_hip.c')
    xnvmeperf_deps += [hip_dep]
  endif

  # Every program builds every source: perf_xfer.c uses the GPU copy path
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
