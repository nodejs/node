# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""libclang cursor helpers shared by parse.py and layout_extract.py.

Names and positions of declarations, V8_IT_* annotation lookup, and base
class resolution through templates.

This module uses `clang.cindex` at import time, so
`clang_bootstrap.bootstrap()` must run before it is imported.
"""

from __future__ import annotations

import functools
import os

import clang.cindex as cindex

HEAP_OBJECT_ROOT = "HeapObject"


def qualified_name(cursor: cindex.Cursor) -> str:
  """The declaration name, including namespaces and enclosing classes."""
  parts = [cursor.spelling]
  parent = cursor.semantic_parent
  while parent is not None and parent.kind != cindex.CursorKind.TRANSLATION_UNIT:
    if parent.kind in (cindex.CursorKind.NAMESPACE,
                       cindex.CursorKind.CLASS_DECL,
                       cindex.CursorKind.STRUCT_DECL,
                       cindex.CursorKind.CLASS_TEMPLATE,
                       cindex.CursorKind.CLASS_TEMPLATE_PARTIAL_SPECIALIZATION):
      parts.append(parent.spelling)
    parent = parent.semantic_parent
  return "::".join(reversed(parts))


def position(cursor: cindex.Cursor, v8_root: str) -> str | None:
  """`file.h:line:col`, or None if the cursor has no file.

  The path is relative to v8_root and uses forward slashes, so that the
  output is the same in every checkout.
  """
  loc = cursor.location
  if loc.file is None:
    return None
  try:
    rel = os.path.relpath(loc.file.name, v8_root)
  except ValueError:
    # On Windows, the toolchain and sysroot can be on another drive.
    rel = loc.file.name
  return f"{rel.replace(os.sep, '/')}:{loc.line}:{loc.column}"


def class_annotations(cursor: cindex.Cursor) -> list[str]:
  """Return the `[[clang::annotate]]` strings on a class's members.

  V8_IT_MARK attaches the attribute to a member alias, not to the class.
  The result also contains unrelated annotations on other members, so
  callers match on the V8_IT_ prefix or on the full string.
  """
  out: list[str] = []
  for child in cursor.get_children():
    for grandchild in child.get_children():
      if grandchild.kind == cindex.CursorKind.ANNOTATE_ATTR:
        out.append(grandchild.spelling)
  return out


def _strip_ns(spelling: str) -> str:
  """Strip the v8::internal:: and v8:: prefixes."""
  return spelling.replace("v8::internal::", "").replace("v8::", "")


def has_v8_it_annotation(cursor: cindex.Cursor) -> bool:
  """Whether the class has any V8_IT_* marker."""
  return any(s.startswith("V8_IT_") for s in class_annotations(cursor))


# Cursor kinds that can appear in a base class chain.
_CLASS_LIKE = (
    cindex.CursorKind.CLASS_DECL,
    cindex.CursorKind.STRUCT_DECL,
    cindex.CursorKind.CLASS_TEMPLATE,
    cindex.CursorKind.CLASS_TEMPLATE_PARTIAL_SPECIALIZATION,
)

_TEMPLATE_PARAM_KINDS = (
    cindex.CursorKind.TEMPLATE_TYPE_PARAMETER,
    cindex.CursorKind.TEMPLATE_NON_TYPE_PARAMETER,
    cindex.CursorKind.TEMPLATE_TEMPLATE_PARAMETER,
)


# resolve_logical_base visits a class once for each class that derives from
# it. The two functions below list all members of the class to find a few
# of them, so their results are cached.
@functools.cache
def _template_params(cursor: cindex.Cursor) -> tuple[str, ...]:
  return tuple(ch.spelling
               for ch in cursor.get_children()
               if ch.kind in _TEMPLATE_PARAM_KINDS)


@functools.cache
def _base_specifiers(cursor: cindex.Cursor) -> tuple[cindex.Cursor, ...]:
  return tuple(ch for ch in cursor.get_children()
               if ch.kind == cindex.CursorKind.CXX_BASE_SPECIFIER)


def _resolve_type_to_class_name(t: cindex.Type) -> str | None:
  """The class name of a libclang Type, or None.

  A bare template parameter has an unnamed declaration and kind
  UNEXPOSED. Use the type's spelling for it.
  """
  decl = t.get_declaration()
  name = decl.spelling
  if not name and t.kind == cindex.TypeKind.UNEXPOSED:
    name = t.spelling
  return name or None


def resolve_logical_base(
    cursor: cindex.Cursor,
    targets: set[str],
    templates: dict[str, list[cindex.Cursor]] | None = None,
    args_map: dict[str, cindex.Type] | None = None,
    seen: set | None = None,
) -> str | None:
  """Return the name of the nearest ancestor that is in `targets` or is
  HeapObject, or None if the class does not derive from HeapObject.

  With `targets` empty this tests whether the class derives from
  HeapObject.

  Bases are followed through templates. `args_map` maps the template
  parameters of `cursor` to their arguments, so that a base written as a
  parameter (`: public Super`) can be resolved.
  """
  if seen is None:
    seen = set()
  if templates is None:
    templates = {}
  if args_map is None:
    args_map = {}

  name = cursor.spelling
  sig = (name, frozenset((k, v.spelling) for k, v in args_map.items() if v))
  if sig in seen:
    return None
  seen.add(sig)

  for child in _base_specifiers(cursor):
    bt = child.type
    base_decl = bt.get_declaration()
    base_decl_name = base_decl.spelling
    if not base_decl_name and bt.kind == cindex.TypeKind.UNEXPOSED:
      base_decl_name = bt.spelling

    # The base is a template parameter: continue with its argument.
    if base_decl_name in args_map:
      sub = args_map[base_decl_name]
      if sub is None:
        continue
      sub_name = _resolve_type_to_class_name(sub)
      if sub_name == HEAP_OBJECT_ROOT:
        return HEAP_OBJECT_ROOT
      if sub_name in targets:
        return sub_name
      sub_def = sub.get_declaration().get_definition() or sub.get_declaration()
      if sub_def.kind in _CLASS_LIKE:
        result = resolve_logical_base(sub_def, targets, templates, {}, seen)
        if result is not None:
          return result
      continue

    if base_decl_name == HEAP_OBJECT_ROOT:
      return HEAP_OBJECT_ROOT

    if base_decl_name in targets:
      return base_decl_name

    # Otherwise continue in the base's definition. Take the template
    # arguments from the canonical type, which includes defaulted ones:
    # `PrimitiveArrayBase<ByteArray, uint8_t>` leaves its third parameter,
    # `Super`, at the default FixedArrayBase, and that is its base class.
    canonical = bt.get_canonical()
    nargs = canonical.get_num_template_arguments()
    template_args = [
        canonical.get_template_argument_type(i) for i in range(max(0, nargs))
    ]
    candidates: list[cindex.Cursor] = []
    if nargs > 0:
      candidates.extend(templates.get(base_decl_name, []))
    base_def = base_decl.get_definition() or base_decl
    if base_def.kind in _CLASS_LIKE:
      candidates.append(base_def)
    for cand in candidates:
      params = _template_params(cand)
      sub = dict(zip(params, template_args)) if params and template_args \
            else {}
      result = resolve_logical_base(cand, targets, templates, sub, seen)
      if result is not None:
        return result

  return None


def get_base_name(cursor: cindex.Cursor) -> str | None:
  """Return the name of the first direct base, without namespaces."""
  for child in cursor.get_children():
    if child.kind == cindex.CursorKind.CXX_BASE_SPECIFIER:
      return _strip_ns(child.type.get_declaration().spelling)
  return None
