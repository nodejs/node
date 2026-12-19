#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Generates instance types and object layouts from the C++ class
definitions.

Parses the V8_OBJECT classes with libclang and writes `instance-types.h`,
`layouts.json` for Torque, and optionally `sandbox-field-offsets.cc` for
SandboxTesting. The build runs this once per toolchain.
"""

from __future__ import annotations

import argparse
import os
import sys

if __name__ == "__main__":
  # Both build systems run this file as a script. That puts tools/metagen/
  # on sys.path, but importing the `metagen` package needs its parent.
  _PARENT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
  if _PARENT not in sys.path:
    sys.path.insert(0, _PARENT)

# parse and layout_extract import clang.cindex, so main() imports them
# after it has set up libclang.
from metagen import compile_flags  # noqa: E402
from metagen import instance_types as it  # noqa: E402
from metagen import layout_ir  # noqa: E402
from metagen import sandbox_offsets  # noqa: E402


def _write_depfile(depfile: str, output: str, deps: list[str]) -> None:
  """Write a ninja depfile recording `deps` as inputs of `output`.

  The build declares only the driver as an input. The depfile adds the
  headers it includes.

  Paths are relative to the current directory. Ninja runs the action in
  the build dir and resolves depfile paths against it. Spaces are
  escaped because ninja's depfile parser splits on them.
  """

  def rel(p: str) -> str:
    return os.path.relpath(p).replace(" ", "\\ ")

  os.makedirs(os.path.dirname(os.path.abspath(depfile)) or ".", exist_ok=True)
  body = " \\\n  ".join(rel(d) for d in deps)
  with open(depfile, "w") as f:
    f.write(f"{rel(output)}: \\\n  {body}\n" if deps else f"{rel(output)}:\n")


_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
_DEFAULT_V8_ROOT = os.path.abspath(
    os.path.join(_THIS_DIR, os.pardir, os.pardir))


def main() -> int:
  p = argparse.ArgumentParser()
  p.add_argument("--v8-root", default=_DEFAULT_V8_ROOT)
  p.add_argument(
      "--libclang-dir",
      default=None,
      help="Path to the llvm-libclang package (third_party/llvm-libclang), "
      "which contains bindings/python/ and lib/libclang.so. Mutually "
      "exclusive with --libclang-from-python-env and --libclang-so.")
  p.add_argument(
      "--libclang-from-python-env",
      action="store_true",
      help="Import clang.cindex from the Python environment. For build "
      "systems that provide a bindings module which loads its own native "
      "libclang.")
  p.add_argument(
      "--libclang-so",
      default=None,
      help="Absolute path to a native libclang shared library, for "
      "platforms with no prebuilt llvm-libclang package.")
  p.add_argument(
      "--libclang-bindings-dir",
      default=None,
      help="Absolute path to the directory holding the clang.cindex "
      "bindings (the dir that contains clang/cindex.py). Required with, and "
      "only valid with, --libclang-so; the caller version-matches the two.")
  p.add_argument(
      "--expect-libclang-major",
      default=None,
      type=int,
      help="Clang toolchain major version (GN's clang_version). Used with "
      "--libclang-so to warn if the loaded libclang is older than the "
      "toolchain whose builtin headers metagen parses against.")
  p.add_argument(
      "--clang-resource-dir",
      required=True,
      help="Path to the clang toolchain's resource dir (lib/clang/<N>, "
      "the directory whose include/ holds stddef.h, stdarg.h and the arch "
      "intrinsics). Passed to the parse as -resource-dir=, which lets the "
      "driver order the builtin headers itself.")
  p.add_argument(
      "--driver",
      required=True,
      help="Path to the C++ file to parse (tools/metagen/parse-driver.cc).")
  p.add_argument(
      "--out",
      required=True,
      help="Directory to write instance-types.h and layouts.json into; "
      "--enable-layout-positions adds layout-positions.json and "
      "--emit-sandbox-field-offsets adds sandbox-field-offsets.cc.")
  p.add_argument(
      "--enable-layout-positions",
      action="store_true",
      help="Also write per-member C++ source positions to "
      "layout-positions.json. This is separate so "
      "position-only changes need not invalidate layout consumers.")
  p.add_argument(
      "--emit-sandbox-field-offsets",
      action="store_true",
      help="Also write sandbox-field-offsets.cc with in-sandbox instance types "
      "and field offsets for SandboxTesting.")
  p.add_argument(
      "--depfile",
      default=None,
      help="Path of the ninja depfile to write. It lists the checkout "
      "headers that the driver includes.")
  # TODO(jgruber): Remove --check once metagen is the sole IT source and the
  # Torque reference path (v8_use_metagen=false) is gone.
  p.add_argument(
      "--check",
      action="store_true",
      help="Diff against the reference instance-types.h under "
      "out/x64.optdebug/gen/torque-generated/ and exit non-zero on "
      "mismatch. Comments are ignored.")
  p.add_argument(
      "--build-dir",
      default=None,
      help="Path to a V8 build dir (out/<config>). The parse flags are read "
      "from it with `gn desc` (see --flags-from-target). Mutually exclusive "
      "with --compile-commands.")
  p.add_argument(
      "--driver-mode",
      choices=("gcc", "cl"),
      required=True,
      help="Libclang driver mode selected by the build's C++ toolchain.")
  p.add_argument(
      "--source-root",
      default=None,
      help="GN source root (the directory containing the build's .gn file). "
      "Required with --build-dir.")
  p.add_argument(
      "--flags-from-target",
      default=None,
      help="GN label of a representative compiled target whose flags "
      "`gn desc` reports (e.g. //v8:v8_base_without_compiler). Required "
      "with --build-dir.")
  p.add_argument(
      "--flags-toolchain",
      default=None,
      help="GN label of the toolchain to resolve --flags-from-target in "
      "(e.g. //build/toolchain/linux:clang_x64). Defaults to the build's "
      "default toolchain, which is only right when the action and the "
      "target it queries share it.")
  p.add_argument(
      "--flags-dependency",
      default=None,
      help="File that changes when the GN target's flags change. Added to "
      "--depfile so that a flag change reruns metagen. Required with "
      "--build-dir and --depfile.")
  p.add_argument(
      "--extra-flag",
      action="append",
      default=[],
      metavar="FLAG",
      help="An additional parse flag, repeatable. Used on Windows for the "
      "SDK and UCRT include flags, which are not part of the target's cflags "
      "and so not reported by `gn desc`.")
  p.add_argument(
      "-v", "--verbose", action="store_true", help="Enable verbose logging.")
  p.add_argument(
      "--compile-commands",
      default=None,
      help="Path to a compile_commands.json with one entry, whose flags "
      "are used for the parse. Written by the Bazel rule. Mutually exclusive "
      "with --build-dir.")
  args = p.parse_args()

  def verbose_print(msg: str) -> None:
    if args.verbose:
      print(msg, file=sys.stderr)

  v8_root = os.path.abspath(args.v8_root)

  # The AST walk exceeds Python's default recursion limit on V8's headers.
  sys.setrecursionlimit(max(sys.getrecursionlimit(), 20000))

  _modes = [
      bool(args.libclang_dir),
      bool(args.libclang_from_python_env),
      bool(args.libclang_so)
  ]
  if sum(_modes) != 1:
    print(
        "error: exactly one of --libclang-dir, "
        "--libclang-from-python-env or --libclang-so is required.",
        file=sys.stderr)
    return 1
  if bool(args.libclang_so) != bool(args.libclang_bindings_dir):
    print(
        "error: --libclang-so and --libclang-bindings-dir must be given "
        "together.",
        file=sys.stderr)
    return 1

  # Configure libclang before importing modules that use clang.cindex.
  from metagen import clang_bootstrap  # noqa: E402
  if args.libclang_from_python_env:
    clang_bootstrap.bootstrap_from_python_env()
  elif args.libclang_so:
    clang_bootstrap.bootstrap_native(
        native_so=os.path.abspath(args.libclang_so),
        bindings_dir=os.path.abspath(args.libclang_bindings_dir),
        expect_major=args.expect_libclang_major)
  else:
    clang_bootstrap.bootstrap(libclang_dir=os.path.abspath(args.libclang_dir))
  from metagen import parse  # noqa: E402
  from metagen import layout_extract  # noqa: E402

  if bool(args.build_dir) == bool(args.compile_commands):
    print(
        "error: exactly one of --build-dir or --compile-commands is "
        "required.",
        file=sys.stderr)
    return 1
  if bool(args.build_dir) != bool(args.source_root):
    print(
        "error: --build-dir and --source-root must be given together.",
        file=sys.stderr)
    return 1

  driver_path = os.path.abspath(args.driver)

  if args.build_dir:
    if not args.flags_from_target:
      print(
          "error: --flags-from-target is required with --build-dir.",
          file=sys.stderr)
      return 1
    build_dir = os.path.abspath(args.build_dir)
    flags_target = args.flags_from_target
    if args.flags_toolchain:
      flags_target = f"{flags_target}({args.flags_toolchain})"
    try:
      raw_flags, parse_cwd = compile_flags.get_compile_args_from_gn_desc(
          build_dir, flags_target, os.path.abspath(args.source_root))
    except RuntimeError as e:
      print(e, file=sys.stderr)
      return 1
    flags_source = f"build_dir={build_dir} (gn desc {flags_target})"
  else:
    cc_json = os.path.abspath(args.compile_commands)
    raw_flags, parse_cwd = compile_flags.get_compile_args_from_file(cc_json)
    flags_source = f"compile_commands={cc_json}"
  cl_mode = args.driver_mode == "cl"

  flags_dependency = None
  if args.flags_dependency:
    if not args.build_dir:
      print("error: --flags-dependency requires --build-dir.", file=sys.stderr)
      return 1
    flags_dependency = os.path.abspath(args.flags_dependency)
    if not os.path.isfile(flags_dependency):
      print(
          f"error: --flags-dependency does not exist: {flags_dependency}",
          file=sys.stderr)
      return 1
  elif args.build_dir and args.depfile:
    print(
        "error: --flags-dependency is required with --build-dir and "
        "--depfile.",
        file=sys.stderr)
    return 1

  # The llvm-libclang package has no builtin headers (stddef.h etc.). Use
  # those of the clang toolchain, which is built from the same LLVM
  # revision.
  resource_dir = os.path.abspath(args.clang_resource_dir)
  stddef = os.path.join(resource_dir, "include", "stddef.h")
  if not os.path.isfile(stddef):
    print(
        f"[metagen] --clang-resource-dir does not hold clang's builtin "
        f"headers:\n  {stddef} not found",
        file=sys.stderr)
    return 1

  prefix = [
      "-fsyntax-only",
      # Report all errors instead of the first 19, which helps with
      # failures that only happen on a bot. In cl mode libclang ignores the
      # `/clang:-ferror-limit=0` spelling but accepts this one.
      "-ferror-limit=0",
      # The -fsanitize= flags are kept (see compile_flags.py) but their
      # ignore lists are not. clang looks for the default lists in the
      # resource dir, and they are not inputs of this action.
      "-fno-sanitize-ignorelist",
      # Makes the parsed headers skip code that needs generated files,
      # including the instance types generated here.
      "-DV8_METAGEN_GENERATION_PASS",
      # Make DECL_PRINTER and DECL_VERIFIER declare Name##Print and
      # Name##Verify in every build configuration, so that
      # HEAP_OBJECT_DIAGNOSTIC_DISPATCH_LIST does not depend on it.
      "-DOBJECT_PRINT",
      "-DVERIFY_HEAP",
  ]
  if cl_mode:
    prefix.insert(0, "--driver-mode=cl")

  # all-objects.h includes src/tracing/trace-event.h, which with perfetto
  # includes generated protos. Disable perfetto for the parse so that the
  # action does not have to wait for protoc; the tracing headers declare no
  # heap objects. The -U flags must come after the build's flags to override
  # them. v8config.h requires that the SDK and JSON export defines imply
  # V8_USE_PERFETTO, so undefine them too.
  no_perfetto = [
      "-UV8_USE_PERFETTO",
      "-UV8_USE_PERFETTO_JSON_EXPORT",
      "-UV8_USE_PERFETTO_SDK",
  ]

  # --extra-flag comes before the build's flags, as in the toolchain's
  # compile command.
  flags = prefix + args.extra_flag + raw_flags + no_perfetto

  # The driver places builtin headers after libc++ and before the SDK.
  # In cl-mode, libc++ must arrive as -I to precede the resource dir.
  flags.append(f"-resource-dir={resource_dir}")

  verbose_print(f"Parsing "
                f"{os.path.relpath(driver_path, v8_root)} ({flags_source})...")
  out_dir = os.path.abspath(args.out)
  os.makedirs(out_dir, exist_ok=True)
  path = os.path.join(out_dir, "instance-types.h")

  result = parse.parse_driver(v8_root, driver_path, flags, parse_cwd=parse_cwd)

  try:
    layout_config = layout_extract.extract_config(result.parsed)
    layouts = layout_extract.extract_layouts(result.parsed, v8_root)
    tagged_types = layout_extract.extract_tagged_types(result.parsed)
    layout_json = layout_ir.serialize_document(layout_config, layouts,
                                               tagged_types)
    if args.enable_layout_positions:
      layout_positions_json = layout_ir.serialize_positions(layouts)
  except layout_ir.LayoutError as e:
    print(f"[metagen] layout extraction failed: {e}", file=sys.stderr)
    return 1
  verbose_print(
      f"  extracted {len(layouts)} layouts, {len(tagged_types)} tagged types")

  included_files = parse.included_files(
      result.parsed.tu, v8_root, parse_cwd=parse_cwd)
  verbose_print(f"  {len(result.classes)} classes, "
                f"{len(included_files)} included files")
  classes = result.classes

  # --check writes no output, so it needs no depfile.
  if args.depfile and not args.check:
    deps = included_files
    if flags_dependency:
      deps = deps + [flags_dependency]
    _write_depfile(args.depfile, path, deps)

  tree = it.assign_instance_types(classes)
  generated = (
      "// This file is automatically generated by tools/metagen/metagen.py.\n"
      "// Do not edit manually.\n"
      "\n"
      "#ifndef V8_GEN_METAGEN_INSTANCE_TYPES_H_\n"
      "#define V8_GEN_METAGEN_INSTANCE_TYPES_H_\n"
      "\n" + it.emit_enum_macros(tree) + it.emit_checker_lists(tree) +
      it.emit_dispatch_macro(tree) +
      "#endif  // V8_GEN_METAGEN_INSTANCE_TYPES_H_\n")

  if args.check:
    import difflib
    import re

    def normalize(text: str) -> list[str]:
      # Compare only the macro definitions. Comments, include guards and
      # the V8_USE_METAGEN guards differ between the two generators.
      # HEAP_OBJECT_DIAGNOSTIC_DISPATCH_LIST is skipped as well: Torque
      # does not generate it (see src/objects/instance-types-gen.h).
      scaffold = re.compile(r"^#(ifndef V8_GEN_(TORQUE_GENERATED|METAGEN)_"
                            r"|define V8_GEN_(TORQUE_GENERATED|METAGEN)_"
                            r"|endif|if !V8_USE_METAGEN)")
      out: list[str] = []
      in_dispatch = False
      for ln in text.splitlines():
        if ln.startswith("#define HEAP_OBJECT_DIAGNOSTIC_DISPATCH_LIST"):
          in_dispatch = True
          continue
        if in_dispatch:
          # The block is the define plus `V(...) \` continuation lines.
          if not ln.rstrip().endswith("\\"):
            in_dispatch = False
          continue
        if scaffold.match(ln) or ln.lstrip().startswith("//"):
          continue
        ln = re.sub(r" +", " ", re.sub(r"/\*.*?\*/", "", ln)).rstrip()
        if ln:
          out.append(ln + "\n")
      return out

    # Torque writes the instance types to instance-types.h and the checker
    # lists to instance-type-checker-lists.h. metagen writes both to one
    # file, in that order.
    ref_dir = os.path.join(v8_root, "out/x64.optdebug/gen/torque-generated")
    reference: list[str] = []
    for ref_name in ("instance-types.h", "instance-type-checker-lists.h"):
      ref_path = os.path.join(ref_dir, ref_name)
      if not os.path.exists(ref_path):
        print(f"[check] reference not found: {ref_path}", file=sys.stderr)
        return 2
      with open(ref_path) as f:
        reference += normalize(f.read())
    generated_normalized = normalize(generated)
    if generated_normalized == reference:
      print("[ok] instance-types.h matches reference", file=sys.stderr)
      return 0
    print("[diff] instance-types.h differs from reference", file=sys.stderr)
    for line in difflib.unified_diff(
        reference,
        generated_normalized,
        fromfile="reference",
        tofile="generated"):
      sys.stdout.write(line)
    return 1

  # Preserve unchanged outputs so their dependents do not rebuild.
  _write_if_changed(path, generated, verbose_print)
  _write_if_changed(
      os.path.join(out_dir, "layouts.json"), layout_json, verbose_print)
  if args.enable_layout_positions:
    _write_if_changed(
        os.path.join(out_dir, "layout-positions.json"), layout_positions_json,
        verbose_print)
  if args.emit_sandbox_field_offsets:
    try:
      sandbox_cc = sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)
    except ValueError as e:
      print(f"[metagen] sandbox field offsets failed: {e}", file=sys.stderr)
      return 1
    _write_if_changed(
        os.path.join(out_dir, "sandbox-field-offsets.cc"), sandbox_cc,
        verbose_print)
  return 0


def _write_if_changed(path: str, content: str, verbose_print) -> None:
  if os.path.exists(path):
    with open(path) as f:
      if f.read() == content:
        verbose_print(f"Unchanged {path}")
        return
  with open(path, "w") as f:
    f.write(content)
  verbose_print(f"Wrote {path}")


if __name__ == "__main__":
  sys.exit(main())
