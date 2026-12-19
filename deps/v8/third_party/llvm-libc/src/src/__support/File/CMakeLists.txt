add_header_library(
  file_io_result
  HDRS
    file_io_result.h
)

if(NOT (TARGET libc.src.__support.threads.mutex)
    OR LIBC_TARGET_OS_IS_GPU)
  # Not all platforms have a mutex implementation. If mutex is unvailable,
  # we just skip everything about files.
  return()
endif()

add_header_library(
  file
  HDRS
    file.h
    file_mode.h
  DEPENDS
    .file_io_result
    libc.hdr.errno_macros
    libc.hdr.stdint_proxy
    libc.hdr.stdio_macros
    libc.hdr.types.off_t
    libc.hdr.types.size_t
    libc.hdr.types.wchar_t
    libc.hdr.types.wint_t
    libc.src.__support.CPP.limits
    libc.src.__support.CPP.optional
    libc.src.__support.CPP.type_traits
    libc.src.__support.CPP.utility
    libc.src.__support.error_or
    libc.src.__support.libc_assert
    libc.src.__support.macros.attributes
    libc.src.__support.macros.config
    libc.src.__support.macros.optimization
    libc.src.__support.threads.mutex
    libc.src.__support.wchar.mbstate
)

add_header_library(
  file_impl
  HDRS
    file_impl.h
  DEPENDS
    .file
    .file_io_result
    libc.hdr.errno_macros
    libc.hdr.func.realloc
    libc.hdr.stdint_proxy
    libc.hdr.stdio_macros
    libc.hdr.types.char32_t
    libc.hdr.types.char8_t
    libc.hdr.types.off_t
    libc.hdr.types.size_t
    libc.hdr.types.wchar_t
    libc.hdr.types.wint_t
    libc.hdr.wchar_macros
    libc.src.__support.alloc_checker
    libc.src.__support.CPP.limits
    libc.src.__support.CPP.new
    libc.src.__support.CPP.optional
    libc.src.__support.CPP.span
    libc.src.__support.error_or
    libc.src.__support.libc_assert
    libc.src.__support.macros.config
    libc.src.__support.macros.optimization
    libc.src.__support.threads.mutex
    libc.src.__support.wchar.character_converter
    libc.src.__support.wchar.mbstate
    libc.src.__support.wchar.wcrtomb
    libc.src.string.memory_utils.inline_memcpy
)

add_header_library(
  line_reader
  HDRS
    line_reader.h
  DEPENDS
    .file
    libc.hdr.errno_macros
    libc.hdr.types.size_t
    libc.src.__support.CPP.limits
    libc.src.__support.CPP.span
    libc.src.__support.dynamic_buffer
    libc.src.__support.error_or
    libc.src.__support.libc_assert
    libc.src.__support.macros.attributes
    libc.src.__support.macros.config
    libc.src.__support.macros.optimization
)

add_header_library(
  dir_scan_result
  HDRS
    dir_scan_result.h
  DEPENDS
    libc.hdr.types.struct_dirent
    libc.src.__support.macros.attributes
    libc.src.__support.macros.config
)

add_header_library(
  dir_scan_impl
  HDRS
    dir_scan_impl.h
  DEPENDS
    .dir_scan_result
    libc.hdr.errno_macros
    libc.hdr.stdint_proxy
    libc.hdr.types.struct_dirent
    libc.src.__support.CPP.limits
    libc.src.__support.CPP.new
    libc.src.__support.CPP.unique_ptr
    libc.src.__support.checked_ptr
    libc.src.__support.error_or
    libc.src.__support.macros.attributes
    libc.src.__support.macros.config
    libc.src.__support.macros.optimization
    libc.src.stdlib.qsort_util
    libc.src.string.memory_utils.inline_memcpy
)

add_object_library(
  dir
  SRCS
    dir.cpp
  HDRS
    dir.h
  DEPENDS
    .dir_scan_impl
    .dir_scan_result
    libc.src.__support.CPP.mutex
    libc.src.__support.CPP.new
    libc.src.__support.CPP.span
    libc.src.__support.threads.mutex
    libc.src.__support.error_or
    libc.hdr.errno_macros
    libc.hdr.types.struct_dirent
)

if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${LIBC_TARGET_OS})
  return()
endif()

add_subdirectory(${LIBC_TARGET_OS})

set(target_file libc.src.__support.File.${LIBC_TARGET_OS}.file)

if(TARGET ${target_file})
  add_header_library(
    platform_file_hdr
    HDRS
      platform_file.h
    DEPENDS
      .${LIBC_TARGET_OS}.file
      libc.src.__support.macros.properties.os
  )
endif()

add_object_library(
  platform_file
  ALIAS
    ${target_file}
  DEPENDS
    ${target_file}
)

set(target_dir libc.src.__support.File.${LIBC_TARGET_OS}.${LIBC_TARGET_OS}_dir)
if(NOT TARGET ${target_dir})
  return()
endif()

add_object_library(
  platform_dir
  ALIAS
    ${target_dir}
  DEPENDS
    ${target_dir}
)
