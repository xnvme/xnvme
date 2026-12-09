#!/usr/bin/env python3
# SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
#
# SPDX-License-Identifier: BSD-3-Clause
"""
Compile each header that compiles without libxnvme.h on its own, as C, C++ and
OpenCL C, with every warning an error

A compiler given as '-' is not found, and its languages are skipped; a run with
none of them found is skipped as a whole.
"""

import subprocess
import sys
import tempfile
from pathlib import Path

HEADERS = [
    "libxnvme_queue_info.h",
    "xnvme_aisio/xnvme_aisio_target.h",
    "xnvme_aisio/xnvme_aisio.h",
]

WARNINGS = ["-Wall", "-Wextra", "-Werror", "-pedantic"]

# C and C++ have no barrier of a group of threads, so a caller of xnvme_aisio_io_group() defines
# one; this one has it compiled
BARRIER = ["-DXNVME_AISIO_BARRIER()=(void)0"]


def languages(cc, cxx, clang):
    if cc != "-":
        yield "C11", [cc, "-x", "c", "-std=c11", *WARNINGS, *BARRIER]
        yield "C99", [cc, "-x", "c", "-std=c99", *WARNINGS, *BARRIER]
    if cxx != "-":
        yield "C++11", [cxx, "-x", "c++", "-std=c++11", *WARNINGS, *BARRIER]
    if clang != "-":
        for std in ["CL1.2", "CL3.0"]:
            yield f"OpenCL C {std}", [
                clang,
                "-x",
                "cl",
                f"-cl-std={std}",
                "-Xclang",
                "-finclude-default-header",
                "-Werror",
            ]


def main(cc, cxx, clang, include_dir):
    failed = 0
    ran = 0

    with tempfile.TemporaryDirectory() as tmp:
        for header in HEADERS:
            src = Path(tmp) / "tu.txt"
            src.write_text(f'#include "{header}"\n')
            for name, cmd in languages(cc, cxx, clang):
                ran += 1
                proc = subprocess.run(
                    [*cmd, "-fsyntax-only", f"-I{include_dir}", str(src)],
                    capture_output=True,
                    text=True,
                )
                if proc.returncode:
                    failed += 1
                    print(f"FAILED: {header} as {name}\n{proc.stderr}")
                else:
                    print(f"ok: {header} as {name}")

    if not ran:
        return 77

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:5]))
