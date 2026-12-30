.. _sec-api-c-nvme:

NVMe
####

It is recommended that you become familiar with the mechanics of
the :ref:`sec-api-c-core` API before diving into the **NVMe** specifics.
Regardless, here is a brief over of the **NVMe** portion of the **xNVMe** API.

Command Construction
====================

An NVMe command is a submission queue entry, ``union xnvme_cmd_sqe``, of 64
bytes. With **xNVMe**, a command is built from a record of its fields, then
passed to the device with its payload.

Each command of the specifications has a record of its fields,
``struct xnvme_cmd_prep_<set>_<command>_args``, and a function preparing the
entry from it, ``xnvme_cmd_prep_<set>_<command>()``. Set the fields the
command needs; a field left out is zero. Reading eight logical blocks from
LBA 0 looks like this:

.. code-block:: c

   struct xnvme_cmd_ctx ctx;
   struct xnvme_cmd_prep_nvm_read_args args = {
           .nsid = xnvme_dev_get_nsid(dev),
           .slba = 0,
           .nlb = 7,
   };
   int err;

   xnvme_dev_get_cmd_ctx(dev, &ctx);
   err = xnvme_cmd_prep_nvm_read(&ctx.cmd, &args);
   if (err) {
           return err;
   }
   err = xnvme_cmd_pass(&ctx, buf, 8 * lba_nbytes, NULL, 0);

The function clears the entry, then writes the opcode and each field at the
bits the specification gives it. It returns ``-EINVAL`` for a value wider than
its field, and for a field that the record's other fields exclude, such as DSM
of Read when CETYPE is set. It does not write the command identifier or the
data pointers; ``xnvme_cmd_pass()`` sets them for the payload and submits the
command. Pass an admin command with ``xnvme_cmd_pass_admin()``, and a vectored
payload with ``xnvme_cmd_pass_iov()``.

The command context decides how the command completes. With a context from
``xnvme_dev_get_cmd_ctx()``, ``xnvme_cmd_pass()`` is synchronous, and the
completion is in ``ctx.cpl`` when ``xnvme_cmd_pass()`` returns. With a context
from ``xnvme_queue_get_cmd_ctx()``, ``xnvme_cmd_pass()`` is asynchronous; see
:ref:`sec-api-c-core`.

Records grow only at their end. A later revision of a specification can add
fields to a command, and those fields are added at the end of its record.
``xnvme_cmd_prep_<set>_<command>()`` is a ``static inline`` function that
passes the size of the record it is compiled with to the exported
``xnvme_cmd_prep_<set>_<command>_sized()``. A program built against an older
header passes a smaller size, and the library takes the fields it lacks as
zero. The program keeps running with a newer library, without a rebuild. A
binding calls the ``_sized`` function with the size of its record.

A record has reserved members, named ``rsvd`` and a byte offset, where a
compiler would otherwise pad it. Leave them zero, as an initializer that
names the fields does. Do not name them: a later field can take their place.
The function returns ``-EINVAL`` for reserved bytes that are not zero.

In some commands an operation or a feature defines a dword, as the operation
that SEL selects defines CDW11 of Migration Send. The record has a raw member
for such a dword, such as ``cdw11``, and the record's documentation cites the
figure of each operation.

A field that no record has, such as a vendor-specific field, can be written
into ``ctx.cmd`` after the function and before the pass. A command that no
function prepares is written into ``ctx.cmd`` whole.

The records and functions are in a header for each command set:

**Admin** (:ref:`sec-api-c-xnvme_cmd_prep_adm`)
  The commands that manage a controller, such as Identify, Get Log Page, Get
  Features and Set Features, the commands that create and delete queues,
  Format NVM and Sanitize.

**I/O** (:ref:`sec-api-c-xnvme_cmd_prep_io`)
  The commands every I/O command set has: Flush, the reservation commands,
  Cancel, and I/O Management Send and Receive.

**NVM** (:ref:`sec-api-c-xnvme_cmd_prep_nvm`)
  Read and Write of logical blocks, and Compare, Write Zeroes, Dataset
  Management, Verify and Copy.

**Zoned Namespace** (:ref:`sec-api-c-xnvme_cmd_prep_zns`)
  Zone Append, Zone Management Send and Zone Management Receive. To work
  with zones, :ref:`sec-api-c-xnvme_znd` has helpers that report them and
  find them by state.

**Key Value** (:ref:`sec-api-c-xnvme_cmd_prep_kv`)
  Store, Retrieve, Delete, Exist and List.

Specification Definitions
=========================

The definitions of the NVMe specifications are generated into a header for
each specification, see :ref:`sec-contributing-spec-headers`: the commands,
features, data structures, log pages, registers, identifiers and status codes
of the Base specification are in :ref:`sec-api-c-xnvme_spec_base`, and those
of the NVM, Zoned Namespace and Key Value command sets in
:ref:`sec-api-c-xnvme_spec_nvm`, :ref:`sec-api-c-xnvme_spec_zns` and
:ref:`sec-api-c-xnvme_spec_kv`. :ref:`sec-api-c-xnvme_spec` holds the
definitions that no specification has: the Data Pointer as the Linux Kernel
NVMe driver uses it, and the Protection Information of the 16b and 64b
Guard formats.

The pretty-printers of the definitions are in a header for each specification,
such as :ref:`sec-api-c-xnvme_spec_base_pp` for the Base specification and
:ref:`sec-api-c-xnvme_spec_cp_pp` for the Computational Programs command set.
yace emits them as static inline functions, so libxnvme holds none of them: a
program that includes one of these headers compiles the printers that it
calls. Each printer takes a pointer to a ``struct xnvme_spec_pr_opts``, or
``NULL`` for the default output, and the printer of a log page with entries
takes the number of bytes of the log page that the program read.

In line with this, :ref:`sec-api-c-xnvme_pi` and :ref:`sec-api-c-xnvme_topology`
provides functions for NVMe operations which are not
commands. :ref:`sec-api-c-xnvme_pi` has functions for generating and verifying
protection info. :ref:`sec-api-c-xnvme_topology` has functions for subsystem (or
controller) reset, namespace rescan, and getting controller registers.

.. toctree::
   :hidden:
   :glob:

   xnvme_*
