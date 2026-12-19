#ifndef SRC_NODE_API_INTERNALS_H_
#define SRC_NODE_API_INTERNALS_H_

#include "v8.h"
#ifndef NAPI_EXPERIMENTAL
#define NAPI_EXPERIMENTAL
#endif
#include "env-inl.h"
#include "js_native_api_v8.h"
#include "node_api.h"
#include "util-inl.h"

struct node_napi_env__ : public napi_env__ {
  static napi_env New(v8::Local<v8::Context> context,
                      const std::string& module_filename,
                      int32_t module_api_version);

  node_napi_env__(v8::Local<v8::Context> context,
                  const std::string& module_filename,
                  int32_t module_api_version);

  bool can_call_into_js() const override;
  void CallFinalizer(napi_finalize cb, void* data, void* hint) override;
  template <bool enforceUncaughtExceptionPolicy>
  void CallFinalizer(napi_finalize cb, void* data, void* hint);

  void EnqueueFinalizer(v8impl::RefTracker* finalizer) override;
  void DrainFinalizerQueue();

  void EnqueueFinalizerFromGC(v8impl::RefTracker* finalizer) override;
  void DrainGCFinalizerQueue();

  void trigger_fatal_exception(v8::Local<v8::Value> local_err);
  template <bool enforceUncaughtExceptionPolicy, typename T>
  void CallbackIntoModule(T&& call);

  void DeleteMe() override;

  // Found once: a napi_env lives as long as its Environment.
  inline node::Environment* node_env() const { return node_env_; }
  inline const char* GetFilename() const { return filename.c_str(); }

  std::string filename;
  node::Environment* node_env_;
  bool destructing = false;
  bool finalization_scheduled = false;
  // Guards the queue that EnqueueFinalizerFromGC() fills from GC threads.
  node::Mutex gc_finalizer_mutex;
  std::vector<v8impl::RefTracker*> gc_pending_finalizers;
  bool gc_finalization_scheduled = false;
};

using node_napi_env = node_napi_env__*;

#endif  // SRC_NODE_API_INTERNALS_H_
