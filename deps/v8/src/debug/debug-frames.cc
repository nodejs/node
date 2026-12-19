// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/debug/debug-frames.h"

#include <algorithm>

#include "src/builtins/accessors.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/execution/frames-inl.h"
#include "src/objects/debug-objects-inl.h"
#include "src/sandbox/check.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/debug/debug-wasm-objects.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8 {
namespace internal {

FrameInspector::FrameInspector(CommonFrame* frame, int inlined_frame_index,
                               Isolate* isolate)
    : frame_(frame),
#if V8_ENABLE_WEBASSEMBLY
      inlined_frame_index_(inlined_frame_index),
#endif  // V8_ENABLE_WEBASSEMBLY
      isolate_(isolate) {
  // Extract the relevant information from the frame summary and discard it.
  FrameSummary summary = FrameSummary::Get(frame, inlined_frame_index);
  summary.EnsureSourcePositionsAvailable();

  is_constructor_ = summary.is_constructor();
  if (!is_constructor_ && inlined_frame_index == 0 && frame->is_javascript() &&
      summary.IsJavaScript()) {
    // The summary only approximates whether the outermost function was
    // invoked as a constructor (see IsConstructorApproximate()), so also
    // check for a call from an optimized caller with an inlined construct
    // stub.
    is_constructor_ = JavaScriptFrame::cast(frame)->IsConstructor();
  }
  source_position_ = summary.SourcePosition();
  script_ = Cast<Script>(summary.script());
  receiver_ = summary.receiver();

  if (summary.IsJavaScript()) {
    function_ = summary.AsJavaScript().function();
  }
#if V8_ENABLE_WEBASSEMBLY
  if (summary.IsWasmInlined()) {
    is_wasm_inlined_ = true;
  }
#endif  // V8_ENABLE_WEBASSEMBLY

#if V8_ENABLE_WEBASSEMBLY
  JavaScriptFrame* js_frame =
      frame->is_javascript() ? javascript_frame() : nullptr;
  DCHECK(js_frame || frame->is_wasm());
#else
  JavaScriptFrame* js_frame = javascript_frame();
#endif  // V8_ENABLE_WEBASSEMBLY
  is_optimized_ =
      js_frame && js_frame->is_optimized() && summary.IsJavaScript();

  // Calculate the deoptimized frame.
  if (is_optimized_) {
    DCHECK_NOT_NULL(js_frame);
    FrameSummaries summaries = js_frame->Summarize();
    inlined_jsframe_index_ = summaries.GetJSFrameIndex(inlined_frame_index);
    deoptimized_frame_.reset(Deoptimizer::DebuggerInspectableFrame(
        js_frame, inlined_jsframe_index_, isolate));
  }
}

// Destructor needs to be defined in the .cc file, because it instantiates
// std::unique_ptr destructors but the types are not known in the header.
FrameInspector::~FrameInspector() = default;

JavaScriptFrame* FrameInspector::javascript_frame() {
  return JavaScriptFrame::cast(frame_);
}

Handle<Object> FrameInspector::GetParameter(int index) {
  if (is_optimized_) return deoptimized_frame_->GetParameter(index);
  DCHECK(IsJavaScript());
  JavaScriptFrame* frame = javascript_frame();
  SBXCHECK_GE(index, 0);
  SBXCHECK_LT(static_cast<uint32_t>(index),
              std::max(frame->GetActualArgumentCount(),
                       frame->ComputeParametersCount()));
  return handle(frame->GetParameter(index), isolate_);
}

Handle<Object> FrameInspector::GetExpression(int index) {
  if (is_optimized_) return deoptimized_frame_->GetExpression(index);
  SBXCHECK(frame_->is_unoptimized_js());
  UnoptimizedJSFrame* frame = UnoptimizedJSFrame::cast(frame_);
  // Bound by the BytecodeArray's trusted register_count() in addition to
  // ComputeExpressionsCount(), because ComputeExpressionsCount() spans down to
  // sp() and includes alignment padding and outgoing call/API frame slots.
  SBXCHECK_GE(index, 0);
  SBXCHECK_LT(index, frame->GetBytecodeArray()->register_count());
  SBXCHECK_LT(index, frame->ComputeExpressionsCount());
  return handle(frame->GetExpression(index), isolate_);
}

Handle<Object> FrameInspector::GetContext() {
  return deoptimized_frame_ ? deoptimized_frame_->GetContext()
                            : handle(frame_->context(), isolate_);
}

DirectHandle<String> FrameInspector::GetFunctionName() {
#if V8_ENABLE_WEBASSEMBLY
  if (IsWasm()) {
#if V8_ENABLE_DRUMBRAKE
    if (IsWasmInterpreter()) {
      auto wasm_frame = WasmInterpreterEntryFrame::cast(frame_);
      auto instance_data =
          handle(wasm_frame->trusted_instance_data(), isolate_);
      return GetWasmFunctionDebugName(
          isolate_, instance_data,
          wasm_frame->function_index(inlined_frame_index_));
    }
#endif  // V8_ENABLE_DRUMBRAKE
    if (is_wasm_inlined_) {
      FrameSummary summary = FrameSummary::Get(frame_, inlined_frame_index_);
      auto wasm_inlined = summary.AsWasmInlined();
      return GetWasmFunctionDebugName(isolate_,
                                      wasm_inlined.wasm_trusted_instance_data(),
                                      wasm_inlined.function_index());
    }
    auto wasm_frame = WasmFrame::cast(frame_);
    auto instance_data = handle(wasm_frame->trusted_instance_data(), isolate_);
    int top_func_index = FrameSummary::Get(wasm_frame, inlined_frame_index_)
                             .AsWasm()
                             .function_index();
    return GetWasmFunctionDebugName(isolate_, instance_data, top_func_index);
  }
#endif  // V8_ENABLE_WEBASSEMBLY
  return JSFunction::GetDebugName(isolate_, function_);
}

#if V8_ENABLE_WEBASSEMBLY
bool FrameInspector::IsWasm() const {
  return frame_->is_wasm() || is_wasm_inlined_;
}
#if V8_ENABLE_DRUMBRAKE
bool FrameInspector::IsWasmInterpreter() const {
  return frame_->is_wasm_interpreter_entry();
}
#endif  // V8_ENABLE_DRUMBRAKE
#endif  // V8_ENABLE_WEBASSEMBLY

bool FrameInspector::IsJavaScript() const {
#if V8_ENABLE_WEBASSEMBLY
  return frame_->is_javascript() && !is_wasm_inlined_;
#else
  return frame_->is_javascript();
#endif  // V8_ENABLE_WEBASSEMBLY
}

bool FrameInspector::ParameterIsShadowedByContextLocal(
    DirectHandle<ScopeInfo> info, DirectHandle<String> parameter_name) {
  return info->ContextSlotIndex(*parameter_name) != -1;
}

RedirectActiveFunctions::RedirectActiveFunctions(Isolate* isolate,
                                                 Tagged<DebugInfo> debug_info,
                                                 Mode mode)
    : debug_info_(debug_info), mode_(mode) {
  DCHECK(debug_info->HasInstrumentedBytecodeArray());
}

void RedirectActiveFunctions::VisitThread(Isolate* isolate,
                                          ThreadLocalTop* top) {
  Tagged<BytecodeArray> original_bytecode =
      debug_info_->OriginalBytecodeArray(isolate);
  Tagged<BytecodeArray> debug_bytecode =
      debug_info_->DebugBytecodeArray(isolate);
  Tagged<SharedFunctionInfo> shared = debug_info_->shared();

  for (JavaScriptStackFrameIterator it(isolate, top); !it.done();
       it.Advance()) {
    JavaScriptFrame* frame = it.frame();
    // Skip live-edited frames, they'll be restarted from scratch anyway.
    if (isolate->debug()->ShouldRestartFrame(frame->id())) continue;
    Tagged<JSFunction> function = frame->function();
    if (!frame->is_interpreted()) continue;
    if (function->shared() != shared) continue;
    InterpretedFrame* interpreted_frame =
        reinterpret_cast<InterpretedFrame*>(frame);

    if (mode_ == Mode::kUseDebugBytecode) {
      SBXCHECK_EQ(interpreted_frame->GetBytecodeArray(), original_bytecode);
      interpreted_frame->PatchBytecodeArray(debug_bytecode);
    } else {
      SBXCHECK_EQ(interpreted_frame->GetBytecodeArray(), debug_bytecode);
      interpreted_frame->PatchBytecodeArray(original_bytecode);
    }
  }
}

}  // namespace internal
}  // namespace v8
