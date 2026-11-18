.. _sec-api-c-gpu:

GPU-Resident Queue API
######################

The :ref:`sec-backends-upcie-cuda` backend supports GPU-resident NVMe queue pairs via this API.
A GPU-resident queue pair lives entirely in CUDA device memory and can be
passed as a kernel argument so that CUDA threads submit and reap NVMe commands
without any host involvement after launch. The :ref:`sec-backends-upcie-hip`
backend supports them for HIP kernels with the ``xnvme_hip_`` counterparts in
``libxnvme_hip.h``, see :ref:`sec-api-c-gpu-hip`.

.. note::
  This API is experimental and may change without notice.

API Overview
------------

.. list-table::
   :header-rows: 1
   :widths: 35 20 45

   * - Symbol
     - Where
     - Description
   * - ``xnvme_cuda_queue_create()``
     - Host (C/C++)
     - Allocate a GPU-resident queue pair and register it with the NVMe controller
   * - ``xnvme_cuda_queue_destroy()``
     - Host (C/C++)
     - Deregister the queue pair and free device memory
   * - ``xnvme_cuda_cmd_io()``
     - Device (CUDA kernel)
     - Submit one NVMe command per thread and reap its completion cooperatively

``struct xnvme_cuda_queue`` is an opaque type — its internals are not part of the
public API. ``xnvme_cuda_queue_create()`` allocates and initializes the queue
pair in CUDA device memory, so the returned pointer can be passed directly to a
kernel without any additional copy. Its ``opts`` take ``XNVME_QUEUE_SQ_HOSTMEM``
to place the submission queue in host memory instead; the other queue options
do not apply to a GPU-issued queue. This is in contrast to the command array, which
is prepared on the host and must be copied to device memory with
``cudaMemcpy()`` before the kernel launch.

Host-Side Setup
---------------

Open a device on the ``upcie-cuda`` backend, allocate a data buffer, and
prepare one ``union xnvme_cmd_sqe`` per thread on the host. PRP entries require
physical addresses, so use :ref:`sec-api-c-xnvme_buf-func-xnvme_buf_vtophys`
to resolve them before copying the commands to device memory and launching the
kernel:

.. literalinclude:: ../../../../examples/xnvme_cuda.cu
   :language: cuda
   :start-after: // [host]
   :end-before: // [host]

Device-Side Dispatch
--------------------

Inside a CUDA kernel, use ``xnvme_cuda_cmd_io()`` to submit one NVMe command
per active thread. The commands are fully prepared on the host, so the kernel
only needs to index into the command array and call the helper. The example
kernel submits the batch ``rounds`` times, and a thread reports ``-EIO`` when
its command completes differently in one round than in the first.

.. literalinclude:: ../../../../examples/xnvme_cuda.cu
   :language: cuda
   :start-after: // [kernel]
   :end-before: // [kernel]

The queue depth passed to ``xnvme_cuda_queue_create()`` must equal the CUDA
block dimension. The ``batch_size`` argument to ``xnvme_cuda_cmd_io()`` controls
how many threads actively submit commands and can be anything up to the queue
depth. Threads with ``tid >= batch_size`` participate in the required barriers
but do not submit or reap a command.


.. _sec-api-c-gpu-hip:

HIP
---

``xnvme_hip_queue_create()``, ``xnvme_hip_queue_destroy()`` and
``xnvme_hip_cmd_io()`` work as their CUDA counterparts above, on a device opened
on the ``upcie-hip`` backend. A HIP source includes ``hip/hip_runtime.h`` before
``libxnvme.h``. ``xnvme_hip_cmd_io()`` finds each thread's completion by its
command identifier, so the controller may complete the commands of a batch in
any order. The queue option ``XNVME_QUEUE_DOORBELL_RELAY`` has a host thread
write the controller's doorbells, where the GPU cannot write them or its writes
do not reach the controller, see
:ref:`sec-backends-upcie-hip-gpu`.

.. literalinclude:: ../../../../examples/xnvme_hip.hip
   :language: cpp
   :start-after: // [kernel]
   :end-before: // [kernel]


.. toctree::
   :hidden:
   :glob:

   xnvme_*
