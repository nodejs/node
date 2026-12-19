# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Extracts object layouts from the parsed translation unit.

Takes the ParsedTU from parse.parse_driver and returns a
layout_ir.ClassLayout for each heap object class (see
represents_heap_object_type).

The fields of a class are all data members at offsets in
[sizeof(base), sizeof(class)), where base is the nearest ancestor that
has a layout. This includes the members of template bases in between,
such as TaggedArrayBase. Heap objects use single, non-virtual
inheritance, so a member has the same offset in its declaring class and
in a derived class. ClassLayout checks this: fields must be contiguous.

Any problem raises LayoutError and metagen exits without output:
an unknown member type, a missing offset, a malformed annotation, or
more than one flexible tail.
"""

from __future__ import annotations

import re

import clang.cindex as cindex

from metagen import cursors
from metagen.layout_ir import (ANNOTATION_PREFIX, Annotation, BitFieldEntry,
                               ClassLayout, Config, Field, LayoutError, CppType,
                               StorageType, Tail, TaggedType,
                               canonical_tagged_type_order, named_type,
                               union_type)

# Class templates allowed as wrapper arguments. The layout records the
# template and its argument, and the consumer maps them to a type of its
# own. Keep in sync with kClassTemplateNames in
# src/torque/layout-loader.cc.
_CLASS_TEMPLATE_ARGUMENTS = frozenset({"CppGCManaged"})

_SUPPORTED_TYPES_HINT = ("Supported types are handled in _storage_type_of in "
                         "tools/metagen/layout_extract.py.")

# Annotation arguments are not parsed here; Torque parses them.
_TQ_PAYLOAD_RE = re.compile(r"^(V8_TQ_[A-Za-z0-9_]+)(?:\((.*)\))?$")

_SIGNED_KINDS = frozenset({
    cindex.TypeKind.CHAR_S,
    cindex.TypeKind.SCHAR,
    cindex.TypeKind.SHORT,
    cindex.TypeKind.INT,
    cindex.TypeKind.LONG,
    cindex.TypeKind.LONGLONG,
})
_UNSIGNED_KINDS = frozenset({
    cindex.TypeKind.CHAR_U,
    cindex.TypeKind.UCHAR,
    cindex.TypeKind.USHORT,
    cindex.TypeKind.UINT,
    cindex.TypeKind.ULONG,
    cindex.TypeKind.ULONGLONG,
})

# Preserve pointer-width aliases because their canonical types are ABI-specific.
_POINTER_WIDTH_ALIASES = frozenset(
    {"intptr_t", "uintptr_t", "size_t", "ptrdiff_t", "Address"})

# C++ classes and structs that are stored as struct fields. Other classes
# are rejected, so that an unknown member wrapper is an error.
_STRUCT_TYPES = frozenset({
    "v8::internal::CoverageInfoSlot",
    "v8::internal::DescriptorArray::Entry",
    "v8::internal::DoubleStringCache::Entry",
    "v8::internal::JSIteratorHelperSimple::IteratorRecord",
    "v8::internal::JSValidIteratorWrapper::IteratorRecord",
    "v8::internal::ScopeInfo::PositionInfo",
    "v8::internal::WasmCodePointer",
})

_POINTER_TAG_TYPES = frozenset({
    "v8::internal::ExternalPointerTag",
    "v8::internal::TrustedPointerTag",
})

# Tagged types that are not heap object classes.
_TAGGED_ATOMS = frozenset({"Smi", "TaggedIndex"})

# Templates whose aliases are extracted as tagged types.
_TAGGED_TEMPLATES = frozenset({
    "v8::internal::Union",
    "v8::internal::Weak",
    "v8::internal::ReadOnly",
})


def _parse_annotations(payloads, where: str) -> tuple[Annotation, ...]:
  """The V8_TQ_ annotations among `payloads`, split into name and argument.

  Raises unless an annotation has the form V8_TQ_<name> or
  V8_TQ_<name>(arg). The names are not checked here; Torque does that.
  """
  out = []
  for payload in payloads:
    if not payload.startswith(ANNOTATION_PREFIX):
      continue
    m = _TQ_PAYLOAD_RE.match(payload)
    if m is None:
      raise LayoutError(f"{where}: malformed annotation {payload!r}")
    out.append(Annotation(name=m.group(1), arg=m.group(2)))
  names = [a.name for a in out]
  dupes = sorted({n for n in names if names.count(n) > 1})
  if dupes:
    raise LayoutError(f"{where}: repeated annotation(s) {', '.join(dupes)}")
  return tuple(sorted(out, key=lambda a: (a.name, a.arg or "")))


def _alias_annotations(cursor: cindex.Cursor) -> list[str]:
  """The annotations on the class itself.

  Class annotations such as V8_TQ_TAIL_LENGTH expand to
  `using ... = void` aliases, so only alias members are read.
  cursors.class_annotations would also return the annotations on data
  members.
  """
  out: list[str] = []
  for child in cursor.get_children():
    if child.kind != cindex.CursorKind.TYPE_ALIAS_DECL:
      continue
    for grandchild in child.get_children():
      if grandchild.kind == cindex.CursorKind.ANNOTATE_ATTR:
        out.append(grandchild.spelling)
  return out


def _where(cursor: cindex.Cursor) -> str:
  loc = cursor.location
  if loc.file is None:
    return "<unknown>"
  return f"{loc.file.name}:{loc.line}"


def _decl_of(t: cindex.Type):
  decl = t.get_declaration()
  return decl if decl.spelling else None


def _bit_field_group_base(decl: cindex.Cursor) -> cindex.Type | None:
  """The BitFieldGroup specialization `decl` derives from, if any."""
  for child in decl.get_children():
    if child.kind != cindex.CursorKind.CXX_BASE_SPECIFIER:
      continue
    base = child.type.get_canonical()
    base_decl = _decl_of(base)
    if base_decl is not None and base_decl.spelling == "BitFieldGroup":
      return base
  return None


def _cpp_class_scoped_name(decl: cindex.Cursor) -> str:
  """The C++ name of `decl`, qualified by its enclosing classes."""
  parts = []
  while decl is not None and decl.kind in (cindex.CursorKind.CLASS_DECL,
                                           cindex.CursorKind.STRUCT_DECL,
                                           cindex.CursorKind.CLASS_TEMPLATE,
                                           cindex.CursorKind.ENUM_DECL):
    parts.append(decl.spelling)
    decl = decl.semantic_parent
  return "::".join(reversed(parts))


def _template_args(t: cindex.Type) -> list[cindex.Type]:
  """The type template arguments of a specialization.

  Read from the type as written if possible, so that aliases like
  MaybeObject are kept, and from the canonical type otherwise.
  """
  n = t.get_num_template_arguments()
  if n <= 0:
    t = t.get_canonical()
    n = t.get_num_template_arguments()
  if n <= 0:
    return []
  args = []
  for i in range(n):
    arg = t.get_template_argument_type(i)
    # Non-type arguments have an invalid type. Skip them.
    if arg.kind != cindex.TypeKind.INVALID:
      args.append(arg)
  return args


def _pointer_tag_names(field: cindex.Cursor) -> list[str]:
  """The pointer tag constants that the field's declaration refers to,
  e.g. kFooTrustedPointerTag or a TagRange constant.

  A reference can be nested in an implicit conversion, so all descendants
  are searched. Other references, such as array extents, are filtered out
  by their type.
  """
  out = []
  for child in field.walk_preorder():
    if child.kind != cindex.CursorKind.DECL_REF_EXPR:
      continue
    ref = child.referenced
    if ref is None:
      continue
    if ref.kind == cindex.CursorKind.ENUM_CONSTANT_DECL:
      parent = ref.semantic_parent
      if (parent is not None and
          cursors.qualified_name(parent) in _POINTER_TAG_TYPES):
        out.append(ref.spelling)
    elif ref.kind == cindex.CursorKind.VAR_DECL:
      tag_type = ref.type.get_canonical()
      type_decl = tag_type.get_declaration()
      if (cursors.qualified_name(type_decl) == "v8::internal::TagRange" and
          tag_type.get_num_template_arguments() == 1 and cursors.qualified_name(
              tag_type.get_template_argument_type(0).get_declaration())
          in _POINTER_TAG_TYPES):
        out.append(ref.spelling)
  # Conversions can refer to the same tag more than once.
  return list(dict.fromkeys(out))


def _payload_type(t: cindex.Type) -> CppType:
  """The single argument of an allowed class template. It is a plain C++
  type, not a heap object, and has no layout."""
  args = _template_args(t.get_canonical())
  if len(args) != 1:
    raise LayoutError(f"class template {t.spelling!r} without one argument")
  parts = args[0].get_canonical().spelling.split("::")
  return named_type(parts[-1], namespaces=tuple(parts[:-1]))


def _cpp_type_of(t: cindex.Type) -> CppType:
  """The CppType of a wrapper's type argument.

  Aliases keep their name, e.g. MaybeObject. Union and UnionOf are
  flattened, as in C++, where union.h forbids nested unions. Weak<T> stays
  a template.
  """
  decl = _decl_of(t)
  if decl is None:
    raise LayoutError(f"cannot resolve type {t.spelling!r}")
  name = decl.spelling

  if decl.kind in (cindex.CursorKind.TYPEDEF_DECL,
                   cindex.CursorKind.TYPE_ALIAS_DECL):
    # Keep the name of a namespace-scope alias like MaybeObject. Expand an
    # alias declared in a class (SharedFunctionInfo::NameOrScopeInfoT),
    # since its name means nothing outside of the class.
    parent = decl.semantic_parent
    if parent is not None and parent.kind in (cindex.CursorKind.CLASS_DECL,
                                              cindex.CursorKind.STRUCT_DECL,
                                              cindex.CursorKind.CLASS_TEMPLATE):
      return _cpp_type_of(t.get_canonical())
    return named_type(name)

  if name in ("Union", "UnionOf"):
    # An alias template like MaybeWeak<T> has fewer arguments than the
    # Union it stands for. The canonical type has all of them.
    args = _template_args(t)
    if len(args) < 2:
      args = _template_args(t.get_canonical())
    # A member as written can itself be a union, as in
    # UnionOf<Smi, MaybeWeak<Map>>. Flatten it and drop duplicates, as
    # UnionOf does.
    members = []
    for a in args:
      member = _cpp_type_of(a)
      splice = member.members if member.kind == "union" else (member,)
      members.extend(m for m in splice if m not in members)
    if len(members) < 2:
      raise LayoutError(f"union type {t.spelling!r} with < 2 members")
    return union_type(*members)

  if name == "Weak":
    args = _template_args(t)
    if len(args) != 1:
      raise LayoutError(f"Weak type {t.spelling!r} without one argument")
    return named_type("Weak", _cpp_type_of(args[0]))

  if decl.kind in (cindex.CursorKind.CLASS_DECL, cindex.CursorKind.STRUCT_DECL,
                   cindex.CursorKind.CLASS_TEMPLATE):
    if t.get_canonical().get_num_template_arguments() > 0:
      if name not in _CLASS_TEMPLATE_ARGUMENTS:
        raise LayoutError(f"unsupported class template argument "
                          f"{t.spelling!r}. Add {name} to "
                          f"_CLASS_TEMPLATE_ARGUMENTS in "
                          f"tools/metagen/layout_extract.py and to "
                          f"kClassTemplateNames in "
                          f"src/torque/layout-loader.cc.")
      return named_type(name, _payload_type(t))
    return named_type(name)

  if decl.kind == cindex.CursorKind.ENUM_DECL:
    return named_type(name)

  raise LayoutError(f"unsupported type argument {t.spelling!r} ({decl.kind})")


class _Extractor:

  def __init__(self, parsed, v8_root: str):
    self.parsed = parsed
    self.v8_root = v8_root
    self._layouts: dict[str, ClassLayout] = {}

  def _position(self, cursor: cindex.Cursor) -> str:
    pos = cursors.position(cursor, self.v8_root)
    if pos is None:
      raise LayoutError(f"{cursor.spelling}: declaration without a location")
    return pos

  def _pointer_width_alias(self, t: cindex.Type) -> str | None:
    """The pointer-width alias that an integer member is declared with,
    or None.

    The outermost alias is returned: Address, not the uintptr_t it
    stands for. The size cannot be used to detect these types, since on a
    32-bit target it is that of uint32_t.
    """
    while True:
      decl = _decl_of(t)
      if decl is None or decl.kind not in (cindex.CursorKind.TYPEDEF_DECL,
                                           cindex.CursorKind.TYPE_ALIAS_DECL):
        return None
      if decl.spelling in _POINTER_WIDTH_ALIASES:
        return decl.spelling
      t = decl.underlying_typedef_type

  def _cpp_int_type_of(self, t: cindex.Type) -> CppType:
    """The CppType of an integer type.

    Pointer-width aliases keep their name: uintptr_t stays uintptr_t on
    a 32-bit target. Other integers get the <cstdint> name for their size
    and signedness: unsigned long becomes uint32_t or uint64_t.
    """
    alias = self._pointer_width_alias(t)
    if alias is not None:
      return named_type(alias)
    canonical = t.get_canonical()
    is_signed = canonical.kind in _SIGNED_KINDS
    return named_type(f"{'' if is_signed else 'u'}int"
                      f"{canonical.get_size() * 8}_t")

  def _bitfield_storage(self,
                        field: cindex.Cursor,
                        name: str,
                        group: cindex.Cursor,
                        base: cindex.Type,
                        smi: bool = False) -> StorageType:
    """Read direct base::BitField aliases in declaration order.

    Smi storage uses a tagged slot instead of the group's integer width.
    """
    bits = []
    for alias in group.get_children():
      if alias.kind != cindex.CursorKind.TYPE_ALIAS_DECL:
        continue
      bit = alias.underlying_typedef_type.get_canonical()
      decl = _decl_of(bit)
      if decl is None or decl.spelling != "BitField":
        raise LayoutError(f"{_where(field)}: {group.spelling}::"
                          f"{alias.spelling} is not a base::BitField "
                          f"({bit.spelling}); a BitFieldGroup may only "
                          f"contain base::BitField aliases")
      bits.append(
          BitFieldEntry(
              cpp_name=alias.spelling,
              type=self._bit_field_type(decl.get_template_argument_type(0)),
              offset=decl.get_template_argument_value(1),
              num_bits=decl.get_template_argument_value(2)))
    if not bits:
      raise LayoutError(f"{_where(field)}: bit field group "
                        f"{group.spelling!r} declares no bit fields")
    if smi:
      return StorageType(kind="smi_bitfield", name=name, bits=tuple(bits))
    return StorageType(
        kind="bitfield",
        name=name,
        width=base.get_template_argument_type(1).get_size(),
        bits=tuple(bits))

  def _bit_field_type(self, t: cindex.Type) -> str:
    """The C++ name of a bit field's value type.

    For a base::StrongAlias such as SharedFlag this is the underlying
    type, which is what Torque declares the field as.
    """
    canonical = t.get_canonical()
    if canonical.kind == cindex.TypeKind.BOOL:
      return "bool"
    if canonical.kind == cindex.TypeKind.ENUM:
      decl = canonical.get_declaration()
      return _cpp_class_scoped_name(decl)
    if canonical.kind == cindex.TypeKind.RECORD:
      decl = _decl_of(canonical)
      if decl is not None and decl.spelling == "StrongAlias":
        args = _template_args(canonical)
        if len(args) == 2:
          return self._bit_field_type(args[1])
      raise LayoutError(f"unsupported bit field type {t.spelling!r}; only "
                        f"bool, enums, integers and base::StrongAlias of "
                        f"those are supported")
    return self._cpp_int_type_of(t).name

  def _is_trusted_space_scheme(self, field: cindex.Cursor,
                               scheme: cindex.Type) -> bool:
    """Whether a TaggedMember uses the trusted space compression scheme,
    which makes it a protected pointer.

    With the sandbox the scheme is an alias for
    V8HeapCompressionSchemeImpl<TrustedCage>. Without it, it is a struct
    of its own. Returns False for V8HeapCompressionSchemeImpl<MainCage> and
    raises for any other scheme.
    """
    canonical = scheme.get_canonical()
    decl = _decl_of(canonical)
    if decl is None:
      raise LayoutError(f"{_where(field)}: cannot resolve compression "
                        f"scheme {scheme.spelling!r}")
    if decl.spelling == "TrustedSpaceCompressionScheme":
      return True
    if decl.spelling == "V8HeapCompressionSchemeImpl":
      cages = _template_args(canonical)
      cage = _decl_of(cages[0]) if cages else None
      if cage is None:
        raise LayoutError(f"{_where(field)}: V8HeapCompressionSchemeImpl "
                          f"without a cage argument")
      if cage.spelling in ("TrustedCage", "MainCage"):
        return cage.spelling == "TrustedCage"
      raise LayoutError(f"{_where(field)}: unsupported compression cage "
                        f"{cage.spelling!r}")
    raise LayoutError(f"{_where(field)}: unsupported compression scheme "
                      f"{decl.spelling!r}")

  def _member_tags(self, field: cindex.Cursor,
                   elem_type: cindex.Type) -> list[str]:
    """The pointer tag constants of a member.

    The field's declaration usually refers to them. If the member type is
    an alias such as CodePointerMember, the alias declaration does.
    """
    tags = _pointer_tag_names(field)
    if not tags:
      alias = _decl_of(elem_type)
      if alias is not None and alias.kind in (
          cindex.CursorKind.TYPEDEF_DECL, cindex.CursorKind.TYPE_ALIAS_DECL):
        tags = _pointer_tag_names(alias)
    return tags

  def _unaligned_arg_type(self, field: cindex.Cursor,
                          arg: cindex.Type) -> CppType:
    """The C++ type of an UnalignedValueMember's argument: a float, an
    integer, or a named struct."""
    canonical = arg.get_canonical()
    if canonical.kind == cindex.TypeKind.DOUBLE:
      return named_type("double")
    if canonical.kind == cindex.TypeKind.FLOAT:
      return named_type("float")
    if canonical.kind in _SIGNED_KINDS or canonical.kind in _UNSIGNED_KINDS:
      return self._cpp_int_type_of(arg)
    decl = _decl_of(canonical)
    if decl is not None and decl.kind in (cindex.CursorKind.CLASS_DECL,
                                          cindex.CursorKind.STRUCT_DECL):
      return named_type(decl.spelling)
    raise LayoutError(f"{_where(field)}: unsupported "
                      f"UnalignedValueMember<{arg.spelling}>")

  def _storage_type_of(self, field: cindex.Cursor,
                       elem_type: cindex.Type) -> StorageType:
    """The storage of one member. For an array member, `elem_type` is the
    element type."""
    canonical = elem_type.get_canonical()
    decl = _decl_of(canonical)

    # A TrustedPointerHandle member is the object's own pointer table
    # entry. It is stored like a TrustedPointerMember but has no pointee
    # type and no tag.
    handle_alias = self.parsed.aliases.get("TrustedPointerHandle")
    if handle_alias is None:
      raise LayoutError(
          f"{_where(field)}: missing TrustedPointerHandle declaration; "
          "update trusted-pointer storage classification")
    written = _decl_of(elem_type)
    if written == handle_alias:
      return StorageType(kind="trusted_pointer")

    if decl is not None:
      base = _bit_field_group_base(decl)
      if base is not None:
        return self._bitfield_storage(field, _cpp_class_scoped_name(decl), decl,
                                      base)

    if decl is not None and decl.kind in (cindex.CursorKind.CLASS_DECL,
                                          cindex.CursorKind.STRUCT_DECL):
      name = decl.spelling
      if name == "atomic":
        # std::atomic<T> is laid out like T. Read the argument as written
        # if possible, so that TrustedPointerHandle is recognized above.
        args = _template_args(elem_type) or _template_args(canonical)
        if len(args) != 1:
          raise LayoutError(f"{_where(field)}: atomic member without one "
                            f"type argument ({elem_type.spelling})")
        return self._storage_type_of(field, args[0])
      if name == "TaggedMember":
        # The type as written usually omits the compression scheme
        # argument. The canonical type has both, but the type as written
        # keeps aliases in the first one.
        sugared = _template_args(elem_type)
        args = sugared if len(sugared) == 2 else _template_args(canonical)
        if len(args) != 2:
          raise LayoutError(f"{_where(field)}: TaggedMember with "
                            f"{len(args)} type arguments")
        value_arg = sugared[0] if sugared else args[0]
        arg_type = _cpp_type_of(value_arg)
        if self._is_trusted_space_scheme(field, args[1]):
          return StorageType(kind="protected_tagged", arg=arg_type)
        return StorageType(kind="tagged", arg=arg_type)
      if name == "SmiBitFieldMember":
        args = _template_args(elem_type) or _template_args(canonical)
        group = _decl_of(args[0].get_canonical()) if args else None
        base = _bit_field_group_base(group) if group is not None else None
        if base is None:
          raise LayoutError(f"{_where(field)}: SmiBitFieldMember argument "
                            f"is not a BitFieldGroup")
        return self._bitfield_storage(
            field, _cpp_class_scoped_name(group), group, base, smi=True)
      if name == "TrustedPointerMember":
        args = _template_args(elem_type) or _template_args(canonical)
        if not args:
          raise LayoutError(
              f"{_where(field)}: TrustedPointerMember without arguments")
        pointee = _cpp_type_of(args[0])
        tags = self._member_tags(field, elem_type)
        if len(tags) != 1:
          raise LayoutError(
              f"{_where(field)}: expected exactly one tag reference on "
              f"TrustedPointerMember, found {tags}")
        return StorageType(kind="trusted_pointer", arg=pointee, tag=tags[0])
      if name == "ExternalPointerMember":
        tags = self._member_tags(field, elem_type)
        if len(tags) != 1:
          raise LayoutError(
              f"{_where(field)}: expected exactly one tag reference on "
              f"{name}, found {tags}")
        return StorageType(kind="external_pointer", tag=tags[0])
      if name == "CppHeapPointerMember":
        # The member has no tag. Callers pass one, since
        # cpp_heap_wrappable slots share the embedder's tag ranges.
        return StorageType(kind="cpp_heap_pointer")
      if name == "JSDispatchHandleMember":
        return StorageType(kind="js_dispatch_handle")
      if name == "UnalignedDoubleMember":
        return StorageType(kind="unaligned", arg=named_type("double"))
      if name == "UnalignedValueMember":
        args = _template_args(elem_type) or _template_args(canonical)
        if not args:
          raise LayoutError(
              f"{_where(field)}: UnalignedValueMember without arguments")
        return StorageType(
            kind="unaligned", arg=self._unaligned_arg_type(field, args[0]))
      if cursors.qualified_name(decl) not in _STRUCT_TYPES:
        raise LayoutError(f"{_where(field)}: unsupported member class "
                          f"{cursors.qualified_name(decl)!r} "
                          f"({elem_type.spelling}). {_SUPPORTED_TYPES_HINT}")
      # A struct member, e.g. CoverageInfoSlot. The consumer maps the C++
      # struct name to its own struct type.
      return StorageType(kind="struct", name=name, width=canonical.get_size())

    if canonical.kind == cindex.TypeKind.ENUM:
      enum_decl = canonical.get_declaration()
      underlying = enum_decl.enum_type.get_canonical()
      width = underlying.get_size()
      return StorageType(
          kind="enum",
          name=enum_decl.spelling,
          width=width,
          is_signed=underlying.kind in _SIGNED_KINDS)

    if canonical.kind == cindex.TypeKind.BOOL:
      return StorageType(kind="bool")

    if canonical.kind in _SIGNED_KINDS or canonical.kind in _UNSIGNED_KINDS:
      width = canonical.get_size()
      is_signed = canonical.kind in _SIGNED_KINDS
      return StorageType(
          kind="int",
          width=width,
          is_signed=is_signed,
          pointer_width_alias=self._pointer_width_alias(elem_type))

    raise LayoutError(
        f"{_where(field)}: unsupported member type {elem_type.spelling!r}. "
        f"{_SUPPORTED_TYPES_HINT}")

  def _member_annotations(self, cursor: cindex.Cursor) -> tuple:
    """The V8_TQ_ annotations written on a data member."""
    return _parse_annotations(
        (child.spelling
         for child in cursor.get_children()
         if child.kind == cindex.CursorKind.ANNOTATE_ATTR), _where(cursor))

  def _make_field(self, field: cindex.Cursor, offset: int) -> Field:
    t = field.type
    extent = None
    if t.kind == cindex.TypeKind.CONSTANTARRAY:
      extent = t.get_array_size()
      if extent == 0:
        raise LayoutError(
            f"{_where(field)}: {field.spelling}: zero-length array member "
            f"outside a flexible tail")
      elem_type = t.get_array_element_type()
    else:
      elem_type = t
    size = t.get_size()
    if size <= 0:
      raise LayoutError(f"{_where(field)}: {field.spelling}: no size")
    return Field(
        cpp_name=field.spelling,
        cpp_type=elem_type.spelling,
        position=self._position(field),
        offset=offset,
        size=size,
        storage=self._storage_type_of(field, elem_type),
        array_extent=extent,
        annotations=self._member_annotations(field))

  def _make_zero_field(self, field: cindex.Cursor, offset: int) -> Field:
    """A zero-length array member below sizeof, recorded with size 0."""
    return Field(
        cpp_name=field.spelling,
        cpp_type=field.type.get_array_element_type().spelling,
        position=self._position(field),
        offset=offset,
        size=0,
        storage=self._storage_type_of(field,
                                      field.type.get_array_element_type()),
        annotations=self._member_annotations(field))

  def _make_tail(self, field: cindex.Cursor, offset: int) -> Tail:
    elem_type = field.type.get_array_element_type()
    elem_size = elem_type.get_size()
    if elem_size <= 0:
      raise LayoutError(f"{_where(field)}: flexible tail element has no size")
    return Tail(
        cpp_name=field.spelling,
        cpp_element_type=elem_type.spelling,
        position=self._position(field),
        offset=offset,
        element_size=elem_size,
        element_storage=self._storage_type_of(field, elem_type),
        annotations=self._member_annotations(field))

  def _collect_members(self, class_type: cindex.Type, stop_base: str | None,
                       out: list) -> None:
    """Collect the fields of `class_type` and of its bases up to, but not
    including, `stop_base`.

    Types are walked with get_bases() and get_fields(), not cursors with
    get_children(): for `template <typename T> class Base { T value_; }`,
    only the type `Base<int>` has `value_` as an int field.

    Appends (offset in bytes, cursor) pairs to `out`. A flexible array
    member is included.
    """
    for base in class_type.get_bases():
      canonical = base.type.get_canonical()
      base_decl = canonical.get_declaration()
      base_name = base_decl.spelling or base.type.spelling
      if base_name.startswith("TorqueGenerated"):
        raise LayoutError(
            f"{_where(base_decl)}: unexpected Torque-generated base "
            f"{base.type.spelling!r}; heap object layouts must be defined in C++"
        )
      if stop_base is not None and base_name == stop_base:
        continue
      if base_decl.kind not in (cindex.CursorKind.CLASS_DECL,
                                cindex.CursorKind.STRUCT_DECL):
        raise LayoutError(
            f"{_where(base_decl)}: cannot resolve base {base.type.spelling!r}")
      # The base is at offset 0, so its member offsets are also valid in
      # the derived class. See the module comment.
      self._collect_members(canonical, stop_base, out)
    for child in class_type.get_fields():
      offset_bits = child.get_field_offsetof()
      if offset_bits < 0:
        raise LayoutError(
            f"{_where(child)}: {child.spelling}: libclang reports no "
            f"offset (error {offset_bits})")
      # libclang reports offsets in bits; the layout stores 8-bit byte offsets.
      if offset_bits % 8 != 0:
        raise LayoutError(f"{_where(child)}: {child.spelling}: not "
                          f"byte-aligned")
      out.append((offset_bits // 8, child))

  def _class_annotations(self, cursor: cindex.Cursor) -> tuple:
    """Class annotations describing how Torque represents the tail."""
    return _parse_annotations(_alias_annotations(cursor), _where(cursor))

  def extract_class_layout(self, name: str, cursor: cindex.Cursor,
                           layout_cursors: dict) -> ClassLayout:
    if name in self._layouts:
      return self._layouts[name]
    size = cursor.type.get_size()
    if size <= 0:
      raise LayoutError(f"{_where(cursor)}: {name}: sizeof failed ({size})")
    align = cursor.type.get_align()
    if align <= 0:
      raise LayoutError(f"{_where(cursor)}: {name}: alignof failed ({align})")

    if name == cursors.HEAP_OBJECT_ROOT:
      base_name = None
      base_size = 0
    else:
      base_name = cursors.resolve_logical_base(
          cursor,
          set(layout_cursors.keys()),
          templates=self.parsed.templates_idx)
      if base_name is None or base_name not in layout_cursors:
        raise LayoutError(
            f"{_where(cursor)}: {name}: no ancestor with an exported layout")
      base_size = self.extract_class_layout(base_name,
                                            layout_cursors[base_name],
                                            layout_cursors).size

    members: list = []
    self._collect_members(cursor.type, base_name, members)
    # Sort by offset.
    members.sort(key=lambda pair: pair[0])

    ann = self._class_annotations(cursor)
    fields = []
    tail = None
    for offset, member in members:
      is_zero_array = (
          member.type.kind == cindex.TypeKind.CONSTANTARRAY and
          member.type.get_array_size() == 0)
      # A zero-length array at sizeof(class) is the flexible tail
      # (FLEXIBLE_ARRAY_MEMBER). Anywhere else it is zero-size padding,
      # e.g. `char padding_[0]`.
      if is_zero_array and offset != size:
        fields.append(self._make_zero_field(member, offset))
        continue
      is_flexible_array_member = is_zero_array
      if is_flexible_array_member:
        if tail is not None:
          raise LayoutError(
              f"{_where(member)}: {name}: more than one flexible tail")
        tail = self._make_tail(member, offset)
      else:
        fields.append(self._make_field(member, offset))

    # In the Microsoft C++ ABI, #pragma pack does not lower an explicit
    # alignas(N), so sizeof(class) can include up to alignof(class) - 1
    # bytes of trailing padding.
    packed_size = base_size + sum(f.size for f in fields)
    if packed_size < size < packed_size + align:
      if tail is not None or (fields and fields[-1].size == 0):
        raise LayoutError(
            f"{_where(cursor)}: {name}: fields end at offset {packed_size} "
            f"but sizeof({name}) is {size}. Add {size - packed_size} bytes "
            f"of padding before the FLEXIBLE_ARRAY_MEMBER.")
      size = packed_size

    qualified = f"v8::internal::{name}"
    qualified_base = (f"v8::internal::{base_name}"
                      if base_name is not None else None)
    layout = ClassLayout(
        cpp_name=qualified,
        position=self._position(cursor),
        base_cpp_name=qualified_base,
        base_size=base_size,
        size=size,
        alignment=align,
        fields=tuple(fields),
        tail=tail,
        annotations=ann)
    self._layouts[name] = layout
    return layout


# The aliases whose sizes are recorded as the build configuration.
_CONFIG_ALIASES = {
    "Tagged_t": "tagged_size",
    "Address": "pointer_size",
    "ExternalPointer_t": "external_pointer_size",
    "CppHeapPointer_t": "cpp_heap_pointer_size",
    "TrustedPointer_t": "trusted_pointer_size",
}


def extract_config(parsed) -> Config:
  """The build configuration of the parsed translation unit."""
  sizes: dict[str, int] = {}
  for name, field in _CONFIG_ALIASES.items():
    alias = parsed.aliases.get(name)
    if alias is None:
      continue
    size = alias.underlying_typedef_type.get_size()
    if size <= 0:
      raise LayoutError(f"{_where(alias)}: sizeof({name}) failed ({size})")
    sizes[field] = size
  missing = sorted(set(_CONFIG_ALIASES.values()) - set(sizes))
  if missing:
    raise LayoutError("the translation unit declares no " + ", ".join(
        sorted(name for name, f in _CONFIG_ALIASES.items() if f in missing)) +
                      "; cannot record the build "
                      "configuration the layouts were extracted under")
  return Config(**sizes)


def represents_heap_object_type(cursor: cindex.Cursor) -> bool:
  """Whether the declaration is a heap object class and not a class
  template. Templates are only used as base classes."""
  return cursor.kind in (cindex.CursorKind.CLASS_DECL,
                         cindex.CursorKind.STRUCT_DECL)


def _uses_normalized(t: CppType, names: set[str]) -> bool:
  """Whether `t` references any type in `names` (directly or in a wrapper)."""
  if t.kind == "union":
    return any(_uses_normalized(m, names) for m in t.members)
  return (not (t.args or t.namespaces) and t.name in names) or any(
      _uses_normalized(a, names) for a in t.args)


def _normalized_types(parsed) -> dict[str, CppType]:
  """The `type` of each explicit v8::internal::detail::normalize_type<T>
  specialization, keyed by the name of T (Object, FieldType)."""
  out: dict[str, CppType] = {}
  for cur in parsed.normalize_types:
    if cur.type.get_num_template_arguments() != 1:
      raise LayoutError(f"{_where(cur)}: normalize_type specialization without "
                        f"one template argument ({cur.type.spelling!r})")
    target_type = cur.type.get_template_argument_type(0).get_canonical()
    target_decl = _decl_of(target_type)
    if (target_decl is None or cursors.qualified_name(target_decl)
        != f"v8::internal::{target_decl.spelling}" or
        target_type.get_num_template_arguments() > 0):
      continue
    name = target_decl.spelling
    type_alias = next((ch for ch in cur.get_children() if ch.kind in (
        cindex.CursorKind.TYPE_ALIAS_DECL,
        cindex.CursorKind.TYPEDEF_DECL) and ch.spelling == "type"), None)
    if type_alias is None:
      raise LayoutError(
          f"{_where(cur)}: normalize_type<{name}> declares no `type` alias")
    if name in out:
      raise LayoutError(
          f"{_where(cur)}: duplicate normalize_type<{name}> specialization")
    out[name] = _cpp_type_of(type_alias.underlying_typedef_type.get_canonical())
  normalized_names = set(out)
  for name, t in out.items():
    if _uses_normalized(t, normalized_names):
      raise LayoutError(f"normalize_type<{name}> names a type that is itself "
                        f"normalized")
  return out


def _expand_normalized(t: CppType, normalized: dict[str, CppType]) -> CppType:
  """Replace Object and FieldType by what normalize_type maps them to."""
  members: list[CppType] = []
  for m in t.members if t.kind == "union" else (t,):
    if any(_expand_normalized(a, normalized) != a for a in m.args):
      # Weak<Object> would need Weak distributed over the union.
      raise LayoutError(f"{m.name} wraps a non-atomic union type")
    plain = not (m.args or m.namespaces)
    repl = normalized.get(m.name, m) if plain else m
    splice = repl.members if repl.kind == "union" else (repl,)
    members.extend(x for x in splice if x not in members)
  return members[0] if len(members) == 1 else union_type(*members)


def extract_tagged_types(parsed) -> list[TaggedType]:
  """The tagged type aliases declared directly in v8::internal, and the
  detail::normalize_type<T> specializations, with unions flattened to
  their members."""
  normalized = _normalized_types(parsed)
  tagged_atoms = _TAGGED_ATOMS | set(normalized) | {
      name for name, cur in parsed.heap_classes.items()
      if represents_heap_object_type(cur)
  }

  tagged = [
      TaggedType(cpp_name=f"v8::internal::{name}", type=t)
      for name, t in normalized.items()
  ]
  for name, cur in parsed.aliases.items():
    canonical = cur.underlying_typedef_type.get_canonical()
    decl = _decl_of(canonical)
    if decl is None:
      continue
    qn = cursors.qualified_name(decl)
    if qn not in _TAGGED_TEMPLATES and not (
        qn == f"v8::internal::{decl.spelling}" and decl.spelling in tagged_atoms
        and canonical.get_num_template_arguments() <= 0):
      continue
    tagged.append(
        TaggedType(
            cpp_name=f"v8::internal::{name}",
            type=_expand_normalized(_cpp_type_of(canonical), normalized)))
  return canonical_tagged_type_order(tagged)


def extract_layouts(parsed, v8_root: str) -> list[ClassLayout]:
  """Build layouts for every V8 heap-object type in the parsed TU."""
  layout_cursors = {
      name: cur
      for name, cur in parsed.heap_classes.items()
      if represents_heap_object_type(cur)
  }
  extractor = _Extractor(parsed, v8_root)
  layouts = []
  for name in sorted(layout_cursors):
    layouts.append(
        extractor.extract_class_layout(name, layout_cursors[name],
                                       layout_cursors))
  return layouts
