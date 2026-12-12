#include "guard.h"
#ifndef OPENSSL_NO_QUIC
#include <env-inl.h>
#include <node_errors.h>
#include <util-inl.h>
#include <v8.h>
#include "defs.h"

namespace node::quic {

using v8::Array;
using v8::Context;
using v8::Isolate;
using v8::Just;
using v8::KeyConversionMode;
using v8::Local;
using v8::Maybe;
using v8::MaybeLocal;
using v8::Nothing;
using v8::Object;
using v8::PropertyFilter;
using v8::String;
using v8::TryCatch;
using v8::Value;

MaybeLocal<Value> GetOwnOption(Environment* env,
                               Local<Object> object,
                               Local<String> name) {
  if (object->IsProxy()) [[unlikely]] {
    THROW_ERR_INVALID_ARG_TYPE(env, "Options must not be a Proxy");
    return {};
  }
  Local<Context> context = env->context();
  // For an ordinary object, neither GetOwnPropertyDescriptor nor the lookups
  // on the freshly created descriptor object below can run user JavaScript.
  // A data property's descriptor has an own "value"; an accessor's does not.
  Local<Value> desc;
  if (!object->GetOwnPropertyDescriptor(context, name).ToLocal(&desc)) {
    return {};
  }
  if (desc->IsUndefined()) return desc;
  Local<Object> desc_obj = desc.As<Object>();
  bool is_data;
  if (!desc_obj->HasRealNamedProperty(context, env->value_string())
           .To(&is_data)) {
    return {};
  }
  if (!is_data) [[unlikely]] {
    Utf8Value name_str(env->isolate(), name);
    THROW_ERR_INVALID_ARG_VALUE(
        env, "The %s option must not be an accessor property", name_str);
    return {};
  }
  return desc_obj->GetRealNamedProperty(context, env->value_string());
}

MaybeLocal<Array> GetOwnOptionNames(Environment* env, Local<Object> object) {
  if (object->IsProxy()) [[unlikely]] {
    THROW_ERR_INVALID_ARG_TYPE(env, "Options must not be a Proxy");
    return {};
  }
  return object->GetOwnPropertyNames(
      env->context(),
      static_cast<PropertyFilter>(PropertyFilter::ONLY_ENUMERABLE |
                                  PropertyFilter::SKIP_SYMBOLS),
      KeyConversionMode::kConvertToString);
}

Maybe<bool> IterateOwnArrayElements(Environment* env,
                                    Local<Array> array,
                                    std::string_view label,
                                    ArrayElementVisitor visitor,
                                    void* data) {
  Isolate* isolate = env->isolate();
  bool completed = true;
  struct IterationData {
    ArrayElementVisitor visitor;
    void* data;
    bool* completed;
  } iteration{visitor, data, &completed};
  bool ok;
  {
    TryCatch try_catch(isolate);
    // Iterate's fast path never runs JavaScript. Its slow path reads each
    // element with a full [[Get]], so forbid JavaScript execution: anything
    // that would invoke a getter or trap throws instead.
    Isolate::DisallowJavascriptExecutionScope no_js(
        isolate, Isolate::DisallowJavascriptExecutionScope::THROW_ON_FAILURE);
    ok = array
             ->Iterate(
                 env->context(),
                 [](uint32_t index, Local<Value> element, void* ptr) {
                   auto* iteration = static_cast<IterationData*>(ptr);
                   auto result =
                       iteration->visitor(index, element, iteration->data);
                   if (result != Array::CallbackResult::kContinue) {
                     *iteration->completed = false;
                   }
                   return result;
                 },
                 &iteration)
             .IsJust();
    if (!ok && (try_catch.HasTerminated() || !try_catch.CanContinue())) {
      try_catch.ReThrow();
      return Nothing<bool>();
    }
  }
  if (!ok) {
    THROW_ERR_INVALID_ARG_VALUE(
        env, "%s must only contain own data elements", label);
    return Nothing<bool>();
  }
  return Just(completed);
}

}  // namespace node::quic

#endif  // OPENSSL_NO_QUIC
