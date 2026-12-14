// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_PHASE_H_
#define V8_COMPILER_PHASE_H_

#include <iosfwd>
#include <string_view>

#include "src/base/macros.h"
#include "src/handles/handles.h"
#include "src/logging/runtime-call-stats.h"

#ifdef V8_RUNTIME_CALL_STATS
#define DECL_PIPELINE_PHASE_CONSTANTS_HELPER(Name, Kind, Mode,         \
                                             SynchronizationPointName) \
  static constexpr PhaseKind kKind = Kind;                             \
  static const char* phase_name() { return "V8.TF" #Name; }            \
  static constexpr std::string_view synchronization_point_name() {     \
    return SynchronizationPointName;                                   \
  }                                                                    \
  static constexpr RuntimeCallCounterId kRuntimeCallCounterId =        \
      RuntimeCallCounterId::kOptimize##Name;                           \
  static constexpr RuntimeCallStats::CounterMode kCounterMode = Mode;
#else  // V8_RUNTIME_CALL_STATS
#define DECL_PIPELINE_PHASE_CONSTANTS_HELPER(Name, Kind, Mode,         \
                                             SynchronizationPointName) \
  static constexpr PhaseKind kKind = Kind;                             \
  static const char* phase_name() { return "V8.TF" #Name; }            \
  static constexpr std::string_view synchronization_point_name() {     \
    return SynchronizationPointName;                                   \
  }
#endif  // V8_RUNTIME_CALL_STATS

#define DECL_PIPELINE_PHASE_CONSTANTS(Name)                               \
  DECL_PIPELINE_PHASE_CONSTANTS_HELPER(Name, PhaseKind::kTurbofan,        \
                                       RuntimeCallStats::kThreadSpecific, \
                                       "Turbofan" #Name)

#define DECL_MAIN_THREAD_PIPELINE_PHASE_CONSTANTS(Name) \
  DECL_PIPELINE_PHASE_CONSTANTS_HELPER(                 \
      Name, PhaseKind::kTurbofan, RuntimeCallStats::kExact, "Turbofan" #Name)

namespace v8::internal {

class Code;
class Isolate;
class OptimizedCompilationInfo;
template <typename T>
class ZoneVector;

namespace compiler {

struct TurbolizerCodeOffsetsInfo;
struct TurbolizerInstructionStartInfo;

inline constexpr char kCodegenZoneName[] = "codegen-zone";
inline constexpr char kGraphZoneName[] = "graph-zone";
inline constexpr char kInstructionZoneName[] = "instruction-zone";
inline constexpr char kRegisterAllocationZoneName[] =
    "register-allocation-zone";
inline constexpr char kRegisterAllocatorVerifierZoneName[] =
    "register-allocator-verifier-zone";

class TFPipelineData;
class Schedule;
void PrintCode(Isolate* isolate, DirectHandle<Code> code,
               OptimizedCompilationInfo* info);
void TraceSchedule(OptimizedCompilationInfo* info, TFPipelineData* data,
                   Schedule* schedule, const char* phase_name);

enum class PhaseKind {
  kTurbofan,
  kTurbolev,
  kTurboshaft,
};

struct InstructionStartsAsJSON {
  const ZoneVector<TurbolizerInstructionStartInfo>* instr_starts;
};

V8_EXPORT_PRIVATE std::ostream& operator<<(std::ostream& out,
                                           InstructionStartsAsJSON s);

struct TurbolizerCodeOffsetsInfoAsJSON {
  const TurbolizerCodeOffsetsInfo* offsets_info;
};

V8_EXPORT_PRIVATE std::ostream& operator<<(std::ostream& out,
                                           TurbolizerCodeOffsetsInfoAsJSON s);

struct BlockStartsAsJSON {
  const ZoneVector<int>* block_starts;
};

V8_EXPORT_PRIVATE std::ostream& operator<<(std::ostream& out,
                                           BlockStartsAsJSON s);

}  // namespace compiler
}  // namespace v8::internal

#endif  // V8_COMPILER_PHASE_H_
