// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_BACKEND_ARM64_UNWINDING_INFO_WRITER_ARM64_H_
#define V8_COMPILER_BACKEND_ARM64_UNWINDING_INFO_WRITER_ARM64_H_

#include <optional>

#include "src/diagnostics/eh-frame.h"
#include "src/flags/flags.h"

namespace v8 {
namespace internal {
namespace compiler {

class InstructionBlock;

class UnwindingInfoWriter {
 public:
  // A snapshot of what the writer tracks, opaque to its users.
  class State {
   public:
    State() = default;

    bool is_valid() const { return saved_lr_.has_value(); }

   private:
    friend class UnwindingInfoWriter;

    explicit State(bool saved_lr) : saved_lr_(saved_lr) {}

    std::optional<bool> saved_lr_;
  };

  explicit UnwindingInfoWriter(Zone* zone)
      : eh_frame_writer_(zone),
        saved_lr_(false),
        block_will_exit_(false),
        block_initial_states_(zone) {
    if (enabled()) eh_frame_writer_.Initialize();
  }

  void SetNumberOfInstructionBlocks(int number) {
    if (enabled()) block_initial_states_.resize(number);
  }

  void BeginInstructionBlock(int pc_offset, const InstructionBlock* block);
  void EndInstructionBlock(const InstructionBlock* block);

  // The state at the current instruction, or an invalid one when no unwinding
  // info is emitted. Code emitted out of line after the last block restores it
  // with {RestoreState}, since it runs in the frame of the instruction that
  // jumps to it, not in the state left by the last block.
  State CurrentState() const {
    if (!enabled()) return {};
    return State(saved_lr_);
  }
  void RestoreState(int pc_offset, State state) {
    if (!enabled() || !state.is_valid()) return;
    RestoreValidState(pc_offset, state);
  }

  void MarkLinkRegisterOnTopOfStack(int pc_offset, const Register& sp);
  void MarkPopLinkRegisterFromTopOfStack(int pc_offset);

  void MarkFrameConstructed(int at_pc);
  void MarkFrameDeconstructed(int at_pc);

  void MarkBlockWillExit() { block_will_exit_ = true; }

  void Finish(int code_size) {
    if (enabled()) eh_frame_writer_.Finish(code_size);
  }

  EhFrameWriter* eh_frame_writer() {
    return enabled() ? &eh_frame_writer_ : nullptr;
  }

 private:
  bool enabled() const { return v8_flags.perf_prof_unwinding_info; }

  void RestoreValidState(int pc_offset, State state);

  EhFrameWriter eh_frame_writer_;
  bool saved_lr_;
  bool block_will_exit_;

  ZoneVector<State> block_initial_states_;
};

}  // namespace compiler
}  // namespace internal
}  // namespace v8

#endif  // V8_COMPILER_BACKEND_ARM64_UNWINDING_INFO_WRITER_ARM64_H_
