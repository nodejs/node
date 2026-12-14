// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <json/json.h>

#include "src/objects/hash-table-inl.h"
#include "src/objects/js-collection-inl.h"
#include "src/objects/script-inl.h"
#include "src/profiler/heap-profiler.h"
#include "src/profiler/heap-snapshot-generator.h"
#include "test/unittests/profiler/heap-snapshot-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/canonical-types.h"
#include "src/wasm/struct-types.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-objects-inl.h"
#include "src/wasm/wasm-value.h"
#include "test/common/flag-utils.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8::internal {

template <typename TMixin>
class WithHeapSnapshot : public TMixin {
 public:
  HeapSnapshot* TakeHeapSnapshot() {
    HeapProfiler* heap_profiler = TMixin::i_isolate()->heap()->heap_profiler();
    v8::HeapProfiler::HeapSnapshotOptions options;
    return heap_profiler->TakeSnapshot(options);
  }

  const Json::Value TakeHeapSnapshotJson() {
    HeapProfiler* heap_profiler = TMixin::i_isolate()->heap()->heap_profiler();
    v8::HeapProfiler::HeapSnapshotOptions options;
    std::string raw_json = heap_profiler->TakeSnapshotToString(options);

    Json::Value root;
    Json::CharReaderBuilder builder;
    const std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    CHECK(reader->parse(raw_json.c_str(), raw_json.c_str() + raw_json.size(),
                        &root, nullptr));
    return root;
  }

  void ExpectLocation(const HeapSnapshot* snapshot, const HeapEntry* entry,
                      std::optional<int> expected_line) {
    const EntrySourceLocation* loc = nullptr;
    for (const auto& entry_loc : snapshot->locations()) {
      if (entry_loc.entry_index == entry->index()) {
        loc = &entry_loc;
        break;
      }
    }
    if (expected_line.has_value()) {
      ASSERT_NE(nullptr, loc);
      EXPECT_EQ(expected_line.value(), loc->line);
    } else {
      EXPECT_EQ(nullptr, loc);
    }
  }

 protected:
  void TestMergedWrapperNode(v8::HeapProfiler::HeapSnapshotMode snapshot_mode);
};

using HeapSnapshotTest = WithHeapSnapshot<TestWithContext>;

TEST_F(HeapSnapshotTest, Empty) {
  Json::Value root = TakeHeapSnapshotJson();

  Json::Value meta = root["snapshot"]["meta"];
  CHECK_EQ(meta["node_fields"].size(), meta["node_types"].size());
  CHECK_EQ(meta["edge_fields"].size(), meta["edge_types"].size());
}

TEST_F(HeapSnapshotTest, StringTableRootsAreWeak) {
  HeapSnapshot* snapshot = TakeHeapSnapshot();
  const HeapEntry* string_table_entry =
      snapshot->gc_subroot(Root::kStringTable);
  ASSERT_NE(nullptr, string_table_entry);
  ASSERT_GT(string_table_entry->children_count(), 0);
  // All edges from the string table should be weak.
  for (int i = 0; i < string_table_entry->children_count(); ++i) {
    const HeapGraphEdge* edge = string_table_entry->child(i);
    EXPECT_EQ(HeapGraphEdge::kWeak, edge->type());
  }
}

namespace {}  // namespace

TEST_F(HeapSnapshotTest, PositionOnSharedFunctionInfo) {
  RunJS(
      "globalThis.lazy = function lazy(x) { return x - 1; }\n"
      "globalThis.compiled = function compiled(x) { ()=>x; return x + 1; }\n"
      "compiled(1)");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* compiled = nullptr;
  const HeapEntry* lazy = nullptr;
  for (const HeapEntry& entry : snapshot->entries()) {
    if (entry.type() == HeapEntry::kClosure) {
      if (strcmp(entry.name(), "compiled") == 0) {
        compiled = &entry;
      } else if (strcmp(entry.name(), "lazy") == 0) {
        lazy = &entry;
      }
    }
  }
  CHECK_NOT_NULL(compiled);
  CHECK_NOT_NULL(lazy);

  // Find references to shared function info.
  const HeapGraphEdge* compiled_sfi_edge = GetNamedEdge(*compiled, "shared");
  CHECK_NOT_NULL(compiled_sfi_edge);
  const HeapEntry* compiled_sfi = compiled_sfi_edge->to();

  const HeapGraphEdge* lazy_sfi_edge = GetNamedEdge(*lazy, "shared");
  CHECK_NOT_NULL(lazy_sfi_edge);
  const HeapEntry* lazy_sfi = lazy_sfi_edge->to();

  // Check that start_position and end_position edges exist on compiled_sfi.
  std::optional<int> start_position =
      GetIntEdge(compiled_sfi, "start_position");
  EXPECT_TRUE(start_position.has_value());
  EXPECT_EQ(92, start_position.value());

  std::optional<int> end_position = GetIntEdge(compiled_sfi, "end_position");
  EXPECT_TRUE(end_position.has_value());
  EXPECT_EQ(120, end_position.value());

  std::optional<int> lazy_start_position =
      GetIntEdge(lazy_sfi, "start_position");
  EXPECT_TRUE(lazy_start_position.has_value());
  EXPECT_EQ(31, lazy_start_position.value());

  std::optional<int> lazy_end_position = GetIntEdge(lazy_sfi, "end_position");
  EXPECT_TRUE(lazy_end_position.has_value());
  EXPECT_EQ(52, lazy_end_position.value());
}

TEST_F(HeapSnapshotTest, ContextGroupingByScopeInfo) {
  RunJS(
      "function factory() {\n"
      "  let x = 1;\n"
      "  return function closure() { return x; };\n"
      "}\n"
      "globalThis.f1 = factory();\n"
      "globalThis.f2 = factory();\n");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* closure = nullptr;
  for (const HeapEntry& entry : snapshot->entries()) {
    if (entry.type() == HeapEntry::kClosure &&
        strcmp(entry.name(), "closure") == 0) {
      closure = &entry;
      break;
    }
  }
  ASSERT_NE(nullptr, closure);

  const HeapGraphEdge* context_edge = GetNamedEdge(*closure, "context");
  ASSERT_NE(nullptr, context_edge);
  const HeapEntry* context_entry = context_edge->to();

  const HeapGraphEdge* scope_info_edge =
      GetNamedEdge(*context_entry, "scope_info");
  ASSERT_NE(nullptr, scope_info_edge);
  const HeapEntry* scope_info_entry = scope_info_edge->to();

  char expected_name[100];
  snprintf(expected_name, sizeof(expected_name), "system / Context / scope @%u",
           scope_info_entry->id());

  int count = 0;
  for (const HeapEntry& entry : snapshot->entries()) {
    if (strcmp(entry.name(), expected_name) == 0) {
      count++;
    }
  }
  EXPECT_EQ(count, 2);
}

TEST_F(HeapSnapshotTest, ScopeInfoProperties) {
  RunJS(
      "globalThis.f = function f_func(a, b) {\n"
      "  let x = a + b;\n"
      "  globalThis.g = function g_func(p1) { return x + p1; };\n"
      "}\n"
      "f(1, 2);\n"
      "g(3);");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* g_closure = nullptr;
  const HeapEntry* f_closure = nullptr;
  for (const HeapEntry& entry : snapshot->entries()) {
    if (entry.type() == HeapEntry::kClosure) {
      if (strcmp(entry.name(), "g_func") == 0) {
        g_closure = &entry;
      } else if (strcmp(entry.name(), "f_func") == 0) {
        f_closure = &entry;
      }
    }
  }
  ASSERT_NE(nullptr, g_closure);
  ASSERT_NE(nullptr, f_closure);

  // Check g_func's ScopeInfo
  {
    const HeapGraphEdge* sfi_edge = GetNamedEdge(*g_closure, "shared");
    ASSERT_NE(nullptr, sfi_edge);
    const HeapEntry* sfi = sfi_edge->to();

    const HeapGraphEdge* scope_info_edge =
        GetNamedEdge(*sfi, "name_or_scope_info");
    ASSERT_NE(nullptr, scope_info_edge);
    const HeapEntry* scope_info = scope_info_edge->to();

    std::optional<int> scope_type = GetIntEdge(scope_info, "scope_type");
    ASSERT_TRUE(scope_type.has_value());
    EXPECT_EQ(v8::internal::FUNCTION_SCOPE, scope_type.value());

    const HeapGraphEdge* scope_type_name_edge =
        GetNamedEdge(*scope_info, "scope_type_name");
    ASSERT_NE(nullptr, scope_type_name_edge);
    EXPECT_STREQ("FUNCTION_SCOPE", scope_type_name_edge->to()->name());

    std::optional<int> scope_id = GetIntEdge(scope_info, "scope_id");
    ASSERT_TRUE(scope_id.has_value());
    // scope id is the start position of that scope. So needs to be updated when
    // the script changes.
    EXPECT_EQ(88, scope_id.value());

    std::optional<int> parameter_count =
        GetIntEdge(scope_info, "parameter_count");
    ASSERT_TRUE(parameter_count.has_value());
    EXPECT_EQ(1, parameter_count.value());

    std::optional<int> start_position =
        GetIntEdge(scope_info, "start_position");
    ASSERT_TRUE(start_position.has_value());
    EXPECT_EQ(88, start_position.value());

    std::optional<int> end_position = GetIntEdge(scope_info, "end_position");
    ASSERT_TRUE(end_position.has_value());
    EXPECT_EQ(111, end_position.value());

    std::optional<int> context_local_count =
        GetIntEdge(scope_info, "context_local_count");
    ASSERT_TRUE(context_local_count.has_value());
    EXPECT_EQ(0, context_local_count.value());

    // Check outer_scope_info points from g's ScopeInfo to f's ScopeInfo
    const HeapGraphEdge* f_sfi_edge = GetNamedEdge(*f_closure, "shared");
    ASSERT_NE(nullptr, f_sfi_edge);
    const HeapEntry* f_scope_info =
        GetNamedEdge(*f_sfi_edge->to(), "name_or_scope_info")->to();

    const HeapGraphEdge* outer_edge =
        GetNamedEdge(*scope_info, "outer_scope_info");
    ASSERT_NE(nullptr, outer_edge);
    EXPECT_EQ(f_scope_info, outer_edge->to());
  }

  // Check f_func's ScopeInfo
  {
    const HeapGraphEdge* sfi_edge = GetNamedEdge(*f_closure, "shared");
    ASSERT_NE(nullptr, sfi_edge);
    const HeapEntry* sfi = sfi_edge->to();

    const HeapGraphEdge* scope_info_edge =
        GetNamedEdge(*sfi, "name_or_scope_info");
    ASSERT_NE(nullptr, scope_info_edge);
    const HeapEntry* scope_info = scope_info_edge->to();

    std::optional<int> scope_type = GetIntEdge(scope_info, "scope_type");
    ASSERT_TRUE(scope_type.has_value());
    EXPECT_EQ(v8::internal::FUNCTION_SCOPE, scope_type.value());

    const HeapGraphEdge* scope_type_name_edge =
        GetNamedEdge(*scope_info, "scope_type_name");
    ASSERT_NE(nullptr, scope_type_name_edge);
    EXPECT_STREQ("FUNCTION_SCOPE", scope_type_name_edge->to()->name());

    std::optional<int> scope_id = GetIntEdge(scope_info, "scope_id");
    ASSERT_TRUE(scope_id.has_value());
    // scope id is the start position of that scope. So needs to be updated when
    // the script changes.
    EXPECT_EQ(30, scope_id.value());

    std::optional<int> parameter_count =
        GetIntEdge(scope_info, "parameter_count");
    ASSERT_TRUE(parameter_count.has_value());
    EXPECT_EQ(2, parameter_count.value());

    std::optional<int> start_position =
        GetIntEdge(scope_info, "start_position");
    ASSERT_TRUE(start_position.has_value());
    EXPECT_EQ(30, start_position.value());

    std::optional<int> end_position = GetIntEdge(scope_info, "end_position");
    ASSERT_TRUE(end_position.has_value());
    EXPECT_EQ(114, end_position.value());

    std::optional<int> context_local_count =
        GetIntEdge(scope_info, "context_local_count");
    ASSERT_TRUE(context_local_count.has_value());
  }
}

TEST_F(HeapSnapshotTest, RemovedObjectIsDroppedFromHeapObjectsMapOnGC) {
  v8_flags.heap_snapshot_on_gc.Set(0);
  v8_flags.heap_snapshot_path.Set("/dev/null");

  HeapProfiler* heap_profiler = i_isolate()->heap()->heap_profiler();
  Factory* factory = i_isolate()->factory();
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(
      i_isolate()->heap());

  Address tracked_address;
  SnapshotObjectId tracked_id;
  {
    HandleScope scope(i_isolate());
    IndirectHandle<JSObject> tracked =
        factory->NewJSObject(i_isolate()->object_function());

    InvokeMajorGC();
    tracked_address = tracked->address();
    tracked_id = heap_profiler->GetSnapshotObjectId(tracked);

    EXPECT_NE(v8::HeapProfiler::kUnknownObjectId, tracked_id);
    EXPECT_EQ(tracked_id,
              heap_profiler->heap_object_map()->FindEntry(tracked_address));
  }

  InvokeMajorGC();
  EXPECT_FALSE(heap_profiler->heap_object_map()->ContainsEntryWithIdForTesting(
      tracked_id));
  EXPECT_EQ(v8::HeapProfiler::kUnknownObjectId,
            heap_profiler->heap_object_map()->FindEntry(tracked_address));
}

TEST_F(HeapSnapshotTest,
       RemovedObjectIsDroppedFromHeapObjectsMapOnTakeHeapSnapshot) {
  HeapProfiler* heap_profiler = i_isolate()->heap()->heap_profiler();
  Factory* factory = i_isolate()->factory();
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(
      i_isolate()->heap());

  Address tracked_address;
  SnapshotObjectId tracked_id;
  {
    HandleScope scope(i_isolate());
    IndirectHandle<JSObject> tracked =
        factory->NewJSObject(i_isolate()->object_function());

    TakeHeapSnapshot();
    tracked_address = tracked->address();
    tracked_id = heap_profiler->GetSnapshotObjectId(tracked);

    EXPECT_NE(v8::HeapProfiler::kUnknownObjectId, tracked_id);
    EXPECT_EQ(tracked_id,
              heap_profiler->heap_object_map()->FindEntry(tracked_address));
  }

  TakeHeapSnapshot();
  EXPECT_FALSE(heap_profiler->heap_object_map()->ContainsEntryWithIdForTesting(
      tracked_id));
  EXPECT_EQ(v8::HeapProfiler::kUnknownObjectId,
            heap_profiler->heap_object_map()->FindEntry(tracked_address));
}

TEST_F(HeapSnapshotTest, StringProperties) {
  v8_flags.heap_snapshot_string_limit.Set(512);
  // Re-initialize StringsStorage to pick up the new flag value.
  i_isolate()->heap()->heap_profiler()->DeleteAllSnapshots();

  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  Handle<String> one_byte_str = factory->NewStringFromAsciiChecked("abc");

  base::uc16 two_byte_chars[] = {'a', 'b', 'c', 0x1234};
  Handle<String> two_byte_str =
      factory
          ->NewStringFromTwoByte(base::Vector<const base::uc16>(
              two_byte_chars, arraysize(two_byte_chars)))
          .ToHandleChecked();

  std::vector<uint8_t> long_chars(600, 'a');
  Handle<String> truncated_str =
      factory
          ->NewStringFromOneByte(
              base::Vector<const uint8_t>(long_chars.data(), long_chars.size()))
          .ToHandleChecked();

  std::vector<uint8_t> cons_chars_a(100, 'a');
  std::vector<uint8_t> cons_chars_b(100, 'b');
  Handle<String> cons_part_a =
      factory
          ->NewStringFromOneByte(base::Vector<const uint8_t>(
              cons_chars_a.data(), cons_chars_a.size()))
          .ToHandleChecked();
  Handle<String> cons_part_b =
      factory
          ->NewStringFromOneByte(base::Vector<const uint8_t>(
              cons_chars_b.data(), cons_chars_b.size()))
          .ToHandleChecked();
  Handle<String> cons_str =
      factory->NewConsString(cons_part_a, cons_part_b).ToHandleChecked();

  Handle<String> sliced_parent =
      factory->NewStringFromAsciiChecked("abcdefghijklmnopqrstuvwxyz");
  Handle<String> sliced_str = factory->NewProperSubString(sliced_parent, 2, 17);

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* one_byte = GetEntryFor(i_isolate(), snapshot, *one_byte_str);
  const HeapEntry* two_byte = GetEntryFor(i_isolate(), snapshot, *two_byte_str);
  const HeapEntry* truncated =
      GetEntryFor(i_isolate(), snapshot, *truncated_str);
  const HeapEntry* cons = GetEntryFor(i_isolate(), snapshot, *cons_str);
  const HeapEntry* sliced = GetEntryFor(i_isolate(), snapshot, *sliced_str);

  ASSERT_NE(nullptr, one_byte);
  EXPECT_EQ(3, GetIntEdge(one_byte, "length"));
  EXPECT_FALSE(GetBoolEdge(one_byte, "truncated").has_value());
  EXPECT_FALSE(GetIntEdge(one_byte, "hash").has_value());
  EXPECT_FALSE(GetBoolEdge(one_byte, "two_byte_representation").has_value());

  ASSERT_NE(nullptr, two_byte);
  EXPECT_EQ(4, GetIntEdge(two_byte, "length"));
  EXPECT_FALSE(GetIntEdge(two_byte, "hash").has_value());
  EXPECT_TRUE(GetBoolEdge(two_byte, "two_byte_representation").value());

  ASSERT_NE(nullptr, truncated);
  EXPECT_EQ(600, GetIntEdge(truncated, "length"));
  EXPECT_TRUE(GetBoolEdge(truncated, "truncated").value());
  std::optional<int> hash = GetIntEdge(truncated, "hash");
  EXPECT_TRUE(hash.has_value());
  EXPECT_EQ(static_cast<int>(truncated_str->EnsureHash()), hash.value());
  EXPECT_EQ(512u, strlen(truncated->name()));

  ASSERT_NE(nullptr, cons);
  EXPECT_EQ(200, GetIntEdge(cons, "length"));
  EXPECT_FALSE(GetIntEdge(cons, "hash").has_value());
  EXPECT_EQ(HeapEntry::kConsString, cons->type());
  EXPECT_TRUE(HasNamedEdge(*cons, "first"));
  EXPECT_TRUE(HasNamedEdge(*cons, "second"));

  ASSERT_NE(nullptr, sliced);
  EXPECT_EQ(15, GetIntEdge(sliced, "length"));
  EXPECT_FALSE(GetIntEdge(sliced, "hash").has_value());
  EXPECT_EQ(HeapEntry::kSlicedString, sliced->type());
  EXPECT_TRUE(HasNamedEdge(*sliced, "parent"));
}

TEST_F(HeapSnapshotTest, SlicedStringOffset) {
  if (!v8_flags.string_slices) return;
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  Handle<String> parent =
      factory->NewStringFromAsciiChecked("abcdefghijklmnopqrstuvwxyz");
  Handle<String> sliced = factory->NewProperSubString(parent, 5, 20);

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  // The value of a sliced string can be reconstructed from its parent, offset
  // and length.
  const HeapEntry* entry = GetEntryFor(i_isolate(), snapshot, *sliced);
  ASSERT_NE(nullptr, entry);
  EXPECT_EQ(HeapEntry::kSlicedString, entry->type());
  EXPECT_TRUE(HasNamedEdge(*entry, "parent"));
  EXPECT_EQ(5, GetIntEdge(entry, "offset"));
  EXPECT_EQ(15, GetIntEdge(entry, "length"));
}

TEST_F(HeapSnapshotTest, ScriptName) {
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Context> context = v8_context();

  // 1. Anonymous script
  RunJS("const anonymous_script_var = 1;");

  // 2. Named script
  v8::Local<v8::String> source = NewString("const named_script_var = 2;");
  v8::Local<v8::String> origin_url = NewString("foo.js");
  v8::Local<v8::Script> v8_script =
      CompileWithOrigin(source, origin_url, false);
  std::ignore = v8_script->Run(context);

  // Extract the internal Script object for the named script.
  i::Handle<i::JSFunction> fun = v8::Utils::OpenHandle(*v8_script);
  Tagged<Object> script_obj = fun->shared()->script();
  ASSERT_TRUE(IsScript(script_obj));
  Tagged<Script> script = Cast<Script>(script_obj);

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  // Verify the named Script entry in the snapshot.
  const HeapEntry* entry = GetEntryFor(i_isolate(), snapshot, script);
  ASSERT_NE(nullptr, entry);
  EXPECT_EQ(HeapEntry::kCode, entry->type());
  EXPECT_STREQ("system / Script / foo.js", entry->name());

  // Verify that at least one anonymous Script entry exists.
  const HeapEntry* anonymous_entry =
      GetEntryByName(snapshot, "system / Script");
  ASSERT_NE(nullptr, anonymous_entry);
  EXPECT_EQ(HeapEntry::kCode, anonymous_entry->type());
}

TEST_F(HeapSnapshotTest, LongScriptName) {
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Context> context = v8_context();

  // Set string limit to unlimited to allow very long names.
  v8_flags.heap_snapshot_string_limit.Set(0);
  // Re-initialize StringsStorage to pick up the new flag value.
  i_isolate()->heap()->heap_profiler()->DeleteAllSnapshots();

  // Create a 5000-character script name.
  std::string long_name_str(5000, 'a');
  v8::Local<v8::String> source = NewString("const long_script_var = 3;");
  v8::Local<v8::String> origin_url = NewString(long_name_str.c_str());
  v8::Local<v8::Script> v8_script =
      CompileWithOrigin(source, origin_url, false);
  std::ignore = v8_script->Run(context);

  // Extract the internal Script object.
  i::Handle<i::JSFunction> fun = v8::Utils::OpenHandle(*v8_script);
  Tagged<Object> script_obj = fun->shared()->script();
  ASSERT_TRUE(IsScript(script_obj));
  Tagged<Script> script = Cast<Script>(script_obj);

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  // Verify the Script entry in the snapshot.
  const HeapEntry* entry = GetEntryFor(i_isolate(), snapshot, script);
  ASSERT_NE(nullptr, entry);
  EXPECT_EQ(HeapEntry::kCode, entry->type());

  // The name should start with the prefix, but be truncated to 4095 characters.
  std::string expected_prefix = "system / Script / ";
  EXPECT_EQ(0, strncmp(entry->name(), expected_prefix.c_str(),
                       expected_prefix.length()));
  EXPECT_EQ(4095u, strlen(entry->name()));
  // It should NOT be the raw format string.
  EXPECT_STRNE("%s / %s", entry->name());
}

TEST_F(HeapSnapshotTest, EphemeronHashTableEdges) {
  HandleScope scope(i_isolate());

  v8::Local<v8::Value> weak_map_val =
      RunJS("const weak_map = new WeakMap(); weak_map");
  v8::Local<v8::Value> key_val = RunJS("const key = {name: 'my_key'}; key");
  v8::Local<v8::Value> val_val = RunJS("const val = {name: 'my_val'}; val");

  Handle<JSWeakMap> weak_map =
      Cast<JSWeakMap>(v8::Utils::OpenHandle(*weak_map_val));
  Handle<JSObject> key = Cast<JSObject>(v8::Utils::OpenHandle(*key_val));
  Handle<JSObject> val = Cast<JSObject>(v8::Utils::OpenHandle(*val_val));

  RunJS("weak_map.set(key, val);");

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* weak_map_entry =
      GetEntryFor(i_isolate(), snapshot, *weak_map);
  const HeapEntry* key_entry = GetEntryFor(i_isolate(), snapshot, *key);
  const HeapEntry* val_entry = GetEntryFor(i_isolate(), snapshot, *val);

  ASSERT_NE(nullptr, weak_map_entry);
  ASSERT_NE(nullptr, key_entry);
  ASSERT_NE(nullptr, val_entry);

  // The WeakMap has 3 edges: map + proto + table.
  EXPECT_EQ(3, weak_map_entry->children_count());
  EXPECT_EQ(nullptr, FindFirstEdgeTo(*weak_map_entry, *key_entry));
  EXPECT_EQ(nullptr, FindFirstEdgeTo(*weak_map_entry, *val_entry));

  Tagged<EphemeronHashTable> table =
      Cast<EphemeronHashTable>(weak_map->table());
  const HeapEntry* table_entry = GetEntryFor(i_isolate(), snapshot, table);
  ASSERT_NE(nullptr, table_entry);

  // There should be exactly 2 edges: 1) the map and 2) the ephemeron edge from
  // table -> value.
  EXPECT_EQ(2, table_entry->children_count());

  // Verify that there are NO edges from table to key.
  const HeapGraphEdge* table_to_key_edge =
      FindFirstEdgeTo(*table_entry, *key_entry);
  EXPECT_EQ(nullptr, table_to_key_edge);

  std::string expected_name =
      " / part of key (" + std::string(key_entry->name()) + " @" +
      std::to_string(key_entry->id()) + ") -> value (" +
      std::string(val_entry->name()) + " @" + std::to_string(val_entry->id()) +
      ") pair in WeakMap (table @" + std::to_string(table_entry->id()) + ")";

  // Verify that the only edge from table to val is the ephemeron edge.
  const HeapGraphEdge* table_to_val_edge =
      FindFirstEdgeTo(*table_entry, *val_entry);
  ASSERT_NE(nullptr, table_to_val_edge);
  EXPECT_EQ(HeapGraphEdge::kInternal, table_to_val_edge->type());
  EXPECT_TRUE(
      std::string_view(table_to_val_edge->name()).ends_with(expected_name));

  // Verify that the edge from key to val is the ephemeron edge.
  const HeapGraphEdge* key_to_val_edge =
      FindFirstEdgeTo(*key_entry, *val_entry);
  ASSERT_NE(nullptr, key_to_val_edge);
  EXPECT_EQ(HeapGraphEdge::kInternal, key_to_val_edge->type());
  EXPECT_TRUE(
      std::string_view(key_to_val_edge->name()).ends_with(expected_name));
}

#if V8_CAN_CREATE_SHARED_HEAP_BOOL && !COMPRESS_POINTERS_IN_MULTIPLE_CAGES_BOOL
using HeapSnapshotSharedHeapTest = TestJSSharedMemoryWithIsolate;

TEST_F(HeapSnapshotSharedHeapTest, ClientIsolateSnapshot) {
  IsolateWrapper isolate_wrapper(kNoCounters, false);
  v8::Isolate* client_isolate = isolate_wrapper.isolate();
  Isolate* i_client_isolate = reinterpret_cast<Isolate*>(client_isolate);
  EXPECT_FALSE(i_client_isolate->is_shared_space_isolate());

  v8::Isolate::Scope isolate_scope(client_isolate);
  HandleScope handle_scope(i_client_isolate);
  v8::Local<v8::Context> context = v8::Context::New(client_isolate);
  v8::Context::Scope context_scope(context);

  i_client_isolate->factory()->NewFixedArray(10, AllocationType::kSharedOld);

  HeapProfiler* heap_profiler = i_client_isolate->heap()->heap_profiler();
  v8::HeapProfiler::HeapSnapshotOptions options;
  HeapSnapshot* snapshot = heap_profiler->TakeSnapshot(options);

  ASSERT_NE(nullptr, snapshot);
  EXPECT_GT(snapshot->entries().size(), 0u);
}

TEST_F(HeapSnapshotSharedHeapTest, MainIsolateSnapshot) {
  EXPECT_TRUE(i_isolate()->is_shared_space_isolate());

  HandleScope handle_scope(i_isolate());
  v8::Local<v8::Context> context = v8::Context::New(v8_isolate());
  v8::Context::Scope context_scope(context);

  i_isolate()->factory()->NewFixedArray(10, AllocationType::kSharedOld);

  HeapProfiler* heap_profiler = i_isolate()->heap()->heap_profiler();
  v8::HeapProfiler::HeapSnapshotOptions options;
  HeapSnapshot* snapshot = heap_profiler->TakeSnapshot(options);

  ASSERT_NE(nullptr, snapshot);
  EXPECT_GT(snapshot->entries().size(), 0u);
}
#endif  // V8_CAN_CREATE_SHARED_HEAP_BOOL &&
        // !COMPRESS_POINTERS_IN_MULTIPLE_CAGES_BOOL

TEST_F(HeapSnapshotTest, ScriptMetadata) {
  v8::HandleScope handle_scope(v8_isolate());

  // Compile a script.
  v8::Local<v8::String> source = NewString("var a = 1;");
  v8::ScriptOrigin origin(NewString("test-script.js"));
  v8::Local<v8::Script> script =
      v8::Script::Compile(context(), source, &origin).ToLocalChecked();
  script->Run(context()).ToLocalChecked();

  // Get internal Script object.
  DirectHandle<JSFunction> fun =
      i::Cast<i::JSFunction>(v8::Utils::OpenDirectHandle(*script));
  DirectHandle<Script> i_script(i::Cast<i::Script>(fun->shared()->script()),
                                i_isolate());

  const char* bool_edges[] = {
      "is_repl_mode",
#if V8_ENABLE_WEBASSEMBLY
      "break_on_entry",
#endif
      "produce_compile_hints",
      "deserialized",
      "origin_is_shared_cross_origin",
      "origin_is_opaque",
      "origin_is_wasm",
      "origin_is_module",
  };

  // 1. Verify default values (mostly false, state is compiled).
  {
    HeapSnapshot* snapshot = TakeHeapSnapshot();
    const HeapEntry* script_entry =
        GetEntryFor(i_isolate(), snapshot, *i_script);
    ASSERT_NE(nullptr, script_entry);

    // Default state should be compiled.
    std::optional<int> compilation_state =
        GetIntEdge(script_entry, "compilation_state");
    ASSERT_TRUE(compilation_state.has_value());
    EXPECT_EQ(static_cast<int>(Script::CompilationState::kCompiled),
              compilation_state.value());

    const HeapGraphEdge* state_name_edge =
        GetNamedEdge(*script_entry, "compilation_state_name");
    ASSERT_NE(nullptr, state_name_edge);
    EXPECT_EQ(std::string("compiled"), state_name_edge->to()->name());

    // Defaults should be false.
    for (const char* edge_name : bool_edges) {
      std::optional<bool> val = GetBoolEdge(script_entry, edge_name);
      ASSERT_TRUE(val.has_value()) << "Edge not found: " << edge_name;
      EXPECT_FALSE(val.value()) << "Edge is true by default: " << edge_name;
    }
  }

  // Set metadata flags.
  i_script->set_compilation_state(Script::CompilationState::kInitial);
  i_script->set_is_repl_mode(true);
#if V8_ENABLE_WEBASSEMBLY
  i_script->set_break_on_entry(true);
#endif
  i_script->set_produce_compile_hints(true);
  i_script->set_deserialized(true);
  i_script->set_origin_options(v8::ScriptOriginOptions(true, true, true, true));

  // 2. Verify modified values (true, state is initial).
  {
    HeapSnapshot* snapshot = TakeHeapSnapshot();
    const HeapEntry* script_entry =
        GetEntryFor(i_isolate(), snapshot, *i_script);
    ASSERT_NE(nullptr, script_entry);

    // Verify compilation_state is "initial"
    std::optional<int> compilation_state =
        GetIntEdge(script_entry, "compilation_state");
    ASSERT_TRUE(compilation_state.has_value());
    EXPECT_EQ(static_cast<int>(Script::CompilationState::kInitial),
              compilation_state.value());

    const HeapGraphEdge* state_name_edge =
        GetNamedEdge(*script_entry, "compilation_state_name");
    ASSERT_NE(nullptr, state_name_edge);
    EXPECT_EQ(std::string("initial"), state_name_edge->to()->name());

    // Verify booleans are true.
    for (const char* edge_name : bool_edges) {
      std::optional<bool> val = GetBoolEdge(script_entry, edge_name);
      ASSERT_TRUE(val.has_value()) << "Edge not found: " << edge_name;
      EXPECT_TRUE(val.value()) << "Edge is false: " << edge_name;
    }
  }
}

TEST_F(HeapSnapshotTest, InstructionStreamReferences) {
  if (v8_flags.jitless) return;
  v8_flags.allow_natives_syntax.Set(true);
  RunJS(
      "function bar(x) { return x.a + 1; }\n"
      "function foo(obj) { return bar(obj) + 'constant_string'; }\n"
      "let obj = {a: 1};\n"
      "%NeverOptimizeFunction(bar);\n"
      "%PrepareFunctionForOptimization(foo);\n"
      "bar(obj);\n"
      "foo(obj);\n"
      "%OptimizeFunctionOnNextCall(foo);\n"
      "foo(obj);\n");

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* foo_entry =
      GetEntryByName(snapshot, "foo", HeapEntry::kClosure);
  ASSERT_NE(nullptr, foo_entry);

  const HeapGraphEdge* code_edge = GetNamedEdge(*foo_entry, "code");
  ASSERT_NE(nullptr, code_edge);
  const HeapEntry* code_entry = code_edge->to();
  ASSERT_NE(nullptr, code_entry);

  const HeapGraphEdge* istream_edge =
      GetNamedEdge(*code_entry, "instruction_stream");
  ASSERT_NE(nullptr, istream_edge);
  const HeapEntry* istream_entry = istream_edge->to();
  ASSERT_NE(nullptr, istream_entry);

  const HeapGraphEdge* back_code_edge = GetNamedEdge(*istream_entry, "code");
  ASSERT_NE(nullptr, back_code_edge);
  EXPECT_EQ(code_entry, back_code_edge->to());

  const HeapGraphEdge* reloc_info_edge =
      GetNamedEdge(*istream_entry, "relocation_info");
  ASSERT_NE(nullptr, reloc_info_edge);
  EXPECT_EQ(HeapGraphEdge::kInternal, reloc_info_edge->type());

  // foo has a weak edge to bar's InstructionStream.
  const HeapEntry* bar_entry =
      GetEntryByName(snapshot, "bar", HeapEntry::kClosure);
  ASSERT_NE(nullptr, bar_entry);

  const HeapGraphEdge* bar_code_edge = GetNamedEdge(*bar_entry, "code");
  ASSERT_NE(nullptr, bar_code_edge);
  const HeapEntry* bar_code_entry = bar_code_edge->to();
  ASSERT_NE(nullptr, bar_code_entry);

  const HeapGraphEdge* call_edge = FindFirstEdgeTo(*istream_entry, *bar_entry);
  ASSERT_NE(nullptr, call_edge);
  EXPECT_EQ(HeapGraphEdge::kWeak, call_edge->type());

  // foo should also reference the string "constant_string".
  const HeapEntry* string_entry = GetEntryByName(snapshot, "constant_string");
  ASSERT_NE(nullptr, string_entry);

  const HeapGraphEdge* string_edge =
      FindFirstEdgeTo(*istream_entry, *string_entry);
  ASSERT_NE(nullptr, string_edge);
  EXPECT_EQ(HeapGraphEdge::kHidden, string_edge->type());

  int hidden_edge_count = 0;
  int weak_edge_count = 0;
  for (int i = 0; i < istream_entry->children_count(); ++i) {
    const HeapGraphEdge* edge = istream_entry->child(i);
    // ExtractInstructionStreamReferences emits RelocInfo edges as either weak
    // or hidden. The code and relocation_info fields are emitted as internal
    // edges.
    EXPECT_TRUE(edge->type() == HeapGraphEdge::kInternal ||
                edge->type() == HeapGraphEdge::kHidden ||
                edge->type() == HeapGraphEdge::kWeak);
    if (edge->type() == HeapGraphEdge::kHidden) {
      hidden_edge_count++;
    } else if (edge->type() == HeapGraphEdge::kWeak) {
      weak_edge_count++;
    }
  }
  EXPECT_GT(hidden_edge_count, 0);
  EXPECT_GT(weak_edge_count, 0);
}

const HeapEntry* GetClosureContext(HeapSnapshot* snapshot, const char* name) {
  const HeapEntry* closure =
      GetEntryByName(snapshot, name, HeapEntry::kClosure);
  if (!closure) return nullptr;
  const HeapGraphEdge* context_edge = GetNamedEdge(*closure, "context");
  if (!context_edge) return nullptr;
  return context_edge->to();
}

void AssertContextType(const HeapEntry* context_entry,
                       InstanceType expected_instance_type,
                       const char* expected_instance_type_name,
                       ScopeType expected_scope_type,
                       const char* expected_scope_type_name) {
  ASSERT_NE(nullptr, context_entry);

  const HeapGraphEdge* map_edge = GetNamedEdge(*context_entry, "map");
  ASSERT_NE(nullptr, map_edge);
  const HeapEntry* map_entry = map_edge->to();
  EXPECT_EQ(static_cast<int>(expected_instance_type),
            GetIntEdge(map_entry, "instance_type"));
  const HeapGraphEdge* instance_type_name_edge =
      GetNamedEdge(*map_entry, "instance_type_name");
  ASSERT_NE(nullptr, instance_type_name_edge);
  EXPECT_STREQ(expected_instance_type_name,
               instance_type_name_edge->to()->name());

  const HeapGraphEdge* scope_info_edge =
      GetNamedEdge(*context_entry, "scope_info");
  ASSERT_NE(nullptr, scope_info_edge);
  const HeapEntry* scope_info_entry = scope_info_edge->to();
  EXPECT_EQ(static_cast<int>(expected_scope_type),
            GetIntEdge(scope_info_entry, "scope_type"));
  const HeapGraphEdge* scope_type_name_edge =
      GetNamedEdge(*scope_info_entry, "scope_type_name");
  ASSERT_NE(nullptr, scope_type_name_edge);
  EXPECT_STREQ(expected_scope_type_name, scope_type_name_edge->to()->name());
}

TEST_F(HeapSnapshotTest, FunctionContextVariables) {
  RunJS(
      "function factory() {\n"
      "  let func_var = { name: 'function_scope_object' };\n"
      "  return function closure() { return func_var; };\n"
      "}\n"
      "globalThis.f = factory();");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* func_context_entry = GetClosureContext(snapshot, "closure");
  AssertContextType(func_context_entry, FUNCTION_CONTEXT_TYPE,
                    "FUNCTION_CONTEXT_TYPE", FUNCTION_SCOPE, "FUNCTION_SCOPE");

  const HeapGraphEdge* func_var_edge =
      GetNamedEdge(*func_context_entry, "func_var");
  ASSERT_NE(nullptr, func_var_edge);
  EXPECT_EQ(HeapGraphEdge::kContextVariable, func_var_edge->type());
}

TEST_F(HeapSnapshotTest, BlockContextVariables) {
  RunJS(
      "function factory() {\n"
      "  {\n"
      "    let block_var = { name: 'block_scope_object' };\n"
      "    return function closure() { return block_var; };\n"
      "  }\n"
      "}\n"
      "globalThis.f = factory();");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* block_context_entry = GetClosureContext(snapshot, "closure");
  AssertContextType(block_context_entry, BLOCK_CONTEXT_TYPE,
                    "BLOCK_CONTEXT_TYPE", BLOCK_SCOPE, "BLOCK_SCOPE");

  const HeapGraphEdge* block_var_edge =
      GetNamedEdge(*block_context_entry, "block_var");
  ASSERT_NE(nullptr, block_var_edge);
  EXPECT_EQ(HeapGraphEdge::kContextVariable, block_var_edge->type());
}

TEST_F(HeapSnapshotTest, CatchContextVariables) {
  RunJS(
      "function factory() {\n"
      "  try {\n"
      "    throw { name: 'catch_scope_object' };\n"
      "  } catch (catch_var) {\n"
      "    return function closure() { return catch_var; };\n"
      "  }\n"
      "}\n"
      "globalThis.f = factory();");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* catch_context_entry = GetClosureContext(snapshot, "closure");
  AssertContextType(catch_context_entry, CATCH_CONTEXT_TYPE,
                    "CATCH_CONTEXT_TYPE", CATCH_SCOPE, "CATCH_SCOPE");

  const HeapGraphEdge* catch_var_edge =
      GetNamedEdge(*catch_context_entry, "catch_var");
  ASSERT_NE(nullptr, catch_var_edge);
  EXPECT_EQ(HeapGraphEdge::kContextVariable, catch_var_edge->type());
}

TEST_F(HeapSnapshotTest, SloppyEvalContextVariables) {
  RunJS(
      "function factory() {\n"
      "  return eval('let eval_var = { name: \"eval_scope_object\" }; "
      "function closure() { return eval_var; }; closure;');\n"
      "}\n"
      "globalThis.f = factory();");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* eval_context_entry = GetClosureContext(snapshot, "closure");
  AssertContextType(eval_context_entry, EVAL_CONTEXT_TYPE, "EVAL_CONTEXT_TYPE",
                    EVAL_SCOPE, "EVAL_SCOPE");

  const HeapGraphEdge* eval_var_edge =
      GetNamedEdge(*eval_context_entry, "eval_var");
  ASSERT_NE(nullptr, eval_var_edge);
  EXPECT_EQ(HeapGraphEdge::kContextVariable, eval_var_edge->type());
}

TEST_F(HeapSnapshotTest, ForOfLoopBlockContextVariables) {
  RunJS(
      "function factory() {\n"
      "  const closures = [];\n"
      "  for (let item of [{ name: 'item_1' }, { name: 'item_2' }]) {\n"
      "    closures.push(function closure() { return item; });\n"
      "  }\n"
      "  return closures;\n"
      "}\n"
      "globalThis.closures = factory();");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* block_context_entry = GetClosureContext(snapshot, "closure");
  AssertContextType(block_context_entry, BLOCK_CONTEXT_TYPE,
                    "BLOCK_CONTEXT_TYPE", BLOCK_SCOPE, "BLOCK_SCOPE");

  const HeapGraphEdge* item_var_edge =
      GetNamedEdge(*block_context_entry, "item");
  ASSERT_NE(nullptr, item_var_edge);
  EXPECT_EQ(HeapGraphEdge::kContextVariable, item_var_edge->type());
}

TEST_F(HeapSnapshotTest, NativeContextGlobalVariable) {
  RunJS("var global_var = { name: 'global_var_object' };");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* native_context_entry =
      GetEntryByName(snapshot, "system / NativeContext", HeapEntry::kNative);
  AssertContextType(native_context_entry, NATIVE_CONTEXT_TYPE,
                    "NATIVE_CONTEXT_TYPE", SCRIPT_SCOPE, "SCRIPT_SCOPE");

  const HeapGraphEdge* global_obj_edge =
      GetNamedEdge(*native_context_entry, "global_object");
  ASSERT_NE(nullptr, global_obj_edge);
  const HeapEntry* global_obj_entry = global_obj_edge->to();
  ASSERT_NE(nullptr, global_obj_entry);

  const HeapGraphEdge* global_var_edge =
      GetNamedEdge(*global_obj_entry, "global_var");
  ASSERT_NE(nullptr, global_var_edge);
  EXPECT_EQ(HeapGraphEdge::kProperty, global_var_edge->type());
}

TEST_F(HeapSnapshotTest, ScriptContextVariables) {
  RunJS(
      "let script_let_var = { name: 'script_let_object' };\n"
      "const script_const_var = { name: 'script_const_object' };\n"
      "globalThis.closure = function closure() {\n"
      "  return [script_let_var, script_const_var];\n"
      "};");
  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* script_context_entry =
      GetClosureContext(snapshot, "closure");
  AssertContextType(script_context_entry, SCRIPT_CONTEXT_TYPE,
                    "SCRIPT_CONTEXT_TYPE", SCRIPT_SCOPE, "SCRIPT_SCOPE");

  const HeapGraphEdge* let_var_edge =
      GetNamedEdge(*script_context_entry, "script_let_var");
  ASSERT_NE(nullptr, let_var_edge);
  EXPECT_EQ(HeapGraphEdge::kContextVariable, let_var_edge->type());

  const HeapGraphEdge* const_var_edge =
      GetNamedEdge(*script_context_entry, "script_const_var");
  ASSERT_NE(nullptr, const_var_edge);
  EXPECT_EQ(HeapGraphEdge::kContextVariable, const_var_edge->type());

  const HeapGraphEdge* previous_edge =
      GetNamedEdge(*script_context_entry, "previous");
  ASSERT_NE(nullptr, previous_edge);
  const HeapEntry* native_context_entry = previous_edge->to();
  AssertContextType(native_context_entry, NATIVE_CONTEXT_TYPE,
                    "NATIVE_CONTEXT_TYPE", SCRIPT_SCOPE, "SCRIPT_SCOPE");
}

TEST_F(HeapSnapshotTest, ScriptSourceStringsUntruncated) {
  std::string script_source = "function very_long_function_name() { /* " +
                              std::string(1500, 'x') + " */ return 42; }";
  RunJS(script_source.c_str());

  // Also test a dynamically constructed ConsString script source via eval.
  std::string eval_script_source =
      "function cons_script_func() { /* " + std::string(1500, 'z') + " */ }";
  RunJS(
      "eval('function cons_script_func() { /* ' + 'z'.repeat(1500) + ' */ "
      "}');");

  std::string regular_content(1500, 'y');
  RunJS(
      ("globalThis.regular_long_string = '" + regular_content + "';").c_str());

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  const HeapEntry* script_source_entry =
      GetEntryByName(snapshot, script_source.c_str(), HeapEntry::kString);
  ASSERT_NE(nullptr, script_source_entry);
  EXPECT_STREQ(script_source.c_str(), script_source_entry->name());

  // Truncated flag should not be present on script source entry.
  std::optional<bool> script_truncated =
      GetBoolEdge(script_source_entry, "truncated");
  EXPECT_FALSE(script_truncated.has_value());

  // ConsString script source should also not be truncated.
  const HeapEntry* eval_source_entry =
      GetEntryByName(snapshot, eval_script_source.c_str(), HeapEntry::kString);
  ASSERT_NE(nullptr, eval_source_entry);
  EXPECT_STREQ(eval_script_source.c_str(), eval_source_entry->name());
  std::optional<bool> eval_script_truncated =
      GetBoolEdge(eval_source_entry, "truncated");
  EXPECT_FALSE(eval_script_truncated.has_value());

  // Regular long string should be truncated to 1024 characters.
  std::string expected_truncated_regular = regular_content.substr(0, 1024);
  const HeapEntry* regular_string_entry = GetEntryByName(
      snapshot, expected_truncated_regular.c_str(), HeapEntry::kString);
  ASSERT_NE(nullptr, regular_string_entry);

  std::optional<bool> regular_truncated =
      GetBoolEdge(regular_string_entry, "truncated");
  ASSERT_TRUE(regular_truncated.has_value());
  EXPECT_TRUE(regular_truncated.value());
}

TEST_F(HeapSnapshotTest, ClassPrototypes) {
  HandleScope scope(i_isolate());

  RunJS(
      "function Func() {}\n"
      "class Standalone {}\n"
      "class Base {}\n"
      "class Derived extends Base {}\n"
      "class NullBase extends null {}\n"
      "class Unused {}\n"
      "class Tagged {}\n"
      "Tagged.prototype[Symbol.toStringTag] = 'CustomTag';\n"
      "class SlowProto { m() {} }\n"
      "delete SlowProto.prototype.m;\n"
      "function makeLoopObject() {\n"
      "  class LoopClass {}\n"
      "  return new LoopClass();\n"
      "}\n"
      "globalThis.func_inst = new Func();\n"
      "globalThis.func_proto = Func.prototype;\n"
      "globalThis.standalone_inst = new Standalone();\n"
      "globalThis.standalone_proto = Standalone.prototype;\n"
      "globalThis.base_inst = new Base();\n"
      "globalThis.base_proto = Base.prototype;\n"
      "globalThis.derived_inst = new Derived();\n"
      "globalThis.derived_proto = Derived.prototype;\n"
      "globalThis.null_base_proto = NullBase.prototype;\n"
      "globalThis.unused_proto = Unused.prototype;\n"
      "globalThis.tagged_inst = new Tagged();\n"
      "globalThis.tagged_proto = Tagged.prototype;\n"
      "globalThis.slow_proto = SlowProto.prototype;\n"
      "globalThis.promoted_base = new Base();\n"
      "Object.create(globalThis.promoted_base);\n"
      "globalThis.promoted_derived = new Derived();\n"
      "Object.create(globalThis.promoted_derived);\n"
      "globalThis.loop_objs = [];\n"
      "for (let i = 0; i < 5; ++i) "
      "globalThis.loop_objs.push(makeLoopObject());\n");

  auto get_js_object = [&](const char* expr) {
    return Cast<JSObject>(v8::Utils::OpenHandle(*RunJS(expr)));
  };

  Handle<JSObject> func_inst_obj = get_js_object("func_inst");
  Handle<JSObject> func_proto_obj = get_js_object("func_proto");
  Handle<JSObject> standalone_inst_obj = get_js_object("standalone_inst");
  Handle<JSObject> standalone_proto_obj = get_js_object("standalone_proto");
  Handle<JSObject> base_inst_obj = get_js_object("base_inst");
  Handle<JSObject> base_proto_obj = get_js_object("base_proto");
  Handle<JSObject> derived_inst_obj = get_js_object("derived_inst");
  Handle<JSObject> derived_proto_obj = get_js_object("derived_proto");
  Handle<JSObject> null_base_proto_obj = get_js_object("null_base_proto");
  Handle<JSObject> unused_proto_obj = get_js_object("unused_proto");
  Handle<JSObject> tagged_inst_obj = get_js_object("tagged_inst");
  Handle<JSObject> tagged_proto_obj = get_js_object("tagged_proto");
  Handle<JSObject> slow_proto_obj = get_js_object("slow_proto");
  Handle<JSObject> promoted_base_obj = get_js_object("promoted_base");
  Handle<JSObject> promoted_derived_obj = get_js_object("promoted_derived");

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  auto get_entry = [&](Handle<JSObject> obj) {
    const HeapEntry* entry = GetEntryFor(i_isolate(), snapshot, *obj);
    CHECK_NOT_NULL(entry);
    return entry;
  };
  auto count_object_entries = [&](const char* name) {
    int count = 0;
    for (const HeapEntry& entry : snapshot->entries()) {
      if (entry.type() == HeapEntry::kObject &&
          strcmp(entry.name(), name) == 0) {
        ++count;
      }
    }
    return count;
  };

  const HeapEntry* func_inst = get_entry(func_inst_obj);
  const HeapEntry* func_proto = get_entry(func_proto_obj);
  const HeapEntry* standalone_inst = get_entry(standalone_inst_obj);
  const HeapEntry* standalone_proto = get_entry(standalone_proto_obj);
  const HeapEntry* base_inst = get_entry(base_inst_obj);
  const HeapEntry* base_proto = get_entry(base_proto_obj);
  const HeapEntry* derived_inst = get_entry(derived_inst_obj);
  const HeapEntry* derived_proto = get_entry(derived_proto_obj);
  const HeapEntry* null_base_proto = get_entry(null_base_proto_obj);
  const HeapEntry* unused_proto = get_entry(unused_proto_obj);
  const HeapEntry* tagged_inst = get_entry(tagged_inst_obj);
  const HeapEntry* tagged_proto = get_entry(tagged_proto_obj);
  const HeapEntry* slow_proto = get_entry(slow_proto_obj);
  const HeapEntry* promoted_base = get_entry(promoted_base_obj);
  const HeapEntry* promoted_derived = get_entry(promoted_derived_obj);

  // Function constructor and prototype baseline.
  EXPECT_STREQ("Func", func_inst->name());
  ExpectLocation(snapshot, func_inst, 0);
  EXPECT_STREQ("Object", func_proto->name());
  ExpectLocation(snapshot, func_proto, std::nullopt);
  EXPECT_EQ(1, count_object_entries("Func"));

  // ES6 class instances (including instances promoted to prototype maps).
  EXPECT_STREQ("Standalone", standalone_inst->name());
  ExpectLocation(snapshot, standalone_inst, 1);

  EXPECT_STREQ("Base", base_inst->name());
  ExpectLocation(snapshot, base_inst, 2);

  EXPECT_STREQ("Derived", derived_inst->name());
  ExpectLocation(snapshot, derived_inst, 3);

  EXPECT_STREQ("Tagged", tagged_inst->name());
  ExpectLocation(snapshot, tagged_inst, 6);

  EXPECT_STREQ("Base", promoted_base->name());
  ExpectLocation(snapshot, promoted_base, 2);

  EXPECT_STREQ("Derived", promoted_derived->name());
  ExpectLocation(snapshot, promoted_derived, 3);

  // ES6 class prototypes.
  EXPECT_STREQ("Object", standalone_proto->name());
  ExpectLocation(snapshot, standalone_proto, std::nullopt);
  EXPECT_EQ(1, count_object_entries("Standalone"));

  EXPECT_STREQ("Object", base_proto->name());
  ExpectLocation(snapshot, base_proto, std::nullopt);

  EXPECT_STREQ("Base", derived_proto->name());
  ExpectLocation(snapshot, derived_proto, 2);
  EXPECT_EQ(2, count_object_entries("Derived"));

  EXPECT_STREQ("Object", null_base_proto->name());
  ExpectLocation(snapshot, null_base_proto, std::nullopt);
  EXPECT_EQ(0, count_object_entries("NullBase"));

  EXPECT_STREQ("Object", unused_proto->name());
  ExpectLocation(snapshot, unused_proto, std::nullopt);
  EXPECT_EQ(0, count_object_entries("Unused"));

  EXPECT_STREQ("CustomTag", tagged_proto->name());
  ExpectLocation(snapshot, tagged_proto, std::nullopt);
  EXPECT_EQ(1, count_object_entries("Tagged"));

  EXPECT_STREQ("Object", slow_proto->name());
  ExpectLocation(snapshot, slow_proto, std::nullopt);
  EXPECT_EQ(0, count_object_entries("SlowProto"));

  EXPECT_EQ(5, count_object_entries("LoopClass"));
}

#if V8_ENABLE_WEBASSEMBLY
TEST_F(HeapSnapshotTest, WasmStructAndCustomMapReferences) {
  FlagScope<bool> merged_descriptors(&v8_flags.wasm_merged_descriptors, true);
  HandleScope scope(i_isolate());
  Factory* factory = i_isolate()->factory();

  wasm::WasmModule module;
  // Type 0: regular struct (described by Type 1) with an i32 and an externref.
  wasm::StructType::Builder<wasm::WasmModuleSignatureStorage> struct_builder(
      &module.signature_storage, 2, false, SharedFlag{false});
  struct_builder.AddField(wasm::kWasmI32, false);
  struct_builder.AddField(wasm::kWasmExternRef, false);
  const wasm::StructType* struct_type = struct_builder.Build();
  wasm::TypeDefinition struct_def(struct_type, wasm::kNoSuperType, false,
                                  SharedFlag{false});
  struct_def.descriptor = wasm::ModuleTypeIndex{1};
  module.AddTypeForTesting(struct_def);

  // Type 1: descriptor struct (describes Type 0) with an i64 and an externref.
  wasm::StructType::Builder<wasm::WasmModuleSignatureStorage> desc_builder(
      &module.signature_storage, 2, true, SharedFlag{false});
  desc_builder.AddField(wasm::kWasmI64, false);
  desc_builder.AddField(wasm::kWasmExternRef, false);
  const wasm::StructType* desc_type = desc_builder.Build();
  wasm::TypeDefinition desc_def(desc_type, wasm::kNoSuperType, false,
                                SharedFlag{false});
  desc_def.describes = wasm::ModuleTypeIndex{0};
  module.AddTypeForTesting(desc_def);

  wasm::GetTypeCanonicalizer()->AddRecursiveGroup(&module, 2);
  wasm::CanonicalTypeIndex struct_canon_index =
      module.canonical_type_id(wasm::ModuleTypeIndex{0});
  wasm::CanonicalTypeIndex desc_canon_index =
      module.canonical_type_id(wasm::ModuleTypeIndex{1});

  DirectHandle<Map> struct_map =
      CreateStructMap(i_isolate(), struct_canon_index, DirectHandle<Map>(), 0,
                      DirectHandle<NativeContext>());
  DirectHandle<Map> desc_map =
      CreateStructMap(i_isolate(), desc_canon_index, DirectHandle<Map>(), 0,
                      DirectHandle<NativeContext>());

  Handle<JSObject> struct_ref_target = factory->NewJSObjectWithNullProto();
  Handle<JSObject> desc_ref_target = factory->NewJSObjectWithNullProto();

  Handle<WasmCustomMap> custom_map = factory->NewWasmCustomMapUninitialized(
      desc_type, struct_canon_index, WasmStruct::Size(struct_type),
      WASM_STRUCT_TYPE, struct_map, 1, desc_map);
  {
    DisallowGarbageCollection no_gc;
    base::WriteUnalignedValue<int64_t>(
        custom_map->RawFieldAddress(desc_type->field_offset(0)), 9876543210LL);
    int ref_offset = WasmCustomMap::kHeaderSize + desc_type->field_offset(1);
    TaggedField<Object>::store(*custom_map, ref_offset, *desc_ref_target);
    WriteBarrier::ForValue(*custom_map,
                           custom_map->RawMaybeWeakField(ref_offset),
                           *desc_ref_target, UPDATE_WRITE_BARRIER);
  }

  wasm::WasmValue struct_fields[2] = {
      wasm::WasmValue(int32_t{42}),
      wasm::WasmValue(struct_ref_target,
                      wasm::CanonicalValueType{wasm::kWasmExternRef})};
  DirectHandle<WasmStruct> wasm_struct =
      factory->NewWasmStruct(struct_type, struct_fields, custom_map);

  HeapSnapshot* snapshot = TakeHeapSnapshot();

  // Verify WasmStruct entry and its field edges.
  const HeapEntry* struct_entry =
      GetEntryFor(i_isolate(), snapshot, *wasm_struct);
  ASSERT_NE(nullptr, struct_entry);

  const HeapGraphEdge* struct_field0 = GetNamedEdge(*struct_entry, "$field0");
  ASSERT_NE(nullptr, struct_field0);
  EXPECT_EQ(HeapGraphEdge::kInternal, struct_field0->type());
  EXPECT_EQ(HeapEntry::kString, struct_field0->to()->type());
  EXPECT_STREQ("42", struct_field0->to()->name());

  const HeapEntry* struct_ref_entry =
      GetEntryFor(i_isolate(), snapshot, *struct_ref_target);
  ASSERT_NE(nullptr, struct_ref_entry);
  const HeapGraphEdge* struct_field1 = GetNamedEdge(*struct_entry, "$field1");
  ASSERT_NE(nullptr, struct_field1);
  EXPECT_EQ(HeapGraphEdge::kProperty, struct_field1->type());
  EXPECT_EQ(struct_ref_entry, struct_field1->to());

  // Verify WasmCustomMap entry and its field edges.
  const HeapEntry* custom_map_entry =
      GetEntryFor(i_isolate(), snapshot, *custom_map);
  ASSERT_NE(nullptr, custom_map_entry);

  const HeapGraphEdge* desc_field0 = GetNamedEdge(*custom_map_entry, "$field0");
  ASSERT_NE(nullptr, desc_field0);
  EXPECT_EQ(HeapGraphEdge::kInternal, desc_field0->type());
  EXPECT_EQ(HeapEntry::kString, desc_field0->to()->type());
  EXPECT_STREQ("9876543210", desc_field0->to()->name());

  const HeapEntry* desc_ref_entry =
      GetEntryFor(i_isolate(), snapshot, *desc_ref_target);
  ASSERT_NE(nullptr, desc_ref_entry);
  const HeapGraphEdge* desc_field1 = GetNamedEdge(*custom_map_entry, "$field1");
  ASSERT_NE(nullptr, desc_field1);
  EXPECT_EQ(HeapGraphEdge::kProperty, desc_field1->type());
  EXPECT_EQ(desc_ref_entry, desc_field1->to());
}
#endif  // V8_ENABLE_WEBASSEMBLY

}  // namespace v8::internal
