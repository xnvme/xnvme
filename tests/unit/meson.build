# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

# Unit tests of what libxnvme does not export. Each is linked against the static
# libxnvme, since the version script of the shared libxnvme hides every symbol
# libxnvme.map does not list. They need no device and are not installed. They
# check with assert() too, so NDEBUG, which a release build defines, is undefined
# for them.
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
  ]
endif

if get_option('default_library') == 'both'
  unit_lib = xnvmelib.get_static_lib()
elif get_option('default_library') == 'static'
  unit_lib = xnvmelib
else
  warning('default_library=shared builds no static libxnvme, so the unit tests are not built')
  unit_tests = []
endif

foreach src : unit_tests
  e = executable(
    'xnvme-unit-' + fs.stem(src).replace('_', '-'),
    src,
    include_directories: xnvmelib_inc,
    c_args: ['-UNDEBUG'],
    link_with: unit_lib,
    dependencies: xnvmelib_deps,
    install: false,
  )
  test('unit - ' + fs.stem(src), e, suite: 'unit')
endforeach
