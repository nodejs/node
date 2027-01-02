{
  'variables': {
    'v8_use_siphash%': 0,
    'v8_trace_maps%': 0,
    'v8_enable_pointer_compression%': 0,
    'v8_enable_31bit_smis_on_64bit_arch%': 0,
    'force_dynamic_crt%': 0,
    'node_builtin_modules_path%': '',
    # `node` executable target name.
    'node_core_target_name%': 'node',
    # `libnode` target type, `static_library` if `node_shared` is false and `shared_library` if `node_shared` is true.
    'node_lib_type%': 'static_library',
    # `libnode` target name, can be a `static_library` or `shared_library` based on `node_shared`.
    # NOTE: Gyp will prefix this with `lib` if this name does not start with `lib`.
    'node_lib_target_name%': 'libnode',
    'node_module_version%': '',
    'node_no_browser_globals%': 'false',
    'node_shared_abseil%': 'false',
    'node_shared_brotli%': 'false',
    'node_shared_cares%': 'false',
    'node_shared_gtest%': 'false',
    'node_shared_gtest_libraries%': [],
    'node_shared_hdr_histogram%': 'false',
    'node_shared_highway%': 'false',
    'node_shared_http_parser%': 'false',
    'node_shared_libuv%': 'false',
    'node_shared_lief%': 'false',
    'node_shared_merve%': 'false',
    'node_shared_nbytes%': 'false',
    'node_shared_nghttp2%': 'false',
    'node_shared_openssl%': 'false',
    'node_shared_perfetto%': 'false',
    'node_shared_sqlite%': 'false',
    'node_shared_ffi%': 'false',
    'node_shared_temporal_capi%': 'false',
    'node_shared_uvwasi%': 'false',
    'node_shared_v8_zlib%': 'false',
    'node_shared_zlib%': 'false',
    'node_shared_zstd%': 'false',
    'node_shared%': 'false',
    'node_snapshot_main%': '',
    'node_use_amaro%': 'true',
    'node_use_bundled_v8%': 'true',
    'node_use_lief%': 'false',
    'node_use_node_snapshot%': 'false',
    'node_use_openssl%': 'true',
    'node_use_quic%': 'false',
    'node_use_dtls%': 'false',
    'node_use_sqlite%': 'true',
    'node_use_toml%': 'false',
    'node_use_ffi%': 'false',
    'node_use_yaml%': 'true',
    'node_use_v8_platform%': 'true',
    'node_enable_v8_vtunejit%': 'false',
    'node_v8_options%': '',
    'node_write_snapshot_as_string_literals': 'true',
    'ossfuzz' : 'false',
    'linked_module_files': [
    ],
    # We list the deps/ files out instead of globbing them in js2c.cc since we
    # only include a subset of all the files under these directories.
    # The lengths of their file names combined should not exceed the
    # Windows command length limit or there would be an error.
    # See https://docs.microsoft.com/en-us/troubleshoot/windows-client/shell-experience/command-line-string-limitation
    'library_files': [
      '<@(node_library_files)',
      '<@(linked_module_files)',
    ],
    'deps_files': [
      'deps/v8/tools/splaytree.mjs',
      'deps/v8/tools/codemap.mjs',
      'deps/v8/tools/consarray.mjs',
      'deps/v8/tools/csvparser.mjs',
      'deps/v8/tools/profile.mjs',
      'deps/v8/tools/profile_view.mjs',
      'deps/v8/tools/logreader.mjs',
      'deps/v8/tools/arguments.mjs',
      'deps/v8/tools/tickprocessor.mjs',
      'deps/v8/tools/sourcemap.mjs',
      'deps/v8/tools/tickprocessor-driver.mjs',
      'deps/acorn/acorn/dist/acorn.js',
      'deps/acorn/acorn-walk/dist/walk.js',
      'deps/logger/lib/internal/errors.js',
      'deps/logger/lib/internal/logger/dispatch.js',
      'deps/logger/lib/internal/logger/objects.js',
      'deps/logger/lib/internal/logger/providers/aggregate.js',
      'deps/logger/lib/internal/logger/providers/console.js',
      'deps/logger/lib/internal/logger/providers/event.js',
      'deps/logger/lib/internal/logger/serializer.js',
      'deps/logger/lib/internal/logger/stdio-lock.js',
      'deps/logger/lib/internal/primordials.js',
      'deps/logger/lib/internal/util.js',
      'deps/logger/lib/internal/validators.js',
      'deps/logger/lib/logger.js',
      '<@(node_builtin_shareable_builtins)',
    ],
    'node_sources': [
      'src/api/async_resource.cc',
      'src/api/callback.cc',
      'src/api/embed_helpers.cc',
      'src/api/encoding.cc',
      'src/api/environment.cc',
      'src/api/exceptions.cc',
      'src/api/hooks.cc',
      'src/api/utils.cc',
      'src/async_context_frame.cc',
      'src/async_wrap.cc',
      'src/base_object.cc',
      'src/builtin_info.cc',
      'src/cares_wrap.cc',
      'src/cleanup_queue.cc',
      'src/compile_cache.cc',
      'src/connect_wrap.cc',
      'src/connection_wrap.cc',
      'src/crc64_nvme.cc',
      'src/dataqueue/queue.cc',
      'src/debug_utils.cc',
      'src/embedded_data.cc',
      'src/encoding_binding.cc',
      'src/env.cc',
      'src/fs_event_wrap.cc',
      'src/glob/glob_matcher.cc',
      'src/glob/glob_unicode.cc',
      'src/glob/glob_walker.cc',
      'src/glob/node_glob.cc',
      'src/glob/glob_parser.cc',
      'src/glob/glob_program.cc',
      'src/handle_wrap.cc',
      'src/heap_utils.cc',
      'src/histogram.cc',
      'src/internal_only_v8.cc',
      'src/js_native_api.h',
      'src/js_native_api_types.h',
      'src/js_native_api_v8.cc',
      'src/js_native_api_v8.h',
      'src/js_native_api_v8_internals.h',
      'src/js_stream.cc',
      'src/json_utils.cc',
      'src/module_wrap.cc',
      'src/node.cc',
      'src/node_api.cc',
      'src/node_binding.cc',
      'src/node_blob.cc',
      'src/node_buffer.cc',
      'src/node_builtins.cc',
      'src/node_config.cc',
      'src/node_config_file.cc',
      'src/node_constants.cc',
      'src/node_cjs_lexer.cc',
      'src/node_contextify.cc',
      'src/node_credentials.cc',
      'src/node_debug.cc',
      'src/node_dir.cc',
      'src/node_dotenv.cc',
      'src/node_env_var.cc',
      'src/node_errors.cc',
      'src/node_external_reference.cc',
      'src/node_file.cc',
      'src/node_file_utils.cc',
      'src/node_hash.cc',
      'src/node_http_parser.cc',
      'src/node_http2.cc',
      'src/node_i18n.cc',
      'src/node_ipc_serdes.cc',
      'src/node_json5.cc',
      'src/node_locks.cc',
      'src/node_main_instance.cc',
      'src/node_messaging.cc',
      'src/node_metadata.cc',
      'src/node_diagnostics_channel.cc',
      'src/node_modules.cc',
      'src/node_options.cc',
      'src/node_os.cc',
      'src/node_perf.cc',
      'src/node_platform.cc',
      'src/node_profiling.cc',
      'src/node_postmortem_metadata.cc',
      'src/node_process_events.cc',
      'src/node_process_methods.cc',
      'src/node_process_object.cc',
      'src/node_realm.cc',
      'src/node_report.cc',
      'src/node_report_module.cc',
      'src/node_report_utils.cc',
      'src/node_sea.cc',
      'src/node_sea_bin.cc',
      'src/node_serdes.cc',
      'src/node_snapshotable.cc',
      'src/node_sockaddr.cc',
      'src/node_stat_watcher.cc',
      'src/node_symbols.cc',
      'src/node_task_queue.cc',
      'src/node_task_runner.cc',
      'src/node_trace_events.cc',
      'src/node_types.cc',
      'src/node_url.cc',
      'src/node_url_pattern.cc',
      'src/node_util.cc',
      'src/node_v8.cc',
      'src/node_wasi.cc',
      'src/node_wasm_web_api.cc',
      'src/node_watchdog.cc',
      'src/node_worker.cc',
      'src/node_zlib.cc',
      'src/path.cc',
      'src/permission/env_permission.cc',
      'src/permission/fs_permission.cc',
      'src/permission/permission.cc',
      'src/pipe_wrap.cc',
      'src/process_wrap.cc',
      'src/signal_wrap.cc',
      'src/spawn_sync.cc',
      'src/stream_base.cc',
      'src/stream_pipe.cc',
      'src/stream_wrap.cc',
      'src/string_bytes.cc',
      'src/string_decoder.cc',
      'src/tcp_wrap.cc',
      'src/timers.cc',
      'src/timer_wrap.cc',
      'src/tracing/agent.cc',
      'src/tracing/trace_event_helper.cc',
      'src/tracing/traced_value.cc',
      'src/tty_wrap.cc',
      'src/udp_wrap.cc',
      'src/util.cc',
      'src/uv.cc',
      # headers to make for a more pleasant IDE experience
      'src/aliased_buffer.h',
      'src/aliased_buffer-inl.h',
      'src/aliased_struct.h',
      'src/aliased_struct-inl.h',
      'src/async_context_frame.h',
      'src/async_wrap.h',
      'src/async_wrap-inl.h',
      'src/base_object.h',
      'src/base_object-inl.h',
      'src/base_object_types.h',
      'src/blob_serializer_deserializer.h',
      'src/blob_serializer_deserializer-inl.h',
      "src/builtin_info.h",
      'src/callback_queue.h',
      'src/callback_queue-inl.h',
      'src/cleanup_queue.h',
      'src/cleanup_queue-inl.h',
      'src/compile_cache.h',
      'src/connect_wrap.h',
      'src/connection_wrap.h',
      'src/cppgc_helpers.h',
      'src/crc64_nvme.h',
      'src/cppgc_helpers.cc',
      'src/dataqueue/queue.h',
      'src/debug_utils.h',
      'src/debug_utils-inl.h',
      'src/embedded_data.h',
      'src/encoding_binding.h',
      'src/env_properties.h',
      'src/env.h',
      'src/env-inl.h',
      'src/handle_wrap.h',
      'src/histogram.h',
      'src/histogram-inl.h',
      'src/js_stream.h',
      'src/json5_parser.h',
      'src/json_strip_impl.h',
      'src/json_utils.h',
      'src/memory_tracker.h',
      'src/memory_tracker-inl.h',
      'src/module_wrap.h',
      'src/node.h',
      'src/node_api.h',
      'src/node_api_types.h',
      'src/node_binding.h',
      'src/node_blob.h',
      'src/node_buffer.h',
      'src/node_builtins.h',
      'src/node_concepts.h',
      'src/node_config_file.h',
      'src/node_constants.h',
      'src/node_context_data.h',
      'src/node_contextify.h',
      'src/node_debug.h',
      'src/node_dir.h',
      'src/node_dotenv.h',
      'src/node_errors.h',
      'src/node_exit_code.h',
      'src/node_external_reference.h',
      'src/glob/glob_ast.h',
      'src/glob/glob_matcher.h',
      'src/glob/glob_parser.h',
      'src/glob/glob_program.h',
      'src/glob/glob_unicode.h',
      'src/glob/glob_walker.h',
      'src/glob/node_glob.h',
      'src/node_file.h',
      'src/node_file-inl.h',
      'src/node_http_common.h',
      'src/node_http_common-inl.h',
      'src/node_http2.h',
      'src/node_http2_state.h',
      'src/node_i18n.h',
      'src/node_internals.h',
      'src/node_locks.h',
      'src/node_main_instance.h',
      'src/node_mem.h',
      'src/node_mem-inl.h',
      'src/node_messaging.h',
      'src/node_hash.h',
      'src/node_metadata.h',
      'src/node_mutex.h',
      'src/node_diagnostics_channel.h',
      'src/node_modules.h',
      'src/node_object_wrap.h',
      'src/node_options.h',
      'src/node_options-inl.h',
      'src/node_perf.h',
      'src/node_perf_common.h',
      'src/node_platform.h',
      'src/node_profiling.h',
      'src/node_process.h',
      'src/node_process-inl.h',
      'src/node_realm.h',
      'src/node_realm-inl.h',
      'src/node_report.h',
      'src/node_revert.h',
      'src/node_root_certs.h',
      'src/node_sea.h',
      'src/node_snapshotable.h',
      'src/node_snapshot_builder.h',
      'src/node_sockaddr.h',
      'src/node_sockaddr-inl.h',
      'src/node_stat_watcher.h',
      'src/node_union_bytes.h',
      'src/node_url.h',
      'src/node_url_pattern.h',
      'src/node_version.h',
      'src/node_v8.h',
      'src/node_v8_platform-inl.h',
      'src/node_wasi.h',
      'src/node_watchdog.h',
      'src/node_worker.h',
      'src/path.h',
      'src/permission/boolean_permission.h',
      'src/permission/env_permission.h',
      'src/permission/fs_permission.h',
      'src/permission/permission.h',
      'src/permission/permission_base.h',
      'src/pipe_wrap.h',
      'src/req_wrap.h',
      'src/req_wrap-inl.h',
      'src/spawn_sync.h',
      'src/stream_base.h',
      'src/stream_base-inl.h',
      'src/stream_pipe.h',
      'src/stream_wrap.h',
      'src/string_bytes.h',
      'src/string_decoder.h',
      'src/string_decoder-inl.h',
      'src/tcp_wrap.h',
      'src/timers.h',
      'src/tracing/agent.h',
      'src/tracing/trace_event_helper.h',
      'src/tracing/trace_event.h',
      'src/tracing/traced_value.h',
      'src/timer_wrap.h',
      'src/timer_wrap-inl.h',
      'src/tty_wrap.h',
      'src/udp_wrap.h',
      'src/util.h',
      'src/util-inl.h',
    ],
    'node_quic_sources': [
      'src/quic/bindingdata.cc',
      'src/quic/cid.cc',
      'src/quic/data.cc',
      'src/quic/defs.cc',
      'src/quic/packet.cc',
      'src/quic/preferredaddress.cc',
      'src/quic/sessionticket.cc',
      'src/quic/tokens.cc',
      'src/quic/application.cc',
      'src/quic/endpoint.cc',
      'src/quic/http3.cc',
      'src/quic/session.cc',
      'src/quic/session_manager.cc',
      'src/quic/streams.cc',
      'src/quic/tlscontext.cc',
      'src/quic/transportparams.cc',
      'src/quic/quic.cc',
      'src/quic/arena.h',
      'src/quic/bindingdata.h',
      'src/quic/cid.h',
      'src/quic/data.h',
      'src/quic/defs.h',
      'src/quic/packet.h',
      'src/quic/preferredaddress.h',
      'src/quic/sessionticket.h',
      'src/quic/tokens.h',
      'src/quic/transportparams.h',
      'src/quic/application.h',
      'src/quic/endpoint.h',
      'src/quic/http3.h',
      'src/quic/session.h',
      'src/quic/session_manager.h',
      'src/quic/streams.h',
      'src/quic/tlscontext.h',
      'src/quic/guard.h',
    ],
    'node_dtls_sources': [
      'src/dtls/dtls.cc',
      'src/dtls/dtls_context.cc',
      'src/dtls/dtls_endpoint.cc',
      'src/dtls/dtls_session.cc',
      'src/dtls/dtls.h',
      'src/dtls/dtls_context.h',
      'src/dtls/dtls_endpoint.h',
      'src/dtls/dtls_session.h',
    ],
    'node_crypto_sources': [
      'src/crypto/crypto_aes.cc',
      'src/crypto/crypto_argon2.cc',
      'src/crypto/crypto_bio.cc',
      'src/crypto/crypto_chacha20_poly1305.cc',
      'src/crypto/crypto_common.cc',
      'src/crypto/crypto_dsa.cc',
      'src/crypto/crypto_hkdf.cc',
      'src/crypto/crypto_pbkdf2.cc',
      'src/crypto/crypto_sig.cc',
      'src/crypto/crypto_timing.cc',
      'src/crypto/crypto_cipher.cc',
      'src/crypto/crypto_client_hello.cc',
      'src/crypto/crypto_context.cc',
      'src/crypto/crypto_tls_certificates.cc',
      'src/crypto/crypto_ec.cc',
      'src/crypto/crypto_kem.cc',
      'src/crypto/crypto_hmac.cc',
      'src/crypto/crypto_kmac.cc',
      'src/crypto/crypto_mac.cc',
      'src/crypto/crypto_turboshake.cc',
      'src/crypto/crypto_random.cc',
      'src/crypto/crypto_rsa.cc',
      'src/crypto/crypto_spkac.cc',
      'src/crypto/crypto_util.cc',
      'src/crypto/crypto_dh.cc',
      'src/crypto/crypto_hash.cc',
      'src/crypto/crypto_keys.cc',
      'src/crypto/crypto_keygen.cc',
      'src/crypto/crypto_pkcs12.cc',
      'src/crypto/crypto_scrypt.cc',
      'src/crypto/crypto_tls.cc',
      'src/crypto/crypto_x509.cc',
      'src/crypto/crypto_x509_gen.cc',
      'src/crypto/crypto_argon2.h',
      'src/crypto/crypto_bio.h',
      'src/crypto/crypto_dh.h',
      'src/crypto/crypto_hmac.h',
      'src/crypto/crypto_kmac.h',
      'src/crypto/crypto_mac.h',
      'src/crypto/crypto_turboshake.h',
      'src/crypto/crypto_rsa.h',
      'src/crypto/crypto_spkac.h',
      'src/crypto/crypto_util.h',
      'src/crypto/crypto_cipher.h',
      'src/crypto/crypto_client_hello.h',
      'src/crypto/crypto_common.h',
      'src/crypto/crypto_dsa.h',
      'src/crypto/crypto_hash.h',
      'src/crypto/crypto_keys.h',
      'src/crypto/crypto_keygen.h',
      'src/crypto/crypto_pkcs12.h',
      'src/crypto/crypto_scrypt.h',
      'src/crypto/crypto_tls.h',
      'src/crypto/crypto_context.h',
      'src/crypto/crypto_tls_certificates.h',
      'src/crypto/crypto_ec.h',
      'src/crypto/crypto_hkdf.h',
      'src/crypto/crypto_pbkdf2.h',
      'src/crypto/crypto_sig.h',
      'src/crypto/crypto_random.h',
      'src/crypto/crypto_timing.h',
      'src/crypto/crypto_x509.h',
      'src/crypto/crypto_x509_gen.h',
      'src/node_crypto.cc',
      'src/node_crypto.h',
    ],
    'node_tracing_perfetto_sources': [
      'src/tracing/agent_perfetto.cc',
      'src/tracing/agent_perfetto.h',
      'src/tracing/trace_event_perfetto.cc',
      'src/tracing/trace_event_perfetto.h',
    ],
    'node_tracing_legacy_sources': [
      'src/tracing/agent_legacy.cc',
      'src/tracing/agent_legacy.h',
      'src/tracing/node_trace_buffer.cc',
      'src/tracing/node_trace_buffer.h',
      'src/tracing/node_trace_writer.cc',
      'src/tracing/node_trace_writer.h',
      'src/tracing/trace_event_legacy_inl.h',
      'src/tracing/trace_event_legacy.h',
    ],
    'node_cctest_openssl_sources': [
      'test/cctest/test_node_crypto.cc',
      'test/cctest/test_node_crypto_env.cc',
      'test/cctest/test_node_crypto_params.cc',
    ],
    'node_cctest_quic_sources': [
      'test/cctest/test_quic_arena.cc',
      'test/cctest/test_quic_cid.cc',
      'test/cctest/test_quic_endpoint_hostkey.cc',
      'test/cctest/test_quic_error.cc',
      'test/cctest/test_quic_preferredaddress.cc',
      'test/cctest/test_quic_tokenbucket.cc',
      'test/cctest/test_quic_tokens.cc',
    ],
    'node_cctest_inspector_sources': [
      'test/cctest/inspector/test_main_thread_interface.cc',
      'test/cctest/inspector/test_network_requests_buffer.cc',
      'test/cctest/inspector/test_node_protocol.cc',
      'test/cctest/test_inspector_socket.cc',
      'test/cctest/test_inspector_socket_server.cc',
    ],
    'node_sqlite_sources': [
      'src/node_sqlite.cc',
      'src/node_sqlite_vfs.cc',
      'src/node_webstorage.cc',
      'src/node_sqlite.h',
      'src/node_sqlite_vfs.h',
      'src/node_webstorage.h',
    ],
    'node_yaml_sources': [
      'src/node_yaml.cc',
    ],
    'node_toml_sources': [
      'src/node_toml.cc',
    ],
    'node_ffi_sources': [
      'src/node_ffi.cc',
      'src/node_ffi.h',
      'src/ffi/platforms/arm64.cc',
      'src/ffi/platforms/loong64.cc',
      'src/ffi/platforms/ppc64.cc',
      'src/ffi/platforms/riscv64.cc',
      'src/ffi/platforms/s390x.cc',
      'src/ffi/platforms/x64.cc',
      'src/ffi/data.cc',
      'src/ffi/data.h',
      'src/ffi/fast.cc',
      'src/ffi/fast.h',
      'src/ffi/platforms/scalar_trampoline.h',
      'src/ffi/jit_memory.cc',
      'src/ffi/jit_memory.h',
      'src/ffi/types.cc',
      'src/ffi/types.h',
    ],
    'node_mksnapshot_exec': '<(PRODUCT_DIR)/<(EXECUTABLE_PREFIX)node_mksnapshot<(EXECUTABLE_SUFFIX)',
    'node_mksnapshot_wxneeded_prefix%': [],
    'node_js2c_exec': '<(PRODUCT_DIR)/<(EXECUTABLE_PREFIX)node_js2c<(EXECUTABLE_SUFFIX)',
    'conditions': [
      [ 'node_shared=="true"', {
        'node_target_type%': 'shared_library',
        'node_lib_type': 'shared_library',
      }, {
        'node_target_type%': 'executable',
      }],
      [ 'OS=="win" and '
        'node_use_openssl=="true" and '
        'node_shared_openssl=="false"', {
        'use_openssl_def%': 1,
      }, {
        'use_openssl_def%': 0,
      }],
      [ 'OS=="freebsd"', {
        'node_mksnapshot_wxneeded_prefix': [
          '<(python)',
          '<(DEPTH)/tools/freebsd-wxneeded.py',
          '--exec',
          'node_mksnapshot',
          '--',
        ],
      }],
    ],
  },

  'target_defaults': {
    # Putting these explicitly here so not to depend on `common.gypi`.
    # `common.gypi` need to be more general because it is used to build userland native addons.
    # Refs: https://github.com/nodejs/node-gyp/issues/1118
    'cflags': [ '-Wall', '-Wextra', '-Wno-unused-parameter', ],
    'xcode_settings': {
      'WARNING_CFLAGS': [
        '-Wall',
        '-Wendif-labels',
        '-W',
        '-Wno-unused-parameter',
        '-Werror=undefined-inline',
        '-Werror=extra-semi',
        '-Werror=ctad-maybe-unsupported',
      ],
    },

    'conditions': [
      ['clang==0 and OS!="win"', {
        'cflags': [ '-Wno-restrict', ],
        'cflags_cc': [
          '-Wno-invalid-constexpr',
        ],
      }],
      # TODO(joyeecheung): investigate if it breaks addons.
      # ['OS=="mac"', {
      #   'xcode_settings': {
      #     'GCC_SYMBOLS_PRIVATE_EXTERN': 'YES',  # -fvisibility=hidden
      #     'GCC_INLINES_ARE_PRIVATE_EXTERN': 'YES'  # -fvisibility-inlines-hidden
      #   },
      # }],
      # ['OS!="win" or clang==1', {
      #   'cflags': [
      #     '-fvisibility=hidden',
      #     '-fvisibility-inlines-hidden'
      #   ],
      # }],
      # Pointer authentication for ARM64.
      ['target_arch=="arm64"', {
          'target_conditions': [
              ['_toolset=="host"', {
                  'conditions': [
                      ['host_arch=="arm64"', {
                          'cflags': ['-mbranch-protection=standard'],
                      }],
                  ],
              }],
              ['_toolset=="target"', {
                  'cflags': ['-mbranch-protection=standard'],
              }],
          ],
      }],
      ['OS in "aix os400"', {
        'ldflags': [
          '-Wl,-bnoerrmsg',
        ],
      }],
      ['OS=="linux" and clang==1', {
        'libraries': ['-latomic'],
      }],
    ],
  },

  'targets': [
    {
      'target_name': '<(node_core_target_name)',
      'type': 'executable',

      'defines': [
        'NODE_ARCH="<(target_arch)"',
        'NODE_PLATFORM="<(OS)"',
        'NODE_WANT_INTERNALS=1',
      ],

      'includes': [
        'node.gypi'
      ],

      'include_dirs': [
        'src',
        'deps/v8/include',
        'deps/postject'
      ],

      'sources': [
        'src/node_main.cc'
      ],

      'dependencies': [
        '<(node_lib_target_name)',
      ],

      'msvs_settings': {
        'VCLinkerTool': {
          'GenerateMapFile': 'true', # /MAP
          'MapExports': 'true', # /MAPINFO:EXPORTS
          'RandomizedBaseAddress': 2, # enable ASLR
          'DataExecutionPrevention': 2, # enable DEP
          'AllowIsolation': 'true',
          # By default, the MSVC linker only reserves 1 MiB of stack memory for
          # each thread, whereas other platforms typically allow much larger
          # stack memory sections. We raise the limit to make it more consistent
          # across platforms and to support the few use cases that require large
          # amounts of stack memory, without having to modify the node binary.
          'StackReserveSize': 0x800000,
        },
      },

      # - "C4244: conversion from 'type1' to 'type2', possible loss of data"
      #   Ususaly safe. Disable for `dep`, enable for `src`
      'msvs_disabled_warnings!': [4244],

      'conditions': [
        [ 'node_shared_hdr_histogram=="false"', {
          'dependencies': [
            'deps/histogram/histogram.gyp:histogram',
          ],
        }],
        [ 'OS=="zos" and node_shared=="true"', {
          'sources+': [
            'src/zos_setlibpath.cc',
          ],
        }],
        [ 'error_on_warn=="true"', {
          'cflags': ['-Werror'],
          'xcode_settings': {
            'WARNING_CFLAGS': [ '-Werror' ],
          },
        }],
        ['node_shared=="true" and OS=="win"', {
          'dependencies': ['generate_node_def'],
          'msvs_settings': {
            'VCLinkerTool': {
              'ModuleDefinitionFile': '<(PRODUCT_DIR)/<(node_core_target_name).def',
            },
          },
        }],
        ['node_shared=="true" and OS in "aix os400"', {
          'dependencies': ['generate_node_exp'],
          'ldflags': [
            '-Wl,-bE:<(PRODUCT_DIR)/<(node_core_target_name).exp',
          ],
        }],
        [ 'node_shared=="false"', {
          # Keep this whole-archive section in sync with the `node_lib` target below.
          'xcode_settings': {
            'OTHER_LDFLAGS': [
              '-Wl,-force_load,<(PRODUCT_DIR)/<(STATIC_LIB_PREFIX)node_base<(STATIC_LIB_SUFFIX)',
            ],
          },
          'msvs_settings': {
            'VCLinkerTool': {
              'AdditionalOptions': [
                '/WHOLEARCHIVE:<(PRODUCT_DIR)/lib/<(STATIC_LIB_PREFIX)node_base<(STATIC_LIB_SUFFIX)',
                '/WHOLEARCHIVE:<(PRODUCT_DIR)/lib/<(STATIC_LIB_PREFIX)v8_base_without_compiler<(STATIC_LIB_SUFFIX)',
              ],
            },
          },
          'conditions': [
            ['node_use_bundled_v8=="true"', {
              'xcode_settings': {
                'OTHER_LDFLAGS': [
                  '-Wl,-force_load,<(PRODUCT_DIR)/<(STATIC_LIB_PREFIX)v8_base_without_compiler<(STATIC_LIB_SUFFIX)',
                ],
              },
            }],
            ['node_use_bundled_v8=="true" and OS != "aix" and OS != "os400" and OS != "mac" and OS != "ios"', {
              'ldflags': [
                '-Wl,--whole-archive',
                '<(obj_dir)/<(STATIC_LIB_PREFIX)node_base<(STATIC_LIB_SUFFIX)',
                '<(obj_dir)/tools/v8_gypfiles/<(STATIC_LIB_PREFIX)v8_base_without_compiler<(STATIC_LIB_SUFFIX)',
                '-Wl,--no-whole-archive',
              ],
            }],
            ['node_use_bundled_v8!="true" and OS != "aix" and OS != "os400" and OS != "mac" and OS != "ios"', {
              'ldflags': [
                '-Wl,--whole-archive',
                '<(obj_dir)/<(STATIC_LIB_PREFIX)node_base<(STATIC_LIB_SUFFIX)',
                '-Wl,--no-whole-archive',
              ],
            }],
            [ 'OS=="win"', {
              'sources': [ 'src/res/node.rc' ],
              # These system DLLs are only needed by less common code paths
              # (system certificate store, network interface queries,
              # diagnostic reports and so on). Loading them on first use
              # instead of at process start-up saves about 2.5 ms per process.
              'libraries': [ 'delayimp.lib' ],
              'msvs_settings': {
                'VCLinkerTool': {
                  'DelayLoadDLLs': [
                    'crypt32.dll',
                    'dbghelp.dll',
                    'iphlpapi.dll',
                    'ole32.dll',
                    'shell32.dll',
                    'userenv.dll',
                    'winmm.dll',
                  ],
                },
              },
            }],
          ],
        }],
        [ 'node_shared=="true"', {
          'xcode_settings': {
            'OTHER_LDFLAGS': [ '-Wl,-rpath,@loader_path', '-Wl,-rpath,@loader_path/../lib'],
          },
          'conditions': [
            ['OS=="linux" or OS=="openharmony"', {
               'ldflags': [
                 '-Wl,-rpath,\\$$ORIGIN/../lib'
               ],
            }],
          ],
        }],
        [ 'enable_lto=="true"', {
          'xcode_settings': {
            'OTHER_LDFLAGS': [
              # man ld -export_dynamic:
              # Preserves all global symbols in main executables during LTO.
              # Without this option, Link Time Optimization is allowed to
              # inline and remove global functions. This option is used when
              # a main executable may load a plug-in which requires certain
              # symbols from the main executable.
              '-Wl,-export_dynamic',
            ],
          },
        }],
        ['OS=="win"', {
          'libraries': [
            'Dbghelp.lib',
            'winmm.lib',
            'Ws2_32.lib',
          ],
        }],
        # Thin LTO for node_main.cc and linker (scoped to node_exe)
        ['node_with_ltcg=="true"', {
          'msvs_settings': {
            'VCCLCompilerTool': {
              'AdditionalOptions': ['-flto=thin'],
            },
            'VCLinkerTool': {
              'AdditionalOptions': ['-flto=thin'],
            },
          },
        }],
        # Whole-program optimization: either Thin LTO or PGO
        ['node_with_ltcg=="true" or enable_lto=="true" or enable_thin_lto=="true" or enable_pgo_generate=="true" or enable_pgo_use=="true"', {
          'msvs_settings': {
            'VCLinkerTool': {
              'OptimizeReferences': 2,             # /OPT:REF
              'EnableCOMDATFolding': 2,            # /OPT:ICF
              'LinkIncremental': 1,                # disable incremental linking
            },
          },
        }, {
          # No whole-program optimization
          'msvs_settings': {
            'VCLinkerTool': {
              'LinkIncremental': 2,                # enable incremental linking
            },
          },
        }],
      ],
      'variables': {
        'opensslconfig_internal': '<(obj_dir)/deps/openssl/openssl.cnf',
        'opensslconfig': './deps/openssl/nodejs-openssl.cnf',
      },
      'actions': [
        {
          'action_name': 'reset_openssl_cnf',
          'inputs': [ '<(opensslconfig)', ],
          'outputs': [ '<(opensslconfig_internal)', ],
          'action': [
            '<(python)', 'tools/copyfile.py',
            '<(opensslconfig)',
            '<(opensslconfig_internal)',
          ],
        },
      ],
    }, # node_core_target_name
    {
      'target_name': 'node_base',
      'type': 'static_library',
      'includes': [
        'node.gypi',
      ],

      'include_dirs': [
        'src',
        'deps/postject',
        '<(SHARED_INTERMEDIATE_DIR)' # for node_natives.h
      ],
      'dependencies': [
        'node_js2c#host',
      ],

      'sources': [
        '<@(node_sources)',
        # Dependency headers
        'deps/v8/include/v8.h',
        'deps/postject/postject-api.h',
        # node.gyp is added by default, common.gypi is added for change detection
        'common.gypi',
      ],

      'variables': {
        'openssl_system_ca_path%': '',
        'openssl_default_cipher_list%': '',
      },

      'defines': [
        'NODE_ARCH="<(target_arch)"',
        'NODE_PLATFORM="<(OS)"',
        'NODE_WANT_INTERNALS=1',
        # Define NAPI_EXPERIMENTAL to enable Node-API experimental function symbols being exposed.
        'NAPI_EXPERIMENTAL=1',
        'NODE_API_EXPERIMENTAL_NO_WARNING=1',
        # Warn when using deprecated V8 APIs.
        'V8_DEPRECATION_WARNINGS=1',
        'NODE_OPENSSL_SYSTEM_CERT_PATH="<(openssl_system_ca_path)"',
        "SQLITE_ENABLE_SESSION"
      ],

      # - "C4244: conversion from 'type1' to 'type2', possible loss of data"
      #   Ususaly safe. Disable for `dep`, enable for `src`
      'msvs_disabled_warnings!': [4244],

      'conditions': [
        [ 'openssl_default_cipher_list!=""', {
          'defines': [
            'NODE_OPENSSL_DEFAULT_CIPHER_LIST="<(openssl_default_cipher_list)"'
           ]
        }],
        [ 'suppress_all_error_on_warn=="false"', {
          'cflags': ['-Werror=unused-result'],
        }],
        [ 'error_on_warn=="true"', {
          'cflags': ['-Werror'],
          'xcode_settings': {
            'WARNING_CFLAGS': [ '-Werror' ],
          },
        }],
        [ 'node_builtin_modules_path!=""', {
          'defines': [ 'NODE_BUILTIN_MODULES_PATH="<(node_builtin_modules_path)"' ],
        }],
        [ 'node_use_bundled_v8!="false" and node_shared_abseil=="false"', {
          'dependencies': [ 'tools/v8_gypfiles/abseil.gyp:abseil' ],
        }],
        [ 'node_shared_gtest=="false"', {
          'dependencies': [
            'deps/googletest/googletest.gyp:gtest_prod',
          ],
        }],
        [ 'node_shared_hdr_histogram=="false"', {
          'dependencies': [
            'deps/histogram/histogram.gyp:histogram',
          ],
        }],
        [ 'node_shared_nbytes=="false"', {
          'dependencies': [
            'deps/nbytes/nbytes.gyp:nbytes',
          ],
        }],
        [ 'node_use_sqlite=="true"', {
          'sources': [
            '<@(node_sqlite_sources)',
          ],
        }],
        [ 'node_use_toml=="true"', {
          'sources': [
            '<@(node_toml_sources)',
          ],
          'dependencies': [
            'deps/pomodoro/pomodoro.gyp:pomodoro',
          ],
        }],
        [ 'node_use_ffi=="true"', {
          'sources': [
            '<@(node_ffi_sources)',
          ],
          'conditions': [
            [ 'node_shared_ffi=="false"', {
              'dependencies': [
                'deps/libffi/libffi.gyp:libffi',
              ],
            }],
          ],
        }],
        [ 'node_use_yaml=="true"', {
          'sources': [
            '<@(node_yaml_sources)',
          ],
          'dependencies': [
            'deps/igname/igname.gyp:igname',
          ],
        }],
        [ 'v8_use_perfetto==1', {
          'sources': [
            '<@(node_tracing_perfetto_sources)',
          ],
          'conditions': [
            ['node_shared_perfetto=="false"', {
              'dependencies': [
                'deps/perfetto/perfetto.gyp:perfetto_sdk',
              ],
            }],
          ],
        }, {
          'sources': [
            '<@(node_tracing_legacy_sources)',
          ],
        }],
        [ 'v8_enable_inspector==1', {
          'includes' : [ 'src/inspector/node_inspector.gypi' ],
        }, {
          'defines': [ 'HAVE_INSPECTOR=0' ]
        }],
        [ 'OS=="win"', {
          'libraries': [
            'Dbghelp',
            'Psapi',
            'Winmm',
            'Ws2_32',
          ],
        }],
        [ 'OS=="zos"', {
          'sources+': [
            'src/node_zos.h',
            'src/node_zos.cc',
          ],
          'conditions': [
            [ 'node_shared=="true"', {
              'ldflags+': [ '-Wl,-bedit=no' ],
            }],
          ],
        }],
        [ 'node_use_openssl=="true"', {
          'sources': [
            '<@(node_crypto_sources)',
          ],
          'dependencies': [
            'deps/ncrypto/ncrypto.gyp:ncrypto',
          ],
        }],
        [ 'node_use_lief=="true" and node_shared_lief=="false"', {
          'defines': [ 'HAVE_LIEF=1' ],
          'dependencies': [ 'deps/LIEF/lief.gyp:liblief' ],
        }],
        [ 'node_use_lief=="true" and node_shared_lief=="true"', {
          'defines': [ 'HAVE_LIEF=1' ],
        }],
        [ 'node_use_quic=="true"', {
          'sources': [
            '<@(node_quic_sources)',
          ],
        }],
        [ 'node_use_dtls=="true"', {
          'sources': [
            '<@(node_dtls_sources)',
          ],
        }],
        [ 'use_openssl_def==1', {
          # TODO(bnoordhuis) Make all platforms export the same list of symbols.
          # Teach mkssldef.py to generate linker maps that UNIX linkers understand.
          'variables': {
            'mkssldef_flags': [
              # Categories to export.
              '-CAES,ARGON2,BF,BIO,DES,DH,DSA,EC,ECDH,ECDSA,ENGINE,EVP,HMAC,'
              'MD4,MD5,PSK,RC2,RC4,RSA,SHA,SHA0,SHA1,SHA256,SHA512,SOCK,STDIO,'
              'TLSEXT,UI,FP_API,TLS1_METHOD,TLS1_1_METHOD,TLS1_2_METHOD,'
              'SCRYPT,OCSP,NEXTPROTONEG,RMD160,CAST,DEPRECATEDIN_1_1_0,'
              'DEPRECATEDIN_1_2_0,DEPRECATEDIN_3_0',
              # Defines.
              '-DWIN32',
              # Symbols to filter from the export list.
              '-X^DSO',
              '-X^_',
              '-X^private_',
              # Base generated DEF on zlib.def
              '-Bdeps/zlib/win32/zlib.def'
            ],
          },
          'actions': [
            {
              'action_name': 'mkssldef',
              'inputs': [
                'deps/openssl/openssl/util/libcrypto.num',
                'deps/openssl/openssl/util/libssl.num',
              ],
              'outputs': ['<(SHARED_INTERMEDIATE_DIR)/openssl.def'],
              'process_outputs_as_sources': 1,
              'action': [
                '<(python)',
                'tools/mkssldef.py',
                '<@(mkssldef_flags)',
                '-o',
                '<@(_outputs)',
                '<@(_inputs)',
              ],
            },
          ],
        }],
        [ 'debug_nghttp2==1', {
          'defines': [ 'NODE_DEBUG_NGHTTP2=1' ]
        }],
        # Thin LTO for node sources (scoped to node_base, not global)
        ['node_with_ltcg=="true"', {
          'msvs_settings': {
            'VCCLCompilerTool': {
              'AdditionalOptions': ['-flto=thin'],
            },
            'VCLibrarianTool': {
              'AdditionalOptions': ['-flto=thin'],
            },
          },
        }],
      ],
      'actions': [
        {
          'action_name': 'node_js2c',
          'process_outputs_as_sources': 1,
          'inputs': [
            '<(node_js2c_exec)',
            '<@(library_files)',
            '<@(deps_files)',
            'config.gypi'
          ],
          'conditions': [
            [ 'node_builtin_modules_path!=""', {
              # When loading builtins from disk, JS source files do not need
              # to trigger rebuilds since the binary reads them at runtime.
              'inputs!': [
                '<@(library_files)',
                '<@(deps_files)',
              ],
            }],
          ],
          'outputs': [
            '<(SHARED_INTERMEDIATE_DIR)/node_javascript.cc',
          ],
          'action': [
            '<@(emulator)',
            '<(node_js2c_exec)',
            '<@(_outputs)',
            'lib',
            'config.gypi',
            '<@(deps_files)',
            '<@(linked_module_files)',
          ],
        },
      ],
    }, # node_base
    {
      'target_name': '<(node_lib_target_name)',
      'type': '<(node_lib_type)',
      'includes': [
        'node.gypi',
      ],

      'include_dirs': [
        'src',
        'deps/v8/include',
        'deps/uv/include',
      ],

      'dependencies': [
        'node_base',
      ],

      'defines': [
        'NODE_ARCH="<(target_arch)"',
        'NODE_PLATFORM="<(OS)"',
        'NODE_WANT_INTERNALS=1',
      ],

      'sources': [
        # javascript files to make for an even more pleasant IDE experience
        '<@(library_files)',
        '<@(deps_files)',
      ],

      'conditions': [
        [ 'node_builtin_modules_path!=""', {
          # When loading builtins from disk, JS source files do not need to
          # trigger rebuilds since the binary reads them at runtime.
          'sources!': [
            '<@(library_files)',
            '<@(deps_files)',
          ],
        }],
        ['node_use_node_snapshot=="true"', {
          'dependencies': [
            'node_mksnapshot',
          ],
          'conditions': [
            ['node_snapshot_main!=""', {
              'actions': [
                {
                  'action_name': 'node_mksnapshot',
                  'process_outputs_as_sources': 1,
                  'inputs': [
                    '<(node_mksnapshot_exec)',
                    '<(node_snapshot_main)',
                  ],
                  'outputs': [
                    '<(SHARED_INTERMEDIATE_DIR)/node_snapshot.cc',
                  ],
                  'action': [
                    '<@(node_mksnapshot_wxneeded_prefix)',
                    '<@(emulator)',
                    '<(node_mksnapshot_exec)',
                    '--build-snapshot',
                    '<(node_snapshot_main)',
                    '<@(_outputs)',
                  ],
                },
              ],
            }, {
              'actions': [
                {
                  'action_name': 'node_mksnapshot',
                  'process_outputs_as_sources': 1,
                  'inputs': [
                    '<(node_mksnapshot_exec)',
                  ],
                  'outputs': [
                    '<(SHARED_INTERMEDIATE_DIR)/node_snapshot.cc',
                  ],
                  'action': [
                    '<@(node_mksnapshot_wxneeded_prefix)',
                    '<@(emulator)',
                    '<@(_inputs)',
                    '<@(_outputs)',
                  ],
                },
              ],
            }],
          ],
          }, {
          'sources': [
            'src/node_snapshot_stub.cc'
          ],
        }],
        [ 'node_shared=="true"', {
          # Keep this whole-archive section in sync with the `node_exe` target above.
          'xcode_settings': {
            'OTHER_LDFLAGS': [
              '-Wl,-force_load,<(PRODUCT_DIR)/<(STATIC_LIB_PREFIX)node_base<(STATIC_LIB_SUFFIX)',
            ],
          },
          'msvs_settings': {
            'VCLinkerTool': {
              'AdditionalOptions': [
                '/WHOLEARCHIVE:<(PRODUCT_DIR)/lib/<(STATIC_LIB_PREFIX)node_base<(STATIC_LIB_SUFFIX)',
                '/WHOLEARCHIVE:<(PRODUCT_DIR)/lib/<(STATIC_LIB_PREFIX)v8_base_without_compiler<(STATIC_LIB_SUFFIX)',
              ],
            },
          },
          'conditions': [
            ['node_use_bundled_v8=="true"', {
              'xcode_settings': {
                'OTHER_LDFLAGS': [
                  '-Wl,-force_load,<(PRODUCT_DIR)/<(STATIC_LIB_PREFIX)v8_base_without_compiler<(STATIC_LIB_SUFFIX)',
                ],
              },
            }],
            # gyp automatically applies `--whole-archive` to static dependencies of `shared_library` targets.
            # No need to add the flags again here.
          ],
        }],
        [ 'node_shared=="true" and node_module_version!="" and OS!="win"', {
          'product_extension': '<(shlib_suffix)',
          'xcode_settings': {
            'LD_DYLIB_INSTALL_NAME':
              '@rpath/lib<(node_core_target_name).<(shlib_suffix)'
          },
        }],
        ['node_shared=="true" and OS in "aix os400"', {
          'ldflags': ['--shared'],
          'direct_dependent_settings': {
            'ldflags': [ '-Wl,-brtl' ],
          },
        }],
        ['OS in "aix os400"', {
          'conditions': [
            ['node_use_node_snapshot=="true"', {
              'variables': {
                'expfile_extra_inputs': [
                  '<(obj_dir)/<(node_lib_target_name)/gen/node_snapshot.o',
                ],
              },
            }, {
              'variables': {
                'expfile_extra_inputs': [
                  '<(obj_dir)/<(node_lib_target_name)/src/node_snapshot_stub.o',
                ],
              },
            }],
          ],
        }],
        [ 'node_shared=="true" and OS=="win"', {
          'sources': [
            'src/res/node.rc',
          ],
          'libraries': [
            'Dbghelp.lib',
            'winmm.lib',
            'Ws2_32.lib',
          ],
        }],
      ],
    }, # node_lib_target_name
    { # fuzz_env
      'target_name': 'fuzz_env',
      'type': 'executable',
      'dependencies': [
        '<(node_lib_target_name)',
      ],

      'includes': [
        'node.gypi'
      ],
      'include_dirs': [
        'src',
        'tools/msvs/genfiles',
        'deps/v8/include',
        'deps/cares/include',
        'deps/uv/include',
        'test/cctest',
      ],

      'defines': [
        'NODE_ARCH="<(target_arch)"',
        'NODE_PLATFORM="<(OS)"',
        'NODE_WANT_INTERNALS=1',
      ],
      'sources': [
        'test/fuzzers/fuzz_env.cc',
      ],
      'conditions': [
        [ 'node_shared_hdr_histogram=="false"', {
          'dependencies': [
            'deps/histogram/histogram.gyp:histogram',
          ],
        }],
        ['OS=="linux" or OS=="openharmony"', {
          'ldflags': [ '-fsanitize=fuzzer' ]
        }],
        # Ensure that ossfuzz flag has been set and that we are on Linux
        [ 'OS not in "linux openharmony" or ossfuzz!="true"', {
          'type': 'none',
        }],
        # Avoid excessive LTO
        ['enable_lto=="true"', {
          'ldflags': [ '-fno-lto' ],
        }],
      ],
    }, # fuzz_env
    { # fuzz_strings
      'target_name': 'fuzz_strings',
      'type': 'executable',
      'dependencies': [
        '<(node_lib_target_name)',
      ],
      'includes': [
        'node.gypi'
      ],
      'include_dirs': [
        'src',
        'tools/msvs/genfiles',
        'deps/v8/include',
        'deps/cares/include',
        'deps/uv/include',
        'test/cctest',
      ],
      'defines': [
        'NODE_ARCH="<(target_arch)"',
        'NODE_PLATFORM="<(OS)"',
        'NODE_WANT_INTERNALS=1',
      ],
      'sources': [
        'test/fuzzers/fuzz_strings.cc',
      ],
      'conditions': [
        [ 'node_shared_gtest=="false"', {
          'dependencies': [
            'deps/googletest/googletest.gyp:gtest_prod',
          ],
        }],
        [ 'node_shared_hdr_histogram=="false"', {
          'dependencies': [
            'deps/histogram/histogram.gyp:histogram',
          ],
        }],
        [ 'node_shared_nbytes=="false"', {
          'dependencies': [
            'deps/nbytes/nbytes.gyp:nbytes',
          ],
        }],
        [ 'node_shared_uvwasi=="false"', {
          'dependencies': [ 'deps/uvwasi/uvwasi.gyp:uvwasi' ],
          'include_dirs': [ 'deps/uvwasi/include' ],
        }],
        ['OS=="linux" or OS=="openharmony"', {
          'ldflags': [ '-fsanitize=fuzzer' ]
        }],
        # Ensure that ossfuzz flag has been set and that we are on Linux
        [ 'OS not in "linux openharmony" or ossfuzz!="true"', {
          'type': 'none',
        }],
        # Avoid excessive LTO
        ['enable_lto=="true"', {
          'ldflags': [ '-fno-lto' ],
        }],
      ],
    }, # fuzz_strings
    {
      'target_name': 'cctest',
      'type': 'executable',

      'dependencies': [
        '<(node_lib_target_name)',
      ],

      'includes': [
        'node.gypi'
      ],

      'include_dirs': [
        'src',
        'tools/msvs/genfiles',
        'deps/v8/include',
        'deps/cares/include',
        'deps/uv/include',
        'test/cctest',
      ],

      'defines': [
        'NODE_ARCH="<(target_arch)"',
        'NODE_PLATFORM="<(OS)"',
        'NODE_WANT_INTERNALS=1',
      ],

      'sources': [ '<@(node_cctest_sources)' ],

      'conditions': [
        [ 'node_shared_gtest=="false"', {
          'dependencies': [
            'deps/googletest/googletest.gyp:gtest',
            'deps/googletest/googletest.gyp:gtest_main',
          ],
        }],
        [ 'node_shared_gtest=="true"', {
          'libraries': [ '<@(node_shared_gtest_libraries)' ],
        }],
        [ 'node_use_bundled_v8!="false" and node_shared_abseil=="false"', {
          'dependencies': [ 'tools/v8_gypfiles/abseil.gyp:abseil' ],
        }],
        [ 'node_shared_hdr_histogram=="false"', {
          'dependencies': [
            'deps/histogram/histogram.gyp:histogram',
          ],
        }],
        [ 'node_shared_nbytes=="false"', {
          'dependencies': [
            'deps/nbytes/nbytes.gyp:nbytes',
          ],
        }],
        [ 'node_use_openssl=="true"', {
          'defines': [
            'HAVE_OPENSSL=1',
          ],
          'dependencies': [
            'deps/ncrypto/ncrypto.gyp:ncrypto',
          ],
        }, {
          'sources!': [ '<@(node_cctest_openssl_sources)' ],
        }],
        [ 'node_use_quic!="true"', {
          'sources!': [ '<@(node_cctest_quic_sources)' ],
        }],
        [ 'v8_use_perfetto==1 and node_shared_perfetto=="false"', {
          'dependencies': [
            'deps/perfetto/perfetto.gyp:perfetto_sdk',
          ],
        }],
        ['v8_enable_inspector==1', {
          'defines': [
            'HAVE_INSPECTOR=1',
          ],
          'include_dirs': [
            # TODO(legendecas): make node_inspector.gypi a dependable target.
            '<(SHARED_INTERMEDIATE_DIR)', # for inspector
            '<(SHARED_INTERMEDIATE_DIR)/src', # for inspector
          ],
          'dependencies': [
            'deps/inspector_protocol/inspector_protocol.gyp:crdtp',
          ],
        }, {
           'defines': [
             'HAVE_INSPECTOR=0',
           ],
           'sources!': [ '<@(node_cctest_inspector_sources)' ],
        }],
        ['OS=="solaris"', {
          'ldflags': [ '-I<(SHARED_INTERMEDIATE_DIR)' ]
        }],
        # Skip cctest while building shared lib node for Windows
        [ 'OS=="win" and node_shared=="true"', {
          'type': 'none',
        }],
        [ 'node_shared=="true"', {
          'xcode_settings': {
            'OTHER_LDFLAGS': [ '-Wl,-rpath,@loader_path', ],
          },
        }],
        ['OS=="win"', {
          'libraries': [
            'Dbghelp.lib',
            'winmm.lib',
            'Ws2_32.lib',
          ],
        }],
        # Avoid excessive LTO
        ['enable_lto=="true"', {
          'ldflags': [ '-fno-lto' ],
        }],
        ['node_with_ltcg=="true" or enable_lto=="true" or enable_thin_lto=="true"', {
          'msvs_settings': {
            'VCCLCompilerTool': {
              'AdditionalOptions': ['-fno-lto'],
            },
            'VCLinkerTool': {
              'AdditionalOptions': ['-fno-lto'],
            },
          },
        }],
      ],
    }, # cctest

    {
      'target_name': 'embedtest',
      'type': 'executable',

      'dependencies': [
        '<(node_lib_target_name)',
      ],

      'includes': [
        'node.gypi'
      ],

      'include_dirs': [
        'src',
        'tools',
        'tools/msvs/genfiles',
        'deps/v8/include',
        'deps/cares/include',
        'deps/uv/include',
        'test/embedding',
      ],

      'sources': [
        'test/embedding/embedtest.cc',
      ],

      'conditions': [
        [ 'OS=="zos"', {
          'sources+': [
            'src/zos_setlibpath.cc',
          ],
        }],
        ['OS=="solaris"', {
          'ldflags': [ '-I<(SHARED_INTERMEDIATE_DIR)' ]
        }],
        # Skip cctest while building shared lib node for Windows
        [ 'OS=="win" and node_shared=="true"', {
          'type': 'none',
        }],
        [ 'node_shared=="true"', {
          'xcode_settings': {
            'OTHER_LDFLAGS': [ '-Wl,-rpath,@loader_path', ],
          },
        }],
        [ 'node_shared_hdr_histogram=="false"', {
          'dependencies': [
            'deps/histogram/histogram.gyp:histogram',
          ],
        }],
        [ 'node_shared_nbytes=="false"', {
          'dependencies': [
            'deps/nbytes/nbytes.gyp:nbytes',
          ],
        }],
        ['OS=="win"', {
          'libraries': [
            'Dbghelp.lib',
            'winmm.lib',
            'Ws2_32.lib',
          ],
        }],
        # Avoid excessive LTO
        ['enable_lto=="true"', {
          'ldflags': [ '-fno-lto' ],
        }],
        ['node_with_ltcg=="true" or enable_lto=="true" or enable_thin_lto=="true"', {
          'msvs_settings': {
            'VCCLCompilerTool': {
              'AdditionalOptions': ['-fno-lto'],
            },
            'VCLinkerTool': {
              'AdditionalOptions': ['-fno-lto'],
            },
          },
        }],
      ],
    }, # embedtest

    {
      'target_name': 'shared_embedtest',
      'type': 'executable',

      'dependencies': [
        '<(node_lib_target_name)',
      ],

      # Don't depend on node.gypi - it otherwise links to
      # the static libraries and resolve symbols at build time.
      'include_dirs': [
        'deps/v8/include',
      ],

      'sources': [
        'test/embedding/shared_embedtest.cc',
      ],
      'conditions': [
        [ 'node_shared=="true"', {
          'defines': [
            'USING_V8_SHARED',
            'USING_V8_PLATFORM_SHARED',
          ],
          'defines!': [
            'BUILDING_V8_PLATFORM_SHARED=1',
            'BUILDING_V8_SHARED=1',
          ],
        }, {
          # Only test shared embedding when Node is built as shared library.
          'type': 'none',
        }],
        # Only test platforms known to work.
        ['OS not in "mac win linux"', {
          'type': 'none',
        }],
        ['OS=="win"', {
          'libraries': [
            'Dbghelp.lib',
            'winmm.lib',
            'Ws2_32.lib',
          ],
        }],
        ['OS=="mac"', {
          'xcode_settings': {
            'OTHER_LDFLAGS': [ '-Wl,-rpath,@loader_path', ],
          }
        }],
        ['OS=="linux"', {
          'ldflags': [
            '-Wl,-rpath,\\$$ORIGIN'
          ],
        }],
      ],
    }, # shared_embedtest

    {
      'target_name': 'overlapped-checker',
      'type': 'executable',

      'conditions': [
        ['OS=="win"', {
          'sources': [
            'test/overlapped-checker/main_win.c'
          ],
        }],
        ['OS!="win"', {
          'sources': [
            'test/overlapped-checker/main_unix.c'
          ],
        }],
        # Avoid excessive LTO
        ['enable_lto=="true"', {
          'ldflags': [ '-fno-lto' ],
        }],
        ['node_with_ltcg=="true" or enable_lto=="true" or enable_thin_lto=="true"', {
          'msvs_settings': {
            'VCCLCompilerTool': {
              'AdditionalOptions': ['-fno-lto'],
            },
            'VCLinkerTool': {
              'AdditionalOptions': ['-fno-lto'],
            },
          },
        }],
      ]
    }, # overlapped-checker
    {
      'target_name': 'nop',
      'type': 'executable',
      'sources': [
        'test/nop/nop.c',
      ]
    }, # nop
    {
      'target_name': 'node_js2c',
      'type': 'executable',
      'toolsets': ['host'],
      'include_dirs': [
        'tools',
        'src',
      ],
      'sources': [
        'tools/js2c.cc',
        'tools/executable_wrapper.h',
        'src/embedded_data.h',
        'src/embedded_data.cc',
        'src/builtin_info.h',
        'src/builtin_info.cc',
      ],
      'conditions': [
        [ 'OS=="mac"', {
          'libraries': [ '-framework CoreFoundation -framework Security' ],
        }],
        [ 'node_shared_simdutf=="false" and node_use_bundled_v8!="false"', {
          'dependencies': [ 'tools/v8_gypfiles/simdutf.gyp:simdutf#host' ],
        }],
        [ 'node_shared_libuv=="false"', {
          'dependencies': [ 'deps/uv/uv.gyp:libuv#host' ],
        }],
        [ 'OS in "linux mac openharmony"', {
          'defines': ['NODE_JS2C_USE_STRING_LITERALS'],
        }],
        [ 'OS=="zos"', {
          'dependencies+': [
            '<(static_zoslib_gyp):zoslib',
            '<(static_zoslib_gyp):zoslib_alnewdel',
          ],
        }],
        [ 'debug_node=="true"', {
          'cflags!': [ '-O3' ],
          'cflags': [ '-g', '-O0' ],
          'defines': [ 'DEBUG' ],
          'xcode_settings': {
            'OTHER_CFLAGS': [
              '-g', '-O0'
            ],
          },
        }],
      ]
    },
    {
      'target_name': 'node_mksnapshot',
      'type': 'executable',

      'dependencies': [
        'node_base',
      ],

      'includes': [
        'node.gypi'
      ],

      'include_dirs': [
        'src',
        'tools/msvs/genfiles',
        'deps/v8/include',
        'deps/cares/include',
        'deps/uv/include',
      ],

      'defines': [ 'NODE_WANT_INTERNALS=1' ],

      # node_mksnapshot statically links node_base; it must not use the
      # dllimport path meant for executables that load the libnode DLL.
      'defines!': [ 'BUILDING_NODE_EXTENSION' ],

      'sources': [
        'src/node_snapshot_stub.cc',
        'tools/snapshot/node_mksnapshot.cc',
      ],

      'msvs_settings': {
        'VCLinkerTool': {
          'EnableCOMDATFolding': '1', # /OPT:NOICF
        },
      },

      'conditions': [
        ['node_write_snapshot_as_array_literals=="true"', {
          'defines': [ 'NODE_MKSNAPSHOT_USE_ARRAY_LITERALS=1' ],
        }],
        [ 'node_shared_hdr_histogram=="false"', {
          'dependencies': [
            'deps/histogram/histogram.gyp:histogram',
          ],
        }],
        [ 'node_shared_nbytes=="false"', {
          'dependencies': [
            'deps/nbytes/nbytes.gyp:nbytes',
          ],
        }],
        [ 'node_use_openssl=="true"', {
          'dependencies': [
            'deps/ncrypto/ncrypto.gyp:ncrypto',
          ],
          'defines': [
            'HAVE_OPENSSL=1',
          ],
        }],
        [ 'node_use_node_code_cache=="true"', {
          'defines': [
            'NODE_USE_NODE_CODE_CACHE=1',
          ],
        }],
        [ 'v8_use_perfetto==1 and node_shared_perfetto=="false"', {
          'dependencies': [
            'deps/perfetto/perfetto.gyp:perfetto_sdk',
          ],
        }],
        ['v8_enable_inspector==1', {
          'defines': [
            'HAVE_INSPECTOR=1',
          ],
        }],
        ['OS=="win"', {
          'libraries': [
            'Dbghelp.lib',
            'winmm.lib',
            'Ws2_32.lib',
          ],
        }],
        # Avoid excessive LTO
        ['enable_lto=="true"', {
          'ldflags': [ '-fno-lto' ],
        }],
        ['node_with_ltcg=="true" or enable_lto=="true" or enable_thin_lto=="true"', {
          'msvs_settings': {
            'VCCLCompilerTool': {
              'AdditionalOptions': ['-fno-lto'],
            },
            'VCLinkerTool': {
              'AdditionalOptions': ['-fno-lto'],
            },
          },
        }],
      ],
    }, # node_mksnapshot
  ], # end targets

  'conditions': [
    ['OS in "aix os400" and node_shared=="true"', {
      'targets': [
        {
          'target_name': 'generate_node_exp',
          'type': 'none',
          'dependencies': [
            '<(node_lib_target_name)',
          ],
          'actions': [
            {
              'action_name': 'generate_node_exp_action',
              'inputs': [
                '<(PRODUCT_DIR)/<(node_lib_target_name).exp',
              ],
              'outputs': [
                '<(PRODUCT_DIR)/<(node_core_target_name).exp',
              ],
              'action': [
                '<(python)', 'tools/copyfile.py',
                '<@(_inputs)',
                '<@(_outputs)',
              ],
            },
          ],
        },
      ],
    }],
    ['OS=="freebsd"', {
      'targets': [
        {
          # FreeBSD enforces W^X when kern.elf{32,64}.allow_wx is 0. Node
          # needs RWX pages for V8's code range, so mark the linked executable
          # as requiring W+X mappings.
          'target_name': 'node_wxneeded',
          'type': 'none',
          'dependencies': [
            '<(node_core_target_name)',
          ],
          'actions': [
            {
              'action_name': 'mark_node_wxneeded',
              'inputs': [
                '<(PRODUCT_DIR)/<(node_core_target_name)',
              ],
              'outputs': [
                '<(SHARED_INTERMEDIATE_DIR)/node.wxneeded',
              ],
              'action': [
                '<(python)',
                '<(DEPTH)/tools/freebsd-wxneeded.py',
                '--mark',
                '<(PRODUCT_DIR)/<(node_core_target_name)',
                '<(SHARED_INTERMEDIATE_DIR)/node.wxneeded',
              ],
            },
          ],
        },
      ],
    }],
    ['OS=="win" and node_shared=="true"', {
     'targets': [
       {
         'target_name': 'gen_node_def',
         'type': 'executable',
         'sources': [
           'tools/gen_node_def.cc'
         ],
         'conditions': [
           # When cross-compiling, build this tool for the host so it can
           # run during the build. The MSVS generator expects it to be
           # named gen_node_def_host.exe in that case.
           ['want_separate_host_toolset', {
             'toolsets': ['host'],
           }],
         ],
       },
       {
         'target_name': 'generate_node_def',
         'dependencies': [
           '<(node_lib_target_name)',
         ],
         'conditions': [
           ['want_separate_host_toolset', {
             'dependencies': ['gen_node_def#host'],
           }, {
             'dependencies': ['gen_node_def'],
           }],
         ],
         'type': 'none',
         'actions': [
           {
             'action_name': 'generate_node_def_action',
             'inputs': [
               '<(PRODUCT_DIR)/<(node_lib_target_name).dll'
             ],
             'outputs': [
               '<(PRODUCT_DIR)/<(node_core_target_name).def',
             ],
             'action': [
               '<@(emulator)',
               '<(PRODUCT_DIR)/gen_node_def.exe',
               '<@(_inputs)',
               '<@(_outputs)',
             ],
           },
         ],
       },
     ],
   }], # end win section
  ], # end conditions block
}
