//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Out-of-line method definitions for FileImpl<Platform>.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_FILE_FILE_IMPL_H
#define LLVM_LIBC_SRC___SUPPORT_FILE_FILE_IMPL_H

#include "hdr/errno_macros.h"
#include "hdr/func/realloc.h"
#include "hdr/stdint_proxy.h"
#include "hdr/stdio_macros.h"
#include "hdr/types/char32_t.h"
#include "hdr/types/char8_t.h"
#include "hdr/types/off_t.h"
#include "hdr/types/size_t.h"
#include "hdr/types/wchar_t.h"
#include "hdr/types/wint_t.h"
#include "hdr/wchar_macros.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/new.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/span.h"
#include "src/__support/File/file.h"
#include "src/__support/File/file_io_result.h"
#include "src/__support/File/file_mode.h"
#include "src/__support/alloc-checker.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/threads/mutex.h"
#include "src/__support/wchar/character_converter.h"
#include "src/__support/wchar/mbstate.h"
#include "src/__support/wchar/wcrtomb.h"
#include "src/string/memory_utils/inline_memcpy.h"

namespace LIBC_NAMESPACE_DECL {

template <typename Platform>
FileImpl<Platform> *FileImpl<Platform>::list_all = nullptr;

template <typename Platform>
Mutex FileImpl<Platform>::list_lock(/*timed=*/false,
                                    /*recursive=*/false,
                                    /*robust=*/false,
                                    /*pshared=*/false);

// Adds a file to the global list of all open files.
template <typename Platform> void FileImpl<Platform>::add_file(FileImpl *f) {
  list_lock.lock();
  f->next = list_all;
  f->prev = nullptr;
  if (list_all != nullptr)
    list_all->prev = f;
  list_all = f;
  list_lock.unlock();
}

// Removes a file from the global list of all open files.
template <typename Platform> void FileImpl<Platform>::remove_file(FileImpl *f) {
  list_lock.lock();
  if (f->prev != nullptr)
    f->prev->next = f->next;
  if (f->next != nullptr)
    f->next->prev = f->prev;
  if (list_all == f)
    list_all = f->next;
  f->prev = nullptr;
  f->next = nullptr;
  list_lock.unlock();
}

template <typename Platform>
FileImpl<Platform> *FileImpl<Platform>::get_first_file() {
  return list_all;
}

template <typename Platform> void FileImpl<Platform>::lock_list() {
  list_lock.lock();
}

template <typename Platform> void FileImpl<Platform>::unlock_list() {
  list_lock.unlock();
}

template <typename Platform>
FileIOResult CustomFileImpl<Platform>::write_dynamic(FileImpl<Platform> *f,
                                                     const void *data,
                                                     size_t len) {
  return static_cast<CustomFileImpl<Platform> *>(f)->ops->write(f, data, len);
}

template <typename Platform>
FileIOResult CustomFileImpl<Platform>::read_dynamic(FileImpl<Platform> *f,
                                                    void *data, size_t len) {
  return static_cast<CustomFileImpl<Platform> *>(f)->ops->read(f, data, len);
}

template <typename Platform>
ErrorOr<off_t> CustomFileImpl<Platform>::seek_dynamic(FileImpl<Platform> *f,
                                                      off_t offset,
                                                      int whence) {
  return static_cast<CustomFileImpl<Platform> *>(f)->ops->seek(f, offset,
                                                               whence);
}

template <typename Platform>
int CustomFileImpl<Platform>::close_dynamic(FileImpl<Platform> *f) {
  auto *cf = static_cast<CustomFileImpl<Platform> *>(f);
  int retval =
      cf->get_dispatch_kind() == FileImpl<Platform>::DispatchKind::CUSTOM
          ? cf->ops->close(f)
          : Platform::close_handle(f);
  if (cf->owns_file() && cf->ops->destroy != nullptr)
    cf->ops->destroy(f);
  return retval;
}

template <typename Platform>
FileIOResult FileImpl<Platform>::write_unlocked(const void *data, size_t len) {
  switch (orientation) {
  case Orientation::WIDE:
    err = true;
    return {0, EINVAL};
  case Orientation::UNORIENTED:
    orientation = Orientation::BYTE;
    break;
  case Orientation::BYTE:
    break;
  }
  return write_unlocked_impl(data, len);
}

template <typename Platform>
FileIOResult FileImpl<Platform>::write_unlocked_impl(const void *data,
                                                     size_t len) {
  if (!write_allowed()) {
    err = true;
    return {0, EBADF};
  }

  if (prev_op != FileOp::WRITE) {
    pos = 0;
    read_limit = 0;
    prev_op = FileOp::WRITE;
  }

  const auto *bytes = static_cast<const uint8_t *>(data);
  switch (bufmode) {
  case BufMode::NONE:
    return write_unlocked_nbf(bytes, len);
  case BufMode::FULL:
    return write_unlocked_fbf(bytes, len);
  case BufMode::LINE:
    return write_unlocked_lbf(bytes, len);
  }
  __builtin_unreachable();
}

template <typename Platform>
FileIOResult FileImpl<Platform>::write_unlocked_nbf(const uint8_t *data,
                                                    size_t len) {
  if (pos > 0) { // If the buffer is not empty
    // Flush the buffer
    const size_t write_size = pos;
    FileIOResult write_result = platform_write(this, buf, write_size);
    pos = 0; // Buffer is now empty so reset pos to the beginning.
    // If an error occurred or fewer bytes were written than expected,
    // stop before writing data.
    if (write_result.has_error() || write_result.value < write_size) {
      err = true;
      // No bytes from data were written, so return 0.
      return {0, write_result.error};
    }
  }

  FileIOResult write_result = platform_write(this, data, len);
  if (write_result.has_error() || write_result.value < len)
    err = true;
  return write_result;
}

template <typename Platform>
FileIOResult FileImpl<Platform>::write_unlocked_fbf(const uint8_t *data,
                                                    size_t len) {
  const size_t init_pos = pos;
  const size_t bufspace = bufsize - pos;

  // If data is too large to be buffered at all, then just write it unbuffered.
  if (len > bufspace && len - bufspace > bufsize)
    return write_unlocked_nbf(data, len);

  // we split |data| (conceptually) using the split point. Then we handle the
  // two pieces separately.
  const size_t split_point = len < bufspace ? len : bufspace;

  // The primary piece is the piece of |data| we want to write to the buffer
  // before flushing. It will always fit into the buffer, since the split point
  // is defined as being min(len, bufspace), and it will always exist if len is
  // non-zero.
  cpp::span<const uint8_t> primary(data, split_point);

  // The second piece is the remainder of |data|. It is written to the buffer if
  // it fits, or written directly to the output if it doesn't. If the primary
  // piece fits entirely in the buffer, the remainder may be nothing.
  cpp::span<const uint8_t> remainder(
      static_cast<const uint8_t *>(data) + split_point, len - split_point);

  cpp::span<uint8_t> bufref(static_cast<uint8_t *>(buf), bufsize);

  // Copy the first piece into the buffer.
  inline_memcpy(bufref.data() + pos, primary.data(), primary.size());
  pos += static_cast<uint32_t>(primary.size());

  // If there is no remainder, we can return early, since the first piece has
  // fit completely into the buffer.
  if (remainder.size() == 0)
    return len;

  // We need to flush the buffer now, since there is still data and the buffer
  // is full.
  const size_t write_size = pos;

  FileIOResult buf_result = platform_write(this, buf, write_size);
  size_t bytes_written = buf_result.value;

  pos = 0; // Buffer is now empty so reset pos to the beginning.
  // If less bytes were written than expected, then an error occurred. Return
  // the number of bytes that have been written from |data|.
  if (buf_result.has_error() || bytes_written < write_size) {
    err = true;
    return {bytes_written <= init_pos ? 0 : bytes_written - init_pos,
            buf_result.error};
  }

  // The second piece is handled basically the same as the first, although we
  // know that if the second piece has data in it then the buffer has been
  // flushed, meaning that pos is always 0.
  if (remainder.size() < bufsize) {
    inline_memcpy(bufref.data(), remainder.data(), remainder.size());
    pos = static_cast<uint32_t>(remainder.size());
  } else {
    FileIOResult result =
        platform_write(this, remainder.data(), remainder.size());
    bytes_written = result.value;

    // If less bytes were written than expected, then an error occurred. Return
    // the number of bytes that have been written from |data|.
    if (result.has_error() || bytes_written < remainder.size()) {
      err = true;
      return {primary.size() + bytes_written, result.error};
    }
  }

  return len;
}

template <typename Platform>
FileIOResult FileImpl<Platform>::write_unlocked_lbf(const uint8_t *data,
                                                    size_t len) {
  constexpr uint8_t NEWLINE_CHAR = '\n';
  size_t last_newline = len;
  for (size_t i = len; i >= 1; --i) {
    if (data[i - 1] == NEWLINE_CHAR) {
      last_newline = i - 1;
      break;
    }
  }

  // If there is no newline, treat this as fully buffered.
  if (last_newline == len) {
    return write_unlocked_fbf(data, len);
  }

  // we split |data| (conceptually) using the split point. Then we handle the
  // two pieces separately.
  const size_t split_point = last_newline + 1;

  // The primary piece is everything in |data| up to the newline. It's written
  // unbuffered to the output.
  cpp::span<const uint8_t> primary(data, split_point);

  // The second piece is the remainder of |data|. It is written fully buffered,
  // meaning it may stay in the buffer if it fits.
  cpp::span<const uint8_t> remainder(
      static_cast<const uint8_t *>(data) + split_point, len - split_point);

  FileIOResult primary_result =
      write_unlocked_nbf(primary.data(), primary.size());
  if (primary_result.has_error() || primary_result.value < primary.size()) {
    err = true;
    return primary_result;
  }
  size_t written = primary_result.value;

  FileIOResult remainder_result =
      write_unlocked_fbf(remainder.data(), remainder.size());
  written += remainder_result.value;
  if (remainder_result.has_error() || written < len) {
    err = true;
    return {written, remainder_result.error};
  }

  return len;
}

template <typename Platform>
FileIOResult FileImpl<Platform>::read_unlocked(void *data, size_t len) {
  switch (orientation) {
  case Orientation::WIDE:
    err = true;
    return {0, EINVAL};
  case Orientation::UNORIENTED:
    orientation = Orientation::BYTE;
    break;
  case Orientation::BYTE:
    break;
  }
  return read_unlocked_impl(data, len);
}

template <typename Platform>
FileIOResult FileImpl<Platform>::read_unlocked_impl(void *data, size_t len) {
  if (!read_allowed()) {
    err = true;
    return {0, EBADF};
  }

  if (prev_op != FileOp::READ) {
    if (prev_op == FileOp::WRITE && pos > 0) {
      int flush_err = flush_unlocked();
      if (flush_err != 0)
        return {0, flush_err};
    }
    pos = 0;
    read_limit = 0;
    prev_op = FileOp::READ;
  }

  auto *bytes = static_cast<uint8_t *>(data);
  switch (bufmode) {
  case BufMode::NONE:
    return read_unlocked_nbf(bytes, len);
  case BufMode::FULL:
  case BufMode::LINE:
    // There is no line buffered mode for read. Use fully buffered instead.
    return read_unlocked_fbf(bytes, len);
  }
  __builtin_unreachable();
}

template <typename Platform>
size_t FileImpl<Platform>::copy_data_from_buf(uint8_t *data, size_t len) {
  cpp::span<uint8_t> bufref(static_cast<uint8_t *>(buf), bufsize);
  cpp::span<uint8_t> dataref(static_cast<uint8_t *>(data), len);

  // Because read_limit is always greater than equal to pos,
  // available_data is never a wrapped around value.
  size_t available_data = read_limit - pos;
  if (len <= available_data) {
    inline_memcpy(dataref.data(), bufref.data() + pos, len);
    pos += static_cast<uint32_t>(len);
    return len;
  }

  // Copy all of the available data.
  inline_memcpy(dataref.data(), bufref.data() + pos, available_data);
  read_limit = pos = 0; // Reset the pointers.

  return available_data;
}

template <typename Platform>
FileIOResult FileImpl<Platform>::read_from_platform(uint8_t *dst,
                                                    size_t min_bytes,
                                                    size_t max_bytes) {
  LIBC_ASSERT(min_bytes <= max_bytes);
  size_t total_read = 0;
  cpp::span<uint8_t> dstref(dst, max_bytes);
  while (total_read < min_bytes) {
    FileIOResult result = platform_read(this, dstref.data(), dstref.size());
    size_t fetched_size = result.value;
    LIBC_ASSERT(fetched_size <= dstref.size());
    total_read += fetched_size;
    if (result.has_error() || fetched_size == 0) {
      if (result.has_error())
        err = true;
      else
        eof = true;
      return {total_read, result.error};
    }
    dstref = dstref.subspan(fetched_size);
  }
  return total_read;
}

template <typename Platform>
FileIOResult FileImpl<Platform>::read_unlocked_fbf(uint8_t *data, size_t len) {
  // Read data from the buffer first.
  size_t available_data = copy_data_from_buf(data, len);
  if (available_data == len)
    return available_data;

  // Update the dataref to reflect that fact that we have already
  // copied |available_data| into |data|.
  size_t to_fetch = len - available_data;
  cpp::span<uint8_t> dataref(data + available_data, to_fetch);

  if (to_fetch > bufsize) {
    FileIOResult result =
        read_from_platform(dataref.data(), to_fetch, to_fetch);
    return {available_data + result.value, result.error};
  }

  // Fetch and buffer another buffer worth of data.
  FileIOResult result = read_from_platform(buf, to_fetch, bufsize);
  read_limit = static_cast<uint32_t>(result.value);
  pos = 0;
  available_data += copy_data_from_buf(dataref.data(), to_fetch);
  return {available_data, result.error};
}

template <typename Platform>
FileIOResult FileImpl<Platform>::read_unlocked_nbf(uint8_t *data, size_t len) {
  // Check whether there is a character in the ungetc buffer.
  size_t available_data = copy_data_from_buf(data, len);
  if (available_data == len)
    return available_data;

  // Directly copy the data into |data|.
  size_t to_fetch = len - available_data;
  FileIOResult result =
      read_from_platform(data + available_data, to_fetch, to_fetch);
  return {available_data + result.value, result.error};
}

template <typename Platform> int FileImpl<Platform>::ungetc_unlocked(int c) {
  // Cannot push back EOF, on a non-readable file, or after a write.
  if (c == EOF || !read_allowed() || (prev_op == FileOp::WRITE))
    return EOF;

  switch (orientation) {
  case Orientation::WIDE:
    err = true;
    return EOF;
  case Orientation::UNORIENTED:
    orientation = Orientation::BYTE;
    break;
  case Orientation::BYTE:
    break;
  }

  cpp::span<uint8_t> bufref(static_cast<uint8_t *>(buf), bufsize);
  if (read_limit == 0) {
    // When |read_limit| is zero (newly opened, after seek, or emptied read
    // buffer), write |c| at the start of the buffer and bump |read_limit|
    // while keeping |pos| at zero.
    bufref[0] = static_cast<unsigned char>(c);
    ++read_limit;
  } else {
    // If |read_limit| is non-zero, there is unread data in the buffer from a
    // previous read. Decrement |pos| and store |c| there; fail if no room
    // remains before |pos|.
    if (pos == 0)
      return EOF;
    --pos;
    bufref[pos] = static_cast<unsigned char>(c);
  }

  prev_op = FileOp::READ;
  eof = false; // There is at least one character that can be read now.
  err = false; // This operation was a success.
  return c;
}

template <typename Platform>
ErrorOr<int> FileImpl<Platform>::seek_unlocked(off_t offset, int whence) {
  if (prev_op == FileOp::WRITE && pos > 0) {
    FileIOResult buf_result = platform_write(this, buf, pos);
    if (buf_result.has_error() || buf_result.value < pos) {
      err = true;
      return Error(buf_result.error);
    }
    pos = 0;
  } else if (prev_op == FileOp::READ && whence == SEEK_CUR) {
    // More data could have been read out from the platform file than was
    // required. So, we have to adjust the offset we pass to platform seek
    // function. Note that read_limit >= pos is always true.
    const off_t unread = static_cast<off_t>(read_limit - pos);
    if (LIBC_UNLIKELY(offset < cpp::numeric_limits<off_t>::min() + unread))
      return Error(EOVERFLOW);
    offset -= unread;
  }
  auto result = platform_seek(this, offset, whence);
  if (!result.has_value())
    return Error(result.error());

  pos = read_limit = 0;
  prev_op = FileOp::SEEK;
  // Reset the eof flag as a seek might move the file position to some place
  // readable.
  eof = false;
  if (orientation == Orientation::WIDE ||
      orientation == Orientation::UNORIENTED)
    mbstate = internal::mbstate();

  return 0;
}

template <typename Platform>
ErrorOr<off_t> FileImpl<Platform>::tell_unlocked() {
  int seek_target = (eof || (mode.is_append() && prev_op == FileOp::WRITE))
                        ? SEEK_END
                        : SEEK_CUR;
  auto result = platform_seek(this, 0, seek_target);
  if (!result.has_value())
    return Error(result.error());
  if (result.value() < 0)
    return Error(EOVERFLOW);
  const off_t platform_offset = result.value();
  if (prev_op == FileOp::WRITE) {
    const off_t buffered = static_cast<off_t>(pos);
    if (LIBC_UNLIKELY(platform_offset >
                      cpp::numeric_limits<off_t>::max() - buffered))
      return Error(EOVERFLOW);
    return platform_offset + buffered;
  }
  if (prev_op == FileOp::READ)
    return platform_offset - static_cast<off_t>(read_limit - pos);
  return platform_offset;
}

template <typename Platform>
ErrorOr<typename FileImpl<Platform>::Position>
FileImpl<Platform>::get_pos_unlocked() {
  auto pos_result = tell_unlocked();
  if (!pos_result.has_value())
    return Error(pos_result.error());

  return Position{
      pos_result.value(),
      orientation == Orientation::WIDE ? mbstate : internal::mbstate(),
  };
}

template <typename Platform>
ErrorOr<int> FileImpl<Platform>::set_pos_unlocked(const Position &fpos) {
  auto result = seek_unlocked(fpos.offset, SEEK_SET);
  if (!result.has_value())
    return Error(result.error());

  mbstate = fpos.state;
  return 0;
}

template <typename Platform> int FileImpl<Platform>::flush_unlocked() {
  if (prev_op == FileOp::WRITE && pos > 0) {
    FileIOResult buf_result = platform_write(this, buf, pos);
    if (buf_result.has_error() || buf_result.value < pos) {
      err = true;
      return buf_result.has_error() ? buf_result.error : EIO;
    }
    pos = 0;
  } else if (prev_op == FileOp::READ) {
    if (read_limit > pos) {
      if (!platform_seek(this, -static_cast<off_t>(read_limit - pos), SEEK_CUR)
               .has_value()) {
        // We ignore seek errors for non-seekable files (like pipes) as per
        // POSIX.
      }
    }
    pos = read_limit = 0;
  }
  return 0;
}

// Flushes any buffered write data, unlinks the stream from the global list,
// releases owned buffer memory, and calls platform_close to tear down the
// underlying stream resource. Even if flushing fails, the stream is still
// unlinked and closed per ISO C / POSIX.
template <typename Platform> int FileImpl<Platform>::close() {
  int flush_err = 0;
  uint8_t *owned_buf = nullptr;
  {
    FileLock lock(this);
    if (prev_op == FileOp::WRITE && pos > 0) {
      FileIOResult buf_result = platform_write(this, buf, pos);
      if (buf_result.has_error() || buf_result.value < pos) {
        err = true;
        flush_err = buf_result.has_error() ? buf_result.error : EIO;
      }
    }
    // Reset buffer state and detach any owned buffer under the lock so
    // non-owned static streams that survive close() cannot expose stale write
    // positions or a dangling buffer pointer.
    pos = 0;
    read_limit = 0;
    prev_op = FileOp::NONE;
    if (own_buf) {
      owned_buf = buf;
      buf = nullptr;
      bufsize = 0;
      own_buf = false;
      bufmode = BufMode::NONE;
    }
  }

  // Unlink from the global open-file list before freeing the buffer so a
  // concurrent fflush(nullptr) cannot observe a freed buffer.
  remove_file(this);

  if (owned_buf != nullptr)
    delete[] owned_buf;

  // Platform close is expected to cleanup the file data structure which
  // includes the file mutex. Hence, we call platform_close after releasing
  // the file lock. Another thread doing file operations while a thread is
  // closing the file is undefined behavior as per POSIX.
  int close_err = platform_close(this);
  return flush_err != 0 ? flush_err : close_err;
}

template <typename Platform>
int FileImpl<Platform>::set_buffer(void *buffer, size_t size, int buffer_mode) {
  // We do not need to lock the file as this method should be called before
  // other operations are performed on the file.
  if (buffer != nullptr && size == 0)
    return EINVAL;

  cpp::optional<BufMode> parsed_mode = parse_bufmode(buffer_mode);
  if (!parsed_mode.has_value())
    return EINVAL;

  // A buffer of no size cannot hold anything, so the stream is unbuffered
  // whatever mode was asked for.
  BufMode new_mode = size == 0 ? BufMode::NONE : *parsed_mode;

  if (buffer == nullptr && new_mode != BufMode::NONE) {
    // We exclude the case of new_mode == BufMode::NONE in this branch
    // because we don't need to allocate a buffer in such a case.
    if (LIBC_UNLIKELY(exceeds_max_buffer_size(size)))
      return ENOMEM;
    if (own_buf) {
      // This is one of the places where a C allocation function is used
      // as C++ does not have an equivalent of realloc.
      buf = reinterpret_cast<uint8_t *>(realloc(buf, size));
      if (buf == nullptr)
        return ENOMEM;
    } else {
      AllocChecker ac;
      buf = new (ac) uint8_t[size];
      if (!ac)
        return ENOMEM;
      own_buf = true;
    }
    bufsize = static_cast<uint32_t>(size);
    // TODO: Handle allocation failures.
  } else {
    if (own_buf)
      delete buf;
    if (new_mode != BufMode::NONE) {
      buf = static_cast<uint8_t *>(buffer);
      bufsize = clamp_buffer_size(size);
    } else {
      // We don't need any buffer.
      buf = nullptr;
      bufsize = 0;
    }
    own_buf = false;
  }
  bufmode = new_mode;
  adjust_buf();
  return 0;
}

template <typename Platform>
FileIOResult FileImpl<Platform>::write_unlocked(const wchar_t *ws, size_t len) {
  switch (orientation) {
  case Orientation::BYTE:
    err = true;
    return {0, EINVAL};
  case Orientation::UNORIENTED:
    orientation = Orientation::WIDE;
    break;
  case Orientation::WIDE:
    break;
  }

  size_t written = 0;
  for (size_t i = 0; i < len; ++i) {
    internal::CharacterConverter cr(&mbstate);
    int push_err = cr.push(static_cast<char32_t>(ws[i]));
    if (push_err != 0) {
      err = true;
      return {written, push_err};
    }
    // buffer the whole wchar to save on calls to write.
    char buffer[4];
    size_t char_size = 0;
    while (!cr.isEmpty()) {
      auto pop_res = cr.pop<char8_t>();
      if (!pop_res.has_value()) {
        err = true;
        return {written, pop_res.error()};
      }
      char8_t byte = pop_res.value();
      buffer[char_size] = byte;
      ++char_size;
    }
    auto write_res = write_unlocked_impl(buffer, char_size);
    if (write_res.has_error())
      return {written, write_res.error};
    if (write_res.value < char_size) {
      err = true;
      return {written, EIO};
    }
    ++written;
  }
  return {written, 0};
}

template <typename Platform>
FileIOResult FileImpl<Platform>::read_unlocked(wchar_t *ws, size_t len) {
  switch (orientation) {
  case Orientation::BYTE:
    err = true;
    return {0, EINVAL};
  case Orientation::UNORIENTED:
    orientation = Orientation::WIDE;
    break;
  case Orientation::WIDE:
    break;
  }

  size_t read_count = 0;
  for (size_t i = 0; i < len; ++i) {
    internal::CharacterConverter cr(&mbstate);
    while (!cr.isFull()) {
      uint8_t byte;
      auto read_res = read_unlocked_impl(&byte, 1);
      if (read_res.has_error())
        return {read_count, read_res.error};
      if (read_res.value == 0) { // EOF
        if (cr.isEmpty())
          return {read_count, 0};
        err = true;
        return {read_count, EILSEQ}; // Incomplete character at EOF
      }
      int push_err = cr.push(static_cast<char8_t>(byte));
      if (push_err != 0) {
        err = true;
        return {read_count, push_err};
      }
    }
    auto pop_res = cr.pop<char32_t>();
    if (!pop_res.has_value()) {
      err = true;
      return {read_count, pop_res.error()};
    }
    ws[i] = static_cast<wchar_t>(pop_res.value());
    ++read_count;
  }
  return {read_count, 0};
}

template <typename Platform>
ErrorOr<wint_t> FileImpl<Platform>::ungetwc_unlocked(wint_t wc) {
  // Cannot push back WEOF, on a non-readable file, or after a write.
  if (wc == WEOF || !read_allowed() || (prev_op == FileOp::WRITE))
    return WEOF;
  switch (orientation) {
  case Orientation::BYTE:
    err = true;
    return WEOF;
  case Orientation::UNORIENTED:
    orientation = Orientation::WIDE;
    break;
  case Orientation::WIDE:
    break;
  }

  char mb_buf[4];
  auto result = internal::wcrtomb(mb_buf, static_cast<wchar_t>(wc), &mbstate);
  if (!result.has_value())
    return Error(result.error());

  size_t n = result.value();

  if (read_limit == 0) {
    if (n > bufsize)
      return WEOF;

    for (size_t i = 0; i < n; ++i)
      buf[i] = static_cast<uint8_t>(mb_buf[i]);

    read_limit = static_cast<uint32_t>(n);
    pos = 0;
  } else {
    if (pos < n)
      return WEOF;
    pos -= static_cast<uint32_t>(n);
    for (size_t i = 0; i < n; ++i)
      buf[pos + i] = static_cast<uint8_t>(mb_buf[i]);
  }
  prev_op = FileOp::READ;
  eof = false;
  err = false;
  return wc;
}

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_FILE_FILE_IMPL_H
