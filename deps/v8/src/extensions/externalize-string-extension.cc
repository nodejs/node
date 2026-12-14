// Copyright 2010 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/extensions/externalize-string-extension.h"

#include "include/v8-template.h"
#include "src/api/api-inl.h"
#include "src/base/strings.h"
#include "src/base/synchronization-point-support.h"
#include "src/execution/isolate.h"
#include "src/handles/handles.h"
#include "src/heap/heap-layout-inl.h"
#include "src/objects/heap-object-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/string.h"
#include "src/strings/owning-external-string-resource.h"

namespace v8 {
namespace internal {

static constexpr int kMinOneByteLength =
    kExternalPointerSlotSize - kTaggedSize + 1;
static constexpr int kMinTwoByteLength =
    (kExternalPointerSlotSize - kTaggedSize) / sizeof(base::uc16) + 1;
static constexpr int kMinOneByteCachedLength =
    2 * kExternalPointerSlotSize - kTaggedSize + 1;
static constexpr int kMinTwoByteCachedLength =
    (2 * kExternalPointerSlotSize - kTaggedSize) / sizeof(base::uc16) + 1;

// static
const char* ExternalizeStringExtension::BuildSource(char* buf, size_t size) {
  base::SNPrintF(base::VectorOf(buf, size),
                 "native function externalizeString();"
                 "native function createExternalizableString();"
                 "native function createExternalizableTwoByteString();"
                 "native function createUncachedExternalString();"
                 "native function isOneByteString();"
                 "let kExternalStringMinOneByteLength = %d;"
                 "let kExternalStringMinTwoByteLength = %d;"
                 "let kExternalStringMinOneByteCachedLength = %d;"
                 "let kExternalStringMinTwoByteCachedLength = %d;",
                 kMinOneByteLength, kMinTwoByteLength, kMinOneByteCachedLength,
                 kMinTwoByteCachedLength);
  return buf;
}
v8::Local<v8::FunctionTemplate>
ExternalizeStringExtension::GetNativeFunctionTemplate(
    v8::Isolate* isolate, v8::Local<v8::String> str) {
  if (strcmp(*v8::String::Utf8Value(isolate, str), "externalizeString") == 0) {
    return v8::FunctionTemplate::New(
        isolate, ExternalizeStringExtension::Externalize,
        v8::Local<v8::Value>(), v8::Local<v8::Signature>(), 0,
        v8::ConstructorBehavior::kThrow);
  } else if (strcmp(*v8::String::Utf8Value(isolate, str),
                    "createExternalizableString") == 0) {
    return v8::FunctionTemplate::New(
        isolate, ExternalizeStringExtension::CreateExternalizableString,
        v8::Local<v8::Value>(), v8::Local<v8::Signature>(), 0,
        v8::ConstructorBehavior::kThrow);
  } else if (strcmp(*v8::String::Utf8Value(isolate, str),
                    "createExternalizableTwoByteString") == 0) {
    return v8::FunctionTemplate::New(
        isolate, ExternalizeStringExtension::CreateExternalizableTwoByteString,
        v8::Local<v8::Value>(), v8::Local<v8::Signature>(), 0,
        v8::ConstructorBehavior::kThrow);
  } else if (strcmp(*v8::String::Utf8Value(isolate, str),
                    "createUncachedExternalString") == 0) {
    return v8::FunctionTemplate::New(
        isolate, ExternalizeStringExtension::CreateUncachedExternalString,
        v8::Local<v8::Value>(), v8::Local<v8::Signature>(), 0,
        v8::ConstructorBehavior::kThrow);
  } else {
    DCHECK_EQ(strcmp(*v8::String::Utf8Value(isolate, str), "isOneByteString"),
              0);
    return v8::FunctionTemplate::New(
        isolate, ExternalizeStringExtension::IsOneByte, v8::Local<v8::Value>(),
        v8::Local<v8::Signature>(), 0, v8::ConstructorBehavior::kThrow);
  }
}

void ExternalizeStringExtension::Externalize(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(ValidateCallbackInfo(info));
  if (info.Length() < 1 || !info[0]->IsString()) {
    info.GetIsolate()->ThrowError(
        "First parameter to externalizeString() must be a string.");
    return;
  }
  bool result = false;
  DirectHandle<String> string =
      Utils::OpenDirectHandle(*info[0].As<v8::String>());
  const bool externalize_as_one_byte = string->IsOneByteRepresentation();
  Isolate* i_isolate = reinterpret_cast<Isolate*>(info.GetIsolate());
  if (!string->SupportsExternalization(
          i_isolate, externalize_as_one_byte
                         ? v8::String::Encoding::ONE_BYTE_ENCODING
                         : v8::String::Encoding::TWO_BYTE_ENCODING)) {
    info.GetIsolate()->ThrowError("string does not support externalization.");
    return;
  }
  if (externalize_as_one_byte) {
    auto* resource = new OwningExternalOneByteStringResource(*string);
    SYNCHRONIZATION_POINT("ExternalizeStringExtensionMakeExternalOneByte");
    result = Utils::ToLocal(string)->MakeExternal(info.GetIsolate(), resource);
    if (!result) delete resource;
  } else {
    auto* resource = new OwningExternalStringResource(*string);
    SYNCHRONIZATION_POINT("ExternalizeStringExtensionMakeExternalTwoByte");
    result = Utils::ToLocal(string)->MakeExternal(info.GetIsolate(), resource);
    if (!result) delete resource;
  }
  if (!result) {
    info.GetIsolate()->ThrowError("externalizeString() failed.");
    return;
  }
}

namespace {

MaybeDirectHandle<String> CopyConsStringToOld(Isolate* isolate,
                                              DirectHandle<ConsString> string,
                                              v8::String::Encoding encoding) {
  DirectHandle<String> first = handle(string->first(), isolate);
  DirectHandle<String> second = handle(string->second(), isolate);
  if (encoding == v8::String::Encoding::TWO_BYTE_ENCODING &&
      first->IsOneByteRepresentation() && second->IsOneByteRepresentation()) {
    isolate->Throw(*isolate->factory()->NewStringFromAsciiChecked(
        "Cannot create externalizable two-byte string from one-byte "
        "ConsString. Create at least one part of the ConsString with "
        "createExternalizableTwoByteString()"));
    return kNullMaybeHandle;
  }
  return isolate->factory()->NewConsString(first, second, AllocationType::kOld);
}

MaybeDirectHandle<String> CreateExternalizableString(
    v8::Isolate* isolate, DirectHandle<String> string,
    v8::String::Encoding encoding) {
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  DCHECK_IMPLIES(encoding == v8::String::Encoding::ONE_BYTE_ENCODING,
                 string->IsOneByteRepresentation());
  if (string->SupportsExternalization(i_isolate, encoding)) {
    return string;
  }
  // Return the string if it is already externalized.
  if (StringShape(*string).IsExternal()) {
    return string;
  }

  // Read-only strings are never externalizable. Don't try to copy them as
  // some parts of the code might rely on some strings being in RO space (i.e.
  // empty string).
  if (HeapLayout::InReadOnlySpace(*string)) {
    isolate->ThrowError("Read-only strings cannot be externalized.");
    return kNullMaybeHandle;
  }

  // Special handling for ConsStrings, as the ConsString -> ExternalString
  // migration is special for GC (Tagged pointers to Untagged pointers).
  // Skip if the ConsString is flat, as we won't be guaranteed a string in old
  // space in that case. Note that this is also true for non-canonicalized
  // ConsStrings that TurboFan might create (the first part is empty), so we
  // explicitly check for that case as well.
  if (IsConsString(*string) && !string->IsFlat() &&
      Cast<ConsString>(string)->first()->length() != 0) {
    DirectHandle<String> result;
    if (CopyConsStringToOld(i_isolate, Cast<ConsString>(string), encoding)
            .ToHandle(&result)) {
      DCHECK_IMPLIES(!i_isolate->is_executing_api_interrupt(),
                     result->SupportsExternalization(i_isolate, encoding));
      return result;
    } else {
      return kNullMaybeHandle;
    }
  }
  // All other strings can be implicitly flattened.
  if (encoding == v8::String::ONE_BYTE_ENCODING) {
    MaybeDirectHandle<SeqOneByteString> maybe_result =
        i_isolate->factory()->NewRawOneByteString(string->length(),
                                                  AllocationType::kOld);
    DirectHandle<SeqOneByteString> result;
    if (maybe_result.ToHandle(&result)) {
      DisallowGarbageCollection no_gc;
      String::WriteToFlat(*string, result->GetChars(no_gc), 0,
                          string->length());
      DCHECK_IMPLIES(!i_isolate->is_executing_api_interrupt(),
                     result->SupportsExternalization(i_isolate, encoding));
      return result;
    }
  } else {
    MaybeDirectHandle<SeqTwoByteString> maybe_result =
        i_isolate->factory()->NewRawTwoByteString(string->length(),
                                                  AllocationType::kOld);
    DirectHandle<SeqTwoByteString> result;
    if (maybe_result.ToHandle(&result)) {
      DisallowGarbageCollection no_gc;
      String::WriteToFlat(*string, result->GetChars(no_gc), 0,
                          string->length());
      DCHECK_IMPLIES(!i_isolate->is_executing_api_interrupt(),
                     result->SupportsExternalization(i_isolate, encoding));
      return result;
    }
  }
  isolate->ThrowError("Unable to create string");
  return kNullMaybeHandle;
}

}  // namespace

void ExternalizeStringExtension::CreateExternalizableString(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(ValidateCallbackInfo(info));
  if (info.Length() < 1 || !info[0]->IsString()) {
    info.GetIsolate()->ThrowError(
        "First parameter to createExternalizableString() must be a string.");
    return;
  }
  v8::Isolate* isolate = info.GetIsolate();
  DirectHandle<String> string =
      Utils::OpenDirectHandle(*info[0].As<v8::String>());
  v8::String::Encoding encoding = string->IsOneByteRepresentation()
                                      ? v8::String::Encoding::ONE_BYTE_ENCODING
                                      : v8::String::Encoding::TWO_BYTE_ENCODING;
  MaybeDirectHandle<String> maybe_result =
      i::CreateExternalizableString(isolate, string, encoding);
  DirectHandle<String> result;
  if (maybe_result.ToHandle(&result)) {
    DCHECK(!isolate->HasPendingException());
    info.GetReturnValue().Set(Utils::ToLocal(result));
  } else {
    DCHECK(isolate->HasPendingException());
  }
}

void ExternalizeStringExtension::CreateExternalizableTwoByteString(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(ValidateCallbackInfo(info));
  if (info.Length() < 1 || !info[0]->IsString()) {
    info.GetIsolate()->ThrowError(
        "First parameter to createExternalizableString() must be a string.");
    return;
  }
  v8::Isolate* isolate = info.GetIsolate();
  DirectHandle<String> string =
      Utils::OpenDirectHandle(*info[0].As<v8::String>());
  MaybeDirectHandle<String> maybe_result = i::CreateExternalizableString(
      isolate, string, v8::String::Encoding::TWO_BYTE_ENCODING);
  DirectHandle<String> result;
  if (maybe_result.ToHandle(&result)) {
    DCHECK(!isolate->HasPendingException());
    info.GetReturnValue().Set(Utils::ToLocal(result));
  } else {
    DCHECK(isolate->HasPendingException());
  }
}

namespace {

// Like Blink's ParkableString resources, whose characters can be discarded and
// recreated between accesses.
template <typename Base>
class UncacheableResource final : public Base {
 public:
  using Base::Base;
  bool IsCacheable() const override { return false; }
};

}  // namespace

void ExternalizeStringExtension::CreateUncachedExternalString(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(ValidateCallbackInfo(info));
  if (info.Length() < 1 || !info[0]->IsString() ||
      info[0].As<v8::String>()->Length() == 0) {
    info.GetIsolate()->ThrowError(
        "First parameter to createUncachedExternalString() must be a "
        "non-empty string.");
    return;
  }
  Isolate* isolate = reinterpret_cast<Isolate*>(info.GetIsolate());
  DirectHandle<String> string =
      Utils::OpenDirectHandle(*info[0].As<v8::String>());
  // This creates a new string rather than externalizing the argument: the
  // uncached map is only chosen for a new external string, based on
  // IsCacheable().
  Factory* factory = isolate->factory();
  DirectHandle<String> result;
  if (string->IsOneByteRepresentation()) {
    auto* resource =
        new UncacheableResource<OwningExternalOneByteStringResource>(*string);
    result = factory->NewExternalStringFromOneByte(resource).ToHandleChecked();
  } else {
    auto* resource =
        new UncacheableResource<OwningExternalStringResource>(*string);
    result = factory->NewExternalStringFromTwoByte(resource).ToHandleChecked();
  }
  info.GetReturnValue().Set(Utils::ToLocal(result));
}

void ExternalizeStringExtension::IsOneByte(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  DCHECK(ValidateCallbackInfo(info));
  if (info.Length() != 1 || !info[0]->IsString()) {
    info.GetIsolate()->ThrowError(
        "isOneByteString() requires a single string argument.");
    return;
  }
  bool is_one_byte = Utils::OpenDirectHandle(*info[0].As<v8::String>())
                         ->IsOneByteRepresentation();
  info.GetReturnValue().Set(is_one_byte);
}

}  // namespace internal
}  // namespace v8
