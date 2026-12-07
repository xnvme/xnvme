# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

# Unit tests of what libxnvme does not export. Each is linked against the static
# libxnvme, since the version script of the shared libxnvme hides every symbol
# libxnvme.map does not list. They need no device and are not installed.
unit_tests = ['crc.c']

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
    link_with: unit_lib,
    dependencies: xnvmelib_deps,
    install: false,
  )
  test('unit - ' + fs.stem(src), e, suite: 'unit')
endforeach
