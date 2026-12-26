#ifndef SRC_NODE_LOCKS_H_
#define SRC_NODE_LOCKS_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include <list>
#include <memory>
#include <string>
#include <unordered_map>

#include "base_object.h"
#include "env.h"
#include "node_mutex.h"
#include "v8.h"

namespace node::worker::locks {

class LockManager;

// A request for a lock, and the lock itself once the request is granted.
//
// The promise and the callback belong to the thread of the Environment. Other
// threads can grant or steal the lock, but they must not use the V8 handles, or
// delete the object.
class Lock final : public MemoryRetainer {
 public:
  enum class Mode { Shared, Exclusive };
  // What happens if the lock is not available immediately.
  enum class Policy { Wait, IfAvailable, Steal };

  Lock(Environment* env,
       std::u16string name,
       Mode mode,
       std::string client_id,
       Policy policy,
       v8::Local<v8::Promise::Resolver> released,
       v8::Local<v8::Function> callback);
  ~Lock() = default;

  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;

  // Resource name for this lock as DOMString
  const std::u16string& name() const { return name_; }
  // Lock mode (shared or exclusive).
  Mode mode() const { return mode_; }
  // Client identifier string.
  const std::string& client_id() const { return client_id_; }
  Policy policy() const { return policy_; }
  // Environment that requested this lock.
  Environment* env() const { return env_; }

  // Promise that resolves when the lock is finally released.
  v8::Local<v8::Promise::Resolver> released_promise() {
    return released_promise_.Get(env_->isolate());
  }
  // Returns the user callback, which is only called once.
  v8::Local<v8::Function> TakeCallback() {
    v8::Local<v8::Function> callback = callback_.Get(env_->isolate());
    callback_.Reset();
    return callback;
  }

  void MemoryInfo(node::MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(Lock)
  SET_SELF_SIZE(Lock)

 private:
  friend class LockManager;

  // The LockManager moves a lock through these states.
  enum class State {
    // Waits in the queue of the resource.
    Pending,
    // One of the locks that are held for the resource.
    Held,
    // Was held, but another request has stolen it.
    Stolen,
    // Was released, canceled, or not available for an ifAvailable request.
    Done,
  };

  Environment* const env_;
  const std::u16string name_;
  const Mode mode_;
  const std::string client_id_;
  const Policy policy_;
  v8::Global<v8::Promise::Resolver> released_promise_;
  v8::Global<v8::Function> callback_;

  // These are protected by the mutex of the LockManager.
  State state_ = State::Pending;
  // False for an ifAvailable request if the lock was not available.
  bool was_granted_ = false;
  bool callback_called_ = false;
  // Higher if the lock was requested, or then granted, later. For query().
  uint64_t order_ = 0;
  // The number that JavaScript cancels the request with, or 0.
  int64_t cancel_id_ = 0;
  // The position in a list of the Resource, while pending or held.
  std::list<Lock*>::iterator resource_position_;
  // The position in a list of the Client.
  std::list<std::shared_ptr<Lock>>::iterator client_position_;
};

class LockHolder final : public BaseObject {
 public:
  LockHolder(Environment* env,
             v8::Local<v8::Object> obj,
             std::shared_ptr<Lock> lock)
      : BaseObject(env, obj), lock_(std::move(lock)) {
    MakeWeak();
  }

  ~LockHolder() = default;

  LockHolder(const LockHolder&) = delete;
  LockHolder& operator=(const LockHolder&) = delete;

  std::shared_ptr<Lock> lock() const { return lock_; }

  void MemoryInfo(node::MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(LockHolder)
  SET_SELF_SIZE(LockHolder)

  static BaseObjectPtr<LockHolder> Create(Environment* env,
                                          std::shared_ptr<Lock> lock);

 private:
  static v8::Local<v8::FunctionTemplate> GetConstructorTemplate(
      Environment* env);

  std::shared_ptr<Lock> lock_;
};

// Implements https://w3c.github.io/web-locks/ for all of the threads of the
// process.
//
// Each resource has a queue of its own, and requests are only granted from the
// front of it. This happens as soon as a change makes it possible, on the
// thread that makes the change. A lock that is granted is then put in the list
// of ready locks of the thread that requested it, which calls the callback.
class LockManager final {
 public:
  static void Request(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Cancel(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Query(const v8::FunctionCallbackInfo<v8::Value>& args);

  // Calls the callbacks of the locks of the Environment that are ready.
  void ProcessReadyLocks(Environment* env);
  void CleanupEnvironment(Environment* env);

  static void OnEnvironmentCleanup(void* arg);
  static LockManager* GetCurrent() { return &current_; }

  enum class Outcome { Fulfilled, Rejected };
  // Releases the lock and settles the promise that request() returned. Does
  // nothing if the lock was stolen, because the promise is then rejected with
  // an error for that. Returns false if that is not possible because the
  // execution of JavaScript is terminating.
  bool Settle(Lock* lock, Outcome outcome, v8::Local<v8::Value> value);

 private:
  using LockList = std::list<std::shared_ptr<Lock>>;

  // The locks with the same name. Only exists while there are any.
  struct Resource {
    // These all have the same mode, and there is only one if it is exclusive.
    std::list<Lock*> held;
    // The oldest is at the front. It is never one that could be granted.
    std::list<Lock*> pending;
  };

  // The locks of an Environment. They are always in one of the lists, from the
  // request until the lock is released or its promise is settled.
  struct Client {
    LockList pending;
    // Granted, or not available for ifAvailable, but the callback has not been
    // called yet.
    LockList ready;
    // The callback was called, and its promise is not settled yet.
    LockList active;
    // Stolen after the callback was called. The promise must be rejected.
    LockList stolen;
    // The pending and ready locks that can be canceled.
    std::unordered_map<int64_t, Lock*> cancelable;
    // Whether ProcessReadyLocks() is going to be called for other threads.
    bool wakeup_queued = false;
  };

  LockManager() = default;
  ~LockManager() = default;

  LockManager(const LockManager&) = delete;
  LockManager& operator=(const LockManager&) = delete;

  // Calls the callback of one lock. Returns false if no other callbacks can be
  // called now.
  bool RunCallback(Environment* env, const std::shared_ptr<Lock>& lock);
  bool RejectStolenLocks(Environment* env, const LockList& locks);

  // The caller must hold the mutex for all of these. They wake the threads that
  // have something to do as a result, other than the current one.
  static bool IsAvailable(const Resource& resource, Lock::Mode mode);
  void Grant(Resource* resource, Lock* lock, Environment* current_env);
  void Steal(Resource* resource, Environment* current_env);
  // Grants all of the requests that can be, and deletes the resource if there
  // is nothing left of it.
  void UpdateResource(const std::u16string& name, Environment* current_env);
  // Takes a lock that is pending or held out of the resource.
  void Detach(Lock* lock);
  // Does nothing if the lock is not held. The callback must have been called.
  void Release(Lock* lock);
  // Moves a lock from one list of its client to the end of another.
  static void Move(Lock* lock, LockList* from, LockList* to);
  void WakeEnvironment(Environment* env, Client* client);

  static LockManager current_;

  mutable Mutex mutex_;
  // Names can come from users of an application, who must not be able to choose
  // ones that collide.
  struct NameHash {
    size_t operator()(const std::u16string& name) const;
  };
  std::unordered_map<std::u16string, Resource, NameHash> resources_;
  uint64_t next_order_ = 0;
  // All entries for a given Environment* are purged in CleanupEnvironment().
  std::unordered_map<Environment*, Client> clients_;
};

}  // namespace node::worker::locks

#endif  // NODE_WANT_INTERNALS
#endif  // SRC_NODE_LOCKS_H_
