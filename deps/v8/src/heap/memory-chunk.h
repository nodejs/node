// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_HEAP_MEMORY_CHUNK_H_
#define V8_HEAP_MEMORY_CHUNK_H_

#include "src/base/build_config.h"
#include "src/base/hashing.h"
#include "src/init/isolate-group.h"

#if V8_ENABLE_STICKY_MARK_BITS_BOOL
#define UNREACHABLE_WITH_STICKY_MARK_BITS() UNREACHABLE()
#else
#define UNREACHABLE_WITH_STICKY_MARK_BITS()
#endif

namespace v8 {
namespace internal {

namespace debug_helper_internal {
class ReadStringVisitor;
}  // namespace  debug_helper_internal

namespace compiler::turboshaft {
template <typename Next>
class AssemblerOpInterface;
}

class CodeStubAssembler;
class ExternalReference;
class Heap;
class LargePage;
class BasePage;
class MutablePage;
class NormalPage;
class ReadOnlyPage;
template <typename T>
class Tagged;
class TestDebugHelper;

// A chunk of memory of any size.
//
// For the purpose of the V8 sandbox the chunk can reside in either trusted or
// untrusted memory. Most information can actually be found on the corresponding
// metadata object that can be retrieved via `Metadata()` and its friends.
class V8_EXPORT_PRIVATE MemoryChunk final {
 public:
  // Memory chunk flags that for sandbox builds can be corrupted. Users of these
  // flags need to assume that the flags are inconsistent. In practice, only
  // flags that are required for fast paths should be kept here. All other flags
  // should be placed on the trusted counterparts, e.g. `BasePage`.
  //
  // TODO(429538831): Replace the flags in here with their trusted counterparts
  // as much as performance allows.
  enum Flag : uintptr_t {
    NO_FLAGS = 0u,

    // Chunk belongs to the writeable shared space.
    IN_WRITABLE_SHARED_SPACE = 1u << 0,

    // These two flags are used in the write barrier to catch "interesting"
    // references.
    POINTERS_TO_HERE_ARE_INTERESTING = 1u << 1,
    POINTERS_FROM_HERE_ARE_INTERESTING = 1u << 2,

    // Chunk in the from-space or a young large page that was not scavenged
    // yet.
    FROM_PAGE = 1u << 3,
    // Chunk in the to-space or a young large page that was scavenged.
    TO_PAGE = 1u << 4,

    // Chunk was allocated during major incremental marking. Only contains old
    // objects.
    BLACK_ALLOCATED = 1u << 5,

    // The chunk represents a large chunk of non-uniform size.
    LARGE_PAGE = 1u << 6,

    // The chunk was selected as evacuation candidate, meaning that objects on
    // this chunk are being relocated.
    EVACUATION_CANDIDATE = 1u << 7,

    // The chunk is in the new space of the young generation and already
    // survived at least one garbage collection cycle.
    NEW_SPACE_BELOW_AGE_MARK = 1u << 8,

#if !CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
    // Chunk belongs to the read-only heap and does not participate in garbage
    // collection.
    //
    // Note that read-only chunks have no owner so this is required for checking
    // space identity for these chunks.
    READ_ONLY_HEAP = 1u << 9,
#endif  // !CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL

#if V8_ENABLE_STICKY_MARK_BITS_BOOL
    // Sticky markbits only: Used to mark chunks belonging to spaces that do not
    // support young generation objects.
    STICKY_MARK_BIT_CONTAINS_ONLY_OLD = 1u << 10,

    // Sticky markbits only: Used in young generation checks. When sticky
    // mark-bits are enabled and major GC in progress, treat all objects as old.
    STICKY_MARK_BIT_IS_MAJOR_GC_IN_PROGRESS = 1u << 11,
#endif
  };

  using MainThreadFlags = base::Flags<Flag, uintptr_t>;

  static constexpr MainThreadFlags kAllFlagsMask = ~MainThreadFlags(NO_FLAGS);
  static constexpr MainThreadFlags kPointersToHereAreInterestingMask =
      POINTERS_TO_HERE_ARE_INTERESTING;
  static constexpr MainThreadFlags kPointersFromHereAreInterestingMask =
      POINTERS_FROM_HERE_ARE_INTERESTING;
  static constexpr MainThreadFlags kEvacuationCandidateMask =
      EVACUATION_CANDIDATE;
  static constexpr MainThreadFlags kIsInYoungGenerationMask =
      MainThreadFlags(FROM_PAGE) | MainThreadFlags(TO_PAGE);
  static constexpr MainThreadFlags kIsLargePageMask = LARGE_PAGE;
  static constexpr MainThreadFlags kInSharedHeap = IN_WRITABLE_SHARED_SPACE;
  static constexpr MainThreadFlags kSkipEvacuationSlotsRecordingMask =
      MainThreadFlags(kEvacuationCandidateMask) |
      MainThreadFlags(kIsInYoungGenerationMask);
  static constexpr MainThreadFlags kIsBlackAllocatedOrWriteableSharedMask =
      MainThreadFlags(BLACK_ALLOCATED) |
      MainThreadFlags(IN_WRITABLE_SHARED_SPACE);

#if !CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
  static constexpr MainThreadFlags kIsInReadOnlyHeapMask = READ_ONLY_HEAP;
  static constexpr MainThreadFlags kIsReadOnlyOrSharedHeapMask =
      MainThreadFlags(READ_ONLY_HEAP) |
      MainThreadFlags(IN_WRITABLE_SHARED_SPACE);
#endif  // !CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL

#if V8_ENABLE_STICKY_MARK_BITS_BOOL
  static constexpr MainThreadFlags kIsOnlyOldOrMajorGCInProgressMask =
      MainThreadFlags(STICKY_MARK_BIT_CONTAINS_ONLY_OLD) |
      MainThreadFlags(STICKY_MARK_BIT_IS_MAJOR_GC_IN_PROGRESS);
#endif  // V8_ENABLE_STICKY_MARK_BITS_BOOL

  static constexpr Address BaseAddress(Address a) {
    // LINT.IfChange
    // If this changes, we also need to update
    // - CodeStubAssembler::MemoryChunkFromAddress
    // - MacroAssembler::MemoryChunkHeaderFromObject
    // - AssemblerOpInterface::MemoryChunkFromAddress
    return a & ~kAlignmentMask;
    // clang-format off
    // LINT.ThenChange(/src/codegen/code-stub-assembler.cc, /src/codegen/ia32/macro-assembler-ia32.cc, /src/codegen/x64/macro-assembler-x64.cc, /src/compiler/turboshaft/assembler.h)
    // clang-format on
  }

  V8_INLINE static constexpr bool IsAligned(Address address) {
    return (address & kAlignmentMask) == 0;
  }

  static constexpr intptr_t GetAlignmentForAllocation() { return kAlignment; }
  // The macro and code stub assemblers need access to the alignment mask to
  // implement functionality from this class. In particular, this is used to
  // implement the header lookups and to calculate the object offsets in the
  // page.
  static constexpr intptr_t GetAlignmentMaskForAssembler() {
    return kAlignmentMask;
  }

  static constexpr uint32_t AddressToOffset(Address address) {
    return static_cast<uint32_t>(address) & kAlignmentMask;
  }

  V8_INLINE static MemoryChunk* FromAddress(Address addr) {
    return reinterpret_cast<MemoryChunk*>(BaseAddress(addr));
  }

  template <typename HeapObject>
  V8_INLINE static MemoryChunk* FromHeapObject(Tagged<HeapObject> object) {
    Address addr = object.ptr();
#if defined(V8_ENABLE_DIRECT_HANDLE) && \
    (defined(__clang__) || defined(__GNUC__))
    // Keep the unmasked HeapObject pointer `addr` live so CSE cannot drop it
    // when hoisting the derived MemoryChunk* across a GC-triggering call.
    asm volatile("" : : "r"(addr));
#endif
    return FromAddress(addr);
  }

  MemoryChunk(MainThreadFlags flags, BasePage* metadata);

  V8_INLINE Address address() const { return reinterpret_cast<Address>(this); }

  V8_INLINE BasePage* Metadata(const Isolate* isolate);
  V8_INLINE const BasePage* Metadata(const Isolate* isolate) const;

  V8_INLINE BasePage* Metadata();
  V8_INLINE const BasePage* Metadata() const;

  V8_INLINE BasePage* MetadataNoIsolateCheck();
  V8_INLINE const BasePage* MetadataNoIsolateCheck() const;

  V8_INLINE bool InWritableSharedSpace() const {
    return IsFlagSet(IN_WRITABLE_SHARED_SPACE);
  }

  V8_INLINE bool IsBlackAllocated() const { return IsFlagSet(BLACK_ALLOCATED); }

  V8_INLINE bool IsBlackAllocatedOrWritableShared() const {
    return GetFlags() & kIsBlackAllocatedOrWriteableSharedMask;
  }

  V8_INLINE bool ContainsOnlyOldObjects() const {
#if V8_ENABLE_STICKY_MARK_BITS_BOOL
    DCHECK(v8_flags.sticky_mark_bits);
    return IsFlagSet(STICKY_MARK_BIT_CONTAINS_ONLY_OLD);
#else
    UNREACHABLE();
#endif
  }

  V8_INLINE bool InYoungGeneration() const {
    UNREACHABLE_WITH_STICKY_MARK_BITS();
    constexpr uintptr_t kYoungGenerationMask = FROM_PAGE | TO_PAGE;
    return GetFlags() & kYoungGenerationMask;
  }

  // Checks whether chunk is either in young gen or shared heap.
  V8_INLINE bool IsYoungOrSharedChunk() const {
    constexpr uintptr_t kYoungOrSharedChunkMask =
        FROM_PAGE | TO_PAGE | IN_WRITABLE_SHARED_SPACE;
    return GetFlags() & kYoungOrSharedChunkMask;
  }

  // Emits a memory barrier. For TSAN builds the other thread needs to perform
  // MemoryChunk::SynchronizedLoad() to simulate the barrier.
  void InitializationMemoryFence();

  V8_INLINE bool InReadOnlySpace() const;

  V8_INLINE bool IsEvacuationCandidate() const;

  bool ShouldSkipEvacuationSlotRecording() const {
    return ((GetFlags() & kSkipEvacuationSlotsRecordingMask) != 0);
  }

  bool IsFromPage() const {
    UNREACHABLE_WITH_STICKY_MARK_BITS();
    return IsFlagSet(FROM_PAGE);
  }
  bool IsToPage() const {
    UNREACHABLE_WITH_STICKY_MARK_BITS();
    return IsFlagSet(TO_PAGE);
  }
  bool IsLargePage() const { return IsFlagSet(LARGE_PAGE); }
  bool InNewSpace() const { return InYoungGeneration() && !IsLargePage(); }
  bool InNewSpaceBelowAgeMark() const {
    return IsFlagSet(NEW_SPACE_BELOW_AGE_MARK);
  }
  bool InNewLargeObjectSpace() const {
    return InYoungGeneration() && IsLargePage();
  }
  bool IsOnlyOldOrMajorMarkingOn() const {
#if V8_ENABLE_STICKY_MARK_BITS_BOOL
    DCHECK(v8_flags.sticky_mark_bits);
    return GetFlags() & kIsOnlyOldOrMajorGCInProgressMask;
#else
    UNREACHABLE();
#endif
  }
  bool PointersToHereAreInteresting() const {
    return IsFlagSet(POINTERS_TO_HERE_ARE_INTERESTING);
  }
  bool PointersFromHereAreInteresting() const {
    return IsFlagSet(POINTERS_FROM_HERE_ARE_INTERESTING);
  }

#ifdef DEBUG
  size_t Offset(Address addr) const;
  // RememberedSetOperations take an offset to an end address that can be behind
  // the allocated memory.
  size_t OffsetMaybeOutOfRange(Address addr) const;
#else
  size_t Offset(Address addr) const { return addr - address(); }
  size_t OffsetMaybeOutOfRange(Address addr) const { return Offset(addr); }
#endif

#ifdef V8_ENABLE_SANDBOX
  static void ClearMetadataPointer(BasePage* metadata);

  // Flags are stored in the page header and are not safe to rely on for sandbox
  // checks. This alternative version will check if the page is read-only
  // without relying on the inline flag.
  bool SandboxSafeInReadOnlySpace() const;
#endif

#ifdef THREAD_SANITIZER
  void SynchronizedLoad() const;
#else
  void SynchronizedLoad() const {}
#endif

 private:
  // Keep offsets and masks private to only expose them with matching friend
  // declarations.
  static constexpr intptr_t FlagsOffset() {
    return offsetof(MemoryChunk, untrusted_main_thread_flags_);
  }

  static constexpr intptr_t kAlignment =
      (static_cast<uintptr_t>(1) << kPageSizeBits);
  static constexpr intptr_t kAlignmentMask = kAlignment - 1;

#ifdef V8_ENABLE_SANDBOX
#ifndef V8_EXTERNAL_CODE_SPACE
#error The global metadata pointer table requires a single external code space.
#endif

  static constexpr intptr_t MetadataIndexOffset() {
    return offsetof(MemoryChunk, metadata_index_);
  }

  static uint32_t MetadataTableIndex(Address chunk_address);

  V8_INLINE static IsolateGroup::BasePageTableEntry* MetadataTableAddress() {
    return IsolateGroup::current()->metadata_pointer_table();
  }

  // For MetadataTableAddress().
  friend class ExternalReference;
  friend class TestDebugHelper;

#else  // !V8_ENABLE_SANDBOX

  static constexpr intptr_t MetadataOffset() {
    return offsetof(MemoryChunk, metadata_);
  }

#endif  // !V8_ENABLE_SANDBOX

  // For MetadataIndexOffset() / MetadataOffset().
  friend class debug_helper_internal::ReadStringVisitor;

  template <bool check_isolate>
  BasePage* MetadataImpl(const Isolate* isolate);
  template <bool check_isolate>
  const BasePage* MetadataImpl(const Isolate* isolate) const;

  V8_INLINE MainThreadFlags GetFlags() const {
    return untrusted_main_thread_flags_;
  }

  V8_INLINE bool IsFlagSet(Flag flag) const {
    return untrusted_main_thread_flags_ & flag;
  }

  // Flags that are only mutable from the main thread when no concurrent
  // component (e.g. marker, sweeper, compilation, allocation) is running.
  //
  // For the purpose of the V8 sandbox these flags can generally not be trusted.
  // Only when the chunk is known to live in trusted space the flags are assumed
  // to be safe from modification.
  MainThreadFlags untrusted_main_thread_flags_;

#ifdef V8_ENABLE_SANDBOX
  uint32_t metadata_index_;
#else
  BasePage* metadata_;
#endif

  // For main_thread_flags_.
  friend class MutablePage;
  // For kMetadataPointerTableSizeMask, FlagsOffset(), MetadataIndexOffset(),
  // MetadataOffset().
  friend class CodeStubAssembler;
  friend class MacroAssembler;
  template <typename Next>
  friend class compiler::turboshaft::AssemblerOpInterface;
  // For IsFlagSet().
  friend class IsolateGroup;
  friend class BasePage;
};

DEFINE_OPERATORS_FOR_FLAGS(MemoryChunk::MainThreadFlags)

}  // namespace internal

namespace base {

// Define special hash function for chunk pointers, to be used with std data
// structures, e.g.
// std::unordered_set<MemoryChunk*, base::hash<MemoryChunk*>
// This hash function discards the trailing zero bits (chunk alignment).
// Notice that, when pointer compression is enabled, it also discards the
// cage base.
template <>
struct hash<const i::MemoryChunk*> {
  V8_INLINE size_t operator()(const i::MemoryChunk* chunk) const {
    return static_cast<v8::internal::Tagged_t>(
               reinterpret_cast<uintptr_t>(chunk)) >>
           kPageSizeBits;
  }
};

template <>
struct hash<i::MemoryChunk*> {
  V8_INLINE size_t operator()(i::MemoryChunk* chunk) const {
    return hash<const i::MemoryChunk*>()(chunk);
  }
};

}  // namespace base

}  // namespace v8

#undef UNREACHABLE_WITH_STICKY_MARK_BITS

#endif  // V8_HEAP_MEMORY_CHUNK_H_
