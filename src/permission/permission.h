#ifndef SRC_PERMISSION_PERMISSION_H_
#define SRC_PERMISSION_PERMISSION_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include "debug_utils.h"
#include "node_diagnostics_channel.h"
#include "permission/env_permission.h"
#include "permission/permission_base.h"

#include <array>
#include <span>
#include <string_view>
#include <vector>

namespace node {

class Environment;

namespace fs {
class FSReqBase;
}

namespace permission {

#define THROW_IF_INSUFFICIENT_PERMISSIONS(env, perm, resource, ...)            \
  do {                                                                         \
    node::Environment* env__ = (env);                                          \
    const node::permission::PermissionScope perm__ = (perm);                   \
    const auto resource__ = (resource);                                        \
    if (!env__->permission()->is_granted(env__, perm__, resource__))           \
        [[unlikely]] {                                                         \
      if (!env__->permission()->warning_only()) {                              \
        node::permission::Permission::ThrowAccessDenied(                       \
            env__, perm__, resource__);                                        \
        return __VA_ARGS__;                                                    \
      }                                                                        \
    }                                                                          \
  } while (0)

#define ASYNC_THROW_IF_INSUFFICIENT_PERMISSIONS(                               \
    env, wrap, perm, resource, ...)                                            \
  do {                                                                         \
    node::Environment* env__ = (env);                                          \
    const node::permission::PermissionScope perm__ = (perm);                   \
    const auto resource__ = (resource);                                        \
    if (!env__->permission()->is_granted(env__, perm__, resource__))           \
        [[unlikely]] {                                                         \
      if (!env__->permission()->warning_only()) {                              \
        node::permission::Permission::AsyncThrowAccessDenied(                  \
            env__, (wrap), perm__, resource__);                                \
        return __VA_ARGS__;                                                    \
      }                                                                        \
    }                                                                          \
  } while (0)

#define ERR_ACCESS_DENIED_IF_INSUFFICIENT_PERMISSIONS(                         \
    env, perm, resource, args, ...)                                            \
  do {                                                                         \
    node::Environment* env__ = (env);                                          \
    const node::permission::PermissionScope perm__ = (perm);                   \
    const auto resource__ = (resource);                                        \
    if (!env__->permission()->is_granted(env__, perm__, resource__))           \
        [[unlikely]] {                                                         \
      if (!env__->permission()->warning_only()) {                              \
        Local<Value> err_access;                                               \
        if (node::permission::CreateAccessDeniedError(                         \
                env__, perm__, resource__)                                     \
                .ToLocal(&err_access)) {                                       \
          args.GetReturnValue().Set(err_access);                               \
        } else {                                                               \
          args.GetReturnValue().Set(UV_EACCES);                                \
        }                                                                      \
        return __VA_ARGS__;                                                    \
      }                                                                        \
    }                                                                          \
  } while (0)

#define SET_INSUFFICIENT_PERMISSION_ERROR_CALLBACK(scope)                      \
  void InsufficientPermissionError(std::string_view resource) {                \
    v8::HandleScope handle_scope(env()->isolate());                            \
    v8::Context::Scope context_scope(env()->context());                        \
    v8::Local<v8::Value> arg;                                                  \
    if (!permission::CreateAccessDeniedError(env(), (scope), resource)         \
             .ToLocal(&arg)) {                                                 \
    }                                                                          \
    MakeCallback(env()->oncomplete_string(), 1, &arg);                         \
  }

class Permission {
 public:
  Permission();

  FORCE_INLINE bool is_granted(Environment* env,
                               PermissionScope permission,
                               std::string_view res = "") const {
    if (!enabled_) [[likely]] {
      return true;
    }
    return is_scope_granted(env, permission, res);
  }

  // The check alone, without the diagnostics channel message a denial
  // publishes: for threads other than the one that owns `env`, which
  // report their denials from that thread with PublishDenied(). Only the
  // file system scopes may be checked this way.
  bool is_granted_quiet(Environment* env,
                        PermissionScope permission,
                        std::string_view res = "") const;
  // Publishes the diagnostics channel message for a denied check of `res`
  void PublishDenied(Environment* env,
                     PermissionScope permission,
                     std::string_view res) const;

  FORCE_INLINE bool enabled() const { return enabled_; }

  FORCE_INLINE bool warning_only() const { return warning_only_; }

  static PermissionScope StringToPermission(std::string_view perm);
  static v8::Local<v8::String> PermissionToString(Environment* env,
                                                  PermissionScope perm);
  static void ThrowAccessDenied(Environment* env,
                                PermissionScope perm,
                                std::string_view res);
  static void AsyncThrowAccessDenied(Environment* env,
                                     fs::FSReqBase* req_wrap,
                                     PermissionScope perm,
                                     std::string_view res);

  // CLI Call
  void Apply(Environment* env,
             std::span<const std::string> allow,
             PermissionScope scope);
  // Runtime Call
  void Drop(Environment* env, PermissionScope scope, std::string_view param);
  // Drops, in order, what has been dropped at runtime so far.
  std::span<const DroppedPermission> dropped() const { return dropped_; }
  // Drops what a parent Environment dropped at runtime, so that an
  // Environment inheriting its Permission settings from it (e.g. a Worker)
  // does not get back access the parent has given up.
  void InheritDrops(Environment* env, std::span<const DroppedPermission> drops);
  void EnablePermissions();
  void EnableWarningOnly();

 private:
  COLD_NOINLINE bool is_scope_granted(Environment* env,
                                      PermissionScope permission,
                                      std::string_view res = "") const;

  BaseObjectPtr<diagnostics_channel::Channel> GetOrCreateChannel(
      Environment* env, PermissionScope scope) const;
  // Publishes a denial (or a drop) of `res` to the scope's channel
  void Publish(Environment* env,
               PermissionScope scope,
               std::string_view res,
               bool dropped) const;

  static constexpr size_t kPermissionCount =
      static_cast<size_t>(PermissionScope::kPermissionsCount);

  std::array<std::shared_ptr<PermissionBase>, kPermissionCount> nodes_;
  // Also stored in nodes_, kept here for the file system scope to consult.
  std::shared_ptr<EnvPermission> env_permission_;
  // What has been dropped at runtime, in order. Only accessed from the thread
  // that owns the Environment this Permission belongs to.
  std::vector<DroppedPermission> dropped_;
  bool enabled_;
  bool warning_only_;
  mutable bool publishing_ = false;
  // Weak refs: BindingData (via BaseObjectPtr) is the sole owner of Channels.
  // Using weak refs here avoids keeping Channels alive past Realm teardown.
  mutable std::array<BaseObjectWeakPtr<diagnostics_channel::Channel>,
                     kPermissionCount>
      channels_;
};

v8::MaybeLocal<v8::Value> CreateAccessDeniedError(Environment* env,
                                                  PermissionScope perm,
                                                  std::string_view res);

}  // namespace permission

}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
#endif  // SRC_PERMISSION_PERMISSION_H_
