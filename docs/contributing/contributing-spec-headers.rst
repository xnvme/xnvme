.. _sec-contributing-spec-headers:

Producing the spec headers
==========================

A generator, ``toolbox/xnvme_spec_headers.py``, writes the headers that define
the commands, features, data structures, log pages, registers, identifiers and
status codes of the NVMe specifications. `senfd`_ reads the specification
documents into a data model. `yace`_ runs the generator, parses the headers
that the generator writes, checks that the headers use only the C subset that
yace accepts, and emits their pretty-printers and bindings.

The build runs neither senfd, the generator nor yace. A contributor runs them
on a machine that has the specification documents, and commits the headers.

NVM Express publishes the specification documents, and **xNVMe** does not
redistribute them. Never commit a document, a conversion of a document, or
the data model that senfd writes.

Prerequisites
-------------

* The ratified specification documents, as ``.pdf``, from `NVM Express`_,
  kept outside the repository, here in ``~/specs``.
* senfd and yace, in an environment of their own:

  .. code-block:: bash

     python3 -m venv ~/venvs/spec
     ~/venvs/spec/bin/pip install senfd==0.30.0 -r python/bindings/requirements.txt

  CI runs the tests of the generators with senfd 0.30.0 and the yace that
  ``python/bindings/requirements.txt`` pins, the yace that generates the
  bindings. The generator stops on a data model of a format other than 12, the
  format that senfd 0.30.0 writes.

* A C compiler, which yace uses to check what it parses.

Produce the data model
----------------------

.. code-block:: bash

   ~/venvs/spec/bin/senfd ~/specs/*.pdf --output /tmp/senfd

senfd writes ``/tmp/senfd/merged.spec.document.json``, which the generator
reads. ``senfd lint`` lists what senfd finds wrong in the documents as
candidate errata, each with its figure and page:

.. code-block:: bash

   ~/venvs/spec/bin/senfd lint --spec /tmp/senfd/merged.spec.document.json

The generator writes a field with an erratum as the figure gives it. Read the
list before trusting a header that the errata touch.

Generate the headers
--------------------

From the root of the repository:

.. code-block:: bash

   ~/venvs/spec/bin/yace \
       --generate toolbox/xnvme_spec_headers.py:SpecHeaders \
       --generator-option xnvme_spec.spec=/tmp/senfd/merged.spec.document.json \
       --output /tmp/spec \
       --emit capi

yace writes one header for each document to ``/tmp/spec/xnvme_spec``, named
by the key of the document, such as ``libxnvme_spec_base.h`` and
``libxnvme_spec_nvm.h``, and to ``/tmp/spec/capi`` the C sources that yace
builds and runs to check the headers. yace fails the run on any diagnostic.
``/tmp/spec/libxnvme_spec_base.status`` holds the status of the run,
``0 diagnostics``.

The options of the generator, each given as
``--generator-option xnvme_spec.<key>=<value>``:

* ``spec``: the merged data model.
* ``prefix``: the prefix of every name, by default ``xnvme_spec``.
* ``commands``: the command sets or commands to write, such as ``nvm`` or
  ``nvm:write``. The default is all commands. ``none`` writes no commands.
* ``structures``: the structures to write, each by its key, or by the key of
  its document and its key, such as ``base:identify_controller``. The default
  is every byte layout except those that senfd gives the kind ``example``,
  ``status_values``, ``cited_fields`` or ``mapping``. ``none`` writes no
  structures.
* ``registers``: ``none`` writes no registers.
* ``flexible``: ``1`` writes every array of entries that follows a structure
  as a flexible array member. yace reports a flexible array member that no
  member counts as a diagnostic, so by default only the entries that a member
  of the structure counts are a flexible array member, and the doc of the
  structure names the others.

Generate the pretty-printers
----------------------------

yace emits the pretty-printers of each spec header into a header of their own,
as static inline functions, so that libxnvme holds none of them. One run for
each header, from the root of the repository, after the headers are in
``include/``:

.. code-block:: bash

   for doc in base boot cp kv mi nvm pcie rdma slm tcp zns; do
     printf '%s\n' "name: xnvme_spec_$doc" "prefix: xnvme_spec_$doc" \
       "author: Samsung Electronics Co., Ltd" "license: BSD-3-Clause" \
       > /tmp/spec_$doc.yaml
     ~/venvs/spec/bin/yace include/libxnvme_spec_$doc.h -I include \
       --meta /tmp/spec_$doc.yaml \
       --emit capi_pp --target-option capi_pp.form=header \
       --target-option capi_pp.project=xnvme_spec \
       --output /tmp/spec_pp_$doc
   done

yace writes the printers of ``libxnvme_spec_cp.h`` to
``/tmp/spec_pp_cp/capi_pp/libxnvme_spec_cp_pp.h``, and those of the other
headers likewise. yace builds and runs a check of the printers in each run,
and fails the run when the check fails. With ``capi_pp.project``, the printers
of all the headers take a pointer to ``struct xnvme_spec_pr_opts``, which the
first of the headers that a program includes defines. The printer of a
structure that ends in counted entries also takes the number of bytes of the
structure with its entries, and prints the entries that the count gives and
the bytes hold.

Review the headers
------------------

For a command, the generator writes the opcode and the masks of the fields of
the dwords, and no struct: ``union xnvme_cmd_sqe`` of ``libxnvme_cmd.h``
holds the dwords of a submission queue entry, and the command preps write
them. The commands of the Management Interface are not in a submission queue
entry, but the data model records their dwords by number alone, so their
masks name them Command Dwords as well. A structure is a packed struct. The
registers of each document are one struct, such as
``struct xnvme_spec_base_registers``, with each register at its offset. A
field whose values the specification names has an enum of the values. The
module docstring of the generator states the rules for arrays, linked
figures, unions and big-endian fields.

Every name comes from the specification. A structure is named by its document
and the key that senfd gives it, and a field by its acronym. Each struct,
field, mask and constant cites its figure, such as
``(Base 2.4, 5.2.14.1, Figure 334, page 335, PDF page 363)``. Review a change
to the headers as a change to the specification: look up the cited figure,
and compare the diff with the committed headers. The generator stops on a
member name that is no C identifier, is a keyword of C or C++ or is a macro
such as ``errno``, on dwords of a command that are not within CDW0 to CDW15,
and on a field of a command whose bits are not bits of its dwords.

Where the generator writes no member for a field, the doc of the struct names
the field, as for a field at an offset that depends on the data, such as
``(NZ+1)*64``, and for a field of bytes within a member, such as the Offset
and Length of a Heap Object Reference of Boot. By default, entries that follow
a structure, as many as the data says, are no member either. The doc of
``struct xnvme_spec_base_log_host_discovery`` says that Host Extended Discovery
Log Page Entries, counted by NUMREC, follow from byte 1024, each a
``struct xnvme_spec_base_host_extended_discovery_entry``, and names the last
entry that the figure shows as one of those entries. Those entries are no
member, because each ends in Extended Attributes, which are an ``@entry``
array themselves. A layout that is only a list of entries as many as the data says, such
as the Namespace List of Base 2.4 Figure 140, has no struct, since the struct
would have no members. The generator writes nothing for a figure whose rows
cite the fields of other structures. Where the data model is wrong, fix senfd,
not the header: the next run overwrites the header.

Where the generator writes no mask for a field, the doc of the struct names
the field with its bits: a bit field of a member that is an array of bytes, a
field within a field that has a mask, since yace reports two masks of one
member whose bits overlap, and a field without an acronym. The comment of a
command or a feature names a field without an acronym too, and a field within
a field whose bits, as the data model gives them, lie beyond the bits of that
field, as NOCOMP within SO of the Key Value Store command; such a field has no
mask. A field of a command across more than two dwords, as DPTR in Command
Dwords 6 to 9, has no mask, since a mask is at most 64 bits, and no comment
names it. A layout of bits that no member, array entry, entries after a struct
or dword of a command uses, such as the Log Specific Parameter fields of the
log pages of Base, has no masks. Bytes that no row of the figure covers are a
member named by their offset, such as ``rsvd0``. Where the figure elides rows
there, the doc of the member says so, and where the structure extends another,
the doc cites the figure of that structure. Otherwise the doc says that the
bytes are not in the figure. Of a union of fields, the first alternative is
a member. Where a later alternative is longer, its bytes after the last member
are a member named by their offset as well. The entries that follow a
structure and that a member of the structure counts are a flexible array
member. Its doc names the member that counts them with ``@len_at{member}``,
or with ``@last_at{member}`` where the specification gives the count as a 0's
based value, which yace reads to print the entries. Where each entry is itself a structure that ends in
counted entries, as a Memory Range Set of Computational Programs, the array is
of bytes, and ``@entry{struct name}`` names the structure of an entry. The doc
of a structure whose fields give its size, as senfd's data model records,
ends with ``@size_at``, such as ``@size_at{dsze}`` of
``struct xnvme_spec_base_fdp_configuration_descriptor`` and
``@size_at{ehl+el+3}`` of ``struct xnvme_spec_base_persistent_event_format``.
An array of entries of such a structure is of bytes with ``@entry`` as well,
and the printer steps from each entry to the next by the size that the entry
gives, as from each FDP Configuration Descriptor to the next by its DSZE.
The last field of a structure, at a fixed offset, whose length another member
gives is a flexible array whose doc ends with ``@len_at``, such as
``namespace_identifier[]`` of
``struct xnvme_spec_base_namespace_identification_descriptor`` with
``@len_at{nidl}``. C allows one flexible array, at the end of a struct, so a
field whose length a member gives with another field after it, such as the KX
Value after the Challenge Value of a KX-HMAC-CHAP_Challenge message, is no
member.
The doc of every member named by its offset, reserved by the figure or not in
it, ends with ``@reserved``, which yace reads to leave the member out of the
pretty-printers, while its checks still assert the layout of the member.

Commit the headers
------------------

Copy the headers, and the headers of the pretty-printers, into ``include/``
unchanged. Add a new header to:

* the list of ``include/meson.build``
* ``libxnvme.h``, except a header of pretty-printers, which a program
  includes for the printers it calls
* ``INPUT`` in ``docs/tooling/doxy.cfg``
* the group ``nvme`` of ``NAMESPACES`` in
  ``docs/tooling/xnvme_docs/apigen.py``
* the ``exclude`` of the hook ``C-format-headers`` in
  ``.pre-commit-config.yaml``

pre-commit does not format the headers, because clang-format alternates
between two layouts of their long trailing comments, so each run changes the
headers. Each header names the version of senfd that wrote its data model, and
each citation names the revision of its document, so the commit message needs
neither. Run the generator again when a document is revised or the generator
changes.

.. _senfd: https://github.com/safl/senfd
.. _yace: https://github.com/safl/yace
.. _NVM Express: https://nvmexpress.org/specifications/
