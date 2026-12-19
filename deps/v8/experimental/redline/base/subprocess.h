// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_BASE_SUBPROCESS_H_
#define V8_EXPERIMENTAL_REDLINE_BASE_SUBPROCESS_H_

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <vector>

namespace redline {

// The soft value of `RLIMIT_CORE` that stops the core dumps of a child process.
inline constexpr uint64_t kNoCoreDumpLimit = 1;

// Sets the soft `RLIMIT_CORE` of the child process `pid` to kNoCoreDumpLimit.
// If that is not possible, writes one warning for each Redline process. It is
// not possible if the hard limit of the child is 0, for example after
// `ulimit -c 0`.
// A limit of 0 is not sufficient. If `/proc/sys/kernel/core_pattern` is a
// pipe (systemd-coredump, apport), the kernel ignores a limit of 0. A process
// that crashes then stays alive until the core dump handler ends. Redline
// sees the end of the process late, and it can count the crash as a timeout.
// With a limit of 1, the kernel does not start the handler. It writes a line
// to its log. A limit of 1 byte is also too small for a core file.
// The hard limit stays, and the kernel reads only the soft limit. A sanitizer
// runtime reads the limit at the start of the child. Then it writes its own
// soft limit together with the hard limit that it read. If Redline lowered
// the hard limit between these 2 steps, that write would fail, and the
// runtime would stop the child.
// The limit is for the child only, so Redline keeps its own core dumps.
void DisableCoreDumps(pid_t pid);

// Result of running a child process to completion.
struct SubprocessResult {
  // True if the child was started at all.
  bool started = false;
  // True if the child was killed because it exceeded the timeout.
  bool timed_out = false;
  // Exit code if the child exited normally, otherwise -1.
  int exit_code = -1;
  // Terminating signal if the child was killed by one, otherwise 0.
  int signal = 0;
  std::string stdout_data;
  std::string stderr_data;
  uint64_t elapsed_us = 0;
  // Why `started` is false.
  std::string error;

  bool Succeeded() const { return started && !timed_out && exit_code == 0; }
};

// Runs `argv` (argv[0] is the executable path) with stdin from /dev/null,
// capturing stdout and stderr (each truncated at `max_output_bytes`). Kills
// the process group after `timeout_ms` milliseconds. Core dumps are disabled.
// The child's environment is inherited; `extra_env` (KEY=VALUE) is appended.
SubprocessResult RunSubprocess(const std::vector<std::string>& argv,
                               int64_t timeout_ms,
                               const std::vector<std::string>& extra_env = {},
                               size_t max_output_bytes = 1 << 20);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_BASE_SUBPROCESS_H_
