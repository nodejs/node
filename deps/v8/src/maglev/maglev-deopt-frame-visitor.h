// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_DEOPT_FRAME_VISITOR_H_
#define V8_MAGLEV_MAGLEV_DEOPT_FRAME_VISITOR_H_

#include <type_traits>

#include "absl/container/flat_hash_set.h"
#include "src/maglev/maglev-interpreter-frame-state.h"
#include "src/maglev/maglev-ir.h"

namespace v8 {
namespace internal {
namespace maglev {

template <typename DeoptFrameT, typename Function>
inline void DeoptFrame::ForEachValueImpl(DeoptFrameT& frame, Function&& f) {
  switch (frame.type()) {
    case FrameType::kInterpretedFrame:
      f(frame.as_interpreted().closure());
      frame.as_interpreted().frame_state()->ForEachValue(
          frame.as_interpreted().unit(),
          [&](ValueNode*& node, interpreter::Register) { f(node); });
      break;
    case FrameType::kInlinedArgumentsFrame:
      f(frame.as_inlined_arguments().closure());
      for (ValueNode*& node : frame.as_inlined_arguments().arguments()) {
        f(node);
      }
      break;
    case FrameType::kConstructInvokeStubFrame:
      f(frame.as_construct_stub().receiver());
      f(frame.as_construct_stub().context());
      break;
    case FrameType::kBuiltinContinuationFrame:
      for (ValueNode*& node : frame.as_builtin_continuation().parameters()) {
        f(node);
      }
      f(frame.as_builtin_continuation().context());
      break;
  }
}

template <typename Function>
inline void DeoptFrame::ForEachValue(Function&& f) {
  ForEachValueImpl(*this, std::forward<Function>(f));
}

template <typename Function>
inline void DeoptFrame::ForEachValue(Function&& f) const {
  ForEachValueImpl(*this, std::forward<Function>(f));
}

template <typename Function>
inline DeoptFrame* DeoptFrame::Clone(Zone* zone, Function&& remap) const {
  DeoptFrame* parent_clone =
      parent_ != nullptr ? parent_->Clone(zone, remap) : nullptr;
  switch (type()) {
    case FrameType::kInterpretedFrame: {
      const auto& f = as_interpreted();
      const MaglevCompilationUnit& unit = f.unit();
      auto* new_fs = zone->New<CompactInterpreterFrameState>(
          unit, f.frame_state()->liveness());
      new_fs->ForEachValue(
          unit, [&](ValueNode*& dst, interpreter::Register reg) {
            dst = remap(f.frame_state()->GetValueOf(reg, unit));
          });
      return zone->New<InterpretedDeoptFrame>(
          unit, new_fs, remap(f.closure()), f.bytecode_position(),
          f.source_position(), parent_clone);
    }
    case FrameType::kInlinedArgumentsFrame: {
      const auto& f = as_inlined_arguments();
      ValueNode** args = zone->AllocateArray<ValueNode*>(f.arguments().size());
      for (size_t i = 0; i < f.arguments().size(); ++i) {
        args[i] = remap(f.arguments()[i]);
      }
      return zone->New<InlinedArgumentsDeoptFrame>(
          f.unit(), f.bytecode_position(), remap(f.closure()),
          base::Vector<ValueNode*>(args, f.arguments().size()), parent_clone);
    }
    case FrameType::kConstructInvokeStubFrame: {
      const auto& f = as_construct_stub();
      return zone->New<ConstructInvokeStubDeoptFrame>(
          f.unit(), f.source_position(), remap(f.receiver()),
          remap(f.context()), parent_clone);
    }
    case FrameType::kBuiltinContinuationFrame: {
      const auto& f = as_builtin_continuation();
      ValueNode** params =
          zone->AllocateArray<ValueNode*>(f.parameters().size());
      for (size_t i = 0; i < f.parameters().size(); ++i) {
        params[i] = remap(f.parameters()[i]);
      }
      compiler::OptionalJSFunctionRef js_target;
      if (f.is_javascript()) js_target = f.javascript_target();
      return zone->New<BuiltinContinuationDeoptFrame>(
          f.builtin_id(),
          base::Vector<ValueNode*>(params, f.parameters().size()),
          remap(f.context()), js_target, parent_clone);
    }
  }
  UNREACHABLE();
}

inline DeoptFrame* DeoptFrame::Clone(Zone* zone) const {
  return Clone(zone, [](ValueNode* v) { return v; });
}

template <typename DeoptInfoT>
class DeoptInfoVisitor {
 public:
  template <typename Function>
  static void ForEager(DeoptInfoT* deopt_info, Function&& f) {
    Visit(deopt_info->top_frame(), f);
  }

  template <typename Function>
  static void ForLazy(DeoptInfoT* deopt_info, Function&& f) {
    if (deopt_info->top_frame().parent()) {
      Visit(*deopt_info->top_frame().parent(), f);
    }
    VisitSingleFrame(deopt_info->top_frame(), f);
  }

  // Like ForEager/ForLazy, but deduplicates shared DeoptFrame chains (e.g.
  // caller parent frames shared across many deopt sites inside inlined callees)
  // for idempotent callbacks. Top-level frames without a parent skip the hash
  // set completely so uninlined functions pay zero hash-table overhead.
  template <typename Function>
  static void VisitDeduplicated(
      DeoptInfoT* deopt_info,
      absl::flat_hash_set<const DeoptFrame*>& visited_frames, Function&& f) {
    DeoptFrameT& top_frame = deopt_info->top_frame();
    if (top_frame.parent() == nullptr) {
      VisitSingleFrame(top_frame, f);
      return;
    }
    VisitChainDeduplicated(top_frame, visited_frames, f);
  }

 private:
  using DeoptFrameT = std::conditional_t<std::is_const_v<DeoptInfoT>,
                                         const DeoptFrame, DeoptFrame>;
  using ValueNodeT =
      std::conditional_t<std::is_const_v<DeoptInfoT>, ValueNode*, ValueNode*&>;
  using VirtualObjectT = std::conditional_t<std::is_const_v<DeoptInfoT>,
                                            const VirtualObject, VirtualObject>;

  template <typename Function>
  static void Visit(DeoptFrameT& frame, Function&& f) {
    if (frame.parent()) {
      Visit(*frame.parent(), f);
    }
    VisitSingleFrame(frame, f);
  }

  template <typename Function>
  static void VisitChainDeduplicated(
      DeoptFrameT& frame,
      absl::flat_hash_set<const DeoptFrame*>& visited_frames, Function&& f) {
    if (!visited_frames.insert(&frame).second) return;
    if (frame.parent()) {
      VisitChainDeduplicated(*frame.parent(), visited_frames, f);
    }
    VisitSingleFrame(frame, f);
  }

  template <typename Function>
  static void VisitSingleFrame(DeoptFrameT& frame, Function&& f) {
    auto updated_f = [&](ValueNodeT node) {
      if constexpr (std::is_same_v<ValueNodeT, ValueNode*&>) {
        ValueNode* unwrapped = node->UnwrapAndUpdateUseCountForDeopt();
        if (unwrapped != node) {
          // Deliberately blanket-escape any slot where mutable unwrapping
          // exposes an Allocation (Identity, conversion, or single-input Phi):
          // ForEachValue does not distinguish register roles and parent frames
          // are shared across eager/lazy deopts, so this slot may have to stay
          // materialized (lazy closure/receiver, builtin-continuation receiver,
          // or exception phi).
          if (Allocation* alloc = unwrapped->TryCast<Allocation>()) {
            if (!alloc->HasBeenAnalysed()) alloc->ForceEscaping();
          }
          node = unwrapped;
        }
      } else {
        node = node->Unwrap();
      }
      if (VirtualObjectT* vobject = node->TryGetDeoptVirtualObject()) {
        return vobject->ForEachNestedRuntimeInput(
            f, VirtualObject::ForEachSlotIterationMode::kForDeopt);
      }
      f(node);
    };
    frame.ForEachValue(updated_f);
  }
};

template <typename Function>
void EagerDeoptInfo::ForEachInput(Function&& f) {
  DeoptInfoVisitor<EagerDeoptInfo>::ForEager(this, f);
}

template <typename Function>
void EagerDeoptInfo::ForEachInput(Function&& f) const {
  DeoptInfoVisitor<const EagerDeoptInfo>::ForEager(this, f);
}

template <typename Function>
void LazyDeoptInfo::ForEachInput(Function&& f) {
  DeoptInfoVisitor<LazyDeoptInfo>::ForLazy(this, f);
}

template <typename Function>
void LazyDeoptInfo::ForEachInput(Function&& f) const {
  DeoptInfoVisitor<const LazyDeoptInfo>::ForLazy(this, f);
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_MAGLEV_MAGLEV_DEOPT_FRAME_VISITOR_H_
