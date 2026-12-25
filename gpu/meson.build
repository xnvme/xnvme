# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

# Libraries for driving the queues of libxnvme from a GPU, one per GPU runtime, each built only
# where its device compiler is found. libxnvme itself needs no device compiler. libxnvme-cuda is
# not built beside the upcie-cuda backend, whose libxnvme_cuda.h declares and exports
# xnvme_cuda_queue_create() and struct xnvme_cuda_queue with other definitions.
xnvme_cuda_dep = dependency('', required: false)
if conf_data.get('XNVME_CUDA_ENABLED') and not conf_data.get('XNVME_BE_UPCIE_CUDA_ENABLED') and add_languages(
  'cuda',
  required: get_option('with-cuda').enabled(),
  native: false,
)
  subdir('cuda')
endif
