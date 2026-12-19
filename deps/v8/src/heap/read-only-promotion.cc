// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/read-only-promotion.h"

#include <unordered_set>

#include "src/codegen/external-reference-encoder.h"
#include "src/common/assert-scope.h"
#include "src/execution/isolate.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/heap.h"
#include "src/heap/read-only-spaces.h"
#include "src/heap/visit-object.h"
#include "src/objects/code-inl.h"
#include "src/objects/heap-object-field-inl.h"
#include "src/objects/heap-object-inl.h"
#include "src/objects/objects-inl.h"
#include "src/sandbox/external-pointer-table.h"
#include "src/sandbox/trusted-pointer-scope.h"
#include "src/sandbox/trusted-pointer-table.h"
#include "src/utils/ostreams.h"

namespace v8 {
namespace internal {
namespace {

// Convenience aliases:
using HeapObjectSet = std::unordered_set<Tagged<HeapObject>, Object::Hasher,
                                         Object::KeyEqualSafe>;
using HeapObjectMap = std::unordered_map<Tagged<HeapObject>, Tagged<HeapObject>,
                                         Object::Hasher, Object::KeyEqualSafe>;
using HeapObjectList = std::vector<Tagged<HeapObject>>;

bool Contains(const HeapObjectSet& s, Tagged<HeapObject> o) {
  return s.count(o) != 0;
}
bool Contains(const HeapObjectMap& s, Tagged<HeapObject> o) {
  return s.count(o) != 0;
}

enum class PromoRecommendation {
  // Do not promote this object.
  kReject,
  // Do promote this object.
  kPromote,

  // Promote if it's referenced by an object that must be promoted, otherwise
  // do not promote.
  // This is a rare case when by looking at an object itself it's not clear
  // whether it should be promoted or not. The decision can be made later
  // only taking into account where it's used.
  // One of such examples is ArrayList which shouldn't be promoted unless
  // it's a value of TemplateInfoWithProperties::property_list or
  // TemplateInfoWithProperties::property_accessors of a template that
  // should be promoted to RO space.
  kMatchHost,
};
using enum PromoRecommendation;

class Committee final {
 public:
  static HeapObjectList DeterminePromotees(
      Isolate* isolate, const DisallowGarbageCollection& no_gc,
      const SafepointScope& safepoint_scope) {
    return Committee(isolate).DeterminePromotees(safepoint_scope);
  }

 private:
  explicit Committee(Isolate* isolate)
      : isolate_(isolate), ref_encoder_(isolate) {}

  const ExternalReferenceEncoder& ref_encoder() const { return ref_encoder_; }

  HeapObjectList DeterminePromotees(const SafepointScope& safepoint_scope) {
    DCHECK(promo_accepted_.empty());
    DCHECK(promo_rejected_.empty());

    // List of promotees as discovered in insertion order. Using the
    // `HeapObjectIterator` will visit pages in insertion order from a GC
    // perspective which is deterministic independent of the absolute pages
    // provided by the OS allocators in case of 32-bit builds (that don't use
    // cages).
    //
    // We keep a separate HeapObjectList as there's no standard-equivalent for a
    // hash set that can maintain insertion order.
    HeapObjectList promo_accepted_list;

    // We assume that a full and precise GC has reclaimed all dead objects
    // and therefore that no filtering of unreachable objects is required here.
    HeapObjectIterator it(isolate_->heap(), safepoint_scope);
    for (Tagged<HeapObject> o = it.Next(); !o.is_null(); o = it.Next()) {
      DCHECK(!HeapLayout::InReadOnlySpace(o));

      // Note that cycles prevent us from promoting/rejecting each subgraph as
      // we visit it, since locally we cannot determine whether the deferred
      // decision on the 'cycle object' will be 'promote' or 'reject'. This
      // could be solved if necessary (with more complex code), but for now
      // there are no performance issues.
      HeapObjectSet accepted_subgraph;  // Either all are accepted or none.
      HeapObjectList accepted_subgraph_list;
      HeapObjectSet visited;            // Cycle detection.
      if (!EvaluateSubgraph(std::nullopt, o, &accepted_subgraph, &visited,
                            &accepted_subgraph_list)) {
        continue;
      }
      if (accepted_subgraph.empty()) {
        continue;
      }

      if (V8_UNLIKELY(v8_flags.trace_read_only_promotion)) {
        LogAcceptedPromotionSet(accepted_subgraph);
      }
      promo_accepted_.insert(accepted_subgraph.begin(),
                             accepted_subgraph.end());
      promo_accepted_list.insert(promo_accepted_list.end(),
                                 accepted_subgraph_list.begin(),
                                 accepted_subgraph_list.end());
    }
    if (V8_UNLIKELY(v8_flags.trace_read_only_promotion)) {
      for (auto o : promo_deferred_) {
        LogRejectedPromotionForNoMatchingHost(o);
      }
    }

    // Remove duplicates from the promo_accepted_list. Note we have to jump
    // through these hoops in order to preserve deterministic ordering
    // (otherwise simply using the promo_accepted_ set would be sufficient).
    HeapObjectSet seen_promotees;
    HeapObjectList promotees;
    promotees.reserve(promo_accepted_list.size());
    for (Tagged<HeapObject> o : promo_accepted_list) {
      if (Contains(seen_promotees, o)) continue;
      seen_promotees.insert(o);
      promotees.push_back(o);
    }
    CHECK_EQ(promotees.size(), promo_accepted_.size());

    return promotees;
  }

  // Returns `false` if the subgraph rooted at `o` is rejected.
  // Returns `true` if it is accepted, or if we've reached a cycle and `o`
  // will be processed further up the callchain.
  bool EvaluateSubgraph(std::optional<Tagged<HeapObject>> maybe_host,
                        Tagged<HeapObject> o, HeapObjectSet* accepted_subgraph,
                        HeapObjectSet* visited, HeapObjectList* promotees) {
    if (HeapLayout::InReadOnlySpace(o)) return true;
    if (Contains(promo_rejected_, o)) return false;
    if (Contains(promo_accepted_, o)) return true;
    if (Contains(*visited, o)) return true;
    visited->insert(o);
    PromoRecommendation recommendation =
        GetPromoRecommendation(this, isolate_, o);
    switch (recommendation) {
      case kPromote:
        break;
      case kReject: {
        const auto& [it, inserted] = promo_rejected_.insert(o);
        if (V8_UNLIKELY(v8_flags.trace_read_only_promotion) && inserted) {
          LogRejectedPromotionForFailedPredicate(o);
        }
        return false;
      }
      case kMatchHost:
        if (!maybe_host.has_value()) {
          // We've met this object during regular heap iteration and don't know
          // yet how it's used. Postpone the decision for later.
          DCHECK(!Contains(promo_deferred_, o));
          promo_deferred_.insert(o);
          visited->erase(o);
          return false;
        }
        // This object is referenced by another promotion candidate, so
        // let this one be promoted too.
        promo_deferred_.erase(o);
        break;
    }
    // Recurse into outgoing pointers.
    CandidateVisitor v(this, accepted_subgraph, visited, promotees, maybe_host);
    VisitObject(isolate_, o, &v);
    if (!v.all_slots_are_promo_candidates()) {
      const auto& [it, inserted] = promo_rejected_.insert(o);
      if (V8_UNLIKELY(v8_flags.trace_read_only_promotion) && inserted) {
        LogRejectedPromotionForInvalidSubgraph(o,
                                               v.first_rejected_slot_offset());
      }
      if (Tagged<TemplateInfo> info; TryCast<TemplateInfo>(o, &info)) {
        CHECK_WITH_MSG(!info->should_promote_to_read_only(),
                       "v8::Template was asked to be promoted to "
                       "read only space but it wasn't possible. "
                       "Use --trace-read-only-promotion for debugging.");
      }
      return false;
    }

    accepted_subgraph->insert(o);
    promotees->push_back(o);

    // Some sanity checks for general-purpose objects (they should be included
    // only as a part of expected hosts).
    DCHECK_IMPLIES(IsArrayList(o),
                   maybe_host.has_value() &&
                       IsTemplateInfoWithProperties(maybe_host.value()));
    DCHECK_IMPLIES(
        IsFunctionTemplateRareData(o),
        maybe_host.has_value() && IsFunctionTemplateInfo(maybe_host.value()));
    DCHECK_IMPLIES(
        IsScopeInfo(o),
        maybe_host.has_value() && (IsSharedFunctionInfo(maybe_host.value()) ||
                                   IsScopeInfo(maybe_host.value())));
    return true;
  }

#define PROMO_CANDIDATE_TYPE_LIST(V) \
  V(AccessCheckInfo)                 \
  V(AccessorInfo)                    \
  V(ArrayList)                       \
  V(Code)                            \
  V(CodeWrapper)                     \
  V(JSExternalObject)                \
  V(ObjectTemplateInfo)              \
  V(FunctionTemplateInfo)            \
  V(FunctionTemplateRareData)        \
  V(InterceptorInfo)                 \
  V(ScopeInfo)                       \
  V(SharedFunctionInfo)              \
  V(Symbol)
  // TODO(jgruber): Don't forget to extend ReadOnlyPromotionImpl::Verify when
  // adding new object types here.

  static PromoRecommendation GetPromoRecommendation(Committee* committee,
                                                    Isolate* isolate,
                                                    Tagged<HeapObject> o) {
    const InstanceType itype = o->map()->instance_type();
#define V(TYPE)                                                               \
  if (InstanceTypeChecker::Is##TYPE(itype)) {                                 \
    if constexpr (is_subtype_v<TYPE, TrustedObject>) {                        \
      return GetPromoRecommendation##TYPE(committee, isolate,                 \
                                          TrustedCast<TYPE>(o));              \
    } else {                                                                  \
      return GetPromoRecommendation##TYPE(committee, isolate, Cast<TYPE>(o)); \
    }                                                                         \
    /* NOLINTNEXTLINE(readability/braces) */                                  \
  } else
    PROMO_CANDIDATE_TYPE_LIST(V)
    /* if { ... } else */ {
      return kReject;
    }
#undef V
    UNREACHABLE();
  }
#undef PROMO_CANDIDATE_TYPE_LIST

#define DEF_PROMO_CANDIDATE(Type)                               \
  static PromoRecommendation GetPromoRecommendation##Type(      \
      Committee* committee, Isolate* isolate, Tagged<Type> o) { \
    return kPromote;                                            \
  }
#define DEF_MATCH_HOST_CANDIDATE(Type)                          \
  static PromoRecommendation GetPromoRecommendation##Type(      \
      Committee* committee, Isolate* isolate, Tagged<Type> o) { \
    return kMatchHost;                                          \
  }

  DEF_PROMO_CANDIDATE(AccessCheckInfo)
  DEF_PROMO_CANDIDATE(AccessorInfo)
  DEF_MATCH_HOST_CANDIDATE(ArrayList)
  // Promote v8::External only if it's used by a v8::Template that was
  // explicitly requested to be promoted to RO space.
  DEF_MATCH_HOST_CANDIDATE(JSExternalObject)

  static PromoRecommendation GetPromoRecommendationFunctionTemplateInfo(
      Committee* committee, Isolate* isolate, Tagged<FunctionTemplateInfo> o) {
    // This flag is set by the embedder explicitly by calling
    // v8::FunctionTemplate::SealAndPrepareForPromotionToReadOnly(..).
    return o->should_promote_to_read_only() ? kPromote : kReject;
  }
  // The rare data stays mutable unless its v8::FunctionTemplate was explicitly
  // requested to be promoted to RO space.
  DEF_MATCH_HOST_CANDIDATE(FunctionTemplateRareData)

  static PromoRecommendation GetPromoRecommendationCode(Committee* committee,
                                                        Isolate* isolate,
                                                        Tagged<Code> o) {
    // Only embedded builtins can live in RO space. Copies of the interpreter
    // entry trampoline have a builtin id but an on-heap InstructionStream.
    return Builtins::kCodeObjectsAreInROSpace && o->is_builtin() &&
                   !o->has_instruction_stream()
               ? kPromote
               : kReject;
  }
  static PromoRecommendation GetPromoRecommendationCodeWrapper(
      Committee* committee, Isolate* isolate, Tagged<CodeWrapper> o) {
    return GetPromoRecommendationCode(committee, isolate, o->code(isolate));
  }
  DEF_PROMO_CANDIDATE(InterceptorInfo)

  static PromoRecommendation GetPromoRecommendationObjectTemplateInfo(
      Committee* committee, Isolate* isolate, Tagged<ObjectTemplateInfo> o) {
    // This flag is set by the embedder explicitly by calling
    // v8::ObjectTemplate::SealAndPrepareForPromotionToReadOnly(..).
    return o->should_promote_to_read_only() ? kPromote : kReject;
  }

  // ScopeInfo stays mutable unless its owning SharedFunctionInfo (or child
  // ScopeInfo) is promoted to RO space. Script-backed SFIs are rejected below,
  // so user-script ScopeInfos remain mutable for SetName and script merging.
  DEF_MATCH_HOST_CANDIDATE(ScopeInfo)
  static PromoRecommendation GetPromoRecommendationSharedFunctionInfo(
      Committee* committee, Isolate* isolate, Tagged<SharedFunctionInfo> o) {
    // Only internal SFIs are guaranteed to remain immutable.
    if (o->has_script(kAcquireLoad)) return kReject;

    // kIllegal is used for js_global_object_function, which is created during
    // bootstrapping but never rooted. We currently assumed that all objects in
    // the snapshot are live. But RO space is 1) not GC'd and 2) serialized
    // verbatim, preserving dead objects. As a workaround, exclude this builtin
    // id from RO allocation.
    // TODO(jgruber): A better solution. Remove the liveness assumption (see
    // heap-profiler-unittest.cc)? Overwrite dead RO objects with fillers
    // pre-serialization? Implement a RO GC pass pre-serialization?
    if (o->HasBuiltinId() && o->builtin_id() != Builtin::kIllegal) {
      // Any uncompiled builtin SFI must have a script and have been rejected
      // above.
      CHECK_NE(o->builtin_id(), Builtin::kCompileLazy);
      return kPromote;
    }
    // Api functions are good candidates for promotion.
    if (o->IsApiFunction()) return kPromote;
    return kReject;
  }
  DEF_PROMO_CANDIDATE(Symbol)

#undef DEF_PROMO_CANDIDATE

  // Recurses into all tagged slots of an object and tracks whether predicates
  // failed on any part of the subgraph.
  class CandidateVisitor : public ObjectVisitor {
   public:
    CandidateVisitor(Committee* committee, HeapObjectSet* accepted_subgraph,
                     HeapObjectSet* visited, HeapObjectList* promotees,
                     std::optional<Tagged<HeapObject>> maybe_host)
        : committee_(committee),
          accepted_subgraph_(accepted_subgraph),
          visited_(visited),
          promotees_(promotees),
          maybe_host_(maybe_host) {}

    // Promotion decisions for some objects might depend on the properties
    // of the "outer" object.
    std::optional<Tagged<HeapObject>> maybe_host() const { return maybe_host_; }

    int first_rejected_slot_offset() const {
      return first_rejected_slot_offset_;
    }
    bool all_slots_are_promo_candidates() const {
      return first_rejected_slot_offset_ == -1;
    }

    void VisitPointers(Tagged<HeapObject> host, MaybeObjectSlot start,
                       MaybeObjectSlot end) final {
      if (!all_slots_are_promo_candidates()) return;
      for (MaybeObjectSlot slot = start; slot < end; slot++) {
        Tagged<MaybeObject> maybe_object = slot.load(committee_->isolate_);
        Tagged<HeapObject> heap_object;
        if (!maybe_object.GetHeapObject(&heap_object)) continue;
        if (!committee_->EvaluateSubgraph({host}, heap_object,
                                          accepted_subgraph_, visited_,
                                          promotees_)) {
          first_rejected_slot_offset_ =
              static_cast<int>(slot.address() - host.address());
          DCHECK_GE(first_rejected_slot_offset_, 0);
          return;
        }
      }
    }
    void VisitPointers(Tagged<HeapObject> host, ObjectSlot start,
                       ObjectSlot end) final {
      VisitPointers(host, MaybeObjectSlot(start), MaybeObjectSlot(end));
    }
    void VisitInstructionStreamPointer(Tagged<Code> host,
                                       InstructionStreamSlot slot) final {
      DCHECK(host->is_builtin());
    }
    void VisitMapPointer(Tagged<HeapObject> host) final {
      MaybeObjectSlot slot =
          host->RawMaybeWeakField(offsetof(HeapObject, map_));
      VisitPointers(host, slot, slot + 1);
    }
#ifdef V8_ENABLE_SANDBOX
    void VisitTrustedPointer(Tagged<HeapObject> host, TrustedPointerSlot slot,
                             TrustedPointerMode mode) final {
      if (!all_slots_are_promo_candidates()) return;
      TrustedPointerHandle handle = slot.Relaxed_LoadHandle();
      if (handle == kNullTrustedPointerHandle) return;

      Isolate* isolate = committee_->isolate_;
      TrustedPointerTable* tpt =
          &IsolateForSandbox(isolate).GetTrustedPointerTableFor(
              slot.tag_range());
      Address obj_addr = tpt->Get(handle, slot.tag_range());
      Tagged<HeapObject> heap_object =
          Cast<HeapObject>(Tagged<Object>(obj_addr));

      if (!committee_->EvaluateSubgraph({host}, heap_object, accepted_subgraph_,
                                        visited_, promotees_)) {
        first_rejected_slot_offset_ =
            static_cast<int>(slot.address() - host.address());
        DCHECK_GE(first_rejected_slot_offset_, 0);
      }
    }
#endif  // V8_ENABLE_SANDBOX

   private:
    Committee* const committee_;
    HeapObjectSet* const accepted_subgraph_;
    HeapObjectSet* const visited_;
    HeapObjectList* const promotees_;
    std::optional<Tagged<HeapObject>> maybe_host_;
    int first_rejected_slot_offset_ = -1;
  };

  static void LogAcceptedPromotionSet(const HeapObjectSet& os) {
    std::cout << "ro-promotion: accepted set {";
    for (Tagged<HeapObject> o : os) {
      std::cout << reinterpret_cast<void*>(o.ptr()) << ", ";
    }
    std::cout << "}\n";
  }

  static void LogRejectedPromotionForFailedPredicate(Tagged<HeapObject> o) {
    std::cout << "ro-promotion: rejected due to failed predicate "
              << reinterpret_cast<void*>(o.ptr()) << " ("
              << o->map()->instance_type() << ")"
              << "\n";
  }

  void LogRejectedPromotionForNoMatchingHost(Tagged<HeapObject> o) {
    std::cout << "ro-promotion: rejected because it wasn't included into any "
                 "accepted set "
              << reinterpret_cast<void*>(o.ptr()) << " ("
              << o->map()->instance_type() << ")"
              << "\n";
  }

  void LogRejectedPromotionForInvalidSubgraph(Tagged<HeapObject> o,
                                              int first_rejected_slot_offset) {
    std::cout << "ro-promotion: rejected due to rejected subgraph "
              << reinterpret_cast<void*>(o.ptr()) << " ("
              << o->map()->instance_type() << ")"
              << " at slot offset " << first_rejected_slot_offset << " ";

    MaybeObjectSlot slot = o->RawMaybeWeakField(first_rejected_slot_offset);
    Tagged<MaybeObject> maybe_object = slot.load(isolate_);
    Tagged<HeapObject> heap_object;
    if (maybe_object.GetHeapObject(&heap_object)) {
      std::cout << reinterpret_cast<void*>(heap_object.ptr()) << " ("
                << heap_object->map()->instance_type() << ")"
                << "\n";
    } else {
      std::cout << "<cleared weak object>\n";
    }
  }

  Isolate* const isolate_;
  ExternalReferenceEncoder ref_encoder_;
  HeapObjectSet promo_accepted_;
  HeapObjectSet promo_rejected_;
  HeapObjectSet promo_deferred_;
};

class ReadOnlyPromotionImpl final : public AllStatic {
 public:
  static void CopyToReadOnlyHeap(
      Isolate* isolate, const std::vector<Tagged<HeapObject>>& promotees,
      HeapObjectMap* moves) {
    ReadOnlySpace* rospace = isolate->heap()->read_only_space();
    for (Tagged<HeapObject> src : promotees) {
      const SafeHeapObjectSize size = src->SafeSize();
      Tagged<HeapObject> dst =
          rospace->AllocateRaw(size.value(), kTaggedAligned).ToObjectChecked();
      Heap::CopyBlock(dst.address(), src.address(), size);
      moves->emplace(src, dst);

      if (V8_UNLIKELY(v8_flags.trace_read_only_promotion_verbose)) {
        LogPromotedObject(src, dst);
      }
    }
  }

  static void UpdatePointers(Isolate* isolate,
                             const SafepointScope& safepoint_scope,
                             const HeapObjectMap& moves) {
    Heap* heap = isolate->heap();
#ifdef V8_COMPRESS_POINTERS
    SegmentedTableBase::UnsealReadOnlySegmentScope unseal_scope(
        &isolate->external_pointer_table());
#endif  // V8_COMPRESS_POINTERS
    UpdatePointersVisitor v(isolate, &moves);

    // Iterate all roots.
    EmbedderStackStateScope stack_scope(
        isolate->heap(), EmbedderStackStateOrigin::kExplicitInvocation,
        StackState::kNoHeapPointers);
    heap->IterateRoots(&v, base::EnumSet<SkipRoot>{});

    // Iterate all objects on the mutable heap.
    // We assume that a full and precise GC has reclaimed all dead objects
    // and therefore that no filtering of unreachable objects is required here.
    HeapObjectIterator it(heap, safepoint_scope);
    for (Tagged<HeapObject> o = it.Next(); !o.is_null(); o = it.Next()) {
      VisitObject(isolate, o, &v);
    }

    // Iterate all objects we just copied into RO space.
    for (auto [src, dst] : moves) {
      VisitObject(isolate, dst, &v);
    }

#ifdef V8_ENABLE_SANDBOX
    v.ZapOldCodePointerTableEntries();
#endif

    // Iterate all entries in the JSDispatchTable as they could contain
    // pointers to promoted Code objects.
    JSDispatchTable& jdt = isolate->js_dispatch_table();
    jdt.IterateActiveEntriesIn(
        heap->js_dispatch_table_space(), [&](JSDispatchHandle handle) {
          Tagged<Code> old_code = jdt.GetCode(handle);
          auto it = moves.find(old_code);
          if (it == moves.end()) return;
          Tagged<HeapObject> new_code = it->second;
          CHECK(IsCode(new_code));
          // TODO(saelo): is it worth logging something in this case?
          jdt.SetCodeNoWriteBarrier(handle, TrustedCast<Code>(new_code),
                                    isolate);
        });
    // Note the we should technically also update the entries in the
    // read_only_js_dispatch_table_space but it's currently not needed as we
    // won't be accessing them.
  }

  static void DeleteDeadObjects(Isolate* isolate,
                                const SafepointScope& safepoint_scope,
                                const HeapObjectMap& moves) {
    // After moving a source object to a new destination, overwrite the source
    // memory with a filler. This is needed for moved objects that are verified
    // by the heap verifier to have a 1-1 relation with some other object (e.g.
    // objects related to trusted space). The verifier won't compute liveness
    // and instead just iterates linearly over pages. Without this change the
    // verifier would fail on this now-dead object.
    for (auto [src, dst] : moves) {
      CHECK(!HeapLayout::InReadOnlySpace(src));
      isolate->heap()->CreateFillerObjectAt(src.address(), src->Size(),
                                            Executability::NOT_EXECUTABLE);
    }
  }

  static void Verify(Isolate* isolate, const SafepointScope& safepoint_scope) {
#ifdef DEBUG
    // Verify that certain objects were promoted as expected.
    //
    // Known objects.
    Heap* heap = isolate->heap();
    CHECK(HeapLayout::InReadOnlySpace(
        heap->promise_all_resolve_element_closure_shared_fun()));
    CHECK(HeapLayout::InReadOnlySpace(heap->error_stack_getter_fun_template()));
    CHECK(HeapLayout::InReadOnlySpace(heap->error_stack_setter_fun_template()));

    // TODO(jgruber): Extend here with more objects as they are added to
    // the promotion algorithm.

    // Builtin Code objects.
    if (Builtins::kCodeObjectsAreInROSpace) {
      Builtins* builtins = isolate->builtins();
      for (int i = 0; i < Builtins::kBuiltinCount; i++) {
        CHECK(HeapLayout::InReadOnlySpace(
            builtins->code(static_cast<Builtin>(i))));
      }
    }
#endif  // DEBUG
  }

 private:
  class UpdatePointersVisitor final : public ObjectVisitor, public RootVisitor {
   public:
    UpdatePointersVisitor(Isolate* isolate, const HeapObjectMap* moves)
        : isolate_(isolate), moves_(moves) {
#ifdef V8_COMPRESS_POINTERS
      for (auto [_src, dst] : *moves_) {
        promoted_objects_.emplace(dst);
#ifdef V8_ENABLE_SANDBOX
        if (IsExposedTrustedObject(dst)) {
          PromoteTrustedPointerEntryFor(TrustedCast<ExposedTrustedObject>(dst));
        }
#endif  // V8_ENABLE_SANDBOX
      }
#endif  // V8_COMPRESS_POINTERS
    }

    // The RootVisitor interface.
    void VisitRootPointers(Root root, const char* description,
                           FullObjectSlot start, FullObjectSlot end) final {
      for (FullObjectSlot slot = start; slot < end; slot++) {
        ProcessSlot(root, slot);
      }
    }

    // The ObjectVisitor interface.
    void VisitPointers(Tagged<HeapObject> host, MaybeObjectSlot start,
                       MaybeObjectSlot end) final {
      for (MaybeObjectSlot slot = start; slot < end; slot++) {
        ProcessSlot(host, slot);
      }
    }
    void VisitPointers(Tagged<HeapObject> host, ObjectSlot start,
                       ObjectSlot end) final {
      VisitPointers(host, MaybeObjectSlot(start), MaybeObjectSlot(end));
    }
    void VisitInstructionStreamPointer(Tagged<Code> host,
                                       InstructionStreamSlot slot) final {
      // InstructionStream objects never move to RO space.
    }
    void VisitMapPointer(Tagged<HeapObject> host) final {
      ProcessSlot(host, host->RawMaybeWeakField(offsetof(HeapObject, map_)));
    }
    void VisitExternalPointer(Tagged<HeapObject> host,
                              ExternalPointerSlot slot) final {
#ifdef V8_COMPRESS_POINTERS
      if (promoted_objects_.find(host) == promoted_objects_.end()) return;

      // If we reach here, `host` is a moved object with external pointer slots
      // located in RO space. To preserve the 1:1 relation between slots and
      // table entries, allocate a new entry (in
      // read_only_external_pointer_space) now.
      RecordProcessedSlotIfDebug(slot.address());
      Address slot_value = slot.load(isolate_);
      ExternalPointerTag tag;
      // `slot` can have a tag range, but for slot.init below we need an exact
      // tag. Therefore we load the actual tag of the slot. However, we do that
      // only if there is actually a value stored in the slot. If not, then the
      // slot is uninitialized, and so far code with tag ranges only handles
      // initialized slots. Therefore we can use the exact tag of the slot.
      if (slot_value) {
        tag = slot.load_tag(isolate_);
      } else {
        DCHECK(slot.ExactTagIsKnown());
        tag = slot.exact_tag();
      }
      slot.init(isolate_, host, slot_value, tag);

      if (V8_UNLIKELY(v8_flags.trace_read_only_promotion_verbose)) {
        LogUpdatedExternalPointerTableEntry(host, slot, slot_value);
      }
#endif  // V8_COMPRESS_POINTERS
    }
    void VisitTrustedPointer(Tagged<HeapObject> host, TrustedPointerSlot slot,
                             TrustedPointerMode mode) final {
#ifdef V8_ENABLE_SANDBOX
      VisitCodePointer(host, slot);
#endif  // V8_ENABLE_SANDBOX
    }
    void VisitTrustedPointerTableEntry(Tagged<HeapObject> host,
                                       TrustedPointerSlot slot) final {
#ifdef V8_ENABLE_SANDBOX
      VisitCodePointer(host, slot);
#endif  // V8_ENABLE_SANDBOX
    }
    void VisitCompressedRootPointers(Root root, const char* description,
                                     OffHeapObjectSlot start,
                                     OffHeapObjectSlot end) override {
      // We shouldn't have moved any string table contents (which is what
      // OffHeapObjectSlot currently refers to).
      for (OffHeapObjectSlot slot = start; slot < end; slot++) {
        Tagged<Object> o = slot.load(isolate_);
        if (!IsHeapObject(o)) continue;
        CHECK(!Contains(*moves_, Cast<HeapObject>(o)));
      }
    }

#ifdef V8_ENABLE_SANDBOX
    void ZapOldCodePointerTableEntries() {
      TrustedPointerTable* tpt =
          &IsolateForSandbox(isolate_).GetTrustedPointerTableFor(
              kCodeTrustedPointerTag);
      for (auto [old_handle, _new_handle] : code_pointer_moves_) {
        tpt->Zap(old_handle);
      }
    }
#endif

   private:
    void ProcessSlot(Root root, FullObjectSlot slot) {
      Tagged<Object> old_slot_value_obj = slot.load(isolate_);
#ifdef V8_ENABLE_DIRECT_HANDLE
      if (old_slot_value_obj.ptr() == kTaggedNullAddress) return;
#endif
      if (!IsHeapObject(old_slot_value_obj)) return;
      Tagged<HeapObject> old_slot_value = Cast<HeapObject>(old_slot_value_obj);
      auto it = moves_->find(old_slot_value);
      if (it == moves_->end()) return;
      Tagged<HeapObject> new_slot_value = it->second;
      slot.store(new_slot_value);
      if (V8_UNLIKELY(v8_flags.trace_read_only_promotion_verbose)) {
        LogUpdatedPointer(root, slot, old_slot_value, new_slot_value);
      }
    }
    void ProcessSlot(Tagged<HeapObject> host, MaybeObjectSlot slot) {
      Tagged<MaybeObject> old_value = slot.load(isolate_);
      Tagged<HeapObject> old_slot_value;
      if (!old_value.GetHeapObject(&old_slot_value)) return;
      auto it = moves_->find(old_slot_value);
      if (it == moves_->end()) return;
      Tagged<HeapObject> new_slot_value = it->second;
      slot.store(old_value.IsWeak() ? MakeWeak(new_slot_value)
                                    : Tagged<MaybeObject>(new_slot_value));
      if (V8_UNLIKELY(v8_flags.trace_read_only_promotion_verbose)) {
        LogUpdatedPointer(host, slot, old_slot_value, new_slot_value);
      }
    }

#ifdef V8_ENABLE_SANDBOX
    void VisitCodePointer(Tagged<HeapObject> host, TrustedPointerSlot slot) {
      TrustedPointerHandle old_handle = slot.Relaxed_LoadHandle();
      if (old_handle == kNullTrustedPointerHandle) return;

      TrustedPointerTable* tpt =
          &IsolateForSandbox(isolate_).GetTrustedPointerTableFor(
              slot.tag_range());
      Address old_obj_addr = tpt->Get(old_handle, slot.tag_range());
      Tagged<HeapObject> old_obj =
          Cast<HeapObject>(Tagged<Object>(old_obj_addr));

      auto it = moves_->find(old_obj);
      if (it != moves_->end()) {
        Tagged<ExposedTrustedObject> promoted_obj =
            TrustedCast<ExposedTrustedObject>(it->second);
        auto it2 = promoted_code_to_handle_.find(promoted_obj.address());
        if (it2 != promoted_code_to_handle_.end()) {
          TrustedPointerHandle new_handle = it2->second;
          RecordProcessedSlotIfDebug(slot.address());
          slot.Relaxed_StoreHandle(new_handle);
          if (v8_flags.trace_read_only_promotion_verbose) [[unlikely]] {
            LogUpdatedCodePointerTableEntry(host, slot, old_handle, new_handle);
          }
          return;
        }
      } else if (HeapLayout::InReadOnlySpace(old_obj)) {
        TrustedPointerHandle new_handle =
            TrustedCast<ExposedTrustedObject>(old_obj)
                ->self_trusted_pointer_handle();
        slot.Relaxed_StoreHandle(new_handle);
        if (v8_flags.trace_read_only_promotion_verbose) [[unlikely]] {
          LogUpdatedCodePointerTableEntry(host, slot, old_handle, new_handle);
        }
        return;
      }
    }

    void PromoteTrustedPointerEntryFor(Tagged<ExposedTrustedObject> obj) {
      // If we reach here, `obj` is a moved ExposedTrustedObject located in RO
      // space.
      CHECK(HeapLayout::InReadOnlySpace(obj));

      InstanceType instance_type = obj->map()->instance_type();
      SharedFlag shared = SharedFlag(HeapLayout::InAnySharedSpace(obj));
      TrustedPointerTag tag =
          TrustedPointerTagFromInstanceType(instance_type, shared);

      TrustedPointerSlot slot = obj->RawTrustedPointerField(
          offsetof(ExposedTrustedObject, self_trusted_pointer_), tag);

      TrustedPointerHandle old_handle = slot.Relaxed_LoadHandle();
      if (old_handle == kNullTrustedPointerHandle) return;

      TrustedPointerTable* tpt =
          &IsolateForSandbox(isolate_).GetTrustedPointerTableFor(tag);

      // To preserve the 1:1 relation between slots and table entries,
      // allocate a new entry (in the trusted_pointer_space of the RO heap) now.
      // The slot will be updated later, when the object is visited.
      TrustedPointerTable::Space* space =
          IsolateForSandbox(isolate_).GetTrustedPointerTableSpaceFor(
              tag, slot.address());

      DisallowJavascriptExecution no_js(isolate_);
      TrustedPointerPublishingScope scope(isolate_, no_js);
      SegmentedTableBase::UnsealReadOnlySegmentScope unseal_scope(tpt);
      TrustedPointerHandle new_handle =
          tpt->AllocateAndInitializeEntry(space, obj.ptr(), tag, &scope);
      scope.MarkSuccess();

      code_pointer_moves_.emplace(old_handle, new_handle);
      promoted_code_to_handle_.emplace(obj.address(), new_handle);

      if (V8_UNLIKELY(v8_flags.trace_read_only_promotion_verbose)) {
        if (Is<Code>(obj)) {
          LogPromotedCodePointerTableEntry(TrustedCast<Code>(obj), old_handle,
                                           new_handle);
        }
      }
    }
#endif  // V8_ENABLE_SANDBOX

    void LogUpdatedPointer(Root root, FullObjectSlot slot,
                           Tagged<HeapObject> old_slot_value,
                           Tagged<HeapObject> new_slot_value) {
      std::cout << "ro-promotion: updated pointer {root "
                << static_cast<int>(root) << " slot "
                << reinterpret_cast<void*>(slot.address()) << " from "
                << reinterpret_cast<void*>(old_slot_value.ptr()) << " to "
                << reinterpret_cast<void*>(new_slot_value.ptr()) << "}\n";
    }
    void LogUpdatedPointer(Tagged<HeapObject> host, MaybeObjectSlot slot,
                           Tagged<HeapObject> old_slot_value,
                           Tagged<HeapObject> new_slot_value) {
      std::cout << "ro-promotion: updated pointer {host "
                << reinterpret_cast<void*>(host.address()) << " slot "
                << reinterpret_cast<void*>(slot.address()) << " from "
                << reinterpret_cast<void*>(old_slot_value.ptr()) << " to "
                << reinterpret_cast<void*>(new_slot_value.ptr()) << "}\n";
    }
    void LogUpdatedExternalPointerTableEntry(Tagged<HeapObject> host,
                                             ExternalPointerSlot slot,
                                             Address slot_value) {
      std::cout << "ro-promotion: updated external pointer slot {host "
                << reinterpret_cast<void*>(host.address()) << " slot "
                << reinterpret_cast<void*>(slot.address()) << " slot_value "
                << reinterpret_cast<void*>(slot_value) << "}\n";
    }
    void LogUpdatedCodePointerTableEntry(Tagged<HeapObject> host,
                                         TrustedPointerSlot slot,
                                         TrustedPointerHandle old_handle,
                                         TrustedPointerHandle new_handle) {
      std::cout << "ro-promotion: updated code pointer table entry {host "
                << reinterpret_cast<void*>(host.address()) << " slot "
                << reinterpret_cast<void*>(slot.address()) << " from "
                << AsHex(old_handle, 8, true) << " to "
                << AsHex(new_handle, 8, true) << "}\n";
    }

#ifdef DEBUG
    void RecordProcessedSlotIfDebug(Address slot_address) {
      // If this fails, we're visiting some object multiple times by accident.
      CHECK_EQ(processed_slots_.count(slot_address), 0);
      processed_slots_.insert(slot_address);
    }
    std::unordered_set<Address> processed_slots_;  // To avoid dupe processing.
#else
    void RecordProcessedSlotIfDebug(Address slot_address) const {}
#endif  // DEBUG

    Isolate* const isolate_;
    const HeapObjectMap* moves_;

#ifdef V8_COMPRESS_POINTERS
    HeapObjectSet promoted_objects_;
#endif  // V8_COMPRESS_POINTERS

#ifdef V8_ENABLE_SANDBOX
    // When an object owning an pointer table entry is relocated to the RO
    // space, it cannot just update the entry to point to its new location
    // (see b/330450848). A new pointer table entry must be allocated for the
    // relocated object, in a RO segment of the table.

    using TrustedPointerHandleMap =
        std::unordered_map<TrustedPointerHandle, TrustedPointerHandle>;
    TrustedPointerHandleMap code_pointer_moves_;
    std::unordered_map<Address, TrustedPointerHandle> promoted_code_to_handle_;
#endif  // V8_ENABLE_SANDBOX
  };

  static void LogPromotedObject(Tagged<HeapObject> src,
                                Tagged<HeapObject> dst) {
    std::cout << "ro-promotion: promoted object {from "
              << reinterpret_cast<void*>(src.ptr()) << " to "
              << reinterpret_cast<void*>(dst.ptr()) << "}\n";
  }

  static void LogPromotedCodePointerTableEntry(
      Tagged<Code> code, TrustedPointerHandle old_handle,
      TrustedPointerHandle new_handle) {
    std::cout << "ro-promotion: promoted code pointer table entry {code "
              << reinterpret_cast<void*>(code.ptr()) << " slot "
              << AsHex(old_handle, 8, true) << " to "
              << AsHex(new_handle, 8, true) << "}\n";
  }
};

}  // namespace

// static
void ReadOnlyPromotion::Promote(Isolate* isolate,
                                const SafepointScope& safepoint_scope,
                                const DisallowGarbageCollection& no_gc) {
  // Visit the mutable heap and determine the set of objects that can be
  // promoted to RO space.
  std::vector<Tagged<HeapObject>> promotees =
      Committee::DeterminePromotees(isolate, no_gc, safepoint_scope);
  // Physically copy promotee objects to RO space and track all object moves.
  HeapObjectMap moves;
  ReadOnlyPromotionImpl::CopyToReadOnlyHeap(isolate, promotees, &moves);
  // Update all references to moved objects to point at their new location in
  // RO space.
  ReadOnlyPromotionImpl::UpdatePointers(isolate, safepoint_scope, moves);
  ReadOnlyPromotionImpl::DeleteDeadObjects(isolate, safepoint_scope, moves);
  ReadOnlyPromotionImpl::Verify(isolate, safepoint_scope);
}

}  // namespace internal
}  // namespace v8
