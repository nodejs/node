# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Assigns instance types to classes and emits the instance type macros.

The solver is a port of src/torque/instance-type-generator.cc. It keeps
Torque's names, control flow and tie-breaking so that both produce the
same values (see metagen.py --check).

Takes the `ClassInfo` list from parse.py, builds and solves the instance
type tree, and emits:

  - `TORQUE_ASSIGNED_INSTANCE_TYPES`: the FIRST_, LAST_ and _TYPE
    constants.
  - `TORQUE_ASSIGNED_INSTANCE_TYPE_LIST`: the _TYPE constants of concrete
    classes.
  - `INSTANCE_TYPE_LIST_{SINGLE,MULTIPLE,RANGE}`: the checker lists. They
    are used to generate the `IsX` predicates (instance-type-checker.h),
    the `InstanceTypeTraits` declarations (instance-type-inl.h) and the
    heap snapshot labels (heap-snapshot-generator.cc).
  - `HEAP_OBJECT_DIAGNOSTIC_DISPATCH_LIST`: the Print and Verify dispatch
    cases for objects-printer.cc and objects-debug.cc (see
    emit_dispatch_macro).
"""

from __future__ import annotations

import dataclasses
import sys

INT_MAX = (1 << 31) - 1
INT_MIN = -(1 << 31)


@dataclasses.dataclass
class InstanceTypeConstraints:
  """Port of Torque's InstanceTypeConstraints (constants.h)."""
  value: int = -1  # @apiExposedInstanceTypeValue(N)
  num_flags_bits: int = -1  # @reserveBitsInInstanceType(N)


@dataclasses.dataclass
class ClassInfo:
  """What the solver needs to know about one class.

  Field names follow Torque's `ClassType` and `InstanceTypeConstraints`.
  Created by parse.py.
  """
  name: str
  base: str | None
  # "file.h:line:col". Used in error messages only (see the comment above
  # _EnumEmission).
  position: str
  is_abstract: bool
  has_same_instance_type_as_parent: bool
  highest_within_parent: bool
  lowest_within_parent: bool
  constraints: InstanceTypeConstraints
  # V8_IT_NO_AUTO_CHECKER: leave this class out of the checker lists.
  no_auto_checker: bool = False
  # Whether the class declares Name##Print and Name##Verify. See
  # emit_dispatch_macro.
  has_printer: bool = False
  has_verifier: bool = False
  # V8_IT_NO_AUTO_DISPATCH: objects-printer.cc and objects-debug.cc
  # dispatch this class by hand.
  no_auto_dispatch: bool = False


@dataclasses.dataclass
class InstanceTypeTree:
  """Port of Torque's InstanceTypeTree."""
  cls: ClassInfo
  children: list["InstanceTypeTree"] = dataclasses.field(default_factory=list)
  start: int = INT_MAX
  end: int = INT_MIN
  value: int = -1
  num_values: int = 0
  num_own_values: int = 0


def build_instance_type_tree(
    classes: list[ClassInfo]) -> InstanceTypeTree | None:
  """Port of BuildInstanceTypeTree. Builds one tree from `classes`.

  If two classes have the same name, the first one is kept, as in Torque.
  """
  by_name: dict[str, InstanceTypeTree] = {}
  for c in classes:
    if c.name in by_name:
      continue
    by_name[c.name] = InstanceTypeTree(cls=c)

  root: InstanceTypeTree | None = None
  for node in by_name.values():
    parent_name = node.cls.base
    parent = by_name.get(parent_name) if parent_name else None
    # A class whose base is not in `classes` is a root.
    if parent is None:
      if root is not None:
        print(
            f"[metagen] two root classes: {root.cls.name} "
            f"({root.cls.position}) and {node.cls.name} "
            f"({node.cls.position}). Every class except the root needs a "
            f"base class in the instance-type tree.",
            file=sys.stderr)
        sys.exit(1)
      root = node
    else:
      parent.children.append(node)
  return root


def propagate_constraints(root: InstanceTypeTree) -> None:
  """Port of PropagateInstanceTypeConstraints.

  Merges the ranges of the children into `root`, then applies the
  constraints of `root` itself.
  """
  for child in root.children:
    propagate_constraints(child)
    if child.start < root.start:
      root.start = child.start
    if child.end > root.end:
      root.end = child.end
    root.num_values += child.num_values

  constraints = root.cls.constraints
  if not root.cls.is_abstract and not root.cls.has_same_instance_type_as_parent:
    root.num_own_values = 1
  root.num_values += root.num_own_values

  if constraints.num_flags_bits != -1:
    # Subclasses of a class with flag bits get no values of their own.
    root.children.clear()
    root.num_values = 1 << constraints.num_flags_bits
    root.num_own_values = root.num_values
    root.start = 0
    root.end = root.num_values - 1

  if constraints.value != -1:
    if root.num_own_values != 1:
      print(
          f"[metagen] explicit instance-type value on "
          f"abstract class {root.cls.name}",
          file=sys.stderr)
      sys.exit(1)
    root.value = constraints.value
    if constraints.value < root.start:
      root.start = constraints.value
    if constraints.value > root.end:
      root.end = constraints.value


def _select_own_values(root: InstanceTypeTree, start_value: int) -> int:
  """Port of SelectOwnValues."""
  if root.value == -1:
    root.value = start_value
  elif root.value < start_value:
    print(
        f"[metagen] {root.cls.position}: {root.cls.name}: cannot assign "
        f"instance type {root.value}, the next free value is {start_value}.",
        file=sys.stderr)
    sys.exit(1)
  return root.value + root.num_own_values


def _unconstrained_sort_key(node: InstanceTypeTree) -> tuple:
  """Port of CompareUnconstrainedTypes.

  Sorts by descending num_values, then by ascending name.
  """
  return (-node.num_values, node.cls.name)


def solve_constraints(
    root: InstanceTypeTree,
    start_value: int,
    destination: list[InstanceTypeTree],
) -> int:
  """Port of SolveInstanceTypeConstraints."""
  if root.start < start_value:
    print(
        f"[metagen] {root.cls.position}: {root.cls.name}: cannot assign "
        f"instance type {root.start}, the next free value is {start_value}.",
        file=sys.stderr)
    sys.exit(1)

  # Split the children into four groups, as Torque does.
  lowest_child: InstanceTypeTree | None = None
  highest_child: InstanceTypeTree | None = None
  # Torque keeps these in a std::multimap keyed by start, which preserves
  # insertion order among equal keys. The stable sort below does the same.
  constrained_children: list[InstanceTypeTree] = []
  unconstrained_children: list[InstanceTypeTree] = []

  for child in root.children:
    if child.cls.highest_within_parent:
      if highest_child is not None:
        print(
            f"[metagen] two highest children of "
            f"{root.cls.name}: {highest_child.cls.name}, "
            f"{child.cls.name}",
            file=sys.stderr)
        sys.exit(1)
      if child.cls.lowest_within_parent:
        print(
            f"[metagen] class both highest and lowest: "
            f"{child.cls.name}",
            file=sys.stderr)
        sys.exit(1)
      highest_child = child
    elif child.cls.lowest_within_parent:
      if lowest_child is not None:
        print(
            f"[metagen] two lowest children of "
            f"{root.cls.name}: {lowest_child.cls.name}, "
            f"{child.cls.name}",
            file=sys.stderr)
        sys.exit(1)
      lowest_child = child
    elif child.start > child.end:
      unconstrained_children.append(child)
    else:
      constrained_children.append(child)
  root.children = []

  constrained_children.sort(key=lambda n: n.start)
  unconstrained_children.sort(key=_unconstrained_sort_key)

  own_type_pending = root.num_own_values > 0

  if lowest_child is not None:
    start_value = solve_constraints(lowest_child, start_value, root.children)

  for constrained in constrained_children:
    # Place the own value before the constrained child if it fits.
    if own_type_pending:
      fits_before = ((root.value != -1 and root.value < constrained.start) or
                     (root.value == -1 and
                      start_value + root.num_own_values <= constrained.start))
      if fits_before:
        start_value = _select_own_values(root, start_value)
        own_type_pending = False

    # Place the unconstrained children that fit, largest first.
    remaining: list[InstanceTypeTree] = []
    for uc in unconstrained_children:
      if uc.num_values + start_value <= constrained.start:
        start_value = solve_constraints(uc, start_value, root.children)
      else:
        remaining.append(uc)
    unconstrained_children = remaining

    start_value = solve_constraints(constrained, start_value, root.children)

  if own_type_pending:
    start_value = _select_own_values(root, start_value)
    own_type_pending = False

  for uc in unconstrained_children:
    start_value = solve_constraints(uc, start_value, root.children)

  if highest_child is not None:
    start_value = solve_constraints(highest_child, start_value, root.children)

  root.end = start_value - 1
  root.start = start_value if not root.children else root.children[0].start
  if root.value != -1 and root.value < root.start:
    root.start = root.value
  root.num_values = root.end - root.start + 1

  if root.num_values > 0:
    destination.append(root)
  return start_value


def assign_instance_types(classes: list[ClassInfo]) -> InstanceTypeTree | None:
  """Port of AssignInstanceTypes. Returns the solved tree."""
  root = build_instance_type_tree(classes)
  if root is None:
    return None
  propagate_constraints(root)
  destination: list[InstanceTypeTree] = []
  solve_constraints(root, 0, destination)
  return destination[0] if destination else None


# Output. Ports PrintInstanceTypes and GenerateInstanceTypes.


def capify_with_underscores(s: str) -> str:
  """Port of src/torque/utils.cc CapifyStringWithUnderscores."""
  result: list[str] = []
  js_position = s.find("JS")
  previous_was_lower_or_digit = False
  for index, current in enumerate(s):
    if ((previous_was_lower_or_digit and current.isupper()) or
        (js_position != -1 and index == js_position + 2)):
      result.append("_")
    if current in (".", "-"):
      result.append("_")
      previous_was_lower_or_digit = False
      continue
    result.append(current.upper())
    previous_was_lower_or_digit = current.islower() or current.isdigit()
  return "".join(result)


# Unlike Torque's, the output has no source position comments. Almost
# every file includes instance-types.h, and with positions in it, moving a
# line in any parsed header would rebuild all of them.


@dataclasses.dataclass
class _EnumEmission:
  assigned_types: str = ""  # TORQUE_ASSIGNED_INSTANCE_TYPES body
  values_list: str = ""  # TORQUE_ASSIGNED_INSTANCE_TYPE_LIST body


def _emit_enum_walk(
    root: InstanceTypeTree,
    indent: str,
    out: _EnumEmission,
) -> None:
  type_name = capify_with_underscores(root.cls.name) + "_TYPE"
  inner_indent = indent

  # Every class gets FIRST_ and LAST_ constants, also one with a single
  # value. Torque-generated code uses them for every class (see
  # GetClassInstanceTypeRange), so the choice between an equality check and
  # a range check is made from these values when the C++ is compiled.
  out.assigned_types += f"{indent}V(FIRST_{type_name}, {root.start}) \\\n"
  if root.num_values > 1:
    inner_indent += "  "
  if root.num_own_values == 1:
    out.assigned_types += f"{inner_indent}V({type_name}, {root.value}) \\\n"
    out.values_list += f"  V({type_name}) \\\n"

  for child in root.children:
    _emit_enum_walk(child, inner_indent, out)

  # Classes with flag bits (num_own_values > 1) get no LAST_ constant.
  if root.num_own_values <= 1:
    out.assigned_types += f"{indent}V(LAST_{type_name}, {root.end}) \\\n"


def emit_enum_macros(root: InstanceTypeTree | None) -> str:
  """Emit TORQUE_ASSIGNED_INSTANCE_TYPES and
  TORQUE_ASSIGNED_INSTANCE_TYPE_LIST."""
  e = _EnumEmission()
  if root is not None:
    _emit_enum_walk(root, "  ", e)

  lines: list[str] = []
  lines.append("// Instance types for all classes except for those that use "
               "InstanceType as flags.")
  lines.append("#define TORQUE_ASSIGNED_INSTANCE_TYPES(V) \\")
  lines.append(e.assigned_types.rstrip("\n"))
  lines.append("")

  lines.append("// Instance types for all classes except for those that use")
  lines.append("// InstanceType as flags.")
  lines.append("#define TORQUE_ASSIGNED_INSTANCE_TYPE_LIST(V) \\")
  lines.append(e.values_list.rstrip("\n"))
  lines.append("")
  return "\n".join(lines) + "\n"


# The checker lists. A class is listed by its `num_own_values` and
# `num_values`:
#   - num_own_values == 1 and num_values == 1: SINGLE
#   - num_own_values == 1 and num_values > 1: MULTIPLE
#   - num_values > 1: also RANGE, except for the root


@dataclasses.dataclass
class _CheckerLists:
  single: str = ""
  multiple: str = ""
  range_: str = ""


def _emit_checker_lists_walk(
    root: InstanceTypeTree,
    out: _CheckerLists,
    is_root: bool = False,
) -> None:
  type_name = capify_with_underscores(root.cls.name) + "_TYPE"

  if root.num_own_values == 1 and not root.cls.no_auto_checker:
    line = f"  V({root.cls.name}, {type_name}) \\\n"
    if root.num_values == 1:
      out.single += line
    else:
      out.multiple += line

  for child in root.children:
    _emit_checker_lists_walk(child, out)

  if root.num_values > 1 and not root.cls.no_auto_checker:
    # Torque skips the class without a superclass, which is the root.
    if not is_root:
      out.range_ += (f"  V({root.cls.name}, FIRST_{type_name}, "
                     f"LAST_{type_name}) \\\n")


def emit_checker_lists(root: InstanceTypeTree | None) -> str:
  """Emit INSTANCE_TYPE_LIST_{SINGLE,MULTIPLE,RANGE}."""
  e = _CheckerLists()
  if root is not None:
    _emit_checker_lists_walk(root, e, is_root=True)

  lines: list[str] = []

  def block(label_comment: list[str], macro: str, body: str) -> None:
    for lc in label_comment:
      lines.append(lc)
    lines.append(f"#define {macro}(V) \\")
    lines.append(body.rstrip("\n"))
    lines.append("")

  block([
      "// Pairs of (ClassName, INSTANCE_TYPE) for classes whose instance",
      "// type is unique to them (no subclasses share it)."
  ], "INSTANCE_TYPE_LIST_SINGLE", e.single)
  block([
      "// Pairs of (ClassName, INSTANCE_TYPE) for classes that have their",
      "// own instance type and whose subclasses share that instance type",
      "// (e.g. JSObject owns JS_OBJECT_TYPE; concrete leaves with the",
      "// same IT are entered via INSTANCE_TYPE_LIST_SINGLE)."
  ], "INSTANCE_TYPE_LIST_MULTIPLE", e.multiple)
  block([
      "// Triples of (ClassName, FIRST_TYPE, LAST_TYPE) for classes that",
      "// span a contiguous range of instance types (typically abstract",
      "// intermediates whose concrete subclasses get their own ITs)."
  ], "INSTANCE_TYPE_LIST_RANGE", e.range_)

  return "\n".join(lines) + "\n"


def _emit_dispatch_walk(root: InstanceTypeTree, out: list[str]) -> None:
  if (root.num_own_values == 1 and root.cls.has_printer and
      root.cls.has_verifier and not root.cls.no_auto_dispatch):
    type_name = capify_with_underscores(root.cls.name) + "_TYPE"
    out.append(f"  V({root.cls.name}, {type_name}) \\\n")
  for child in root.children:
    _emit_dispatch_walk(child, out)


def emit_dispatch_macro(root: InstanceTypeTree | None) -> str:
  """Emit HEAP_OBJECT_DIAGNOSTIC_DISPATCH_LIST: pairs of
  (ClassName, INSTANCE_TYPE) for the switches in
  HeapObject::HeapObjectPrint (objects-printer.cc) and
  HeapObject::HeapObjectVerify (objects-debug.cc).

  A class is listed if it has its own instance type value and declares
  both Name##Print and Name##Verify (usually through DECL_PRINTER and
  DECL_VERIFIER). Classes with V8_IT_NO_AUTO_DISPATCH are left out: the
  switches have hand-written cases for them, and a generated entry would
  duplicate the case label.
  """
  entries: list[str] = []
  if root is not None:
    _emit_dispatch_walk(root, entries)

  lines: list[str] = []
  lines.append("// Pairs of (ClassName, INSTANCE_TYPE) for the HeapObject")
  lines.append("// diagnostic dispatch: the switches in "
               "HeapObject::HeapObjectPrint")
  lines.append("// (objects-printer.cc) and HeapObject::HeapObjectVerify")
  lines.append("// (objects-debug.cc). Included iff the class has its own")
  lines.append("// instance-type value, declares both Name##Print and")
  lines.append("// Name##Verify, and does not carry V8_IT_NO_AUTO_DISPATCH")
  lines.append("// (hand-written dispatch cases).")
  lines.append("#define HEAP_OBJECT_DIAGNOSTIC_DISPATCH_LIST(V) \\")
  lines.append("".join(entries).rstrip("\n"))
  lines.append("")
  return "\n".join(lines) + "\n"
