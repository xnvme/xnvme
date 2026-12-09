# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

project(
  'xnvme',
  'c',
  version: '0.8.1',
  license: 'BSD-3-Clause',
  default_options: [
    'c_std=gnu11',
    'warning_level=2',
    'buildtype=release',
    'default_library=both',
    'b_staticpic=true',
    'b_ndebug=if-release',
  ],
  meson_version: '>=0.63'
)

pconf = import('pkgconfig')
fs = import('fs')

#
# Pre-flight check, operating system and compiler arguments
#
system_support = ['freebsd', 'linux', 'windows', 'darwin']
system = host_machine.system()
message('host_machine.system:', system)
if not system_support.contains(system)
    error('Unsupported system type "@0@"'.format(exec_env))
endif
foreach sys : system_support
    set_variable('is_' + sys, system == sys)
endforeach

spdk_rdma_option = get_option('with-spdk-rdma')

if not is_linux and spdk_rdma_option.enabled()
  error('XNVMe with SPDK RDMA support is not currently supported on this system configuration.')
endif

cc = meson.get_compiler('c')
cc_flags = [
  '-Wno-missing-braces',
  '-Wno-cast-function-type',
  '-Wno-strict-aliasing'
]

add_project_arguments(
  cc.get_supported_arguments(cc_flags),
  language: 'c'
)

if not is_windows
  # '-flto=auto' lets GCC parallelize LTRANS; falls back to bare '-flto'
  # for compilers that do not accept the suffix (e.g. clang).
  flto_args = cc.get_supported_arguments(['-flto=auto'])
  if flto_args.length() == 0
    flto_args = ['-flto']
  endif
  add_project_arguments(flto_args, language: 'c')
  # Without it, libxnvme.a holds LTO bytecode only, which no other compiler,
  # or one of another version, can link. Checked with the LTO flags, as Apple
  # clang takes it alone but rejects it next to them
  if cc.has_multi_arguments(flto_args + ['-ffat-lto-objects'])
    add_project_arguments('-ffat-lto-objects', language: 'c')
  endif
  add_project_link_arguments(flto_args, language: 'c')
endif

link_args_hardening = get_option('hardening') ? cc.get_supported_arguments([
  '-znow',
  '-zrelro',
]) : []

xnvmelib_libdir = get_option('libdir')
# The loader searches a /usr prefix's libdir already, and distributions reject
# an RPATH to it
xnvmelib_rpath = get_option('prefix') == '/usr' ? '' : get_option('prefix') + '/' + xnvmelib_libdir

#
# The project itself
#
python3 = import('python').find_installation()

project_version_major = meson.project_version().split('.')[0]
project_version_minor = meson.project_version().split('.')[1]
project_version_patch = meson.project_version().split('.')[2]

#
# Configuration
#
conf_data = configuration_data()
conf_data.set('XNVME_VERSION_MAJOR', project_version_major)
conf_data.set('XNVME_VERSION_MINOR', project_version_minor)
conf_data.set('XNVME_VERSION_PATCH', project_version_patch)

conf_data.set('XNVME_DEBUG_ENABLED', get_option('buildtype') == 'debug')

is_posix = is_linux or is_freebsd or is_darwin
be_posix = get_option('with-posix')
if is_posix and be_posix.disabled()
  error('-Dwith-posix=disabled: the Linux, FreeBSD and macOS backends take their memory and psync from posix')
endif
conf_data.set('XNVME_BE_POSIX_ENABLED', is_posix and be_posix.allowed())
conf_data.set('XNVME_BE_EMU_ENABLED', get_option('with-emu').allowed())
conf_data.set('XNVME_BE_NIL_ENABLED', get_option('with-nil').allowed())
conf_data.set('XNVME_BE_SHIM_ENABLED', get_option('with-shim').allowed())

thread_dep = dependency('threads')
conf_data.set('XNVME_BE_THRPOOL_ENABLED', get_option('with-thrpool').allowed())

conf_data.set('XNVME_BE_RAMDISK_ENABLED', get_option('with-ramdisk').allowed())
# Header-only; the Linux platform code uses it even without the upcie backend
if is_linux
  upcie_dep = subproject(
    'upcie',
    version: '>=0.13.1',
    default_options: ['skip-install=true'],
  ).get_variable('upcie_dep')
else
  upcie_dep = dependency('', required: false)
endif
be_upcie = is_linux and get_option('with-upcie').allowed()
conf_data.set('XNVME_BE_UPCIE_ENABLED', be_upcie)
if be_upcie
  # uPCIe headers (dmabuf.h: memfd_create + file sealing) need _GNU_SOURCE
  add_project_arguments('-D_GNU_SOURCE', language: 'c')
  # The device server protocol of the backend and of HOMI; its own wrap names
  # uPCIe too, and the subproject above provides it
  upcie_ipc_dep = subproject(
    'upcie-ipc',
    version: '>=0.1.0',
    default_options: ['skip-install=true'],
  ).get_variable('upcie_ipc_dep')
else
  upcie_ipc_dep = dependency('', required: false)
endif

cuda_dep = dependency(
  'cuda',
  version: '>=12.8',
  modules: ['cuda'],
  required: get_option('with-cuda'),
)
conf_data.set('XNVME_CUDA_ENABLED', is_linux and cuda_dep.found() and get_option('with-cuda').allowed())
be_upcie_cuda = be_upcie and conf_data.get('XNVME_CUDA_ENABLED')
if be_upcie_cuda
  be_upcie_cuda = add_languages('cuda', required: get_option('with-cuda').enabled(), native: false)
endif
conf_data.set('XNVME_BE_UPCIE_CUDA_ENABLED', be_upcie_cuda)
cuda_arch_args = []
if be_upcie_cuda
  # libxnvme is linked by g++, not nvcc: nvcc moves the SPDK archives out of
  # their --whole-archive, dropping SPDK's transports, which only register
  # themselves, and the .cu object needs the libstdc++ that g++ links. This
  # holds while the .cu sources are compiled whole, without -rdc; relocatable
  # device code would need a device-link step of its own before this link
  add_languages('cpp', required: true, native: false)
  cuda_arch_args = ['-arch=native']
endif

# NVMe over RDMA backend support, linked against libibverbs and librdmacm.
ibverbs_dep = cc.find_library(
  'ibverbs',
  has_headers: ['infiniband/verbs.h'],
  required: get_option('with-rdma'),
)
rdmacm_dep = cc.find_library(
  'rdmacm',
  has_headers: ['rdma/rdma_cma.h'],
  required: get_option('with-rdma'),
)

conf_data.set('XNVME_BE_RDMA_ENABLED', is_linux and ibverbs_dep.found() and rdmacm_dep.found())

# uPCIe HIP/ROCm backend, linked against libamdhip64; hipcc builds only the
# objects of the kernels: the CQ mirror's (lib/backend/upcie) and xnvme-perf's
# (tools/xnvmeperf). Mirrors the CUDA backend above.
hip_dep = cc.find_library(
  'amdhip64',
  has_headers: ['hip/hip_runtime.h'],
  header_args: ['-D__HIP_PLATFORM_AMD__'],
  required: get_option('with-hip'),
)
# The ROCm runtime below HIP, for the dma-buf export that reports where a range
# lies in the buffer object it exports
if hip_dep.found()
  hsa_dep = cc.find_library(
    'hsa-runtime64',
    has_headers: ['hsa/hsa_ext_amd.h'],
    required: get_option('with-hip'),
  )
else
  hsa_dep = dependency('', required: false)
endif
conf_data.set(
  'XNVME_HIP_ENABLED',
  is_linux and hip_dep.found() and hsa_dep.found() and get_option('with-hip').allowed(),
)
conf_data.set('XNVME_BE_UPCIE_HIP_ENABLED', be_upcie and conf_data.get('XNVME_HIP_ENABLED'))
if conf_data.get('XNVME_HIP_ENABLED')
  add_project_arguments('-D__HIP_PLATFORM_AMD__', language: 'c')
endif

setupapi_dep = cc.find_library(
  'setupapi',
  has_headers: ['setupapi.h'],
  required: is_windows,
)
conf_data.set('XNVME_PLATFORM_WINDOWS_ENABLED', setupapi_dep.found())
be_windows = conf_data.get('XNVME_PLATFORM_WINDOWS_ENABLED')
conf_data.set('XNVME_BE_IOCP_ENABLED', be_windows and get_option('with-iocp').allowed())
conf_data.set('XNVME_BE_IORING_ENABLED', be_windows and get_option('with-ioring').allowed())

# The character devices of homi and qublk take the CUSE protocol from uFuse.
# ufuse.h stops with an #error on a linux/fuse.h older than protocol 7.39
# (Linux 6.6), so compiling it checks the kernel headers too.
cuse_opt = get_option('with-cuse').require(is_linux, error_message: 'CUSE is a Linux interface')
ufuse_dep = dependency(
  'ufuse',
  version: ['>=0.4.0', '<0.5.0'],
  required: cuse_opt,
  allow_fallback: true,
  default_options: ['skip-install=true'],
)
# Before meson 1.3, cc.compiles() does not take the include directories of a subproject's dependency
ufuse_inc = []
if ufuse_dep.found() and ufuse_dep.type_name() == 'internal'
  ufuse_inc = subproject('ufuse').get_variable('inc')
endif
cuse_enabled = ufuse_dep.found() and cc.compiles(
  '''
  #include <linux/nvme_ioctl.h>
  #include <ufuse.h>
  unsigned long cmd = NVME_IOCTL_IO64_CMD_VEC;
  ''',
  dependencies: ufuse_dep,
  include_directories: ufuse_inc,
  name: 'ufuse.h (Linux 6.6) and NVME_IOCTL_IO64_CMD_VEC (Linux 5.17)',
)
if cuse_opt.enabled() and not cuse_enabled
  error('-Dwith-cuse=enabled, but the kernel headers are older than Linux 6.6')
endif
conf_data.set('XNVME_CUSE_ENABLED', cuse_enabled)

conf_data.set('XNVME_PLATFORM_LINUX_ENABLED', is_linux)
conf_data.set('XNVME_BE_LINUX_BLOCK_ENABLED', is_linux ? cc.has_header('linux/blkzoned.h') : false)
conf_data.set('XNVME_BE_LINUX_BLOCK_ZONED_ENABLED', is_linux ? cc.has_header('linux/blkzoned.h') : false)
conf_data.set(
  'XNVME_BE_LINUX_BLK_ZONE_CAPACITY_ENABLED',
  is_linux ? cc.has_member('struct blk_zone', 'capacity', prefix: '#include <linux/blkzoned.h>') : false,
)

if is_linux
  aio_dep = cc.find_library(
    'aio',
    has_headers: ['libaio.h'],
    required: get_option('with-libaio'),
  )
else
  aio_dep = dependency('', required: false)
endif
conf_data.set('XNVME_BE_LIBAIO_ENABLED', aio_dep.found())

if is_linux
  uring_dep = dependency(
    'liburing',
    version: '>=2.2',
    required: get_option('with-liburing'),
  )
else
  uring_dep = dependency('', required: false)
endif
conf_data.set('XNVME_BE_LIBURING_ENABLED', uring_dep.found())
# The io_uring dma-buf UAPI is not in any liburing release, so the backend
# defines it itself and finds out at runtime whether the kernel has it
conf_data.set(
  'XNVME_BE_LIBURING_DMABUF_ENABLED',
  uring_dep.found() and conf_data.get('XNVME_BE_POSIX_ENABLED') and (
    conf_data.get('XNVME_CUDA_ENABLED') or conf_data.get('XNVME_HIP_ENABLED')
  ),
)

if is_linux
  libvfn_dep = dependency(
    'libvfn',
    version: '>=5.1.0',
    required: get_option('with-libvfn'),
  )
else
  libvfn_dep = dependency('', required: false)
endif
conf_data.set('XNVME_BE_LIBVFN_ENABLED', libvfn_dep.found())

isal_dep = dependency(
  'libisal',
  version: '>=2.30',
  required: get_option('with-isal'),
)
conf_data.set('XNVME_LIBISAL_ENABLED', isal_dep.found())

be_spdk = get_option('with-spdk')
if (is_linux or is_freebsd)
  spdk_proj = subproject('spdk', required: be_spdk)
  spdk_dep = spdk_proj.found() ? spdk_proj.get_variable('spdk_dep') : dependency('', required: false)
  spdk_rdma_enabled = spdk_proj.found() ? spdk_proj.get_variable('spdk_rdma_enabled') : false
else
  spdk_dep = dependency('', required: false)
  spdk_rdma_enabled = false
endif
conf_data.set('XNVME_BE_SPDK_ENABLED', spdk_dep.found())
conf_data.set('XNVME_BE_SPDK_TRANSPORT_PCIE_ENABLED', spdk_dep.found())
conf_data.set('XNVME_BE_SPDK_TRANSPORT_TCP_ENABLED', spdk_dep.found())
conf_data.set('XNVME_BE_SPDK_TRANSPORT_RDMA_ENABLED', spdk_dep.found() and spdk_rdma_enabled)
conf_data.set('XNVME_BE_SPDK_TRANSPORT_FC_ENABLED', spdk_dep.found())

corefoundation_dep = dependency(
  'appleframeworks',
  modules: 'CoreFoundation',
  required: is_darwin
)
iokit_dep = dependency(
  'appleframeworks',
  modules: 'IOKit',
  required: is_darwin
)
conf_data.set('XNVME_PLATFORM_MACOS_ENABLED', corefoundation_dep.found() and iokit_dep.found())
conf_data.set('XNVME_BE_DRIVERKIT_ENABLED', conf_data.get('XNVME_PLATFORM_MACOS_ENABLED') and get_option('with-driverkit').allowed())

rt_dep = cc.find_library('rt', required: is_darwin ? false : (is_linux or is_freebsd))
if not cc.has_function('clock_gettime', prefix: '#include <time.h>', dependencies: rt_dep)
  error('clock_gettime not found')
endif

conf_data.set('XNVME_PLATFORM_FREEBSD_ENABLED', is_freebsd)

conf_data.set('XNVME_PTHREAD_SETAFFINITY_NP_ENABLED', cc.has_function(
    'pthread_setaffinity_np',
    prefix: '#define _GNU_SOURCE\n#include <pthread.h>',
    dependencies: thread_dep)
)
conf_data.set('XNVME_RAND_R_ENABLED', cc.has_function('rand_r'))
xnvme_libexecdir = get_option('libexecdir') / 'xnvme'
conf_data.set_quoted('XNVME_LIBEXECDIR', get_option('prefix') / xnvme_libexecdir)
xnvme_extensiondir = get_option('datadir') / 'xnvme' / 'extensions'
conf_data.set_quoted('XNVME_EXTENSIONDIR', get_option('prefix') / xnvme_extensiondir)

conf = configure_file(
  configuration : conf_data,
  output : 'xnvme_config.h',
)
conf_inc = [ include_directories('.') ]
# The C libraries of Windows and musl have no sys/queue.h
if not cc.has_header('sys/queue.h')
  conf_inc += [ include_directories('toolbox' / 'third-party' / 'bsd') ]
endif
if is_darwin
  conf_inc += [ include_directories('toolbox' / 'third-party' / 'macos') ]
endif

rpm_conf = configuration_data()
rpm_conf.set('NAME',    meson.project_name())
rpm_conf.set('VERSION', meson.project_version())
rpm_conf.set('LICENSE', meson.project_license()[0])
configure_file(
    input:         'toolbox/xnvme.spec.in',
    output:        'xnvme.spec',
    configuration: rpm_conf,
)

# The revision the sources came from, as 'xnvme_vcs.h'
vcs_tag_py = meson.current_source_dir() / 'toolbox' / 'vcs_tag.py'
xnvme_vcs_h = vcs_tag(
  input: 'lib/util/xnvme_vcs.h.in',
  output: 'xnvme_vcs.h',
  command: [python3, vcs_tag_py],
  fallback: 'unknown',
)
meson.add_dist_script(python3, vcs_tag_py, '--dist', meson.project_version())

# Provide configuration via header-file 'xnvme_config.h'
add_project_arguments(['-include', 'xnvme_config.h'], language: 'c')
if cuda_dep.found()
  add_project_arguments(['-include', 'xnvme_config.h'], language: 'cuda')
endif

bash_completion_dep = dependency(
  'bash-completion',
  version: '>=2.0',
  required: false
)
if bash_completion_dep.found()
  # Relative to the prefix, as everything else installed, rather than to bash-completion's own prefix
  bash_completions_dir = bash_completion_dep.get_variable(
    pkgconfig: 'completionsdir',
    pkgconfig_define: ['datadir', get_option('prefix') / get_option('datadir')],
  )
  message('Bash-completions: ' + bash_completions_dir)
  install_completions = true
elif get_option('force_completions') and not is_windows
  # Install completions at default locations if bash-completion is not available on the system
  if is_darwin
     bash_completions_dir = get_option('prefix') / 'share/bash-completion/completions'
  elif is_freebsd
     bash_completions_dir = get_option('prefix') / 'share/bash-completion/completions'
  elif is_linux
     bash_completions_dir = get_option('prefix') / get_option('datadir') / 'bash-completion/completions'
  endif

  message('Bash-completions: ' + bash_completions_dir)
  install_completions = true
else
  install_completions = false
endif

# Scripts
subdir('toolbox')

# Headers
subdir('include')

# Library source
subdir('lib')

# GPU-support libraries
subdir('gpu')

# Tests, tools, and code examples
# NOTE: to update the man-pages, run the Makefile target 'make gen-man-pages'
if get_option('tests')
  subdir('tests')
  subdir('man/tests')
endif
if get_option('tools')
  subdir('tools')
  subdir('man/tools')
  if install_completions
    install_data('toolbox/bash_completion.d/xnvme', install_dir: bash_completions_dir)
  endif
endif
if get_option('examples')
  subdir('examples')
  subdir('man/examples')
endif

# sysconfdir is /etc for the prefix /usr, and -Dsystemd_unitdir is taken as given
install_dirs = [get_option('prefix'), get_option('prefix') / get_option('sysconfdir')]
if get_option('systemd_unitdir') != ''
  install_dirs += [get_option('systemd_unitdir')]
endif
test(
  'install, under the prefix',
  python3,
  args: [files('toolbox/install_prefix_check.py'), meson.project_build_root()] + install_dirs,
)
