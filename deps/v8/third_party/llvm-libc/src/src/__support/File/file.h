//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Platform independent file data structure.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_FILE_FILE_H
#define LLVM_LIBC_SRC___SUPPORT_FILE_FILE_H

#include "hdr/errno_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/stdio_macros.h"
#include "hdr/types/off_t.h"
#include "hdr/types/size_t.h"
#include "hdr/types/wchar_t.h"
#include "hdr/types/wint_t.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/type_traits.h"
#include "src/__support/CPP/utility.h"
#include "src/__support/File/file_io_result.h"
#include "src/__support/File/file_mode.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/threads/mutex.h"
#include "src/__support/wchar/mbstate.h"

namespace LIBC_NAMESPACE_DECL {

namespace internal {

template <typename FileT>
LIBC_INLINE FileIOResult default_write(FileT *, const void *, size_t) {
  return {0, EBADF};
}

template <typename FileT>
LIBC_INLINE FileIOResult default_read(FileT *, void *, size_t) {
  return {0, EBADF};
}

template <typename FileT>
LIBC_INLINE ErrorOr<off_t> default_seek(FileT *, off_t, int) {
  return Error(ESPIPE);
}

template <typename FileT> LIBC_INLINE int default_close(FileT *) { return 0; }

} // namespace internal

template <typename FileT> struct FileOps {
  using WriteFunc = FileIOResult(FileT *, const void *, size_t);
  using ReadFunc = FileIOResult(FileT *, void *, size_t);
  // The SeekFunc is expected to return the current offset of the external
  // file position indicator.
  using SeekFunc = ErrorOr<off_t>(FileT *, off_t, int);
  // Tears down custom backing state without deleting |FileT|.
  using CloseFunc = int(FileT *);
  // Deletes the exact derived dynamic type (nullptr for non-heap streams).
  using DestroyFunc = void(FileT *);

  WriteFunc *write;
  ReadFunc *read;
  SeekFunc *seek;
  CloseFunc *close;
  DestroyFunc *destroy;

  LIBC_INLINE constexpr FileOps(WriteFunc *w, ReadFunc *r, SeekFunc *s,
                                CloseFunc *c, DestroyFunc *d = nullptr)
      : write(w != nullptr ? w : &internal::default_write<FileT>),
        read(r != nullptr ? r : &internal::default_read<FileT>),
        seek(s != nullptr ? s : &internal::default_seek<FileT>),
        close(c != nullptr ? c : &internal::default_close<FileT>), destroy(d) {}
};

template <typename Platform> class CustomFileImpl;

// This is a generic base class template to encapsulate a platform independent
// file data structure. Platform specific specializations provide a static
// Platform policy and optionally subclass FileImpl as suitable for their
// platform.
template <typename Platform> class FileImpl {
public:
  using Ops = FileOps<FileImpl>;

  enum class DispatchKind : uint8_t {
    STATIC = 0,
    CUSTOM = 1,
    DETACHED = 2,
  };

  // Passkey ensuring only CustomFileImpl<Platform> can construct a stream with
  // DispatchKind::CUSTOM, keeping the downcast in platform_*_dynamic sound.
  class CustomTag {
    friend class CustomFileImpl<Platform>;
    LIBC_INLINE explicit constexpr CustomTag() = default;
  };

  static void add_file(FileImpl *f);
  static void remove_file(FileImpl *f);
  static FileImpl *get_first_file();
  static void lock_list();
  static void unlock_list();

  static FileImpl *list_all;
  static Mutex list_lock;

  LIBC_INLINE FileImpl *get_next() const { return next; }

  static constexpr size_t DEFAULT_BUFFER_SIZE = 1024;
  LIBC_INLINE_VAR static constexpr uint32_t MAX_BUFFER_SIZE =
      static_cast<uint32_t>(cpp::numeric_limits<int32_t>::max());

  enum class Orientation : uint8_t { UNORIENTED, BYTE, WIDE };

  // This is a convenience RAII class to lock and unlock file objects.
  class FileLock {
    FileImpl *file;

  public:
    LIBC_INLINE explicit FileLock(FileImpl *f) : file(f) { file->lock(); }

    LIBC_INLINE ~FileLock() { file->unlock(); }

    LIBC_INLINE FileLock(const FileLock &) = delete;
    LIBC_INLINE FileLock(FileLock &&) = delete;
  };

protected:
  // Compact 2-bit encoding of _IOFBF, _IOLBF, and _IONBF, independent of the
  // integer values a host C library assigns to those macros.
  enum class BufMode : uint8_t { FULL, LINE, NONE };

private:
  enum class FileOp : uint8_t { NONE, READ, WRITE, SEEK };

  uint8_t *buf;     // Pointer to the stream buffer for buffered streams
  uint32_t bufsize; // Size of the buffer pointed to by |buf|.

  // Current read or write pointer.
  uint32_t pos;

  // When the buffer is used as a read buffer, read_limit is the upper limit
  // of the index to which the buffer can be read until.
  uint32_t read_limit;

  // For files which are readable, we should be able to support one ungetc
  // operation even if |buf| is nullptr. So, in the constructor of FileImpl, we
  // set |buf| to point to this buffer character. It needs to be at least 4
  // bytes so we can store a widechar.
  uint8_t ungetc_buf[4];

  FileImpl *prev;
  FileImpl *next;

  internal::mbstate mbstate;

  LIBC_NO_UNIQUE_ADDRESS Mutex mutex;

  // Used to handle the File's mode
  FileMode mode;

  // Buffering mode used to buffer the stream.
  BufMode bufmode : 2;

  // Represents the previous operation that was performed.
  FileOp prev_op : 2;
  Orientation orientation : 2;

  // If own_buf is true, the |buf| is owned by the stream and will be
  // free-ed when close method is called on the stream.
  bool own_buf : 1;
  // If own_file is true, the FileImpl object itself is heap-allocated and will
  // be deleted when close() runs. Static streams (stdin/stdout/stderr) set
  // this to false.
  bool own_file : 1;
  bool eof : 1;
  bool err : 1;
  DispatchKind kind : 2;

  // We want this constructor to be constexpr so that global file objects
  // like stdout do not require invocation of the constructor which can
  // potentially lead to static initialization order fiasco. Consequently,
  // we will assume that the |buffer| and |buffer_size| argument are
  // meaningful - that is, |buffer| is nullptr if and only if |buffer_size|
  // is zero. This way, we will not have to employ the semantics of
  // the set_buffer method and allocate a buffer. Usable |buffer_size| is
  // clamped to MAX_BUFFER_SIZE, and |buffer_mode| must be one of _IOFBF,
  // _IOLBF, or _IONBF (asserted when assertions are enabled, falling back to
  // unbuffered otherwise).
  LIBC_INLINE constexpr FileImpl(DispatchKind dispatch_kind, uint8_t *buffer,
                                 size_t buffer_size, int buffer_mode,
                                 bool owned, FileMode mode, bool owned_file)
      : buf(buffer), bufsize(clamp_buffer_size(buffer_size)), pos(0),
        read_limit(0), ungetc_buf{}, prev(nullptr), next(nullptr), mbstate(),
        mutex(/*timed=*/false, /*recursive=*/true,
              /*robust=*/false, /*pshared=*/false),
        mode(mode), bufmode(init_bufmode(buffer_mode)), prev_op(FileOp::NONE),
        orientation(Orientation::UNORIENTED), own_buf(owned),
        own_file(owned_file), eof(false), err(false), kind(dispatch_kind) {
    adjust_buf();
  }

protected:
  LIBC_INLINE constexpr bool write_allowed() const {
    return mode.write_allowed();
  }

  LIBC_INLINE constexpr bool read_allowed() const {
    return mode.read_allowed();
  }

  LIBC_INLINE void reset_stream_state_unlocked(FileMode new_mode) {
    mode = new_mode;
    pos = 0;
    prev_op = FileOp::NONE;
    read_limit = 0;
    eof = false;
    err = false;
    orientation = Orientation::UNORIENTED;
    mbstate = internal::mbstate();
    adjust_buf();
  }

  LIBC_INLINE constexpr bool owns_file() const { return own_file; }
  LIBC_INLINE constexpr uint32_t get_bufsize() const { return bufsize; }

  LIBC_INLINE constexpr BufMode get_bufmode() const { return bufmode; }

  LIBC_INLINE static constexpr cpp::optional<BufMode>
  parse_bufmode(int buffer_mode) {
    switch (buffer_mode) {
    case _IOFBF:
      return BufMode::FULL;
    case _IOLBF:
      return BufMode::LINE;
    case _IONBF:
      return BufMode::NONE;
    default:
      return cpp::nullopt;
    }
  }

  LIBC_INLINE constexpr FileImpl(uint8_t *buffer, size_t buffer_size,
                                 int buffer_mode, bool owned, FileMode mode,
                                 bool owned_file = true)
      : FileImpl(DispatchKind::STATIC, buffer, buffer_size, buffer_mode, owned,
                 mode, owned_file) {}

public:
  // Only callable by CustomFileImpl<Platform> via the private CustomTag
  // passkey.
  LIBC_INLINE constexpr FileImpl(CustomTag, uint8_t *buffer, size_t buffer_size,
                                 int buffer_mode, bool owned, FileMode mode,
                                 bool owned_file = true)
      : FileImpl(DispatchKind::CUSTOM, buffer, buffer_size, buffer_mode, owned,
                 mode, owned_file) {}

  LIBC_INLINE constexpr DispatchKind get_dispatch_kind() const { return kind; }

  // Buffered write of |len| bytes from |data| without the file lock.
  FileIOResult write_unlocked(const void *data, size_t len);

  // Buffered write of |len| bytes from |data| under the file lock.
  LIBC_INLINE FileIOResult write(const void *data, size_t len) {
    FileLock l(this);
    return write_unlocked(data, len);
  }

  // Buffered read of |len| bytes into |data| without the file lock.
  FileIOResult read_unlocked(void *data, size_t len);

  // Buffered read of |len| bytes into |data| under the file lock.
  LIBC_INLINE FileIOResult read(void *data, size_t len) {
    FileLock l(this);
    return read_unlocked(data, len);
  }

  ErrorOr<int> seek_unlocked(off_t offset, int whence);

  LIBC_INLINE ErrorOr<int> seek(off_t offset, int whence) {
    FileLock lock(this);
    return seek_unlocked(offset, whence);
  }

  ErrorOr<off_t> tell_unlocked();

  LIBC_INLINE ErrorOr<off_t> tell() {
    FileLock lock(this);
    return tell_unlocked();
  }

  // An internal representation of the stream's position and parse state.
  struct Position {
    off_t offset;
    internal::mbstate state;
  };

  ErrorOr<Position> get_pos_unlocked();

  LIBC_INLINE ErrorOr<Position> get_pos() {
    FileLock lock(this);
    return get_pos_unlocked();
  }

  ErrorOr<int> set_pos_unlocked(const Position &fpos);

  LIBC_INLINE ErrorOr<int> set_pos(const Position &fpos) {
    FileLock lock(this);
    return set_pos_unlocked(fpos);
  }

  // If buffer has data written to it, flush it out. Does nothing if the
  // buffer is currently being used as a read buffer.
  LIBC_INLINE int flush() {
    FileLock lock(this);
    return flush_unlocked();
  }

  int flush_unlocked();

  // Returns EOF on error and keeps the file unchanged.
  int ungetc_unlocked(int c);

  LIBC_INLINE int ungetc(int c) {
    FileLock lock(this);
    return ungetc_unlocked(c);
  }

  FileIOResult write_unlocked(const wchar_t *ws, size_t len);

  LIBC_INLINE FileIOResult write(const wchar_t *ws, size_t len) {
    FileLock l(this);
    return write_unlocked(ws, len);
  }

  FileIOResult read_unlocked(wchar_t *ws, size_t len);

  LIBC_INLINE FileIOResult read(wchar_t *ws, size_t len) {
    FileLock l(this);
    return read_unlocked(ws, len);
  }

  ErrorOr<wint_t> ungetwc_unlocked(wint_t wc);

  LIBC_INLINE ErrorOr<wint_t> ungetwc(wint_t wc) {
    FileLock lock(this);
    return ungetwc_unlocked(wc);
  }

  // Closes the file stream and frees up all resources owned by it.
  int close();

  // Sets the internal buffer to |buffer| with buffering mode |buffer_mode|.
  // |size| is the size of |buffer|. If |size| is non-zero and |buffer| is
  // nullptr, a buffer owned by this file will be allocated; otherwise |buffer|
  // is caller-owned and its usable size is clamped to MAX_BUFFER_SIZE.
  //
  // Returns 0 on success, EINVAL if |buffer| is non-null with zero |size| or
  // |buffer_mode| is not one of _IOLBF, _IOFBF, or _IONBF, or ENOMEM if an
  // allocation is required and |size| exceeds MAX_BUFFER_SIZE or fails.
  int set_buffer(void *buffer, size_t size, int buffer_mode);

  LIBC_INLINE void lock() { mutex.lock(); }
  LIBC_INLINE void unlock() { mutex.unlock(); }

  LIBC_INLINE bool error_unlocked() const { return err; }

  LIBC_INLINE void set_error_unlocked() { err = true; }

  LIBC_INLINE bool error() {
    FileLock l(this);
    return error_unlocked();
  }

  // TODO: https://github.com/llvm/llvm-project/issues/172302
  // MacOS defines clearerr_unlocked as a macro. While pre-processing, the
  // identifier below is substituted for the definition in the SDK, which leads
  // to compile time errors due to ill-formed statements. This is a workaround
  // for the pre-processor.
#pragma push_macro("clearerr_unlocked")
#undef clearerr_unlocked
  LIBC_INLINE void clearerr_unlocked() { err = false; }
#pragma pop_macro("clearerr_unlocked")

  LIBC_INLINE void clearerr() {
    FileLock l(this);
    clearerr_unlocked();
  }

  LIBC_INLINE bool iseof_unlocked() { return eof; }

  LIBC_INLINE bool iseof() {
    FileLock l(this);
    return iseof_unlocked();
  }

  LIBC_INLINE Orientation get_orientation_unlocked() const {
    return orientation;
  }

  LIBC_INLINE Orientation get_orientation() {
    FileLock l(this);
    return get_orientation_unlocked();
  }

  LIBC_INLINE Orientation try_set_orientation_unlocked(Orientation o) {
    if (orientation == Orientation::UNORIENTED)
      orientation = o;
    return orientation;
  }

  LIBC_INLINE Orientation try_set_orientation(Orientation o) {
    FileLock l(this);
    return try_set_orientation_unlocked(o);
  }

private:
  LIBC_INLINE static FileIOResult platform_write(FileImpl *f, const void *data,
                                                 size_t len) {
    if constexpr (Platform::SUPPORTS_CUSTOM_STREAMS) {
      if (LIBC_UNLIKELY(f->kind == DispatchKind::CUSTOM))
        return CustomFileImpl<Platform>::write_dynamic(f, data, len);
    }
    return Platform::write(f, data, len);
  }

  LIBC_INLINE static FileIOResult platform_read(FileImpl *f, void *data,
                                                size_t len) {
    if constexpr (Platform::SUPPORTS_CUSTOM_STREAMS) {
      if (LIBC_UNLIKELY(f->kind == DispatchKind::CUSTOM))
        return CustomFileImpl<Platform>::read_dynamic(f, data, len);
    }
    return Platform::read(f, data, len);
  }

  LIBC_INLINE static ErrorOr<off_t> platform_seek(FileImpl *f, off_t offset,
                                                  int whence) {
    if constexpr (Platform::SUPPORTS_CUSTOM_STREAMS) {
      if (LIBC_UNLIKELY(f->kind == DispatchKind::CUSTOM))
        return CustomFileImpl<Platform>::seek_dynamic(f, offset, whence);
    }
    return Platform::seek(f, offset, whence);
  }

  LIBC_INLINE static int platform_close(FileImpl *f) {
    if constexpr (Platform::SUPPORTS_CUSTOM_STREAMS) {
      if (LIBC_UNLIKELY(f->kind != DispatchKind::STATIC))
        return CustomFileImpl<Platform>::close_dynamic(f);
    }
    int retval = Platform::close_handle(f);
    if (f->own_file)
      Platform::destroy(f);
    return retval;
  }

  friend class CustomFileImpl<Platform>;

  LIBC_INLINE void set_detached() {
    LIBC_ASSERT(kind == DispatchKind::CUSTOM &&
                "only CUSTOM streams can be detached");
    kind = DispatchKind::DETACHED;
  }

  FileIOResult write_unlocked_impl(const void *data, size_t len);
  FileIOResult read_unlocked_impl(void *data, size_t len);

  FileIOResult write_unlocked_lbf(const uint8_t *data, size_t len);
  FileIOResult write_unlocked_fbf(const uint8_t *data, size_t len);
  FileIOResult write_unlocked_nbf(const uint8_t *data, size_t len);

  FileIOResult read_unlocked_fbf(uint8_t *data, size_t len);
  FileIOResult read_unlocked_nbf(uint8_t *data, size_t len);
  FileIOResult read_from_platform(uint8_t *dst, size_t min_bytes,
                                  size_t max_bytes);
  size_t copy_data_from_buf(uint8_t *data, size_t len);

  LIBC_INLINE static constexpr BufMode init_bufmode(int buffer_mode) {
    cpp::optional<BufMode> parsed = parse_bufmode(buffer_mode);
    LIBC_ASSERT(parsed.has_value() && "invalid buffer mode");
    return parsed.value_or(BufMode::NONE);
  }

  LIBC_INLINE static constexpr bool exceeds_max_buffer_size(size_t size) {
    return size > MAX_BUFFER_SIZE;
  }

  LIBC_INLINE static constexpr uint32_t clamp_buffer_size(size_t size) {
    if (LIBC_UNLIKELY(exceeds_max_buffer_size(size)))
      return MAX_BUFFER_SIZE;
    return static_cast<uint32_t>(size);
  }

  LIBC_INLINE constexpr void adjust_buf() {
    if (read_allowed() && (buf == nullptr || bufsize == 0)) {
      // We should allow atleast one ungetc operation.
      // This might give an impression that a buffer will be used even when
      // the user does not want a buffer. But, that will not be the case.
      // For reading, the buffering does not come into play. For writing, let
      // us take up the three different kinds of buffering separately:
      // 1. If user wants _IOFBF but gives a zero buffer, buffering still
      //    happens in the OS layer until the user flushes. So, from the user's
      //    point of view, this single byte buffer does not affect their
      //    experience.
      // 2. If user wants _IOLBF but gives a zero buffer, the reasoning is
      //    very similar to the _IOFBF case.
      // 3. If user wants _IONBF, then the buffer is ignored for writing.
      // So, all of the above cases, having a single ungetc buffer does not
      // affect the behavior experienced by the user.
      buf = ungetc_buf;
      bufsize = static_cast<uint32_t>(sizeof(ungetc_buf));
      own_buf = false; // We shouldn't call free on |buf| when closing the file.
    }
  }
};

struct FilePlatform;

template <typename Platform>
class CustomFileImpl : public Platform::StreamBase {
  using StreamBase = typename Platform::StreamBase;

public:
  using Ops = typename FileImpl<Platform>::Ops;

private:
  const Ops *ops;
  friend class FileImpl<Platform>;

  LIBC_NOINLINE LIBC_COLD static FileIOResult
  write_dynamic(FileImpl<Platform> *f, const void *data, size_t len);
  LIBC_NOINLINE LIBC_COLD static FileIOResult
  read_dynamic(FileImpl<Platform> *f, void *data, size_t len);
  LIBC_NOINLINE LIBC_COLD static ErrorOr<off_t>
  seek_dynamic(FileImpl<Platform> *f, off_t offset, int whence);
  LIBC_NOINLINE LIBC_COLD static int close_dynamic(FileImpl<Platform> *f);

public:
  template <
      typename... Args,
      cpp::enable_if_t<cpp::is_constructible_v<
                           StreamBase, typename FileImpl<Platform>::CustomTag,
                           uint8_t *, size_t, int, bool, FileMode, Args...>,
                       int> = 0>
  LIBC_INLINE constexpr CustomFileImpl(const Ops *fops, uint8_t *buffer,
                                       size_t buffer_size, int buffer_mode,
                                       bool owned, FileMode mode,
                                       Args &&...base_args)
      : StreamBase(typename FileImpl<Platform>::CustomTag{}, buffer,
                   buffer_size, buffer_mode, owned, mode,
                   cpp::forward<Args>(base_args)...),
        ops(fops) {
    LIBC_ASSERT(fops != nullptr);
  }

  // Tears down custom backing state without deleting |this| and switches
  // dispatch to DETACHED so subsequent I/O uses Platform directly while
  // close() invokes Platform::close_handle() and ops->destroy().
  LIBC_INLINE void detach_for_reopen() {
    LIBC_ASSERT(this->get_dispatch_kind() ==
                FileImpl<Platform>::DispatchKind::CUSTOM);
    (void)ops->close(this);
    this->set_detached();
  }
};

using File = FileImpl<FilePlatform>;

extern template class FileImpl<FilePlatform>;

// The implementation of this function is provided by the platform_file
// library.
ErrorOr<File *> openfile(const char *path, const char *mode);
// Reopens a file stream.
// Note: On failure with a non-null |path|, `reopenfile` closes the underlying
// backing resource and places the stream in an invalid state without
// deallocating the `File` object itself, ensuring static streams like
// stdin/stdout/stderr are preserved.
int reopenfile(File *f, const char *path, const char *mode);
// Expected to be implemented by the platform file, will be called after
// locking.
int reopenfile_unlocked(File *f, const char *path, const char *mode);

// The platform_file library should implement it if it is relevant for that
// platform.
ErrorOr<int> get_fileno(File *f);

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_FILE_FILE_H
