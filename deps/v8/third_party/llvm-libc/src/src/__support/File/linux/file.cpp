//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of the Linux specialization of File.
///
//===----------------------------------------------------------------------===//

#include "src/__support/File/linux/file.h"
#include "src/__support/File/linux/file_flags.h"

#include "hdr/errno_macros.h"
#include "hdr/fcntl_macros.h"
#include "hdr/stdio_macros.h"
#include "hdr/sys_stat_macros.h" // For S_IS*, S_IF*, and S_IR* flags.
#include "hdr/types/off_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/new.h"
#include "src/__support/File/file.h"
#include "src/__support/File/file_impl.h"
#include "src/__support/File/file_io_result.h"
#include "src/__support/File/file_mode.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/close.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/dup3.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/fcntl.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/lseek.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/open.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/read.h"
#include "src/__support/OSUtil/linux/syscall_wrappers/write.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/config.h"

namespace LIBC_NAMESPACE_DECL {

FileIOResult FilePlatform::write(File *f, const void *data, size_t size) {
  auto *lf = static_cast<LinuxFile *>(f);
  auto ret = linux_syscalls::write(lf->get_fd(), data, size);
  if (!ret)
    return {0, ret.error()};
  return static_cast<size_t>(ret.value());
}

FileIOResult FilePlatform::read(File *f, void *buf, size_t size) {
  auto *lf = static_cast<LinuxFile *>(f);
  auto ret = linux_syscalls::read(lf->get_fd(), buf, size);
  if (!ret)
    return {0, ret.error()};
  return static_cast<size_t>(ret.value());
}

ErrorOr<off_t> FilePlatform::seek(File *f, off_t offset, int whence) {
  auto *lf = static_cast<LinuxFile *>(f);
  return linux_syscalls::lseek(lf->get_fd(), offset, whence);
}

int LinuxFile::close_fd() {
  if (fd < 0)
    return EBADF;
  int old_fd = fd;
  fd = -1;
  // Linux closes the file descriptor early in the syscall, so we assume it's
  // always closed after the call. That means callers should also delete the
  // file object on error.
  auto result = linux_syscalls::close(old_fd);
  if (!result)
    return result.error();
  return 0;
}

int FilePlatform::close_handle(File *f) {
  return static_cast<LinuxFile *>(f)->close_fd();
}

void FilePlatform::destroy(File *f) { delete static_cast<LinuxFile *>(f); }

template class FileImpl<FilePlatform>;

static_assert(sizeof(void *) < 8 || sizeof(LinuxFile) == sizeof(File),
              "LinuxFile::fd must pack into FileImpl's 64-bit tail padding");
static_assert(sizeof(CustomFile) ==
                  sizeof(LinuxFile) + sizeof(const File::Ops *),
              "CustomFile must add only a single immutable Ops table pointer");

static int map_c_mode_flags_to_linux_open_flags(const FileMode &file_mode) {
  int open_flags = 0;

  // handle access patterns i.e whether the file should be in
  // only read, write modes or both.
  if (file_mode.is_update())
    open_flags = LinuxFileFlags::READ_AND_WRITE;
  else if (file_mode.is_append() || file_mode.is_write())
    open_flags = LinuxFileFlags::WRITE_ONLY;
  else
    open_flags = LinuxFileFlags::READ_ONLY;

  // handle the behaviour of the file when accessed i.e should the file
  // be appended to or truncate when created.
  if (file_mode.is_append())
    open_flags |= LinuxFileFlags::CREATE_AND_APPEND;
  else if (file_mode.is_write())
    open_flags |= LinuxFileFlags::CREATE_OR_TRUNCATE;

  // Ignore 'x' for read modes: O_EXCL is only meaningful with O_CREAT here.
  if (file_mode.is_exclusive_create() &&
      (file_mode.is_write() || file_mode.is_append()))
    open_flags |= LinuxFileFlags::EXCLUSIVE_CREATE;

  if (file_mode.is_close_on_exec())
    open_flags |= LinuxFileFlags::CLOSE_ON_EXEC;

  return open_flags;
}

ErrorOr<File *> openfile(const char *path, const char *mode) {
  const FileMode file_mode(mode);

  if (!file_mode.is_valid()) {
    return Error(EINVAL);
  }
  int open_flags = map_c_mode_flags_to_linux_open_flags(file_mode);

  ErrorOr<int> fd =
      linux_syscalls::open(path, open_flags, LinuxFileFlags::OPEN_MODE);
  if (!fd.has_value())
    return Error(fd.error());
  const int raw_fd = *fd;

  ErrorOr<LinuxFile *> file = LinuxFile::create_buffered(raw_fd, file_mode);
  if (!file.has_value()) {
    linux_syscalls::close(raw_fd);
    return Error(file.error());
  }
  File::add_file(*file);
  return *file;
}

static ErrorOr<int> set_close_on_exec(int fd) {
  auto flags = linux_syscalls::fcntl(fd, F_GETFD);
  if (!flags.has_value())
    return Error(flags.error());
  return linux_syscalls::fcntl(fd, F_SETFD,
                               reinterpret_cast<void *>(*flags | FD_CLOEXEC));
}

ErrorOr<LinuxFile *> create_file_from_fd(int fd, const char *mode) {
  const FileMode file_mode(mode);

  if (!file_mode.is_valid()) {
    return Error(EINVAL);
  }

  auto result = linux_syscalls::fcntl(fd, F_GETFL);
  if (!result.has_value()) {
    return Error(EBADF);
  }
  const int fd_flags = *result;

  if ((LinuxFileFlags::is_file_descriptor_opened_in_read_only(fd_flags) &&
       file_mode.write_allowed()) ||
      (LinuxFileFlags::is_file_descriptor_opened_in_write_only(fd_flags) &&
       file_mode.read_allowed())) {
    return Error(EINVAL);
  }

  // Allocate before mutating fd flags so ENOMEM leaves the descriptor
  // untouched.
  ErrorOr<LinuxFile *> new_file = LinuxFile::create_buffered(fd, file_mode);
  if (!new_file.has_value())
    return Error(new_file.error());
  LinuxFile *file = *new_file;
  auto destroy_file = [file]() {
    // Detach caller's fd before closing so the owned buffer and File object
    // are freed without closing fd.
    file->set_fd(-1);
    (void)file->close();
  };

  const bool set_append =
      file_mode.is_append() && !LinuxFileFlags::file_has_append_flag(fd_flags);
  if (set_append) {
    auto setfl_res = linux_syscalls::fcntl(
        fd, F_SETFL, reinterpret_cast<void *>(fd_flags | O_APPEND));
    if (!setfl_res.has_value()) {
      destroy_file();
      return Error(setfl_res.error());
    }
  }

  if (file_mode.is_close_on_exec()) {
    auto cloexec_result = set_close_on_exec(fd);
    if (!cloexec_result.has_value()) {
      if (set_append)
        (void)linux_syscalls::fcntl(fd, F_SETFL,
                                    reinterpret_cast<void *>(fd_flags));
      destroy_file();
      return Error(cloexec_result.error());
    }
  }

  File::add_file(file);
  return file;
}

int LinuxFile::reopen_unlocked(const char *path, const char *mode) {
  // POSIX requires flushing the stream first (ignoring flush failures) before
  // inspecting |path| or changing mode.
  flush_unlocked();

  const FileMode file_mode(mode);

  if (path != nullptr) {
    // Tear down CustomFile-specific backing state (such as fmemopen's buffer,
    // fopencookie's cookie, or popen's pipe list registration) and transition
    // to DETACHED so subsequent I/O uses FilePlatform directly while close()
    // still deletes the exact derived type.
    if (get_dispatch_kind() == DispatchKind::CUSTOM)
      static_cast<CustomFile *>(this)->detach_for_reopen();

    auto invalidate = [this]() {
      if (fd >= 0) {
        // POSIX: "Failure to close the file descriptor successfully shall be
        // ignored"
        linux_syscalls::close(fd);
        set_fd(-1);
      }
      reset_stream_state_unlocked(FileMode{});
    };

    const int old_fd = fd;

    if (!file_mode.is_valid()) {
      invalidate();
      return EINVAL;
    }

    int open_flags = map_c_mode_flags_to_linux_open_flags(file_mode);

    // Prevent the temporary descriptor from being inherited across exec.
    if (old_fd >= 0)
      open_flags |= LinuxFileFlags::CLOSE_ON_EXEC;

    ErrorOr<int> new_fd =
        linux_syscalls::open(path, open_flags, LinuxFileFlags::OPEN_MODE);

    // If the new file fails to open, POSIX says we still have to close the old
    // file.
    if (!new_fd.has_value()) {
      invalidate();
      return new_fd.error();
    }

    // Else the new file successfully opened, so we move it into the fd the old
    // file was using if the old fd exists.
    const int opened_fd = *new_fd;
    if (old_fd < 0) {
      set_fd(opened_fd);
    } else if (opened_fd == old_fd) {
      // old_fd was externally closed before freopen and open() reused it.
      // dup3(fd, fd, ...) fails with EINVAL on Linux, so clear FD_CLOEXEC
      // directly when close-on-exec was not requested.
      if (!file_mode.is_close_on_exec()) {
        auto setfd_res = linux_syscalls::fcntl(old_fd, F_SETFD, nullptr);
        if (!setfd_res.has_value()) {
          invalidate();
          return setfd_res.error();
        }
      }
    } else {
      // Preserve close-on-exec atomically when replacing the old descriptor.
      const int dup_flags =
          file_mode.is_close_on_exec() ? LinuxFileFlags::CLOSE_ON_EXEC : 0;
      auto dup_result = linux_syscalls::dup3(opened_fd, old_fd, dup_flags);
      auto close_result = linux_syscalls::close(opened_fd);
      if (!dup_result.has_value() || !close_result.has_value()) {
        invalidate();
        return !dup_result.has_value() ? dup_result.error()
                                       : close_result.error();
      }
    }
  } else {
    if (!file_mode.is_valid())
      return EINVAL;

    if (fd < 0)
      return EBADF;

    auto result = linux_syscalls::fcntl(fd, F_GETFL);
    if (!result.has_value())
      return EBADF;
    const int fd_flags = *result;

    if ((LinuxFileFlags::is_file_descriptor_opened_in_read_only(fd_flags) &&
         file_mode.write_allowed()) ||
        (LinuxFileFlags::is_file_descriptor_opened_in_write_only(fd_flags) &&
         file_mode.read_allowed())) {
      return EBADF;
    }

    const bool has_append_flag = LinuxFileFlags::file_has_append_flag(fd_flags);
    if (file_mode.is_append() != has_append_flag) {
      const int new_flags = file_mode.is_append() ? (fd_flags | O_APPEND)
                                                  : (fd_flags & ~O_APPEND);
      auto setfl_res = linux_syscalls::fcntl(
          fd, F_SETFL, reinterpret_cast<void *>(new_flags));
      if (!setfl_res.has_value())
        return setfl_res.error();
    }
  }

  reset_stream_state_unlocked(file_mode);
  return 0;
}

ErrorOr<int> get_fileno(File *f) {
  auto *lf = static_cast<LinuxFile *>(f);
  int fd = lf->get_fd();
  // Non-fd streams (MemoryFile, CookieFile) initialize fd to -1, and freopen
  // can also fail and leave a LinuxFile with fd == -1.
  if (fd < 0)
    return Error(EBADF);
  return fd;
}

int reopenfile(File *f, const char *path, const char *mode) {
  File::FileLock lock(f);
  return reopenfile_unlocked(f, path, mode);
}

int reopenfile_unlocked(File *f, const char *path, const char *mode) {
  auto *lf = static_cast<LinuxFile *>(f);
  return lf->reopen_unlocked(path, mode);
}

} // namespace LIBC_NAMESPACE_DECL
