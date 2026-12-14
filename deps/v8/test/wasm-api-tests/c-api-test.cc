// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstdint>
#include <memory>

#define LIBWASM_STATIC 1
#include "src/common/ptr-compr-inl.h"
#include "src/execution/isolate.h"
#include "src/heap/heap.h"
#include "src/wasm/c-api.h"
#include "src/wasm/wasm-module-builder.h"
#include "src/wasm/wasm-opcodes.h"
#include "src/zone/accounting-allocator.h"
#include "src/zone/zone.h"
#include "test/common/wasm/wasm-macro-gen.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/wasm-api/wasm.h"

namespace v8::internal::wasm {

namespace {

wasm_trap_t* NoOpExternRefCallback(const wasm_val_vec_t* args,
                                   wasm_val_vec_t* results) {
  EXPECT_EQ(args->size, 1u);
  EXPECT_EQ(args->data[0].kind, WASM_EXTERNREF);
  EXPECT_NE(args->data[0].of.ref, nullptr);
  return nullptr;
}

wasm_trap_t* EchoExternRefCallback(const wasm_val_vec_t* args,
                                   wasm_val_vec_t* results) {
  EXPECT_EQ(args->size, 1u);
  EXPECT_EQ(results->size, 1u);
  EXPECT_EQ(args->data[0].kind, WASM_EXTERNREF);
  EXPECT_NE(args->data[0].of.ref, nullptr);
  results->data[0] = WASM_REF_VAL(wasm_ref_copy(args->data[0].of.ref));
  return nullptr;
}

wasm_trap_t* TrapExternRefCallback(void* env, const wasm_val_vec_t* args,
                                   wasm_val_vec_t* results) {
  EXPECT_EQ(args->size, 1u);
  EXPECT_EQ(args->data[0].kind, WASM_EXTERNREF);
  EXPECT_NE(args->data[0].of.ref, nullptr);
  wasm_message_t msg;
  wasm_name_new_from_string_nt(&msg, "trap");
  wasm_trap_t* trap = wasm_trap_new(static_cast<wasm_store_t*>(env), &msg);
  wasm_name_delete(&msg);
  return trap;
}

wasm_trap_t* AddOneCallback(const wasm_val_vec_t* args,
                            wasm_val_vec_t* results) {
  EXPECT_EQ(args->size, 1u);
  EXPECT_EQ(results->size, 1u);
  results->data[0].kind = WASM_I32;
  results->data[0].of.i32 = args->data[0].of.i32 + 1;
  return nullptr;
}

void FinalizeFlag(void* data) { *static_cast<bool*>(data) = true; }

void CollectAllGarbage(wasm_store_t* store) {
  Isolate* isolate = reinterpret_cast<::wasm::StoreImpl*>(store)->i_isolate();
  v8::Isolate::Scope isolate_scope(reinterpret_cast<v8::Isolate*>(isolate));
  PtrComprCageAccessScope ptr_compr_cage_access_scope(isolate);
  Heap* heap = isolate->heap();
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
  heap->PreciseCollectAllGarbage(GCFlag::kForced,
                                 GarbageCollectionReason::kTesting);
  heap->PreciseCollectAllGarbage(GCFlag::kForced,
                                 GarbageCollectionReason::kTesting);
}

struct EngineDeleter {
  void operator()(wasm_engine_t* p) const { wasm_engine_delete(p); }
};
struct StoreDeleter {
  void operator()(wasm_store_t* p) const { wasm_store_delete(p); }
};
struct FuncDeleter {
  void operator()(wasm_func_t* p) const { wasm_func_delete(p); }
};
struct ModuleDeleter {
  void operator()(wasm_module_t* p) const { wasm_module_delete(p); }
};
struct InstanceDeleter {
  void operator()(wasm_instance_t* p) const { wasm_instance_delete(p); }
};

// Places a zero word directly before the C array so any out-of-bounds Itanium
// ABI array-cookie read from std::unique_ptr<wasm::Val[]>::operator[] fails
// deterministically under libc++ hardening regardless of stack layout.
struct ZeroPrefixedVal {
  uint64_t zero_cookie = 0;
  wasm_val_t val[1];
};

}  // namespace

TEST(WasmCApiTest, FuncCallDoesNotFreeArgs) {
  bool finalized = false;
  std::unique_ptr<wasm_engine_t, EngineDeleter> engine(wasm_engine_new());
  std::unique_ptr<wasm_store_t, StoreDeleter> store(
      wasm_store_new(engine.get()));

  // Create a foreign object owned solely by a caller-owned heap wasm_val_vec_t.
  wasm_foreign_t* foreign = wasm_foreign_new(store.get());
  wasm_foreign_set_host_info_with_finalizer(foreign, &finalized, FinalizeFlag);
  wasm_val_t ref_arg_init[1] = {WASM_REF_VAL(wasm_foreign_as_ref(foreign))};
  wasm_val_vec_t heap_args;
  wasm_val_vec_new(&heap_args, 1, ref_arg_init);

  // Baseline: heap_args keeps the foreign object alive across GC.
  CollectAllGarbage(store.get());
  ASSERT_FALSE(finalized);

  wasm_functype_t* ref_func_type =
      wasm_functype_new_1_0(wasm_valtype_new_externref());
  std::unique_ptr<wasm_func_t, FuncDeleter> ref_func(
      wasm_func_new(store.get(), ref_func_type, NoOpExternRefCallback));
  wasm_functype_delete(ref_func_type);

  wasm_val_vec_t empty_results = WASM_EMPTY_VEC;
  wasm_trap_t* trap =
      wasm_func_call(ref_func.get(), &heap_args, &empty_results);
  EXPECT_EQ(trap, nullptr);

  // wasm_func_call borrows args and must not destroy its elements or free it.
  CollectAllGarbage(store.get());
  ASSERT_FALSE(finalized)
      << "wasm_func_call prematurely destroyed borrowed args";

  // Calling again with the same heap_args must also work.
  trap = wasm_func_call(ref_func.get(), &heap_args, &empty_results);
  EXPECT_EQ(trap, nullptr);
  CollectAllGarbage(store.get());
  ASSERT_FALSE(finalized);

  // Returning a ref in stack-allocated results transfers ownership to caller.
  wasm_functype_t* echo_type = wasm_functype_new_1_1(
      wasm_valtype_new_externref(), wasm_valtype_new_externref());
  std::unique_ptr<wasm_func_t, FuncDeleter> echo_func(
      wasm_func_new(store.get(), echo_type, EchoExternRefCallback));
  std::unique_ptr<wasm_func_t, FuncDeleter> trap_func(wasm_func_new_with_env(
      store.get(), echo_type, TrapExternRefCallback, store.get(), nullptr));
  wasm_functype_delete(echo_type);

  ZeroPrefixedVal echo_res{0, {WASM_INIT_VAL}};
  wasm_val_vec_t echo_results = WASM_ARRAY_VEC(echo_res.val);
  trap = wasm_func_call(echo_func.get(), &heap_args, &echo_results);
  EXPECT_EQ(trap, nullptr);
  EXPECT_EQ(echo_res.val[0].kind, WASM_EXTERNREF);
  ASSERT_NE(echo_res.val[0].of.ref, nullptr);
  EXPECT_TRUE(wasm_ref_same(heap_args.data[0].of.ref, echo_res.val[0].of.ref));

  // A trapping call must not destroy borrowed args or overwrite results.
  ZeroPrefixedVal trap_res{0, {WASM_I32_VAL(77)}};
  wasm_val_vec_t trap_results = WASM_ARRAY_VEC(trap_res.val);
  trap = wasm_func_call(trap_func.get(), &heap_args, &trap_results);
  ASSERT_NE(trap, nullptr);
  wasm_trap_delete(trap);
  EXPECT_EQ(trap_res.val[0].kind, WASM_I32);
  EXPECT_EQ(trap_res.val[0].of.i32, 77);

  // Deleting heap_args must keep the foreign object alive via echo_res.
  wasm_val_vec_delete(&heap_args);
  CollectAllGarbage(store.get());
  ASSERT_FALSE(finalized);

  // Deleting echo_res releases the last reference.
  wasm_val_delete(&echo_res.val[0]);
  CollectAllGarbage(store.get());
  EXPECT_TRUE(finalized);

  // Verify stack-allocated args via WASM_ARRAY_VEC on a host callback.
  wasm_functype_t* i32_func_type =
      wasm_functype_new_1_1(wasm_valtype_new_i32(), wasm_valtype_new_i32());
  std::unique_ptr<wasm_func_t, FuncDeleter> i32_func(
      wasm_func_new(store.get(), i32_func_type, AddOneCallback));
  wasm_functype_delete(i32_func_type);

  ZeroPrefixedVal stack_arg{0, {WASM_I32_VAL(41)}};
  wasm_val_vec_t stack_args = WASM_ARRAY_VEC(stack_arg.val);
  ZeroPrefixedVal stack_res{0, {WASM_INIT_VAL}};
  wasm_val_vec_t results = WASM_ARRAY_VEC(stack_res.val);

  trap = wasm_func_call(i32_func.get(), &stack_args, &results);
  EXPECT_EQ(trap, nullptr);
  EXPECT_EQ(results.data[0].kind, WASM_I32);
  EXPECT_EQ(results.data[0].of.i32, 42);

  // Also verify calling an exported Wasm function with stack-allocated args
  // and results via wasm_instance_new + wasm_func_call.
  AccountingAllocator allocator;
  Zone zone(&allocator, ZONE_NAME);
  WasmModuleBuilder builder(&zone);
  ValueType sig_types[] = {kWasmI32, kWasmI32};
  FunctionSig sig(1, 1, sig_types);
  uint32_t import_idx = builder.AddImport("inc", &sig);
  WasmFunctionBuilder* fn = builder.AddFunction(&sig);
  fn->EmitCode({WASM_CALL_FUNCTION(import_idx, WASM_LOCAL_GET(0)), kExprEnd});
  builder.AddExport("run", fn);

  ZoneBuffer wire_bytes(&zone);
  builder.WriteTo(&wire_bytes);
  wasm_byte_vec_t binary;
  wasm_byte_vec_new(&binary, wire_bytes.size(),
                    reinterpret_cast<const wasm_byte_t*>(wire_bytes.begin()));
  std::unique_ptr<wasm_module_t, ModuleDeleter> module(
      wasm_module_new(store.get(), &binary));
  wasm_byte_vec_delete(&binary);
  ASSERT_NE(module, nullptr);

  wasm_extern_t* import_externs[1] = {wasm_func_as_extern(i32_func.get())};
  wasm_extern_vec_t imports = WASM_ARRAY_VEC(import_externs);
  wasm_trap_t* inst_trap = nullptr;
  std::unique_ptr<wasm_instance_t, InstanceDeleter> instance(
      wasm_instance_new(store.get(), module.get(), &imports, &inst_trap));
  EXPECT_EQ(inst_trap, nullptr);
  ASSERT_NE(instance, nullptr);

  wasm_extern_vec_t exports;
  wasm_instance_exports(instance.get(), &exports);
  ASSERT_EQ(exports.size, 1u);
  const wasm_func_t* exported_func = wasm_extern_as_func(exports.data[0]);
  ASSERT_NE(exported_func, nullptr);

  stack_arg.val[0] = WASM_I32_VAL(99);
  stack_res.val[0] = WASM_INIT_VAL;
  trap = wasm_func_call(exported_func, &stack_args, &results);
  EXPECT_EQ(trap, nullptr);
  EXPECT_EQ(results.data[0].kind, WASM_I32);
  EXPECT_EQ(results.data[0].of.i32, 100);

  wasm_extern_vec_delete(&exports);
}

TEST(WasmCApiTest, DeleteCallsDestroy) {
  // ValType uses global singletons whose destroy() is a no-op; deleting them
  // via wasm_valtype_delete must not free the singletons.
  for (int i = 0; i < 3; ++i) {
    wasm_valtype_t* t = wasm_valtype_new_i32();
    ASSERT_NE(t, nullptr);
    EXPECT_EQ(wasm_valtype_kind(t), WASM_I32);
    wasm_valtype_delete(t);
  }
  // Deleting nullptr must be a safe no-op.
  wasm_valtype_delete(nullptr);

  bool foreign_finalized = false;
  bool ref_finalized = false;
  bool store_finalized = false;
  std::unique_ptr<wasm_engine_t, EngineDeleter> engine(wasm_engine_new());
  std::unique_ptr<wasm_store_t, StoreDeleter> store(
      wasm_store_new(engine.get()));

  // Deleting a foreign via wasm_foreign_delete must invoke Foreign::destroy()
  // to release its V8 global handle so the object can be collected.
  wasm_foreign_t* foreign = wasm_foreign_new(store.get());
  wasm_foreign_set_host_info_with_finalizer(foreign, &foreign_finalized,
                                            FinalizeFlag);
  CollectAllGarbage(store.get());
  ASSERT_FALSE(foreign_finalized);

  wasm_foreign_delete(foreign);
  CollectAllGarbage(store.get());
  EXPECT_TRUE(foreign_finalized) << "wasm_foreign_delete leaked global handle";

  // Deleting an upcast ref via wasm_ref_delete must invoke Ref::destroy().
  wasm_foreign_t* foreign2 = wasm_foreign_new(store.get());
  wasm_foreign_set_host_info_with_finalizer(foreign2, &ref_finalized,
                                            FinalizeFlag);
  wasm_ref_delete(wasm_foreign_as_ref(foreign2));
  CollectAllGarbage(store.get());
  EXPECT_TRUE(ref_finalized) << "wasm_ref_delete leaked global handle";

  // Deleting an upcast ExternType must invoke ExternType::destroy().
  wasm_functype_t* ft =
      wasm_functype_new_1_1(wasm_valtype_new_i32(), wasm_valtype_new_i64());
  wasm_externtype_delete(wasm_functype_as_externtype(ft));

  // Deleting a store via wasm_store_delete must invoke Store::destroy()
  // (~StoreImpl), running host-info finalizers on isolate teardown.
  wasm_foreign_t* live_until_teardown = wasm_foreign_new(store.get());
  wasm_foreign_set_host_info_with_finalizer(live_until_teardown,
                                            &store_finalized, FinalizeFlag);
  wasm_foreign_delete(live_until_teardown);
  store.reset();
  EXPECT_TRUE(store_finalized) << "wasm_store_delete did not dispose isolate";
}

TEST(WasmCApiTest, ValVecCopy) {
  bool finalized = false;
  std::unique_ptr<wasm_engine_t, EngineDeleter> engine(wasm_engine_new());
  std::unique_ptr<wasm_store_t, StoreDeleter> store(
      wasm_store_new(engine.get()));

  wasm_foreign_t* foreign = wasm_foreign_new(store.get());
  wasm_foreign_set_host_info_with_finalizer(foreign, &finalized, FinalizeFlag);

  wasm_val_t init[4] = {
      WASM_I32_VAL(123),
      WASM_F64_VAL(3.5),
      WASM_REF_VAL(wasm_foreign_as_ref(foreign)),
      WASM_INIT_VAL,
  };
  wasm_val_vec_t orig;
  wasm_val_vec_new(&orig, 4, init);

  wasm_val_vec_t copy;
  wasm_val_vec_copy(&copy, &orig);

  ASSERT_EQ(orig.size, 4u);
  EXPECT_EQ(orig.data[0].kind, WASM_I32);
  EXPECT_EQ(orig.data[0].of.i32, 123);
  EXPECT_EQ(orig.data[1].kind, WASM_F64);
  EXPECT_EQ(orig.data[1].of.f64, 3.5);
  EXPECT_EQ(orig.data[2].kind, WASM_EXTERNREF);
  ASSERT_NE(orig.data[2].of.ref, nullptr);
  EXPECT_EQ(orig.data[3].kind, WASM_EXTERNREF);
  EXPECT_EQ(orig.data[3].of.ref, nullptr);

  ASSERT_EQ(copy.size, 4u);
  EXPECT_EQ(copy.data[0].kind, WASM_I32);
  EXPECT_EQ(copy.data[0].of.i32, 123);
  EXPECT_EQ(copy.data[1].kind, WASM_F64);
  EXPECT_EQ(copy.data[1].of.f64, 3.5);
  EXPECT_EQ(copy.data[2].kind, WASM_EXTERNREF);
  ASSERT_NE(copy.data[2].of.ref, nullptr);
  EXPECT_TRUE(wasm_ref_same(orig.data[2].of.ref, copy.data[2].of.ref));
  EXPECT_EQ(copy.data[3].kind, WASM_EXTERNREF);
  EXPECT_EQ(copy.data[3].of.ref, nullptr);

  // Deleting orig must keep the foreign object alive via copy.
  wasm_val_vec_delete(&orig);
  CollectAllGarbage(store.get());
  ASSERT_FALSE(finalized);

  // Deleting copy releases the last reference.
  wasm_val_vec_delete(&copy);
  CollectAllGarbage(store.get());
  EXPECT_TRUE(finalized);

  // Copying an empty vector must work.
  wasm_val_vec_t empty = WASM_EMPTY_VEC;
  wasm_val_vec_t empty_copy;
  wasm_val_vec_copy(&empty_copy, &empty);
  EXPECT_EQ(empty_copy.size, 0u);
  EXPECT_EQ(empty_copy.data, nullptr);
  wasm_val_vec_delete(&empty_copy);
}

}  // namespace v8::internal::wasm
