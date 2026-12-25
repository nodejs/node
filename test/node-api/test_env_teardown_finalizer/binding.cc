#include <node_api.h>
#include <v8.h>

#include <cstdio>

#include "../../js-native-api/common.h"

// Regression test for https://github.com/nodejs/node/issues/68402.
//
// When a garbage collection during the environment teardown enqueues a
// finalizer, the napi_env schedules an immediate to drain its finalizer queue
// and keeps itself alive with a reference until the immediate has run. If the
// napi_env's own cleanup hook runs before that immediate, the immediate holds
// the last reference, and it must not touch the napi_env after releasing it.
//
// JavaScript can not run during the teardown, so the garbage collection is
// requested through the V8 API, and failures are reported by aborting.

static napi_ref wrap_ref;
static int wrap_data;
static int instance_data;

static void WrapFinalizer(napi_env env, void* data, void* hint) {
  NODE_API_BASIC_ASSERT_RETURN_VOID(data == &wrap_data, "Unexpected wrap data");
  printf("wrap finalizer\n");
  NODE_API_BASIC_CALL_RETURN_VOID(env, napi_delete_reference(env, wrap_ref));
}

// Called when the napi_env is deleted.
static void InstanceDataFinalizer(napi_env env, void* data, void* hint) {
  NODE_API_BASIC_ASSERT_RETURN_VOID(data == &instance_data,
                                    "Unexpected instance data");
  printf("instance data finalizer\n");
}

// Cleanup hooks run in reverse order of their registration, so this runs
// before the cleanup hook that releases the napi_env.
static void CleanupHook(void* arg) {
  napi_env env = static_cast<napi_env>(arg);
  printf("cleanup hook\n");

  // Make the wrapped object collectable, and collect it.
  NODE_API_BASIC_CALL_RETURN_VOID(env,
                                  napi_reference_unref(env, wrap_ref, nullptr));
  v8::Isolate::GetCurrent()->LowMemoryNotification();

  // The wrapped object must have been collected, which means that its
  // finalizer is now enqueued.
  napi_value value;
  NODE_API_BASIC_CALL_RETURN_VOID(
      env, napi_get_reference_value(env, wrap_ref, &value));
  NODE_API_BASIC_ASSERT_RETURN_VOID(value == nullptr,
                                    "The wrapped object was not collected");
}

NAPI_MODULE_INIT() {
  napi_value object;
  NODE_API_CALL(env, napi_create_object(env, &object));
  NODE_API_CALL(
      env, napi_wrap(env, object, &wrap_data, WrapFinalizer, nullptr, nullptr));
  NODE_API_CALL(env, napi_create_reference(env, object, 1, &wrap_ref));
  NODE_API_CALL(env, napi_add_env_cleanup_hook(env, CleanupHook, env));
  NODE_API_CALL(env,
                napi_set_instance_data(
                    env, &instance_data, InstanceDataFinalizer, nullptr));
  return exports;
}
