#include <node_api.h>
#include <v8.h>

#include <cstdio>
#include <cstdlib>

// Regression test for https://github.com/nodejs/node/issues/68402.
//
// When a garbage collection during the environment teardown enqueues a
// finalizer, the napi_env schedules an immediate to drain its finalizer queue
// and keeps itself alive with a reference until the immediate has run. If the
// napi_env's own cleanup hook runs before that immediate, the immediate holds
// the last reference, and it must not touch the napi_env after releasing it.
//
// JavaScript can not run during the teardown, so the garbage collection is
// requested through the V8 API.

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr)) {                                                             \
      fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #expr); \
      abort();                                                                 \
    }                                                                          \
  } while (0)

static napi_ref wrap_ref;
static int wrap_data;
static int instance_data;

static void WrapFinalizer(napi_env env, void* data, void* hint) {
  CHECK(data == &wrap_data);
  printf("wrap finalizer\n");
  CHECK(napi_delete_reference(env, wrap_ref) == napi_ok);
}

// Called when the napi_env is deleted.
static void InstanceDataFinalizer(napi_env env, void* data, void* hint) {
  CHECK(data == &instance_data);
  printf("instance data finalizer\n");
}

// Cleanup hooks run in reverse order of their registration, so this runs
// before the cleanup hook that releases the napi_env.
static void CleanupHook(void* arg) {
  napi_env env = static_cast<napi_env>(arg);
  printf("cleanup hook\n");

  // Make the wrapped object collectable, and collect it.
  CHECK(napi_reference_unref(env, wrap_ref, nullptr) == napi_ok);
  v8::Isolate::GetCurrent()->LowMemoryNotification();

  // The wrapped object must have been collected, which means that its
  // finalizer is now enqueued.
  napi_value value;
  CHECK(napi_get_reference_value(env, wrap_ref, &value) == napi_ok);
  CHECK(value == nullptr);
}

NAPI_MODULE_INIT() {
  napi_value object;
  CHECK(napi_create_object(env, &object) == napi_ok);
  CHECK(napi_wrap(env, object, &wrap_data, WrapFinalizer, nullptr, nullptr) ==
        napi_ok);
  CHECK(napi_create_reference(env, object, 1, &wrap_ref) == napi_ok);
  CHECK(napi_add_env_cleanup_hook(env, CleanupHook, env) == napi_ok);
  CHECK(napi_set_instance_data(
            env, &instance_data, InstanceDataFinalizer, nullptr) == napi_ok);
  return exports;
}
