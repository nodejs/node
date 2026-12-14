// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <wrl/implements.h>

#include <cstdio>
#include <exception>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include "src/base/logging.h"
#include "src/common/globals.h"
#include "tools/debug_helper/debug-helper.h"
#include "tools/v8windbg/test/debug-callbacks.h"

namespace d = v8::debug_helper;

// See the docs at
// https://docs.microsoft.com/en-us/windows-hardware/drivers/debugger/using-the-debugger-engine-api

namespace v8 {
namespace internal {
namespace v8windbg_test {

namespace {

constexpr const wchar_t* kHandleFamilies[] = {
    L"handle", L"maybe_handle", L"direct_handle", L"maybe_direct_handle",
    L"local",  L"maybe_local"};

// Loads a named extension library upon construction and unloads it upon
// destruction.
class V8_NODISCARD LoadExtensionScope {
 public:
  LoadExtensionScope(WRL::ComPtr<IDebugControl4> p_debug_control,
                     std::wstring extension_path)
      : p_debug_control_(p_debug_control),
        extension_path_(std::move(extension_path)) {
    p_debug_control->AddExtensionWide(extension_path_.c_str(), 0, &ext_handle_);
    // HACK: Below fails, but is required for the extension to actually
    // initialize. Just the AddExtension call doesn't actually load and
    // initialize it.
    p_debug_control->CallExtension(ext_handle_, "Foo", "Bar");
  }
  ~LoadExtensionScope() {
    // Let the extension uninitialize so it can deallocate memory, meaning any
    // reported memory leaks should be real bugs.
    p_debug_control_->RemoveExtension(ext_handle_);
  }

 private:
  LoadExtensionScope(const LoadExtensionScope&) = delete;
  LoadExtensionScope& operator=(const LoadExtensionScope&) = delete;
  WRL::ComPtr<IDebugControl4> p_debug_control_;
  ULONG64 ext_handle_;
  // This string is part of the heap snapshot when the extension loads, so keep
  // it alive until after the extension unloads and checks for any heap changes.
  std::wstring extension_path_;
};

// Initializes COM upon construction and uninitializes it upon destruction.
class V8_NODISCARD ComScope {
 public:
  ComScope() { hr_ = CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
  ~ComScope() {
    // "To close the COM library gracefully on a thread, each successful call to
    // CoInitialize or CoInitializeEx, including any call that returns S_FALSE,
    // must be balanced by a corresponding call to CoUninitialize."
    // https://docs.microsoft.com/en-us/windows/win32/api/combaseapi/nf-combaseapi-coinitializeex
    if (SUCCEEDED(hr_)) {
      CoUninitialize();
    }
  }
  HRESULT hr() { return hr_; }

 private:
  HRESULT hr_;
};

// Sets a breakpoint. Returns S_OK if the function name resolved successfully
// and the breakpoint is in a non-deferred state.
HRESULT SetBreakpoint(WRL::ComPtr<IDebugControl4> p_debug_control,
                      const char* function_name) {
  WRL::ComPtr<IDebugBreakpoint> bp;
  HRESULT hr =
      p_debug_control->AddBreakpoint(DEBUG_BREAKPOINT_CODE, DEBUG_ANY_ID, &bp);
  if (FAILED(hr)) return hr;
  hr = bp->SetOffsetExpression(function_name);
  if (FAILED(hr)) return hr;
  hr = bp->AddFlags(DEBUG_BREAKPOINT_ENABLED);
  if (FAILED(hr)) return hr;

  // Check whether the symbol could be found.
  uint64_t offset;
  hr = bp->GetOffset(&offset);
  return hr;
}

// Sets a breakpoint. Depending on the build configuration, the function might
// be in the v8 or d8 module, so this function tries to set both.
HRESULT SetBreakpointInV8OrD8(WRL::ComPtr<IDebugControl4> p_debug_control,
                              const std::string& function_name) {
  // Component builds call the V8 module "v8". Try this first, because there is
  // also a module named "d8" or "d8_exe" where we should avoid attempting to
  // set a breakpoint.
  HRESULT hr = SetBreakpoint(p_debug_control, ("v8!" + function_name).c_str());
  if (SUCCEEDED(hr)) return hr;

  // x64 release builds call it "d8".
  hr = SetBreakpoint(p_debug_control, ("d8!" + function_name).c_str());
  if (SUCCEEDED(hr)) return hr;

  // x86 release builds call it "d8_exe".
  return SetBreakpoint(p_debug_control, ("d8_exe!" + function_name).c_str());
}

void RunAndCheckOutput(const char* friendly_name, const char* command,
                       std::vector<const char*> expected_substrings,
                       MyOutput* output, IDebugControl4* p_debug_control) {
  output->ClearLog();
  CHECK(SUCCEEDED(p_debug_control->Execute(DEBUG_OUTCTL_ALL_CLIENTS, command,
                                           DEBUG_EXECUTE_ECHO)));
  for (const char* expected : expected_substrings) {
    CHECK(output->GetLog().find(expected) != std::string::npos);
  }
}

std::wstring GetTestDirectory() {
  HMODULE module = nullptr;
  CHECK(GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&GetTestDirectory),
                          &module));
  wchar_t path[MAX_PATH];
  CHECK_NE(GetModuleFileName(module, path, MAX_PATH), 0);
  CHECK(SUCCEEDED(PathCchRemoveFileSpec(path, MAX_PATH)));
  return path;
}

WRL::ComPtr<IModelObject> RawField(IModelObject* object, const wchar_t* name) {
  WRL::ComPtr<IModelObject> result;
  CHECK(SUCCEEDED(
      object->GetRawValue(SymbolField, name, RawSearchNone, &result)));
  return result;
}

void WriteAddress(IDebugHostMemory* memory, IDebugHostContext* context,
                  Location location, uint64_t value) {
  Address target_value = static_cast<Address>(value);
  ULONG64 written = 0;
  CHECK_EQ(memory->WriteBytes(context, location, &target_value,
                              sizeof(target_value), &written),
           S_OK);
  CHECK_EQ(written, sizeof(target_value));
}

uint64_t ModelNumber(IModelObject* object) {
  WRL::ComPtr<IModelObject> value_object = object;
  ModelObjectKind kind;
  CHECK(SUCCEEDED(object->GetKind(&kind)));
  if (kind == ObjectTargetObjectReference) {
    CHECK(SUCCEEDED(object->Dereference(&value_object)));
  }
  VARIANT value;
  VariantInit(&value);
  CHECK(SUCCEEDED(value_object->GetIntrinsicValueAs(VT_UI8, &value)));
  uint64_t result = value.ullVal;
  VariantClear(&value);
  return result;
}

std::wstring ModelDisplay(IModelObject* object) {
  WRL::ComPtr<IUnknown> display_concept;
  CHECK(SUCCEEDED(object->GetConcept(__uuidof(IStringDisplayableConcept),
                                     &display_concept, nullptr)));
  WRL::ComPtr<IStringDisplayableConcept> display;
  CHECK(SUCCEEDED(display_concept.As(&display)));
  BSTR text = nullptr;
  CHECK(SUCCEEDED(display->ToDisplayString(object, nullptr, &text)));
  std::wstring result(text, SysStringLen(text));
  SysFreeString(text);
  return result;
}

WRL::ComPtr<IModelObject> Evaluate(IDebugHostEvaluator2* evaluator,
                                   IDebugHostContext* context,
                                   const std::wstring& expression) {
  WRL::ComPtr<IModelObject> result;
  HRESULT hr = evaluator->EvaluateExtendedExpression(
      context, expression.c_str(), nullptr, &result, nullptr);
  if (FAILED(hr)) {
    fprintf(stderr, "Evaluate %ls: 0x%08lx\n", expression.c_str(), hr);
  }
  CHECK(SUCCEEDED(hr));
  return result;
}

WRL::ComPtr<IModelPropertyAccessor> HandleValueGetter(IModelObject* handle) {
  WRL::ComPtr<IModelObject> property;
  CHECK(SUCCEEDED(handle->GetKey(L"Value", &property, nullptr)));
  VARIANT intrinsic;
  VariantInit(&intrinsic);
  CHECK(SUCCEEDED(property->GetIntrinsicValue(&intrinsic)));
  CHECK_EQ(intrinsic.vt, VT_UNKNOWN);
  WRL::ComPtr<IModelPropertyAccessor> getter;
  CHECK(SUCCEEDED(intrinsic.punkVal->QueryInterface(
      __uuidof(IModelPropertyAccessor), &getter)));
  VariantClear(&intrinsic);
  return getter;
}

class FaultingSymbolEnumerator
    : public WRL::RuntimeClass<
          WRL::RuntimeClassFlags<WRL::RuntimeClassType::ClassicCom>,
          IDebugHostSymbolEnumerator> {
 public:
  explicit FaultingSymbolEnumerator(HRESULT status) : status_(status) {}
  IFACEMETHODIMP Reset() noexcept override { return S_OK; }
  IFACEMETHODIMP GetNext(IDebugHostSymbol** symbol) noexcept override {
    *symbol = nullptr;
    return status_;
  }

 private:
  HRESULT status_;
};

class FaultingType
    : public WRL::RuntimeClass<
          WRL::RuntimeClassFlags<WRL::RuntimeClassType::ClassicCom>,
          IDebugHostType> {
 public:
  FaultingType(IDebugHostType* type, SymbolKind kind, HRESULT status,
               bool fail_get_next)
      : type_(type),
        kind_(kind),
        status_(status),
        fail_get_next_(fail_get_next) {}

  IFACEMETHODIMP EnumerateChildren(
      SymbolKind kind, PCWSTR name,
      IDebugHostSymbolEnumerator** enumerator) noexcept override {
    if (kind != kind_) return type_->EnumerateChildren(kind, name, enumerator);
    *enumerator = nullptr;
    if (!fail_get_next_) return status_;
    *enumerator = WRL::Make<FaultingSymbolEnumerator>(status_).Detach();
    return S_OK;
  }
  IFACEMETHODIMP GetSize(ULONG64* size) noexcept override {
    return type_->GetSize(size);
  }

  IFACEMETHODIMP GetContext(IDebugHostContext**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetSymbolKind(SymbolKind*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetName(BSTR*) noexcept override { return E_NOTIMPL; }
  IFACEMETHODIMP GetType(IDebugHostType**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetContainingModule(IDebugHostModule**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP CompareAgainst(IDebugHostSymbol*, ULONG,
                                bool*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetTypeKind(TypeKind*) noexcept override { return E_NOTIMPL; }
  IFACEMETHODIMP GetBaseType(IDebugHostType**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetHashCode(ULONG*) noexcept override { return E_NOTIMPL; }
  IFACEMETHODIMP GetIntrinsicType(IntrinsicKind*, VARTYPE*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetBitField(ULONG*, ULONG*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetPointerKind(PointerKind*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetMemberType(IDebugHostType**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP CreatePointerTo(PointerKind,
                                 IDebugHostType**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetArrayDimensionality(ULONG64*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetArrayDimensions(ULONG64,
                                    ArrayDimension*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP CreateArrayOf(ULONG64, ArrayDimension*,
                               IDebugHostType**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetFunctionCallingConvention(
      CallingConventionKind*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetFunctionReturnType(IDebugHostType**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetFunctionParameterTypeCount(ULONG64*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetFunctionParameterTypeAt(
      ULONG64, IDebugHostType**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP IsGeneric(bool*) noexcept override { return E_NOTIMPL; }
  IFACEMETHODIMP GetGenericArgumentCount(ULONG64*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetGenericArgumentAt(ULONG64,
                                      IDebugHostSymbol**) noexcept override {
    return E_NOTIMPL;
  }

 private:
  WRL::ComPtr<IDebugHostType> type_;
  SymbolKind kind_;
  HRESULT status_;
  bool fail_get_next_;
};

// Inject host statuses without relying on the SDK's choice of missing-field
// HRESULT. All successful raw accesses still use real native objects.
class RawProbeModel
    : public WRL::RuntimeClass<
          WRL::RuntimeClassFlags<WRL::RuntimeClassType::ClassicCom>,
          IModelObject> {
 public:
  RawProbeModel(IModelObject* object, const wchar_t* field,
                HRESULT value_status, HRESULT reference_status,
                IDebugHostType* type = nullptr)
      : object_(object),
        field_(field),
        value_status_(value_status),
        reference_status_(reference_status),
        type_(type) {}

  bool fell_through() const { return fell_through_; }
  void SetTypeInfoStatus(HRESULT status) {
    override_type_info_ = true;
    type_info_status_ = status;
  }

  IFACEMETHODIMP GetRawValue(SymbolKind kind, PCWSTR name, ULONG flags,
                             IModelObject** object) noexcept override {
    CHECK_EQ(kind, SymbolField);
    CHECK_EQ(flags, RawSearchNone);
    if (wcscmp(name, field_) == 0) {
      probed_field_ = true;
      if (value_status_ != S_OK) {
        *object = nullptr;
        return value_status_;
      }
    } else if (probed_field_) {
      fell_through_ = true;
    }
    return object_->GetRawValue(kind, name, flags, object);
  }
  IFACEMETHODIMP GetRawReference(SymbolKind kind, PCWSTR name, ULONG flags,
                                 IModelObject** object) noexcept override {
    CHECK_EQ(kind, SymbolField);
    CHECK_EQ(flags, RawSearchNone);
    if (wcscmp(name, field_) == 0) {
      probed_field_ = true;
      if (reference_status_ != S_OK) {
        *object = nullptr;
        return reference_status_;
      }
    } else if (probed_field_) {
      fell_through_ = true;
    }
    return object_->GetRawReference(kind, name, flags, object);
  }
  IFACEMETHODIMP GetTypeInfo(IDebugHostType** type) noexcept override {
    if (override_type_info_) {
      *type = nullptr;
      return type_info_status_;
    }
    return type_ ? type_.CopyTo(type) : object_->GetTypeInfo(type);
  }
  IFACEMETHODIMP GetContext(IDebugHostContext** context) noexcept override {
    return object_->GetContext(context);
  }
  IFACEMETHODIMP GetKind(ModelObjectKind* kind) noexcept override {
    return object_->GetKind(kind);
  }
  IFACEMETHODIMP GetLocation(Location* location) noexcept override {
    return object_->GetLocation(location);
  }

  IFACEMETHODIMP GetIntrinsicValue(VARIANT*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetIntrinsicValueAs(VARTYPE, VARIANT*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetKeyValue(PCWSTR, IModelObject**,
                             IKeyStore**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP SetKeyValue(PCWSTR, IModelObject*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP EnumerateKeyValues(IKeyEnumerator**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP EnumerateRawValues(SymbolKind, ULONG,
                                    IRawEnumerator**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP Dereference(IModelObject**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP TryCastToRuntimeType(IModelObject**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetConcept(REFIID, IUnknown**, IKeyStore**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetTargetInfo(Location*, IDebugHostType**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetNumberOfParentModels(ULONG64*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetParentModel(ULONG64, IModelObject**,
                                IModelObject**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP AddParentModel(IModelObject*, IModelObject*,
                                bool) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP RemoveParentModel(IModelObject*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetKey(PCWSTR, IModelObject**, IKeyStore**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetKeyReference(PCWSTR, IModelObject**,
                                 IKeyStore**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP SetKey(PCWSTR, IModelObject*, IKeyStore*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP ClearKeys() noexcept override { return E_NOTIMPL; }
  IFACEMETHODIMP EnumerateKeys(IKeyEnumerator**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP EnumerateKeyReferences(IKeyEnumerator**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP SetConcept(REFIID, IUnknown*, IKeyStore*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP ClearConcepts() noexcept override { return E_NOTIMPL; }
  IFACEMETHODIMP EnumerateRawReferences(SymbolKind, ULONG,
                                        IRawEnumerator**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP SetContextForDataModel(IModelObject*,
                                        IUnknown*) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP GetContextForDataModel(IModelObject*,
                                        IUnknown**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP Compare(IModelObject*, IModelObject**) noexcept override {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP IsEqualTo(IModelObject*, bool*) noexcept override {
    return E_NOTIMPL;
  }

 private:
  WRL::ComPtr<IModelObject> object_;
  const wchar_t* field_;
  HRESULT value_status_;
  HRESULT reference_status_;
  WRL::ComPtr<IDebugHostType> type_;
  bool probed_field_ = false;
  bool fell_through_ = false;
  bool override_type_info_ = false;
  HRESULT type_info_status_ = S_OK;
};

class RegisterHandleModel : public RawProbeModel {
 public:
  RegisterHandleModel(IModelObject* object, const wchar_t* field,
                      IModelObject* value)
      : RawProbeModel(object, field, S_OK, E_NOT_SET),
        field_(field),
        value_(value) {}

  IFACEMETHODIMP GetRawValue(SymbolKind kind, PCWSTR name, ULONG flags,
                             IModelObject** object) noexcept override {
    CHECK_EQ(kind, SymbolField);
    CHECK_EQ(flags, RawSearchNone);
    if (wcscmp(name, field_) == 0) return value_.CopyTo(object);
    return RawProbeModel::GetRawValue(kind, name, flags, object);
  }
  IFACEMETHODIMP GetLocation(Location*) noexcept override { return E_NOT_SET; }

 private:
  const wchar_t* field_;
  WRL::ComPtr<IModelObject> value_;
};

void CheckNativeHandleView(IDebugClient5* client) {
  WRL::ComPtr<IHostDataModelAccess> access;
  CHECK(SUCCEEDED(
      client->QueryInterface(__uuidof(IHostDataModelAccess), &access)));
  WRL::ComPtr<IDataModelManager> manager;
  WRL::ComPtr<IDebugHost> host;
  CHECK(SUCCEEDED(access->GetDataModel(&manager, &host)));
  WRL::ComPtr<IDebugHostContext> context;
  CHECK(SUCCEEDED(host->GetCurrentContext(&context)));
  WRL::ComPtr<IDebugHostEvaluator2> evaluator;
  CHECK(SUCCEEDED(host.As(&evaluator)));
  auto handle = Evaluate(evaluator.Get(), context.Get(), L"object");
  uint64_t slot = ModelNumber(RawField(handle.Get(), L"location_").Get());
  WRL::ComPtr<IDebugHostMemory> memory;
  CHECK(SUCCEEDED(host.As(&memory)));
  Address expected;
  ULONG64 read = 0;
  CHECK_EQ(memory->ReadBytes(context.Get(), Location(slot), &expected,
                             sizeof(expected), &read),
           S_OK);
  CHECK_EQ(read, sizeof(expected));

  WRL::ComPtr<IModelObject> value;
  CHECK(SUCCEEDED(handle->GetKeyValue(L"Value", &value, nullptr)));
  WRL::ComPtr<IDebugHostType> type;
  HRESULT type_status = value->GetTypeInfo(&type);
  BSTR native_name = nullptr;
  if (type) CHECK(SUCCEEDED(type->GetName(&native_name)));
  std::wstring type_name =
      native_name ? std::wstring(native_name, SysStringLen(native_name))
                  : L"<none>";
  SysFreeString(native_name);
  Location location;
  HRESULT location_status = value->GetLocation(&location);
  bool addressable = SUCCEEDED(location_status) && location.IsVirtualAddress();
  WRL::ComPtr<IModelObject> raw;
  HRESULT raw_status =
      value->GetRawValue(SymbolField, L"ptr_", RawSearchNone, &raw);
  fprintf(stdout,
          "d8 object.Value: type=0x%08lx %ls; location=0x%08lx 0x%llx "
          "(slot 0x%llx); ptr_=0x%08lx 0x%llx (expected 0x%llx)\n",
          type_status, type_name.c_str(), location_status,
          addressable ? location.GetOffset() : 0, slot, raw_status,
          SUCCEEDED(raw_status) && raw ? ModelNumber(raw.Get()) : 0,
          static_cast<uint64_t>(expected));
  fflush(stdout);
  CHECK(SUCCEEDED(type_status));
  CHECK_NOT_NULL(type.Get());
  CHECK(type_name.starts_with(L"v8::internal::Tagged<"));
  ULONG64 size;
  CHECK(SUCCEEDED(type->GetSize(&size)));
  CHECK_EQ(size, sizeof(Address));
  CHECK(addressable);
  CHECK_EQ(location.GetOffset(), slot);
  CHECK(SUCCEEDED(raw_status));
  CHECK_NOT_NULL(raw.Get());
  CHECK_EQ(ModelNumber(raw.Get()), expected);
}

void CheckStringCharacters(IDataModelManager* manager, IModelObject* value) {
  WRL::ComPtr<IModelObject> characters;
  CHECK(SUCCEEDED(value->GetKeyValue(L"chars", &characters, nullptr)));
  WRL::ComPtr<IUnknown> index_concept;
  CHECK(SUCCEEDED(characters->GetConcept(__uuidof(IIndexableConcept),
                                         &index_concept, nullptr)));
  WRL::ComPtr<IIndexableConcept> indexable;
  CHECK(SUCCEEDED(index_concept.As(&indexable)));
  constexpr char kExpectedCharacters[] = "native handle string";
  for (size_t i = 0; i < sizeof(kExpectedCharacters) - 1; ++i) {
    VARIANT number;
    VariantInit(&number);
    number.vt = VT_UI8;
    number.ullVal = i;
    WRL::ComPtr<IModelObject> index;
    CHECK(SUCCEEDED(
        manager->CreateIntrinsicObject(ObjectIntrinsic, &number, &index)));
    IModelObject* indices[] = {index.Get()};
    WRL::ComPtr<IModelObject> character;
    CHECK(SUCCEEDED(
        indexable->GetAt(characters.Get(), 1, indices, &character, nullptr)));
    CHECK_EQ(ModelNumber(character.Get()),
             static_cast<uint8_t>(kExpectedCharacters[i]));
  }
}

void CheckHandleFailures(IDataModelManager* manager, IDebugHostMemory* memory,
                         IDebugHostContext* context,
                         IDebugHostEvaluator2* evaluator,
                         IModelObject* fixture) {
  uint64_t scratch = ModelNumber(RawField(fixture, L"scratch").Get());
  uint64_t inaccessible = ModelNumber(RawField(fixture, L"inaccessible").Get());
  uint64_t partial = ModelNumber(RawField(fixture, L"partial").Get());
  ULONG64 read = 0;
  Address data = 0;
  CHECK(FAILED(memory->ReadBytes(context, Location(inaccessible), &data,
                                 sizeof(data), &read)));
  CHECK_EQ(read, 0);
  auto values = RawField(fixture, L"zero");
  auto handle = RawField(values.Get(), L"handle");
  auto getter = HandleValueGetter(handle.Get());

  auto padded = RawField(fixture, L"padded");
  WRL::ComPtr<IModelObject> padded_value;
  CHECK(SUCCEEDED(getter->GetValue(L"Value", padded.Get(), &padded_value)));
  CHECK(ModelDisplay(padded_value.Get()) == L"42 (0x2a)");

  for (const auto& entry :
       {std::pair{handle, L"location_"},
        std::pair{RawField(fixture, L"raw_direct"), L"obj_"}}) {
    auto field = RawField(entry.first.Get(), entry.second);
    WRL::ComPtr<IDebugHostType> type;
    CHECK(SUCCEEDED(field->GetTypeInfo(&type)));
    bool indirect = wcscmp(entry.second, L"location_") == 0;
    for (const auto& test :
         {std::pair{L"zero", L"0 (0x0)"}, std::pair{L"positive", L"42 (0x2a)"},
          std::pair{L"empty", L"<empty>"}}) {
      uint64_t tagged = ModelNumber(
          RawField(RawField(fixture, test.first).Get(), L"expected").Get());
      bool empty = wcscmp(test.first, L"empty") == 0;
      VARIANT number;
      VariantInit(&number);
      number.vt = VT_UI8;
      number.ullVal = indirect ? (empty ? 0 : scratch + 256) : tagged;
      if (indirect && !empty) {
        WriteAddress(memory, context, Location(scratch + 256), tagged);
      }
      WRL::ComPtr<IModelObject> intrinsic;
      CHECK(SUCCEEDED(manager->CreateTypedIntrinsicObject(&number, type.Get(),
                                                          &intrinsic)));
      auto registers = WRL::Make<RegisterHandleModel>(
          entry.first.Get(), entry.second, intrinsic.Get());
      WRL::ComPtr<IModelObject> result;
      CHECK(SUCCEEDED(getter->GetValue(L"Value", registers.Get(), &result)));
      CHECK(ModelDisplay(result.Get()) == test.second);
      Location location;
      if (!indirect && !empty) {
        CHECK(FAILED(result->GetLocation(&location)) ||
              !location.IsVirtualAddress());
      }
    }
  }

  auto check_error = [&](IModelObject* input, HRESULT expected_status,
                         const wchar_t* expected_message) {
    WRL::ComPtr<IModelObject> result;
    HRESULT status = getter->GetValue(L"Value", input, &result);
    if (SUCCEEDED(status)) {
      fprintf(stderr, "Expected handle error '%ls', got 0x%08lx: %ls\n",
              expected_message, status, ModelDisplay(result.Get()).c_str());
    }
    CHECK(FAILED(status));
    if (expected_status != S_OK) CHECK_EQ(status, expected_status);
    CHECK_NOT_NULL(result.Get());
    std::wstring display = ModelDisplay(result.Get());
    if (display != expected_message) {
      fprintf(stderr, "Handle error 0x%08lx: %ls\n", status, display.c_str());
    }
    CHECK(display == expected_message);
  };
  const HRESULT missing_statuses[] = {E_FAIL, E_BOUNDS, E_NOT_SET};
  for (HRESULT value_status : missing_statuses) {
    for (HRESULT reference_status : missing_statuses) {
      for (const wchar_t* name : {L"raw_direct", L"raw_pointer", L"raw_local",
                                  L"raw_handle", L"padded"}) {
        auto object = RawField(fixture, name);
        auto probe = WRL::Make<RawProbeModel>(object.Get(), L"location_",
                                              value_status, reference_status);
        WRL::ComPtr<IModelObject> result;
        CHECK(SUCCEEDED(getter->GetValue(L"Value", probe.Get(), &result)));
        CHECK(ModelDisplay(result.Get()) == L"42 (0x2a)");
        CHECK(probe->fell_through());
      }
#ifdef V8_ENABLE_DIRECT_HANDLE
      const wchar_t* inherited_field = L"obj_";
#else
      const wchar_t* inherited_field = L"handle_";
#endif
      for (const auto& entry : {std::pair{L"multiple_storage", L"location_"},
                                std::pair{L"raw_local", L"local_"},
                                std::pair{L"padded", inherited_field}}) {
        auto object = RawField(fixture, entry.first);
        auto probe = WRL::Make<RawProbeModel>(object.Get(), entry.second,
                                              value_status, reference_status);
        check_error(probe.Get(), value_status,
                    L"Unable to read handle storage");
        CHECK(!probe->fell_through());
      }
    }
  }
  auto raw_direct = RawField(fixture, L"raw_direct");
  WRL::ComPtr<IDebugHostType> raw_type;
  CHECK(SUCCEEDED(raw_direct->GetTypeInfo(&raw_type)));
  for (SymbolKind kind : {SymbolField, SymbolBaseClass}) {
    for (bool fail_get_next : {false, true}) {
      for (HRESULT status :
           {E_FAIL, E_BOUNDS, E_NOT_SET, E_ACCESSDENIED, E_ABORT, S_OK}) {
        // Only GetNext's E_BOUNDS is proof of completed enumeration.
        if (fail_get_next && status == E_BOUNDS) continue;
        auto type = WRL::Make<FaultingType>(raw_type.Get(), kind, status,
                                            fail_get_next);
        auto probe = WRL::Make<RawProbeModel>(raw_direct.Get(), L"location_",
                                              E_NOT_SET, E_NOT_SET, type.Get());
        HRESULT expected = status == S_OK ? E_NOTIMPL : status;
        check_error(probe.Get(), expected,
                    expected == E_NOTIMPL
                        ? L"Unsupported handle layout or missing type symbols"
                        : L"Unable to read handle storage");
        CHECK(!probe->fell_through());
      }
    }
  }
  for (HRESULT status : {S_OK, E_NOT_SET, E_ABORT}) {
    auto probe = WRL::Make<RawProbeModel>(raw_direct.Get(), L"location_",
                                          E_NOT_SET, E_NOT_SET);
    probe->SetTypeInfoStatus(status);
    check_error(probe.Get(), status == E_ABORT ? E_ABORT : E_NOTIMPL,
                status == E_ABORT
                    ? L"Unable to read handle storage"
                    : L"Unsupported handle layout or missing type symbols");
    CHECK(!probe->fell_through());
  }
  auto raw_storage = RawField(raw_direct.Get(), L"obj_");
  for (HRESULT status :
       {S_OK, E_NOT_SET, E_ACCESSDENIED, E_ABORT, E_INVALIDARG}) {
    auto storage =
        WRL::Make<RawProbeModel>(raw_storage.Get(), L"obj_", S_OK, S_OK);
    storage->SetTypeInfoStatus(status);
    auto probe = WRL::Make<RegisterHandleModel>(raw_direct.Get(), L"obj_",
                                                storage.Get());
    check_error(probe.Get(), status == S_OK ? E_NOTIMPL : status,
                status == S_OK
                    ? L"Unsupported handle layout or missing type symbols"
                    : L"Handle value is unavailable (possibly optimized out)");
  }
  for (HRESULT status : {E_ACCESSDENIED, E_ABORT, E_INVALIDARG}) {
    for (bool value_error : {false, true}) {
      auto probe = WRL::Make<RawProbeModel>(raw_direct.Get(), L"location_",
                                            value_error ? status : E_NOT_SET,
                                            value_error ? E_NOT_SET : status);
      check_error(probe.Get(), status, L"Unable to read handle storage");
      CHECK(!probe->fell_through());
    }
  }
  auto positive = RawField(fixture, L"positive");
  auto positive_handle = RawField(positive.Get(), L"handle");
  WRL::ComPtr<IDebugHostType> positive_type;
  CHECK(SUCCEEDED(positive_handle->GetTypeInfo(&positive_type)));
  auto faulting_type =
      WRL::Make<FaultingType>(positive_type.Get(), SymbolField, E_ABORT, false);
  for (bool reference_only : {false, true}) {
    auto probe = WRL::Make<RawProbeModel>(
        positive_handle.Get(), L"location_", reference_only ? E_NOT_SET : S_OK,
        reference_only ? S_OK : E_NOT_SET, faulting_type.Get());
    WRL::ComPtr<IModelObject> result;
    CHECK(SUCCEEDED(getter->GetValue(L"Value", probe.Get(), &result)));
    CHECK(ModelDisplay(result.Get()) == L"42 (0x2a)");
    CHECK(!probe->fell_through());
  }
  fprintf(stdout, "Passed injected raw-probe and field-metadata cases.\n");

  for (const wchar_t* family : kHandleFamilies) {
    auto wrapper = RawField(values.Get(), family);
    WRL::ComPtr<IDebugHostType> type;
    CHECK(SUCCEEDED(wrapper->GetTypeInfo(&type)));
    for (uint64_t address : {inaccessible, partial}) {
      WRL::ComPtr<IModelObject> unreadable;
      CHECK(SUCCEEDED(manager->CreateTypedObject(context, Location(address),
                                                 type.Get(), &unreadable)));
      check_error(unreadable.Get(), S_OK,
                  address == partial ? L"Incomplete handle storage read"
                                     : L"Unable to read handle storage");
    }
  }

  check_error(RawField(fixture, L"unsupported").Get(), E_NOTIMPL,
              L"Unsupported handle layout or missing type symbols");
  check_error(RawField(fixture, L"narrow").Get(), E_NOTIMPL,
              L"Unsupported handle layout or missing type symbols");
  WRL::ComPtr<IModelObject> no_symbols;
  CHECK(SUCCEEDED(manager->CreateSyntheticObject(context, &no_symbols)));
  check_error(no_symbols.Get(), E_NOTIMPL,
              L"Unsupported handle layout or missing type symbols");
  WRL::ComPtr<IModelObject> unavailable;
  CHECK(SUCCEEDED(manager->CreateNoValue(&unavailable)));
  check_error(unavailable.Get(), E_NOT_SET,
              L"Handle value is unavailable (possibly optimized out)");

  WRL::ComPtr<IDebugHostType> handle_type;
  CHECK(SUCCEEDED(handle->GetTypeInfo(&handle_type)));
  WRL::ComPtr<IModelObject> view;
  CHECK(SUCCEEDED(manager->CreateTypedObject(context, Location(scratch),
                                             handle_type.Get(), &view)));
  WRL::ComPtr<IModelObject> slot_reference;
  CHECK(SUCCEEDED(view->GetRawReference(SymbolField, L"location_",
                                        RawSearchNone, &slot_reference)));
  Location slot_pointer_location;
  CHECK(SUCCEEDED(slot_reference->GetLocation(&slot_pointer_location)));
  WriteAddress(memory, context, slot_pointer_location, inaccessible);
  check_error(view.Get(), S_OK, L"Unable to read handle slot");

  read = 0;
  HRESULT partial_status =
      memory->ReadBytes(context, Location(partial), &data, sizeof(data), &read);
  CHECK(SUCCEEDED(partial_status));
  CHECK_EQ(read, sizeof(data) / 2);
  WriteAddress(memory, context, slot_pointer_location, partial);
  check_error(view.Get(), HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY),
              L"Incomplete handle slot read");

  auto object = RawField(fixture, L"object");
  uint64_t tagged = ModelNumber(RawField(object.Get(), L"expected").Get());
  WRL::ComPtr<IModelObject> strong;
  CHECK(SUCCEEDED(RawField(object.Get(), L"handle")
                      ->GetKeyValue(L"Value", &strong, nullptr)));
  WriteAddress(memory, context, slot_pointer_location, scratch + 256);
  WriteAddress(memory, context, Location(scratch + 256),
               tagged | kWeakHeapObjectMask);
  WRL::ComPtr<IModelObject> weak;
  CHECK(SUCCEEDED(view->GetKeyValue(L"Value", &weak, nullptr)));
  CHECK(ModelDisplay(weak.Get()) ==
        L"weak ref to " + ModelDisplay(strong.Get()));
  WriteAddress(memory, context, Location(scratch + 256),
               kClearedWeakHeapObjectLower32);
  weak.Reset();
  CHECK(SUCCEEDED(view->GetKeyValue(L"Value", &weak, nullptr)));
  CHECK(ModelDisplay(weak.Get()) == L"cleared weak ref");

  uint64_t number = ModelNumber(RawField(fixture, L"partial_number").Get());
  std::wostringstream expression;
  expression << L"@$v8object(0x" << std::hex << number
             << L", \"v8::internal::HeapNumber\")";
  std::wstring display =
      ModelDisplay(Evaluate(evaluator, context, expression.str()).Get());
  fprintf(stdout, "Partial HeapNumber: %ls\n", display.c_str());
  std::wostringstream expected;
  expected << L"0x" << std::hex << number << L" <v8::internal::HeapNumber>";
  CHECK(display == expected.str());
  fprintf(stdout,
          "Passed unreadable, short-read, missing-layout, unavailable, "
          "and weak-reference cases.\n");
}

#ifndef V8_COMPRESS_POINTERS
void CheckGuessedHandleTypes(IDataModelManager* manager,
                             IDebugHostMemory* memory,
                             IDebugHostContext* context,
                             IModelObject* fixture) {
  uint64_t scratch = ModelNumber(RawField(fixture, L"scratch").Get());
  uint64_t tagged = ModelNumber(RawField(fixture, L"guessed_value").Get());
  uint64_t slot = scratch + 256;
  static IDebugHostMemory* callback_memory = nullptr;
  static IDebugHostContext* callback_context = nullptr;
  CHECK_EQ(callback_memory, nullptr);
  CHECK_EQ(callback_context, nullptr);
  callback_memory = memory;
  callback_context = context;
  auto candidates = d::GetObjectProperties(
      tagged,
      [](uintptr_t address, void* destination, size_t byte_count) {
        ULONG64 read = 0;
        HRESULT status =
            callback_memory->ReadBytes(callback_context, Location(address),
                                       destination, byte_count, &read);
        return status == S_OK && read == byte_count
                   ? d::MemoryAccessResult::kOk
                   : d::MemoryAccessResult::kAddressNotValid;
      },
      {});
  callback_memory = nullptr;
  callback_context = nullptr;
  // Require a real candidate, not just unreadable Map memory. Compressed
  // builds can resolve a known Map instead, so this fixture is uncompressed.
  CHECK_NOT_NULL(candidates.get());
  CHECK_EQ(candidates->num_guessed_types, 1);
  CHECK(std::string_view(candidates->guessed_types[0]) ==
        "v8::internal::SeqOneByteString");
  auto check_guess = [&](IModelObject* value, uint64_t expected_slot) {
    WRL::ComPtr<IUnknown> keys_concept;
    CHECK(SUCCEEDED(value->GetConcept(__uuidof(IDynamicKeyProviderConcept),
                                      &keys_concept, nullptr)));
    WRL::ComPtr<IDynamicKeyProviderConcept> keys;
    CHECK(SUCCEEDED(keys_concept.As(&keys)));
    WRL::ComPtr<IModelObject> guessed;
    bool has_key = false;
    CHECK(SUCCEEDED(keys->GetKey(
        value, L"guessed type v8::internal::SeqOneByteString",
        expected_slot ? guessed.GetAddressOf() : nullptr, nullptr, &has_key)));
    CHECK_EQ(has_key, expected_slot != 0);
    if (has_key) {
      Location location;
      CHECK(SUCCEEDED(guessed->GetLocation(&location)));
      CHECK(location.IsVirtualAddress());
      CHECK_EQ(location.GetOffset(), expected_slot);
    }
  };
  auto zero = RawField(fixture, L"zero");
  auto handle = RawField(zero.Get(), L"handle");
  auto getter = HandleValueGetter(handle.Get());
  WriteAddress(memory, context, Location(slot), tagged);

  for (const auto& entry :
       {std::pair{handle, L"location_"},
        std::pair{RawField(fixture, L"raw_direct"), L"obj_"}}) {
    WRL::ComPtr<IDebugHostType> type;
    CHECK(SUCCEEDED(entry.first->GetTypeInfo(&type)));
    WRL::ComPtr<IModelObject> view;
    CHECK(SUCCEEDED(manager->CreateTypedObject(context, Location(scratch),
                                               type.Get(), &view)));
    WRL::ComPtr<IModelObject> reference;
    CHECK(SUCCEEDED(view->GetRawReference(SymbolField, entry.second,
                                          RawSearchNone, &reference)));
    Location location;
    CHECK(SUCCEEDED(reference->GetLocation(&location)));
    CHECK(location.IsVirtualAddress());
    bool indirect = wcscmp(entry.second, L"location_") == 0;
    WriteAddress(memory, context, location, indirect ? slot : tagged);
    WRL::ComPtr<IModelObject> value;
    CHECK(SUCCEEDED(getter->GetValue(L"Value", view.Get(), &value)));
    check_guess(value.Get(), indirect ? slot : location.GetOffset());

    WRL::ComPtr<IDebugHostType> storage_type;
    CHECK(SUCCEEDED(reference->GetTypeInfo(&storage_type)));
    VARIANT number;
    VariantInit(&number);
    number.vt = VT_UI8;
    number.ullVal = indirect ? slot : tagged;
    WRL::ComPtr<IModelObject> intrinsic;
    CHECK(SUCCEEDED(manager->CreateTypedIntrinsicObject(
        &number, storage_type.Get(), &intrinsic)));
    // A recovered indirect pointer still identifies a tagged slot. A direct
    // register value has no tagged backing storage and must not invent one.
    auto registers = WRL::Make<RegisterHandleModel>(
        entry.first.Get(), entry.second, intrinsic.Get());
    value.Reset();
    CHECK(SUCCEEDED(getter->GetValue(L"Value", registers.Get(), &value)));
    check_guess(value.Get(), indirect ? slot : 0);
    if (!indirect) {
      CHECK(FAILED(value->GetLocation(&location)) ||
            !location.IsVirtualAddress());
    }
  }
  fprintf(stdout,
          "Passed guessed-type candidates and tagged storage addresses.\n");
}
#endif

void CheckOptimizedHandle(IDebugControl4* control, IDebugSymbols3* symbols,
                          IDebugHost* host, IDebugHostEvaluator2* evaluator,
                          MyOutput* output) {
  CHECK(SUCCEEDED(control->SetExecutionStatus(DEBUG_STATUS_GO)));
  CHECK(SUCCEEDED(control->WaitForEvent(0, INFINITE)));
  output->ClearLog();
  CHECK(SUCCEEDED(control->Execute(DEBUG_OUTCTL_ALL_CLIENTS, "dv /t /v",
                                   DEBUG_EXECUTE_ECHO)));
  fprintf(stdout, "%s\n", output->GetLog().c_str());
  fflush(stdout);
  WRL::ComPtr<IDebugHostContext> context;
  CHECK(SUCCEEDED(host->GetCurrentContext(&context)));
  auto live = Evaluate(evaluator, context.Get(), L"@$curframe.Parameters.live");
  Location location;
  HRESULT status = live->GetLocation(&location);
  CHECK(FAILED(status) || !location.IsVirtualAddress());
  WRL::ComPtr<IModelObject> value;
  CHECK(SUCCEEDED(live->GetKeyValue(L"Value", &value, nullptr)));
  CHECK(ModelDisplay(value.Get()) == L"42 (0x2a)");

  // DbgModel can omit locals whose storage has been optimized out. Verify the
  // declaration in the native PDB scope rather than requiring a model key.
  WRL::ComPtr<IDebugSymbolGroup2> scope;
  CHECK(SUCCEEDED(
      symbols->GetScopeSymbolGroup2(DEBUG_SCOPE_GROUP_ALL, nullptr, &scope)));
  ULONG count = 0;
  CHECK(SUCCEEDED(scope->GetNumberSymbols(&count)));
  bool found = false;
  for (ULONG i = 0; i < count; ++i) {
    wchar_t name[256];
    CHECK_EQ(scope->GetSymbolNameWide(i, name, 256, nullptr), S_OK);
    if (wcscmp(name, L"unavailable") != 0) continue;
    found = true;
    ULONG64 address;
    ULONG reg;
    CHECK(FAILED(scope->GetSymbolOffset(i, &address)));
    CHECK(FAILED(scope->GetSymbolRegister(i, &reg)));
  }
  CHECK(found);
  WRL::ComPtr<IModelObject> unavailable;
  status = evaluator->EvaluateExtendedExpression(
      context.Get(), L"unavailable", nullptr, &unavailable, nullptr);
  fprintf(stdout, "Native unavailable local: 0x%08lx\n", status);
  if (unavailable) {
    auto getter = HandleValueGetter(live.Get());
    WRL::ComPtr<IModelObject> error;
    CHECK(FAILED(getter->GetValue(L"Value", unavailable.Get(), &error)));
    CHECK(ModelDisplay(error.Get()) ==
          L"Handle value is unavailable (possibly optimized out)");
  } else {
    CHECK(FAILED(status));
  }
  fprintf(stdout,
          "Passed recovered register and genuinely unavailable handle.\n");
}

}  // namespace

bool FileExists(const std::wstring& path) {
  DWORD attr = GetFileAttributesW(path.c_str());
  return (attr != INVALID_FILE_ATTRIBUTES &&
          !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

void RunTests() {
  // Initialize COM... Though it doesn't seem to matter if you don't!
  ComScope com_scope;
  CHECK(SUCCEEDED(com_scope.hr()));

  // The module directory also contains this test's data dependencies.
  std::wstring directory = GetTestDirectory();

  // Get the Debug client
  WRL::ComPtr<IDebugClient5> p_client;
  HRESULT hr = DebugCreate(__uuidof(IDebugClient5), &p_client);
  CHECK(SUCCEEDED(hr));

  WRL::ComPtr<IDebugSymbols3> p_symbols;
  hr = p_client->QueryInterface(__uuidof(IDebugSymbols3), &p_symbols);
  CHECK(SUCCEEDED(hr));

  // Symbol loading fails if the pdb is in the same folder as the exe, but it's
  // not on the path.
  hr = p_symbols->SetSymbolPathWide(directory.c_str());
  CHECK(SUCCEEDED(hr));

  // Set the event callbacks
  MyCallback callback;
  hr = p_client->SetEventCallbacks(&callback);
  CHECK(SUCCEEDED(hr));

  // The test file can be copied in different places depending on if we are in
  // an Edge or V8 enlistment.
  std::wstring test_file_path =
      directory + L"\\obj\\tools\\v8windbg\\v8windbg-test-script.js";
  if (!FileExists(test_file_path)) {
    test_file_path =
        directory + L"\\obj\\v8\\tools\\v8windbg\\v8windbg-test-script.js";
  }
  // Launch the process with the debugger attached
  std::wstring command_line =
      std::wstring(L"\"") + directory + std::wstring(L"\\d8.exe\" \"") +
      test_file_path + std::wstring(L"\" \"--expose-externalize-string\"");

  DEBUG_CREATE_PROCESS_OPTIONS proc_options;
  proc_options.CreateFlags = DEBUG_PROCESS;
  proc_options.EngCreateFlags = 0;
  proc_options.VerifierFlags = 0;
  proc_options.Reserved = 0;
  hr = p_client->CreateProcessWide(
      0, const_cast<wchar_t*>(command_line.c_str()), DEBUG_PROCESS);
  CHECK(SUCCEEDED(hr));

  // Wait for the attach event
  WRL::ComPtr<IDebugControl4> p_debug_control;
  hr = p_client->QueryInterface(__uuidof(IDebugControl4), &p_debug_control);
  CHECK(SUCCEEDED(hr));
  hr = p_debug_control->WaitForEvent(0, INFINITE);
  CHECK(SUCCEEDED(hr));

  // Break again after non-delay-load modules are loaded.
  hr = p_debug_control->AddEngineOptions(DEBUG_ENGOPT_INITIAL_BREAK);
  CHECK(SUCCEEDED(hr));
  hr = p_debug_control->WaitForEvent(0, INFINITE);
  CHECK(SUCCEEDED(hr));

  // Set a breakpoint in a C++ function called by the script.
  hr = SetBreakpointInV8OrD8(p_debug_control, "v8::internal::JsonStringify");
  CHECK(SUCCEEDED(hr));

  hr = p_debug_control->SetExecutionStatus(DEBUG_STATUS_GO);
  CHECK(SUCCEEDED(hr));

  // Wait for the breakpoint.
  hr = p_debug_control->WaitForEvent(0, INFINITE);
  CHECK(SUCCEEDED(hr));

  ULONG type, proc_id, thread_id, desc_used;
  uint8_t desc[1024];
  hr = p_debug_control->GetLastEventInformation(
      &type, &proc_id, &thread_id, nullptr, 0, nullptr,
      reinterpret_cast<PSTR>(desc), 1024, &desc_used);
  CHECK(SUCCEEDED(hr));

  LoadExtensionScope extension_loaded(
      p_debug_control, directory + std::wstring(L"\\v8windbg.dll"));

  // Set the output callbacks after the extension is loaded, so it gets
  // destroyed before the extension unloads. This avoids reporting incorrectly
  // reporting that the output buffer was leaked during extension teardown.
  MyOutput output(p_client);

  // Set stepping mode.
  hr = p_debug_control->SetCodeLevel(DEBUG_LEVEL_SOURCE);
  CHECK(SUCCEEDED(hr));

  // Do some actual testing
  RunAndCheckOutput("bitfields",
                    "p;dx replacer.Value.shared_function_info.flags",
                    {"kNamedExpression"}, &output, p_debug_control.Get());
  CheckNativeHandleView(p_client.Get());

#ifdef V8_ENABLE_SANDBOX
  // "raw_characters" only available when the sandbox and pointer compression
  // are enabled.
  RunAndCheckOutput(
      "in-object properties", "dx object.Value.@\"in-object properties\"[1]",
      {"raw_characters", "\"external\""}, &output, p_debug_control.Get());
#endif

  RunAndCheckOutput("arrays of structs",
                    "dx object.Value.map.instance_descriptors.entries[1].key",
                    {"\"secondProp\"", "SeqOneByteString"}, &output,
                    p_debug_control.Get());

  // TODO(v8:11527): enable this when symbol information for the in-Isolate
  // builtins is available.
  // RunAndCheckOutput(
  //     "local variables",
  //     "dx -r1 @$curthread.Stack.Frames.Where(f => "
  //     "f.ToDisplayString().Contains(\"InterpreterEntryTrampoline\")).Skip(1)."
  //     "First().LocalVariables.@\"memory interpreted as Objects\"",
  //     {"\"hello\""}, &output, p_debug_control.Get());

  RunAndCheckOutput("js stack", "dx @$jsstack()[0].function_name",
                    {"\"a\"", "SeqOneByteString"}, &output,
                    p_debug_control.Get());

  // Ensure script metadata is readable (script name/source strings surfaced).
  RunAndCheckOutput("js stack script_name", "dx @$jsstack()[0].script_name",
                    {"script.js"}, &output, p_debug_control.Get());

  RunAndCheckOutput("js stack script_source", "dx @$jsstack()[0].script_source",
                    {"externalizeString"}, &output, p_debug_control.Get());

  RunAndCheckOutput("js stack", "dx @$jsstack()[1].function_name",
                    {"\"b\"", "SeqOneByteString"}, &output,
                    p_debug_control.Get());

  RunAndCheckOutput("js stack", "dx @$jsstack()[2].function_name",
                    {"empty_string \"\"", "SeqOneByteString"}, &output,
                    p_debug_control.Get());

  // Test for @$curisolate(). This should have the same output with
  // `dx v8::internal::g_current_isolate_`.
  output.ClearLog();
  CHECK(SUCCEEDED(p_debug_control->Execute(
      DEBUG_OUTCTL_ALL_CLIENTS, "dx v8::internal::g_current_isolate_",
      DEBUG_EXECUTE_ECHO)));
  size_t addr_pos = output.GetLog().find("0x");
  CHECK(addr_pos != std::string::npos);
  std::string expected_output = output.GetLog().substr(addr_pos);

  output.ClearLog();
  CHECK(SUCCEEDED(p_debug_control->Execute(
      DEBUG_OUTCTL_ALL_CLIENTS, "dx @$curisolate()", DEBUG_EXECUTE_ECHO)));
  CHECK_EQ(output.GetLog().substr(output.GetLog().find("0x")), expected_output);

  // Detach before exiting
  hr = p_client->DetachProcesses();
  CHECK(SUCCEEDED(hr));
  CHECK(SUCCEEDED(p_client->SetEventCallbacks(nullptr)));
}

void RunHandleTests(bool optimized) {
  ComScope com_scope;
  CHECK(SUCCEEDED(com_scope.hr()));
  std::wstring directory = GetTestDirectory();
  WRL::ComPtr<IDebugClient5> client;
  CHECK(SUCCEEDED(DebugCreate(__uuidof(IDebugClient5), &client)));
  WRL::ComPtr<IDebugSymbols3> symbols;
  CHECK(SUCCEEDED(client.As(&symbols)));
  CHECK(SUCCEEDED(symbols->SetSymbolPathWide(directory.c_str())));
  MyCallback callback;
  CHECK(SUCCEEDED(client->SetEventCallbacks(&callback)));
  std::wstring command = L"\"" + directory + L"\\v8windbg_handle_fixture.exe\"";
  if (optimized) command += L" --optimized";
  CHECK(SUCCEEDED(client->CreateProcessWide(0, command.data(), DEBUG_PROCESS)));
  WRL::ComPtr<IDebugControl4> control;
  CHECK(SUCCEEDED(client.As(&control)));
  CHECK(SUCCEEDED(control->WaitForEvent(0, INFINITE)));
  CHECK(SUCCEEDED(control->AddEngineOptions(DEBUG_ENGOPT_INITIAL_BREAK)));
  CHECK(SUCCEEDED(control->WaitForEvent(0, INFINITE)));
  CHECK(SUCCEEDED(
      SetBreakpoint(control, "v8windbg_handle_fixture!V8WindbgHandleAnchor")));
  CHECK(SUCCEEDED(control->SetExecutionStatus(DEBUG_STATUS_GO)));
  CHECK(SUCCEEDED(control->WaitForEvent(0, INFINITE)));
  LoadExtensionScope extension_loaded(control, directory + L"\\v8windbg.dll");
  MyOutput output(client);

  WRL::ComPtr<IHostDataModelAccess> access;
  CHECK(SUCCEEDED(client.As(&access)));
  WRL::ComPtr<IDataModelManager> manager;
  WRL::ComPtr<IDebugHost> host;
  CHECK(SUCCEEDED(access->GetDataModel(&manager, &host)));
  WRL::ComPtr<IDebugHostMemory> memory;
  CHECK(SUCCEEDED(host.As(&memory)));
  WRL::ComPtr<IDebugHostContext> context;
  CHECK(SUCCEEDED(host->GetCurrentContext(&context)));
  WRL::ComPtr<IDebugHostEvaluator2> evaluator;
  CHECK(SUCCEEDED(host.As(&evaluator)));
  auto pointer = Evaluate(evaluator.Get(), context.Get(),
                          L"v8windbg_handle_fixture!v8windbg_fixture");
  WRL::ComPtr<IModelObject> fixture;
  CHECK(SUCCEEDED(pointer->Dereference(&fixture)));

  const wchar_t* cases[] = {L"object",   L"string",   L"zero",
                            L"positive", L"negative", L"empty"};
  std::wstring object_display;
  for (const wchar_t* name : cases) {
    auto values = RawField(fixture.Get(), name);
    uint64_t tagged = ModelNumber(RawField(values.Get(), L"expected").Get());
    bool empty = wcscmp(name, L"empty") == 0;
    std::wstring expected = L"<empty>";
    if (!empty) {
      std::wostringstream expression;
      expression << L"@$v8object(0x" << std::hex << tagged << L")";
      expected = ModelDisplay(
          Evaluate(evaluator.Get(), context.Get(), expression.str()).Get());
    }
    if (wcscmp(name, L"zero") == 0) CHECK(expected == L"0 (0x0)");
    if (wcscmp(name, L"positive") == 0) CHECK(expected == L"42 (0x2a)");
    if (wcscmp(name, L"negative") == 0) CHECK(expected == L"-17 (0xffffffef)");
    if (wcscmp(name, L"object") == 0) object_display = expected;

    for (const wchar_t* family : kHandleFamilies) {
      auto wrapper = RawField(values.Get(), family);
      WRL::ComPtr<IModelObject> value;
      HRESULT hr = wrapper->GetKeyValue(L"Value", &value, nullptr);
      fprintf(stdout, "%ls.%ls.Value: 0x%08lx\n", name, family, hr);
      if (FAILED(hr) && value) {
        fprintf(stderr, "%ls\n", ModelDisplay(value.Get()).c_str());
      }
      fflush(stdout);
      CHECK(SUCCEEDED(hr));
      if (empty) {
        VARIANT text;
        VariantInit(&text);
        CHECK(SUCCEEDED(value->GetIntrinsicValue(&text)));
        CHECK_EQ(text.vt, VT_BSTR);
        CHECK_EQ(wcscmp(text.bstrVal, L"<empty>"), 0);
        VariantClear(&text);
      } else {
        CHECK(ModelDisplay(value.Get()) == expected);
      }
      CHECK_EQ(wrapper->SetKeyValue(L"Value", value.Get()), E_NOTIMPL);
      if (wcscmp(name, L"object") == 0 || wcscmp(name, L"string") == 0) {
        WRL::ComPtr<IModelObject> length;
        CHECK(SUCCEEDED(value->GetKeyValue(L"length", &length, nullptr)));
        if (wcscmp(name, L"object") == 0) {
          CHECK(ModelDisplay(length.Get()) == L"3 (0x3)");
        } else {
          CHECK_EQ(ModelNumber(length.Get()), 20);
          CheckStringCharacters(manager.Get(), value.Get());
        }
        WRL::ComPtr<IModelObject> map;
        CHECK(SUCCEEDED(value->GetKeyValue(L"map", &map, nullptr)));
        WRL::ComPtr<IModelObject> instance_type;
        CHECK(SUCCEEDED(
            map->GetKeyValue(L"instance_type", &instance_type, nullptr)));
        CHECK_EQ(ModelNumber(instance_type.Get()),
                 ModelNumber(
                     RawField(values.Get(), L"expected_instance_type").Get()));
      }
    }
  }
  auto alias = RawField(fixture.Get(), L"alias");
  WRL::ComPtr<IModelObject> alias_value;
  CHECK(SUCCEEDED(alias->GetKeyValue(L"Value", &alias_value, nullptr)));
  CHECK(ModelDisplay(alias_value.Get()) == object_display);
  CheckHandleFailures(manager.Get(), memory.Get(), context.Get(),
                      evaluator.Get(), fixture.Get());
#ifndef V8_COMPRESS_POINTERS
  CheckGuessedHandleTypes(manager.Get(), memory.Get(), context.Get(),
                          fixture.Get());
#endif
  if (optimized) {
    CheckOptimizedHandle(control.Get(), symbols.Get(), host.Get(),
                         evaluator.Get(), &output);
  }
  CHECK(SUCCEEDED(client->DetachProcesses()));
  CHECK(SUCCEEDED(client->SetEventCallbacks(nullptr)));
  fprintf(stdout, "Passed 36 native handle values and object alias.\n");
}

}  // namespace v8windbg_test
}  // namespace internal
}  // namespace v8
