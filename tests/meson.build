# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

tests_prefix = 'xnvme-test-'

tests = {
  'adm.c': [
    ['idfy, no args', ['idfy', '1GB', '--cns', '0x0']],
    ['idfy, cntid=0x0', ['idfy', '1GB', '--cns', '0x0', '--cntid', '0x0', '--setid', '0x0', '--uuid', '0x0']],
    ['idfy-ns', ['idfy-ns', '1GB']],
    ['idfy-ctrlr', ['idfy-ctrlr', '1GB']],
  ],
  'async_intf.c': [
    ['count=1', ['init_term', '1GB', '--count', '1', '--qdepth', '64']],
    ['count=2', ['init_term', '1GB', '--count', '2', '--qdepth', '64']],
    ['count=4', ['init_term', '1GB', '--count', '4', '--qdepth', '64']],
    ['count=8', ['init_term', '1GB', '--count', '8', '--qdepth', '64']],
    ['count=16', ['init_term', '1GB', '--count', '16', '--qdepth', '64']],
    ['count=32', ['init_term', '1GB', '--count', '32', '--qdepth', '64']],
    ['init_io_term', ['init_io_term', '1GB', '--count', '2', '--qdepth', '8']],
    ['reap nil', ['reap', '1GB', '--qdepth', '8', '--async', 'nil']],
    ['reap emu', ['reap', '1GB', '--qdepth', '64', '--async', 'emu']],
    ['reap thrpool', ['reap', '1GB', '--qdepth', '64', '--async', 'thrpool']],
    ['reap_flush', ['reap_flush', '1GB', '--qdepth', '8']],
    ['reap_cmd_fail emu', ['reap_cmd_fail', '1GB', '--qdepth', '8', '--async', 'emu']],
    ['reap_cmd_fail thrpool', ['reap_cmd_fail', '1GB', '--qdepth', '8', '--async', 'thrpool']],
    ['cmd_errno emu', ['cmd_errno', '1GB', '--qdepth', '8', '--be', 'ramdisk_emu']],
    ['cb nil', ['cb', '1GB', '--qdepth', '8', '--async', 'nil']],
    ['cb emu', ['cb', '1GB', '--qdepth', '64', '--async', 'emu']],
    ['cb thrpool', ['cb', '1GB', '--qdepth', '64', '--async', 'thrpool']],
    ['term_outstanding', ['term_outstanding', '1GB', '--qdepth', '8']],
    ['mode', ['mode', '1GB']],
  ],
  'be.c': [
    ['caps', ['caps']],
  ],
  'bits.c': [
    ['get-set', ['get-set']],
  ],
  'cmd_prep.c': [
    ['fields', ['fields']],
    ['conditions', ['conditions']],
    ['ranges', ['ranges']],
    ['sizes', ['sizes']],
  ],
  'buf.c': [
    ['alloc', ['buf_alloc_free', '1GB', '--count', '31']],
    ['virt_alloc', ['buf_virt_alloc_free', '1GB', '--count', '31']],
    ['alloc_threads', ['buf_alloc_free_threads', '1GB', '--count', '5000']],
    ['props', ['buf_props', '1GB']],
    ['helpers', ['buf_helpers', '1GB']],
  ],
  'cli.c': [
    ['optional', ['optional']],
    ['numeric', ['numeric', '--nqueues', '4', '--dev-id', '7', '--max-io-bytes', '131072']],
    ['numeric, not given', ['numeric']],
    ['opts', ['opts', '1GB', '--be', 'ramdisk', '--core_mask', '0x3', '--iova_mode', 'pa',
              '--adrfam', 'IPv6', '--subnqn', 'nqn.2014-08.org.nvmexpress.discovery',
              '--hostnqn', 'nqn.2014-08.org.nvmexpress:uuid:00000000-0000-0000-0000-000000000000']],
  ],
  'compare.c': [
    ['no args', ['compare', '1GB']],
    ['slba=0 nlb=7', ['compare', '1GB', '--slba', '0', '--nlb', '7']],
  ],
  'copy.c': [
    ['no args', ['copy', '1GB']],
    ['slba=0 sdlba=8', ['copy', '1GB', '--slba', '0', '--nlb', '7', '--sdlba', '8']],
    ['slba=8 sdlba=0', ['copy', '1GB', '--slba', '8', '--nlb', '7', '--sdlba', '0']]],
  'ctrlr.c': [],
  'dd.c': [],
  'delay_identification.c': [
    ['open', ['open', '1GB']]
  ],
  'dual_be.c': [],
  'multi_ctrlr.c': [],
  'enum.c': [
    ['open', ['open', '--count', '4']],
    ['multi', ['multi', '--count', '4']],
  ],
  'file.c': [
    ['write-read', ['write-read', '1GB', '8']],
  ],
  'ioworker.c': [
    ['verify', ['verify', '1GB']],
    ['verify_flush', ['verify-flush', '1GB']],
    ['verify_flush emu', ['verify-flush', '1GB', '--async', 'emu']],
    ['verify_flush emu vec-cnt=4', ['verify-flush', '1GB', '--async', 'emu', '--vec-cnt', '4']],
    ['verify_sync', ['verify-sync', '1GB']],
    ['verify vec-cnt=4', ['verify', '1GB', '--vec-cnt', '4']],
    ['verify_sync vec-cnt=4', ['verify-sync', '1GB', '--vec-cnt', '4']],
    ['verify direct=1', ['verify', '1GB', '--direct', '1']],
    ['verify_sync direct=1', ['verify-sync', '1GB', '--direct', '1']],
    ['verify vec-cnt=4 direct=1', ['verify', '1GB', '--vec-cnt', '4', '--direct', '1']],
    ['verify_sync vec-cnt=4 direct=1', ['verify-sync', '1GB', '--vec-cnt', '4', '--direct', '1']],
  ],
  'kv.c': [],
  'kvs.c': [],
  'cp.c': [],
  'slm.c': [],
  'lblk.c': [
    ['io', ['io', '1GB']],
    ['write_zeroes', ['write_zeroes', '1GB']],
  ],
  'nvm.c': [
    ['enum', ['enum']],
    ['info', ['info', '1GB']],
    ['idfy', ['idfy', '1GB']],
    ['read', ['read', '1GB', '--slba', '0x0', '--nlb', '0']],
    ['write', ['write', '1GB', '--slba', '0x0', '--nlb', '0']],
    ['write-zeros', ['write-zeros', '1GB', '--slba', '0x0', '--nlb', '0']],
    ['write-dir', ['write-dir', '1GB', '--slba', '0x0', '--nlb', '7']],
    ['write-read-pi, prchk not set', ['write-read-pi', '1GB', '--slba', '0x0', '--nlb', '8', '--pract', '1']],
    ['write-read-pi, prchk=0x4', ['write-read-pi', '1GB', '--slba', '0x0', '--nlb', '0', '--pract', '1', '--prchk', '0x4']],
    ['write-read-pi, prchk=0x5', ['write-read-pi', '1GB', '--slba', '0x0', '--nlb', '0', '--pract', '1', '--prchk', '0x5']],
  ],
  'scc.c': [
    ['idfy', ['idfy', '1GB']],
    ['support', ['support', '1GB']],
    ['scopy', ['scopy', '1GB']],
    ['scopy clear', ['scopy', '1GB', '--clear']],
    ['scopy-msrc', ['scopy-msrc', '1GB']],
    ['scopy-msrc clear', ['scopy-msrc', '1GB', '--clear']],
  ],
  'spec.c': [
    ['idfy-offsets', ['idfy-offsets']],
    ['idfy-masks', ['idfy-masks']],
    ['status-masks', ['status-masks']],
    ['sqe-dwords', ['sqe-dwords']],
    ['fs-masks', ['fs-masks']],
    ['pif-reftag', ['pif-reftag']],
    ['cp-slm-pp', ['cp-slm-pp']],
    ['base-zns-pp', ['base-zns-pp']],
  ],
  'threads.c': [
    ['reopen', ['reopen', '1GB', '--count', '5']],
    ['init_term', ['init_term', '1GB', '--count', '200', '--qdepth', '64']],
  ],
  'xnvme_cli.c': [
    ['dev-open-multi, one', ['dev-open-multi', '1GB']],
    ['dev-open-multi, two', ['dev-open-multi', '1GB', '1GB']],
    ['dev-open-multi-fail, first', ['dev-open-multi-fail', 'nosuchdev']],
    ['dev-open-multi-fail, last', ['dev-open-multi-fail', '1GB', 'nosuchdev']],
  ],
  'xnvme_file.c': [],
  'znd_append.c': [],
  'znd_explicit_open.c': [],
  'znd_state.c': [],
  'znd_zrwa.c': [],
  'zns.c': [],
  'async_limbo.c': [],
  'map.c': [],
}

# Issues the raw NVME_IOCTL_ADMIN64_CMD itself, bypassing xNVMe's own command
# path, which never selects it; only built where that ioctl ABI exists
if is_linux and cc.has_header_symbol('linux/nvme_ioctl.h', 'NVME_IOCTL_ADMIN64_CMD')
  tests += {'cuse_admin64_identify.c': []}
endif

# Reads the flags of the io_uring from the queue of the liburing backend
if conf_data.get('XNVME_BE_LIBURING_ENABLED')
  tests += {'liburing.c': []}
endif

# Takes the exporting device by its vfio cdev, with uPCIe's vfio-cdev and iommufd helpers
if is_linux and upcie_dep.found()
  tests += {'dmabuf_vfio.c': []}
  tests += {'aisio.c': [['check', ['check']]]}
endif

if is_linux
  tests += {'dmabuf_udmabuf.c': []}
  tests += {'queue_info.c': []}
  tests += {'dev_event.c': []}
endif

# Drives a controller with the NVMe driver of the upcie backend, through its private headers
if conf_data.get('XNVME_BE_UPCIE_ENABLED')
  tests += {'upcie_nvme.c': []}
endif

tests_exe = {}
tests_bins = []
foreach test_source, tests_args : tests
  e = executable(
    tests_prefix + fs.stem(test_source).replace('_', '-'),
    test_source,
    include_directories: test_source == 'upcie_nvme.c' ? xnvmelib_inc : [conf_inc, xnvme_inc, xnvme_priv_inc],
    link_with: xnvmelib,
    link_args: link_args_hardening,
    pie: get_option('hardening'),
    dependencies: (
      [thread_dep]
      + (test_source == 'liburing.c' ? [uring_dep] : [])
      + (test_source in ['map.c', 'dual_be.c', 'queue_info.c'] and conf_data.get('XNVME_HIP_ENABLED') ? [hip_dep] : [])
      + (test_source == 'queue_info.c' and conf_data.get('XNVME_BE_UPCIE_CUDA_ENABLED') ? [cuda_dep] : [])
      + (test_source == 'dmabuf_vfio.c' ? [upcie_dep] : [])
      + (test_source == 'upcie_nvme.c' ? [upcie_ipc_dep] : [])
    ),
    install_rpath: xnvmelib_rpath,
    install: true,
    install_dir: xnvme_libexecdir,
  )
  tests_exe += {fs.stem(test_source): e}
  tests_bins += e
  foreach test_args : tests_args
    test_name = test_args[0]
    test(
      'tests - '+fs.stem(test_source)+', '+test_name,
      e,
      args : test_args[1],
      suite : fs.stem(test_source),
    )
  endforeach
endforeach

# The thread pool reads its thread count from the environment; a count of 0
# fails the queue init, so the case fails when, and only when, the name is read
thrpool_nthreads = [
  ['XNVME_BE_THRPOOL_ASYNC_NTHREADS', '1', false],
  ['XNVME_BE_THRPOOL_ASYNC_NTHREADS', '0', true],
]
if conf_data.get('XNVME_BE_THRPOOL_ENABLED') and conf_data.get('XNVME_BE_RAMDISK_ENABLED')
  foreach t : thrpool_nthreads
    test(
      'tests - async_intf, thrpool ' + t[0] + '=' + t[1],
      tests_exe['async_intf'],
      args: ['init_term', '1GB', '--count', '1', '--qdepth', '64', '--be', 'ramdisk_thrpool'],
      env: {t[0]: t[1]},
      should_fail: t[2],
      suite: 'async_intf',
    )
  endforeach
  test(
    'tests - async_intf, cmd_errno thrpool',
    tests_exe['async_intf'],
    args: ['cmd_errno', '1GB', '--qdepth', '8', '--be', 'ramdisk_thrpool'],
    suite: 'async_intf',
  )
endif

test(
  'tests - cli, opts, --be too long',
  tests_exe['cli'],
  args: ['opts', '1GB', '--be', 'ramdisk_ramdisk_ramdisk_ramdisk_'],
  should_fail: true,
  suite: 'cli',
)

test(
  'tests - no sub-header includes libxnvme.h',
  python3,
  args: [files('sub_headers.py'), meson.project_source_root() / 'include'],
)

# OpenCL C only on Linux, where clang ships the OpenCL headers in every
# distribution CI builds on
if cc.get_argument_syntax() == 'gcc'
  cxx = find_program('c++', 'g++', 'clang++', required: false)
  clang = find_program('clang', required: false)
  test(
    'tests - the standalone headers compile on their own',
    python3,
    args: [
      files('standalone_headers.py'),
      cc.cmd_array()[-1],
      cxx.found() ? cxx.full_path() : '-',
      (is_linux and clang.found()) ? clang.full_path() : '-',
      meson.project_source_root() / 'include',
    ],
  )
endif

test(
  'tests - printers are declared in libxnvme_pp.h only',
  python3,
  args: [files('pp_header.py'), meson.project_source_root() / 'include'],
)

nm = find_program('nm', required: false)
if nm.found()
  test(
    'tests - the parts of libxnvme depend on each other one way',
    python3,
    args: [files('lib_parts.py'), nm.full_path(), xnvme_core_part, xnvme_cli_part, xnvme_pp_part],
  )
endif

# Unit tests of internals, linked with the objects of libxnvme
subdir('unit')
