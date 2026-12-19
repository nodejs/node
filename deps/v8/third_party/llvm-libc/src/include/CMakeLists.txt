set(LIBC_INCLUDE_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(LIBC_INCLUDE_BINARY_DIR ${CMAKE_CURRENT_BINARY_DIR})

include(LLVMLibCHeaderRules)

# The GPU build wants to install files in the compiler's resource directory.
if(LIBC_TARGET_OS_IS_GPU)
  include(GetClangResourceDir)
endif()

add_subdirectory(llvm-libc-macros)
add_subdirectory(llvm-libc-types)

add_header(
  llvm_libc_common_h
  HDR
    __llvm-libc-common.h
)

# Has to be after common since elf_proxy depends on common.
add_subdirectory(llvm-libc-proxy)

# TODO: Can we simplify this macro expansion?
# https://github.com/llvm/llvm-project/issues/117254
macro(add_header_macro TARGET_NAME YAML_FILE GEN_HDR DEPENDS)
  add_gen_header(
    ${TARGET_NAME}
    YAML_FILE ${YAML_FILE}
    GEN_HDR ${GEN_HDR}
    ${DEPENDS}
    ${ARGN}
  )
endmacro()

add_header_macro(
  ctype
  ../libc/include/ctype.yaml
  ctype.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.locale_t
)

add_header_macro(
  dirent
  ../libc/include/dirent.yaml
  dirent.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.ino_t
    .llvm-libc-types.DIR
    .llvm-libc-types.struct_dirent
    .llvm-libc-types.struct_posix_dent
    .llvm-libc-types.reclen_t
    .llvm-libc-types.size_t
    .llvm-libc-types.ssize_t
    .llvm-libc-macros.dirent_macros
)

add_header_macro(
  fcntl
  ../libc/include/fcntl.yaml
  fcntl.h
  DEPENDS
    .llvm-libc-macros.fcntl_macros
    .llvm-libc-types.mode_t
    .llvm-libc-types.struct_f_owner_ex
    .llvm-libc-types.struct_flock
    .llvm-libc-types.struct_flock64
    .llvm-libc-types.pid_t
    .llvm-libc-types.off_t
    .llvm-libc-types.off64_t
    .llvm_libc_common_h
)

add_header_macro(
  sys_fcntl
  ../libc/include/sys/fcntl.yaml
  sys/fcntl.h
  DEPENDS
    .fcntl
)

add_header_macro(
  dlfcn
  ../libc/include/dlfcn.yaml
  dlfcn.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.dl_info
)

add_header_macro(
  endian
  ../libc/include/endian.yaml
  endian.h
  DEPENDS
    .llvm-libc-macros.endian_macros
    .llvm_libc_common_h
)

add_header_macro(
  err
  ../libc/include/err.yaml
  err.h
  DEPENDS
    .llvm_libc_common_h
)

add_header_macro(
  features
  ../libc/include/features.yaml
  features.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.features_macros
)

add_header_macro(
  fenv
  ../libc/include/fenv.yaml
  fenv.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.fenv_macros
    .llvm-libc-types.fenv_t
    .llvm-libc-types.fexcept_t
)

add_header_macro(
  fnmatch
  ../libc/include/fnmatch.yaml
  fnmatch.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.fnmatch_macros
)

add_header_macro(
  stdint
  ../libc/include/stdint.yaml
  stdint.h
  DEPENDS
    .llvm-libc-macros.stdint_macros
)

add_header_macro(
  inttypes
  ../libc/include/inttypes.yaml
  inttypes.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.imaxdiv_t
    .llvm-libc-types.wchar_t
    .llvm-libc-macros.inttypes_macros
    .stdint
)

add_header_macro(
  float
  ../libc/include/float.yaml
  float.h
  DEPENDS
    .llvm-libc-macros.float_macros
)

add_header_macro(
  glob
  ../libc/include/glob.yaml
  glob.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.glob_macros
    .llvm-libc-types.glob_t
    .llvm-libc-types.size_t
)

add_header_macro(
  grp
  ../libc/include/grp.yaml
  grp.h
  DEPENDS
    .llvm-libc-types.struct_group
    .llvm-libc-types.gid_t
    .llvm-libc-types.size_t
    .llvm_libc_common_h
)

add_header_macro(
  ifaddrs
  ../libc/include/ifaddrs.yaml
  ifaddrs.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.struct_ifaddrs
)

add_header_macro(
  libgen
  ../libc/include/libgen.yaml
  libgen.h
  DEPENDS
    .llvm_libc_common_h
)

add_header_macro(
  libintl
  ../libc/include/libintl.yaml
  libintl.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.locale_t
)

add_header_macro(
  limits
  ../libc/include/limits.yaml
  limits.h
  DEPENDS
    .llvm-libc-macros.limits_macros
)

add_header_macro(
  malloc
  ../libc/include/malloc.yaml
  malloc.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.malloc_macros
    .llvm-libc-types.size_t
    .llvm-libc-types.struct_mallinfo2
)

add_header_macro(
  math
  ../libc/include/math.yaml
  math.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.float16_macros
    .llvm-libc-macros.math_macros
    .llvm-libc-macros.math_function_macros
    .llvm-libc-types.double_t
    .llvm-libc-types.float_t
    .llvm-libc-types.float128
)

add_header_macro(
  stdfix
  ../libc/include/stdfix.yaml
  stdfix.h
  DEPENDS
    .llvm-libc-macros.stdfix_macros
    .llvm-libc-types.int_hk_t
    .llvm-libc-types.int_hr_t
    .llvm-libc-types.int_k_t
    .llvm-libc-types.int_lk_t
    .llvm-libc-types.int_lr_t
    .llvm-libc-types.int_r_t
    .llvm-libc-types.uint_uhk_t
    .llvm-libc-types.uint_uhr_t
    .llvm-libc-types.uint_uk_t
    .llvm-libc-types.uint_ulk_t
    .llvm-libc-types.uint_ulr_t
    .llvm-libc-types.uint_ur_t
)

add_header(
  syscall
  HDR
    syscall.h
)

add_header_macro(
  sysexits
  ../libc/include/sysexits.yaml
  sysexits.h
  DEPENDS
    .llvm-libc-macros.sysexits_macros
)

add_header_macro(
  syslog
  ../libc/include/syslog.yaml
  syslog.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.syslog_macros
)

add_header_macro(
  sys_syslog
  ../libc/include/sys/syslog.yaml
  sys/syslog.h
  DEPENDS
    .syslog
)

add_header_macro(
  alloca
  ../libc/include/alloca.yaml
  alloca.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.alloca_macros
    .llvm-libc-types.size_t
)

add_header_macro(
  assert
  ../libc/include/assert.yaml
  assert.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.assert_macros
)

add_header_macro(
  byteswap
  ../libc/include/byteswap.yaml
  byteswap.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.byteswap_macros
)

add_header_macro(
  complex
  ../libc/include/complex.yaml
  complex.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.complex_macros
    .llvm-libc-types.float128
    .llvm-libc-types.cfloat128
    .llvm-libc-types.cfloat16
)

add_header_macro(
  cpio
  ../libc/include/cpio.yaml
  cpio.h
  DEPENDS
    .llvm_libc_common_h
)

add_header_macro(
  setjmp
  ../libc/include/setjmp.yaml
  setjmp.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.jmp_buf
    .llvm-libc-types.sigjmp_buf
)

add_header_macro(
  string
  ../libc/include/string.yaml
  string.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.annex_k_macros
    .llvm-libc-macros.null_macro
    .llvm-libc-types.errno_t
    .llvm-libc-types.locale_t
    .llvm-libc-types.rsize_t
    .llvm-libc-types.size_t
)

add_header_macro(
  memory
  ../libc/include/memory.yaml
  memory.h
  DEPENDS
    .string
)

add_header_macro(
  strings
  ../libc/include/strings.yaml
  strings.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.locale_t
    .llvm-libc-types.size_t
)

add_header_macro(
  search
  ../libc/include/search.yaml
  search.h
  DEPENDS
    .llvm-libc-types.ACTION
    .llvm-libc-types.ENTRY
    .llvm-libc-types.VISIT
    .llvm-libc-types.posix_tnode
    .llvm-libc-types.__search_compare_t
    .llvm-libc-types.size_t
    .llvm-libc-types.struct_hsearch_data
    .llvm-libc-types.__action_closure_fn_t
    .llvm-libc-types.__action_fn_t
    .llvm-libc-types.__free_fn_t
    .llvm_libc_common_h
)

add_header_macro(
  netdb
  ../libc/include/netdb.yaml
  netdb.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.netdb_macros
    .llvm-libc-types.struct_addrinfo
)

add_header_macro(
  regex
  ../libc/include/regex.yaml
  regex.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.regex_macros
    .llvm-libc-types.regex_t
    .llvm-libc-types.regmatch_t
    .llvm-libc-types.regoff_t
    .llvm-libc-types.size_t
)

add_header_macro(
  time
  ../libc/include/time.yaml
  time.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.null_macro
    .llvm-libc-macros.time_macros
    .llvm-libc-types.clock_t
    .llvm-libc-types.errno_t
    .llvm-libc-types.time_t
    .llvm-libc-types.timer_t
    .llvm-libc-types.struct_tm
    .llvm-libc-types.struct_timespec
    .llvm-libc-types.struct_itimerspec
    .llvm-libc-types.struct_timeval
    .llvm-libc-types.clockid_t
    .llvm-libc-types.rsize_t
    .llvm-libc-types.tm_gmtoff_t
    .llvm-libc-types.locale_t
    .llvm-libc-types.size_t
    .llvm-libc-types.struct_sigevent
    .llvm-libc-types.pid_t
)

add_header_macro(
  threads
  ../libc/include/threads.yaml
  threads.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.threads_macros
    .llvm-libc-types.__call_once_func_t
    .llvm-libc-types.once_flag
    .llvm-libc-types.cnd_t
    .llvm-libc-types.mtx_t
    .llvm-libc-types.thrd_t
    .llvm-libc-types.thrd_start_t
    .llvm-libc-types.tss_t
    .llvm-libc-types.tss_dtor_t
    .llvm-libc-types.struct_timespec
    .time
)

add_header_macro(
  errno
  ../libc/include/errno.yaml
  errno.h
  DEPENDS
    .llvm-libc-macros.generic_error_number_macros
    .llvm-libc-macros.error_number_macros
    .llvm-libc-types.errno_t
)

add_header_macro(
  signal
  ../libc/include/signal.yaml
  signal.h
  DEPENDS
    .llvm-libc-macros.signal_macros
    .llvm-libc-types.pid_t
    .llvm-libc-types.pthread_t
    .llvm-libc-types.sig_atomic_t
    .llvm-libc-types.sig_t
    .llvm-libc-types.sighandler_t
    .llvm-libc-types.siginfo_t
    .llvm-libc-types.sigset_t
    .llvm-libc-types.stack_t
    .llvm-libc-types.struct_sigaction
    .llvm-libc-types.struct_sigevent
    .llvm-libc-types.union_sigval
)

add_header_macro(
  sys_signal
  ../libc/include/sys/signal.yaml
  sys/signal.h
  DEPENDS
    .signal
)

add_header_macro(
  stdbit
  ../libc/include/stdbit.yaml
  stdbit.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.stdbit_macros
)

add_header_macro(
  stdckdint
  ../libc/include/stdckdint.yaml
  stdckdint.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.stdckdint_macros
)

add_header_macro(
  stdio
  ../libc/include/stdio.yaml
  stdio.h
  DEPENDS
    .llvm-libc-macros._LIBC_MODULAR_FORMAT_PRINTF
    .llvm-libc-macros.file_seek_macros
    .llvm-libc-macros.null_macro
    .llvm-libc-macros.stdio_macros
    .llvm-libc-types.FILE
    .llvm-libc-types.cookie_io_functions_t
    .llvm-libc-types.errno_t
    .llvm-libc-types.fpos_t
    .llvm-libc-types.off_t
    .llvm-libc-types.rsize_t
    .llvm-libc-types.size_t
    .llvm-libc-types.ssize_t
    .llvm_libc_common_h
)

add_header_macro(
  stdlib
  ../libc/include/stdlib.yaml
  stdlib.h
  DEPENDS
    .llvm-libc-macros.alloca_macros
    .llvm-libc-macros.null_macro
    .llvm-libc-macros.stdlib_macros
    .llvm-libc-types.__atexithandler_t
    .llvm-libc-types.__qsortcompare_t
    .llvm-libc-types.__qsortrcompare_t
    .llvm-libc-types.__search_compare_t
    .llvm-libc-types.constraint_handler_t
    .llvm-libc-types.div_t
    .llvm-libc-types.errno_t
    .llvm-libc-types.ldiv_t
    .llvm-libc-types.lldiv_t
    .llvm-libc-types.locale_t
    .llvm-libc-types.rsize_t
    .llvm-libc-types.size_t
    .llvm-libc-types.wchar_t
    .llvm_libc_common_h
)

add_header_macro(
  unistd
  ../libc/include/unistd.yaml
  unistd.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.file_seek_macros
    .llvm-libc-macros.unistd_macros
    .llvm-libc-types.__exec_argv_t
    .llvm-libc-types.__exec_envp_t
    .llvm-libc-types.gid_t
    .llvm-libc-types.off_t
    .llvm-libc-types.pid_t
    .llvm-libc-types.size_t
    .llvm-libc-types.ssize_t
    .llvm-libc-types.uid_t
    .llvm-libc-types.useconds_t
    .llvm-libc-types.__getoptargv_t
)

add_header_macro(
  sys_unistd
  ../libc/include/sys/unistd.yaml
  sys/unistd.h
  DEPENDS
    .unistd
)

add_header_macro(
  sched
  ../libc/include/sched.yaml
  sched.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sched_macros
    .llvm-libc-types.cpu_set_t
    .llvm-libc-types.pid_t
    .llvm-libc-types.size_t
    .llvm-libc-types.struct_sched_param
    # Needed according to posix standard
    .llvm-libc-types.time_t
    .llvm-libc-types.struct_timespec
)

add_header_macro(
  pthread
  ../libc/include/pthread.yaml
  pthread.h
  DEPENDS
    .llvm-libc-macros.pthread_macros
    .llvm-libc-types.__atfork_callback_t
    .llvm-libc-types.__pthread_once_func_t
    .llvm-libc-types.__pthread_start_t
    .llvm-libc-types.__pthread_tss_dtor_t
    .llvm-libc-types.struct___pthread_cleanup_frame
    .llvm-libc-types.clockid_t
    .llvm-libc-types.pthread_attr_t
    .llvm-libc-types.pthread_cond_t
    .llvm-libc-types.pthread_condattr_t
    .llvm-libc-types.pthread_key_t
    .llvm-libc-types.pthread_barrier_t
    .llvm-libc-types.pthread_barrierattr_t
    .llvm-libc-types.pthread_mutex_t
    .llvm-libc-types.pthread_mutexattr_t
    .llvm-libc-types.pthread_once_t
    .llvm-libc-types.pthread_rwlock_t
    .llvm-libc-types.pthread_rwlockattr_t
    .llvm-libc-types.pthread_spinlock_t
    .llvm-libc-types.pthread_t
    .llvm-libc-types.pthread_id_np_t
    .llvm-libc-types.struct_timespec
    .llvm_libc_common_h
    .sched
    .time
)

add_header_macro(
  pwd
  ../libc/include/pwd.yaml
  pwd.h
  DEPENDS
    .llvm-libc-types.struct_passwd
    .llvm-libc-types.uid_t
    .llvm-libc-types.gid_t
    .llvm_libc_common_h
)

if(LIBC_TARGET_ARCHITECTURE_IS_X86_64 OR LIBC_TARGET_ARCHITECTURE_IS_ANY_RISCV)
  add_header_macro(
    ucontext
    ../libc/include/ucontext.yaml
    ucontext.h
    DEPENDS
      .llvm_libc_common_h
      .llvm-libc-types.mcontext_t
      .llvm-libc-types.ucontext_t
      .llvm-libc-types.sigset_t
      .llvm-libc-types.stack_t
  )

  add_header_macro(
    sys_ucontext
    ../libc/include/sys/ucontext.yaml
    sys/ucontext.h
    DEPENDS
      .ucontext
  )
endif()

add_header_macro(
  semaphore
  ../libc/include/semaphore.yaml
  semaphore.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.semaphore_macros
    .llvm-libc-types.clockid_t
    .llvm-libc-types.mode_t
    .llvm-libc-types.sem_t
    .llvm-libc-types.struct_timespec
)

add_header_macro(
  spawn
  ../libc/include/spawn.yaml
  spawn.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.mode_t
    .llvm-libc-types.pid_t
    .llvm-libc-types.posix_spawnattr_t
    .llvm-libc-types.posix_spawn_file_actions_t
)

add_header_macro(
  ar
  ../libc/include/ar.yaml
  ar.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.struct_ar_hdr
)

add_header_macro(
  elf
  ../libc/include/elf.yaml
  elf.h
  DEPENDS
    .llvm-libc-proxy.elf_proxy
    .llvm_libc_common_h
)

add_header_macro(
  link
  ../libc/include/link.yaml
  link.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.link_macros
    .llvm-libc-types.struct_dl_phdr_info
    .llvm-libc-types.struct_link_map
    .llvm-libc-types.struct_r_debug
    .llvm-libc-types.__dl_iterate_phdr_callback_t
    .elf
)

# TODO: Not all platforms will have a include/sys directory. Add the sys
# directory and the targets for sys/*.h files conditional to the OS requiring
# them.
file(MAKE_DIRECTORY ${LIBC_INCLUDE_DIR}/sys)

add_header_macro(
  sys_auxv
  ../libc/include/sys/auxv.yaml
  sys/auxv.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_auxv_macros
)

add_header_macro(
  sys_epoll
  ../libc/include/sys/epoll.yaml
  sys/epoll.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.struct_epoll_event
    .llvm-libc-types.struct_epoll_data
    .llvm-libc-types.sigset_t
    .llvm-libc-types.struct_timespec
    .llvm-libc-macros.sys_epoll_macros
)

add_header_macro(
  sys_eventfd
  ../libc/include/sys/eventfd.yaml
  sys/eventfd.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_eventfd_macros
    .llvm-libc-types.eventfd_t
)

add_header_macro(
  sys_fanotify
  ../libc/include/sys/fanotify.yaml
  sys/fanotify.h
  DEPENDS
    .llvm_libc_common_h
    .stdint
)

add_header_macro(
  sys_file
  ../libc/include/sys/file.yaml
  sys/file.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_file_macros
)

add_header_macro(
  sys_ioctl
  ../libc/include/sys/ioctl.yaml
  sys/ioctl.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_ioctl_macros
    .llvm-libc-types.struct_winsize
)

add_header_macro(
  sys_inotify
  ../libc/include/sys/inotify.yaml
  sys/inotify.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_inotify_macros
    .llvm-libc-types.struct_inotify_event
    .stdint
)

add_header_macro(
  sys_ipc
  ../libc/include/sys/ipc.yaml
  sys/ipc.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_ipc_macros
    .llvm-libc-types.key_t
    .llvm-libc-types.uid_t
    .llvm-libc-types.gid_t
    .llvm-libc-types.mode_t
    .llvm-libc-types.struct_ipc_perm
)

add_header_macro(
  sys_klog
  ../libc/include/sys/klog.yaml
  sys/klog.h
  DEPENDS
    .llvm_libc_common_h
)

add_header_macro(
  sys_mman
  ../libc/include/sys/mman.yaml
  sys/mman.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_mman_macros
    .llvm-libc-types.mode_t
    .llvm-libc-types.off_t
    .llvm-libc-types.size_t
    .llvm-libc-types.ssize_t
)

add_header_macro(
  sys_mount
  ../libc/include/sys/mount.yaml
  sys/mount.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_mount_macros
)

add_header_macro(
  sys_param
  ../libc/include/sys/param.yaml
  sys/param.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_param_macros
)

add_header_macro(
  sys_personality
  ../libc/include/sys/personality.yaml
  sys/personality.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_personality_macros
)

add_header_macro(
  sys_prctl
  ../libc/include/sys/prctl.yaml
  sys/prctl.h
  DEPENDS
    .llvm_libc_common_h
)

add_header_macro(
  sys_ptrace
  ../libc/include/sys/ptrace.yaml
  sys/ptrace.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_ptrace_macros
)

add_header(
  sys_queue
  HDR
    sys/queue.h
  DEPENDS
    .llvm-libc-macros.sys_queue_macros
)

add_header_macro(
  sys_random
  ../libc/include/sys/random.yaml
  sys/random.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_random_macros
    .llvm-libc-types.size_t
    .llvm-libc-types.ssize_t
)

add_header_macro(
  sys_resource
  ../libc/include/sys/resource.yaml
  sys/resource.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_resource_macros
    .llvm-libc-types.rlim_t
    .llvm-libc-types.struct_rlimit
    .llvm-libc-types.struct_rusage
)

add_header_macro(
  sys_stat
  ../libc/include/sys/stat.yaml
  sys/stat.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_stat_macros
    .llvm-libc-types.mode_t
    .llvm-libc-types.dev_t
    .llvm-libc-types.ino_t
    .llvm-libc-types.nlink_t
    .llvm-libc-types.uid_t
    .llvm-libc-types.gid_t
    .llvm-libc-types.off_t
    .llvm-libc-types.struct_timespec
    .llvm-libc-types.struct_timeval
    .llvm-libc-types.blksize_t
    .llvm-libc-types.blkcnt_t
    .llvm-libc-types.struct_stat
    .llvm-libc-types.struct_statx
)

add_header_macro(
  sys_select
  ../libc/include/sys/select.yaml
  sys/select.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_select_macros
    .llvm-libc-types.fd_set
    .llvm-libc-types.sigset_t
    .llvm-libc-types.suseconds_t
    .llvm-libc-types.time_t
    .llvm-libc-types.struct_timespec
    .llvm-libc-types.struct_timeval
)

add_header_macro(
  sys_sem
  ../libc/include/sys/sem.yaml
  sys/sem.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_sem_macros
    .llvm-libc-types.key_t
    .llvm-libc-types.size_t
    .llvm-libc-types.struct_ipc_perm
    .llvm-libc-types.struct_semid_ds
    .llvm-libc-types.struct_sembuf
    .llvm-libc-types.struct_seminfo
    .sys_ipc
)

add_header_macro(
  sys_sendfile
  ../libc/include/sys/sendfile.yaml
  sys/sendfile.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.off_t
    .llvm-libc-types.size_t
    .llvm-libc-types.ssize_t
)

add_header_macro(
  sys_shm
  ../libc/include/sys/shm.yaml
  sys/shm.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_shm_macros
    .llvm-libc-types.key_t
    .llvm-libc-types.pid_t
    .llvm-libc-types.shmatt_t
    .llvm-libc-types.size_t
    .llvm-libc-types.struct_shmid_ds
    .llvm-libc-types.time_t
    .stdint
    .sys_ipc
)

add_header_macro(
  sys_socket
  ../libc/include/sys/socket.yaml
  sys/socket.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_socket_macros
    .llvm-libc-types.sa_family_t
    .llvm-libc-types.socklen_t
    .llvm-libc-types.ssize_t
    .llvm-libc-types.struct_cmsghdr
    .llvm-libc-types.struct_iovec
    .llvm-libc-types.struct_linger
    .llvm-libc-types.struct_mmsghdr
    .llvm-libc-types.struct_msghdr
    .llvm-libc-types.struct_sockaddr
    .llvm-libc-types.struct_sockaddr_storage
    .llvm-libc-types.struct_timespec
    .llvm-libc-types.struct_ucred
)

add_header_macro(
  sys_statfs
  ../libc/include/sys/statfs.yaml
  sys/statfs.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_statfs_macros
    .llvm-libc-types.struct_statfs
)

add_header_macro(
  sys_statvfs
  ../libc/include/sys/statvfs.yaml
  sys/statvfs.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.struct_statvfs
)

add_header_macro(
  sys_swap
  ../libc/include/sys/swap.yaml
  sys/swap.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_swap_macros
)

add_header_macro(
  sys_sysmacros
  ../libc/include/sys/sysmacros.yaml
  sys/sysmacros.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_sysmacros_macros
    .llvm-libc-types.dev_t
)

add_header_macro(
  sys_syscall
  ../libc/include/sys/syscall.yaml
  sys/syscall.h
  DEPENDS
)

add_header_macro(
  sys_time
  ../libc/include/sys/time.yaml
  sys/time.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_select_macros
    .llvm-libc-macros.sys_time_macros
    .llvm-libc-types.fd_set
    .llvm-libc-types.struct_itimerval
    .llvm-libc-types.struct_timeval
    .llvm-libc-types.suseconds_t
    .llvm-libc-types.time_t
)

add_header_macro(
  sys_timerfd
  ../libc/include/sys/timerfd.yaml
  sys/timerfd.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_timerfd_macros
    .llvm-libc-macros.time_macros
    .llvm-libc-types.struct_itimerspec
)

add_header_macro(
  sys_types
  ../libc/include/sys/types.yaml
  sys/types.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.__off_t
    .llvm-libc-types.__off64_t
    .llvm-libc-types.__uint64_t
    .llvm-libc-types.blkcnt_t
    .llvm-libc-types.blksize_t
    .llvm-libc-types.caddr_t
    .llvm-libc-types.clockid_t
    .llvm-libc-types.dev_t
    .llvm-libc-types.gid_t
    .llvm-libc-types.id_t
    .llvm-libc-types.ino64_t
    .llvm-libc-types.ino_t
    .llvm-libc-types.key_t
    .llvm-libc-types.loff_t
    .llvm-libc-types.mode_t
    .llvm-libc-types.nlink_t
    .llvm-libc-types.off64_t
    .llvm-libc-types.off_t
    .llvm-libc-types.pid_t
    .llvm-libc-types.pthread_attr_t
    .llvm-libc-types.pthread_cond_t
    .llvm-libc-types.pthread_condattr_t
    .llvm-libc-types.pthread_key_t
    .llvm-libc-types.pthread_mutex_t
    .llvm-libc-types.pthread_mutexattr_t
    .llvm-libc-types.pthread_once_t
    .llvm-libc-types.pthread_rwlock_t
    .llvm-libc-types.pthread_rwlockattr_t
    .llvm-libc-types.pthread_t
    .llvm-libc-types.size_t
    .llvm-libc-types.ssize_t
    .llvm-libc-types.suseconds_t
    .llvm-libc-types.time_t
    .llvm-libc-types.timer_t
    .llvm-libc-types.u_char
    .llvm-libc-types.u_int
    .llvm-libc-types.u_int16_t
    .llvm-libc-types.u_int32_t
    .llvm-libc-types.u_int8_t
    .llvm-libc-types.u_long
    .llvm-libc-types.u_short
    .llvm-libc-types.uid_t
    .llvm-libc-types.uint
    .llvm-libc-types.ulong
    .llvm-libc-types.useconds_t
    .llvm-libc-types.ushort
)

add_header_macro(
  sys_sysinfo
  ../libc/include/sys/sysinfo.yaml
  sys/sysinfo.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.struct_sysinfo
)

add_header_macro(
  sys_utsname
  ../libc/include/sys/utsname.yaml
  sys/utsname.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.struct_utsname
)

add_header_macro(
  sys_uio
  ../libc/include/sys/uio.yaml
  sys/uio.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.pid_t
    .llvm-libc-types.ssize_t
    .llvm-libc-types.struct_iovec
)

add_header_macro(
  sys_un
  ../libc/include/sys/un.yaml
  sys/un.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.struct_sockaddr_un
)

add_header_macro(
  sys_user
  ../libc/include/sys/user.yaml
  sys/user.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.struct_user_regs_struct
)

add_header_macro(
  sys_vfs
  ../libc/include/sys/vfs.yaml
  sys/vfs.h
  DEPENDS
    .sys_statfs
)

add_header_macro(
  sys_wait
  ../libc/include/sys/wait.yaml
  sys/wait.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_wait_macros
    .llvm-libc-types.pid_t
    .llvm-libc-types.struct_rusage
    .llvm-libc-types.siginfo_t
    .llvm-libc-types.id_t
    .llvm-libc-types.idtype_t
)

add_header_macro(
  sys_xattr
  ../libc/include/sys/xattr.yaml
  sys/xattr.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.sys_xattr_macros
    .llvm-libc-types.size_t
    .llvm-libc-types.ssize_t
)

file(MAKE_DIRECTORY ${LIBC_INCLUDE_DIR}/net)

add_header_macro(
  net_ethernet
  ../libc/include/net/ethernet.yaml
  net/ethernet.h
  DEPENDS
    .llvm-libc-types.struct_ether_addr
    .llvm_libc_common_h
)

add_header_macro(
  net_if
  ../libc/include/net/if.yaml
  net/if.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.net_if_macros
    .llvm-libc-types.struct_if_nameindex
    .llvm-libc-types.struct_ifreq
)

# TODO: This should be conditional on POSIX networking being included.
file(MAKE_DIRECTORY ${LIBC_INCLUDE_DIR}/netinet)

add_header_macro(
  netinet_ether
  ../libc/include/netinet/ether.yaml
  netinet/ether.h
  DEPENDS
    .llvm-libc-types.struct_ether_addr
    .llvm_libc_common_h
)

add_header_macro(
  netinet_in
  ../libc/include/netinet/in.yaml
  netinet/in.h
  DEPENDS
    .llvm-libc-macros.netinet_in_macros
    .llvm-libc-macros.inet_address_macros
    .llvm-libc-types.in_addr_t
    .llvm-libc-types.in_port_t
    .llvm-libc-types.sa_family_t
    .llvm-libc-types.struct_group_req
    .llvm-libc-types.struct_group_source_req
    .llvm-libc-types.struct_sockaddr_in
    .llvm-libc-types.struct_sockaddr_in6
    .llvm-libc-types.struct_in_addr
    .llvm-libc-types.struct_in6_addr
    .llvm-libc-types.struct_in6_pktinfo
    .llvm-libc-types.struct_ip_mreq
    .llvm-libc-types.struct_ip_mreq_source
    .llvm-libc-types.struct_ip_mreqn
    .llvm-libc-types.struct_ip_msfilter
    .llvm-libc-types.struct_ip_opts
    .llvm-libc-types.struct_ipv6_mreq
    .llvm_libc_common_h
    .sys_socket
)

add_header_macro(
  netinet_ip
  ../libc/include/netinet/ip.yaml
  netinet/ip.h
  DEPENDS
    .llvm-libc-types.struct_iphdr
    .llvm_libc_common_h
)

add_header_macro(
  netinet_tcp
  ../libc/include/netinet/tcp.yaml
  netinet/tcp.h
  DEPENDS
    .llvm-libc-macros.netinet_tcp_macros
    .llvm-libc-types.struct_tcp_info
    .llvm_libc_common_h
)

add_header_macro(
  netinet_udp
  ../libc/include/netinet/udp.yaml
  netinet/udp.h
  DEPENDS
    .llvm-libc-types.struct_udphdr
    .llvm_libc_common_h
)

file(MAKE_DIRECTORY ${LIBC_INCLUDE_DIR}/arpa)

add_header_macro(
  arpa_inet
  ../libc/include/arpa/inet.yaml
  arpa/inet.h
  DEPENDS
    .inttypes
    .llvm_libc_common_h
    .llvm-libc-types.in_addr_t
    .llvm-libc-types.in_port_t
    .llvm-libc-types.socklen_t
    .llvm-libc-types.struct_in_addr
    .llvm-libc-macros.inet_address_macros
    .netinet_in
)

add_header_macro(
  arpa_nameser
  ../libc/include/arpa/nameser.yaml
  arpa/nameser.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.arpa_nameser_macros
    .llvm-libc-types.ns_class
    .llvm-libc-types.ns_sect
    .llvm-libc-types.ns_type
)

add_header_macro(
  termios
  ../libc/include/termios.yaml
  termios.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.termios_macros
    .llvm-libc-types.cc_t
    .llvm-libc-types.pid_t
    .llvm-libc-types.speed_t
    .llvm-libc-types.struct_termios
    .llvm-libc-types.struct_winsize
    .llvm-libc-types.tcflag_t
)

add_header_macro(
  uchar
  ../libc/include/uchar.yaml
  uchar.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.mbstate_t
    .llvm-libc-types.size_t
    .llvm-libc-types.char8_t
    .llvm-libc-types.char16_t
    .llvm-libc-types.char32_t
)

add_header_macro(
  wchar
  ../libc/include/wchar.yaml
  wchar.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.null_macro
    .llvm-libc-macros.wchar_macros
    .llvm-libc-types.mbstate_t
    .llvm-libc-types.rsize_t
    .llvm-libc-types.size_t
    .llvm-libc-types.wint_t
    .llvm-libc-types.wchar_t
    .llvm-libc-types.FILE
    .llvm-libc-types.struct_tm
)

add_header_macro(
  wctype
  ../libc/include/wctype.yaml
  wctype.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.wint_t
    .llvm-libc-types.wctype_t
)

add_header_macro(
  locale
  ../libc/include/locale.yaml
  locale.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.locale_macros
    .llvm-libc-macros.null_macro
    .llvm-libc-types.locale_t
    .llvm-libc-types.struct_lconv
)

add_header_macro(
  poll
  ../libc/include/poll.yaml
  poll.h
  DEPENDS
    .llvm-libc-types.struct_pollfd
    .llvm-libc-types.nfds_t
    .llvm-libc-types.struct_timespec
    .llvm-libc-types.sigset_t
    .llvm-libc-macros.poll-macros
)

add_header_macro(
  sys_poll
  ../libc/include/sys/poll.yaml
  sys/poll.h
  DEPENDS
    .poll
)

add_header_macro(
  nl_types
  ../libc/include/nl_types.yaml
  nl_types.h
  DEPENDS
    .llvm-libc-macros.nl_types_macros
    .llvm-libc-types.nl_catd
)

add_header_macro(
  langinfo
  ../libc/include/langinfo.yaml
  langinfo.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-macros.langinfo_macros
    .llvm-libc-types.nl_item
    .llvm-libc-types.locale_t
)

# UEFI spec references "Uefi.h" so we use that name for compatibility
add_header_macro(
  uefi
  ../libc/include/Uefi.yaml
  Uefi.h
  DEPENDS
    .llvm_libc_common_h
    .llvm-libc-types.EFI_GUID
    .llvm-libc-types.EFI_STATUS
    .llvm-libc-types.EFI_SYSTEM_TABLE
)

if(NOT LLVM_LIBC_FULL_BUILD)
  # We don't install headers in non-fullbuild mode.
  return()
endif()

function(get_all_install_header_targets out_var)
  set(all_deps ${ARGN})
  foreach(target IN LISTS ARGN)
    get_target_property(deps ${target} DEPS)
    if(NOT deps)
      continue()
    endif()
    list(APPEND all_deps ${deps})
    get_all_install_header_targets(nested_deps ${deps})
    list(APPEND all_deps ${nested_deps})
  endforeach()
  list(REMOVE_DUPLICATES all_deps)
  set(${out_var} ${all_deps} PARENT_SCOPE)
endfunction()

get_all_install_header_targets(all_install_header_targets ${TARGET_PUBLIC_HEADERS})
add_custom_target(generate-libc-headers DEPENDS ${all_install_header_targets})
add_library(libc-headers INTERFACE)
add_dependencies(libc-headers generate-libc-headers)
target_include_directories(libc-headers SYSTEM INTERFACE ${LIBC_INCLUDE_DIR})

foreach(target IN LISTS all_install_header_targets)
  get_target_property(header_file ${target} HEADER_FILE_PATH)
  if(NOT header_file)
    message(FATAL_ERROR "Installable header file '${target}' does not have the "
      "HEADER_FILE_PATH property set.")
  endif()
  file(RELATIVE_PATH relative_path ${LIBC_INCLUDE_DIR} ${header_file})
  get_filename_component(nested_dir ${relative_path} DIRECTORY)
  install(FILES ${header_file}
    DESTINATION ${LIBC_INSTALL_INCLUDE_DIR}/${nested_dir}
    COMPONENT libc-headers)
  # The GPU optionally provides the supported declarations externally so
  # offloading languages like CUDA and OpenMP know what is supported by libc. We
  # install these in the compiler's resource directory at a preset location.
  if(LIBC_TARGET_OS_IS_GPU AND PACKAGE_VERSION)
    get_target_property(decls_file ${target} DECLS_FILE_PATH)
    if(NOT decls_file)
      continue()
    endif()
    get_clang_resource_dir(resource_dir SUBDIR include)
    file(RELATIVE_PATH relative_path ${LIBC_INCLUDE_DIR} ${decls_file})
    get_filename_component(nested_dir ${relative_path} DIRECTORY)
    set(install_dir
      ${CMAKE_INSTALL_PREFIX}/${resource_dir}/llvm_libc_wrappers/${nested_dir})
    install(FILES ${decls_file}
      DESTINATION ${install_dir}
      COMPONENT libc-headers)
  endif()
endforeach()

if(LLVM_LIBC_FULL_BUILD)
  add_custom_target(install-libc-headers
    DEPENDS libc-headers
    COMMAND "${CMAKE_COMMAND}"
      -DCMAKE_INSTALL_COMPONENT=libc-headers
      -P "${CMAKE_BINARY_DIR}/cmake_install.cmake")
  # Stripping is a no-op for headers
  add_custom_target(install-libc-headers-stripped DEPENDS install-libc-headers)
endif()
