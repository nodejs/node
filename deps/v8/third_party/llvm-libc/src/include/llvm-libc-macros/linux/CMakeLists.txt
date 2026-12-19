add_header(
  error_number_macros
  HDR
    error-number-macros.h
)

add_header(
  dirent_macros
  HDR
    dirent-macros.h
)

add_header(
  sys_stat_macros
  HDR
    sys-stat-macros.h
)

add_header(
  fcntl_macros
  HDR
    fcntl-macros.h
  DEPENDS
    .sys_stat_macros
)

add_header(
  poll-macros
  HDR
    poll-macros.h
)

add_header(
  sched_macros
  HDR
    sched-macros.h
)

add_header(
  sys_epoll_macros
  HDR
    sys-epoll-macros.h
)

add_header(
  sys_eventfd_macros
  HDR
    sys-eventfd-macros.h
  DEPENDS
    .fcntl_macros
)

add_header(
  sys_file_macros
  HDR
    sys-file-macros.h
)

add_header(
  sys_ioctl_macros
  HDR
    sys-ioctl-macros.h
)

add_header(
  sys_inotify_macros
  HDR
    sys-inotify-macros.h
  DEPENDS
    .fcntl_macros
)

add_header(
  sys_ipc_macros
  HDR
    sys-ipc-macros.h
)

add_header(
  sys_mount_macros
  HDR
    sys-mount-macros.h
)

add_header(
  sys_personality_macros
  HDR
    sys-personality-macros.h
)

add_header(
  sys_random_macros
  HDR
    sys-random-macros.h
)

add_header(
  sys_sem_macros
  HDR
    sys-sem-macros.h
)

add_header(
  sys_shm_macros
  HDR
    sys-shm-macros.h
)

add_header(
  sys_socket_macros
  HDR
    sys-socket-macros.h
)

add_header(
  net_if_macros
  HDR
    net-if-macros.h
)

add_header(
  netinet_tcp_macros
  HDR
    netinet-tcp-macros.h
)

add_header(
  netdb_macros
  HDR
    netdb-macros.h
)

add_header(
  sys_wait_macros
  HDR
    sys-wait-macros.h
)

add_header(
  sys_xattr_macros
  HDR
    sys-xattr-macros.h
)

add_header(
  sys_sysmacros_macros
  HDR
    sys-sysmacros-macros.h
)

add_header(
  time_macros
  HDR
    time-macros.h
)

add_header(
  sys_resource_macros
  HDR
    sys-resource-macros.h
)

add_header(
  sys_statfs_macros
  HDR
    sys-statfs-macros.h
)

add_header(
  sys_swap_macros
  HDR
    sys-swap-macros.h
)

add_header(
  sys_time_macros
  HDR
    sys-time-macros.h
)

add_header(
  sys_timerfd_macros
  HDR
    sys-timerfd-macros.h
  DEPENDS
    .fcntl_macros
)

add_header(
  unistd_macros
  HDR
    unistd-macros.h
)

add_header(
  signal_macros
  HDR
    signal-macros.h
)

add_header(
  termios_macros
  HDR
    termios-macros.h
)

add_header(
  stdio_macros
  HDR
    stdio-macros.h
)
