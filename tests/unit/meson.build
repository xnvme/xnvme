# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

# Unit tests of what libxnvme does not export. Each is linked with the objects
# of libxnvme, since the version script of the shared libxnvme hides every
# symbol libxnvme.map does not list. They need no device and are not installed.
unit_tests = ['crc.c']

foreach src : unit_tests
  e = executable(
    'xnvme-unit-' + fs.stem(src).replace('_', '-'),
    src,
    include_directories: xnvmelib_inc,
    objects: xnvmelib.extract_all_objects(recursive: true),
    dependencies: xnvmelib_deps,
    install: false,
  )
  test('unit - ' + fs.stem(src), e, suite: 'unit')
endforeach
