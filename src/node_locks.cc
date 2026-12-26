#include "node_locks.h"

#include "base_object-inl.h"
#include "env-inl.h"
#include "node_debug.h"
#include "node_errors.h"
#include "node_external_reference.h"
#include "node_internals.h"
#include "util-inl.h"
#include "v8.h"

namespace node::worker::locks {

using node::errors::TryCatchScope;
using v8::Array;
using v8::Context;
using v8::DictionaryTemplate;
using v8::Exception;
using v8::Function;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Isolate;
using v8::Local;
using v8::LocalVector;
using v8::MaybeLocal;
using v8::Number;
using v8::Object;
using v8::ObjectTemplate;
using v8::Promise;
using v8::PropertyAttribute;
using v8::Value;

// Reject two promises and return `false` on failure.
static bool RejectBoth(Local<Context> ctx,
                       Local<Promise::Resolver> first,
                       Local<Promise::Resolver> second,
                       Local<Value> reason) {
  return first->Reject(ctx, reason).IsJust() &&
         second->Reject(ctx, reason).IsJust();
}

Lock::Lock(Environment* env,
           std::u16string name,
           Mode mode,
           std::string client_id,
           Policy policy,
           Local<Promise::Resolver> waiting,
           Local<Promise::Resolver> released,
           Local<Function> callback)
    : env_(env),
      name_(std::move(name)),
      mode_(mode),
      client_id_(std::move(client_id)),
      policy_(policy),
      waiting_promise_(env->isolate(), waiting),
      released_promise_(env->isolate(), released),
      callback_(env->isolate(), callback) {}

void Lock::MemoryInfo(node::MemoryTracker* tracker) const {
  tracker->TrackFieldWithSize("name", name_.size() * sizeof(char16_t));
  tracker->TrackField("client_id", client_id_);
  tracker->TrackField("waiting_promise", waiting_promise_);
  tracker->TrackField("released_promise", released_promise_);
  tracker->TrackField("callback", callback_);
}

Local<DictionaryTemplate> GetLockInfoTemplate(Environment* env) {
  auto tmpl = env->lock_info_template();
  if (tmpl.IsEmpty()) {
    static constexpr std::string_view names[] = {
        "name",
        "mode",
        "clientId",
    };
    tmpl = DictionaryTemplate::New(env->isolate(), names);
    env->set_lock_info_template(tmpl);
  }
  return tmpl;
}

static MaybeLocal<Object> CreateLockInfoObject(Environment* env,
                                               const Lock& lock) {
  auto tmpl = GetLockInfoTemplate(env);
  MaybeLocal<Value> values[] = {
      ToV8Value(env->context(), lock.name()),
      lock.mode() == Lock::Mode::Exclusive ? env->exclusive_string()
                                           : env->shared_string(),
      ToV8Value(env->context(), lock.client_id()),
  };

  return NewDictionaryInstance(env->context(), tmpl, values);
}

// Called when the promise that the user callback returned settles.
static void OnCallbackSettled(const FunctionCallbackInfo<Value>& info,
                              LockManager::Outcome outcome) {
  HandleScope handle_scope(info.GetIsolate());
  Environment* env = Environment::GetCurrent(info);
  std::shared_ptr<Lock> lock =
      BaseObject::FromJSObject<LockHolder>(info.DataV2().As<Value>())->lock();

  LockManager* manager = LockManager::GetCurrent();
  if (manager->Settle(lock.get(), outcome, info[0])) {
    manager->ProcessReadyLocks(env);
  }
}

static void OnCallbackFulfilled(const FunctionCallbackInfo<Value>& info) {
  OnCallbackSettled(info, LockManager::Outcome::Fulfilled);
}

static void OnCallbackRejected(const FunctionCallbackInfo<Value>& info) {
  OnCallbackSettled(info, LockManager::Outcome::Rejected);
}

bool LockManager::IsAvailable(const Resource& resource, Lock::Mode mode) {
  if (resource.held.empty()) return true;
  return mode == Lock::Mode::Shared &&
         resource.held.front()->mode() == Lock::Mode::Shared;
}

void LockManager::Move(Lock* lock, LockList* from, LockList* to) {
  // This does not invalidate the iterator.
  to->splice(to->end(), *from, lock->client_position_);
}

void LockManager::Grant(Resource* resource,
                        Lock* lock,
                        Environment* current_env) {
  CHECK(lock->state_ == Lock::State::Pending);
  lock->state_ = Lock::State::Held;
  lock->was_granted_ = true;
  resource->held.splice(
      resource->held.end(), resource->pending, lock->resource_position_);

  Client& client = clients_.at(lock->env());
  Move(lock, &client.pending, &client.ready);
  if (lock->env() != current_env) WakeEnvironment(lock->env(), &client);
}

void LockManager::Steal(Resource* resource, Environment* current_env) {
  for (Lock* lock : resource->held) {
    lock->state_ = Lock::State::Stolen;
    Client& client = clients_.at(lock->env());
    // The thread of the lock has to reject its promise. If the callback has not
    // been called yet, that happens just before it is.
    if (lock->callback_called_) {
      Move(lock, &client.active, &client.stolen);
      if (lock->env() != current_env) WakeEnvironment(lock->env(), &client);
    }
  }
  resource->held.clear();
}

void LockManager::Detach(Lock* lock) {
  Resource& resource = resources_.at(lock->name());
  auto& list =
      lock->state_ == Lock::State::Held ? resource.held : resource.pending;
  list.erase(lock->resource_position_);
  lock->state_ = Lock::State::Done;
}

void LockManager::UpdateResource(const std::u16string& name,
                                 Environment* current_env) {
  const auto it = resources_.find(name);
  if (it == resources_.end()) return;
  Resource& resource = it->second;
  while (!resource.pending.empty() &&
         IsAvailable(resource, resource.pending.front()->mode())) {
    Grant(&resource, resource.pending.front(), current_env);
  }
  if (resource.held.empty() && resource.pending.empty()) resources_.erase(it);
}

bool LockManager::RejectStolenLocks(Environment* env, const LockList& locks) {
  if (locks.empty()) return true;
  Local<Value> error =
      Exception::Error(FIXED_ONE_BYTE_STRING(env->isolate(), "LOCK_STOLEN"));
  for (const auto& lock : locks) {
    if (lock->released_promise()->Reject(env->context(), error).IsNothing()) {
      return false;
    }
  }
  return true;
}

void LockManager::ProcessReadyLocks(Environment* env) {
  while (true) {
    HandleScope handle_scope(env->isolate());
    LockList stolen;
    std::shared_ptr<Lock> lock;
    {
      Mutex::ScopedLock scoped_lock(mutex_);
      const auto it = clients_.find(env);
      if (it == clients_.end()) return;
      Client& client = it->second;
      client.wakeup_queued = false;
      stolen.swap(client.stolen);

      if (!client.ready.empty()) {
        lock = client.ready.front();
        client.cancelable.erase(lock->cancel_id_);
        lock->callback_called_ = true;
        env->add_refs(-1);
        switch (lock->state_) {
          case Lock::State::Held:
            Move(lock.get(), &client.ready, &client.active);
            break;
          case Lock::State::Stolen:
            stolen.splice(stolen.end(), client.ready, lock->client_position_);
            break;
          case Lock::State::Done:
            client.ready.pop_front();
            break;
          case Lock::State::Pending:
            UNREACHABLE();
        }
      }
    }

    if (!RejectStolenLocks(env, stolen)) return;
    if (!lock) return;
    if (!RunCallback(env, lock)) {
      // The other locks would block their resources if nothing else calls this
      // function again.
      if (env->can_call_into_js()) {
        env->SetImmediate([](Environment* env) {
          if (env->can_call_into_js()) GetCurrent()->ProcessReadyLocks(env);
        });
      }
      return;
    }
  }
}

bool LockManager::RunCallback(Environment* env,
                              const std::shared_ptr<Lock>& lock) {
  Isolate* isolate = env->isolate();
  Local<Context> context = env->context();

  // Until the promise of the callback is in charge of the lock, a return
  // releases it.
  auto release = OnScopeLeave([&] {
    Mutex::ScopedLock scoped_lock(mutex_);
    Release(lock.get());
  });

  // Rejects the promises with the exception that was caught.
  const auto fail = [&](const TryCatchScope& try_catch) {
    if (!try_catch.CanContinue()) return false;
    Local<Value> error;
    if (try_catch.HasCaught() && !try_catch.Exception().IsEmpty()) {
      error = try_catch.Exception();
    } else {
      error = Exception::Error(
          FIXED_ONE_BYTE_STRING(isolate, "Failed to attach promise handlers"));
    }
    return lock->waiting_promise()->Reject(context, error).IsJust() &&
           Settle(lock.get(), Outcome::Rejected, error);
  };

  // The callback gets null if the lock was not available.
  Local<Value> argument = Null(isolate);
  if (lock->was_granted_) {
    Local<Object> lock_info;
    if (!CreateLockInfoObject(env, *lock).ToLocal(&lock_info)) return false;
    argument = lock_info;
  }

  Local<Value> result;
  {
    TryCatchScope try_catch(env);
    if (!lock->TakeCallback()
             ->Call(context, Undefined(isolate), 1, &argument)
             .ToLocal(&result)) {
      return fail(try_catch);
    }
  }

  if (!result->IsPromise()) {
    return lock->waiting_promise()->Resolve(context, result).IsJust() &&
           Settle(lock.get(), Outcome::Fulfilled, result);
  }

  BaseObjectPtr<LockHolder> holder = LockHolder::Create(env, lock);
  Local<Function> on_fulfilled;
  Local<Function> on_rejected;
  if (!holder ||
      !Function::New(context, OnCallbackFulfilled, holder->object())
           .ToLocal(&on_fulfilled) ||
      !Function::New(context, OnCallbackRejected, holder->object())
           .ToLocal(&on_rejected)) {
    return false;
  }
  {
    TryCatchScope try_catch(env);
    if (result.As<Promise>()
            ->Then(context, on_fulfilled, on_rejected)
            .IsEmpty()) {
      return fail(try_catch);
    }
  }
  release.active_ = false;
  return lock->waiting_promise()->Resolve(context, result).IsJust();
}

void LockManager::Release(Lock* lock) {
  if (lock->state_ != Lock::State::Held) return;
  Detach(lock);
  UpdateResource(lock->name(), lock->env());
  // This can delete the lock, if the caller does not hold a reference to it.
  clients_.at(lock->env()).active.erase(lock->client_position_);
}

bool LockManager::Settle(Lock* lock, Outcome outcome, Local<Value> value) {
  {
    Mutex::ScopedLock scoped_lock(mutex_);
    if (lock->state_ == Lock::State::Stolen) return true;
    Release(lock);
  }
  Local<Context> context = lock->env()->context();
  Local<Promise::Resolver> promise = lock->released_promise();
  return (outcome == Outcome::Fulfilled ? promise->Resolve(context, value)
                                        : promise->Reject(context, value))
      .IsJust();
}

/**
 * name        : string   – resource identifier
 * clientId    : string   – client identifier
 * mode        : string   – lock mode
 * steal       : boolean  – whether to steal existing locks
 * ifAvailable : boolean  – only grant if immediately available
 * callback    : Function - JS callback
 * cancelId    : number   - identifies the request for cancel(), or 0
 */
void LockManager::Request(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  Isolate* isolate = env->isolate();
  HandleScope scope(isolate);
  Local<Context> context = env->context();

  CHECK_EQ(args.Length(), 7);
  CHECK(args[0]->IsString());    // name
  CHECK(args[1]->IsString());    // clientId
  CHECK(args[2]->IsString());    // mode
  CHECK(args[3]->IsBoolean());   // steal
  CHECK(args[4]->IsBoolean());   // ifAvailable
  CHECK(args[5]->IsFunction());  // callback
  CHECK(args[6]->IsNumber());    // cancelId

  TwoByteValue resource_name(isolate, args[0]);
  Utf8Value client_id(isolate, args[1]);
  Utf8Value mode(isolate, args[2]);
  Lock::Policy policy = Lock::Policy::Wait;
  if (args[3]->IsTrue()) {
    policy = Lock::Policy::Steal;
  } else if (args[4]->IsTrue()) {
    policy = Lock::Policy::IfAvailable;
  }
  Local<Function> callback = args[5].As<Function>();
  const int64_t cancel_id = static_cast<int64_t>(args[6].As<Number>()->Value());

  Local<Promise::Resolver> waiting_promise;
  Local<Promise::Resolver> released_promise;

  if (!Promise::Resolver::New(context).ToLocal(&waiting_promise) ||
      !Promise::Resolver::New(context).ToLocal(&released_promise)) {
    return;
  }

  // Mark both internal promises as handled to prevent unhandled rejection
  // warnings
  waiting_promise->GetPromise()->MarkAsHandled();
  released_promise->GetPromise()->MarkAsHandled();

  auto lock = std::make_shared<Lock>(env,
                                     resource_name.ToU16String(),
                                     mode.ToStringView() == "shared"
                                         ? Lock::Mode::Shared
                                         : Lock::Mode::Exclusive,
                                     client_id.ToString(),
                                     policy,
                                     waiting_promise,
                                     released_promise,
                                     callback);
  LockManager* manager = GetCurrent();
  {
    Mutex::ScopedLock scoped_lock(manager->mutex_);

    // Register cleanup hook for the environment only once
    const auto [it, is_new_client] = manager->clients_.try_emplace(env);
    if (is_new_client) {
      env->AddCleanupHook(LockManager::OnEnvironmentCleanup, env);
    }
    Client& client = it->second;
    Resource& resource = manager->resources_[lock->name()];

    // Keep the event loop alive until the callback is called.
    env->add_refs(1);
    lock->client_position_ = client.pending.insert(client.pending.end(), lock);
    lock->resource_position_ =
        resource.pending.insert(resource.pending.end(), lock.get());
    if (cancel_id != 0) {
      lock->cancel_id_ = cancel_id;
      client.cancelable.emplace(cancel_id, lock.get());
    }

    switch (policy) {
      case Lock::Policy::Wait:
        break;
      case Lock::Policy::Steal:
        // This does not wait for the requests that are already in the queue.
        manager->Steal(&resource, env);
        manager->Grant(&resource, lock.get(), env);
        break;
      case Lock::Policy::IfAvailable:
        if (resource.pending.size() > 1 ||
            !IsAvailable(resource, lock->mode())) {
          manager->Detach(lock.get());
          Move(lock.get(), &client.pending, &client.ready);
        }
        break;
    }
    manager->UpdateResource(lock->name(), env);
  }

  manager->ProcessReadyLocks(env);

  args.GetReturnValue().Set(released_promise->GetPromise());
}

/**
 * cancelId : number - the cancelId of the request
 * reason   : any    - what to reject the promise of the request with
 *
 * Returns false if the callback of the request was already called.
 */
void LockManager::Cancel(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);

  CHECK_EQ(args.Length(), 2);
  CHECK(args[0]->IsNumber());
  const int64_t cancel_id = static_cast<int64_t>(args[0].As<Number>()->Value());

  LockManager* manager = GetCurrent();
  std::shared_ptr<Lock> lock;
  {
    Mutex::ScopedLock scoped_lock(manager->mutex_);

    const auto client_iter = manager->clients_.find(env);
    if (client_iter == manager->clients_.end()) {
      return args.GetReturnValue().Set(false);
    }
    Client& client = client_iter->second;
    const auto it = client.cancelable.find(cancel_id);
    if (it == client.cancelable.end()) {
      return args.GetReturnValue().Set(false);
    }
    lock = *it->second->client_position_;
    client.cancelable.erase(it);

    // The lock can already be granted, or even stolen again, if its callback
    // has not been called yet.
    auto& list =
        lock->state_ == Lock::State::Pending ? client.pending : client.ready;
    list.erase(lock->client_position_);
    env->add_refs(-1);
    if (lock->state_ != Lock::State::Stolen) manager->Detach(lock.get());
    manager->UpdateResource(lock->name(), env);
  }

  USE(RejectBoth(env->context(),
                 lock->waiting_promise(),
                 lock->released_promise(),
                 args[1]));
  manager->ProcessReadyLocks(env);
  args.GetReturnValue().Set(true);
}

void LockManager::Query(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  Isolate* isolate = env->isolate();
  HandleScope scope(isolate);
  Local<Context> context = env->context();

  Local<Promise::Resolver> resolver;
  if (!Promise::Resolver::New(context).ToLocal(&resolver)) {
    return;
  }

  // Always set the return value first so Javascript gets a promise
  args.GetReturnValue().Set(resolver->GetPromise());

  LocalVector<Value> held_list(isolate);
  LocalVector<Value> pending_list(isolate);
  LockManager* manager = GetCurrent();

  {
    Mutex::ScopedLock scoped_lock(manager->mutex_);

    // Returns false if there is a pending exception.
    const auto add = [&](const Lock& lock, LocalVector<Value>* list) {
      Local<Object> lock_info;
      if (!CreateLockInfoObject(env, lock).ToLocal(&lock_info)) return false;
      list->push_back(lock_info);
      return true;
    };
    const auto it = manager->clients_.find(env);
    if (it != manager->clients_.end()) {
      const Client& client = it->second;
      for (const auto& lock : client.active) {
        if (!add(*lock, &held_list)) return;
      }
      for (const auto& lock : client.ready) {
        if (lock->state_ == Lock::State::Held && !add(*lock, &held_list)) {
          return;
        }
      }
      for (const auto& lock : client.pending) {
        if (!add(*lock, &pending_list)) return;
      }
    }
  }

  auto tmpl = env->lock_query_template();
  if (tmpl.IsEmpty()) {
    static constexpr std::string_view names[] = {
        "held",
        "pending",
    };
    tmpl = DictionaryTemplate::New(isolate, names);
    env->set_lock_query_template(tmpl);
  }

  MaybeLocal<Value> values[] = {
      Array::New(isolate, held_list.data(), held_list.size()),
      Array::New(isolate, pending_list.data(), pending_list.size()),
  };

  Local<Object> result;
  if (NewDictionaryInstance(env->context(), tmpl, values).ToLocal(&result)) {
    // There's no reason to check IsNothing here since we're just returning.
    USE(resolver->Resolve(context, result));
  }
}

// Wakeup of target Environment's event loop
void LockManager::WakeEnvironment(Environment* target_env, Client* client) {
  if (client->wakeup_queued || target_env->is_stopping()) return;
  client->wakeup_queued = true;

  COUNT_GENERIC_USAGE("LockManager.WakeEnvironment");

  // The mutex is held, so CleanupEnvironment() cannot have been called yet and
  // the target Environment still exists.
  target_env->SetImmediateThreadsafe([](Environment* env) {
    if (!env->is_stopping()) GetCurrent()->ProcessReadyLocks(env);
  });
}

// Remove all held locks and pending requests that belong to an Environment
// that is being destroyed
void LockManager::CleanupEnvironment(Environment* env) {
  // Deletes the locks after the mutex is released.
  Client client;
  Mutex::ScopedLock scoped_lock(mutex_);

  const auto it = clients_.find(env);
  if (it == clients_.end()) return;
  client = std::move(it->second);
  clients_.erase(it);
  env->add_refs(
      -static_cast<int64_t>(client.pending.size() + client.ready.size()));

  // Take all of the locks out first, so that none of them is granted when
  // another one is released.
  const LockList* lists[] = {&client.pending, &client.ready, &client.active};
  for (const LockList* list : lists) {
    for (const auto& lock : *list) {
      if (lock->state_ == Lock::State::Pending ||
          lock->state_ == Lock::State::Held) {
        Detach(lock.get());
      }
    }
  }
  for (const LockList* list : lists) {
    for (const auto& lock : *list) UpdateResource(lock->name(), env);
  }
}

// Cleanup hook wrapper
void LockManager::OnEnvironmentCleanup(void* arg) {
  Environment* env = static_cast<Environment*>(arg);
  LockManager::GetCurrent()->CleanupEnvironment(env);
}

LockManager LockManager::current_;

void CreatePerIsolateProperties(IsolateData* isolate_data,
                                Local<ObjectTemplate> target) {
  Isolate* isolate = isolate_data->isolate();
  SetMethod(isolate, target, "request", LockManager::Request);
  SetMethod(isolate, target, "cancel", LockManager::Cancel);
  SetMethod(isolate, target, "query", LockManager::Query);

  PropertyAttribute read_only = static_cast<PropertyAttribute>(
      PropertyAttribute::ReadOnly | PropertyAttribute::DontDelete);
  target->Set(FIXED_ONE_BYTE_STRING(isolate, "LOCK_MODE_SHARED"),
              isolate_data->shared_string(),
              read_only);
  target->Set(FIXED_ONE_BYTE_STRING(isolate, "LOCK_MODE_EXCLUSIVE"),
              isolate_data->exclusive_string(),
              read_only);
  target->Set(FIXED_ONE_BYTE_STRING(isolate, "LOCK_STOLEN_ERROR"),
              FIXED_ONE_BYTE_STRING(isolate, "LOCK_STOLEN"),
              read_only);
}

void CreatePerContextProperties(Local<Object> target,
                                Local<Value> unused,
                                Local<Context> context,
                                void* priv) {}

void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
  registry->Register(LockManager::Request);
  registry->Register(LockManager::Cancel);
  registry->Register(LockManager::Query);
  registry->Register(OnCallbackFulfilled);
  registry->Register(OnCallbackRejected);
}

void LockHolder::MemoryInfo(node::MemoryTracker* tracker) const {
  tracker->TrackField("lock", lock_);
}

BaseObjectPtr<LockHolder> LockHolder::Create(Environment* env,
                                             std::shared_ptr<Lock> lock) {
  Local<Object> obj;
  if (!GetConstructorTemplate(env)
           ->InstanceTemplate()
           ->NewInstance(env->context())
           .ToLocal(&obj)) {
    return nullptr;
  }

  return MakeBaseObject<LockHolder>(env, obj, std::move(lock));
}

Local<FunctionTemplate> LockHolder::GetConstructorTemplate(Environment* env) {
  IsolateData* isolate_data = env->isolate_data();
  Local<FunctionTemplate> tmpl =
      isolate_data->lock_holder_constructor_template();
  if (tmpl.IsEmpty()) {
    Isolate* isolate = isolate_data->isolate();
    tmpl = NewFunctionTemplate(isolate, nullptr);
    tmpl->SetClassName(FIXED_ONE_BYTE_STRING(isolate, "LockHolder"));
    tmpl->InstanceTemplate()->SetInternalFieldCount(
        LockHolder::kInternalFieldCount);
    isolate_data->set_lock_holder_constructor_template(tmpl);
  }
  return tmpl;
}

}  // namespace node::worker::locks

NODE_BINDING_CONTEXT_AWARE_INTERNAL(
    locks, node::worker::locks::CreatePerContextProperties)
NODE_BINDING_PER_ISOLATE_INIT(locks,
                              node::worker::locks::CreatePerIsolateProperties)
NODE_BINDING_EXTERNAL_REFERENCE(locks,
                                node::worker::locks::RegisterExternalReferences)
