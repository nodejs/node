# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Make `clang.cindex` importable and point it at a native libclang.

One of the functions below must run before any module that uses
`clang.cindex` is imported. metagen.py picks one from its command line:

  --libclang-dir: bootstrap(). Uses the llvm-libclang package in
    third_party/llvm-libclang, which contains the bindings and the native
    library, built from the same LLVM revision as V8's clang:

      bindings/python/clang/{cindex,__init__}.py
      lib/libclang.so | lib/libclang.dylib | bin/libclang.dll

  --libclang-from-python-env: bootstrap_from_python_env(). Uses a
    `clang.cindex` that the build system provides and that loads its own
    native library.

  --libclang-so: bootstrap_native(). Uses a system libclang and separately
    provided bindings, for platforms without an llvm-libclang package.

None of them searches the system for libclang. A libclang that does not
match the bindings or the headers can produce a wrong AST without an
error.

The clang builtin headers (stddef.h etc.) are passed separately, with
metagen.py's --clang-resource-dir.
"""

from __future__ import annotations

import os
import re
import sys


def _parse_clang_major(version: str) -> int | None:
  """The major version in a `clang_getClangVersion()` string.

  The format varies, e.g. "clang version 21.1.8 (Fedora 21.1.8-1)", so
  take the first dotted number.
  """
  m = re.search(r"(\d+)\.\d+", version)
  return int(m.group(1)) if m else None


def bootstrap_from_python_env() -> None:
  """Use the `clang.cindex` that the Python environment provides.

  For build systems that provide a bindings module which sets its own
  native library at import time. sys.path and cindex.Config are left
  alone for that reason.

  A `clang` package installed with pip or by the distro would also
  import, with a libclang version that the build does not control. Reject
  it, and log which module is used.
  """
  try:
    import clang.cindex as cindex  # noqa: E402
  except ImportError as e:
    print(
        f"[metagen] --libclang-from-python-env was passed but "
        f"`import clang.cindex` failed: {e}\nThe build rule must put a "
        f"libclang bindings module on the Python path (e.g. as a "
        f"py_binary dep).",
        file=sys.stderr)
    sys.exit(1)

  origin = os.path.dirname(os.path.abspath(cindex.__file__))
  # A path through site-packages or dist-packages is a pip or distro
  # install. Build systems do not use these directory names for their
  # Python dependencies.
  if any(
      part in ("site-packages", "dist-packages")
      for part in origin.split(os.sep)):
    print(
        f"[metagen] refusing a system-installed clang.cindex:\n"
        f"  {origin}\n"
        f"--libclang-from-python-env expects the bindings to come from "
        f"the build's dependencies, which fix the libclang version. "
        f"Declare the bindings as a dependency of the metagen tool, or "
        f"use --libclang-dir for the llvm-libclang package.",
        file=sys.stderr)
    sys.exit(1)

  # cindex loads the native library on first use. Load it now to report
  # a failure here.
  try:
    cindex.Config().lib
  except Exception as e:
    print(
        f"[metagen] the environment-provided clang.cindex could not load "
        f"its native libclang: {e}\nThe bindings module has to set the "
        f"library path itself with --libclang-from-python-env.",
        file=sys.stderr)
    sys.exit(1)

  # Always log which libclang is used. Nothing else records it here.
  print(
      f"[metagen] using environment-provided clang.cindex from {origin} "
      f"(library: {cindex.Config.library_file or 'wrapper-configured'})",
      file=sys.stderr)


def bootstrap_native(native_so: str,
                     bindings_dir: str,
                     expect_major: int | None = None) -> None:
  """Use the given native libclang and bindings directory.

  For platforms without an llvm-libclang package. The native library is
  the system's libclang and the bindings are provided separately.

  `expect_major` is the major version of the clang toolchain (GN's
  clang_version). Warn if libclang is older, since metagen parses with
  the toolchain's builtin headers.
  """
  bindings = os.path.abspath(bindings_dir)
  if not os.path.isfile(os.path.join(bindings, "clang", "cindex.py")):
    print(
        f"[metagen] clang.cindex bindings not found under\n"
        f"  {bindings}\n(expected {os.path.join(bindings, 'clang', 'cindex.py')}"
        f"). Point --libclang-bindings-dir at the dir holding the clang/ "
        f"package.",
        file=sys.stderr)
    sys.exit(1)
  sys.path.insert(0, bindings)

  import clang.cindex as cindex  # noqa: E402

  if not os.path.isfile(native_so):
    print(
        f"[metagen] libclang native library not found:\n  {native_so}",
        file=sys.stderr)
    sys.exit(1)
  cindex.Config.set_library_file(native_so)

  get_version = getattr(cindex.Config(), "get_clang_version", None)
  version = get_version() if get_version else None
  major = _parse_clang_major(version) if version else None
  print(
      f"[metagen] native libclang: {version or 'version unknown'}",
      file=sys.stderr)
  if major is not None and expect_major is not None and major < expect_major:
    print(
        f"[metagen] warning: libclang major {major} is older than the clang "
        f"toolchain ({expect_major}); the parse may not match its builtin "
        f"headers.",
        file=sys.stderr)


def bootstrap(libclang_dir: str) -> None:
  """Use the bindings and the native libclang of the llvm-libclang package.

  `libclang_dir` is the package directory, third_party/llvm-libclang. DEPS
  fetches it, so a missing file is an error.
  """
  base = os.path.abspath(libclang_dir)

  bindings_dir = os.path.join(base, "bindings", "python")
  if not os.path.isfile(os.path.join(bindings_dir, "clang", "cindex.py")):
    print(
        f"[metagen] llvm-libclang Python bindings not found under\n"
        f"  {bindings_dir}\nRe-run `gclient sync` to fetch the llvm-libclang "
        f"package.",
        file=sys.stderr)
    sys.exit(1)
  sys.path.insert(0, bindings_dir)

  import clang.cindex as cindex  # noqa: E402

  if sys.platform == "darwin":
    native_rel = os.path.join("lib", "libclang.dylib")
  elif sys.platform == "win32":
    native_rel = os.path.join("bin", "libclang.dll")
  else:
    native_rel = os.path.join("lib", "libclang.so")
  native = os.path.join(base, native_rel)
  if not os.path.isfile(native):
    print(
        f"[metagen] llvm-libclang native library not found:\n"
        f"  {native}\nRe-run `gclient sync` to fetch the llvm-libclang "
        f"package.",
        file=sys.stderr)
    sys.exit(1)
  cindex.Config.set_library_file(native)
