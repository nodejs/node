#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Tests for sandbox field offset generation."""

import os
import re
import sys
import unittest

_TOOLS = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
if _TOOLS not in sys.path:
  sys.path.insert(0, _TOOLS)

from metagen import instance_types as it  # noqa: E402
from metagen import layout_ir as ir  # noqa: E402
from metagen import sandbox_offsets  # noqa: E402


def _cls(name, base, **kwargs):
  return it.ClassInfo(
      name=name,
      base=base,
      position=f"{name.lower()}.h:1:1",
      is_abstract=kwargs.pop("abstract", False),
      has_same_instance_type_as_parent=kwargs.pop("same_type_as_parent", False),
      highest_within_parent=kwargs.pop("highest", False),
      lowest_within_parent=kwargs.pop("lowest", False),
      constraints=it.InstanceTypeConstraints(
          value=kwargs.pop("value", -1),
          num_flags_bits=kwargs.pop("flags_bits", -1)),
      no_auto_checker=kwargs.pop("no_auto_checker", False),
  )


def _tagged_field(cpp_name, offset, annotations=()):
  return ir.Field(
      cpp_name=cpp_name,
      cpp_type="TaggedMember<Object>",
      offset=offset,
      size=4,
      storage=ir.StorageType(kind="tagged", arg=ir.named_type("Object")),
      annotations=annotations,
  )


def _int_field(cpp_name, offset, size=4):
  return ir.Field(
      cpp_name=cpp_name,
      cpp_type=f"uint{size * 8}_t",
      offset=offset,
      size=size,
      storage=ir.StorageType(kind="int", width=size, is_signed=False),
  )


def _layout(name, base, base_size, size, fields=(), tail=None):
  return ir.ClassLayout(
      cpp_name=f"v8::internal::{name}",
      base_cpp_name=f"v8::internal::{base}" if base is not None else None,
      base_size=base_size,
      size=size,
      alignment=4,
      fields=tuple(fields),
      tail=tail,
  )


class SandboxOffsetsTest(unittest.TestCase):

  def _parse_instance_types(self, code):
    m = re.search(r"kInstanceTypes\[\]\s*=\s*\{(.*?)\};", code, flags=re.DOTALL)
    self.assertIsNotNone(m)
    return re.findall(r'\{"(\w+)",\s*(\w+)\}', m.group(1))

  def _parse_tables(self, code):
    tables = {}
    for m in re.finditer(
        r"static constexpr FieldOffsetEntry (\w+)\[\]\s*=\s*\{(.*?)\};",
        code,
        flags=re.DOTALL):
      tables[m.group(1)] = [
          (name, int(off))
          for name, off in re.findall(r'\{"(\w+)",\s*(\d+)\}', m.group(2))
      ]
    return tables

  def test_inheritance_tails_zero_padding_and_trusted_exclusion(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("TrustedObject", "HeapObject", abstract=True),
        _cls("BytecodeArray", "TrustedObject"),
        _cls("FixedArrayBase", "HeapObject", abstract=True),
        _cls("FixedArray", "FixedArrayBase"),
        _cls("HashTable", "FixedArray"),
        _cls("JSObject", "HeapObject"),
        _cls("JSArray", "JSObject"),
        _cls("EmptySubclass", "JSObject"),
        _cls("WasmNull", "HeapObject", no_auto_checker=True),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("map_", 0)]),
        _layout("TrustedObject", "HeapObject", 4, 4),
        _layout("BytecodeArray", "TrustedObject", 4, 8,
                [_int_field("len_", 4)]),
        _layout("FixedArrayBase", "HeapObject", 4, 8,
                [_int_field("length_", 4)]),
        _layout(
            "FixedArray",
            "FixedArrayBase",
            8,
            8,
            tail=ir.Tail(
                cpp_name="flexible_array_member_data_",
                cpp_element_type="TaggedMember<Object>",
                offset=8,
                element_size=4,
                element_storage=ir.StorageType(
                    kind="tagged", arg=ir.named_type("Object")),
                annotations=(ir.Annotation("V8_TQ_NAME", "objects"),),
            ),
        ),
        # HashTable is a class template and has no layout.
        _layout(
            "JSObject",
            "HeapObject",
            4,
            8,
            [
                ir.Field(
                    cpp_name="padding_0_",
                    cpp_type="char",
                    offset=4,
                    size=0,
                    storage=ir.StorageType(kind="int", width=1, is_signed=True),
                ),
                _tagged_field("elements_", 4),
            ],
        ),
        _layout("JSArray", "JSObject", 8, 12, [_tagged_field("length_", 8)]),
        _layout("EmptySubclass", "JSObject", 8, 8),
        _layout("WasmNull", "HeapObject", 4, 4),
    ]

    code = sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)

    # Instance types are sorted and exclude TrustedObject subclasses.
    it_entries = self._parse_instance_types(code)
    it_names = [name for name, _ in it_entries]
    self.assertEqual(it_names, sorted(it_names))
    self.assertNotIn("BYTECODE_ARRAY_TYPE", it_names)
    self.assertNotIn("case BYTECODE_ARRAY_TYPE:", code)
    self.assertIn("FIXED_ARRAY_TYPE", it_names)
    self.assertIn("HASH_TABLE_TYPE", it_names)
    self.assertIn("JS_ARRAY_TYPE", it_names)
    self.assertIn("EMPTY_SUBCLASS_TYPE", it_names)
    self.assertIn("WASM_NULL_TYPE", it_names)
    self.assertIn(
        "#if defined(V8_ENABLE_SANDBOX) && "
        "defined(V8_ENABLE_MEMORY_CORRUPTION_API)", code)
    self.assertIn("static_assert(IsSortedByName(kInstanceTypes));", code)
    self.assertIn("static_assert(IsSortedByName(kJSObjectFields));", code)

    # Field tables are sorted and deduplicated. They include inherited
    # fields and tails and omit zero-length padding.
    tables = self._parse_tables(code)
    self.assertNotIn("kBytecodeArrayFields", tables)
    self.assertEqual(tables["kJSObjectFields"], [("elements", 4), ("map", 0)])
    self.assertEqual(tables["kJSArrayFields"], [("elements", 4), ("length", 8),
                                                ("map", 0)])
    self.assertEqual(tables["kFixedArrayFields"], [("length", 4), ("map", 0),
                                                   ("objects", 8)])
    self.assertEqual(tables["kHeapObjectFields"], [("map", 0)])
    # EmptySubclass shares kJSObjectFields, HashTable shares kFixedArrayFields.
    self.assertNotIn("kEmptySubclassFields", tables)
    self.assertNotIn("kHashTableFields", tables)
    self.assertIn(
        "case EMPTY_SUBCLASS_TYPE:\n    case JS_OBJECT_TYPE:\n"
        "      return base::VectorOf(kJSObjectFields);", code)
    self.assertIn(
        "case FIXED_ARRAY_TYPE:\n    case HASH_TABLE_TYPE:\n"
        "      return base::VectorOf(kFixedArrayFields);", code)

  def test_string_types_and_aliases_and_js_api_range(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("Name", "HeapObject", abstract=True),
        _cls("String", "Name", abstract=True, flags_bits=7),
        _cls("BigIntBase", "HeapObject"),
        _cls("WeakArrayList", "HeapObject"),
        _cls("JSFunctionWithPrototype", "HeapObject"),
        _cls("JSApiObject", "HeapObject"),
        _cls("JSLastDummyApiObject", "JSApiObject"),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("map_", 0)]),
        _layout("Name", "HeapObject", 4, 8, [_int_field("raw_hash_field_", 4)]),
        _layout("String", "Name", 8, 12, [_int_field("length_", 8)]),
        _layout("SeqString", "String", 12, 12),
        _layout(
            "SeqOneByteString",
            "SeqString",
            12,
            12,
            tail=ir.Tail(
                cpp_name="flexible_array_member_data_",
                cpp_element_type="uint8_t",
                offset=12,
                element_size=1,
                element_storage=ir.StorageType(
                    kind="int", width=1, is_signed=False),
                annotations=(ir.Annotation("V8_TQ_NAME", "chars"),),
            ),
        ),
        _layout(
            "SeqTwoByteString",
            "SeqString",
            12,
            12,
            tail=ir.Tail(
                cpp_name="flexible_array_member_data_",
                cpp_element_type="uint16_t",
                offset=12,
                element_size=2,
                element_storage=ir.StorageType(
                    kind="int", width=2, is_signed=False),
                annotations=(ir.Annotation("V8_TQ_NAME", "chars"),),
            ),
        ),
        _layout("ConsString", "String", 12, 20,
                [_tagged_field("first_", 12),
                 _tagged_field("second_", 16)]),
        _layout("SlicedString", "String", 12, 20,
                [_tagged_field("parent_", 12),
                 _tagged_field("offset_", 16)]),
        _layout("ThinString", "String", 12, 16, [_tagged_field("actual_", 12)]),
        _layout("UncachedExternalString", "String", 12, 16,
                [_int_field("resource_", 12)]),
        _layout("ExternalString", "UncachedExternalString", 16, 20,
                [_int_field("resource_data_", 16)]),
        _layout("ExternalOneByteString", "ExternalString", 20, 20),
        _layout("ExternalTwoByteString", "ExternalString", 20, 20),
        _layout("BigIntBase", "HeapObject", 4, 8, [_int_field("bitfield_", 4)]),
        _layout("WeakArrayList", "HeapObject", 4, 8,
                [_int_field("capacity_", 4)]),
        _layout("JSFunctionWithPrototype", "HeapObject", 4, 8,
                [_tagged_field("prototype_or_initial_map_", 4)]),
        _layout("JSApiObject", "HeapObject", 4, 8,
                [_int_field("cpp_heap_wrappable_", 4)]),
        _layout("JSLastDummyApiObject", "JSApiObject", 8, 8),
    ]

    code = sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)
    it_names = [name for name, _ in self._parse_instance_types(code)]
    tables = self._parse_tables(code)

    # The instance type aliases are included and checked at compile time.
    self.assertIn("BIGINT_TYPE", it_names)
    self.assertIn("DEPENDENT_CODE_TYPE", it_names)
    self.assertIn("JS_FUNCTION_TYPE", it_names)
    self.assertIn("static_assert(BIGINT_TYPE == BIG_INT_BASE_TYPE);", code)
    self.assertIn("static_assert(DEPENDENT_CODE_TYPE == WEAK_ARRAY_LIST_TYPE);",
                  code)
    self.assertIn(
        "static_assert(JS_FUNCTION_TYPE == JS_FUNCTION_WITH_PROTOTYPE_TYPE);",
        code)
    self.assertIn("STRING_TYPE_LIST(COUNT_STRING_TYPE)", code)

    # Uncached external strings have resource but not resource_data.
    self.assertEqual(tables["kUncachedExternalStringFields"],
                     [("length", 8), ("map", 0), ("raw_hash_field", 4),
                      ("resource", 12)])
    self.assertEqual(tables["kExternalStringFields"], [("length", 8),
                                                       ("map", 0),
                                                       ("raw_hash_field", 4),
                                                       ("resource", 12),
                                                       ("resource_data", 16)])
    self.assertIn("case UNCACHED_EXTERNAL_ONE_BYTE_STRING_TYPE:", code)
    self.assertIn("case SEQ_ONE_BYTE_STRING_TYPE:", code)

    # The JSApiObject range is handled in `default:`, after the explicit
    # cases.
    self.assertIn(
        "    default:\n"
        "      if (instance_type >= FIRST_JS_API_OBJECT_TYPE &&\n"
        "          instance_type <= LAST_JS_API_OBJECT_TYPE) {\n"
        "        return base::VectorOf(kJSApiObjectFields);\n"
        "      }\n"
        "      return std::nullopt;", code)
    self.assertNotIn("case JS_API_OBJECT_TYPE:", code)
    self.assertNotIn("case JS_LAST_DUMMY_API_OBJECT_TYPE:", code)

  def test_js_api_subclass_not_shadowed_by_range_check(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("JSApiObject", "HeapObject"),
        _cls("JSSpecialApiObject", "JSApiObject"),
        _cls("JSLastDummyApiObject", "JSApiObject"),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("map_", 0)]),
        _layout("JSApiObject", "HeapObject", 4, 8,
                [_int_field("cpp_heap_wrappable_", 4)]),
        _layout("JSSpecialApiObject", "JSApiObject", 8, 12,
                [_tagged_field("extra_", 8)]),
        _layout("JSLastDummyApiObject", "JSApiObject", 8, 8),
    ]
    code = sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)
    case_pos = code.index("case JS_SPECIAL_API_OBJECT_TYPE:")
    default_pos = code.index("default:")
    range_pos = code.index("FIRST_JS_API_OBJECT_TYPE")
    self.assertLess(case_pos, default_pos)
    self.assertLess(default_pos, range_pos)

  def test_non_tail_v8_tq_name_override(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("Foo", "HeapObject"),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("map_", 0)]),
        _layout("Foo", "HeapObject", 4, 8, [
            _tagged_field(
                "raw_bar_",
                4,
                annotations=(ir.Annotation("V8_TQ_NAME", "renamed_bar"),),
            )
        ]),
    ]
    code = sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)
    tables = self._parse_tables(code)
    self.assertEqual(tables["kFooFields"], [("map", 0), ("renamed_bar", 4)])

  def test_empty_tree_and_empty_field_table_avoid_zero_length_arrays(self):
    code = sandbox_offsets.emit_sandbox_field_offsets(None, [])
    self.assertNotIn("kInstanceTypes[]", code)
    self.assertNotIn("IsSortedByName", code)
    self.assertIn("  return {};", code)

    tree = it.assign_instance_types([_cls("Empty", None)])
    layouts = [_layout("Empty", None, 0, 0)]
    code = sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)
    self.assertNotIn("kEmptyFields[]", code)
    self.assertIn(
        "case EMPTY_TYPE:\n      return base::Vector<const FieldOffsetEntry>{};",
        code)

  def test_error_unqualified_cpp_name(self):
    layouts = [
        ir.ClassLayout(
            cpp_name="other::HeapObject",
            base_cpp_name=None,
            base_size=0,
            size=0,
            alignment=4,
            fields=(),
        )
    ]
    with self.assertRaisesRegex(ValueError, r"v8::internal::-qualified"):
      sandbox_offsets.emit_sandbox_field_offsets(None, layouts)

  def test_error_empty_field_name(self):
    tree = it.assign_instance_types([_cls("HeapObject", None)])
    layouts = [_layout("HeapObject", None, 0, 4, [_tagged_field("___", 0)])]
    with self.assertRaisesRegex(ValueError, r"empty field name"):
      sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)

  def test_error_duplicate_field_across_inheritance(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("Child", "HeapObject"),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("foo_", 0)]),
        _layout("Child", "HeapObject", 4, 8, [_tagged_field("foo_", 4)]),
    ]
    with self.assertRaisesRegex(
        ValueError, r"duplicate field name 'foo'.*HeapObject.*Child"):
      sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)

  def test_error_duplicate_tail_field_name(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("Child", "HeapObject"),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("objects_", 0)]),
        _layout(
            "Child",
            "HeapObject",
            4,
            4,
            tail=ir.Tail(
                cpp_name="flexible_array_member_data_",
                cpp_element_type="TaggedMember<Object>",
                offset=4,
                element_size=4,
                element_storage=ir.StorageType(
                    kind="tagged", arg=ir.named_type("Object")),
                annotations=(ir.Annotation("V8_TQ_NAME", "objects"),),
            ),
        ),
    ]
    with self.assertRaisesRegex(
        ValueError, r"duplicate tail field name 'objects'.*HeapObject.*Child"):
      sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)

  def test_error_missing_layout(self):
    tree = it.assign_instance_types([_cls("Orphan", None)])
    with self.assertRaisesRegex(ValueError, r"has no C\+\+ layout"):
      sandbox_offsets.emit_sandbox_field_offsets(tree, [])

  def test_error_trusted_outside_trusted_subtree(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("SneakyTrusted", "HeapObject"),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("map_", 0)]),
        _layout("TrustedObject", "HeapObject", 4, 4),
        _layout("SneakyTrusted", "TrustedObject", 4, 4),
    ]
    with self.assertRaisesRegex(ValueError,
                                r"trusted class SneakyTrusted reached outside"):
      sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)

  def test_error_missing_string_layout(self):
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("map_", 0)]),
        _layout("String", "HeapObject", 4, 8, [_int_field("length_", 4)]),
    ]
    with self.assertRaisesRegex(ValueError, r"references missing layout"):
      sandbox_offsets.emit_sandbox_field_offsets(None, layouts)

  def test_error_js_last_dummy_api_object_layout_mismatch(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("JSApiObject", "HeapObject"),
        _cls("JSLastDummyApiObject", "JSApiObject"),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("map_", 0)]),
        _layout("JSApiObject", "HeapObject", 4, 8,
                [_int_field("cpp_heap_wrappable_", 4)]),
        _layout("JSLastDummyApiObject", "JSApiObject", 8, 12,
                [_int_field("unexpected_", 8)]),
    ]
    with self.assertRaisesRegex(
        ValueError, r"JS_LAST_DUMMY_API_OBJECT_TYPE layout differs"):
      sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)

  def test_error_unexpected_flag_encoded_class(self):
    tree = it.assign_instance_types([
        _cls("HeapObject", None, abstract=True),
        _cls("FlagEncoded", "HeapObject", abstract=True, flags_bits=3),
    ])
    layouts = [
        _layout("HeapObject", None, 0, 4, [_tagged_field("map_", 0)]),
        _layout("FlagEncoded", "HeapObject", 4, 4),
    ]
    with self.assertRaisesRegex(ValueError, r"flag-encoded instance types"):
      sandbox_offsets.emit_sandbox_field_offsets(tree, layouts)


if __name__ == "__main__":
  unittest.main()
