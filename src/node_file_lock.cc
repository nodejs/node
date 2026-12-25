// Advisory whole-file locks: flock(2) on Unix, LockFileEx() on Windows.
//
// A lock belongs to the open file (the open file description on Unix, the
// file object on Windows), not to the process. Two opens of the same file
// conflict even within one process, and closing an unrelated descriptor for
// the same file does not release the lock. This is why fcntl(F_SETLK) locks
// are not used: they belong to the process, and closing any descriptor for
// the file releases all of them.
//
// tryLock(), lock() and unlock() are plain syscalls. A wait for a contended
// lock runs on its own thread (FileLockWaiter) rather than on the libuv
// threadpool, because a blocked threadpool thread can starve the fs calls the
// current holder needs to make before it releases the lock.

#include "async_wrap-inl.h"
#include "env-inl.h"
#include "handle_wrap.h"
#include "node_errors.h"
#include "node_external_reference.h"
#include "node_file.h"  // NOLINT(build/include_inline)
#include "node_mutex.h"
#include "util-inl.h"
#include "uv.h"

#include <memory>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace node {
namespace fs {

using v8::Context;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Integer;
using v8::Isolate;
using v8::Local;
using v8::Object;
using v8::ObjectTemplate;
using v8::Value;

namespace {

#ifdef _WIN32
using LockHandle = HANDLE;

// LockFileEx() locks are mandatory: a lock over the file's data blocks other
// handles from reading and writing it. Lock one byte far past the end of any
// real file instead, so the lock only conflicts with other locks, as on Unix.
// Locking past the end of a file is allowed. A lock over the whole range, as
// taken by Rust's File::lock(), still covers this byte and conflicts with it.
constexpr DWORD kLockOffsetLow = 0xFFFFFFFE;
constexpr DWORD kLockOffsetHigh = 0x7FFFFFFF;

OVERLAPPED LockRange() {
  OVERLAPPED overlapped = {};
  overlapped.Offset = kLockOffsetLow;
  overlapped.OffsetHigh = kLockOffsetHigh;
  return overlapped;
}
#else
using LockHandle = int;
#endif

int GetLockHandle(int fd, LockHandle* out) {
#ifdef _WIN32
  HANDLE handle = reinterpret_cast<HANDLE>(uv_get_osfhandle(fd));
  if (handle == INVALID_HANDLE_VALUE) return UV_EBADF;
  *out = handle;
#else
  *out = fd;
#endif
  return 0;
}

// The waiting thread locks through a duplicate that refers to the same open
// file. If the caller closes its descriptor while the wait is pending, the
// number can be reused, but the duplicate still refers to the original file.
int DuplicateLockHandle(LockHandle handle, LockHandle* out) {
#ifdef _WIN32
  HANDLE process = GetCurrentProcess();
  if (!DuplicateHandle(
          process, handle, process, out, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
    return uv_translate_sys_error(GetLastError());
  }
  return 0;
#else
  int fd = fcntl(handle, F_DUPFD_CLOEXEC, 0);
  if (fd == -1) return -errno;
  *out = fd;
  return 0;
#endif
}

void CloseLockHandle(LockHandle handle) {
#ifdef _WIN32
  CloseHandle(handle);
#else
  close(handle);
#endif
}

// Returns 0 once the lock is held. Without `wait`, returns UV_EAGAIN if a
// conflicting lock is held through another open file.
//
// Locking a file that is already locked through the same open file replaces
// the lock (converts between shared and exclusive). As with flock(), this is
// not atomic: the old lock is released first.
int AcquireFileLock(LockHandle handle, bool exclusive, bool wait) {
#ifdef _WIN32
  // LockFileEx() locks stack instead of converting. Release the existing lock
  // first so that both platforms behave like flock().
  OVERLAPPED unlock_range = LockRange();
  UnlockFileEx(handle, 0, 1, 0, &unlock_range);

  DWORD flags = 0;
  if (exclusive) flags |= LOCKFILE_EXCLUSIVE_LOCK;
  if (!wait) flags |= LOCKFILE_FAIL_IMMEDIATELY;
  OVERLAPPED range = LockRange();
  if (LockFileEx(handle, flags, 0, 1, 0, &range)) return 0;
  DWORD error = GetLastError();
  if (!wait && error == ERROR_LOCK_VIOLATION) return UV_EAGAIN;
  return uv_translate_sys_error(error);
#elif defined(_AIX) || defined(__PASE__)
  // AIX and IBM i have no flock(). Go falls back to fcntl() locks with
  // per-inode bookkeeping on AIX.
  return UV_ENOTSUP;
#else
  int operation = (exclusive ? LOCK_EX : LOCK_SH) | (wait ? 0 : LOCK_NB);
  int result;
  do {
    result = flock(handle, operation);
  } while (result == -1 && errno == EINTR);
  if (result == 0) return 0;
  if (errno == EWOULDBLOCK) return UV_EAGAIN;
  return -errno;
#endif
}

// Releasing a file that is not locked succeeds.
int ReleaseFileLock(LockHandle handle) {
#ifdef _WIN32
  OVERLAPPED range = LockRange();
  if (UnlockFileEx(handle, 0, 1, 0, &range)) return 0;
  DWORD error = GetLastError();
  if (error == ERROR_NOT_LOCKED) return 0;
  return uv_translate_sys_error(error);
#elif defined(_AIX) || defined(__PASE__)
  return UV_ENOTSUP;
#else
  int result;
  do {
    result = flock(handle, LOCK_UN);
  } while (result == -1 && errno == EINTR);
  return result == 0 ? 0 : -errno;
#endif
}

// State shared between a FileLockWaiter and its thread. `mutex` guards every
// field after `exclusive`.
struct LockWait {
  LockHandle handle;  // Owned by the thread, which closes it when done.
  bool exclusive;

#ifdef _WIN32
  ~LockWait() {
    if (thread != nullptr) CloseHandle(thread);
  }
#endif

  Mutex mutex;
  // Cleared once the FileLockWaiter starts closing. The thread must not
  // signal it after that.
  uv_async_t* async = nullptr;
  // Set when the request is cancelled or the waiter closes. If the thread
  // then acquires the lock, it releases it again.
  bool cancelled = false;
  bool done = false;
  int result = 0;
#ifdef _WIN32
  // The waiting thread, set while it is in AcquireFileLock(), so that a
  // cancel can interrupt the blocked LockFileEx() call.
  HANDLE thread = nullptr;
  bool waiting = false;
#endif
};

// Cancels the wait. `wait->mutex` must be held.
//
// On Windows, CancelSynchronousIo() interrupts the blocked LockFileEx() call,
// which then fails with ERROR_OPERATION_ABORTED. If the thread has not
// entered LockFileEx() yet, there is nothing to interrupt, and the thread
// waits for the lock and releases it again, as on Unix. flock() has no
// equivalent that does not involve signals.
void CancelWait(LockWait* wait) {
  wait->cancelled = true;
#ifdef _WIN32
  if (wait->waiting && !wait->done) CancelSynchronousIo(wait->thread);
#endif
}

class FileLockWaiter final : public HandleWrap {
 public:
  static void CreatePerIsolateProperties(IsolateData* isolate_data,
                                         Local<ObjectTemplate> target);
  static void RegisterExternalReferences(ExternalReferenceRegistry* registry);

  void Close(Local<Value> close_callback = Local<Value>()) override;

  SET_NO_MEMORY_INFO()
  SET_MEMORY_INFO_NAME(FileLockWaiter)
  SET_SELF_SIZE(FileLockWaiter)

 private:
  FileLockWaiter(Environment* env, Local<Object> object);

  static void New(const FunctionCallbackInfo<Value>& args);
  static void Start(const FunctionCallbackInfo<Value>& args);
  static void Cancel(const FunctionCallbackInfo<Value>& args);

  static void ThreadMain(void* arg);
  static void OnAsync(uv_async_t* handle);

  void Detach();

  uv_async_t async_;
  std::shared_ptr<LockWait> wait_;
};

FileLockWaiter::FileLockWaiter(Environment* env, Local<Object> object)
    : HandleWrap(env,
                 object,
                 reinterpret_cast<uv_handle_t*>(&async_),
                 AsyncWrap::PROVIDER_FILELOCKWAITER) {
  CHECK_EQ(0, uv_async_init(env->event_loop(), &async_, OnAsync));
  // An async handle is active from the start. Only keep the event loop alive
  // while a wait is pending.
  uv_unref(reinterpret_cast<uv_handle_t*>(&async_));
}

void FileLockWaiter::New(const FunctionCallbackInfo<Value>& args) {
  CHECK(args.IsConstructCall());
  new FileLockWaiter(Environment::GetCurrent(args), args.This());
}

// waiter.start(fd, exclusive) returns 0, or a negative error code if the wait
// could not start. On success, waiter.oncomplete(status) is called once the
// thread is done.
void FileLockWaiter::Start(const FunctionCallbackInfo<Value>& args) {
  FileLockWaiter* waiter;
  ASSIGN_OR_RETURN_UNWRAP(&waiter, args.This());
  CHECK(!waiter->wait_);
  CHECK(!waiter->IsHandleClosing());
  CHECK(args[0]->IsInt32());
  const int fd = args[0].As<v8::Int32>()->Value();
  const bool exclusive = args[1]->IsTrue();

  LockHandle handle;
  LockHandle duplicate;
  int err = GetLockHandle(fd, &handle);
  if (err == 0) err = DuplicateLockHandle(handle, &duplicate);
  if (err != 0) return args.GetReturnValue().Set(err);

  auto wait = std::make_shared<LockWait>();
  wait->handle = duplicate;
  wait->exclusive = exclusive;
  wait->async = &waiter->async_;

  auto* thread_arg = new std::shared_ptr<LockWait>(wait);
  uv_thread_t thread;
  err = uv_thread_create(&thread, ThreadMain, thread_arg);
  if (err != 0) {
    delete thread_arg;
    CloseLockHandle(duplicate);
    return args.GetReturnValue().Set(err);
  }
  // The thread can stay blocked for as long as another process holds the
  // lock, so nothing ever joins it. It only touches the shared LockWait.
  CHECK_EQ(0, uv_thread_detach(&thread));

  waiter->wait_ = std::move(wait);
  uv_ref(reinterpret_cast<uv_handle_t*>(&waiter->async_));
  args.GetReturnValue().Set(0);
}

// waiter.cancel() makes the thread release the lock if it acquires it.
// Returns true if the thread had already acquired the lock and not yet
// reported it. The lock is then still held, and the caller must release it.
void FileLockWaiter::Cancel(const FunctionCallbackInfo<Value>& args) {
  FileLockWaiter* waiter;
  ASSIGN_OR_RETURN_UNWRAP(&waiter, args.This());
  bool acquired = false;
  if (waiter->wait_) {
    Mutex::ScopedLock lock(waiter->wait_->mutex);
    acquired = waiter->wait_->done && waiter->wait_->result == 0 &&
               !waiter->wait_->cancelled;
    CancelWait(waiter->wait_.get());
  }
  args.GetReturnValue().Set(acquired);
}

void FileLockWaiter::ThreadMain(void* arg) {
  std::unique_ptr<std::shared_ptr<LockWait>> holder(
      static_cast<std::shared_ptr<LockWait>*>(arg));
  LockWait* wait = holder->get();

  bool cancelled;
  {
    Mutex::ScopedLock lock(wait->mutex);
    cancelled = wait->cancelled;
#ifdef _WIN32
    if (!cancelled) {
      HANDLE process = GetCurrentProcess();
      // GetCurrentThread() is a pseudo handle that only means "this thread"
      // to the thread itself. CancelWait() needs a real one.
      if (DuplicateHandle(process,
                          GetCurrentThread(),
                          process,
                          &wait->thread,
                          0,
                          FALSE,
                          DUPLICATE_SAME_ACCESS)) {
        wait->waiting = true;
      } else {
        wait->thread = nullptr;
      }
    }
#endif
  }

  // A wait cancelled before it started doesn't need to take the lock.
  const int result = cancelled
                         ? UV_ECANCELED
                         : AcquireFileLock(wait->handle, wait->exclusive, true);

  Mutex::ScopedLock lock(wait->mutex);
#ifdef _WIN32
  wait->waiting = false;
#endif
  wait->done = true;
  wait->result = result;
  if (result == 0 && wait->cancelled) ReleaseFileLock(wait->handle);
  // On success the lock stays with the open file, which the caller's
  // descriptor still refers to.
  CloseLockHandle(wait->handle);
  if (wait->async != nullptr) uv_async_send(wait->async);
}

void FileLockWaiter::OnAsync(uv_async_t* handle) {
  FileLockWaiter* waiter = ContainerOf(&FileLockWaiter::async_, handle);
  int result;
  {
    Mutex::ScopedLock lock(waiter->wait_->mutex);
    if (!waiter->wait_->done) return;
    result = waiter->wait_->result;
  }

  Environment* env = waiter->env();
  HandleScope handle_scope(env->isolate());
  Context::Scope context_scope(env->context());
  Local<Value> argv[] = {Integer::New(env->isolate(), result)};
  waiter->MakeCallback(env->oncomplete_string(), arraysize(argv), argv);
  waiter->Close();
}

void FileLockWaiter::Detach() {
  if (!wait_) return;
  Mutex::ScopedLock lock(wait_->mutex);
  wait_->async = nullptr;
  CancelWait(wait_.get());
}

// Runs for every close, including the one at Environment cleanup, before
// uv_close(). From then on the thread no longer signals this handle, and it
// releases the lock if it acquires it.
void FileLockWaiter::Close(Local<Value> close_callback) {
  Detach();
  HandleWrap::Close(close_callback);
}

// lock(fd, exclusive): blocks until the lock is held.
void Lock(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  int fd;
  if (!GetValidatedFd(env, args[0]).To(&fd)) return;
  const bool exclusive = args[1]->IsTrue();

  env->PrintSyncTrace();
  LockHandle handle;
  int err = GetLockHandle(fd, &handle);
  if (err == 0) err = AcquireFileLock(handle, exclusive, true);
  if (err != 0) env->ThrowUVException(err, "lock");
}

// tryLock(fd, exclusive): returns false if another open file holds a
// conflicting lock.
void TryLock(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  int fd;
  if (!GetValidatedFd(env, args[0]).To(&fd)) return;
  const bool exclusive = args[1]->IsTrue();

  LockHandle handle;
  int err = GetLockHandle(fd, &handle);
  if (err == 0) err = AcquireFileLock(handle, exclusive, false);
  if (err == UV_EAGAIN) return args.GetReturnValue().Set(false);
  if (err != 0) return env->ThrowUVException(err, "lock");
  args.GetReturnValue().Set(true);
}

// unlock(fd)
void Unlock(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  int fd;
  if (!GetValidatedFd(env, args[0]).To(&fd)) return;

  LockHandle handle;
  int err = GetLockHandle(fd, &handle);
  if (err == 0) err = ReleaseFileLock(handle);
  if (err != 0) env->ThrowUVException(err, "unlock");
}

void FileLockWaiter::CreatePerIsolateProperties(IsolateData* isolate_data,
                                                Local<ObjectTemplate> target) {
  Isolate* isolate = isolate_data->isolate();
  Local<FunctionTemplate> t = NewFunctionTemplate(isolate, New);
  t->InstanceTemplate()->SetInternalFieldCount(kInternalFieldCount);
  t->Inherit(HandleWrap::GetConstructorTemplate(isolate_data));
  SetProtoMethod(isolate, t, "start", Start);
  SetProtoMethod(isolate, t, "cancel", Cancel);
  SetConstructorFunction(isolate, target, "FileLockWaiter", t);
}

void FileLockWaiter::RegisterExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(New);
  registry->Register(Start);
  registry->Register(Cancel);
}

}  // namespace

void CreateFileLockPerIsolateProperties(IsolateData* isolate_data,
                                        Local<ObjectTemplate> target) {
  Isolate* isolate = isolate_data->isolate();
  SetMethod(isolate, target, "lock", Lock);
  SetMethod(isolate, target, "tryLock", TryLock);
  SetMethod(isolate, target, "unlock", Unlock);
  FileLockWaiter::CreatePerIsolateProperties(isolate_data, target);
}

void RegisterFileLockExternalReferences(ExternalReferenceRegistry* registry) {
  registry->Register(Lock);
  registry->Register(TryLock);
  registry->Register(Unlock);
  FileLockWaiter::RegisterExternalReferences(registry);
}

}  // namespace fs
}  // namespace node
