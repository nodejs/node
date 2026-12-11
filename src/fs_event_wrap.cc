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

#include "async_wrap-inl.h"
#include "env-inl.h"
#include "handle_wrap.h"
#include "node.h"
#include "node_external_reference.h"
#include "path.h"
#include "permission/permission.h"
#include "string_bytes.h"

#include <string>

namespace node {

using v8::Context;
using v8::DontDelete;
using v8::DontEnum;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Integer;
using v8::Isolate;
using v8::Local;
using v8::MaybeLocal;
using v8::Object;
using v8::PropertyAttribute;
using v8::ReadOnly;
using v8::Signature;
using v8::String;
using v8::TryCatch;
using v8::Value;

namespace {

class FSEventWrap: public HandleWrap {
 public:
  static void Initialize(Local<Object> target,
                         Local<Value> unused,
                         Local<Context> context,
                         void* priv);
  static void RegisterExternalReferences(ExternalReferenceRegistry* registry);
  static void New(const FunctionCallbackInfo<Value>& args);
  static void Start(const FunctionCallbackInfo<Value>& args);
  static void GetInitialized(const FunctionCallbackInfo<Value>& args);

  SET_NO_MEMORY_INFO()
  SET_MEMORY_INFO_NAME(FSEventWrap)
  SET_SELF_SIZE(FSEventWrap)

 private:
  static const encoding kDefaultEncoding = UTF8;

  FSEventWrap(Environment* env, Local<Object> object);
  ~FSEventWrap() override = default;

  static void OnEvent(uv_fs_event_t* handle, const char* filename, int events,
    int status);

  uv_fs_event_t handle_;
  enum encoding encoding_ = kDefaultEncoding;
  // Whether the watched path is a directory. The names reported for a watched
  // file are the file itself, so they are not checked as descendants.
  bool watched_is_dir_ = true;
  // The path that read permission was checked on, and that the reported
  // entries are checked against. It is the canonical path, the user's spelling
  // when only case differs on Windows, or a macOS system symbolic link
  // (see SystemAliasForm()).
  std::string check_path_;
};


FSEventWrap::FSEventWrap(Environment* env, Local<Object> object)
    : HandleWrap(env,
                 object,
                 reinterpret_cast<uv_handle_t*>(&handle_),
                 AsyncWrap::PROVIDER_FSEVENTWRAP) {
  MarkAsUninitialized();
}


void FSEventWrap::GetInitialized(const FunctionCallbackInfo<Value>& args) {
  FSEventWrap* wrap = Unwrap<FSEventWrap>(args.This());
  CHECK_NOT_NULL(wrap);
  args.GetReturnValue().Set(!wrap->IsHandleClosing());
}

void FSEventWrap::Initialize(Local<Object> target,
                             Local<Value> unused,
                             Local<Context> context,
                             void* priv) {
  Environment* env = Environment::GetCurrent(context);
  Isolate* isolate = env->isolate();

  Local<FunctionTemplate> t = NewFunctionTemplate(isolate, New);
  t->InstanceTemplate()->SetInternalFieldCount(
      FSEventWrap::kInternalFieldCount);

  t->Inherit(HandleWrap::GetConstructorTemplate(env));
  SetProtoMethod(isolate, t, "start", Start);

  Local<FunctionTemplate> get_initialized_templ =
      FunctionTemplate::New(env->isolate(),
                            GetInitialized,
                            Local<Value>(),
                            Signature::New(env->isolate(), t));

  t->PrototypeTemplate()->SetAccessorProperty(
      FIXED_ONE_BYTE_STRING(env->isolate(), "initialized"),
      get_initialized_templ,
      Local<FunctionTemplate>(),
      static_cast<PropertyAttribute>(ReadOnly | DontDelete | DontEnum));

  SetConstructorFunction(context, target, "FSEvent", t);
}

void FSEventWrap::RegisterExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(New);
  registry->Register(Start);
  registry->Register(GetInitialized);
}

void FSEventWrap::New(const FunctionCallbackInfo<Value>& args) {
  CHECK(args.IsConstructCall());
  Environment* env = Environment::GetCurrent(args);
  new FSEventWrap(env, args.This());
}

namespace {

// Returns the canonical absolute form of `path`, or just its absolute form if
// it cannot be resolved.
std::string ResolveWatchedPath(Environment* env, const char* path) {
  uv_fs_t req;
  int err = uv_fs_realpath(nullptr, &req, path, nullptr);
  std::string resolved;
  if (err == 0 && req.ptr != nullptr) {
    resolved = static_cast<const char*>(req.ptr);
  }
  uv_fs_req_cleanup(&req);
  if (!resolved.empty()) return resolved;
  return node::PathResolve(env, {std::string_view(path)});
}

#ifdef __APPLE__
// On macOS, `/var`, `/tmp` and `/etc` are symbolic links to directories below
// `/private`. If `canonical` is below one of those directories, return the
// same path spelled with the link, which is the form a user normally grants.
// The link must really resolve to that directory. Any other symbolic link is
// not considered.
std::string SystemAliasForm(const std::string& canonical) {
  static constexpr std::pair<const char*, const char*> kAliases[] = {
      {"/var", "/private/var"},
      {"/tmp", "/private/tmp"},
      {"/etc", "/private/etc"},
  };
  for (const auto& [alias, target] : kAliases) {
    const std::string_view dir(target);
    if (canonical.compare(0, dir.size(), dir) != 0) continue;
    if (canonical.size() != dir.size() && canonical[dir.size()] != '/') {
      continue;
    }
    uv_fs_t req;
    bool matches = uv_fs_realpath(nullptr, &req, alias, nullptr) == 0 &&
                   req.ptr != nullptr &&
                   std::string_view(static_cast<const char*>(req.ptr)) == dir;
    uv_fs_req_cleanup(&req);
    if (matches) return alias + canonical.substr(dir.size());
  }
  return std::string();
}
#endif

bool IsDirectory(const std::string& path) {
  uv_fs_t req;
  int err = uv_fs_stat(nullptr, &req, path.c_str(), nullptr);
  // If the path cannot be inspected, assume a directory so that the names of
  // the reported entries are still checked.
  bool is_dir = err != 0 || (static_cast<const uv_stat_t*>(req.ptr)->st_mode &
                             S_IFMT) == S_IFDIR;
  uv_fs_req_cleanup(&req);
  return is_dir;
}

}  // namespace

// wrap.start(filename, persistent, recursive, encoding)
void FSEventWrap::Start(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);

  FSEventWrap* wrap = Unwrap<FSEventWrap>(args.This());
  CHECK_NOT_NULL(wrap);
  CHECK(wrap->IsHandleClosing());  // Check that Start() has not been called.

  const int argc = args.Length();
  CHECK_GE(argc, 4);

  BufferValue path(env->isolate(), args[0]);
  CHECK_NOT_NULL(*path);
  THROW_IF_INSUFFICIENT_PERMISSIONS(
      env, permission::PermissionScope::kFileSystemRead, *path);
  // Resolve the path once so a relative path or a symbolic link that changes
  // after this point has no effect on the permission check or reported events.
  std::string resolved = ResolveWatchedPath(env, *path);
  std::string watch_path = resolved;
#ifdef _WIN32
  // uv_fs_realpath() normalizes case, including the drive letter. When only
  // case differs, use the user's spelling for permissions and the original
  // namespaced path for libuv. StringEqualNoCase folds ASCII only; non-ASCII
  // differences retain the canonical path. In a case-sensitive NTFS directory,
  // a junction FOO may point to a distinct foo. This case-only match follows
  // the link; a case-insensitive lookup is outside this scope.
  std::string lexical = *path;
  FromNamespacedPath(&lexical);
  lexical = node::PathResolve(env, {lexical});
  // Drive letters are case-insensitive even when the path follows a junction.
  // Keep the caller's drive case for permission and reported-entry checks.
  if (IsWindowsDriveLetter(lexical) && IsWindowsDriveLetter(resolved) &&
      ToLower(lexical[0]) == ToLower(resolved[0])) {
    resolved[0] = lexical[0];
  }
  if (StringEqualNoCase(lexical.c_str(), resolved.c_str())) {
    resolved = std::move(lexical);
    watch_path = *path;
  }
#endif

  std::string check_path = resolved;
  if (env->permission()->enabled() &&
      !env->permission()->is_granted(
          env, permission::PermissionScope::kFileSystemRead, resolved)) {
#ifdef __APPLE__
    std::string alias = SystemAliasForm(resolved);
    if (!alias.empty() &&
        env->permission()->is_granted(
            env, permission::PermissionScope::kFileSystemRead, alias)) {
      check_path = std::move(alias);
    }
#endif
    if (check_path == resolved) {
      THROW_IF_INSUFFICIENT_PERMISSIONS(
          env, permission::PermissionScope::kFileSystemRead, resolved);
    }
  }
  wrap->check_path_ = check_path;
  wrap->watched_is_dir_ = IsDirectory(resolved);

  unsigned int flags = 0;
  if (args[2]->IsTrue())
    flags |= UV_FS_EVENT_RECURSIVE;

  wrap->encoding_ = ParseEncoding(env->isolate(), args[3], kDefaultEncoding);

  int err = uv_fs_event_init(wrap->env()->event_loop(), &wrap->handle_);
  if (err != 0) {
    return args.GetReturnValue().Set(err);
  }

  err = uv_fs_event_start(&wrap->handle_, OnEvent, watch_path.c_str(), flags);
  wrap->MarkAsInitialized();

  if (err != 0) {
    FSEventWrap::Close(args);
    return args.GetReturnValue().Set(err);
  }

  // Check for persistent argument
  if (!args[1]->IsTrue()) {
    uv_unref(reinterpret_cast<uv_handle_t*>(&wrap->handle_));
  }

  args.GetReturnValue().Set(err);
}


void FSEventWrap::OnEvent(uv_fs_event_t* handle, const char* filename,
    int events, int status) {
  FSEventWrap* wrap = static_cast<FSEventWrap*>(handle->data);
  Environment* env = wrap->env();

  HandleScope handle_scope(env->isolate());
  Context::Scope context_scope(env->context());

  CHECK_EQ(wrap->persistent().IsEmpty(), false);

  // We're in a bind here. libuv can set both UV_RENAME and UV_CHANGE but
  // the Node API only lets us pass a single event to JS land.
  //
  // The obvious solution is to run the callback twice, once for each event.
  // However, since the second event is not allowed to fire if the handle is
  // closed after the first event, and since there is no good way to detect
  // closed handles, that option is out.
  //
  // For now, ignore the UV_CHANGE event if UV_RENAME is also set. Make the
  // assumption that a rename implicitly means an attribute change. Not too
  // unreasonable, right? Still, we should revisit this before v1.0.
  Local<String> event_string;
  if (status) {
    event_string = String::Empty(env->isolate());
  } else if (events & UV_RENAME) {
    event_string = env->rename_string();
  } else if (events & UV_CHANGE) {
    event_string = env->change_string();
  } else {
    UNREACHABLE("bad fs events flag");
  }

  Local<Value> argv[] = {
    Integer::New(env->isolate(), status),
    event_string,
    Null(env->isolate())
  };

  // When the permission model is enabled, a recursive watch can report
  // descendants that fall outside the granted read scope (for example a nested
  // path under an exact, non-wildcard grant). Do not leak those names; report
  // the event without a filename instead.
  if (filename != nullptr && wrap->watched_is_dir_ &&
      env->permission()->enabled()) {
    std::string full_path = wrap->check_path_;
    if (full_path.empty() || full_path.back() != kPathSeparator) {
      full_path += kPathSeparator;
    }
    full_path += filename;
    if (!env->permission()->is_granted(
            env, permission::PermissionScope::kFileSystemRead, full_path)) {
      filename = nullptr;
    }
  }

  if (filename != nullptr) {
    // TODO(@jasnell): Historically, this code has failed to correctly
    // propagate any error returned by the StringBytes::Encode method,
    // and would instead just crash the process. That behavior is preserved
    // here but should be looked at. Preferably errors would be handled
    // correctly here.
    TryCatch try_catch(env->isolate());
    MaybeLocal<Value> fn =
        StringBytes::Encode(env->isolate(), filename, wrap->encoding_);
    if (fn.IsEmpty()) {
      argv[0] = Integer::New(env->isolate(), UV_EINVAL);
      argv[2] = StringBytes::Encode(
                    env->isolate(), filename, strlen(filename), BUFFER)
                    .ToLocalChecked();
    } else {
      argv[2] = fn.ToLocalChecked();
    }
  }

  wrap->MakeCallback(env->onchange_string(), arraysize(argv), argv);
}

}  // anonymous namespace
}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(fs_event_wrap,
                                    node::FSEventWrap::Initialize)
NODE_BINDING_EXTERNAL_REFERENCE(fs_event_wrap,
                                node::FSEventWrap::RegisterExternalReferences)
