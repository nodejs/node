# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Tests for parse.py and layout_extract.py on small C++ snippets.

Each test parses a snippet with libclang. The snippets use stand-ins for
the V8 object macros and member wrappers.
"""

import contextlib
import io
import os
import sys
import unittest

_TOOLS_DIR = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
_V8_ROOT = os.path.dirname(_TOOLS_DIR)
sys.path.insert(0, _TOOLS_DIR)

from metagen import clang_bootstrap

clang_bootstrap.bootstrap(
    libclang_dir=os.path.join(_V8_ROOT, "third_party", "llvm-libclang"))

import clang.cindex as cindex  # noqa: E402

from metagen import parse  # noqa: E402
from metagen import layout_extract  # noqa: E402
from metagen import layout_ir  # noqa: E402
from metagen.layout_ir import (
    LayoutError,
    named_type,  # noqa: E402
    serialize_document,
    serialize_positions)

# Stand-ins for the V8 object macros as they expand with
# V8_METAGEN_GENERATION_PASS, for the member wrappers (with 4-byte handles,
# as with pointer compression), and for the alias and union types. Every
# concrete class below that derives from HeapObject gets a layout.
_PRELUDE = r"""
#define V8_TQ_ANNOTATE(P) [[clang::annotate(P)]]
#define V8_TQ_MARK(NAME, PAYLOAD) \
  using V8TQ_##NAME V8_TQ_ANNOTATE(PAYLOAD) = void
#define V8_TQ_TAIL_LENGTH(F) \
  V8_TQ_MARK(TqTailLength, "V8_TQ_TAIL_LENGTH(" #F ")")
#define V8_TQ_CONST V8_TQ_ANNOTATE("V8_TQ_CONST")
#define V8_TQ_RELAXED V8_TQ_ANNOTATE("V8_TQ_RELAXED")
#define V8_TQ_ACQ_REL V8_TQ_ANNOTATE("V8_TQ_ACQ_REL")
#define V8_TQ_CUSTOM_WEAK V8_TQ_ANNOTATE("V8_TQ_CUSTOM_WEAK")
#define V8_TQ_TYPE(T) V8_TQ_ANNOTATE("V8_TQ_TYPE(" #T ")")
#define V8_TQ_NAME(N) V8_TQ_ANNOTATE("V8_TQ_NAME(" #N ")")

using uint8_t = unsigned char;
using uint16_t = unsigned short;
using uint32_t = unsigned int;
using int32_t = int;
using int16_t = short;

namespace std {
template <typename T>
class atomic {
  T value_;
};
}  // namespace std

namespace v8 {
namespace internal {

using TrustedPointerHandle = uint32_t;

class Map;
class Smi;
class String;
class Undefined;

// Modelled as in globals.h: the schemes are aliases for an impl
// template parameterised by a cage, which is what the extraction
// matches on.
template <typename Cage>
class V8HeapCompressionSchemeImpl;
class MainCage;
class TrustedCage;
using V8HeapCompressionScheme = V8HeapCompressionSchemeImpl<MainCage>;
using TrustedSpaceCompressionScheme = V8HeapCompressionSchemeImpl<TrustedCage>;

template <typename T, typename CompressionScheme = V8HeapCompressionScheme>
class TaggedMember {
  uint32_t storage_;
};
template <typename T>
using ProtectedTaggedMember = TaggedMember<T, TrustedSpaceCompressionScheme>;

enum TrustedPointerTag { kTestBytecodeTag, kTestCodeTag };
enum ExternalPointerTag { kTestCallbackTag };
template <typename Tag>
struct TagRange {
  constexpr TagRange(Tag tag) : first(tag), last(tag) {}
  constexpr TagRange(Tag first, Tag last) : first(first), last(last) {}
  Tag first;
  Tag last;
};
using ExternalPointerTagRange = TagRange<ExternalPointerTag>;
using TrustedPointerTagRange = TagRange<TrustedPointerTag>;
template <typename T, TrustedPointerTagRange tag>
class TrustedPointerMember {
  uint32_t handle_;
};
template <ExternalPointerTagRange tag>
class ExternalPointerMember {
  uint32_t handle_;
};

template <typename... Ts>
class Union {};
template <typename... Ts>
using UnionOf = Union<Ts...>;
template <typename T>
class Weak {};
template <typename T>
using MaybeWeak = UnionOf<T, Weak<T>>;

class HeapObject;
using MaybeObject = Union<Smi, HeapObject, Weak<HeapObject>>;

class HeapObject {
 public:
  TaggedMember<Map> map_;
};

}  // namespace internal
}  // namespace v8
"""

_PARSE_OPTIONS = cindex.TranslationUnit.PARSE_SKIP_FUNCTION_BODIES

_INDEX = cindex.Index.create()

# Absolute, so that positions can be made relative to the V8 root.
_V8_ROOT = "/nonexistent-v8-root"


def parse_cpp(body: str,
          extra_headers=None,
          *,
          prelude=_PRELUDE,
          extra_args=()) -> parse.ParsedTU:
  """Parse a snippet.

  `extra_headers` maps a path relative to the V8 root to file contents.
  Each is included before the snippet, for tests that check which header a
  declaration is in.
  """
  includes = "".join(
      f'#include "{_V8_ROOT}/{path}"\n' for path in (extra_headers or {}))
  source = prelude + includes + "namespace v8 { namespace internal {\n" + \
      body + "\n} }\n"
  unsaved = [("metagen_layout_test.cc", source)]
  for path, contents in (extra_headers or {}).items():
    unsaved.append((f"{_V8_ROOT}/{path}",
                    "#pragma once\nnamespace v8 { namespace internal {\n" +
                    contents + "\n} }\n"))
  tu = _INDEX.parse(
      "metagen_layout_test.cc",
      args=["-x", "c++", "-std=c++20", "-fsyntax-only", *extra_args],
      unsaved_files=unsaved,
      options=_PARSE_OPTIONS)
  errors = [d for d in tu.diagnostics if d.severity >= cindex.Diagnostic.Error]
  if errors:
    raise AssertionError("test snippet does not compile: " +
                         "; ".join(str(d) for d in errors))
  return parse._index_classes(tu, _V8_ROOT).parsed


def extract_layouts(body: str, extra_headers=None, *, extra_args=()):
  h = parse_cpp(body, extra_headers, extra_args=extra_args)
  return {
      r.cpp_name.rsplit("::", 1)[-1]: r
      for r in layout_extract.extract_layouts(h, _V8_ROOT)
  }


class SimpleClassTest(unittest.TestCase):

  def test_cell_analog(self):
    layouts = extract_layouts("""
      class Cell : public HeapObject {
       public:
        TaggedMember<MaybeObject> maybe_value_;
      };
    """)
    self.assertEqual(set(layouts), {"HeapObject", "Cell"})
    cell = layouts["Cell"]
    self.assertEqual(cell.cpp_name, "v8::internal::Cell")
    self.assertEqual(cell.base_cpp_name, "v8::internal::HeapObject")
    self.assertEqual(cell.base_size, 4)
    self.assertEqual(cell.size, 8)
    (f,) = cell.fields
    self.assertEqual(f.cpp_name, "maybe_value_")
    self.assertEqual(f.annotations, ())
    self.assertEqual(f.offset, 4)
    self.assertEqual(f.size, 4)
    self.assertEqual(f.storage.kind, "tagged")
    # The alias name is kept, not expanded to Union<...>.
    self.assertEqual(f.storage.arg, named_type("MaybeObject"))

  def test_heap_object_root(self):
    layouts = extract_layouts("")
    root = layouts["HeapObject"]
    self.assertIsNone(root.base_cpp_name)
    self.assertEqual(root.base_size, 0)
    self.assertEqual(root.size, 4)
    (map_field,) = root.fields
    self.assertEqual(map_field.cpp_name, "map_")
    self.assertEqual(map_field.storage.arg, named_type("Map"))

  def test_serializes(self):
    layouts = extract_layouts("""
      class Cell : public HeapObject {
       public:
        TaggedMember<MaybeObject> maybe_value_;
      };
    """)
    text = serialize_document(
        layout_ir.Config(
            tagged_size=4,
            pointer_size=8,
            external_pointer_size=4,
            cpp_heap_pointer_size=4,
            trusted_pointer_size=4), list(layouts.values()), [])
    self.assertIn('"schema_version": 2', text)
    self.assertIn('"cpp_type": "TaggedMember<MaybeObject>"', text)
    self.assertNotIn('"position"', text)
    positions = serialize_positions(list(layouts.values()))
    self.assertIn('"maybe_value_"', positions)

  def test_raw_enum_and_atomic_fields(self):
    layouts = extract_layouts("""
      enum class FooKind : uint16_t { kA, kB };
      class Foo : public HeapObject {
       public:
        int32_t frame_size_;
        uint16_t parameter_count_;
        FooKind kind_;
        std::atomic<uint32_t> usage_;
      };
    """)
    foo = layouts["Foo"]
    kinds = [(f.cpp_name, f.storage.kind, f.storage.width) for f in foo.fields]
    self.assertEqual(kinds, [
        ("frame_size_", "int", 4),
        ("parameter_count_", "int", 2),
        ("kind_", "enum", 2),
        ("usage_", "int", 4),
    ])
    frame_size, parameter_count, kind, usage = foo.fields
    self.assertTrue(frame_size.storage.is_signed)
    self.assertFalse(parameter_count.storage.is_signed)
    self.assertFalse(usage.storage.is_signed)
    self.assertEqual(kind.storage.name, "FooKind")
    self.assertTrue(foo.fields[0].storage.is_signed)
    self.assertFalse(foo.fields[3].storage.is_signed)
    self.assertEqual(foo.fields[2].storage.name, "FooKind")

  def _uintptr_layouts(self, uintptr_definition):
    # A stand-in with the member-wrapper shape of UnalignedValueMember.
    # The Smi slot keeps the layout contiguous when the 8-byte members
    # need 8-byte alignment after the 4-byte HeapObject header.
    return extract_layouts(f"""
      {uintptr_definition}
      template <typename T>
      class UnalignedValueMember {{ T value_; }};
      class Foo : public HeapObject {{
       public:
        TaggedMember<Smi> slot_;
        UnalignedValueMember<uintptr_t> wrapped_;
        uintptr_t bare_;
      }};
    """)

  def test_uintptr_alias_wins_over_msvc_canonical_kind(self):
    # MSVC x64: uintptr_t is unsigned long long. The alias is still
    # recognized as pointer-width.
    layouts = self._uintptr_layouts("using uintptr_t = unsigned long long;")
    _, wrapped, bare = layouts["Foo"].fields
    self.assertEqual(wrapped.storage.arg, named_type("uintptr_t"))
    self.assertEqual(bare.storage.pointer_width_alias, "uintptr_t")
    self.assertEqual(bare.storage.width, 8)

  def test_uintptr_alias_wins_over_ilp32_canonical_kind(self):
    # ILP32: uintptr_t is unsigned int, like uint32_t. The alias is
    # recognized by name.
    layouts = self._uintptr_layouts("using uintptr_t = unsigned int;")
    _, wrapped, bare = layouts["Foo"].fields
    self.assertEqual(wrapped.storage.arg, named_type("uintptr_t"))
    self.assertEqual(bare.storage.pointer_width_alias, "uintptr_t")
    self.assertEqual(bare.storage.width, 4)

  def test_no_torque_names_reach_the_layout(self):
    # C++ type names are kept. Consumers map them.
    layouts = extract_layouts("""
      using uintptr_t = unsigned long long;
      class UnalignedDoubleMember { double value_; };
      template <typename T>
      class UnalignedValueMember { T value_; };
      class Foo : public HeapObject {
       public:
        TaggedMember<Smi> slot_;
        UnalignedDoubleMember d_;
        UnalignedValueMember<uintptr_t> p_;
      };
    """)
    _, d, p = layouts["Foo"].fields
    self.assertEqual(d.storage.arg, named_type("double"))
    self.assertEqual(p.storage.arg, named_type("uintptr_t"))

  def test_fixed_width_ints_keep_canonical_mapping(self):
    layouts = extract_layouts("""
      using uint64_t = unsigned long long;
      class Foo : public HeapObject {
       public:
        TaggedMember<Smi> slot_;
        uint64_t u64_;
      };
    """)
    _, u64 = layouts["Foo"].fields
    self.assertEqual((u64.storage.width, u64.storage.is_signed), (8, False))
    self.assertIsNone(u64.storage.pointer_width_alias)

  def test_chained_alias_resolves_to_the_pointer_width_one(self):
    # Word is an alias of uintptr_t, which is an alias itself.
    layouts = extract_layouts("""
      using uintptr_t = unsigned long long;
      using Word = uintptr_t;
      class Foo : public HeapObject {
       public:
        TaggedMember<Smi> slot_;
        Word bare_;
      };
    """)
    _, bare = layouts["Foo"].fields
    self.assertEqual(bare.storage.pointer_width_alias, "uintptr_t")

  def test_address_wins_over_the_alias_it_desugars_to(self):
    layouts = extract_layouts("""
      using uintptr_t = unsigned long long;
      using Address = uintptr_t;
      class Foo : public HeapObject {
       public:
        TaggedMember<Smi> slot_;
        Address bare_;
      };
    """)
    _, bare = layouts["Foo"].fields
    self.assertEqual(bare.storage.pointer_width_alias, "Address")

  def test_size_t_is_recorded_by_its_own_name(self):
    layouts = extract_layouts("""
      using size_t = unsigned long long;
      class Foo : public HeapObject {
       public:
        TaggedMember<Smi> slot_;
        size_t size_;
      };
    """)
    _, size = layouts["Foo"].fields
    self.assertEqual(size.storage.pointer_width_alias, "size_t")

  def test_unrecognized_long_has_no_alias(self):
    # No alias in the chain is pointer-width, so the member is an int of
    # its size.
    layouts = extract_layouts("""
      class Foo : public HeapObject {
       public:
        TaggedMember<Smi> slot_;
        unsigned long raw_;
      };
    """)
    _, raw = layouts["Foo"].fields
    self.assertIsNone(raw.storage.pointer_width_alias)

  def test_union_weak_and_alias_template_flattening(self):
    layouts = extract_layouts("""
      class Bar : public HeapObject {
       public:
        TaggedMember<UnionOf<String, Undefined>> name_;
        TaggedMember<Weak<Map>> weak_map_;
        TaggedMember<UnionOf<String, MaybeWeak<Map>>> mixed_;
      };
    """)
    name, weak_map, mixed = layouts["Bar"].fields
    self.assertEqual(name.storage.arg.kind, "union")
    self.assertEqual([m.name for m in name.storage.arg.members],
                     ["String", "Undefined"])
    self.assertEqual(weak_map.storage.arg, named_type("Weak",
                                                      named_type("Map")))
    # MaybeWeak<Map> is flattened into the enclosing union.
    self.assertEqual(mixed.storage.arg.members,
                     (named_type("String"), named_type("Map"),
                      named_type("Weak", named_type("Map"))))

  def test_known_class_template_argument_preserves_payload(self):
    layouts = extract_layouts("""
      template <typename T>
      class CppGCManaged : public HeapObject {};
      class Holder : public HeapObject {
       public:
        TaggedMember<CppGCManaged<Map>> wrapped_;
      };
    """)
    wrapped, = layouts["Holder"].fields
    # Consumers map the template and its argument to their own types.
    self.assertEqual(
        wrapped.storage.arg,
        named_type("CppGCManaged",
                   named_type("Map", namespaces=("v8", "internal"))))
    self.assertEqual(wrapped.cpp_type, "TaggedMember<CppGCManaged<Map>>")

  def test_wasm_code_pointer_member(self):
    layouts = extract_layouts("""
      class WasmCodePointer {
        uint32_t value_;
      };
      class Holder : public HeapObject {
       public:
        WasmCodePointer call_target_;
      };
    """)
    target, = layouts["Holder"].fields
    self.assertEqual(target.storage.kind, "struct")
    self.assertEqual(target.storage.name, "WasmCodePointer")
    self.assertEqual(target.storage.width, 4)

  def test_sandbox_pointer_members(self):
    layouts = extract_layouts("""
      class BytecodeArray;
      class Code;
      using CodePointerMember = TrustedPointerMember<Code, kTestCodeTag>;
      class Baz : public HeapObject {
       public:
        TrustedPointerMember<BytecodeArray, kTestBytecodeTag> bytecode_;
        ExternalPointerMember<kTestCallbackTag> callback_;
        ProtectedTaggedMember<BytecodeArray> protected_;
        CodePointerMember code_;
      };
    """)
    bytecode, callback, protected, code = layouts["Baz"].fields
    self.assertEqual(bytecode.storage.kind, "trusted_pointer")
    self.assertEqual(bytecode.storage.tag, "kTestBytecodeTag")
    self.assertEqual(bytecode.storage.arg, named_type("BytecodeArray"))
    self.assertEqual(callback.storage.kind, "external_pointer")
    self.assertEqual(callback.storage.tag, "kTestCallbackTag")
    self.assertEqual(protected.storage.kind, "protected_tagged")
    self.assertEqual(protected.storage.arg, named_type("BytecodeArray"))
    # The alias declaration refers to the tag.
    self.assertEqual(code.storage.tag, "kTestCodeTag")

  def test_fixed_array_and_struct_members(self):
    layouts = extract_layouts("""
      struct CoverageInfoSlot {
        int32_t start;
        int32_t end;
      };
      class Qux : public HeapObject {
       public:
        uint32_t bitset_[2];
        CoverageInfoSlot slot_;
      };
    """)
    bitset, slot = layouts["Qux"].fields
    self.assertEqual(bitset.array_extent, 2)
    self.assertEqual(bitset.size, 8)
    self.assertEqual(bitset.storage.kind, "int")
    self.assertEqual(slot.storage.kind, "struct")
    self.assertEqual(slot.storage.name, "CoverageInfoSlot")
    self.assertEqual(slot.storage.width, 8)

  def test_pointer_tag_ranges(self):
    layouts = extract_layouts("""
      constexpr ExternalPointerTagRange kCallbackRange(kTestCallbackTag);
      constexpr TrustedPointerTagRange kCodeRange(kTestBytecodeTag,
                                                  kTestCodeTag);
      class Callback : public HeapObject {
       public:
        ExternalPointerMember<kCallbackRange> callback_;
        TrustedPointerMember<HeapObject, kCodeRange> code_;
      };
    """)
    callback, code = layouts["Callback"].fields
    self.assertEqual(callback.storage.kind, "external_pointer")
    self.assertEqual(callback.storage.tag, "kCallbackRange")
    self.assertEqual(code.storage.kind, "trusted_pointer")
    self.assertEqual(code.storage.tag, "kCodeRange")

  def test_pointer_tags_ignore_unrelated_references(self):
    h = parse_cpp("""
      enum OtherPointerTag { kOtherTag };
      namespace other {
        enum ExternalPointerTag { kForeignTag };
        template <typename T> struct TagRange { T value; };
        constexpr TagRange<int> kForeignRange{0};
      }
      struct TagRangeLookalike { int value; };
      constexpr TagRangeLookalike kLookalike{0};
      constexpr TagRange<OtherPointerTag> kOtherRange(kOtherTag);
      template <auto... values> struct Probe {};
      class References {
       public:
        Probe<kTestCallbackTag, kOtherTag, other::kForeignTag,
              other::kForeignRange, kLookalike, kOtherRange> field;
      };
    """)
    fields = list(_find_class(h, "References").type.get_fields())
    self.assertEqual(
        layout_extract._pointer_tag_names(fields[0]), ["kTestCallbackTag"])

  def test_zero_size_padding_array_is_void_field(self):
    layouts = extract_layouts("""
      class Padded : public HeapObject {
       public:
        char padding_0_[0];
        uint32_t value_;
      };
    """)
    padding, value = layouts["Padded"].fields
    self.assertEqual(padding.cpp_name, "padding_0_")
    self.assertEqual(padding.size, 0)
    self.assertEqual(value.cpp_name, "value_")
    self.assertEqual(value.offset, 4)


class ConfigTest(unittest.TestCase):
  """extract_config reads each size from the alias that V8 uses for it.

  A type that looks similar can have another size: TrustedPointerHandle is
  always uint32_t, but a trusted pointer slot is tagged without the
  sandbox.
  """

  _ALIASES = """
    using Tagged_t = unsigned int;
    using Address = unsigned long long;
    using ExternalPointer_t = unsigned long long;
    using CppHeapPointer_t = unsigned int;
    using TrustedPointer_t = unsigned short;
  """

  def test_reads_every_size_from_its_own_alias(self):
    h = parse_cpp(self._ALIASES)
    config = layout_extract.extract_config(h)
    self.assertEqual(
        (config.tagged_size, config.pointer_size, config.external_pointer_size,
         config.cpp_heap_pointer_size, config.trusted_pointer_size),
        (4, 8, 8, 4, 2))

  def test_a_missing_alias_is_fatal(self):
    with self.assertRaises(LayoutError) as ctx:
      layout_extract.extract_config(
          parse_cpp(self._ALIASES.replace("using TrustedPointer_t", "using X")))
    self.assertIn("TrustedPointer_t", str(ctx.exception))

  def test_a_class_member_does_not_shadow_the_namespace_alias(self):
    # v8-internal.h declares Internals::Tagged_t before the namespace
    # alias. Only namespace-scope aliases are indexed, so the latter is
    # used.
    h = parse_cpp("""
      class Internals { public: using Tagged_t = unsigned long long; };
    """ + self._ALIASES)
    self.assertEqual(layout_extract.extract_config(h).tagged_size, 4)


class AnnotationTest(unittest.TestCase):

  def test_annotations_pass_through_uninterpreted(self):
    layouts = extract_layouts("""
      class Info : public HeapObject {
       public:
        V8_TQ_CONST V8_TQ_RELAXED TaggedMember<Smi> length_;
        V8_TQ_TYPE(SmiTagged<VariableProperties>) TaggedMember<Smi> props_;
        V8_TQ_NAME(other) uint32_t renamed_;
      };
    """)
    length, props, renamed = layouts["Info"].fields
    self.assertEqual([(a.name, a.arg) for a in length.annotations],
                     [("V8_TQ_CONST", None), ("V8_TQ_RELAXED", None)])
    self.assertEqual(props.storage.arg, named_type("Smi"))
    self.assertEqual([(a.name, a.arg) for a in props.annotations],
                     [("V8_TQ_TYPE", "SmiTagged<VariableProperties>")])
    self.assertEqual(renamed.cpp_name, "renamed_")
    self.assertEqual([(a.name, a.arg) for a in renamed.annotations],
                     [("V8_TQ_NAME", "other")])

  def test_annotation_argument_is_not_parsed(self):
    layouts = extract_layouts("""
      class Info : public HeapObject {
       public:
        V8_TQ_TYPE(iterator::IteratorRecord) TaggedMember<Smi> value_;
      };
    """)
    (value,) = layouts["Info"].fields
    self.assertEqual(value.storage.arg, named_type("Smi"))
    self.assertEqual([(a.name, a.arg) for a in value.annotations],
                     [("V8_TQ_TYPE", "iterator::IteratorRecord")])


class BaseChainTest(unittest.TestCase):

  _ARRAY_BASE = """
      class FakeArrayBase : public HeapObject {
       public:
        V8_TQ_CONST uint32_t length_;
      };
      template <typename Derived, typename ElementT, typename Super>
      class TaggedArrayBase : public Super {
       public:
        using ElementMemberT = TaggedMember<ElementT>;
      };
  """

  def test_flatten_through_template_base(self):
    layouts = extract_layouts(self._ARRAY_BASE + """
      class FakeArray
          : public TaggedArrayBase<FakeArray, Map, FakeArrayBase> {
       public:
        V8_TQ_TAIL_LENGTH(length);
        V8_TQ_NAME(objects)
        TaggedMember<Map> objects_[0];
      };
    """)
    arr = layouts["FakeArray"]
    self.assertEqual(arr.base_cpp_name, "v8::internal::FakeArrayBase")
    self.assertEqual(arr.base_size, 8)
    self.assertEqual(arr.fields, ())
    self.assertIsNotNone(arr.tail)

  def test_templates_outside_v8_are_not_indexed(self):
    parsed = parse_cpp(
        self._ARRAY_BASE,
        prelude=_PRELUDE + """
      namespace other {
      template <typename T>
      class TaggedArrayBase {};
      }  // namespace other
    """)
    (template,) = parsed.templates_idx["TaggedArrayBase"]
    self.assertEqual(template.semantic_parent.spelling, "internal")

  def test_member_in_template_base(self):
    layouts = extract_layouts(self._ARRAY_BASE + """
      template <typename Derived, typename Super>
      class CapacityBase : public Super {
       public:
        uint32_t capacity_;
      };
      class FakeTable : public CapacityBase<FakeTable, FakeArrayBase> {
       public:
        uint32_t elements_;
      };
    """)
    table = layouts["FakeTable"]
    self.assertEqual(table.base_cpp_name, "v8::internal::FakeArrayBase")
    self.assertEqual([(f.cpp_name, f.offset) for f in table.fields],
                     [("capacity_", 8), ("elements_", 12)])

  def test_tail_padded_base_on_msvc_abi(self):
    layouts = extract_layouts(
        """
      using uint64_t = unsigned long long;
      template <typename T>
      class UnalignedValueMember {
        alignas(8) char storage_[sizeof(T)];
      };
      #pragma pack(push, 4)
      class SyncPrimitive : public HeapObject {
       public:
        uint32_t padding_;
        UnalignedValueMember<uint64_t> waiter_queue_head_;
        std::atomic<uint32_t> state_;
      };
      class Mutex : public SyncPrimitive {
       public:
        std::atomic<int32_t> owner_thread_id_;
      };
      #pragma pack(pop)
    """,
        extra_args=("--target=x86_64-pc-windows-msvc",))
    sync = layouts["SyncPrimitive"]
    self.assertEqual(sync.base_size, 4)
    self.assertEqual(sync.size, 20)
    self.assertEqual(sync.alignment, 8)
    mutex = layouts["Mutex"]
    self.assertEqual(mutex.base_size, 20)
    self.assertEqual(mutex.size, 24)
    self.assertEqual([(f.cpp_name, f.offset) for f in mutex.fields],
                     [("owner_thread_id_", 20)])

  def test_pack1_base_with_aligned_member_on_msvc_abi(self):
    layouts = extract_layouts(
        """
      class AlignedBase : public HeapObject {
       public:
        alignas(4) uint32_t bit_field_;
      };
      #pragma pack(push, 1)
      class ExtendedBase : public AlignedBase {
       public:
        uint8_t bit_field_ex_;
      };
      #pragma pack(pop)
      #pragma pack(push, 4)
      class Derived : public ExtendedBase {
       public:
        uint8_t flags_;
        uint8_t padding_[2];
      };
      #pragma pack(pop)
    """,
        extra_args=("--target=x86_64-pc-windows-msvc",))
    ext = layouts["ExtendedBase"]
    self.assertEqual(ext.base_size, 8)
    self.assertEqual(ext.size, 9)
    self.assertEqual(ext.alignment, 4)
    derived = layouts["Derived"]
    self.assertEqual(derived.base_size, 9)
    self.assertEqual(derived.size, 12)
    self.assertEqual([(f.cpp_name, f.offset) for f in derived.fields],
                     [("flags_", 9), ("padding_", 10)])

  def test_tail_on_tail_padded_class_is_rejected(self):
    with self.assertRaises(LayoutError) as ctx:
      extract_layouts(
          """
        #pragma pack(push, 4)
        class TailedWithTailPadding : public HeapObject {
         public:
          uint32_t padding_;
          alignas(8) uint32_t length_;
          V8_TQ_TAIL_LENGTH(length);
          V8_TQ_NAME(items)
          uint32_t items_[0];
        };
        #pragma pack(pop)
      """,
          extra_args=("--target=x86_64-pc-windows-msvc",))
    self.assertIn(
        "Add 4 bytes of padding before the FLEXIBLE_ARRAY_MEMBER",
        str(ctx.exception))


class TailTest(unittest.TestCase):

  def test_tail(self):
    layouts = extract_layouts("""
      class Blob : public HeapObject {
       public:
        V8_TQ_CONST TaggedMember<Smi> length_;
        V8_TQ_TAIL_LENGTH(length);
        V8_TQ_NAME(bytes)
        uint8_t flexible_array_member_data_[0];
      };
    """)
    blob = layouts["Blob"]
    self.assertEqual(blob.size, 8)
    self.assertEqual([(a.name, a.arg) for a in blob.annotations],
                     [("V8_TQ_TAIL_LENGTH", "length")])
    self.assertEqual([(a.name, a.arg) for a in blob.tail.annotations],
                     [("V8_TQ_NAME", "bytes")])
    tail = blob.tail
    self.assertEqual(tail.element_size, 1)
    self.assertEqual(tail.element_storage.kind, "int")
    self.assertEqual(tail.element_storage.width, 1)

  def test_tail_without_annotations_is_still_recorded(self):
    layouts = extract_layouts("""
      class Blob : public HeapObject {
       public:
        V8_TQ_CONST TaggedMember<Smi> length_;
        uint8_t flexible_array_member_data_[0];
      };
    """)
    blob = layouts["Blob"]
    self.assertIsNotNone(blob.tail)
    self.assertEqual(blob.annotations, ())
    self.assertEqual(blob.tail.element_size, 1)


class BitFieldGroupTest(unittest.TestCase):
  # Test templates with the names and arguments recognized by the extractor:
  # "BitField" with (type, shift, size) arguments, and a base
  # "BitFieldGroup" whose second argument is the storage type.
  _PRELUDE = """
    namespace base {
    template <typename T, int shift, int size, typename U = uint32_t>
    class BitField {
     public:
      template <typename T2, int size2>
      using Next = BitField<T2, shift + size, size2, U>;
    };
    }  // namespace base
    template <typename Derived, typename U>
    class BitFieldGroup {
     public:
      template <typename T, int size>
      using First = base::BitField<T, 0, size, U>;
     private:
      U value_;
    };
    template <typename Group>
    class SmiBitFieldMember : TaggedMember<Smi> {};
    enum class Kind : uint8_t { kA, kB, kC };
  """

  def _layouts(self, body):
    return extract_layouts(self._PRELUDE + body)

  def test_bit_fields_are_extracted_in_declaration_order(self):
    (field,) = self._layouts("""
      class Foo : public HeapObject {
       public:
        struct Bits : BitFieldGroup<Bits, uint32_t> {
          using IsFooBit = First<bool, 1>;
          using KindBits = IsFooBit::Next<Kind, 2>;
          using CountBits = KindBits::Next<int32_t, 5>;
          using AlternativeBits = IsFooBit::Next<uint32_t, 31>;
        };
        Bits bits_;
      };
    """)["Foo"].fields
    self.assertEqual(field.storage.kind, "bitfield")
    self.assertEqual(field.storage.name, "Foo::Bits")
    self.assertEqual(field.storage.width, 4)
    self.assertEqual([
        (b.cpp_name, b.type, b.offset, b.num_bits) for b in field.storage.bits
    ], [
        ("IsFooBit", "bool", 0, 1),
        ("KindBits", "Kind", 1, 2),
        ("CountBits", "int32_t", 3, 5),
        ("AlternativeBits", "uint32_t", 1, 31),
    ])

  def test_enclosing_classes_name_the_group(self):
    # Aliases and std::atomic do not affect the declaring C++ type name.
    aliased, direct, _ = self._layouts("""
      class Foo : public HeapObject {
       public:
        struct Bits : BitFieldGroup<Bits, uint8_t> {
          using IsFooBit = First<bool, 1>;
        };
        using FooBitFields = Bits;
        std::atomic<FooBitFields> aliased_;
        Bits direct_;
        uint16_t padding_;
      };
    """)["Foo"].fields
    self.assertEqual(aliased.storage.name, "Foo::Bits")
    self.assertEqual(aliased.storage.width, 1)
    self.assertEqual(direct.storage.name, "Foo::Bits")

  def test_nested_classes_are_preserved_without_namespaces(self):
    field, _ = self._layouts("""
      namespace v8::internal {
      class Foo : public HeapObject {
       public:
        struct Holder {
          struct Bits : BitFieldGroup<Bits, uint8_t> {
            using IsFooBit = base::BitField<bool, 0, 1, uint8_t>;
          };
        };
        Holder::Bits bits_;
        uint8_t padding_[3];
      };
      }
    """)["Foo"].fields
    self.assertEqual(field.storage.name, "Foo::Holder::Bits")

  def test_class_scoped_enum_bit_field_type_is_qualified(self):
    (field,) = self._layouts("""
      namespace v8::internal {
      class Foo : public HeapObject {
       public:
        enum class Mode : uint8_t { kA, kB };
        struct Bits : BitFieldGroup<Bits, uint32_t> {
          using ModeBits = First<Mode, 1>;
          using KindBits = ModeBits::Next<Kind, 2>;
        };
        Bits bits_;
      };
      }
    """)["Foo"].fields
    self.assertEqual([(b.cpp_name, b.type) for b in field.storage.bits],
                     [("ModeBits", "Foo::Mode"), ("KindBits", "Kind")])

  def test_smi_member_records_the_group_as_a_tagged_slot(self):
    (field,) = self._layouts("""
      class Foo : public HeapObject {
       public:
        struct Flags : BitFieldGroup<Flags, uint32_t> {
          using IsFooBit = base::BitField<bool, 0, 1, uint32_t>;
          using CountBits = IsFooBit::Next<uint32_t, 30>;
        };
        SmiBitFieldMember<Flags> flags_;
      };
    """)["Foo"].fields
    self.assertEqual(field.storage.kind, "smi_bitfield")
    self.assertEqual(field.storage.name, "Foo::Flags")
    self.assertIsNone(field.storage.width)
    self.assertEqual(
        [(b.cpp_name, b.offset, b.num_bits) for b in field.storage.bits],
        [("IsFooBit", 0, 1), ("CountBits", 1, 30)])

  def test_smi_member_bits_must_fit_31(self):
    with self.assertRaisesRegex(LayoutError, "32 bits exceed the storage"):
      self._layouts("""
        class Foo : public HeapObject {
         public:
          struct Flags : BitFieldGroup<Flags, uint32_t> {
            using IsFooBit = base::BitField<bool, 0, 1, uint32_t>;
            using CountBits = IsFooBit::Next<uint32_t, 31>;
          };
          SmiBitFieldMember<Flags> flags_;
        };
      """)

  def test_smi_member_argument_must_be_a_group(self):
    with self.assertRaisesRegex(LayoutError, "is not a BitFieldGroup"):
      self._layouts("""
        class Foo : public HeapObject {
         public:
          struct Flags {
            using IsFooBit = base::BitField<bool, 0, 1, uint32_t>;
          };
          SmiBitFieldMember<Flags> flags_;
        };
      """)

  def test_non_bit_field_alias_is_fatal(self):
    with self.assertRaisesRegex(LayoutError, "is not a base::BitField"):
      self._layouts("""
        class Foo : public HeapObject {
         public:
          struct Bits : BitFieldGroup<Bits, uint8_t> {
            using IsFooBit = base::BitField<bool, 0, 1, uint8_t>;
            using Underlying = uint8_t;
          };
          Bits bits_;
        };
      """)

  _STRONG_ALIAS = """
    namespace base {
    template <typename Tag, typename T>
    class StrongAlias { T value_; };
    }  // namespace base
    using SharedFlag = base::StrongAlias<struct SharedFlagTag, bool>;
    using Count = base::StrongAlias<struct CountTag, uint16_t>;
  """

  def test_strong_alias_bit_field_has_its_underlying_type(self):
    (field,) = self._layouts(self._STRONG_ALIAS + """
      class Foo : public HeapObject {
       public:
        struct Bits : BitFieldGroup<Bits, uint32_t> {
          using IsSharedBit = base::BitField<SharedFlag, 0, 1, uint32_t>;
          using CountBits = IsSharedBit::Next<Count, 4>;
        };
        Bits bits_;
      };
    """)["Foo"].fields
    self.assertEqual([(b.cpp_name, b.type) for b in field.storage.bits],
                     [("IsSharedBit", "bool"), ("CountBits", "uint16_t")])

  def test_other_class_bit_field_type_is_fatal(self):
    with self.assertRaisesRegex(LayoutError, "unsupported bit field type"):
      self._layouts("""
        struct Opaque { uint8_t v; };
        class Foo : public HeapObject {
         public:
          struct Bits : BitFieldGroup<Bits, uint32_t> {
            using OpaqueBits = base::BitField<Opaque, 0, 8, uint32_t>;
          };
          Bits bits_;
        };
      """)

  def test_empty_group_is_fatal(self):
    with self.assertRaisesRegex(LayoutError, "declares no bit fields"):
      self._layouts("""
        class Foo : public HeapObject {
         public:
          struct Bits : BitFieldGroup<Bits, uint8_t> {};
          Bits bits_;
        };
      """)


class ParseDiagnosticsTest(unittest.TestCase):

  def test_error_and_note(self):
    tu = _INDEX.parse(
        "diagnostics.cc",
        args=["-std=c++20"],
        unsaved_files=[("diagnostics.cc", "void f(int);\nvoid g() { f(); }\n")])
    stderr = io.StringIO()
    with contextlib.redirect_stderr(stderr), self.assertRaises(
        SystemExit) as ctx:
      parse._reject_recovery_ast(tu)
    self.assertEqual(ctx.exception.code, 1)
    output = stderr.getvalue()
    self.assertIn("diagnostics.cc:2:12: error:", output)
    self.assertIn("diagnostics.cc:1:6: note:", output)
    self.assertNotIn("[metagen]", output)
    self.assertNotIn("SourceLocation", output)

  def test_valid_translation_unit(self):
    tu = _INDEX.parse(
        "diagnostics.cc", unsaved_files=[("diagnostics.cc", "int field;\n")])
    stderr = io.StringIO()
    with contextlib.redirect_stderr(stderr):
      parse._reject_recovery_ast(tu)
    self.assertEqual(stderr.getvalue(), "")


class FailureModeTest(unittest.TestCase):

  def test_missing_trusted_pointer_handle_alias_is_fatal(self):
    h = parse_cpp(
        """
      class Holder : public HeapObject {
       public:
        std::atomic<RenamedTrustedPointerHandle> handle_;
      };
    """,
        prelude=_PRELUDE.replace("TrustedPointerHandle",
                                 "RenamedTrustedPointerHandle"))
    field = next(_find_class(h, "Holder").type.get_fields())
    with self.assertRaisesRegex(LayoutError,
                                "missing TrustedPointerHandle declaration"):
      layout_extract._Extractor(h, _V8_ROOT)._storage_type_of(field, field.type)

  def test_torque_generated_base_is_fatal(self):
    for base in ("TorqueGeneratedFoo<Foo, HeapObject>", "Intermediate<Foo>"):
      with self.subTest(base=base):
        with self.assertRaisesRegex(LayoutError,
                                    "unexpected Torque-generated base"):
          extract_layouts(f"""
            template <typename D, typename P>
            class TorqueGeneratedFoo : public P {{}};
            template <typename D>
            class Intermediate : public TorqueGeneratedFoo<D, HeapObject> {{}};
            class Foo : public {base} {{}};
          """)

  def test_unknown_class_template_argument_is_fatal(self):
    with self.assertRaisesRegex(LayoutError, "unsupported class template"):
      extract_layouts("""
        template <typename T>
        class Wrapper : public HeapObject {};
        class Holder : public HeapObject {
         public:
          TaggedMember<Wrapper<Map>> wrapped_;
        };
      """)

  def test_unknown_member_type_is_fatal(self):
    with self.assertRaises(LayoutError) as ctx:
      extract_layouts("""
        class Bad : public HeapObject {
         public:
          void* raw_pointer_;
        };
      """)
    self.assertIn("unsupported member type", str(ctx.exception))

  def test_unknown_member_wrapper_is_fatal(self):
    for header in ("src/objects/tagged-field.h", "src/objects/new-wrapper.h"):
      with self.subTest(header=header):
        with self.assertRaisesRegex(LayoutError, "unsupported member class"):
          extract_layouts(
              """
            class Bad : public HeapObject {
             public:
              MysteryMember mystery_;
            };
          """, {header: "class MysteryMember { unsigned int handle_; };"})

  def test_unknown_struct_is_fatal(self):
    for name in ("ScoreMember", "CoverageInfoSlot"):
      with self.subTest(name=name):
        with self.assertRaisesRegex(LayoutError, "unsupported member class"):
          extract_layouts(f"""
            namespace other {{ struct {name} {{ int value; }}; }}
            class Foo : public HeapObject {{
             public:
              other::{name} value_;
            }};
          """)

  def test_unknown_compression_scheme_is_fatal(self):
    # Treating it as a plain tagged field would be wrong.
    with self.assertRaises(LayoutError) as ctx:
      extract_layouts("""
        class MysteryScheme;
        class Bad : public HeapObject {
         public:
          TaggedMember<Smi, MysteryScheme> slot_;
        };
      """)
    self.assertIn("unsupported compression scheme", str(ctx.exception))

  def test_unknown_compression_cage_is_fatal(self):
    with self.assertRaises(LayoutError) as ctx:
      extract_layouts("""
        class MysteryCage;
        class Bad : public HeapObject {
         public:
          TaggedMember<Smi, V8HeapCompressionSchemeImpl<MysteryCage>> slot_;
        };
      """)
    self.assertIn("unsupported compression cage", str(ctx.exception))

  def test_class_outside_hierarchy_is_fatal(self):
    with self.assertRaises(LayoutError) as ctx:
      h = parse_cpp("""
        class Orphan {
         public:
          uint32_t x_;
        };
      """)
      # Orphan does not derive from HeapObject and gets no layout.
      layout_extract._Extractor(h, "/nonexistent-v8-root").extract_class_layout(
          "Orphan", _find_class(h, "Orphan"), {})
    self.assertIn("no ancestor with an exported layout", str(ctx.exception))

  def test_unknown_annotation_passes_through(self):
    # Unknown annotations are kept. Torque checks them.
    layouts = extract_layouts("""
      class Bad : public HeapObject {
       public:
        [[clang::annotate("V8_TQ_BOGUS")]] uint32_t x_;
      };
    """)
    (x,) = layouts["Bad"].fields
    self.assertEqual([(a.name, a.arg) for a in x.annotations],
                     [("V8_TQ_BOGUS", None)])

  def test_malformed_annotation_payload_is_fatal(self):
    with self.assertRaises(LayoutError):
      extract_layouts("""
        class Bad : public HeapObject {
         public:
          [[clang::annotate("V8_TQ_TYPE(unclosed")]] uint32_t x_;
        };
      """)

  def test_repeated_annotation_is_fatal(self):
    with self.assertRaises(LayoutError):
      extract_layouts("""
        class Bad : public HeapObject {
         public:
          V8_TQ_NAME(a) V8_TQ_NAME(b) uint32_t x_;
        };
      """)


def extract_tagged_types(body: str, extra_headers=None, *, extra_args=()):
  h = parse_cpp(body, extra_headers, extra_args=extra_args)
  return {
      t.cpp_name.rsplit("::", 1)[-1]: t.type
      for t in layout_extract.extract_tagged_types(h)
  }


class TaggedTypeExtractionTest(unittest.TestCase):

  def test_unions_weak_maybe_weak_and_single_aliases(self):
    tagged = extract_tagged_types("""
      class HeapNumber : public HeapObject {};
      class JSObject : public HeapObject {};
      class JSProxy : public HeapObject {};
      class JSFunction : public JSObject {};
      class JSGeneratorObject : public JSObject {};

      using Zero = Smi;
      using NaN = HeapNumber;
      using Number = Union<Smi, HeapNumber>;
      using JSCallable = Union<JSFunction, JSObject, JSProxy>;
      using HeapObjectReference = MaybeWeak<HeapObject>;
      using WeakMap = Weak<Map>;
      // Nested UnionOf flattens JSCallable into atomic members.
      using PromiseReactionHandler =
          UnionOf<Undefined, JSGeneratorObject, JSCallable>;
      // Alias to a concrete HeapObject subclass.
      using PropertyDictionary = JSObject;

      // Non-tagged and non-v8::internal aliases must be skipped.
      struct PlainStruct { int x; };
      using PlainAlias = PlainStruct;
      using IntAlias = uint32_t;
      template <typename T, typename Base>
      class FixedIntegerArrayBase : public Base {};
      using FixedInt8Array = FixedIntegerArrayBase<uint8_t, HeapObject>;
      namespace detail {
      using HiddenUnion = Union<Smi, HeapNumber>;
      }
      namespace {
      using AnonUnion = Union<Smi, HeapNumber>;
      }
      class Holder : public HeapObject {
       public:
        using ClassScopedUnion = Union<Smi, HeapNumber>;
      };
    """)
    self.assertEqual(tagged["Zero"], named_type("Smi"))
    self.assertEqual(tagged["NaN"], named_type("HeapNumber"))
    self.assertEqual(tagged["PropertyDictionary"], named_type("JSObject"))
    self.assertEqual(
        tagged["Number"],
        layout_ir.union_type(named_type("Smi"), named_type("HeapNumber")))
    self.assertEqual(
        tagged["JSCallable"],
        layout_ir.union_type(
            named_type("JSFunction"), named_type("JSObject"),
            named_type("JSProxy")))
    self.assertEqual(
        tagged["HeapObjectReference"],
        layout_ir.union_type(
            named_type("HeapObject"),
            named_type("Weak", named_type("HeapObject"))))
    self.assertEqual(tagged["WeakMap"], named_type("Weak", named_type("Map")))
    self.assertEqual(
        tagged["PromiseReactionHandler"],
        layout_ir.union_type(
            named_type("Undefined"), named_type("JSGeneratorObject"),
            named_type("JSFunction"), named_type("JSObject"),
            named_type("JSProxy")))
    for skipped in ("PlainAlias", "IntAlias", "FixedInt8Array", "HiddenUnion",
                    "AnonUnion", "ClassScopedUnion"):
      self.assertNotIn(skipped, tagged)

  def test_readonly_alias_fails_closed(self):
    # ReadOnly<T> is rejected in field types, so a tagged alias of it is
    # rejected as well.
    with self.assertRaisesRegex(LayoutError, "unsupported class template"):
      extract_tagged_types("""
        template <typename T>
        class ReadOnly {};
        using ReadOnlyString = ReadOnly<String>;
      """)

  def test_normalize_type_specializations_and_expansion(self):
    tagged = extract_tagged_types("""
      class Object {};
      class FieldType {};
      class Module : public HeapObject {
       public:
        enum Status { kA, kB };
        template <typename T, Status... kStates>
        class InState {};
      };
      namespace detail {
      template <typename T>
      struct normalize_type {
        using type = T;
      };
      template <>
      struct normalize_type<Object> {
        using type = Union<Smi, HeapObject>;
      };
      template <>
      struct normalize_type<FieldType> {
        using type = Union<Smi, Map>;
      };
      // Partial specialization must be skipped.
      template <typename ModuleT, Module::Status kS1, Module::Status kS2>
      struct normalize_type<Module::InState<ModuleT, kS1, kS2>> {
        using type = Union<Module::InState<ModuleT, kS1>,
                           Module::InState<ModuleT, kS2>>;
      };
      }  // namespace detail

      // UnionOf<Object, MaybeObject> keeps Object in C++'s canonical Union<...>
      // because Object is a class; extraction must expand Object via
      // normalize_type and deduplicate.
      using AnyTaggedT = UnionOf<Object, Smi, HeapObject, Weak<HeapObject>>;
      using ObjectAlias = Object;
    """)
    self.assertEqual(
        tagged["Object"],
        layout_ir.union_type(named_type("Smi"), named_type("HeapObject")))
    self.assertEqual(tagged["FieldType"],
                     layout_ir.union_type(named_type("Smi"), named_type("Map")))
    self.assertEqual(
        tagged["AnyTaggedT"],
        layout_ir.union_type(
            named_type("Smi"), named_type("HeapObject"),
            named_type("Weak", named_type("HeapObject"))))
    self.assertEqual(tagged["ObjectAlias"], tagged["Object"])

  def test_included_files_cover_all_tu_headers(self):
    # A header without classes or tagged types (like maybe-object.h) must
    # also be in the depfile, so that adding a declaration to it re-runs
    # metagen.
    h = parse_cpp(
        "",
        extra_headers={
            "src/common/alias-a.h":
                "using JSPrototype = Union<HeapObject, Undefined>;",
            "src/objects/norm-b.h":
                "class FieldType;\n"
                "namespace detail {\n"
                "template <typename T> struct normalize_type { using type = T; };\n"
                "template <> struct normalize_type<FieldType> {\n"
                "  using type = Union<Smi, Map>;\n"
                "};\n"
                "}\n",
            "src/objects/empty-c.h":
                "// No extracted declarations yet.\n",
        })
    tagged = {
        t.cpp_name.rsplit("::", 1)[-1]: t.type
        for t in layout_extract.extract_tagged_types(h)
    }
    self.assertIn("JSPrototype", tagged)
    self.assertIn("FieldType", tagged)
    files = parse.included_files(h.tu, _V8_ROOT)
    self.assertIn(f"{_V8_ROOT}/src/common/alias-a.h", files)
    self.assertIn(f"{_V8_ROOT}/src/objects/norm-b.h", files)
    self.assertIn(f"{_V8_ROOT}/src/objects/empty-c.h", files)

  def test_weak_wrapping_normalized_union_is_fatal(self):
    with self.assertRaisesRegex(LayoutError, "wraps a non-atomic union type"):
      extract_tagged_types("""
        class Object {};
        namespace detail {
        template <typename T> struct normalize_type { using type = T; };
        template <> struct normalize_type<Object> {
          using type = Union<Smi, HeapObject>;
        };
        }
        using BadWeak = Weak<Object>;
      """)

  def test_normalize_type_referencing_normalized_is_fatal(self):
    for body in (
        """
          class A {};
          class B {};
          namespace detail {
          template <typename T> struct normalize_type { using type = T; };
          template <> struct normalize_type<A> { using type = B; };
          template <> struct normalize_type<B> { using type = A; };
          }
        """,
        """
          class A {};
          namespace detail {
          template <typename T> struct normalize_type { using type = T; };
          template <> struct normalize_type<A> { using type = A; };
          }
        """,
    ):
      with self.subTest(body=body):
        with self.assertRaisesRegex(LayoutError,
                                    "names a type that is itself normalized"):
          extract_tagged_types(body)


def _find_class(h, name):
  for cur in h.tu.cursor.walk_preorder():
    if cur.kind == cindex.CursorKind.CLASS_DECL and cur.spelling == name \
        and cur.is_definition():
      return cur
  raise AssertionError(f"class {name} not found")


if __name__ == "__main__":
  unittest.main()
