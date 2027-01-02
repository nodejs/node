// Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

#include "util.h"  // NOLINT(build/include_inline)
#include <cmath>
#include <cstdint>
#include <string_view>
#include "util-inl.h"

#include "debug_utils-inl.h"
#include "env-inl.h"
#include "node_buffer.h"
#include "node_errors.h"
#include "node_internals.h"
#include "node_snapshot_builder.h"
#include "node_v8_platform-inl.h"
#include "path.h"
#include "string_bytes.h"
#include "v8-value.h"

#ifdef _WIN32
#include <io.h>  // _S_IREAD _S_IWRITE
#include <time.h>
#ifndef S_IRUSR
#define S_IRUSR _S_IREAD
#endif  // S_IRUSR
#ifndef S_IWUSR
#define S_IWUSR _S_IWRITE
#endif  // S_IWUSR
#else
#include <sys/time.h>
#include <sys/types.h>
#endif

#include <simdutf.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <optional>
#include <sstream>

static std::atomic_int seq = {0};  // Sequence number for diagnostic filenames.

// F_OK etc. constants
#ifdef _WIN32
#include "uv.h"
#else
#include <unistd.h>
#endif

// The access modes can be any of F_OK, R_OK, W_OK or X_OK. Some might not be
// available on specific systems. They can be used in combination as well
// (F_OK | R_OK | W_OK | X_OK).
constexpr int kMaximumAccessMode = F_OK | W_OK | R_OK | X_OK;
constexpr int kMinimumAccessMode = std::min({F_OK, W_OK, R_OK, X_OK});

constexpr int kDefaultCopyMode = 0;
// The copy modes can be any of UV_FS_COPYFILE_EXCL, UV_FS_COPYFILE_FICLONE or
// UV_FS_COPYFILE_FICLONE_FORCE. They can be used in combination as well
// (US_FS_COPYFILE_EXCL | US_FS_COPYFILE_FICLONE |
// US_FS_COPYFILE_FICLONE_FORCE).
constexpr int kMinimumCopyMode = std::min({kDefaultCopyMode,
                                           UV_FS_COPYFILE_EXCL,
                                           UV_FS_COPYFILE_FICLONE,
                                           UV_FS_COPYFILE_FICLONE_FORCE});
constexpr int kMaximumCopyMode =
    UV_FS_COPYFILE_EXCL | UV_FS_COPYFILE_FICLONE | UV_FS_COPYFILE_FICLONE_FORCE;

namespace node {

using v8::ArrayBuffer;
using v8::ArrayBufferView;
using v8::BackingStore;
using v8::BackingStoreInitializationMode;
using v8::BackingStoreOnFailureMode;
using v8::CFunction;
using v8::ConstructorBehavior;
using v8::Context;
using v8::CppHeap;
using v8::CppHeapCreateParams;
using v8::Function;
using v8::FunctionCallback;
using v8::FunctionTemplate;
using v8::Int32;
using v8::Isolate;
using v8::JSON;
using v8::Just;
using v8::Local;
using v8::Maybe;
using v8::MaybeLocal;
using v8::MemorySpan;
using v8::NewStringType;
using v8::Nothing;
using v8::Number;
using v8::Object;
using v8::SideEffectType;
using v8::Signature;
using v8::String;
using v8::Symbol;
using v8::Template;
using v8::Value;

// The number of StringValueViews that are alive on this thread. V8 tracks its
// own no-GC scopes per thread as well.
// NOLINTNEXTLINE(runtime/thread_local)
static thread_local size_t live_string_value_views = 0;

StringValueView::StringValueView(Isolate* isolate, Local<String> string)
    : view_(isolate, string) {
  live_string_value_views++;
}

StringValueView::~StringValueView() {
  live_string_value_views--;
}

template <typename T>
static void MakeUtf8String(Isolate* isolate,
                           Local<Value> value,
                           MaybeStackBuffer<T>* target) {
  Local<String> string;
  if (!value->ToString(isolate->GetCurrentContext()).ToLocal(&string)) return;

  // If the target has to grow, close the view first and reopen it afterwards.
  // Otherwise, LowMemoryNotification() could not free any memory if the
  // allocation fails.
  std::optional<StringValueView> view;
  view.emplace(isolate, string);

  const size_t length = view->length();
  size_t storage;
  if (view->is_one_byte()) {
    // Only compute the exact length if the worst case does not fit already.
    storage = length * 2 + 1;
    if (storage > target->capacity()) {
      storage = simdutf::utf8_length_from_latin1(
                    reinterpret_cast<const char*>(view->data8()), length) +
                1;
    }
  } else {
    storage = length * 3 + 1;
  }

  const bool needs_allocation = storage > target->capacity();
  if (needs_allocation) view.reset();
  target->AllocateSufficientStorage(storage);
  if (needs_allocation) view.emplace(isolate, string);

  size_t actual_length;
  if (view->is_one_byte()) {
    actual_length = simdutf::convert_latin1_to_utf8(
        reinterpret_cast<const char*>(view->data8()), length, target->out());
  } else {
    actual_length = simdutf::convert_utf16_to_utf8(
        reinterpret_cast<const char16_t*>(view->data16()),
        length,
        target->out());
    if (actual_length == 0) {
      actual_length =
          string->WriteUtf8V2(isolate,
                              target->out(),
                              storage,
                              String::WriteFlags::kReplaceInvalidUtf8);
    }
  }
  target->SetLengthAndZeroTerminate(actual_length);
}

Utf8Value::Utf8Value(Isolate* isolate, Local<Value> value) {
  if (value.IsEmpty())
    return;

  MakeUtf8String(isolate, value, this);
}


TwoByteValue::TwoByteValue(Isolate* isolate, Local<Value> value) {
  if (value.IsEmpty()) {
    return;
  }

  Local<String> string;
  if (!value->ToString(isolate->GetCurrentContext()).ToLocal(&string)) return;

  // Allocate enough space to include the null terminator.
  const size_t length = string->Length();
  AllocateSufficientStorage(length + 1);
  string->WriteV2(isolate, 0, length, out());
  SetLengthAndZeroTerminate(length);
}

BufferValue::BufferValue(Isolate* isolate, Local<Value> value) {
  // Slightly different take on Utf8Value. If value is a String,
  // it will return a Utf8 encoded string. If value is a Buffer,
  // it will copy the data out of the Buffer as is.
  if (value.IsEmpty()) {
    // Dereferencing this object will return nullptr.
    Invalidate();
    return;
  }

  if (value->IsString()) {
    MakeUtf8String(isolate, value, this);
  } else if (value->IsArrayBufferView()) {
    const size_t len = value.As<ArrayBufferView>()->ByteLength();
    // Leave place for the terminating '\0' byte.
    AllocateSufficientStorage(len + 1);
    value.As<ArrayBufferView>()->CopyContents(out(), len);
    SetLengthAndZeroTerminate(len);
  } else {
    Invalidate();
  }
}

void LowMemoryNotification() {
  // The garbage collection could move the string that a view points into.
  if (live_string_value_views > 0) return;
  if (per_process::v8_initialized) {
    auto isolate = Isolate::TryGetCurrent();
    if (isolate != nullptr) {
      isolate->LowMemoryNotification();
    }
  }
}

std::string GetProcessTitle(const char* default_title) {
  std::string buf(16, '\0');

  for (;;) {
    const int rc = uv_get_process_title(buf.data(), buf.size());

    if (rc == 0)
      break;

    // If uv_setup_args() was not called, `uv_get_process_title()` will always
    // return `UV_ENOBUFS`, no matter the input size. Guard against a possible
    // infinite loop by limiting the buffer size.
    if (rc != UV_ENOBUFS || buf.size() >= 1024 * 1024)
      return default_title;

    buf.resize(2 * buf.size());
  }

  // Strip excess trailing nul bytes. Using strlen() here is safe,
  // uv_get_process_title() always zero-terminates the result.
  buf.resize(strlen(buf.data()));

  return buf;
}

std::string GetHumanReadableProcessName() {
  return SPrintF("%s[%d]", GetProcessTitle("Node.js"), uv_os_getpid());
}

void ThrowErrStringTooLong(Isolate* isolate) {
  isolate->ThrowException(ERR_STRING_TOO_LONG(isolate));
}

double GetCurrentTimeInMicroseconds() {
  constexpr double kMicrosecondsPerSecond = 1e6;
  uv_timeval64_t tv;
  CHECK_EQ(0, uv_gettimeofday(&tv));
  return kMicrosecondsPerSecond * tv.tv_sec + tv.tv_usec;
}

void DiagnosticFilename::LocalTime(TIME_TYPE* tm_struct) {
#ifdef _WIN32
  GetLocalTime(tm_struct);
#else  // UNIX, macOS
  struct timeval time_val;
  gettimeofday(&time_val, nullptr);
  localtime_r(&time_val.tv_sec, tm_struct);
#endif
}

// Defined in node_internals.h
std::string DiagnosticFilename::MakeFilename(
    uint64_t thread_id,
    const char* prefix,
    const char* ext) {
  std::ostringstream oss;
  TIME_TYPE tm_struct;
  LocalTime(&tm_struct);
  oss << prefix;
#ifdef _WIN32
  oss << "." << std::setfill('0') << std::setw(4) << tm_struct.wYear;
  oss << std::setfill('0') << std::setw(2) << tm_struct.wMonth;
  oss << std::setfill('0') << std::setw(2) << tm_struct.wDay;
  oss << "." << std::setfill('0') << std::setw(2) << tm_struct.wHour;
  oss << std::setfill('0') << std::setw(2) << tm_struct.wMinute;
  oss << std::setfill('0') << std::setw(2) << tm_struct.wSecond;
#else  // UNIX, macOS
  oss << "."
            << std::setfill('0')
            << std::setw(4)
            << tm_struct.tm_year + 1900;
  oss << std::setfill('0')
            << std::setw(2)
            << tm_struct.tm_mon + 1;
  oss << std::setfill('0')
            << std::setw(2)
            << tm_struct.tm_mday;
  oss << "."
            << std::setfill('0')
            << std::setw(2)
            << tm_struct.tm_hour;
  oss << std::setfill('0')
            << std::setw(2)
            << tm_struct.tm_min;
  oss << std::setfill('0')
            << std::setw(2)
            << tm_struct.tm_sec;
#endif
  oss << "." << uv_os_getpid();
  oss << "." << thread_id;
  oss << "." << std::setfill('0') << std::setw(3) << ++seq;
  oss << "." << ext;
  return oss.str();
}

Local<FunctionTemplate> NewFunctionTemplate(Isolate* isolate,
                                            FunctionCallback callback,
                                            Local<Signature> signature,
                                            ConstructorBehavior behavior,
                                            SideEffectType side_effect_type,
                                            const CFunction* c_function) {
  return FunctionTemplate::New(isolate,
                               callback,
                               Local<Value>(),
                               signature,
                               0,
                               behavior,
                               side_effect_type,
                               c_function);
}

namespace {

// kInternalized strings are created in the old space.
Local<String> NewMethodName(Isolate* isolate, const std::string_view name) {
  return String::NewFromUtf8(
             isolate, name.data(), NewStringType::kInternalized, name.size())
      .ToLocalChecked();
}

// Creates the template for a non-constructible method. When `receiver` is not
// empty, calls are restricted to instances of it via a receiver signature.
Local<FunctionTemplate> NewMethodTemplate(
    Isolate* isolate,
    FunctionCallback callback,
    SideEffectType side_effect_type,
    const CFunction* c_function = nullptr,
    Local<FunctionTemplate> receiver = {}) {
  return NewFunctionTemplate(isolate,
                             callback,
                             receiver.IsEmpty()
                                 ? Local<Signature>()
                                 : Signature::New(isolate, receiver),
                             ConstructorBehavior::kThrow,
                             side_effect_type,
                             c_function);
}

Local<FunctionTemplate> NewMethodTemplate(
    Isolate* isolate,
    FunctionCallback slow_callback,
    SideEffectType side_effect_type,
    const MemorySpan<const CFunction>& methods) {
  return FunctionTemplate::NewWithCFunctionOverloads(
      isolate,
      slow_callback,
      Local<Value>(),
      Local<Signature>(),
      0,
      ConstructorBehavior::kThrow,
      side_effect_type,
      methods);
}

// Instantiates `t` in `context` and installs it on `that` as `name`.
void SetMethodFromTemplate(Local<Context> context,
                           Local<Object> that,
                           const std::string_view name,
                           Local<FunctionTemplate> t) {
  Isolate* isolate = Isolate::GetCurrent();
  Local<Function> function = t->GetFunction(context).ToLocalChecked();
  Local<String> name_string = NewMethodName(isolate, name);
  that->Set(context, name_string, function).Check();
  function->SetName(name_string);  // NODE_SET_METHOD() compatibility.
}

// Installs `t` on the template `that` as `name`.
void SetClassMethodFromTemplate(Isolate* isolate,
                                Local<Template> that,
                                const std::string_view name,
                                Local<FunctionTemplate> t) {
  Local<String> name_string = NewMethodName(isolate, name);
  that->Set(name_string, t);
  t->SetClassName(name_string);  // NODE_SET_PROTOTYPE_METHOD() compatibility.
}

}  // namespace

void SetMethod(Local<Context> context,
               Local<Object> that,
               const std::string_view name,
               FunctionCallback callback) {
  SetMethodFromTemplate(
      context,
      that,
      name,
      NewMethodTemplate(
          Isolate::GetCurrent(), callback, SideEffectType::kHasSideEffect));
}

void SetMethod(Isolate* isolate,
               Local<Template> that,
               const std::string_view name,
               FunctionCallback callback) {
  SetClassMethodFromTemplate(
      isolate,
      that,
      name,
      NewMethodTemplate(isolate, callback, SideEffectType::kHasSideEffect));
}

void SetFastMethod(Isolate* isolate,
                   Local<Template> that,
                   const std::string_view name,
                   FunctionCallback slow_callback,
                   const CFunction* c_function) {
  SetClassMethodFromTemplate(
      isolate,
      that,
      name,
      NewMethodTemplate(
          isolate, slow_callback, SideEffectType::kHasSideEffect, c_function));
}

void SetFastMethod(Local<Context> context,
                   Local<Object> that,
                   const std::string_view name,
                   FunctionCallback slow_callback,
                   const CFunction* c_function) {
  SetMethodFromTemplate(context,
                        that,
                        name,
                        NewMethodTemplate(Isolate::GetCurrent(),
                                          slow_callback,
                                          SideEffectType::kHasSideEffect,
                                          c_function));
}

void SetFastMethodNoSideEffect(Local<Context> context,
                               Local<Object> that,
                               const std::string_view name,
                               FunctionCallback slow_callback,
                               const CFunction* c_function) {
  SetMethodFromTemplate(context,
                        that,
                        name,
                        NewMethodTemplate(Isolate::GetCurrent(),
                                          slow_callback,
                                          SideEffectType::kHasNoSideEffect,
                                          c_function));
}

void SetFastMethodNoSideEffect(Isolate* isolate,
                               Local<Template> that,
                               const std::string_view name,
                               FunctionCallback slow_callback,
                               const CFunction* c_function) {
  SetClassMethodFromTemplate(isolate,
                             that,
                             name,
                             NewMethodTemplate(isolate,
                                               slow_callback,
                                               SideEffectType::kHasNoSideEffect,
                                               c_function));
}

void SetFastMethod(Isolate* isolate,
                   Local<Template> that,
                   const std::string_view name,
                   FunctionCallback slow_callback,
                   const MemorySpan<const CFunction>& methods) {
  SetClassMethodFromTemplate(
      isolate,
      that,
      name,
      NewMethodTemplate(
          isolate, slow_callback, SideEffectType::kHasSideEffect, methods));
}

void SetFastMethodNoSideEffect(Isolate* isolate,
                               Local<Template> that,
                               const std::string_view name,
                               FunctionCallback slow_callback,
                               const MemorySpan<const CFunction>& methods) {
  SetClassMethodFromTemplate(
      isolate,
      that,
      name,
      NewMethodTemplate(
          isolate, slow_callback, SideEffectType::kHasNoSideEffect, methods));
}

void SetFastMethodNoSideEffect(Local<Context> context,
                               Local<Object> that,
                               const std::string_view name,
                               FunctionCallback slow_callback,
                               const MemorySpan<const CFunction>& methods) {
  SetMethodFromTemplate(context,
                        that,
                        name,
                        NewMethodTemplate(Isolate::GetCurrent(),
                                          slow_callback,
                                          SideEffectType::kHasNoSideEffect,
                                          methods));
}

void SetMethodNoSideEffect(Local<Context> context,
                           Local<Object> that,
                           const std::string_view name,
                           FunctionCallback callback) {
  SetMethodFromTemplate(
      context,
      that,
      name,
      NewMethodTemplate(
          Isolate::GetCurrent(), callback, SideEffectType::kHasNoSideEffect));
}

void SetMethodNoSideEffect(Isolate* isolate,
                           Local<Template> that,
                           const std::string_view name,
                           FunctionCallback callback) {
  SetClassMethodFromTemplate(
      isolate,
      that,
      name,
      NewMethodTemplate(isolate, callback, SideEffectType::kHasNoSideEffect));
}

void SetProtoDispose(Isolate* isolate,
                     Local<FunctionTemplate> that,
                     FunctionCallback callback) {
  Local<FunctionTemplate> t = NewMethodTemplate(
      isolate, callback, SideEffectType::kHasSideEffect, nullptr, that);
  t->SetClassName(FIXED_ONE_BYTE_STRING(isolate, "[Symbol.dispose]"));
  that->PrototypeTemplate()->Set(Symbol::GetDispose(isolate), t);
}

void SetProtoAsyncDispose(Isolate* isolate,
                          Local<FunctionTemplate> that,
                          FunctionCallback callback) {
  Local<FunctionTemplate> t = NewMethodTemplate(
      isolate, callback, SideEffectType::kHasSideEffect, nullptr, that);
  t->SetClassName(FIXED_ONE_BYTE_STRING(isolate, "[Symbol.asyncDispose]"));
  that->PrototypeTemplate()->Set(Symbol::GetAsyncDispose(isolate), t);
}

void SetProtoMethod(Isolate* isolate,
                    Local<FunctionTemplate> that,
                    const std::string_view name,
                    FunctionCallback callback) {
  SetClassMethodFromTemplate(
      isolate,
      that->PrototypeTemplate(),
      name,
      NewMethodTemplate(
          isolate, callback, SideEffectType::kHasSideEffect, nullptr, that));
}

void SetProtoMethodNoSideEffect(Isolate* isolate,
                                Local<FunctionTemplate> that,
                                const std::string_view name,
                                FunctionCallback callback) {
  SetClassMethodFromTemplate(
      isolate,
      that->PrototypeTemplate(),
      name,
      NewMethodTemplate(
          isolate, callback, SideEffectType::kHasNoSideEffect, nullptr, that));
}

void SetInstanceMethod(Isolate* isolate,
                       Local<FunctionTemplate> that,
                       const std::string_view name,
                       FunctionCallback callback) {
  SetClassMethodFromTemplate(
      isolate,
      that->InstanceTemplate(),
      name,
      NewMethodTemplate(
          isolate, callback, SideEffectType::kHasSideEffect, nullptr, that));
}

void SetConstructorFunction(Local<Context> context,
                            Local<Object> that,
                            const char* name,
                            Local<FunctionTemplate> tmpl,
                            SetConstructorFunctionFlag flag) {
  Isolate* isolate = Isolate::GetCurrent();
  SetConstructorFunction(
      context, that, OneByteString(isolate, name), tmpl, flag);
}

void SetConstructorFunction(Local<Context> context,
                            Local<Object> that,
                            Local<String> name,
                            Local<FunctionTemplate> tmpl,
                            SetConstructorFunctionFlag flag) {
  if (flag == SetConstructorFunctionFlag::SET_CLASS_NAME) [[likely]] {
    tmpl->SetClassName(name);
  }
  that->Set(context, name, tmpl->GetFunction(context).ToLocalChecked()).Check();
}

void SetConstructorFunction(Isolate* isolate,
                            Local<Template> that,
                            const char* name,
                            Local<FunctionTemplate> tmpl,
                            SetConstructorFunctionFlag flag) {
  SetConstructorFunction(
      isolate, that, OneByteString(isolate, name), tmpl, flag);
}

void SetConstructorFunction(Isolate* isolate,
                            Local<Template> that,
                            Local<String> name,
                            Local<FunctionTemplate> tmpl,
                            SetConstructorFunctionFlag flag) {
  if (flag == SetConstructorFunctionFlag::SET_CLASS_NAME) [[likely]] {
    tmpl->SetClassName(name);
  }
  that->Set(name, tmpl);
}

Local<String> UnionBytes::ToStringChecked(Isolate* isolate) const {
  if (is_one_byte()) {
    return String::NewExternalOneByte(isolate, one_byte_resource_)
        .ToLocalChecked();
  } else {
    return String::NewExternalTwoByte(isolate, two_byte_resource_)
        .ToLocalChecked();
  }
}

std::unique_ptr<BackingStore> AdoptIntoBackingStore(
    Isolate* isolate,
    void* data,
    size_t byte_length,
    BackingStore::DeleterCallback deleter,
    void* deleter_data) {
#ifdef V8_ENABLE_SANDBOX
  std::unique_ptr<BackingStore> store = ArrayBuffer::NewBackingStore(
      isolate,
      byte_length,
      BackingStoreInitializationMode::kUninitialized,
      BackingStoreOnFailureMode::kReturnNull);
  if (store && byte_length > 0) memcpy(store->Data(), data, byte_length);
  if (data != nullptr) deleter(data, byte_length, deleter_data);
  return store;
#else
  return ArrayBuffer::NewBackingStore(data, byte_length, deleter, deleter_data);
#endif
}

RAIIIsolateWithoutEntering::RAIIIsolateWithoutEntering(const SnapshotData* data)
    : allocator_{ArrayBuffer::Allocator::NewDefaultAllocator()} {
  isolate_ = Isolate::Allocate();
  CHECK_NOT_NULL(isolate_);
  per_process::v8_platform.Platform()->RegisterIsolate(isolate_,
                                                       uv_default_loop());
  Isolate::CreateParams params;
  if (data != nullptr) {
    SnapshotBuilder::InitializeIsolateParams(data, &params);
  }
  params.array_buffer_allocator = allocator_.get();
  params.cpp_heap = CppHeap::Create(per_process::v8_platform.Platform(),
                                    CppHeapCreateParams{{}})
                        .release();
  Isolate::Initialize(isolate_, params);
}

RAIIIsolateWithoutEntering::~RAIIIsolateWithoutEntering() {
  per_process::v8_platform.Platform()->DisposeIsolate(isolate_);
}

RAIIIsolate::RAIIIsolate(const SnapshotData* data)
    : isolate_{data}, isolate_scope_{isolate_.get()} {}

RAIIIsolate::~RAIIIsolate() {}

// Returns a string representation of the input value, including type.
// JavaScript implementation is available in lib/internal/errors.js
std::string DetermineSpecificErrorType(Environment* env, Local<Value> input) {
  if (input->IsFunction()) {
    return "function";
  } else if (input->IsString()) {
    auto value = Utf8Value(env->isolate(), input).ToString();
    if (value.size() > 28) {
      value = value.substr(0, 25) + "...";
    }
    if (value.find('\'') == std::string::npos) {
      return SPrintF("type string ('%s')", value);
    }

    // Stringify the input value.
    Local<String> stringified =
        JSON::Stringify(env->context(), input).ToLocalChecked();
    Utf8Value stringified_value(env->isolate(), stringified);
    return SPrintF("type string (%s)", stringified_value.out());
  } else if (input->IsObject()) {
    Local<String> constructor_name = input.As<Object>()->GetConstructorName();
    Utf8Value name(env->isolate(), constructor_name);
    return SPrintF("an instance of %s", name.out());
  } else if (input->IsSymbol()) {
    MaybeLocal<String> str = input.As<Symbol>()->ToDetailString(env->context());
    Local<String> js_str;
    if (!str.ToLocal(&js_str)) {
      return "Symbol";
    }
    Utf8Value name(env->isolate(), js_str);
    // Symbol(xxx)
    return name.out();
  }

  Utf8Value utf8_value(env->isolate(),
                       input->ToString(env->context()).ToLocalChecked());

  if (input->IsNumber() || input->IsInt32() || input->IsUint32()) {
    auto value = input.As<Number>()->Value();
    if (std::isnan(value)) {
      return "type number (NaN)";
    } else if (std::isinf(value)) {
      return "type number (Infinity)";
    }
    return SPrintF("type number (%s)", utf8_value.out());
  } else if (input->IsBigInt() || input->IsBoolean() || input->IsSymbol()) {
    Utf8Value type(env->isolate(), input->TypeOf(env->isolate()));
    return SPrintF("type %s (%s)", type.out(), utf8_value.out());
  }

  // For example: null, undefined
  return utf8_value.ToString();
}

Maybe<int32_t> GetValidatedFd(Environment* env, Local<Value> input) {
  if (!input->IsInt32() && !input->IsNumber()) {
    std::string error_type = node::DetermineSpecificErrorType(env, input);
    THROW_ERR_INVALID_ARG_TYPE(env,
                               "The \"fd\" argument must be of type "
                               "number. Received %s",
                               error_type.c_str());
    return Nothing<int32_t>();
  }

  const double fd = input.As<Number>()->Value();
  const bool is_out_of_range = fd < 0 || fd > INT32_MAX;

  if (is_out_of_range || !IsSafeJsInt(input)) {
    Local<String> str;
    if (!input->ToDetailString(env->context()).ToLocal(&str)) {
      return Nothing<int32_t>();
    }
    Utf8Value utf8_value(env->isolate(), str);
    if (is_out_of_range && !std::isinf(fd)) {
      THROW_ERR_OUT_OF_RANGE(env,
                             "The value of \"fd\" is out of range. "
                             "It must be >= 0 && <= %s. Received %s",
                             std::to_string(INT32_MAX),
                             utf8_value.out());
    } else {
      THROW_ERR_OUT_OF_RANGE(
          env,
          "The value of \"fd\" is out of range. It must be an integer. "
          "Received %s",
          utf8_value.out());
    }
    return Nothing<int32_t>();
  }

  return Just(static_cast<int32_t>(fd));
}

Maybe<int> GetValidFileMode(Environment* env,
                            Local<Value> input,
                            uv_fs_type type) {
  // Allow only int32 or null/undefined values.
  if (input->IsNumber()) {
    // We cast the input to v8::Number to avoid overflows.
    auto num = input.As<Number>()->Value();

    // Handle infinity and NaN values
    if (std::isinf(num) || std::isnan(num)) {
      THROW_ERR_OUT_OF_RANGE(env, "mode is out of range");
      return Nothing<int>();
    }
  } else if (!input->IsNullOrUndefined()) {
    THROW_ERR_INVALID_ARG_TYPE(env, "mode must be int32 or null/undefined");
    return Nothing<int>();
  }

  int min = kMinimumAccessMode;
  int max = kMaximumAccessMode;
  int def = F_OK;

  CHECK(type == UV_FS_ACCESS || type == UV_FS_COPYFILE);

  if (type == UV_FS_COPYFILE) {
    min = kMinimumCopyMode;
    max = kMaximumCopyMode;
    def = input->IsNullOrUndefined() ? kDefaultCopyMode
                                     : input.As<Int32>()->Value();
  }

  if (input->IsNullOrUndefined()) {
    return Just(def);
  }

  const int mode = input.As<Int32>()->Value();
  if (mode < min || mode > max) {
    THROW_ERR_OUT_OF_RANGE(
        env, "mode is out of range: >= %d && <= %d", min, max);
    return Nothing<int>();
  }

  return Just(mode);
}

MaybeLocal<Value> ToV8Value(Local<Context> context,
                            std::string_view str,
                            Isolate* isolate) {
  if (isolate == nullptr) isolate = Isolate::GetCurrent();
  if (str.size() >= static_cast<size_t>(String::kMaxLength)) [[unlikely]] {
    ThrowErrStringTooLong(isolate);
    return MaybeLocal<Value>();
  }
  return StringBytes::Encode(isolate, str.data(), str.size(), UTF8);
}

namespace {

constexpr bool IsWindowsPathSeparator(char c) noexcept {
  return c == '\\' || c == '/';
}

constexpr bool IsAsciiWhitespace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
         c == '\v';
}

constexpr std::string_view TrimTrailingAsciiWhitespace(
    std::string_view s) noexcept {
  while (!s.empty() && IsAsciiWhitespace(s.back())) {
    s.remove_suffix(1);
  }
  return s;
}

size_t SkipUncRoot(std::string_view filename, size_t pos) noexcept {
  // Skip server name.
  while (pos < filename.size() && !IsWindowsPathSeparator(filename[pos])) {
    ++pos;
  }
  // Skip separators between server and share.
  while (pos < filename.size() && IsWindowsPathSeparator(filename[pos])) {
    ++pos;
  }
  // Skip share name.
  while (pos < filename.size() && !IsWindowsPathSeparator(filename[pos])) {
    ++pos;
  }
  return pos;
}

}  // namespace

bool IsWindowsBatchFile(std::string_view filename) {
  if (filename.empty()) return false;

  size_t pos = 0;

  if (filename.size() >= 2 && IsWindowsPathSeparator(filename[0]) &&
      IsWindowsPathSeparator(filename[1])) {
    if (filename.size() >= 4 && (filename[2] == '?' || filename[2] == '.') &&
        IsWindowsPathSeparator(filename[3])) {
      pos = 4;
      if (filename.size() >= pos + 4 &&
          StringEqualNoCaseN(filename.data() + pos, "UNC", 3) &&
          IsWindowsPathSeparator(filename[pos + 3])) {
        pos += 4;
        while (pos < filename.size() && IsWindowsPathSeparator(filename[pos])) {
          ++pos;
        }
        pos = SkipUncRoot(filename, pos);
      } else if (filename.size() >= pos + 2 &&
                 IsWindowsDeviceRoot(filename[pos]) &&
                 filename[pos + 1] == ':') {
        pos += 2;
      }
    } else if (filename.size() > 2 && !IsWindowsPathSeparator(filename[2])) {
      pos = SkipUncRoot(filename, 2);
    } else {
      pos = 2;
    }
  } else if (IsWindowsPathSeparator(filename[0])) {
    pos = 1;
  } else if (filename.size() >= 2 && IsWindowsDeviceRoot(filename[0]) &&
             filename[1] == ':') {
    pos = 2;
  }

  // Find the last surviving component without walking above the root.
  std::string_view final_component;
  size_t skip = 0;
  size_t end = filename.size();
  while (end > pos) {
    while (end > pos && IsWindowsPathSeparator(filename[end - 1])) {
      --end;
    }

    size_t start = end;
    while (start > pos && !IsWindowsPathSeparator(filename[start - 1])) {
      --start;
    }
    const std::string_view segment = filename.substr(start, end - start);
    end = start;
    const std::string_view trimmed = TrimTrailingAsciiWhitespace(segment);

    if (trimmed.empty() || trimmed == ".") {
      continue;
    }
    if (trimmed == "..") {
      ++skip;
      continue;
    }
    if (skip > 0) {
      --skip;
      continue;
    }

    final_component = segment;
    break;
  }

  // Only the final component also ignores trailing dots.
  while (!final_component.empty() &&
         (final_component.back() == '.' ||
          IsAsciiWhitespace(final_component.back()))) {
    final_component.remove_suffix(1);
  }

  if (final_component.size() < 4) return false;
  const std::string_view ext =
      final_component.substr(final_component.size() - 4);
  return StringEqualNoCaseN(ext.data(), ".bat", 4) ||
         StringEqualNoCaseN(ext.data(), ".cmd", 4);
}

}  // namespace node
