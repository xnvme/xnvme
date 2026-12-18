# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

# Libraries for driving the queues of libxnvme from a GPU, one per GPU runtime, each built only
# where its device compiler is found. libxnvme itself needs no device compiler.
xnvme_cuda_dep = dependency('', required: false)
if conf_data.get('XNVME_CUDA_ENABLED') and add_languages(
  'cuda',
  required: get_option('with-cuda').enabled(),
  native: false,
)
  subdir('cuda')
endif
