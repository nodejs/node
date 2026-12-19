# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Parse the driver file with libclang and index its heap object classes.

parse_driver returns the ParsedTU that layout extraction reads, and a
`ClassInfo` (see instance_types.py) for each class that gets an instance
type. The V8_IT_* markers in a class body map to ClassInfo fields:

  V8_IT_ABSTRACT          -> is_abstract
  V8_IT_REUSE_PARENT      -> has_same_instance_type_as_parent
  V8_IT_FIXED_VALUE(N)    -> constraints.value = N
  V8_IT_FLAG_BITS(N)      -> constraints.num_flags_bits = N
  V8_IT_ORDER(FIRST)      -> lowest_within_parent
  V8_IT_ORDER(LAST)       -> highest_within_parent
  V8_IT_NO_AUTO_CHECKER   -> no_auto_checker
  V8_IT_NO_AUTO_DISPATCH  -> no_auto_dispatch

V8_IT_OWN_TYPE has no field; it selects which classes get a ClassInfo
(see _index_classes).

This module uses `clang.cindex` at import time, so
`clang_bootstrap.bootstrap()` must run before it is imported.

TODO(jgruber): Move the ClassInfo derivation out of _index_classes into
it_extract.py, next to layout_extract.py.
"""

from __future__ import annotations

import dataclasses
import os
import re
import subprocess
import sys

import clang.cindex as cindex

from metagen import cursors
from metagen.instance_types import ClassInfo, InstanceTypeConstraints

_V8_IT_ABSTRACT = "V8_IT_ABSTRACT"
_V8_IT_REUSE_PARENT = "V8_IT_REUSE_PARENT"
_V8_IT_OWN_TYPE = "V8_IT_OWN_TYPE"
_V8_IT_NO_AUTO_CHECKER = "V8_IT_NO_AUTO_CHECKER"
_V8_IT_NO_AUTO_DISPATCH = "V8_IT_NO_AUTO_DISPATCH"
_V8_IT_FIXED_VALUE_RE = re.compile(r"^V8_IT_FIXED_VALUE\((.+)\)$")
_V8_IT_FLAG_BITS_RE = re.compile(r"^V8_IT_FLAG_BITS\((.+)\)$")
_V8_IT_ORDER_RE = re.compile(r"^V8_IT_ORDER\((FIRST|LAST)\)$")


@dataclasses.dataclass
class ParsedTU:
  """The parsed translation unit and its indexes.

  Instance-type and layout extraction share these indexes. `tu` keeps
  every cursor alive; included_files() collects its checkout headers
  for the depfile.
  """
  tu: cindex.TranslationUnit
  templates_idx: dict[str, list[cindex.Cursor]]
  # Every v8::internal class-like definition that reaches HeapObject,
  # keyed by unqualified name (ambiguity is fatal during the scan).
  heap_classes: dict[str, cindex.Cursor]
  # Direct v8::internal:: type aliases keyed by unqualified name, first
  # one wins. Aliases in other namespaces (std::, v8::,
  # v8::internal::detail::) and class-scope aliases are left out so they
  # cannot shadow v8::internal:: names.
  aliases: dict[str, cindex.Cursor]
  # Explicit full specializations of v8::internal::detail::normalize_type<T>
  # (e.g. Object, FieldType). Partial specializations are excluded.
  normalize_types: list[cindex.Cursor]


@dataclasses.dataclass
class ParseResult:
  classes: list[ClassInfo]
  parsed: ParsedTU


def included_files(
    tu: cindex.TranslationUnit,
    v8_root: str,
    parse_cwd: str | None = None,
) -> list[str]:
  """Absolute paths of checkout files included by the parsed translation unit.

  Derived from libclang's include graph rather than a declaration walk so
  adding a class or tagged type to any included header (even one that
  previously contributed no declarations) invalidates the depfile.
  """
  files: set[str] = set()
  # Prefix test rather than os.path.commonpath, which raises across
  # drives on Windows -- and includes can reach the toolchain and sysroot
  # outside the checkout's drive.
  root = os.path.abspath(v8_root) + os.sep
  for inclusion in tu.get_includes():
    name = inclusion.include.name
    if not name:
      continue
    if parse_cwd and not os.path.isabs(name):
      path = os.path.abspath(os.path.join(parse_cwd, name))
    else:
      path = os.path.abspath(name)
    if path.startswith(root):
      files.add(path)
  return sorted(files)


def _annotations(cursor: cindex.Cursor) -> list[str]:
  return cursors.class_annotations(cursor)


def _has_annotation(cursor: cindex.Cursor, name: str) -> bool:
  return name in cursors.class_annotations(cursor)


def _parse_it_int(text: str, cursor: cindex.Cursor, attr: str) -> int:
  try:
    return int(text.strip(), 0)
  except ValueError:
    loc = cursor.location
    where = f"{loc.file.name}:{loc.line}" if loc.file else "<unknown>"
    print(
        f"[metagen] {where}: {cursor.spelling}: malformed {attr} argument "
        f"{text.strip()!r}; expected an integer literal.",
        file=sys.stderr)
    sys.exit(1)


def _class_info_from_cursor(
    cursor: cindex.Cursor,
    v8_root: str,
    base: str | None = None,
) -> ClassInfo:
  c = InstanceTypeConstraints()
  is_abstract = False
  reuse_parent = False
  highest = False
  lowest = False
  no_auto_checker = False
  no_auto_dispatch = False
  for a in _annotations(cursor):
    if a == _V8_IT_ABSTRACT:
      is_abstract = True
    elif a == _V8_IT_REUSE_PARENT:
      reuse_parent = True
    elif a == _V8_IT_NO_AUTO_CHECKER:
      no_auto_checker = True
    elif a == _V8_IT_NO_AUTO_DISPATCH:
      no_auto_dispatch = True
    elif m := _V8_IT_FIXED_VALUE_RE.match(a):
      c.value = _parse_it_int(m.group(1), cursor, "V8_IT_FIXED_VALUE")
    elif m := _V8_IT_FLAG_BITS_RE.match(a):
      c.num_flags_bits = _parse_it_int(m.group(1), cursor, "V8_IT_FLAG_BITS")
    elif m := _V8_IT_ORDER_RE.match(a):
      if m.group(1) == "LAST":
        highest = True
      else:
        lowest = True

  if base is None:
    base = cursors.get_base_name(cursor)

  # DECL_PRINTER(Name) and DECL_VERIFIER(Name) declare Name##Print and
  # Name##Verify. metagen.py parses with -DOBJECT_PRINT -DVERIFY_HEAP, so
  # the declarations exist in every build configuration.
  name = cursor.spelling
  printer_name = name + "Print"
  verifier_name = name + "Verify"
  has_printer = False
  has_verifier = False
  for ch in cursor.get_children():
    if ch.kind == cindex.CursorKind.CXX_METHOD:
      if ch.spelling == printer_name:
        has_printer = True
      elif ch.spelling == verifier_name:
        has_verifier = True

  return ClassInfo(
      name=name,
      base=base,
      position=_position(cursor, v8_root),
      is_abstract=is_abstract,
      has_same_instance_type_as_parent=reuse_parent,
      highest_within_parent=highest,
      lowest_within_parent=lowest,
      constraints=c,
      no_auto_checker=no_auto_checker,
      has_printer=has_printer,
      has_verifier=has_verifier,
      no_auto_dispatch=no_auto_dispatch,
  )


def _dump_parse_failure(v8_root: str,
                        driver_path: str,
                        parse_flags: list[str],
                        parse_cwd: str | None = None) -> None:
  """Ask clang for diagnostics when libclang returned no translation unit."""
  # libclang takes GCC-style arguments, including on Windows.
  clang_extra_args = []
  if sys.platform == "win32":
    clang_rel = "third_party/llvm-build/Release+Asserts/bin/clang-cl.exe"
    clang_extra_args = ["--driver-mode=g++"]
  else:
    clang_rel = "third_party/llvm-build/Release+Asserts/bin/clang"
  # Chromium builds keep the toolchain above the V8 checkout.
  for root in (v8_root, os.path.abspath(os.path.join(v8_root, os.pardir))):
    clang_bin = os.path.join(root, clang_rel)
    if os.path.isfile(clang_bin):
      break
  else:
    print(
        "metagen: note: clang is unavailable for additional diagnostics.",
        file=sys.stderr)
    return

  # Match PARSE_SKIP_FUNCTION_BODIES: bodies can reference declarations
  # that have not been generated yet.
  try:
    proc = subprocess.run(
        [clang_bin] + clang_extra_args + [
            "-fsyntax-only", "-Xclang", "-skip-function-bodies", "-w",
            driver_path
        ] + parse_flags,
        cwd=parse_cwd or v8_root,
        timeout=60)
  except subprocess.TimeoutExpired:
    print(
        "metagen: note: clang diagnostic rerun timed out after 60 seconds.",
        file=sys.stderr)
    return
  except OSError as e:
    print(
        f"metagen: note: could not run clang for diagnostics: {e}",
        file=sys.stderr)
    return
  if proc.returncode != 1:
    print(
        f"metagen: note: clang diagnostic rerun exited with {proc.returncode}.",
        file=sys.stderr)


def parse_driver(v8_root: str,
             driver_path: str,
             flags: list[str],
             parse_cwd: str | None = None) -> ParseResult:
  """Parse `driver_path` with libclang and index its classes.

  Classes are returned in AST preorder: header inclusion order, then
  source order within each header.

  The parse runs in `parse_cwd` if set. See the comment below.
  """
  # Prefix the source with '.' so neither clang nor clang-cl can parse a
  # leading '-' or '/' as an option.
  driver_path = os.path.join(
      ".", os.path.relpath(os.path.abspath(driver_path), parse_cwd))
  options = cindex.TranslationUnit.PARSE_SKIP_FUNCTION_BODIES
  index = cindex.Index.create()
  parse_flags = list(flags)
  # libclang resolves relative paths in flags (-I, --sysroot, ...) and in
  # source locations against the current working directory. The build's
  # flags are relative to the build dir, so parse from there.
  saved_cwd = os.getcwd() if parse_cwd else None
  if parse_cwd:
    os.chdir(parse_cwd)
  try:
    try:
      tu = index.parse(driver_path, args=parse_flags, options=options)
    except cindex.TranslationUnitLoadError:
      print(
          f"{driver_path}: error: libclang could not parse the translation "
          "unit.",
          file=sys.stderr,
          flush=True)
      _dump_parse_failure(v8_root, driver_path, parse_flags, parse_cwd)
      sys.exit(1)
    _reject_recovery_ast(tu)
    return _index_classes(tu, v8_root)
  finally:
    if saved_cwd is not None:
      os.chdir(saved_cwd)


def _position(cursor: cindex.Cursor, v8_root: str) -> str:
  return cursors.position(cursor, v8_root) or "<unknown>"


def _reject_recovery_ast(tu) -> None:
  """Exit unless the TU parsed without errors.

  After an error clang still returns an AST, with the failed declarations
  missing or replaced. A class could then lose a base or a field type and
  we would still generate output, with wrong layouts.
  """
  errors = [d for d in tu.diagnostics if d.severity >= cindex.Diagnostic.Error]
  if not errors:
    return
  for diagnostic in errors:
    print(diagnostic.format(), file=sys.stderr)
    for note in diagnostic.children:
      print(note.format(), file=sys.stderr)
  sys.exit(1)


def _index_classes(tu, v8_root: str) -> ParseResult:
  """Collect class templates, aliases and heap object classes in one walk.

  Returns the indexes as a ParsedTU, and a ClassInfo for each class that
  gets an instance type.
  """
  # Only descend into cursors that can contain class definitions.
  # `tu.cursor.walk_preorder()` visits every cursor in the TU, most of them
  # inside function declarations, and is about 10x slower.
  _DESCEND_KINDS = frozenset((
      cindex.CursorKind.NAMESPACE,
      cindex.CursorKind.CLASS_DECL,
      cindex.CursorKind.STRUCT_DECL,
      cindex.CursorKind.CLASS_TEMPLATE,
      cindex.CursorKind.CLASS_TEMPLATE_PARTIAL_SPECIALIZATION,
      cindex.CursorKind.LINKAGE_SPEC,
      cindex.CursorKind.UNEXPOSED_DECL,
  ))
  _TEMPLATE_KINDS = (cindex.CursorKind.CLASS_TEMPLATE,
                     cindex.CursorKind.CLASS_TEMPLATE_PARTIAL_SPECIALIZATION)
  _CLASS_KINDS = (cindex.CursorKind.CLASS_DECL,
                  cindex.CursorKind.CLASS_TEMPLATE)
  _ALIAS_KINDS = (cindex.CursorKind.TYPEDEF_DECL,
                  cindex.CursorKind.TYPE_ALIAS_DECL)
  templates_idx: dict[str, list[cindex.Cursor]] = {}
  raw_candidates: dict[str, cindex.Cursor] = {}
  aliases: dict[str, cindex.Cursor] = {}
  normalize_types: list[cindex.Cursor] = []
  # Cursors that lost an unqualified-name collision, for the check below.
  shadowed: dict[str, list[cindex.Cursor]] = {}

  def _walk(cur, parent_kind):
    k = cur.kind
    if k in _ALIAS_KINDS and parent_kind == cindex.CursorKind.NAMESPACE:
      if cursors.qualified_name(cur) == f"v8::internal::{cur.spelling}":
        aliases.setdefault(cur.spelling, cur)
    if k in _TEMPLATE_KINDS and cur.is_definition():
      templates_idx.setdefault(cur.spelling, []).append(cur)
    if (k in (cindex.CursorKind.CLASS_DECL, cindex.CursorKind.STRUCT_DECL) and
        cur.is_definition() and cur.spelling == "normalize_type" and
        cursors.qualified_name(cur) == "v8::internal::detail::normalize_type"):
      normalize_types.append(cur)
    if k in _CLASS_KINDS and cur.is_definition():
      # `raw_candidates` is keyed by unqualified name. Skip classes outside
      # v8::internal, such as the public API classes, so that they can't
      # take a key.
      if cursors.qualified_name(cur).startswith("v8::internal::"):
        if raw_candidates.setdefault(cur.spelling, cur) != cur:
          shadowed.setdefault(cur.spelling, []).append(cur)
    if k in _DESCEND_KINDS or k in _TEMPLATE_KINDS:
      for child in cur.get_children():
        _walk(child, k)

  # Heap object classes and the templates in their base chains are all in
  # namespace v8. Skip the rest of the TU, most of which is the standard
  # library.
  for child in tu.cursor.get_children():
    if child.kind == cindex.CursorKind.NAMESPACE and child.spelling == "v8":
      _walk(child, None)

  def _reaches_heap_object(cur: cindex.Cursor) -> bool:
    return cur.spelling == cursors.HEAP_OBJECT_ROOT or (
        cursors.resolve_logical_base(cur, frozenset(),
                                     templates=templates_idx) is not None)

  # Two v8::internal classes can share an unqualified name, for example
  # FixedArray::Iterator and BitVector::Iterator. The first one the walk
  # reached keeps the key. That is fine unless a dropped class is a heap
  # object, which would then get no instance type. Report that case as an
  # error.
  # TODO(jgruber): Key on the qualified name instead. resolve_logical_base
  # then has to match bases by qualified name too.
  for name, losers in sorted(shadowed.items()):
    winner = raw_candidates[name]
    claimants = {}
    for cur in [winner] + losers:
      if _reaches_heap_object(cur):
        claimants.setdefault(cursors.qualified_name(cur), cur)
    if not claimants:
      continue
    if len(claimants) > 1 or cursors.qualified_name(winner) not in claimants:
      print(
          f"[metagen] More than one heap object class is named `{name}`:",
          file=sys.stderr)
      for qualified, cur in sorted(claimants.items()):
        print(
            f"[metagen]   {qualified} ({_position(cur, v8_root)})",
            file=sys.stderr)
      print(
          "[metagen] Rename one of them.",
          file=sys.stderr)
      sys.exit(1)

  heap_classes: dict[str, cindex.Cursor] = {
      name: cur
      for name, cur in raw_candidates.items()
      if _reaches_heap_object(cur)
  }

  # Layout extraction reads `heap_classes`, which keeps the classes dropped
  # here: they still have layouts and can be base classes.
  candidates: dict[str, cindex.Cursor] = {
      name: cur
      for name, cur in heap_classes.items()
      if not _has_annotation(cur, _V8_IT_NO_AUTO_CHECKER) or
      _has_annotation(cur, _V8_IT_OWN_TYPE)
  }

  # A candidate is a leaf if it is not the nearest candidate base of
  # another candidate.
  candidate_names = set(candidates.keys())
  non_leaves: set[str] = set()
  for cur in candidates.values():
    p = cursors.resolve_logical_base(
        cur, candidate_names, templates=templates_idx)
    if p is not None and p != cursors.HEAP_OBJECT_ROOT:
      non_leaves.add(p)

  # Leaves and classes with a V8_IT_* marker get an instance type entry.
  # A non-leaf without a marker is a helper base class and gets none.
  typed: dict[str, cindex.Cursor] = {
      name: cur
      for name, cur in candidates.items()
      if name not in non_leaves or cursors.has_v8_it_annotation(cur)
  }

  # The base of each class is its nearest ancestor that also has an entry.
  typed_names = set(typed.keys())
  classes: list[ClassInfo] = [
      _class_info_from_cursor(
          cur,
          v8_root=v8_root,
          base=cursors.resolve_logical_base(
              cur, typed_names, templates=templates_idx),
      ) for cur in typed.values()
  ]

  return ParseResult(
      classes=classes,
      parsed=ParsedTU(
          tu=tu,
          templates_idx=templates_idx,
          heap_classes=heap_classes,
          aliases=aliases,
          normalize_types=normalize_types))
