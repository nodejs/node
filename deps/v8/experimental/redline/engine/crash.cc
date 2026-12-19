// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/engine/crash.h"

#include <cxxabi.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string_view>

#include "experimental/redline/base/log.h"

namespace redline {

namespace {

uint64_t Fnv1a(std::string_view text) {
  uint64_t hash = 0xcbf29ce484222325ull;
  for (char ch : text) {
    const unsigned char c = static_cast<unsigned char>(ch);
    hash ^= c;
    hash *= 0x100000001b3ull;
  }
  return hash;
}

std::string_view Trim(std::string_view s) {
  while (!s.empty() && isspace(static_cast<unsigned char>(s.front()))) {
    s.remove_prefix(1);
  }
  while (!s.empty() && isspace(static_cast<unsigned char>(s.back()))) {
    s.remove_suffix(1);
  }
  return s;
}

std::vector<std::string_view> Lines(std::string_view text) {
  std::vector<std::string_view> lines;
  size_t start = 0;
  while (start < text.size()) {
    size_t nl = text.find('\n', start);
    if (nl == std::string_view::npos) {
      nl = text.size();
    }
    lines.push_back(Trim(text.substr(start, nl - start)));
    start = nl + 1;
  }
  return lines;
}

std::string Basename(std::string_view path) {
  size_t slash = path.find_last_of('/');
  return std::string(slash == std::string_view::npos ? path
                                                     : path.substr(slash + 1));
}

std::string Truncated(std::string_view text, size_t limit) {
  if (text.size() <= limit) {
    return std::string(text);
  }
  return std::string(text.substr(0, limit)) + "...";
}

// Frames of the crash machinery itself, libc and the sanitizer runtime are
// not part of the signature.
bool IsNoiseFrame(const std::string& function, std::string_view module) {
  if (function.empty()) {
    return true;
  }
  if (module.find("libc.so") != std::string_view::npos ||
      module.find("libpthread") != std::string_view::npos ||
      module.find("ld-linux") != std::string_view::npos) {
    return true;
  }
  static const char* const kPrefixes[] = {
      "v8::base::debug::",
      "v8::base::OS::Abort",
      "v8::base::OS::DebugBreak",
      "V8_Fatal",
      "v8::base::FatalOOM",
      "v8::base::(anonymous namespace)::",
      "v8::V8::FatalProcessOutOfMemory",
      "abort",
      "raise",
      "gsignal",
      "__GI_",
      "__libc_",
      "__restore_rt",
      "__asan",
      "__interceptor",
      "___interceptor",
      "__sanitizer",
      "__tsan",
      "___tsan",
      "_start",
      "__libc_start",
  };
  for (const char* prefix : kPrefixes) {
    if (function.compare(0, strlen(prefix), prefix) == 0) {
      return true;
    }
  }
  // The DCHECK/CHECK failure helpers between V8_Fatal and the real frame.
  if (function.starts_with("v8::base::CheckFailed") ||
      function.starts_with("v8::base::internal::PrintCheckOperand") ||
      function.starts_with("v8::base::internal::MakeCheckOpString")) {
    return true;
  }
  return false;
}

// Parses one line of a glibc/V8 backtrace:
// "<module>(<symbol>+0x<off>)[0x<addr>]" or "<module>(<symbol>+0x<off>)
// [0x<addr>]". Returns false if the line is not a frame. `symbol` may be empty
// (no symbol for that address).
bool ParseBacktraceFrame(std::string_view line, std::string* module,
                         std::string* symbol) {
  size_t open = line.find('(');
  if (open == std::string_view::npos) {
    return false;
  }
  size_t bracket = line.rfind('[');
  if (bracket == std::string_view::npos || bracket < open) {
    return false;
  }
  size_t close = line.rfind(')', bracket);
  if (close == std::string_view::npos || close < open) {
    return false;
  }
  std::string_view inner = line.substr(open + 1, close - open - 1);
  size_t plus = inner.rfind("+0x");
  if (plus == std::string_view::npos) {
    return false;
  }
  *module = std::string(line.substr(0, open));
  *symbol = std::string(inner.substr(0, plus));
  return true;
}

bool IsLocationToken(std::string_view token) {
  if (token == "<null>" || token.starts_with("<null>:") ||
      token.starts_with("(<unknown")) {
    return true;
  }
  if (token.starts_with("(") && token.find("+0x") != std::string_view::npos) {
    return true;
  }
  if (token.find('/') != std::string_view::npos &&
      token.find("::") == std::string_view::npos &&
      token.find("operator/") == std::string_view::npos &&
      token.find('(') == std::string_view::npos) {
    return true;
  }
  size_t colon = token.rfind(':');
  if (colon != std::string_view::npos && colon > 0 &&
      colon + 1 < token.size() &&
      isdigit(static_cast<unsigned char>(token[colon + 1]))) {
    return true;
  }
  for (std::string_view ext : {".cc", ".cpp", ".h", ".c", ".S"}) {
    if (token.ends_with(ext)) {
      return true;
    }
  }
  return false;
}

// Parses a sanitizer frame in ASan format ("#3 0x7f... in Foo(...) file:1:2")
// or TSan format ("#3 Foo(...) file:1:2 (d8+0x...)").
bool ParseSanitizerFrame(std::string_view line, std::string* symbol) {
  if (line.size() < 3 || line[0] != '#') {
    return false;
  }
  size_t digits = 1;
  while (digits < line.size() &&
         isdigit(static_cast<unsigned char>(line[digits]))) {
    digits++;
  }
  if (digits == 1 || digits >= line.size() || line[digits] != ' ') {
    return false;
  }
  std::string_view rest = Trim(line.substr(digits + 1));
  bool has_addr_in = false;
  if (rest.starts_with("0x")) {
    size_t in = rest.find(" in ");
    if (in == std::string_view::npos) {
      return false;
    }
    has_addr_in = true;
    rest = Trim(rest.substr(in + 4));
  }
  if (rest.empty() || rest.front() == '(' || rest.starts_with("<null>")) {
    return false;
  }
  // Scan to the first location or module token outside parentheses.
  size_t end = rest.size();
  bool found_location = false;
  int depth = 0;
  for (size_t i = 0; i < rest.size(); i++) {
    char c = rest[i];
    if (c == '(') {
      depth++;
    } else if (c == ')' && depth > 0) {
      depth--;
    } else if (c == ' ' && depth == 0) {
      std::string_view tail = Trim(rest.substr(i + 1));
      size_t next_space = tail.find(' ');
      std::string_view next = tail.substr(0, next_space);
      if (IsLocationToken(next)) {
        end = i;
        found_location = true;
        break;
      }
    }
  }
  if (!has_addr_in && !found_location) {
    return false;
  }
  *symbol = std::string(Trim(rest.substr(0, end)));
  return !symbol->empty();
}

// Extracts the function from a `SUMMARY: ThreadSanitizer:` line, or returns
// an empty string if the summary names no non-noise frame.
std::string TsanSummaryFunction(const std::vector<std::string_view>& lines,
                                size_t from, std::string_view kind) {
  constexpr std::string_view kSummary = "SUMMARY: ThreadSanitizer: ";
  for (size_t i = from; i < lines.size(); i++) {
    size_t pos = lines[i].find(kSummary);
    if (pos == std::string_view::npos) {
      continue;
    }
    std::string_view rest = Trim(lines[i].substr(pos + kSummary.size()));
    if (!kind.empty() && rest.starts_with(kind)) {
      rest = Trim(rest.substr(kind.size()));
    }
    size_t in = rest.find(" in ");
    if (in == std::string_view::npos) {
      return "";
    }
    std::string fn = ShortFunctionName(std::string(Trim(rest.substr(in + 4))));
    if (!fn.empty() && !IsNoiseFrame(fn, "")) {
      return fn;
    }
    return "";
  }
  return "";
}

}  // namespace

std::string ShortFunctionName(const std::string& symbol) {
  std::string name = symbol;
  if (name.starts_with("_Z")) {
    int status = 0;
    char* demangled =
        abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status);
    if (status == 0 && demangled != nullptr) {
      name = demangled;
    }
    free(demangled);
  }
  // Strip the parameter list (and anything after it), but keep "operator()".
  size_t paren = name.find('(');
  if (paren != std::string::npos) {
    if (name.compare(paren, 10, "(anonymous") == 0) {
      size_t next = name.find('(', paren + 1);
      paren = next;
    } else if (paren >= 8 && name.compare(paren - 8, 8, "operator") == 0) {
      size_t next = name.find('(', paren + 2);
      paren = next;
    }
    if (paren != std::string::npos) {
      name.erase(paren);
    }
  }
  // Drop a leading return type ("void v8::internal::Foo<int>" ->
  // "v8::internal::Foo<int>"): the last space outside of template arguments
  // separates the two, except for "operator new"/"operator delete".
  int depth = 0;
  size_t last_space = std::string::npos;
  for (size_t i = 0; i < name.size(); i++) {
    if (name[i] == '<') {
      depth++;
    }
    if (name[i] == '>') {
      depth--;
    }
    if (name[i] == ' ' && depth == 0) {
      last_space = i;
    }
  }
  if (last_space != std::string::npos &&
      name.find("operator ") == std::string::npos) {
    name.erase(0, last_space + 1);
  }
  return name;
}

std::vector<std::string> CrashFrames(const std::string& stderr_text) {
  std::vector<std::string> frames;
  std::string module, symbol;
  for (std::string_view line : Lines(stderr_text)) {
    if (ParseBacktraceFrame(line, &module, &symbol)) {
      std::string function = ShortFunctionName(symbol);
      if (IsNoiseFrame(function, module)) {
        continue;
      }
      frames.push_back(function);
    } else if (ParseSanitizerFrame(line, &symbol)) {
      std::string function = ShortFunctionName(symbol);
      if (IsNoiseFrame(function, "")) {
        continue;
      }
      frames.push_back(function);
    }
  }
  return frames;
}

std::vector<std::string> RecursionCycle(
    const std::vector<std::string>& frames) {
  std::map<std::string, size_t> counts;
  for (const std::string& frame : frames) {
    counts[frame]++;
  }
  std::vector<std::string> cycle;
  size_t covered = 0;
  for (const auto& [function, count] : counts)  // sorted by name
  {
    if (count >= kMinRecursionRepeats) {
      cycle.push_back(function);
      covered += count;
    }
  }
  // The recursion has to dominate the (length-limited) trace; a function
  // that merely shows up a few times in a long trace is no recursion.
  if (cycle.empty() || covered * 2 < frames.size()) {
    return {};
  }
  if (cycle.size() > kMaxRecursionCycleFunctions) {
    cycle.resize(kMaxRecursionCycleFunctions);
  }
  return cycle;
}

// static
bool CrashSignature::TextsMatch(std::string_view a, std::string_view b) {
  if (a == b) {
    return true;
  }
  auto segv_frames = [](std::string_view s, std::string_view* frames) {
    constexpr std::string_view kMap = "sig11 SEGV_MAPERR ";
    constexpr std::string_view kAcc = "sig11 SEGV_ACCERR ";
    if (s.starts_with(kMap)) {
      *frames = s.substr(kMap.size());
      return !frames->empty();
    }
    if (s.starts_with(kAcc)) {
      *frames = s.substr(kAcc.size());
      return !frames->empty();
    }
    return false;
  };
  std::string_view frames_a, frames_b;
  return segv_frames(a, &frames_a) && segv_frames(b, &frames_b) &&
         frames_a == frames_b;
}

// static
CrashSignature CrashSignature::FromExecution(const Execution& execution) {
  return FromOutput(execution.signal, execution.exit_code,
                    execution.stderr_output);
}

// static
CrashSignature CrashSignature::FromOutput(int signal, int exit_code,
                                          const std::string& stderr_text) {
  CrashSignature signature;
  std::vector<std::string_view> lines = Lines(stderr_text);
  std::string text;

  // 1. V8 fatal errors and out-of-memory.
  for (size_t i = 0; i < lines.size() && text.empty(); i++) {
    std::string_view line = lines[i];
    constexpr std::string_view kFatal = "Fatal error in ";
    constexpr std::string_view kOom = "Fatal process out of memory: ";
    constexpr std::string_view kJsOom = "Fatal JavaScript out of memory: ";
    constexpr std::string_view kJsInvalidSize =
        "Fatal JavaScript invalid size error";
    constexpr std::string_view kCsaDcheck = "abort: CSA_DCHECK failed: ";
    if (size_t oom_at = line.find(kOom); oom_at != std::string_view::npos) {
      text = "oom " + Truncated(Trim(line.substr(oom_at + kOom.size())), 60);
    } else if (size_t js_oom_at = line.find(kJsOom);
               js_oom_at != std::string_view::npos) {
      text =
          "oom " + Truncated(Trim(line.substr(js_oom_at + kJsOom.size())), 60);
    } else if (line.find(kJsInvalidSize) != std::string_view::npos) {
      text = "oom invalid size";
    } else if (size_t csa_at = line.find(kCsaDcheck);
               csa_at != std::string_view::npos) {
      // "abort: CSA_DCHECK failed: MESSAGE [FILE:LINE] [FILE:LINE] ...". The
      // last location is the generated builtin. Without it, every failed
      // CSA_DCHECK gets the same signal signature.
      std::string_view rest = line.substr(csa_at + kCsaDcheck.size());
      size_t open = rest.rfind('[');
      size_t close = rest.rfind(']');
      std::string location;
      if (open != std::string_view::npos && close != std::string_view::npos &&
          close > open) {
        location = Basename(rest.substr(open + 1, close - open - 1));
      }
      size_t first = rest.find(" [");
      text =
          "csa " + location + " " + Truncated(Trim(rest.substr(0, first)), 80);
    } else if (size_t fatal_at = line.find(kFatal);
               fatal_at != std::string_view::npos) {
      std::string_view rest = line.substr(fatal_at + kFatal.size());
      size_t comma = rest.find(", line ");
      std::string location;
      if (comma != std::string_view::npos) {
        location = Basename(rest.substr(0, comma)) + ":" +
                   std::string(Trim(rest.substr(comma + 7)));
      } else {
        location = std::string(Trim(rest));
      }
      text = "fatal " + location;
      // The check that failed usually follows within a few lines.
      for (size_t j = i + 1; j < lines.size() && j < i + 6; j++) {
        std::string_view next = lines[j];
        constexpr std::string_view kCheck = "heck failed: ";
        size_t at = next.find(kCheck);
        if (at != std::string_view::npos) {
          text += " " + Truncated(Trim(next.substr(at + kCheck.size())), 80);
          break;
        }
        if (next.find("Sandbox violation") != std::string_view::npos ||
            next.find("sandbox violation") != std::string_view::npos) {
          text += " sandbox violation";
          break;
        }
      }
    }
  }

  // 2. Sanitizer reports.
  if (text.empty()) {
    for (size_t i = 0; i < lines.size(); i++) {
      std::string_view line = lines[i];
      constexpr std::string_view kTsanWarning = "WARNING: ThreadSanitizer: ";
      if (size_t warn = line.find(kTsanWarning);
          warn != std::string_view::npos) {
        std::string_view kind = line.substr(warn + kTsanWarning.size());
        if (size_t pid = kind.rfind(" (pid="); pid != std::string_view::npos) {
          kind = kind.substr(0, pid);
        }
        kind = Trim(kind);
        text = "tsan " + std::string(kind);
        std::string fn = TsanSummaryFunction(lines, i + 1, kind);
        if (fn.empty()) {
          std::vector<std::string> frames = CrashFrames(stderr_text);
          if (!frames.empty()) {
            fn = frames[0];
          }
        }
        if (!fn.empty()) {
          text += " " + fn;
        }
        break;
      }
      size_t pos = line.find("ERROR: ");
      if (pos == std::string_view::npos) {
        continue;
      }
      std::string_view rest = line.substr(pos + 7);
      size_t colon = rest.find(": ");
      if (colon == std::string_view::npos) {
        continue;
      }
      std::string_view tool = rest.substr(0, colon);
      if (tool.find("Sanitizer") == std::string_view::npos) {
        continue;
      }
      std::string_view kind = rest.substr(colon + 2);
      size_t space = kind.find(' ');
      if (space != std::string_view::npos) {
        kind = kind.substr(0, space);
      }
      text = tool == "ThreadSanitizer" ? "tsan " : "asan ";
      text += std::string(kind);
      std::vector<std::string> frames = CrashFrames(stderr_text);
      if (!frames.empty()) {
        text += " " + frames[0];
      }
      break;
    }
  }

  // 3. Signals with a stack trace.
  if (text.empty()) {
    std::string head = StringPrintf("sig%d", signal);
    for (std::string_view line : lines) {
      constexpr std::string_view kSignal = "Received signal ";
      size_t pos = line.find(kSignal);
      if (pos == std::string_view::npos) {
        continue;
      }
      std::string_view rest = line.substr(pos + kSignal.size());
      // "11 SEGV_MAPERR 000000000000" -> "sig11 SEGV_MAPERR" (the address is
      // not part of the signature).
      size_t space = rest.find(' ');
      if (space != std::string_view::npos) {
        std::string_view code = rest.substr(space + 1);
        size_t end = code.find(' ');
        if (end != std::string_view::npos) {
          code = code.substr(0, end);
        }
        head += " " + std::string(code);
      }
      break;
    }
    std::vector<std::string> frames = CrashFrames(stderr_text);
    text = head;
    std::vector<std::string> cycle = RecursionCycle(frames);
    if (!cycle.empty()) {
      text += " stack-overflow";
      for (size_t i = 0; i < cycle.size(); i++) {
        text += (i == 0 ? " " : " | ") + cycle[i];
      }
    }
    for (size_t i = 0; cycle.empty() && i < frames.size() && i < 3; i++) {
      text += (i == 0 ? " " : " < ") + frames[i];
    }
    if (signal == 0 && frames.empty()) {
      text = StringPrintf("exit%d", exit_code);
    }
  }

  signature.text = text;
  signature.hash = Fnv1a(text);
  return signature;
}

bool MakeReprlBundle(const std::string& header,
                     const std::vector<std::string>& scripts,
                     std::string* bundle) {
  if (header.find(kBundleMarkerPrefix) != std::string::npos) {
    return false;
  }
  // d8 accepts only white space and comments before the first marker.
  size_t start = 0;
  while (start < header.size()) {
    size_t end = header.find('\n', start);
    if (end == std::string::npos) {
      end = header.size();
    }
    if (end > start && header.compare(start, 2, "//") != 0) {
      return false;
    }
    start = end + 1;
  }
  for (const std::string& script : scripts) {
    if (script.find(kBundleMarkerPrefix) != std::string::npos) {
      return false;
    }
  }
  bundle->assign(header);
  if (!bundle->empty() && bundle->back() != '\n') {
    bundle->push_back('\n');
  }
  for (const std::string& script : scripts) {
    bundle->append(kBundleScriptMarker).append("\n").append(script);
    if (script.empty() || script.back() != '\n') {
      bundle->push_back('\n');
    }
  }
  return true;
}

}  // namespace redline
