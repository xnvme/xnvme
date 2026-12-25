# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

# Unit tests of what libxnvme does not export. Each is linked with the objects
# of libxnvme, since the version script of the shared libxnvme hides every
# symbol libxnvme.map does not list. They need no device and are not installed.
# They check with assert() too, so NDEBUG, which a release build defines, is
# undefined for them.
unit_tests = ['crc.c']

# The NVMe driver of the upcie backend, lib/backend/upcie/nvme/, on registers
# and queues in host memory
if conf_data.get('XNVME_BE_UPCIE_ENABLED')
  unit_tests += [
    'upcie_dmabuf_map.c',
    'upcie_homi_local.c',
    'upcie_nvme_admin_timeout.c',
    'upcie_nvme_fatal.c',
    'upcie_nvme_mmio_cc.c',
    'upcie_nvme_mmio_doorbell.c',
    'upcie_nvme_qid.c',
    'upcie_nvme_server.c',
    'upcie_nvme_shutdown.c',
    'upcie_nvme_sync_wait.c',
  ]
endif

foreach src : unit_tests
  e = executable(
    'xnvme-unit-' + fs.stem(src).replace('_', '-'),
    src,
    include_directories: xnvmelib_inc,
    c_args: ['-UNDEBUG'],
    link_whole: [xnvme_core_part, xnvme_cli_part, xnvme_pp_part],
    link_language: conf_data.get('XNVME_BE_UPCIE_CUDA_ENABLED') ? 'cpp' : 'c',
    dependencies: xnvmelib_deps,
    install: false,
  )
  test('unit - ' + fs.stem(src), e, suite: 'unit')
endforeach
