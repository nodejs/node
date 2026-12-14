// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef INCLUDE_V8_CONTAINER_H_
#define INCLUDE_V8_CONTAINER_H_

#include <stddef.h>
#include <stdint.h>

#include <functional>
#include <span>

#include "v8-local-handle.h"  // NOLINT(build/include_directory)
#include "v8-object.h"        // NOLINT(build/include_directory)
#include "v8config.h"         // NOLINT(build/include_directory)

namespace v8 {

class Context;
class Isolate;

/**
 * An instance of the built-in array constructor (ECMA-262, 15.4.2).
 */
class V8_EXPORT Array : public Object {
 public:
  uint32_t Length() const;

  /**
   * Creates a JavaScript array with the given length. If the length
   * is negative the returned array will have length 0.
   */
  static Local<Array> New(Isolate* isolate, int length = 0);

  /**
   * Creates a JavaScript array out of a Local<Value> array in C++
   * with a known length.
   */
  static Local<Array> New(Isolate* isolate, Local<Value>* elements,
                          size_t length);
  V8_INLINE static Array* Cast(Value* value) {
#ifdef V8_ENABLE_CHECKS
    CheckCast(value);
#endif
    return static_cast<Array*>(value);
  }

  /**
   * Creates a JavaScript array from a provided callback.
   *
   * \param context The v8::Context to create the array in.
   * \param length The length of the array to be created.
   * \param next_value_callback The callback that is invoked to retrieve
   *     elements for the array. The embedder can signal that the array
   *     initialization should be aborted by throwing an exception and returning
   *     an empty MaybeLocal.
   * \returns The v8::Array if all elements were constructed successfully and an
   *     empty MaybeLocal otherwise.
   */
  static MaybeLocal<Array> New(
      Local<Context> context, size_t length,
      std::function<MaybeLocal<v8::Value>()> next_value_callback);

  enum class CallbackResult {
    kException,
    kBreak,
    kContinue,
  };
  using IterationCallback = CallbackResult (*)(uint32_t index,
                                               Local<Value> element,
                                               void* data);

  /**
   * Calls {callback} for every element of this array, passing {callback_data}
   * as its {data} parameter.
   * This function will typically be faster than calling {Get()} repeatedly.
   * As a consequence of being optimized for low overhead, the provided
   * callback must adhere to the following restrictions:
   *  - It must not modify the array being iterated.
   *  - It must not call back into V8 to execute JavaScript.
   *
   * Returns {Nothing} on exception; use a {TryCatch} to catch and handle this
   * exception.
   * When the {callback} returns {kException}, iteration is terminated
   * immediately, returning {Nothing}. By returning {kBreak}, the callback
   * can request non-exceptional early termination of the iteration.
   */
  Maybe<void> Iterate(Local<Context> context, IterationCallback callback,
                      void* callback_data);

  /**
   * Attempts to copy all elements of this array into `dst`, converting each
   * element using standard ECMAScript numeric conversion rules (`ToInt32` for
   * `int32_t`, `ToUint32` for `uint32_t`, `Math.fround` for `float`, and
   * `ToNumber` for `double`). Holes are treated as `undefined` (converted to
   * `0` for integer types and `NaN` for floating-point types).
   *
   * Precondition: `dst.size() == Length()`.
   *
   * This is a fast path that never executes JavaScript or allocates on the V8
   * heap. It returns `false` (leaving `dst` in an unspecified state) if:
   *  - iteration may have observable side effects (e.g. a modified prototype,
   *    custom `Symbol.iterator`, or elements on the prototype chain for holey
   *    arrays), or
   *  - the array is non-empty and its backing store is not a fast Smi or double
   *    elements kind (e.g. it contains objects/strings or uses dictionary
   *    elements).
   *
   * Returns `true` if all elements were copied into `dst`.
   */
  V8_WARN_UNUSED_RESULT bool TryCopyElements(std::span<int32_t> dst) const;
  V8_WARN_UNUSED_RESULT bool TryCopyElements(std::span<uint32_t> dst) const;
  V8_WARN_UNUSED_RESULT bool TryCopyElements(std::span<float> dst) const;
  V8_WARN_UNUSED_RESULT bool TryCopyElements(std::span<double> dst) const;

 private:
  Array();
  static void CheckCast(Value* obj);
};

/**
 * An instance of the built-in Map constructor (ECMA-262, 6th Edition, 23.1.1).
 */
class V8_EXPORT Map : public Object {
 public:
  size_t Size() const;
  void Clear();
  V8_WARN_UNUSED_RESULT MaybeLocal<Value> Get(Local<Context> context,
                                              Local<Value> key);
  /**
   * Looks up `key` without calling into JavaScript. Needs no context and does
   * not allocate on the V8 heap, so it can be used where JavaScript must not
   * run (for example a sampling heap profiler SampleContextExtractor). Returns
   * the value, or undefined if `key` is absent, and sets `*found` to whether
   * `key` is present. `found` must not be null.
   */
  Local<Value> Get(Local<Value> key, bool* found) const;
  V8_WARN_UNUSED_RESULT MaybeLocal<Map> Set(Local<Context> context,
                                            Local<Value> key,
                                            Local<Value> value);
  V8_WARN_UNUSED_RESULT Maybe<bool> Has(Local<Context> context,
                                        Local<Value> key);
  V8_WARN_UNUSED_RESULT Maybe<bool> Delete(Local<Context> context,
                                           Local<Value> key);

  /**
   * Returns an array of length Size() * 2, where index N is the Nth key and
   * index N + 1 is the Nth value.
   */
  Local<Array> AsArray() const;

  /**
   * Creates a new empty Map.
   */
  static Local<Map> New(Isolate* isolate);

  V8_INLINE static Map* Cast(Value* value) {
#ifdef V8_ENABLE_CHECKS
    CheckCast(value);
#endif
    return static_cast<Map*>(value);
  }

 private:
  Map();
  static void CheckCast(Value* obj);
};

/**
 * An instance of the built-in Set constructor (ECMA-262, 6th Edition, 23.2.1).
 */
class V8_EXPORT Set : public Object {
 public:
  size_t Size() const;
  void Clear();
  V8_WARN_UNUSED_RESULT MaybeLocal<Set> Add(Local<Context> context,
                                            Local<Value> key);
  V8_WARN_UNUSED_RESULT Maybe<bool> Has(Local<Context> context,
                                        Local<Value> key);
  V8_WARN_UNUSED_RESULT Maybe<bool> Delete(Local<Context> context,
                                           Local<Value> key);

  /**
   * Returns an array of the keys in this Set.
   */
  Local<Array> AsArray() const;

  /**
   * Creates a new empty Set.
   */
  static Local<Set> New(Isolate* isolate);

  V8_INLINE static Set* Cast(Value* value) {
#ifdef V8_ENABLE_CHECKS
    CheckCast(value);
#endif
    return static_cast<Set*>(value);
  }

 private:
  Set();
  static void CheckCast(Value* obj);
};

}  // namespace v8

#endif  // INCLUDE_V8_CONTAINER_H_
