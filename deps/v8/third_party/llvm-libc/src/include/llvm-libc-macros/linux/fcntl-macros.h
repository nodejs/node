//===-- Definition of macros from fcntl.h ---------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_MACROS_LINUX_FCNTL_MACROS_H
#define LLVM_LIBC_MACROS_LINUX_FCNTL_MACROS_H

#include "sys-stat-macros.h"

// File creation and file status flags.
#define O_APPEND 000002000
#define O_ASYNC 000020000
#define O_CLOEXEC 002000000
#define O_CREAT 000000100
#define O_DSYNC 000010000
#define O_EXCL 000000200
#define O_NOATIME 001000000
#define O_NOCTTY 000000400
#define O_NONBLOCK 000004000
#define O_NDELAY O_NONBLOCK
#define O_PATH 010000000
#define O_SYNC 004010000
#define O_RSYNC O_SYNC
#define O_TRUNC 000001000

#ifdef __aarch64__
#define O_DIRECT 000200000
#define O_DIRECTORY 000040000
#define O_NOFOLLOW 000100000
#define O_LARGEFILE 000040000
#define O_TMPFILE 020040000
#else
#define O_DIRECT 000040000
#define O_DIRECTORY 000200000
#define O_NOFOLLOW 000400000
#define O_LARGEFILE 000100000
#define O_TMPFILE 020200000
#endif

// File access mode mask
#define O_ACCMODE 00000003

// File access mode flags
#define O_RDONLY 00000000
#define O_RDWR 00000002
#define O_WRONLY 00000001

// Special directory FD to indicate that the path argument to
// openat is relative to the current directory.
#define AT_FDCWD -100

// Special flag to the function unlinkat to indicate that it
// has to perform the equivalent of "rmdir" on the path argument.
#define AT_REMOVEDIR 0x200

// Special flag for functions like lstat to convey that symlinks
// should not be followed.
#define AT_SYMLINK_NOFOLLOW 0x100

// Special flag for functions like linkat to convey that symlinks
// should be followed.
#define AT_SYMLINK_FOLLOW 0x400

// Allow empty relative pathname.
#define AT_EMPTY_PATH 0x1000

// Perform access checks using the effective user and group IDs.
#define AT_EACCESS 0x200

// Values of SYS_fcntl commands.
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_GETLK 5
#define F_SETLK 6
#define F_SETLKW 7
#define F_SETOWN 8
#define F_GETOWN 9
#define F_SETSIG 10
#define F_GETSIG 11
#define F_GETLK64 12
#define F_SETLK64 13
#define F_SETLKW64 14
#define F_SETOWN_EX 15
#define F_GETOWN_EX 16
#define F_DUPFD_CLOEXEC 1030

// Open File Description Locks.
#define F_OFD_GETLK 36
#define F_OFD_SETLK 37
#define F_OFD_SETLKW 38

// Close on succesful
#define F_CLOEXEC 1

// Close on execute for fcntl.
#define FD_CLOEXEC 1

#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

// For Large File Support
#if defined(_LARGEFILE64_SOURCE)
#define F_GETLK F_GETLK64
#define F_SETLK F_SETLK64
#define F_SETLKW F_SETLKW64
#endif

// Advice values for posix_fadvise.
#define POSIX_FADV_NORMAL 0
#define POSIX_FADV_RANDOM 1
#define POSIX_FADV_SEQUENTIAL 2
#define POSIX_FADV_WILLNEED 3
#define POSIX_FADV_DONTNEED 4
#define POSIX_FADV_NOREUSE 5

#define SPLICE_F_MOVE 1
#define SPLICE_F_NONBLOCK 2
#define SPLICE_F_MORE 4
#define SPLICE_F_GIFT 8

#endif // LLVM_LIBC_MACROS_LINUX_FCNTL_MACROS_H
