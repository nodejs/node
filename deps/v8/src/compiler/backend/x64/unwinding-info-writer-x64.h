// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_BACKEND_X64_UNWINDING_INFO_WRITER_X64_H_
#define V8_COMPILER_BACKEND_X64_UNWINDING_INFO_WRITER_X64_H_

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

    bool is_valid() const { return register_.is_valid(); }

   private:
    friend class UnwindingInfoWriter;

    State(Register reg, int offset, bool tracking_fp)
        : offset_(offset), register_(reg), tracking_fp_(tracking_fp) {}

    int offset_ = 0;
    Register register_ = no_reg;
    bool tracking_fp_ = false;
  };

  explicit UnwindingInfoWriter(Zone* zone)
      : eh_frame_writer_(zone),
        tracking_fp_(false),
        block_will_exit_(false),
        block_initial_states_(zone) {
    if (enabled()) eh_frame_writer_.Initialize();
  }

  void MaybeIncreaseBaseOffsetAt(int pc_offset, int base_delta) {
    if (enabled() && !tracking_fp_) {
      eh_frame_writer_.AdvanceLocation(pc_offset);
      eh_frame_writer_.IncreaseBaseAddressOffset(base_delta);
    }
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
    return State(eh_frame_writer_.base_register(),
                 eh_frame_writer_.base_offset(), tracking_fp_);
  }
  void RestoreState(int pc_offset, State state) {
    if (!enabled() || !state.is_valid()) return;
    RestoreValidState(pc_offset, state);
  }

  void MarkFrameConstructed(int pc_base);
  void MarkFrameDeconstructed(int pc_base);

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
  bool tracking_fp_;
  bool block_will_exit_;

  ZoneVector<State> block_initial_states_;
};

}  // namespace compiler
}  // namespace internal
}  // namespace v8

#endif  // V8_COMPILER_BACKEND_X64_UNWINDING_INFO_WRITER_X64_H_
