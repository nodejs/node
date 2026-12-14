# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Get the build's compile flags for the libclang parse.

One function per build system:

  * GN (`get_compile_args_from_gn_desc`): query one target with
    `gn desc <out> <target> --format=json` and build the flags from its
    defines, include_dirs, cflags and cflags_cc. These are the fields the
    compile command is made of.

  * Bazel (`get_compile_args_from_file`): read the one-entry
    compile_commands.json that the rule writes (bazel/defs.bzl).

The flags are passed to libclang unchanged, except that _filter drops
those that have no use in a `-fsyntax-only` parse or that libclang
rejects.

The clang builtin headers (stddef.h etc.) are not handled here. The build
passes their directory with metagen.py's --clang-resource-dir.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile

# Flags dropped on their own. -c and the dependency file flags only occur
# in the Bazel command line. /WX is dropped because libclang always adds
# -fno-spell-checking and -fallow-editor-placeholders, which the cl driver
# does not know and warns about.
_DROP_SINGLE = frozenset({
    "-c",
    "-MMD",
    "-MD",
    "-MP",
    "/WX",
})

# Flags dropped together with their argument.
_DROP_TWO = frozenset({
    "-Xclang",  # plugins: -Xclang -add-plugin -Xclang blink-gc-plugin
    "-mllvm",  # backend options
    "-MF",
    "-MT",
    "-MQ",
    "-MJ",  # dependency file outputs
    "-o",
})

# Flags dropped by prefix: instrumentation, -Werror, and modules.
#
# -fsanitize= is kept. It sets __has_feature(address_sanitizer) and
# similar, and libc++'s <__debug_utils/sanitizers.h> has an #error if that
# disagrees with the -D_LIBCPP_INSTRUMENTED_WITH_ASAN from the same build.
# The sanitizer ignore lists are dropped: they only affect instrumentation,
# and the files are not inputs of the action. metagen.py also passes
# -fno-sanitize-ignorelist to disable the default lists.
#
# The modules flags are dropped because modular headers need prebuilt .pcm
# files, which we can't produce. This includes -fbuiltin-module-map, which
# applies to the headers in -resource-dir=.
_DROP_PREFIX = (
    "-Werror",  # bare and -Werror=<warning>
    "-fcrash-diagnostics-dir=",
    "-fprofile-",
    "-fcoverage-",
    "-fsanitize-ignorelist=",
    "-fsanitize-system-ignorelist=",
    "-fsanitize-blacklist=",  # the pre-LLVM-13 spelling
    "-fmodule",  # -fmodules, -fmodule-file=, -fmodule-map-file=, ...
    "-fimplicit-module",  # -fimplicit-modules, ...-module-maps
    "-fno-implicit-module",  # -fno-implicit-modules, ...-module-maps
    "-fbuiltin-module-map",
)

_CXX_INPUT_EXTS = (".cc", ".cpp", ".cxx", ".cppm", ".c++", ".C")


def _find_gn(source_root: str) -> str | None:
  """Find the gn binary.

  V8 and Chromium checkouts have it in buildtools/<platform>/. Hosts
  without a gn CIPD package (s390x, ppc64, z/OS) use the one on PATH, as
  tools/mb/mb.py does.
  """
  exe = "gn.exe" if sys.platform == "win32" else "gn"
  if sys.platform == "darwin":
    plats = ("mac",)
  elif sys.platform == "win32":
    plats = ("win",)
  else:
    plats = ("linux64",)
  for plat in plats:
    p = os.path.join(source_root, "buildtools", plat, exe)
    if os.path.isfile(p) and os.access(p, os.X_OK):
      return p
  return shutil.which("gn")


def _filter(args: list[str], input_path: str) -> list[str]:
  out: list[str] = []
  norm_input = os.path.normpath(input_path) if input_path else ""
  i = 0
  while i < len(args):
    a = args[i]
    if a in _DROP_TWO:
      i += 2
      continue
    if a in _DROP_SINGLE:
      i += 1
      continue
    if any(a.startswith(p) for p in _DROP_PREFIX):
      i += 1
      continue
    if a.startswith("@"):
      # Neither `gn desc` nor the Bazel rule emits response files. Fail
      # instead of parsing without the flags in one.
      raise RuntimeError(
          f"[metagen] unexpanded response file in compile flags: {a}.")
    if (norm_input and a.endswith(_CXX_INPUT_EXTS) and
        os.path.normpath(a) == norm_input):
      i += 1
      continue
    out.append(a)
    i += 1
  return out


def get_compile_args_from_gn_desc(build_dir: str, target_label: str,
                                  source_root: str) -> tuple[list[str], str]:
  """Return one GN target's compile flags, read with `gn desc`.

  `source_root` is the directory containing the build's `.gn` file. The
  build dir can be outside it.

  Returns (flags, cwd). Paths in cflags are relative to the build dir,
  which is returned as `cwd`; the caller has to parse from there.
  include_dirs are made absolute here.
  """
  source_root = os.path.abspath(source_root)
  build_dir = os.path.abspath(build_dir)
  gn = _find_gn(source_root)
  if not gn:
    raise RuntimeError(
        "[metagen] gn not found under <source-root>/buildtools or on PATH.")
  # GN evaluates build files during `desc`. Some Chromium build scripts write
  # into the output directory, so querying the active directory during a build
  # can race with other actions reading those files.
  # See https://chromium.googlesource.com/chromium/src/+/refs/heads/main/tools/licenses/licenses.py#1005
  # TODO(jgruber): Pass the resolved flags through GN substitutions instead.
  with tempfile.TemporaryDirectory(dir=os.path.dirname(build_dir)) as tmp_dir:
    shutil.copyfile(
        os.path.join(build_dir, "args.gn"), os.path.join(tmp_dir, "args.gn"))
    if sys.platform == "darwin":
      sdk_links = os.path.join(build_dir, "xcode_links")
      if os.path.isdir(sdk_links):
        shutil.copytree(
            sdk_links, os.path.join(tmp_dir, "xcode_links"), symlinks=True)
      # Explicit SDK paths supplied by embedder build tools must stay below
      # the query's output directory for Chromium's sdk_inputs action.
      old_sdk_root = "//" + os.path.relpath(build_dir, source_root) + "/"
      new_sdk_root = "//" + os.path.relpath(tmp_dir, source_root) + "/"
      with open(os.path.join(tmp_dir, "args.gn"), "a") as f:
        f.write("\nif (defined(mac_sdk_path)) {\n")
        f.write("  mac_sdk_path = string_replace(mac_sdk_path, "
                f"{json.dumps(old_sdk_root)}, {json.dumps(new_sdk_root)})\n")
        f.write("}\n")
    open(os.path.join(tmp_dir, "build.ninja"), "w").close()
    try:
      # Without -q, gn prints build file warnings to stdout before the
      # JSON, for example about an unused arm_float_abi arg on the arm64
      # bots. Errors are still reported.
      proc = subprocess.run(
          [
              gn, "desc", "-q", "--root=" + source_root, tmp_dir, target_label,
              "--format=json"
          ],
          cwd=source_root,
          capture_output=True,
          text=True,
          check=True,
      )
    except FileNotFoundError:
      raise RuntimeError(f"[metagen] gn binary not found: {gn}")
    except subprocess.CalledProcessError as e:
      raise RuntimeError(f"[metagen] `gn desc {tmp_dir} {target_label}` failed "
                         f"(exit {e.returncode}). Is the target part of that "
                         f"toolchain's build?\n"
                         f"{(e.stdout or '').strip()}\n"
                         f"{(e.stderr or '').strip()}")
    try:
      desc = json.loads(proc.stdout)
    except json.JSONDecodeError as e:
      raise RuntimeError(f"[metagen] `gn desc` output was not valid JSON: {e}")
    if not isinstance(desc, dict) or not desc:
      raise RuntimeError(
          f"[metagen] `gn desc` returned no target for {target_label}.")
    fields = next(iter(desc.values()))

    # GN reports paths derived from root_build_dir under the temporary output
    # directory. Point them back to the generated files in the active build.
    replacements = [(tmp_dir, build_dir),
                    (tmp_dir.replace(os.sep,
                                     "/"), build_dir.replace(os.sep, "/"))]
    try:
      tmp_rel = os.path.relpath(tmp_dir, source_root).replace(os.sep, "/")
      build_rel = os.path.relpath(build_dir, source_root).replace(os.sep, "/")
    except ValueError:
      # On Windows, the output directory may be on a different drive.
      pass
    else:
      replacements.extend(
          (("//" + tmp_rel, "//" + build_rel), (tmp_rel, build_rel)))

    def restore_build_path(value):
      for old, new in replacements:
        value = value.replace(old, new)
      return value

    fields = {
        key: [restore_build_path(value) for value in fields.get(key) or []]
        for key in ("defines", "include_dirs", "cflags", "cflags_cc")
    }

  flags: list[str] = [f"-D{d}" for d in fields.get("defines") or []]
  for inc in fields.get("include_dirs") or []:
    if inc.startswith("//"):
      abs_inc = os.path.normpath(os.path.join(source_root, inc[2:]))
    elif os.path.isabs(inc):
      abs_inc = inc
    else:
      abs_inc = os.path.normpath(os.path.join(source_root, inc))
    flags.append(f"-I{abs_inc}")
  cflags = (fields.get("cflags") or []) + (fields.get("cflags_cc") or [])
  flags += cflags

  # `gn desc` reports no input file, so there is none to filter out.
  filtered = _filter(flags, "")
  return filtered, os.path.abspath(build_dir)


def get_compile_args_from_file(path: str) -> tuple[list[str], str]:
  """Return the flags of the one-entry compile_commands.json that the
  Bazel rule writes (bazel/defs.bzl).

  Returns (flags, cwd). The entry has an `arguments` array, not a
  `command` string, so there is nothing to tokenize. The compiler path
  and the source file are dropped.
  """
  with open(path) as f:
    entries = json.load(f)
  if not isinstance(entries, list) or len(entries) != 1:
    n = len(entries) if isinstance(entries, list) else "n/a"
    raise RuntimeError(f"[metagen] expected a one-entry list in {path}, got "
                       f"{type(entries).__name__} (len {n}).")
  entry = entries[0]
  args = entry.get("arguments")
  if not args:
    raise RuntimeError(
        f"[metagen] compile-commands entry has no `arguments` array: "
        f"{entry}. bazel/defs.bzl must emit `arguments`, not `command`.")
  cwd = entry.get("directory") or "."
  return _filter(args[1:], entry.get("file", "")), cwd
