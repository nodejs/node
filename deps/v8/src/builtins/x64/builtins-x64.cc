// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#if V8_TARGET_ARCH_X64

#include <iterator>

#include "src/api/api-arguments.h"
#include "src/base/iterator.h"
#include "src/builtins/builtins-descriptors.h"
#include "src/builtins/builtins-inl.h"
#include "src/builtins/superspread.h"
#include "src/codegen/interface-descriptors-inl.h"
// For interpreter_entry_return_pc_offset. TODO(jkummerow): Drop.
#include "src/codegen/macro-assembler-inl.h"
#include "src/codegen/register-configuration.h"
#include "src/codegen/x64/assembler-x64.h"
#include "src/common/globals.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/execution/frame-constants.h"
#include "src/execution/frames.h"
#include "src/heap/heap-inl.h"
#include "src/logging/counters.h"
#include "src/objects/code.h"
#include "src/objects/debug-objects.h"
#include "src/objects/heap-number.h"
#include "src/objects/js-generator.h"
#include "src/objects/objects-inl.h"
#include "src/objects/smi.h"
#include "src/sandbox/trusted-pointer-tag.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/baseline/liftoff-assembler-defs.h"
#include "src/wasm/stacks.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-linkage.h"
#include "src/wasm/wasm-objects.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8 {
namespace internal {

#define __ ACCESS_MASM(masm)

void Builtins::Generate_Adaptor(MacroAssembler* masm,
                                int formal_parameter_count, Address address) {
  __ CodeEntry();

  __ LoadAddress(kJavaScriptCallExtraArg1Register,
                 ExternalReference::Create(address));
  __ TailCallBuiltin(
      Builtins::AdaptorWithBuiltinExitFrame(formal_parameter_count));
}

namespace {

constexpr int kReceiverOnStackSize = kSystemPointerSize;

enum class ArgumentsElementType {
  kRaw,    // Push arguments as they are.
  kHandle  // Dereference arguments before pushing.
};

// Emit vzeroupper when AVX is supported on the host CPU. Used at cold
// transitions from JIT code (such as deoptimization and hardware trap handler
// entry) into embedded legacy-SSE builtins without clobbering any GPR or
// lower-128-bit XMM register.
void EmitVZeroUpperIfSupported(MacroAssembler* masm) {
  static_assert(AVX < 32);
  Label skip_vzeroupper;
  __ testl(__ AsMemOperand(IsolateFieldId::kCpuFeatures), Immediate(1 << AVX));
  __ j(zero, &skip_vzeroupper, Label::kNear);
  {
    CpuFeatureScope avx_scope(masm, AVX, CpuFeatureScope::kDontCheckSupported);
    __ vzeroupper();
  }
  __ bind(&skip_vzeroupper);
}

// Pushes one padding slot if {argc} (the number of stack argument slots about
// to be pushed, e.g. JS arguments including the receiver) is odd. Must be
// called *before* the first argument is pushed so the padding lands above the
// arguments. No-op unless 16-byte stack alignment is enabled.
void PushArgumentPaddingForArgc(MacroAssembler* masm, Register argc) {
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    ASM_CODE_COMMENT_STRING(masm, "PushArgumentPaddingForArgc");
    Label no_padding;
    __ testb(argc, Immediate(1));
    __ j(zero, &no_padding, Label::kNear);
    __ PushTaggedStackPadding();
    __ bind(&no_padding);
  }
}

void Generate_PushArguments(MacroAssembler* masm, Register array, Register argc,
                            Register scratch,
                            ArgumentsElementType element_type) {
  DCHECK(!AreAliased(array, argc, scratch, kScratchRegister));
  PushArgumentPaddingForArgc(masm, argc);
  Register counter = scratch;
  Label loop, entry;
  __ leaq(counter, Operand(argc, -kJSArgcReceiverSlots));
  __ jmp(&entry);
  __ bind(&loop);
  Operand value(array, counter, times_system_pointer_size, 0);
  if (element_type == ArgumentsElementType::kHandle) {
    __ movq(kScratchRegister, value);
    value = Operand(kScratchRegister, 0);
  }
  __ Push(value);
  __ bind(&entry);
  __ decq(counter);
  __ j(greater_equal, &loop, Label::kNear);
}

void Generate_JSBuiltinsConstructStubHelper(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax: number of arguments
  //  -- rdi: constructor function
  //  -- rdx: new target
  //  -- rsi: context
  // -----------------------------------

  Label stack_overflow;
  __ StackOverflowCheck(rax, &stack_overflow, Label::kFar);

  // Enter a construct frame.
  {
    FrameScope scope(masm, StackFrame::CONSTRUCT);

    // Preserve the incoming parameters on the stack.
    __ Push(rsi);
    __ Push(rax);
    if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      // 16-byte stack alignment: the CONSTRUCT frame marker plus rsi and rax
      // is 3 slots below rbp; pad to 4 so that rsp is aligned before pushing
      // the padded arguments and calling the constructor.
      __ PushTaggedStackPadding();
    }

    // TODO(victorgomes): When the arguments adaptor is completely removed, we
    // should get the formal parameter count and copy the arguments in its
    // correct position (including any undefined), instead of delaying this to
    // InvokeFunction.

    // Set up pointer to first argument (skip receiver).
    __ leaq(rbx, Operand(rbp, StandardFrameConstants::kFixedFrameSizeAboveFp +
                                  kSystemPointerSize));
    // Copy arguments to the expression stack.
    // rbx: Pointer to start of arguments.
    // rax: Number of arguments.
    Generate_PushArguments(masm, rbx, rax, rcx, ArgumentsElementType::kRaw);
    // The receiver for the builtin/api call.
    __ PushRoot(RootIndex::kTdzHoleValue);

    // Call the function.
    // rax: number of arguments (untagged)
    // rdi: constructor function
    // rdx: new target
    __ InvokeFunction(rdi, rdx, rax, InvokeType::kCall);

    // Restore arguments count from the frame.
    __ movq(rbx, Operand(rbp, ConstructFrameConstants::kLengthOffset));

    // Leave construct frame.
  }

  // Remove caller arguments from the stack and return.
  __ DropArguments(rbx, rcx);

  __ ret(0);

  __ bind(&stack_overflow);
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ CallRuntime(Runtime::kThrowStackOverflow);
    __ int3();  // This should be unreachable.
  }
}

}  // namespace

// This code needs to be present in all continuations pushed onto the
// stack during the deoptimization process. It is part of a scheme to ensure
// that the return address immediately after the call to
// Builtin::kAdaptShadowStackForDeopt is present on the hardware shadow stack.
// Below, you'll see that this call is unconditionally jumped over. However,
// during deoptimization, the address of the call is jumped to directly
// and executed. The end result being that later, returning to that address
// after the call will be successful because the user stack and the
// shadow stack will be found to match perfectly.
void Generate_CallToAdaptShadowStackForDeopt(MacroAssembler* masm,
                                             bool add_jump) {
#ifdef V8_ENABLE_CET_SHADOW_STACK
  ASM_CODE_COMMENT(masm);
  Label post_adapt_shadow_stack;
  if (add_jump) __ jmp(&post_adapt_shadow_stack, Label::kNear);
  const auto saved_pc_offset = masm->pc_offset();
  // Emit a raw `call(Operand)` without `AssertSpAlignedForCall()` here:
  // 1. Deoptimizer::kAdaptShadowStackOffsetToSubtract (7 bytes) requires the
  //    exact byte length of the indirect call instruction.
  // 2. During CET shadow stack adaptation for deoptimization, a variable number
  //    of candidate return addresses have been pushed onto the stack.
  __ call(Operand(kRootRegister, IsolateData::BuiltinEntrySlotOffset(
                                     Builtin::kAdaptShadowStackForDeopt)));
  CHECK_EQ(Deoptimizer::kAdaptShadowStackOffsetToSubtract,
           masm->pc_offset() - saved_pc_offset);
  if (add_jump) __ bind(&post_adapt_shadow_stack);
#endif  // V8_ENABLE_CET_SHADOW_STACK
}

// The construct stub for ES5 constructor functions and ES6 class constructors.
void Builtins::Generate_JSConstructStubGeneric(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax: number of arguments (untagged)
  //  -- rdi: constructor function
  //  -- rdx: new target
  //  -- rsi: context
  //  -- sp[...]: constructor arguments
  // -----------------------------------

  FrameScope scope(masm, StackFrame::MANUAL);
  // Enter a construct frame.
  __ EnterFrame(StackFrame::CONSTRUCT);
  Label post_instantiation_deopt_entry, not_create_implicit_receiver;

  // Preserve the incoming parameters on the stack.
  __ Push(rsi);
  __ Push(rax);
  __ Push(rdi);
  __ PushRoot(RootIndex::kTheHoleValue);
  __ Push(rdx);

  // ----------- S t a t e -------------
  //  --         sp[0*kSystemPointerSize]: new target
  //  --         sp[1*kSystemPointerSize]: padding
  //  -- rdi and sp[2*kSystemPointerSize]: constructor function
  //  --         sp[3*kSystemPointerSize]: argument count
  //  --         sp[4*kSystemPointerSize]: context
  // -----------------------------------

  const TaggedRegister shared_function_info(rbx);
  __ LoadTaggedField(
      shared_function_info,
      FieldOperand(rdi, offsetof(JSFunction, shared_function_info_)));
  __ movl(rbx, FieldOperand(shared_function_info,
                            offsetof(SharedFunctionInfo, flags_)));
  __ DecodeField<SharedFunctionInfo::Flags::FunctionKindBits>(rbx);
  __ JumpIfIsInRange(
      rbx, static_cast<uint32_t>(FunctionKind::kDefaultDerivedConstructor),
      static_cast<uint32_t>(FunctionKind::kDerivedConstructor),
      &not_create_implicit_receiver, Label::kNear);

  // If not derived class constructor: Allocate the new receiver object.
  __ CallBuiltin(Builtin::kFastNewObject);
  __ jmp(&post_instantiation_deopt_entry, Label::kNear);

  // Else: use TdzHoleValue as receiver for constructor call
  __ bind(&not_create_implicit_receiver);
  __ LoadRoot(rax, RootIndex::kTdzHoleValue);

  // ----------- S t a t e -------------
  //  -- rax                          implicit receiver
  //  -- Slot 4 / sp[0*kSystemPointerSize]  new target
  //  -- Slot 3 / sp[1*kSystemPointerSize]  padding
  //  -- Slot 2 / sp[2*kSystemPointerSize]  constructor function
  //  -- Slot 1 / sp[3*kSystemPointerSize]  number of arguments
  //  -- Slot 0 / sp[4*kSystemPointerSize]  context
  // -----------------------------------
  __ bind(&post_instantiation_deopt_entry);

  // Restore new target.
  __ Pop(rdx);

  // Push the allocated receiver to the stack.
  __ Push(rax);

  // We need two copies because we may have to return the original one
  // and the calling conventions dictate that the called function pops the
  // receiver. The second copy is pushed after the arguments, we saved in r8
  // since rax needs to store the number of arguments before
  // InvokingFunction.
  __ movq(r8, rax);

  // Set up pointer to first argument (skip receiver).
  __ leaq(rbx, Operand(rbp, StandardFrameConstants::kFixedFrameSizeAboveFp +
                                kSystemPointerSize));

  // Restore constructor function and argument count.
  __ movq(rdi, Operand(rbp, ConstructFrameConstants::kConstructorOffset));
  __ movq(rax, Operand(rbp, ConstructFrameConstants::kLengthOffset));

  // Check if we have enough stack space to push all arguments.
  // Argument count in rax.
  Label stack_overflow;
  __ StackOverflowCheck(rax, &stack_overflow);

  // TODO(victorgomes): When the arguments adaptor is completely removed, we
  // should get the formal parameter count and copy the arguments in its
  // correct position (including any undefined), instead of delaying this to
  // InvokeFunction.

  // Copy arguments to the expression stack.
  // rbx: Pointer to start of arguments.
  // rax: Number of arguments.
  Generate_PushArguments(masm, rbx, rax, rcx, ArgumentsElementType::kRaw);

  // Push implicit receiver.
  __ Push(r8);

  // Call the function.
  __ InvokeFunction(rdi, rdx, rax, InvokeType::kCall);

  // If the result is an object (in the ECMA sense), we should get rid
  // of the receiver and use the result; see ECMA-262 section 13.2.2-7
  // on page 74.
  Label use_receiver, do_throw, leave_and_return, check_result;

  // If the result is undefined, we'll use the implicit receiver. Otherwise we
  // do a smi check and fall through to check if the return value is a valid
  // receiver.
  // With 16-byte stack alignment the code in between grows (padding around
  // calls and alignment checks), so these jumps may no longer be near.
  constexpr Label::Distance kResultCheckDistance =
      V8_X64_16BYTE_STACK_ALIGNMENT_BOOL ? Label::kFar : Label::kNear;
  __ JumpIfNotRoot(rax, RootIndex::kUndefinedValue, &check_result,
                   kResultCheckDistance);

  // Throw away the result of the constructor invocation and use the
  // on-stack receiver as the result.
  __ bind(&use_receiver);
  __ movq(rax, Operand(rsp, 0 * kSystemPointerSize));
  __ JumpIfRoot(rax, RootIndex::kTdzHoleValue, &do_throw, kResultCheckDistance);

  __ bind(&leave_and_return);
  // Restore the arguments count.
  __ movq(rbx, Operand(rbp, ConstructFrameConstants::kLengthOffset));
  __ LeaveFrame(StackFrame::CONSTRUCT);
  // Remove caller arguments from the stack and return.
  __ DropArguments(rbx, rcx);
  __ ret(0);

  // If the result is a smi, it is *not* an object in the ECMA sense.
  __ bind(&check_result);
  __ JumpIfSmi(rax, &use_receiver, Label::kNear);

  // Check if the type of the result is not an object in the ECMA sense.
  __ JumpIfJSAnyIsNotPrimitive(rax, rcx, &leave_and_return, Label::kNear);
  __ jmp(&use_receiver);

  __ bind(&do_throw);
  // Restore context from the frame.
  __ movq(rsi, Operand(rbp, ConstructFrameConstants::kContextOffset));
  __ CallRuntime(Runtime::kThrowConstructorReturnedNonObject);
  // We don't return here.
  __ int3();

  __ bind(&stack_overflow);
  // Restore the context from the frame.
  __ movq(rsi, Operand(rbp, ConstructFrameConstants::kContextOffset));
  __ CallRuntime(Runtime::kThrowStackOverflow);
  // This should be unreachable.
  __ int3();

  // Since the address below is returned into instead of being called directly,
  // special code to get that address on the shadow stack is necessary to avoid
  // a security exception.
  Generate_CallToAdaptShadowStackForDeopt(masm, false);
  // Deoptimizer enters here.
  masm->isolate()->heap()->SetConstructStubCreateDeoptPCOffset(
      masm->pc_offset());
  __ jmp(&post_instantiation_deopt_entry, Label::kNear);
}

void Builtins::Generate_JSBuiltinsConstructStub(MacroAssembler* masm) {
  Generate_JSBuiltinsConstructStubHelper(masm);
}

void Builtins::Generate_ConstructedNonConstructable(MacroAssembler* masm) {
  FrameScope scope(masm, StackFrame::INTERNAL);
  __ PushArgument(rdi);
  __ CallRuntime(Runtime::kThrowConstructedNonConstructable);
}

namespace {

// Called with the native C calling convention. The corresponding function
// signature is either:
//   using JSEntryFunction = GeneratedCode<Address(
//       Address root_register_value, Address new_target, Address target,
//       Address receiver, intptr_t argc, Address** argv)>;
// or
//   using JSEntryFunction = GeneratedCode<Address(
//       Address root_register_value, MicrotaskQueue* microtask_queue)>;
void Generate_JSEntryVariant(MacroAssembler* masm, StackFrame::Type type,
                             Builtin entry_trampoline) {
  Label invoke, handler_entry, exit;
  Label not_outermost_js, not_outermost_js_2;

  {
    NoRootArrayScope uninitialized_root_register(masm);

    // Set up the frame.
    //
    // Note: at this point we are entering V8-generated code from C++ and thus
    // rbp can be an arbitrary value (-fomit-frame-pointer). Since V8 still
    // needs to know where the next interesting frame is for the purpose of
    // stack walks, we instead push the stored EXIT frame fp
    // (IsolateAddressId::kCEntryFPAddress) below to a dedicated slot.
    __ RecordCfi(".cfi_startproc");
    __ pushq(rbp);
    __ movq(rbp, rsp);
    // The layout of the stack at this point is:
    // [rbp + 8]  : Return address of JSEntry back to C++ (Invoke).
    // [rbp]      : Saved rbp of the caller (Invoke).
    //
    // We lock the CFA to rbp + 16.
    // We tell GDB that the saved rbp is at cfa - 16 (which is [rbp]).
    __ RecordCfi(".cfi_def_cfa rbp, 16");
    __ RecordCfi(".cfi_offset rbp, -16");

    // Push the stack frame type.
    __ Push(Immediate(StackFrame::TypeToMarker(type)));
    // Reserve a slot for the context. It is filled after the root register has
    // been set up.
    __ AllocateStackSpace(kSystemPointerSize);
    // Save callee-saved registers (X64/X32/Win64 calling conventions).
    __ pushq(r12);
    __ pushq(r13);
    __ pushq(r14);
    __ pushq(r15);
#ifdef V8_TARGET_OS_WIN
    __ pushq(rdi);  // Only callee save in Win64 ABI, argument in AMD64 ABI.
    __ pushq(rsi);  // Only callee save in Win64 ABI, argument in AMD64 ABI.
#endif
    __ pushq(rbx);

#ifdef V8_TARGET_OS_WIN
    // On Win64 XMM6-XMM15 are callee-save.
    __ AllocateStackSpace(EntryFrameConstants::kXMMRegistersBlockSize);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 0), xmm6);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 1), xmm7);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 2), xmm8);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 3), xmm9);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 4), xmm10);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 5), xmm11);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 6), xmm12);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 7), xmm13);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 8), xmm14);
    __ movdqu(Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 9), xmm15);
    static_assert(EntryFrameConstants::kCalleeSaveXMMRegisters == 10);
    static_assert(EntryFrameConstants::kXMMRegistersBlockSize ==
                  EntryFrameConstants::kXMMRegisterSize *
                      EntryFrameConstants::kCalleeSaveXMMRegisters);
#endif

    // Initialize the root register.
    // C calling convention. The first argument is passed in kCArgRegs[0].
    __ movq(kRootRegister, kCArgRegs[0]);

#ifdef V8_COMPRESS_POINTERS
    // Initialize the pointer cage base register.
    __ LoadRootRelative(kPtrComprCageBaseRegister,
                        IsolateData::cage_base_offset());
#endif
  }

  // Save copies of the top frame descriptor on the stack.
  Operand c_entry_fp_operand = __ AsMemOperand(IsolateFieldId::kCEntryFP);

  {
    // Keep this static_assert to preserve a link between the offset constant
    // and the code location it refers to.
#ifdef V8_TARGET_OS_WIN
    static_assert(EntryFrameConstants::kNextExitFrameFPOffset ==
                  -3 * kSystemPointerSize + -7 * kSystemPointerSize -
                      EntryFrameConstants::kXMMRegistersBlockSize);
#else
    static_assert(EntryFrameConstants::kNextExitFrameFPOffset ==
                  -3 * kSystemPointerSize + -5 * kSystemPointerSize);
#endif  // V8_TARGET_OS_WIN
    __ Push(c_entry_fp_operand);

    // Clear c_entry_fp, now we've pushed its previous value to the stack.
    // If the c_entry_fp is not already zero and we don't clear it, the
    // StackFrameIteratorForProfiler will assume we are executing C++ and miss
    // the JS frames on top.
    // Do the same for the fast C call fp and pc.
    __ Move(c_entry_fp_operand, 0);

    Operand fast_c_call_fp_operand =
        __ AsMemOperand(IsolateFieldId::kFastCCallCallerFP);
    __ Push(fast_c_call_fp_operand);
    __ Move(fast_c_call_fp_operand, 0);

    Operand fast_c_call_pc_operand =
        __ AsMemOperand(IsolateFieldId::kFastCCallCallerPC);
    __ Push(fast_c_call_pc_operand);
    __ Move(fast_c_call_pc_operand, 0);
  }

  // Store the context address in the previously-reserved slot.
  Operand context_operand = __ AsMemOperand(IsolateFieldId::kContext);
  __ movq(kScratchRegister, context_operand);

  static constexpr int kOffsetToContextSlot = -2 * kSystemPointerSize;
  __ movq(Operand(rbp, kOffsetToContextSlot), kScratchRegister);

  // If this is the outermost JS call, set js_entry_sp value.
  Operand js_entry_sp_operand = __ AsMemOperand(IsolateFieldId::kJSEntrySP);
  __ movq(rax, js_entry_sp_operand);
  __ testq(rax, rax);
  __ j(not_zero, &not_outermost_js);
  __ Push(Immediate(StackFrame::OUTERMOST_JSENTRY_FRAME));
  __ movq(rax, rbp);
  __ movq(js_entry_sp_operand, rax);
  Label cont;
  __ jmp(&cont);
  __ bind(&not_outermost_js);
  __ Push(Immediate(StackFrame::INNER_JSENTRY_FRAME));
  __ bind(&cont);

  // Jump to a faked try block that does the invoke, with a faked catch
  // block that sets the exception.
  __ jmp(&invoke);
  __ BindExceptionHandler(&handler_entry);

  // Exception handlers are always invoked in sandboxed execution mode, but
  // this code runs unsandboxed, so here we need to manually ExitSandbox().
  __ ExitSandbox();

  // Store the current pc as the handler offset. It's used later to create the
  // handler table.
  masm->isolate()->builtins()->SetJSEntryHandlerOffset(handler_entry.pos());

  // Caught exception: Store result (exception) in the exception
  // field in the JSEnv and return a failure sentinel.
  __ movq(__ AsMemOperand(IsolateFieldId::kException), rax);
  __ LoadRoot(rax, RootIndex::kException);
  __ jmp(&exit);

  // Invoke: Link this frame into the handler chain.
  __ bind(&invoke);
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // 16-byte stack alignment: this is the *base case* of the alignment
    // scheme. The C++ caller guarantees (per the native ABI) that rsp was
    // 16-byte aligned before it called us, so after the return address and
    // the `pushq rbp` above, rbp is 16-byte aligned. Below rbp we have pushed
    // an odd number of slots and PushStackHandler() below adds 2 more slots.
    // Push one padding slot so that rsp is 16-byte aligned when we call the
    // entry trampoline. All V8 frames above this one rely on that.

    // Slots pushed below rbp so far: everything down to and including the
    // c_entry_fp slot (kNextExitFrameFPOffset), plus fast_c_call_fp,
    // fast_c_call_pc and the outermost/inner JSEntry marker.
    static constexpr int kSlotsBelowFp =
        -EntryFrameConstants::kNextExitFrameFPOffset / kSystemPointerSize + 3;
    static_assert(kSlotsBelowFp % 2 == 1,
                  "JSEntry expects an odd number of slots below rbp");
    if (v8_flags.debug_code) {
      ASM_CODE_COMMENT_STRING(masm, "Check JSEntry frame layout");
      // rbp must be 16-byte aligned (C++ caller honoured the native ABI).
      __ testq(rbp, Immediate(2 * kSystemPointerSize - 1));
      __ Check(zero, AbortReason::kUnexpectedStackPointer);
      // Exactly kSlotsBelowFp slots have been pushed below rbp.
      __ movq(kScratchRegister, rbp);
      __ subq(kScratchRegister, rsp);
      __ cmpq(kScratchRegister, Immediate(kSlotsBelowFp * kSystemPointerSize));
      __ Check(equal, AbortReason::kUnexpectedStackPointer);
    }
    __ PushTaggedStackPadding();
  }
  __ PushStackHandler();

  // Invoke the function by calling through JS entry trampoline builtin and
  // pop the faked function when we return.
  __ CallBuiltin(entry_trampoline);

  // Unlink this frame from the handler chain.
  __ PopStackHandler();

  __ bind(&exit);
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // Drop the alignment padding pushed before the stack handler.
    __ DropStackPadding();
  }
  // Check if the current stack frame is marked as the outermost JS frame.
  __ Pop(rbx);
  __ cmpq(rbx, Immediate(StackFrame::OUTERMOST_JSENTRY_FRAME));
  __ j(not_equal, &not_outermost_js_2);
  __ Move(js_entry_sp_operand, 0);
  __ bind(&not_outermost_js_2);

  // Restore the top frame descriptor from the stack.
  {
    __ Pop(__ AsMemOperand(IsolateFieldId::kFastCCallCallerPC));
    __ Pop(__ AsMemOperand(IsolateFieldId::kFastCCallCallerFP));
    __ Pop(c_entry_fp_operand);
  }

  // Restore callee-saved registers (X64 conventions).
#ifdef V8_TARGET_OS_WIN
  // On Win64 XMM6-XMM15 are callee-save.
  __ movdqu(xmm6, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 0));
  __ movdqu(xmm7, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 1));
  __ movdqu(xmm8, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 2));
  __ movdqu(xmm9, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 3));
  __ movdqu(xmm10, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 4));
  __ movdqu(xmm11, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 5));
  __ movdqu(xmm12, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 6));
  __ movdqu(xmm13, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 7));
  __ movdqu(xmm14, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 8));
  __ movdqu(xmm15, Operand(rsp, EntryFrameConstants::kXMMRegisterSize * 9));
  __ addq(rsp, Immediate(EntryFrameConstants::kXMMRegistersBlockSize));
#endif

  __ popq(rbx);
#ifdef V8_TARGET_OS_WIN
  // Callee save in Win64 ABI, arguments/volatile in AMD64 ABI.
  __ popq(rsi);
  __ popq(rdi);
#endif
  __ popq(r15);
  __ popq(r14);
  __ popq(r13);
  __ popq(r12);
  __ addq(rsp, Immediate(2 * kSystemPointerSize));  // remove markers

  // Restore frame pointer and return.
  __ popq(rbp);
  __ ret(0);
  __ RecordCfi(".cfi_endproc");
}

}  // namespace

void Builtins::Generate_JSEntry(MacroAssembler* masm) {
  Generate_JSEntryVariant(masm, StackFrame::ENTRY, Builtin::kJSEntryTrampoline);
}

void Builtins::Generate_JSConstructEntry(MacroAssembler* masm) {
  Generate_JSEntryVariant(masm, StackFrame::CONSTRUCT_ENTRY,
                          Builtin::kJSConstructEntryTrampoline);
}

void Builtins::Generate_JSRunMicrotasksEntry(MacroAssembler* masm) {
  Generate_JSEntryVariant(masm, StackFrame::ENTRY,
                          Builtin::kRunMicrotasksTrampoline);
}

void Builtins::Generate_JSBuiltinEntry(MacroAssembler* masm) {
  Generate_JSEntryVariant(masm, StackFrame::ENTRY,
                          Builtin::kJSBuiltinEntryTrampoline);
}

static void Generate_JSEntryTrampolineHelper(MacroAssembler* masm,
                                             bool is_construct) {
  // Expects six C++ function parameters.
  // - Address root_register_value
  // - Address new_target (tagged Object pointer)
  // - Address function (tagged JSFunction pointer)
  // - Address receiver (tagged Object pointer)
  // - intptr_t argc
  // - Address** argv (pointer to array of tagged Object pointers)
  // (see Handle::Invoke in execution.cc).

  // This builtins transitions into sandboxed execution mode.
  // TODO(350324877): here EnterSandbox doesn't need to preserve all registers.
  __ EnterSandbox();
  __ SetSandboxingModeForCurrentBuiltin(CodeSandboxingMode::kSandboxed);

  // Open a C++ scope for the FrameScope.
  {
    // Platform specific argument handling. After this, the stack contains
    // an internal frame and the pushed function and receiver, and
    // register rax and rbx holds the argument count and argument array,
    // while rdi holds the function pointer, rsi the context, and rdx the
    // new.target.

    // MSVC parameters in:
    // rcx        : root_register_value
    // rdx        : new_target
    // r8         : function
    // r9         : receiver
    // [rsp+0x20] : argc
    // [rsp+0x28] : argv
    //
    // GCC parameters in:
    // rdi : root_register_value
    // rsi : new_target
    // rdx : function
    // rcx : receiver
    // r8  : argc
    // r9  : argv

    __ movq(rdi, kCArgRegs[2]);
    __ Move(rdx, kCArgRegs[1]);
    // rdi : function
    // rdx : new_target

    // Clear the context before we push it when entering the internal frame.
    __ Move(rsi, 0);

    // Enter an internal frame.
    FrameScope scope(masm, StackFrame::INTERNAL);

    // Setup the context (we need to use the caller context from the isolate).
    Operand context_operand = __ AsMemOperand(IsolateFieldId::kContext);
    __ movq(rsi, context_operand);
#ifdef DEBUG
    __ Move(context_operand, Context::kNoContext);
#endif  // DEBUG

    // Push the function onto the stack.
    __ Push(rdi);
    if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      // 16-byte stack alignment: the INTERNAL frame header is 2 slots (see
      // MacroAssembler::EnterFrame), plus the function makes 3. Pad to 4 so
      // that rsp is aligned for the calls below (the stack overflow runtime
      // call and, after pushing the padded arguments, the Call builtin).
      __ PushTaggedStackPadding();
    }
#ifdef V8_TARGET_OS_WIN
    // Load the previous frame pointer to access C arguments on stack
    __ movq(kScratchRegister, Operand(rbp, 0));
    // Load the number of arguments and setup pointer to the arguments.
    __ movq(rax, Operand(kScratchRegister, EntryFrameConstants::kArgcOffset));
    __ movq(rbx, Operand(kScratchRegister, EntryFrameConstants::kArgvOffset));
#else   // V8_TARGET_OS_WIN
    // Load the number of arguments and setup pointer to the arguments.
    __ movq(rax, r8);
    __ movq(rbx, r9);
    __ movq(r9, kCArgRegs[3]);  // Temporarily saving the receiver.
#endif  // V8_TARGET_OS_WIN

    // Current stack contents:
    // [rsp + kSystemPointerSize]     : Internal frame
    // [rsp]                          : function
    // Current register contents:
    // rax : argc
    // rbx : argv
    // rsi : context
    // rdi : function
    // rdx : new.target
    // r9  : receiver

    // Check if we have enough stack space to push all arguments.
    // Argument count in rax.
    Label enough_stack_space, stack_overflow;
    __ StackOverflowCheck(rax, &stack_overflow, Label::kNear);
    __ jmp(&enough_stack_space, Label::kNear);

    __ bind(&stack_overflow);
    __ CallRuntime(Runtime::kThrowStackOverflow);
    // This should be unreachable.
    __ int3();

    __ bind(&enough_stack_space);

    // Copy arguments to the stack.
    // Register rbx points to array of pointers to handle locations.
    // Push the values of these handles.
    // rbx: Pointer to start of arguments.
    // rax: Number of arguments.
    Generate_PushArguments(masm, rbx, rax, rcx, ArgumentsElementType::kHandle);

    // Push the receiver.
    __ Push(r9);

    // Invoke the builtin code.
    Builtin builtin = is_construct ? Builtin::kConstruct : Builtins::Call();
    __ CallBuiltin(builtin);

    // Exit the internal frame. Notice that this also removes the empty
    // context and the function left on the stack by the code
    // invocation.
  }

  // TODO(350324877): here ExitSandbox doesn't need to preserve all registers.
  __ ExitSandbox();

  __ ret(0);
}

void Builtins::Generate_JSEntryTrampoline(MacroAssembler* masm) {
  Generate_JSEntryTrampolineHelper(masm, false);
}

void Builtins::Generate_JSConstructEntryTrampoline(MacroAssembler* masm) {
  Generate_JSEntryTrampolineHelper(masm, true);
}

void Builtins::Generate_RunMicrotasksTrampoline(MacroAssembler* masm) {
  // kCArgRegs[1]: microtask_queue
  __ movq(RunMicrotasksDescriptor::MicrotaskQueueRegister(), kCArgRegs[1]);
  __ TailCallBuiltin(Builtin::kRunMicrotasks);
}

void Builtins::Generate_JSBuiltinEntryTrampoline(MacroAssembler* masm) {
  // Expects six C++ function parameters:
  // - Address root_register_value (kCArgRegs[0])
  // - Address builtin_entry (kCArgRegs[1])
  // - Address arg0..arg3
  //
  // This builtin transitions into sandboxed execution mode.
  __ EnterSandbox();
  __ SetSandboxingModeForCurrentBuiltin(CodeSandboxingMode::kSandboxed);

  // Move C argument registers into builtin descriptor registers
  // (DefaultRegisterArray = {rax, rbx, rcx, rdx}, target = rdi) without
  // overwriting any source register before it is read.
  __ movq(rdi, kCArgRegs[1]);
  __ movq(rax, kCArgRegs[2]);
  __ movq(rbx, kCArgRegs[3]);
#ifndef V8_TARGET_OS_WIN
  __ movq(rcx, kCArgRegs[4]);
  __ movq(rdx, kCArgRegs[5]);
#endif  // V8_TARGET_OS_WIN

  {
    FrameScope scope(masm, StackFrame::INTERNAL);

    // Setup the context (use the caller context from the isolate).
    Operand context_operand = __ AsMemOperand(IsolateFieldId::kContext);
    __ movq(kContextRegister, context_operand);
#ifdef DEBUG
    __ Move(context_operand, Context::kNoContext);
#endif  // DEBUG

#ifdef V8_TARGET_OS_WIN
    // Load the previous frame pointer to access C stack arguments.
    __ movq(kScratchRegister, Operand(rbp, 0));
    __ movq(rcx,
            Operand(kScratchRegister, EntryFrameConstants::kBuiltinArg2Offset));
    __ movq(rdx,
            Operand(kScratchRegister, EntryFrameConstants::kBuiltinArg3Offset));
#endif  // V8_TARGET_OS_WIN

    // MacroAssembler::EnterFrame(StackFrame::INTERNAL) keeps the stack
    // 16-byte aligned (marker + padding = 2 slots below rbp).
    __ AssertSpAlignedForCall();
    __ call(rdi);
  }

  __ ExitSandbox();
  __ ret(0);
}

static void AssertCodeIsBaselineAllowClobber(MacroAssembler* masm,
                                             Register code, Register scratch) {
  // Verify that the code kind is baseline code via the CodeKind.
  __ movl(scratch, FieldOperand(code, Code::kFlagsOffset));
  __ DecodeField<Code::KindField>(scratch);
  __ cmpl(scratch, Immediate(static_cast<int>(CodeKind::BASELINE)));
  __ SbxCheck(equal, AbortReason::kExpectedBaselineData);
}

static void AssertCodeIsBaseline(MacroAssembler* masm, Register code,
                                 Register scratch) {
  DCHECK(!AreAliased(code, scratch));
  return AssertCodeIsBaselineAllowClobber(masm, code, scratch);
}

namespace {

// Verifies that the bytecode at |bytecode_offset| (0-based index into the
// bytecode bytes) in |bytecode_array| equals |expected_bytecode|, skipping any
// prefix scaling bytecode (matching BytecodeArrayIterator). Clobbers
// kScratchRegister.
void AssertBytecodeEqual(MacroAssembler* masm, Register bytecode_array,
                         Register bytecode_offset,
                         interpreter::Bytecode expected_bytecode) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(masm);
  DCHECK(!AreAliased(bytecode_array, bytecode_offset, kScratchRegister));
  DCHECK(!interpreter::Bytecodes::IsPrefixScalingBytecode(expected_bytecode));
  static_assert(static_cast<int>(
                    interpreter::Bytecodes::kFirstPrefixScalingBytecode) == 0);

  Label check_bytecode;
  __ movzxbq(kScratchRegister,
             Operand(bytecode_array, bytecode_offset, times_1,
                     BytecodeArray::kHeaderSize - kHeapObjectTag));
  // Skip prefix scaling bytecodes.
  __ cmpb(kScratchRegister,
          Immediate(static_cast<int>(
              interpreter::Bytecodes::kLastPrefixScalingBytecode)));
  __ j(above, &check_bytecode, Label::kNear);
  __ movzxbq(kScratchRegister,
             Operand(bytecode_array, bytecode_offset, times_1,
                     BytecodeArray::kHeaderSize - kHeapObjectTag + 1));
  __ bind(&check_bytecode);
  __ cmpb(kScratchRegister, Immediate(static_cast<int>(expected_bytecode)));
  __ Assert(equal, AbortReason::kInvalidBytecode);
}

}  // namespace

static void GetSharedFunctionInfoBytecodeOrBaseline(
    MacroAssembler* masm, Register sfi, Register bytecode, Register scratch1,
    Label* is_baseline, Label* is_unavailable) {
  ASM_CODE_COMMENT(masm);
  Label is_interpreter_data, is_bytecode_array;
#if !V8_JITLESS_BOOL
  Label is_code;
#endif

  Register data = bytecode;
  __ LoadTrustedUnknownPointerField(
      data,
      FieldOperand(sfi, offsetof(SharedFunctionInfo, trusted_function_data_)),
      scratch1,
      {
          {INTERPRETER_DATA_TYPE, &is_interpreter_data, Label::kNear},
          {BYTECODE_ARRAY_TYPE, &is_bytecode_array, Label::kNear},
#if !V8_JITLESS_BOOL
          {CODE_TYPE, &is_code, Label::kNear},
#endif
      });
  // Fallthrough means none of the types matched or the field was invalid.
  // The destination register is zeroed.
  __ jmp(is_unavailable);

#if !V8_JITLESS_BOOL
  __ bind(&is_code);
  AssertCodeIsBaseline(masm, data, scratch1);
  __ jmp(is_baseline);
#endif

  __ bind(&is_interpreter_data);
  __ LoadInterpreterDataBytecodeArray(bytecode, data);

  __ bind(&is_bytecode_array);
  // In this case, the bytecode register already contains the bytecode array.
}

// static
void Builtins::Generate_ResumeGeneratorTrampoline(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax    : the value to pass to the generator
  //  -- rdx    : the JSGeneratorObject to resume
  //  -- rsp[0] : return address
  // -----------------------------------

  // Store input value into generator object.
  __ StoreTaggedField(FieldOperand(rdx, offsetof(JSGeneratorObject, input_)),
                      rax);
  Register object = WriteBarrierDescriptor::ObjectRegister();
  __ Move(object, rdx);
  // 16-byte stack alignment: this builtin is frameless and callers call it with
  // an aligned rsp, so the single return address slot leaves rsp at 8 mod 16.
  // Pad it for the RecordWrite builtin call.
  if constexpr (ShouldPadArguments(1)) __ PushTaggedStackPadding();
  __ RecordWriteField(object, offsetof(JSGeneratorObject, input_), rax,
                      WriteBarrierDescriptor::SlotAddressRegister(),
                      SaveFPRegsMode::kIgnore);
  if constexpr (ShouldPadArguments(1)) __ DropStackPadding();
  // Check that rdx is still valid, RecordWrite might have clobbered it.
  __ AssertGeneratorObject(rdx);

  // Load suspended function and context.
  __ LoadTaggedField(rdi,
                     FieldOperand(rdx, offsetof(JSGeneratorObject, function_)));
  __ LoadTaggedField(rsi, FieldOperand(rdi, offsetof(JSFunction, context_)));

  ExternalReference debug_hook =
      ExternalReference::debug_hook_on_function_call_address(masm->isolate());
  ExternalReference debug_suspended_generator =
      ExternalReference::debug_suspended_generator_address(masm->isolate());

  // Fast path: check a single IsolateData byte covering both
  // debug_hook_on_function_call and debug_suspended_generator.
  Label check_debug_stepping, prepare_step_in_if_stepping,
      prepare_step_in_suspended_generator, stepping_prepared;
  __ cmpb(Operand(kRootRegister,
                  IsolateData::has_debug_resume_generator_check_offset()),
          Immediate(0));
  __ j(not_equal, &check_debug_stepping);
  __ bind(&stepping_prepared);

  // ----------- S t a t e -------------
  //  -- rdx    : the JSGeneratorObject to resume
  //  -- rdi    : generator function
  //  -- rsi    : generator context
  // -----------------------------------

  Register decompr_scratch1 = COMPRESS_POINTERS_BOOL ? r8 : no_reg;
  Register argc = kJavaScriptCallArgCountRegister;
  Register index = r9;
  Register return_address = r11;
  Register params_array = rbx;

  // Compute actual arguments count value as a formal parameter count including
  // receiver, loaded from the dispatch table entry.
  static_assert(kJavaScriptCallCodeStartRegister == rcx, "ABI mismatch");
  static_assert(kJavaScriptCallDispatchHandleRegister == r15, "ABI mismatch");
  __ movl(r15, FieldOperand(rdi, offsetof(JSFunction, dispatch_handle_)));
  __ LoadEntrypointAndParameterCountFromJSDispatchTable(rcx, argc, r15);

  // Up to this many formal parameters are pushed by unrolled code without a
  // StackOverflowCheck; the resumed function's prologue performs the stack
  // check.
  static constexpr int kMaxUnrolledParameters = 3;

  // Pushes stack alignment padding (if needed) and formal parameters n-1..0.
  auto push_parameters = [&](int n) {
    if (ShouldPadArguments(JSParameterCount(n))) __ PushTaggedStackPadding();
    for (int i = n - 1; i >= 0; i--) {
      __ PushTaggedField(
          FieldOperand(params_array,
                       OFFSET_OF_DATA_START(FixedArray) + i * kTaggedSize),
          decompr_scratch1);
    }
  };

  // Push formal parameters, then the receiver.
  Label push_arguments, args_pushed, stack_overflow;
  static_assert(kDontAdaptArgumentsSentinel < JSParameterCount(0));
  static_assert(JSParameterCount(0) == 1);
  __ PopReturnAddressTo(return_address);
  __ cmpl(argc, Immediate(JSParameterCount(0)));
  __ j(kGreaterThan, &push_arguments);
  __ movl(argc, Immediate(JSParameterCount(0)));
  push_parameters(0);
  __ bind(&args_pushed);
  __ PushTaggedField(FieldOperand(rdx, offsetof(JSGeneratorObject, receiver_)),
                     decompr_scratch1);
  __ PushReturnAddressFrom(return_address);

  // Underlying function needs to have bytecode available.
  if (v8_flags.debug_code) {
    Label is_baseline, is_unavailable, ok;
    Register scratch = params_array;
    __ LoadTaggedField(
        scratch,
        FieldOperand(rdi, offsetof(JSFunction, shared_function_info_)));
    GetSharedFunctionInfoBytecodeOrBaseline(masm, scratch, scratch,
                                            kScratchRegister, &is_baseline,
                                            &is_unavailable);
    __ jmp(&ok);

    __ bind(&is_unavailable);
    __ Abort(AbortReason::kMissingBytecodeArray);

    __ bind(&is_baseline);
    __ IsObjectType(scratch, CODE_TYPE, scratch);
    __ Assert(equal, AbortReason::kMissingBytecodeArray);

    __ bind(&ok);
  }

  // Resume (Ignition/TurboFan) generator object.
  {
    // We abuse new.target both to indicate that this is a resume call and to
    // pass in the generator object.  In ordinary calls, new.target is always
    // undefined because generator functions are non-constructable.
    static_assert(kJavaScriptCallCodeStartRegister == rcx, "ABI mismatch");
    // Actual arguments count and code start are already initialized above.
    __ jmp(rcx);
  }

  __ bind(&push_arguments);
  {
    Label two_or_three_params, three_params, many_params;
    __ cmpl(argc, Immediate(JSParameterCount(kMaxUnrolledParameters)));
    __ j(kGreaterThan, &many_params);

    __ LoadTaggedField(params_array,
                       FieldOperand(rdx, offsetof(JSGeneratorObject,
                                                  parameters_and_registers_)));

    static_assert(kMaxUnrolledParameters == 3);
    __ cmpl(argc, Immediate(JSParameterCount(1)));
    __ j(kGreaterThan, &two_or_three_params, Label::kNear);
    push_parameters(1);
    __ jmp(&args_pushed);

    __ bind(&two_or_three_params);
    __ cmpl(argc, Immediate(JSParameterCount(2)));
    __ j(kGreaterThan, &three_params, Label::kNear);
    push_parameters(2);
    __ jmp(&args_pushed);

    __ bind(&three_params);
    push_parameters(3);
    __ jmp(&args_pushed);

    __ bind(&many_params);
    __ StackOverflowCheck(argc, &stack_overflow, Label::kFar);
    // 16-byte stack alignment: the parameters plus the receiver are {argc}
    // slots in total, so pad them to an even number of slots.
    PushArgumentPaddingForArgc(masm, argc);
    __ LoadTaggedField(params_array,
                       FieldOperand(rdx, offsetof(JSGeneratorObject,
                                                  parameters_and_registers_)));
    // Exclude receiver.
    __ leal(index, Operand(argc, -1));
    Label loop;
    __ bind(&loop);
    __ decl(index);
    __ j(kLessThan, &args_pushed);
    __ PushTaggedField(FieldOperand(params_array, index, times_tagged_size,
                                    OFFSET_OF_DATA_START(FixedArray)),
                       decompr_scratch1);
    __ jmp(&loop);
  }

  __ bind(&check_debug_stepping);
  {
    // Flood function if we are stepping.
    Operand debug_hook_operand = masm->ExternalReferenceAsOperand(debug_hook);
    __ cmpb(debug_hook_operand, Immediate(0));
    __ j(not_equal, &prepare_step_in_if_stepping);

    // Flood function if we need to continue stepping in the suspended
    // generator.
    Operand debug_suspended_generator_operand =
        masm->ExternalReferenceAsOperand(debug_suspended_generator);
    __ cmpq(rdx, debug_suspended_generator_operand);
    __ j(equal, &prepare_step_in_suspended_generator);
    __ jmp(&stepping_prepared);
  }

  __ bind(&prepare_step_in_if_stepping);
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ Push(rdx);
    // 16-byte stack alignment: pad the single saved slot. The two runtime
    // arguments below need no padding.
    if constexpr (ShouldPadArguments(1)) __ PushTaggedStackPadding();
    __ Push(rdi);
    // Push hole as receiver since we do not use it for stepping.
    __ PushRoot(RootIndex::kTheHoleValue);
    __ CallRuntime(Runtime::kDebugOnFunctionCall);
    if constexpr (ShouldPadArguments(1)) __ DropStackPadding();
    __ Pop(rdx);
    __ LoadTaggedField(
        rdi, FieldOperand(rdx, offsetof(JSGeneratorObject, function_)));
  }
  __ jmp(&stepping_prepared);

  __ bind(&prepare_step_in_suspended_generator);
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ Push(rdx);
    // 16-byte stack alignment: pad the single saved slot.
    if constexpr (ShouldPadArguments(1)) __ PushTaggedStackPadding();
    __ CallRuntime(Runtime::kDebugPrepareStepInSuspendedGenerator);
    if constexpr (ShouldPadArguments(1)) __ DropStackPadding();
    __ Pop(rdx);
    __ LoadTaggedField(
        rdi, FieldOperand(rdx, offsetof(JSGeneratorObject, function_)));
  }
  __ jmp(&stepping_prepared);

  __ bind(&stack_overflow);
  __ PushReturnAddressFrom(return_address);
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ CallRuntime(Runtime::kThrowStackOverflow);
    __ int3();  // This should be unreachable.
  }
}

static void LeaveInterpreterFrame(MacroAssembler* masm, Register scratch1,
                                  Register scratch2) {
  ASM_CODE_COMMENT(masm);
  Register params_size = scratch1;
  // Get the size of the formal parameters (in bytes).
  __ movq(params_size,
          Operand(rbp, InterpreterFrameConstants::kBytecodeArrayFromFp));
  __ movzxwl(params_size, FieldOperand(params_size, offsetof(BytecodeArray,
                                                             parameter_size_)));

  Register actual_params_size = scratch2;
  // Compute the size of the actual parameters (in bytes).
  __ movq(actual_params_size,
          Operand(rbp, StandardFrameConstants::kArgCOffset));

  // If actual is bigger than formal, then we should use it to free up the stack
  // arguments.
  __ cmpq(params_size, actual_params_size);
  __ cmovq(kLessThan, params_size, actual_params_size);

  // Leave the frame (also dropping the register file).
  __ leave();

  // Drop receiver + arguments.
  __ DropArguments(params_size, scratch2);
}

// Tail-call |function_id| if |actual_state| == |expected_state|
// Advance the current bytecode offset. This simulates what all bytecode
// handlers do upon completion of the underlying operation. Will bail out to a
// label if the bytecode (without prefix) is a return bytecode. Will not advance
// the bytecode offset if the current bytecode is a JumpLoop, instead just
// re-executing the JumpLoop to jump to the correct bytecode.
static void AdvanceBytecodeOffsetOrReturn(MacroAssembler* masm,
                                          Register bytecode_array,
                                          Register bytecode_offset,
                                          Register bytecode, Register scratch1,
                                          Register scratch2, Label* if_return) {
  ASM_CODE_COMMENT(masm);
  Register bytecode_size_table = scratch1;

  // The bytecode offset value will be increased by one in wide and extra wide
  // cases. In the case of having a wide or extra wide JumpLoop bytecode, we
  // will restore the original bytecode. In order to simplify the code, we have
  // a backup of it.
  Register original_bytecode_offset = scratch2;
  DCHECK(!AreAliased(bytecode_array, bytecode_offset, bytecode,
                     bytecode_size_table, original_bytecode_offset));

  __ movq(original_bytecode_offset, bytecode_offset);

  __ Move(bytecode_size_table,
          ExternalReference::bytecode_size_table_address());

  // Check if the bytecode is a Wide or ExtraWide prefix bytecode.
  Label process_bytecode, extra_wide;
  static_assert(0 == static_cast<int>(interpreter::Bytecode::kWide));
  static_assert(1 == static_cast<int>(interpreter::Bytecode::kExtraWide));
  static_assert(2 == static_cast<int>(interpreter::Bytecode::kDebugBreakWide));
  static_assert(3 ==
                static_cast<int>(interpreter::Bytecode::kDebugBreakExtraWide));
  __ cmpb(bytecode, Immediate(0x3));
  __ j(above, &process_bytecode, Label::kNear);
  // The code to load the next bytecode is common to both wide and extra wide.
  // We can hoist them up here. incl has to happen before testb since it
  // modifies the ZF flag.
  __ incl(bytecode_offset);
  __ testb(bytecode, Immediate(0x1));
  __ movzxbq(bytecode, Operand(bytecode_array, bytecode_offset, times_1, 0));
  __ j(not_equal, &extra_wide, Label::kNear);

  // Update table to the wide scaled table.
  __ addq(bytecode_size_table,
          Immediate(kByteSize * interpreter::Bytecodes::kBytecodeCount));
  __ jmp(&process_bytecode, Label::kNear);

  __ bind(&extra_wide);
  // Update table to the extra wide scaled table.
  __ addq(bytecode_size_table,
          Immediate(2 * kByteSize * interpreter::Bytecodes::kBytecodeCount));

  __ bind(&process_bytecode);

// Bailout to the return label if this is a return bytecode.
#define JUMP_IF_EQUAL(NAME)                                             \
  __ cmpb(bytecode,                                                     \
          Immediate(static_cast<int>(interpreter::Bytecode::k##NAME))); \
  __ j(equal, if_return, Label::kFar);
  RETURN_BYTECODE_LIST(JUMP_IF_EQUAL)
#undef JUMP_IF_EQUAL

  // If this is a JumpLoop, re-execute it to perform the jump to the beginning
  // of the loop.
  Label end, not_jump_loop;
  __ cmpb(bytecode,
          Immediate(static_cast<int>(interpreter::Bytecode::kJumpLoop)));
  __ j(not_equal, &not_jump_loop, Label::kNear);
  // We need to restore the original bytecode_offset since we might have
  // increased it to skip the wide / extra-wide prefix bytecode.
  __ movq(bytecode_offset, original_bytecode_offset);
  __ jmp(&end, Label::kNear);

  __ bind(&not_jump_loop);
  // Otherwise, load the size of the current bytecode and advance the offset.
  __ movzxbl(kScratchRegister,
             Operand(bytecode_size_table, bytecode, times_1, 0));
  __ addl(bytecode_offset, kScratchRegister);

  __ bind(&end);
}

namespace {

void ResetSharedFunctionInfoAge(MacroAssembler* masm, Register sfi) {
  __ movw(FieldOperand(sfi, offsetof(SharedFunctionInfo, age_)), Immediate(0));
}

void ResetJSFunctionAge(MacroAssembler* masm, Register js_function) {
  const Register shared_function_info(kScratchRegister);
  __ LoadTaggedField(
      shared_function_info,
      FieldOperand(js_function, offsetof(JSFunction, shared_function_info_)));
  ResetSharedFunctionInfoAge(masm, shared_function_info);
}

void ResetFeedbackVectorOsrUrgency(MacroAssembler* masm,
                                   Register feedback_vector, Register scratch) {
  __ movb(scratch,
          FieldOperand(feedback_vector, offsetof(FeedbackVector, osr_state_)));
  __ andb(scratch, Immediate(~FeedbackVector::OsrState::OsrUrgencyBits::kMask));
  __ movb(FieldOperand(feedback_vector, offsetof(FeedbackVector, osr_state_)),
          scratch);
}

}  // namespace

// Generate code for entering a JS function with the interpreter.
// On entry to the function the receiver and arguments have been pushed on the
// stack left to right.
//
// The live registers are:
//   o rax: actual argument count
//   o rdi: the JS function object being called
//   o rdx: the incoming new target or generator object
//   o rsi: our context
//   o rbp: the caller's frame pointer
//   o rsp: stack pointer (pointing to return address)
//
// The function builds an interpreter frame. See InterpreterFrameConstants in
// frame-constants.h for its layout.
void Builtins::Generate_InterpreterEntryTrampoline(
    MacroAssembler* masm, InterpreterEntryTrampolineMode mode) {
  Register closure = rdi;

  __ AssertInSandboxedExecutionMode();

  // Get the bytecode array from the function object and load it into
  // kInterpreterBytecodeArrayRegister.
  const Register shared_function_info(r11);
  __ LoadTaggedField(
      shared_function_info,
      FieldOperand(closure, offsetof(JSFunction, shared_function_info_)));
  ResetSharedFunctionInfoAge(masm, shared_function_info);

  // The bytecode array could have been flushed from the shared function info,
  // if so, call into CompileLazy.
  Label is_baseline, compile_lazy;
  GetSharedFunctionInfoBytecodeOrBaseline(
      masm, shared_function_info, kInterpreterBytecodeArrayRegister,
      kScratchRegister, &is_baseline, &compile_lazy);

#ifdef V8_ENABLE_SANDBOX
  // Validate the parameter count. This protects against an attacker swapping
  // the bytecode (or the dispatch handle) such that the parameter count of the
  // dispatch entry doesn't match the one of the BytecodeArray.
  // TODO(saelo): instead of this validation step, it would probably be nicer
  // if we could store the BytecodeArray directly in the dispatch entry and
  // load it from there. Then we can easily guarantee that the parameter count
  // of the entry matches the parameter count of the bytecode.
  static_assert(V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE_BOOL);
  Register dispatch_handle = kJavaScriptCallDispatchHandleRegister;
  __ LoadParameterCountFromJSDispatchTable(r8, dispatch_handle);
  __ cmpw(r8, FieldOperand(kInterpreterBytecodeArrayRegister,
                           offsetof(BytecodeArray, parameter_size_)));
  __ SbxCheck(equal, AbortReason::kJSSignatureMismatch);
#endif  // V8_ENABLE_SANDBOX

  Label push_stack_frame;

  Register feedback_cell = r8;
  __ LoadFeedbackCell(feedback_cell, closure);

  Register feedback_vector = rbx;
  __ LoadFeedbackVectorFromCell(feedback_vector, feedback_cell, rcx,
                                &push_stack_frame, Label::kNear);

#ifndef V8_JITLESS

  ResetFeedbackVectorOsrUrgency(masm, feedback_vector, kScratchRegister);

  // Increment invocation count for the function.
  __ incl(FieldOperand(feedback_vector,
                       offsetof(FeedbackVector, invocation_count_)));

  // Open a frame scope to indicate that there is a frame on the stack.  The
  // MANUAL indicates that the scope shouldn't actually generate code to set up
  // the frame (that is done below).
#else
  // Note: By omitting the above code in jitless mode we also disable:
  // - kFlagsLogNextExecution: only used for logging/profiling; and
  // - kInvocationCountOffset: only used for tiering heuristics and code
  //   coverage.
#endif  // !V8_JITLESS

  __ bind(&push_stack_frame);
  FrameScope frame_scope(masm, StackFrame::MANUAL);
  __ pushq(rbp);  // Caller's frame pointer.
  __ movq(rbp, rsp);
#ifdef V8_ENABLE_SANDBOX
  // Ensure the pushed context has the cage base bits set so an uncaged Smi
  // cannot forge a StackFrame::Type marker at kContextOffset.
  __ orq(kContextRegister, kPtrComprCageBaseRegister);
#endif                                       // V8_ENABLE_SANDBOX
  __ Push(kContextRegister);                 // Callee's context.
  __ Push(kJavaScriptCallTargetRegister);    // Callee's JS function.
  __ Push(kJavaScriptCallArgCountRegister);  // Actual argument count.

  // Load initial bytecode offset.
  __ Move(kInterpreterBytecodeOffsetRegister,
          BytecodeArray::kHeaderSize - kHeapObjectTag);

  // Push bytecode array and Smi tagged bytecode offset.
  __ Push(kInterpreterBytecodeArrayRegister);
  __ SmiTag(rcx, kInterpreterBytecodeOffsetRegister);
  __ Push(rcx);

  // Push feedback vector.
  __ Push(feedback_vector);

  // Allocate the local and temporary register file on the stack.
  Label stack_overflow;
  {
    // Load frame size from the BytecodeArray object.
    __ movl(rcx, FieldOperand(kInterpreterBytecodeArrayRegister,
                              offsetof(BytecodeArray, frame_size_)));
    if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      // Round up the frame size to a multiple of 2 * kSystemPointerSize.
      __ addl(rcx, Immediate(kSystemPointerSize));
      __ andl(rcx, Immediate(~(2 * kSystemPointerSize - 1)));
    }

    __ movzxwl(r11, FieldOperand(kInterpreterBytecodeArrayRegister,
                                 offsetof(BytecodeArray, max_arguments_)));
    __ leaq(r11, Operand(rcx, r11, times_system_pointer_size, 0));

    // Do a stack check to ensure we don't go over the limit.
    __ addq(r11, __ StackLimitAsOperand(StackLimitKind::kRealStackLimit));
    __ j(carry, &stack_overflow);
    __ cmpq(rsp, r11);
    __ j(below, &stack_overflow);

    // If ok, push undefined as the initial value for all register file entries.
    Label loop_header;
    Label loop_check;
    __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);
    __ jmp(&loop_check, Label::kNear);
    __ bind(&loop_header);
    // TODO(rmcilroy): Consider doing more than one push per loop iteration.
    __ Push(kInterpreterAccumulatorRegister);
    // Continue loop if not done.
    __ bind(&loop_check);
    __ subq(rcx, Immediate(kSystemPointerSize));
    __ j(greater_equal, &loop_header, Label::kNear);
  }
  // The interpreter frame (fixed header plus register file) keeps rsp 16-byte
  // aligned (16-byte stack alignment only).
  __ AssertSpAlignedForCall();

  // If the bytecode array has a valid incoming new target or generator object
  // register, initialize it with incoming value which was passed in rdx.
  Label no_incoming_new_target_or_generator_register;
  __ movsxlq(
      rcx, FieldOperand(kInterpreterBytecodeArrayRegister,
                        offsetof(BytecodeArray,
                                 incoming_new_target_or_generator_register_)));
  __ testl(rcx, rcx);
  __ j(zero, &no_incoming_new_target_or_generator_register, Label::kNear);
  __ movq(Operand(rbp, rcx, times_system_pointer_size, 0), rdx);
  __ bind(&no_incoming_new_target_or_generator_register);

  // Reduce interrupt budget.
  Label budget_interrupt;
  Label after_budget_check;
  __ SmiUntagField(r11, FieldOperand(kInterpreterBytecodeArrayRegister,
                                     offsetof(BytecodeArray, length_)));
  __ subl(
      FieldOperand(feedback_cell, offsetof(FeedbackCell, interrupt_budget_)),
      r11);
  __ j(less, &budget_interrupt);
  __ bind(&after_budget_check);

  // Perform interrupt stack check.
  // TODO(solanes): Merge with the real stack limit check above.
  Label stack_check_interrupt, after_stack_check_interrupt;
  __ cmpq(rsp, __ StackLimitAsOperand(StackLimitKind::kInterruptStackLimit));
  __ j(below, &stack_check_interrupt);
  __ bind(&after_stack_check_interrupt);

  // The accumulator is already loaded with undefined.

  // Load the dispatch table into a register and dispatch to the bytecode
  // handler at the current bytecode offset.
  Label do_dispatch;
  __ bind(&do_dispatch);
  __ Move(
      kInterpreterDispatchTableRegister,
      ExternalReference::interpreter_dispatch_table_address(masm->isolate()));
  __ movzxbq(kScratchRegister,
             Operand(kInterpreterBytecodeArrayRegister,
                     kInterpreterBytecodeOffsetRegister, times_1, 0));
  __ movq(kJavaScriptCallCodeStartRegister,
          Operand(kInterpreterDispatchTableRegister, kScratchRegister,
                  times_system_pointer_size, 0));

  // X64 has this location as the interpreter_entry_return_offset for CET
  // shadow stack rather than after `call`. InterpreterEnterBytecode will
  // jump to this location and call kJavaScriptCallCodeStartRegister, which
  // will form the valid shadow stack.
  __ RecordComment("--- InterpreterEntryPC point ---");
  if (mode == InterpreterEntryTrampolineMode::kDefault) {
    masm->isolate()->heap()->SetInterpreterEntryReturnPCOffset(
        masm->pc_offset());
  } else {
    DCHECK_EQ(mode, InterpreterEntryTrampolineMode::kForProfiling);
    // Both versions must be the same up to this point otherwise the builtins
    // will not be interchangable.
    CHECK_EQ(
        masm->isolate()->heap()->interpreter_entry_return_pc_offset().value(),
        masm->pc_offset());
  }
  __ call(kJavaScriptCallCodeStartRegister);

  // Any returns to the entry trampoline are either due to the return bytecode
  // or the interpreter tail calling a builtin and then a dispatch.

  // Get bytecode array and bytecode offset from the stack frame.
  __ movq(kInterpreterBytecodeArrayRegister,
          Operand(rbp, InterpreterFrameConstants::kBytecodeArrayFromFp));
  __ SmiUntagUnsigned(
      kInterpreterBytecodeOffsetRegister,
      Operand(rbp, InterpreterFrameConstants::kBytecodeOffsetFromFp));

  // Either return, or advance to the next bytecode and dispatch.
  Label do_return;
  __ movzxbq(rbx, Operand(kInterpreterBytecodeArrayRegister,
                          kInterpreterBytecodeOffsetRegister, times_1, 0));
  AdvanceBytecodeOffsetOrReturn(masm, kInterpreterBytecodeArrayRegister,
                                kInterpreterBytecodeOffsetRegister, rbx, rcx,
                                r8, &do_return);
  __ jmp(&do_dispatch);

  __ bind(&do_return);
  // The return value is in rax.
  LeaveInterpreterFrame(masm, rbx, rcx);
  __ ret(0);

  __ bind(&budget_interrupt);
  // The interpreter frame (fixed header + register file) has an even number
  // of slots, so with 16-byte stack alignment the single runtime argument
  // needs a padding slot (PushArgument takes care of that).
  __ PushArgument(Operand(rbp, StandardFrameConstants::kFunctionOffset));
  __ CallRuntime(Runtime::kBytecodeBudgetInterrupt_Ignition, 1);

  // After the call, restore the bytecode array, bytecode offset and accumulator
  // registers again.
  __ movq(kInterpreterBytecodeArrayRegister,
          Operand(rbp, InterpreterFrameConstants::kBytecodeArrayFromFp));
  __ Move(kInterpreterBytecodeOffsetRegister,
          BytecodeArray::kHeaderSize - kHeapObjectTag);
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);

  __ jmp(&after_budget_check);

  __ bind(&stack_check_interrupt);
  // Modify the bytecode offset in the stack to be kFunctionEntryBytecodeOffset
  // for the call to the StackGuard.
  __ Move(Operand(rbp, InterpreterFrameConstants::kBytecodeOffsetFromFp),
          Smi::FromInt(BytecodeArray::kHeaderSize - kHeapObjectTag +
                       kFunctionEntryBytecodeOffset));
  __ CallRuntime(Runtime::kStackGuard);

  // After the call, restore the bytecode array, bytecode offset and accumulator
  // registers again. Also, restore the bytecode offset in the stack to its
  // previous value.
  __ movq(kInterpreterBytecodeArrayRegister,
          Operand(rbp, InterpreterFrameConstants::kBytecodeArrayFromFp));
  __ Move(kInterpreterBytecodeOffsetRegister,
          BytecodeArray::kHeaderSize - kHeapObjectTag);
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);

  __ SmiTag(rcx, kInterpreterBytecodeOffsetRegister);
  __ movq(Operand(rbp, InterpreterFrameConstants::kBytecodeOffsetFromFp), rcx);

  __ jmp(&after_stack_check_interrupt);

  __ bind(&compile_lazy);
  __ TailCallBuiltin(Builtin::kCompileLazy);
  __ int3();  // Should not return.

#ifndef V8_JITLESS

  __ bind(&is_baseline);
  {
    __ GenerateTailCallToReturnedCode(Runtime::kInstallBaselineCode);
  }
#endif  // !V8_JITLESS

  __ bind(&stack_overflow);
  __ CallRuntime(Runtime::kThrowStackOverflow);
  __ int3();  // Should not return.
}

static void GenerateInterpreterPushArgs(MacroAssembler* masm, Register num_args,
                                        Register start_address,
                                        Register scratch) {
  ASM_CODE_COMMENT(masm);
  // Find the argument with lowest address.
  __ movq(scratch, num_args);
  __ negq(scratch);
  __ leaq(start_address,
          Operand(start_address, scratch, times_system_pointer_size,
                  kSystemPointerSize));
  // Push the arguments.
  __ PushArray(start_address, num_args, scratch,
               MacroAssembler::PushArrayOrder::kReverse);
}

// static
void Builtins::Generate_InterpreterPushArgsThenCallImpl(
    MacroAssembler* masm, ConvertReceiverMode receiver_mode,
    InterpreterPushArgsMode mode) {
  DCHECK(mode != InterpreterPushArgsMode::kArrayFunction);
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rbx : the address of the first argument to be pushed. Subsequent
  //           arguments should be consecutive above this, in the same order as
  //           they are to be pushed onto the stack.
  //  -- rdi : the target to call (can be any Object).
  // -----------------------------------
  Label stack_overflow;

  if (mode == InterpreterPushArgsMode::kWithFinalSpread) {
    // The spread argument should not be pushed.
    __ decl(rax);
  }

  __ movl(rcx, rax);
  if (receiver_mode == ConvertReceiverMode::kNullOrUndefined) {
    __ decl(rcx);  // Exclude receiver.
  }

  // Add a stack check before pushing arguments.
  __ StackOverflowCheck(rcx, &stack_overflow);

  // Pop return address to allow tail-call after pushing arguments.
  __ PopReturnAddressTo(kScratchRegister);

  // 16-byte stack alignment: we push {rax} slots in total (the arguments and
  // the receiver, which is either copied from the register file or pushed as
  // undefined below). If that is odd, push a padding slot first so that it
  // ends up at the highest address, above the last argument.
  PushArgumentPaddingForArgc(masm, rax);

  // rbx and rdx will be modified.
  GenerateInterpreterPushArgs(masm, rcx, rbx, rdx);

  // Push "undefined" as the receiver arg if we need to.
  if (receiver_mode == ConvertReceiverMode::kNullOrUndefined) {
    __ PushRoot(RootIndex::kUndefinedValue);
  }

  if (mode == InterpreterPushArgsMode::kWithFinalSpread) {
    // Pass the spread in the register rbx.
    // rbx already points to the penultime argument, the spread
    // is below that.
    __ movq(rbx, Operand(rbx, -kSystemPointerSize));
  }

  // Call the target.
  __ PushReturnAddressFrom(kScratchRegister);  // Re-push return address.

  if (mode == InterpreterPushArgsMode::kWithFinalSpread) {
    __ TailCallBuiltin(Builtin::kCallWithSpread);
  } else {
    __ TailCallBuiltin(Builtins::Call(receiver_mode));
  }

  // Throw stack overflow exception.
  __ bind(&stack_overflow);
  {
    __ TailCallRuntime(Runtime::kThrowStackOverflow);
    // This should be unreachable.
    __ int3();
  }
}

// static
void Builtins::Generate_InterpreterPushArgsThenConstructImpl(
    MacroAssembler* masm, InterpreterPushArgsMode mode) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdx : the new target (either the same as the constructor or
  //           the JSFunction on which new was invoked initially)
  //  -- rdi : the constructor to call (can be any Object)
  //  -- rbx : the allocation site feedback if available, undefined otherwise
  //  -- rcx : the address of the first argument to be pushed. Subsequent
  //           arguments should be consecutive above this, in the same order as
  //           they are to be pushed onto the stack.
  // -----------------------------------
  Label stack_overflow;

  // Add a stack check before pushing arguments.
  __ StackOverflowCheck(rax, &stack_overflow);

  // Pop return address to allow tail-call after pushing arguments.
  __ PopReturnAddressTo(kScratchRegister);

  if (mode == InterpreterPushArgsMode::kWithFinalSpread) {
    // The spread argument should not be pushed.
    __ decl(rax);
  }

  // 16-byte stack alignment: {rax} slots (arguments + receiver slot) are
  // pushed below; pad them to an even count with a slot above the arguments.
  PushArgumentPaddingForArgc(masm, rax);

  // rcx and r8 will be modified.
  Register argc_without_receiver = r11;
  __ leaq(argc_without_receiver, Operand(rax, -kJSArgcReceiverSlots));
  GenerateInterpreterPushArgs(masm, argc_without_receiver, rcx, r8);

  // Push slot for the receiver to be constructed.
  __ Push(Immediate(0));

  if (mode == InterpreterPushArgsMode::kWithFinalSpread) {
    // Pass the spread in the register rbx.
    __ movq(rbx, Operand(rcx, -kSystemPointerSize));
    // Push return address in preparation for the tail-call.
    __ PushReturnAddressFrom(kScratchRegister);
  } else {
    __ PushReturnAddressFrom(kScratchRegister);
    __ AssertUndefinedOrAllocationSite(rbx);
  }

  if (mode == InterpreterPushArgsMode::kArrayFunction) {
    // Tail call to the array construct stub (still in the caller
    // context at this point).
    __ AssertFunction(rdi);
    // Jump to the constructor function (rax, rbx, rdx passed on).
    __ TailCallBuiltin(Builtin::kArrayConstructorImpl);
  } else if (mode == InterpreterPushArgsMode::kWithFinalSpread) {
    // Call the constructor (rax, rdx, rdi passed on).
    __ TailCallBuiltin(Builtin::kConstructWithSpread);
  } else {
    DCHECK_EQ(InterpreterPushArgsMode::kOther, mode);
    // Call the constructor (rax, rdx, rdi passed on).
    __ TailCallBuiltin(Builtin::kConstruct);
  }

  // Throw stack overflow exception.
  __ bind(&stack_overflow);
  {
    __ TailCallRuntime(Runtime::kThrowStackOverflow);
    // This should be unreachable.
    __ int3();
  }
}

// static
void Builtins::Generate_ConstructForwardAllArgsImpl(
    MacroAssembler* masm, ForwardWhichFrame which_frame) {
  // ----------- S t a t e -------------
  //  -- rdx : the new target (either the same as the constructor or
  //           the JSFunction on which new was invoked initially)
  //  -- rdi : the constructor to call (can be any Object)
  // -----------------------------------
  Label stack_overflow;

  // Load the frame pointer into rcx.
  switch (which_frame) {
    case ForwardWhichFrame::kCurrentFrame:
      __ movq(rcx, rbp);
      break;
    case ForwardWhichFrame::kParentFrame:
      __ movq(rcx, Operand(rbp, StandardFrameConstants::kCallerFPOffset));
      break;
  }

  // Load the argument count into rax.
  __ movq(rax, Operand(rcx, StandardFrameConstants::kArgCOffset));

  // Add a stack check before copying arguments.
  __ StackOverflowCheck(rax, &stack_overflow);

  // Pop return address to allow tail-call after forwarding arguments.
  __ PopReturnAddressTo(kScratchRegister);

  // Point rcx to the base of the argument list to forward, excluding the
  // receiver.
  __ addq(rcx, Immediate((StandardFrameConstants::kFixedSlotCountAboveFp + 1) *
                         kSystemPointerSize));

  // Copy the arguments on the stack. r8 is a scratch register.
  // The forwarded arguments plus the receiver slot are {rax} slots in total,
  // padded to an even number of slots (16-byte stack alignment only).
  PushArgumentPaddingForArgc(masm, rax);
  Register argc_without_receiver = r11;
  __ leaq(argc_without_receiver, Operand(rax, -kJSArgcReceiverSlots));
  __ PushArray(rcx, argc_without_receiver, r8);

  // Push slot for the receiver to be constructed.
  __ Push(Immediate(0));

  __ PushReturnAddressFrom(kScratchRegister);

  // Call the constructor (rax, rdx, rdi passed on).
  __ TailCallBuiltin(Builtin::kConstruct);

  // Throw stack overflow exception.
  __ bind(&stack_overflow);
  {
    __ TailCallRuntime(Runtime::kThrowStackOverflow);
    // This should be unreachable.
    __ int3();
  }
}

namespace {

void NewImplicitReceiver(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdx : the new target
  //  -- rdi : the constructor to call (checked to be a JSFunction)
  //
  //  Stack:
  //  -- Implicit Receiver
  //  -- [arguments without receiver]
  //  -- Implicit Receiver
  //  -- Context
  //  -- FastConstructMarker
  //  -- FramePointer
  // -----------------------------------
  Register implicit_receiver = rcx;

  // Save live registers.
  __ SmiTag(rax);
  __ Push(rax);  // Number of arguments
  __ Push(rdx);  // NewTarget
  __ Push(rdi);  // Target
  // 16-byte stack alignment: 3 saved registers, pad to 4 for the call.
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    __ PushTaggedStackPadding();
  }
  __ CallBuiltin(Builtin::kFastNewObject);
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    __ DropStackPadding();
  }
  // Save result.
  __ movq(implicit_receiver, rax);
  // Restore live registers.
  __ Pop(rdi);
  __ Pop(rdx);
  __ Pop(rax);
  __ SmiUntagUnsigned(rax);

  // Patch implicit receiver (in arguments)
  __ movq(Operand(rsp, 0 /* first argument */), implicit_receiver);
  // Patch second implicit (in construct frame)
  __ movq(Operand(rbp, FastConstructFrameConstants::kImplicitReceiverOffset),
          implicit_receiver);

  // Restore context.
  __ movq(rsi, Operand(rbp, FastConstructFrameConstants::kContextOffset));
}

}  // namespace

// static
void Builtins::Generate_InterpreterPushArgsThenFastConstructFunction(
    MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdx : the new target
  //  -- rdi : the constructor to call (checked to be a JSFunction)
  //  -- rcx : the address of the first argument to be pushed. Subsequent
  //           arguments should be consecutive above this, in the same order as
  //           they are to be pushed onto the stack.
  // -----------------------------------
  __ AssertFunction(rdi);

  // Check if target has a [[Construct]] internal method.
  Label non_constructor;
  __ LoadMap(kScratchRegister, rdi);
  __ testb(FieldOperand(kScratchRegister, offsetof(Map, bit_field_)),
           Immediate(Map::Bits1::IsConstructorBit::kMask));
  __ j(zero, &non_constructor);

  // Add a stack check before pushing arguments.
  Label stack_overflow;
  __ StackOverflowCheck(rax, &stack_overflow);

  // Enter a construct frame.
  FrameScope scope(masm, StackFrame::MANUAL);
  __ EnterFrame(StackFrame::FAST_CONSTRUCT);
  __ Push(rsi);
  // Implicit receiver stored in the construct frame.
  __ PushRoot(RootIndex::kTdzHoleValue);
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // 16-byte stack alignment: the frame holds marker, context and implicit
    // receiver (3 slots); pad it to 4.
    __ PushTaggedStackPadding();
  }

  // Push arguments + implicit receiver ({rax} slots in total), padded to an
  // even number of slots (16-byte stack alignment only).
  PushArgumentPaddingForArgc(masm, rax);
  Register argc_without_receiver = r11;
  __ leaq(argc_without_receiver, Operand(rax, -kJSArgcReceiverSlots));
  GenerateInterpreterPushArgs(masm, argc_without_receiver, rcx, r12);
  // Implicit receiver as part of the arguments (patched later if needed).
  __ PushRoot(RootIndex::kTdzHoleValue);

  // Check if it is a builtin call.
  Label builtin_call;
  const TaggedRegister shared_function_info(kScratchRegister);
  __ LoadTaggedField(
      shared_function_info,
      FieldOperand(rdi, offsetof(JSFunction, shared_function_info_)));
  __ testl(
      FieldOperand(shared_function_info, offsetof(SharedFunctionInfo, flags_)),
      Immediate(SharedFunctionInfo::Flags::ConstructAsBuiltinBit::kMask));
  __ j(not_zero, &builtin_call);

  // Check if we need to create an implicit receiver.
  Label not_create_implicit_receiver;
  __ movl(kScratchRegister, FieldOperand(shared_function_info,
                                         offsetof(SharedFunctionInfo, flags_)));
  __ DecodeField<SharedFunctionInfo::Flags::FunctionKindBits>(kScratchRegister);
  __ JumpIfIsInRange(
      kScratchRegister,
      static_cast<uint32_t>(FunctionKind::kDefaultDerivedConstructor),
      static_cast<uint32_t>(FunctionKind::kDerivedConstructor),
      &not_create_implicit_receiver, Label::kNear);
  NewImplicitReceiver(masm);
  __ bind(&not_create_implicit_receiver);

  // Call the function.
  __ InvokeFunction(rdi, rdx, rax, InvokeType::kCall);

  // ----------- S t a t e -------------
  //  -- rax     constructor result
  //
  //  Stack:
  //  -- Implicit Receiver
  //  -- Context
  //  -- FastConstructMarker
  //  -- FramePointer
  // -----------------------------------

  Label deopt_entry;
  __ bind(&deopt_entry);

  // If the result is an object (in the ECMA sense), we should get rid
  // of the receiver and use the result; see ECMA-262 section 13.2.2-7
  // on page 74.
  Label use_receiver, do_throw, leave_and_return, check_result;

  // If the result is undefined, we'll use the implicit receiver. Otherwise we
  // do a smi check and fall through to check if the return value is a valid
  // receiver.
  __ JumpIfNotRoot(rax, RootIndex::kUndefinedValue, &check_result,
                   Label::kNear);

  // Throw away the result of the constructor invocation and use the
  // on-stack receiver as the result.
  __ bind(&use_receiver);
  __ movq(rax,
          Operand(rbp, FastConstructFrameConstants::kImplicitReceiverOffset));
  __ JumpIfRoot(rax, RootIndex::kTdzHoleValue, &do_throw, Label::kNear);

  __ bind(&leave_and_return);
  __ LeaveFrame(StackFrame::FAST_CONSTRUCT);
  __ ret(0);

  // If the result is a smi, it is *not* an object in the ECMA sense.
  __ bind(&check_result);
  __ JumpIfSmi(rax, &use_receiver, Label::kNear);

  // Check if the type of the result is not an object in the ECMA sense.
  __ JumpIfJSAnyIsNotPrimitive(rax, rcx, &leave_and_return, Label::kNear);
  __ jmp(&use_receiver);

  __ bind(&do_throw);
  __ movq(rsi, Operand(rbp, ConstructFrameConstants::kContextOffset));
  __ CallRuntime(Runtime::kThrowConstructorReturnedNonObject);
  // We don't return here.
  __ int3();

  __ bind(&builtin_call);
  // TODO(victorgomes): Check the possibility to turn this into a tailcall.
  __ InvokeFunction(rdi, rdx, rax, InvokeType::kCall);
  __ LeaveFrame(StackFrame::FAST_CONSTRUCT);
  __ ret(0);

  // Called Construct on an Object that doesn't have a [[Construct]] internal
  // method.
  __ bind(&non_constructor);
  __ TailCallBuiltin(Builtin::kConstructedNonConstructable);

  // Throw stack overflow exception.
  __ bind(&stack_overflow);
  __ TailCallRuntime(Runtime::kThrowStackOverflow);
  // This should be unreachable.
  __ int3();

  Generate_CallToAdaptShadowStackForDeopt(masm, false);
  // Store offset of return address for deoptimizer.
  masm->isolate()->heap()->SetConstructStubInvokeDeoptPCOffset(
      masm->pc_offset());
  __ jmp(&deopt_entry);
}

static void Generate_InterpreterEnterBytecode(MacroAssembler* masm) {
  __ AssertInSandboxedExecutionMode();

  // Set the return address to the correct point in the interpreter entry
  // trampoline.
  Label builtin_trampoline, trampoline_loaded;
  Tagged<Smi> interpreter_entry_return_pc_offset(
      masm->isolate()->heap()->interpreter_entry_return_pc_offset());
  DCHECK_NE(interpreter_entry_return_pc_offset, Smi::zero());

  // If the SFI function_data is an InterpreterData, the function will have a
  // custom copy of the interpreter entry trampoline for profiling. If so,
  // get the custom trampoline, otherwise grab the entry address of the global
  // trampoline.
  __ movq(rbx, Operand(rbp, StandardFrameConstants::kFunctionOffset));
  const Register shared_function_info(rbx);
  __ LoadTaggedField(
      shared_function_info,
      FieldOperand(rbx, offsetof(JSFunction, shared_function_info_)));

  Label is_interpreter_data;
  __ LoadTrustedUnknownPointerField(
      rbx,
      FieldOperand(shared_function_info,
                   offsetof(SharedFunctionInfo, trusted_function_data_)),
      kScratchRegister,
      {{INTERPRETER_DATA_TYPE, &is_interpreter_data, Label::kNear}});
  __ jmp(&builtin_trampoline, Label::kNear);

  __ bind(&is_interpreter_data);
  __ LoadInterpreterDataInterpreterTrampoline(rbx, rbx);
  __ LoadCodeInstructionStart(rbx, rbx, kJSEntrypointTag);
  __ jmp(&trampoline_loaded, Label::kNear);

  __ bind(&builtin_trampoline);
  // TODO(jgruber): Replace this by a lookup in the builtin entry table.
  __ movq(rbx,
          __ ExternalReferenceAsOperand(
              ExternalReference::
                  address_of_interpreter_entry_trampoline_instruction_start(
                      masm->isolate()),
              kScratchRegister));

  __ bind(&trampoline_loaded);
  __ addq(rbx, Immediate(interpreter_entry_return_pc_offset.value()));
  __ movq(kScratchRegister, rbx);

  // Initialize dispatch table register.
  __ Move(
      kInterpreterDispatchTableRegister,
      ExternalReference::interpreter_dispatch_table_address(masm->isolate()));

  // Get the bytecode array pointer from the frame.
  __ movq(kInterpreterBytecodeArrayRegister,
          Operand(rbp, InterpreterFrameConstants::kBytecodeArrayFromFp));

  if (v8_flags.debug_code) {
    // Check function data field is actually a BytecodeArray object.
    __ AssertNotSmi(kInterpreterBytecodeArrayRegister);
    __ IsObjectType(kInterpreterBytecodeArrayRegister, BYTECODE_ARRAY_TYPE,
                    kScratchRegister);
    __ Assert(
        equal,
        AbortReason::kFunctionDataShouldBeBytecodeArrayOnInterpreterEntry);
  }

  // Get the target bytecode offset from the frame.
  __ SmiUntagUnsigned(
      kInterpreterBytecodeOffsetRegister,
      Operand(rbp, InterpreterFrameConstants::kBytecodeOffsetFromFp));

  if (v8_flags.debug_code) {
    Label okay;
    __ cmpq(kInterpreterBytecodeOffsetRegister,
            Immediate(BytecodeArray::kHeaderSize - kHeapObjectTag));
    __ j(greater_equal, &okay, Label::kNear);
    __ int3();
    __ bind(&okay);
  }

  // Dispatch to the target bytecode.
  __ movzxbq(kScratchRegister,
             Operand(kInterpreterBytecodeArrayRegister,
                     kInterpreterBytecodeOffsetRegister, times_1, 0));
  __ movq(kJavaScriptCallCodeStartRegister,
          Operand(kInterpreterDispatchTableRegister, kScratchRegister,
                  times_system_pointer_size, 0));

  // Jump to the interpreter entry, and call kJavaScriptCallCodeStartRegister.
  __ jmp(rbx, /*notrack=*/true);
}

void Builtins::Generate_InterpreterEnterAtNextBytecode(MacroAssembler* masm) {
  Generate_CallToAdaptShadowStackForDeopt(masm, true);
  masm->isolate()->heap()->SetDeoptPCOffsetAfterAdaptShadowStack(
      masm->pc_offset());

  // Get bytecode array and bytecode offset from the stack frame.
  __ movq(kInterpreterBytecodeArrayRegister,
          Operand(rbp, InterpreterFrameConstants::kBytecodeArrayFromFp));
  __ SmiUntagUnsigned(
      kInterpreterBytecodeOffsetRegister,
      Operand(rbp, InterpreterFrameConstants::kBytecodeOffsetFromFp));

  Label enter_bytecode, function_entry_bytecode;
  __ cmpq(kInterpreterBytecodeOffsetRegister,
          Immediate(BytecodeArray::kHeaderSize - kHeapObjectTag +
                    kFunctionEntryBytecodeOffset));
  __ j(equal, &function_entry_bytecode);

  // Load the current bytecode.
  __ movzxbq(rbx, Operand(kInterpreterBytecodeArrayRegister,
                          kInterpreterBytecodeOffsetRegister, times_1, 0));

  // Advance to the next bytecode.
  Label if_return;
  AdvanceBytecodeOffsetOrReturn(masm, kInterpreterBytecodeArrayRegister,
                                kInterpreterBytecodeOffsetRegister, rbx, rcx,
                                r8, &if_return);

  __ bind(&enter_bytecode);
  // Convert new bytecode offset to a Smi and save in the stackframe.
  __ SmiTag(kInterpreterBytecodeOffsetRegister);
  __ movq(Operand(rbp, InterpreterFrameConstants::kBytecodeOffsetFromFp),
          kInterpreterBytecodeOffsetRegister);

  Generate_InterpreterEnterBytecode(masm);

  __ bind(&function_entry_bytecode);
  // If the code deoptimizes during the implicit function entry stack interrupt
  // check, it will have a bailout ID of kFunctionEntryBytecodeOffset, which is
  // not a valid bytecode offset. Detect this case and advance to the first
  // actual bytecode.
  __ Move(kInterpreterBytecodeOffsetRegister,
          BytecodeArray::kHeaderSize - kHeapObjectTag);
  __ jmp(&enter_bytecode);

  // We should never take the if_return path.
  __ bind(&if_return);
  __ Abort(AbortReason::kInvalidBytecodeAdvance);
}

void Builtins::Generate_InterpreterEnterAtBytecode(MacroAssembler* masm) {
  Generate_CallToAdaptShadowStackForDeopt(masm, true);
  masm->isolate()->heap()->SetDeoptPCOffsetAfterAdaptShadowStack(
      masm->pc_offset());

  Generate_InterpreterEnterBytecode(masm);
}

// static
void Builtins::Generate_BaselineOutOfLinePrologue(MacroAssembler* masm) {
  Register feedback_cell = r8;
  Register feedback_vector = r9;
  Register return_address = r11;

#ifdef DEBUG
  for (auto reg : BaselineOutOfLinePrologueDescriptor::registers()) {
    DCHECK(!AreAliased(feedback_vector, return_address, reg));
  }
#endif

  auto descriptor =
      Builtins::CallInterfaceDescriptorFor(Builtin::kBaselineOutOfLinePrologue);
  Register closure = descriptor.GetRegisterParameter(
      BaselineOutOfLinePrologueDescriptor::kClosure);
  // Load the feedback cell and vector from the closure.
  __ LoadTaggedField(
      feedback_cell,
      FieldOperand(closure, offsetof(JSFunction, feedback_cell_)));
  __ LoadTaggedField(
      feedback_vector,
      FieldOperand(feedback_cell, offsetof(FeedbackCell, value_)));
  __ AssertFeedbackVector(feedback_vector, kScratchRegister);


  ResetFeedbackVectorOsrUrgency(masm, feedback_vector, kScratchRegister);

  // Increment invocation count for the function.
  __ incl(FieldOperand(feedback_vector,
                       offsetof(FeedbackVector, invocation_count_)));

  // Save the return address, so that we can push it to the end of the newly
  // set-up frame once we're done setting it up.
  __ PopReturnAddressTo(return_address);
  FrameScope frame_scope(masm, StackFrame::MANUAL);
  {
    ASM_CODE_COMMENT_STRING(masm, "Frame Setup");
    __ EnterFrame(StackFrame::BASELINE);

    Register callee_context = descriptor.GetRegisterParameter(
        BaselineOutOfLinePrologueDescriptor::kCalleeContext);
#ifdef V8_ENABLE_SANDBOX
    // Ensure the pushed context has the cage base bits set so an uncaged Smi
    // cannot forge a StackFrame::Type marker at kContextOffset.
    __ orq(callee_context, kPtrComprCageBaseRegister);
#endif                        // V8_ENABLE_SANDBOX
    __ Push(callee_context);  // Callee's context.
    Register callee_js_function = descriptor.GetRegisterParameter(
        BaselineOutOfLinePrologueDescriptor::kClosure);
    DCHECK_EQ(callee_js_function, kJavaScriptCallTargetRegister);
    DCHECK_EQ(callee_js_function, kJSFunctionRegister);
    ResetJSFunctionAge(masm, callee_js_function);
    __ Push(callee_js_function);  // Callee's JS function.
    __ Push(descriptor.GetRegisterParameter(
        BaselineOutOfLinePrologueDescriptor::
            kJavaScriptCallArgCount));  // Actual argument count.

    // We'll use the bytecode for both code age/OSR resetting, and pushing
    // onto the frame, so load it into a register.
    Register bytecode_array = descriptor.GetRegisterParameter(
        BaselineOutOfLinePrologueDescriptor::kInterpreterBytecodeArray);
    __ Push(bytecode_array);
    __ Push(feedback_cell);
    __ Push(feedback_vector);
  }

  Register new_target = descriptor.GetRegisterParameter(
      BaselineOutOfLinePrologueDescriptor::kJavaScriptCallNewTarget);

  Label call_stack_guard;
  Register frame_size = descriptor.GetRegisterParameter(
      BaselineOutOfLinePrologueDescriptor::kStackFrameSize);
  {
    ASM_CODE_COMMENT_STRING(masm, " Stack/interrupt check");
    // Stack check. This folds the checks for both the interrupt stack limit
    // check and the real stack limit into one by just checking for the
    // interrupt limit. The interrupt limit is either equal to the real stack
    // limit or tighter. By ensuring we have space until that limit after
    // building the frame we can quickly precheck both at once.
    //
    // TODO(v8:11429): Backport this folded check to the
    // InterpreterEntryTrampoline.
    __ Move(kScratchRegister, rsp);
    DCHECK_NE(frame_size, new_target);
    __ subq(kScratchRegister, frame_size);
    __ j(carry, &call_stack_guard);
    __ cmpq(kScratchRegister,
            __ StackLimitAsOperand(StackLimitKind::kInterruptStackLimit));
    __ j(below, &call_stack_guard);
  }

  // Reduce interrupt budget.
  Label budget_interrupt;
  {
    ASM_CODE_COMMENT_STRING(masm, "Update Interrupt Budget");
    Register bytecode_array = descriptor.GetRegisterParameter(
        BaselineOutOfLinePrologueDescriptor::kInterpreterBytecodeArray);
    __ SmiUntagField(
        kScratchRegister,
        FieldOperand(bytecode_array, offsetof(BytecodeArray, length_)));
    __ subl(
        FieldOperand(feedback_cell, offsetof(FeedbackCell, interrupt_budget_)),
        kScratchRegister);
    __ j(less, &budget_interrupt);
  }

  // Push the return address back onto the stack for return.
  __ PushReturnAddressFrom(return_address);
  // Return to caller pushed pc, without any frame teardown.
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);
  __ Ret();

  __ bind(&budget_interrupt);
  {
    ASM_CODE_COMMENT_STRING(masm, "Budget interrupt call");
    {
      // Push the baseline code return address now, as if it had been pushed by
      // the call to this builtin.
      __ PushReturnAddressFrom(return_address);
      FrameScope inner_frame_scope(masm, StackFrame::INTERNAL);
      // Save incoming new target or generator
      __ Push(new_target);
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
      __ PushDispatchHandle(kJavaScriptCallDispatchHandleRegister, rcx);
#endif
      // 16-byte stack alignment: as in the stack guard path below, pad the
      // saved slots to an even number; PushArgument pads the single runtime
      // argument. We can't eliminate the double padding when kSavedSlots is odd
      // because the callee (CEntry) will always drop one padding slot alongside
      // the single argument.
      constexpr int kSavedSlots =
          1 + (V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE_BOOL ? 1 : 0);
      if constexpr (ShouldPadArguments(kSavedSlots)) {
        __ PushTaggedStackPadding();
      }
      __ PushArgument(closure);
      __ CallRuntime(Runtime::kBytecodeBudgetInterrupt_Sparkplug, 1);
      if constexpr (ShouldPadArguments(kSavedSlots)) __ DropStackPadding();
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
      __ PopDispatchHandle(kJavaScriptCallDispatchHandleRegister, rcx);
#endif
      __ Pop(new_target);
    }

    // Return to caller pushed pc, without any frame teardown.
    __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);
    __ Ret();
  }

  __ bind(&call_stack_guard);
  {
    ASM_CODE_COMMENT_STRING(masm, "Stack/interrupt call");
    {
      // Push the baseline code return address now, as if it had been pushed by
      // the call to this builtin.
      __ PushReturnAddressFrom(return_address);
      FrameScope inner_frame_scope(masm, StackFrame::INTERNAL);
      // Save incoming new target or generator
      __ Push(new_target);
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
      __ PushDispatchHandle(kJavaScriptCallDispatchHandleRegister, rcx);
#endif
      // 16-byte stack alignment: the baseline frame header (rbp plus six
      // slots) and the re-pushed return address leave rsp at 8 mod 16 here,
      // just like on entry of a regular call, so the INTERNAL frame starts
      // aligned. Pad the saved slots to an even number; PushArgument pads the
      // single runtime argument. We can't eliminate the double padding when
      // kSavedSlots is odd because the callee (CEntry) will always drop one
      // padding slot alongside the single argument.
      constexpr int kSavedSlots =
          1 + (V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE_BOOL ? 1 : 0);
      if constexpr (ShouldPadArguments(kSavedSlots)) {
        __ PushTaggedStackPadding();
      }
      __ SmiTag(frame_size);
      __ PushArgument(frame_size);
      __ CallRuntime(Runtime::kStackGuardWithGap, 1);
      if constexpr (ShouldPadArguments(kSavedSlots)) __ DropStackPadding();
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
      __ PopDispatchHandle(kJavaScriptCallDispatchHandleRegister, rcx);
#endif
      __ Pop(new_target);
    }

    // Return to caller pushed pc, without any frame teardown.
    __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);
    __ Ret();
  }
}

// static
void Builtins::Generate_BaselineOutOfLinePrologueDeopt(MacroAssembler* masm) {
  // We're here because we got deopted during BaselineOutOfLinePrologue's stack
  // check. Undo all its frame creation and call into the interpreter instead.

  // Drop feedback vector.
  __ Pop(kScratchRegister);
  // Drop bytecode offset (was the feedback vector but got replaced during
  // deopt).
  __ Pop(kScratchRegister);
  // Drop bytecode array
  __ Pop(kScratchRegister);

  // argc.
  __ Pop(kJavaScriptCallArgCountRegister);
  // Closure.
  __ Pop(kJavaScriptCallTargetRegister);
  // Context.
  __ Pop(kContextRegister);

  // Drop frame pointer
  __ LeaveFrame(StackFrame::BASELINE);

  // Enter the interpreter.
  __ TailCallBuiltin(Builtin::kInterpreterEntryTrampoline);
}

namespace {
void Generate_ContinueToBuiltinHelper(MacroAssembler* masm,
                                      bool javascript_builtin,
                                      bool with_result) {
  Generate_CallToAdaptShadowStackForDeopt(masm, true);
  masm->isolate()->heap()->SetDeoptPCOffsetAfterAdaptShadowStack(
      masm->pc_offset());

  ASM_CODE_COMMENT(masm);
  const RegisterConfiguration* config(RegisterConfiguration::Default());
  int allocatable_register_count = config->num_allocatable_general_registers();
  // The deoptimizer pushes padding slots below the saved registers to keep the
  // frame 16-byte aligned (16-byte stack alignment only, and only when the
  // number of allocatable registers makes the frame odd). Drop them first so
  // that rsp points at the saved registers.
  const int padding_slot_count =
      BuiltinContinuationFrameConstants::PaddingSlotCount(
          allocatable_register_count);
  if (padding_slot_count > 0) {
    __ leaq(rsp, Operand(rsp, padding_slot_count * kSystemPointerSize));
  }
  if (with_result) {
    if (javascript_builtin) {
      // kScratchRegister is not included in the allocateable registers.
      __ movq(kScratchRegister, rax);
    } else {
      // Overwrite the hole inserted by the deoptimizer with the return value
      // from the LAZY deopt point.
      __ movq(
          Operand(rsp, config->num_allocatable_general_registers() *
                               kSystemPointerSize +
                           BuiltinContinuationFrameConstants::kFixedFrameSize),
          rax);
    }
  }
  for (int i = allocatable_register_count - 1; i >= 0; --i) {
    int code = config->GetAllocatableGeneralCode(i);
    __ popq(Register::from_code(code));
    if (javascript_builtin && code == kJavaScriptCallArgCountRegister.code()) {
      __ SmiUntagUnsigned(Register::from_code(code));
    }
  }
  if (with_result && javascript_builtin) {
    // Overwrite the hole inserted by the deoptimizer with the return value from
    // the LAZY deopt point. rax contains the arguments count, the return value
    // from LAZY is always the last argument.
    __ movq(Operand(rsp, rax, times_system_pointer_size,
                    BuiltinContinuationFrameConstants::kFixedFrameSize -
                        kJSArgcReceiverSlots * kSystemPointerSize),
            kScratchRegister);
  }
  __ movq(
      rbp,
      Operand(rsp, BuiltinContinuationFrameConstants::kFixedFrameSizeFromFp));
  const int offsetToPC =
      BuiltinContinuationFrameConstants::kFixedFrameSizeFromFp -
      kSystemPointerSize;
  __ popq(Operand(rsp, offsetToPC));
  __ Drop(offsetToPC / kSystemPointerSize);

  // Replace the builtin index Smi on the stack with the instruction start
  // address of the builtin from the builtins table, and then jump to this
  // address
  __ popq(kScratchRegister);
  __ movq(kScratchRegister,
          __ EntryFromBuiltinIndexAsOperand(kScratchRegister));
  __ jmp(kScratchRegister);
}
}  // namespace

void Builtins::Generate_ContinueToCodeStubBuiltin(MacroAssembler* masm) {
  Generate_ContinueToBuiltinHelper(masm, false, false);
}

void Builtins::Generate_ContinueToCodeStubBuiltinWithResult(
    MacroAssembler* masm) {
  Generate_ContinueToBuiltinHelper(masm, false, true);
}

void Builtins::Generate_ContinueToJavaScriptBuiltin(MacroAssembler* masm) {
  Generate_ContinueToBuiltinHelper(masm, true, false);
}

void Builtins::Generate_ContinueToJavaScriptBuiltinWithResult(
    MacroAssembler* masm) {
  Generate_ContinueToBuiltinHelper(masm, true, true);
}

void Builtins::Generate_NotifyDeoptimized(MacroAssembler* masm) {
  // Enter an internal frame.
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ CallRuntime(Runtime::kNotifyDeoptimized);
    // Tear down internal frame.
  }

  DCHECK_EQ(kInterpreterAccumulatorRegister.code(), rax.code());
  __ movq(rax, Operand(rsp, kPCOnStackSize));
  __ ret(AddArgumentPaddingSlots(1) *
         kSystemPointerSize);  // Remove rax and padding.
}

static void GenerateCall(MacroAssembler* masm, Register argc, Register target,
                         ConvertReceiverMode mode,
                         std::optional<RootIndex> error_string_root) {
  Register map = rcx;
  Register instance_type = rdx;

  DCHECK(!AreAliased(argc, target, map, instance_type));

  Label non_callable, class_constructor;
  __ JumpIfSmi(target, &non_callable);
  __ LoadMap(map, target);
  __ CmpInstanceTypeRange(map, instance_type, FIRST_CALLABLE_JS_FUNCTION_TYPE,
                          LAST_CALLABLE_JS_FUNCTION_TYPE);
  __ TailCallBuiltin(Builtins::CallFunction(mode), below_equal);
  __ cmpw(instance_type, Immediate(JS_BOUND_FUNCTION_TYPE));
  __ TailCallBuiltin(Builtin::kCallBoundFunction, equal);

  // Check if target has a [[Call]] internal method.
  {
    Register flags = rcx;
    DCHECK(!AreAliased(argc, target, flags));
    __ movzxbl(flags, FieldOperand(map, offsetof(Map, bit_field_)));
    map = no_reg;
    __ testl(flags, Immediate(Map::Bits1::IsCallableBit::kMask));
    __ j(zero, &non_callable, Label::kNear);
  }

  // Check if target is a proxy and call CallProxy external builtin
  __ cmpw(instance_type, Immediate(JS_PROXY_TYPE));
  __ TailCallBuiltin(Builtin::kCallProxy, equal);

  // Check if target is a wrapped function and call CallWrappedFunction external
  // builtin
  __ cmpw(instance_type, Immediate(JS_WRAPPED_FUNCTION_TYPE));
  __ TailCallBuiltin(Builtin::kCallWrappedFunction, equal);

  // ES6 section 9.2.1 [[Call]] ( thisArgument, argumentsList)
  // Check that the function is not a "classConstructor".
  __ cmpw(instance_type, Immediate(JS_CLASS_CONSTRUCTOR_TYPE));
  __ j(equal, &class_constructor);

  // 2. Call to something else, which might have a [[Call]] internal method (if
  // not we raise an exception).
  // Overwrite the original receiver with the (original) target.
  StackArgumentsAccessor args(rax);
  __ movq(args.GetReceiverOperand(), target);

  // Let the "call_as_function_delegate" take care of the rest.
  __ LoadNativeContextSlot(target, Context::CALL_AS_FUNCTION_DELEGATE_INDEX);
  __ TailCallBuiltin(
      Builtins::CallFunction(ConvertReceiverMode::kNotNullOrUndefined));

  // 3. Call to something that is not callable.
  __ bind(&non_callable);
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    if (!error_string_root.has_value()) {
      // Use the simpler error for Generate_Call
      __ PushArgument(target);
      __ CallRuntime(Runtime::kThrowCalledNonCallable);
    } else {
      // Use the more specific error for Function.prototype.call/apply
      __ LoadRoot(rdx, error_string_root.value());
      __ Push(target);
      __ Push(rdx);
      __ CallRuntime(Runtime::kThrowTargetNonFunction);
      __ Trap();
    }
  }

  // 4. The function is a "classConstructor", need to raise an exception.
  __ bind(&class_constructor);
  {
    FrameScope frame(masm, StackFrame::INTERNAL);
    __ PushArgument(target);
    __ CallRuntime(Runtime::kThrowConstructorNonCallableError);
    __ Trap();
  }
}

// static
void Builtins::Generate_FunctionPrototypeApply(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax     : argc
  //  -- rsp[0]  : return address
  //  -- rsp[1]  : receiver
  //  -- rsp[2]  : thisArg
  //  -- rsp[3]  : argArray
  // -----------------------------------

  // 1. Load receiver into rdi, argArray into rbx (if present), remove all
  // arguments from the stack (including the receiver), and push thisArg (if
  // present) instead.
  {
    Label no_arg_array, no_this_arg;
    StackArgumentsAccessor args(rax);
    __ LoadRoot(rdx, RootIndex::kUndefinedValue);
    __ movq(rbx, rdx);
    __ movq(rdi, args[0]);
    __ cmpq(rax, Immediate(JSParameterCount(0)));
    __ j(equal, &no_this_arg, Label::kNear);
    {
      __ movq(rdx, args[1]);
      __ cmpq(rax, Immediate(JSParameterCount(1)));
      __ j(equal, &no_arg_array, Label::kNear);
      __ movq(rbx, args[2]);
      __ bind(&no_arg_array);
    }
    __ bind(&no_this_arg);
    __ DropArgumentsAndPushNewReceiver(rax, rdx, rcx);
  }

  // ----------- S t a t e -------------
  //  -- rbx     : argArray
  //  -- rdi     : receiver
  //  -- rsp[0]  : return address
  //  -- rsp[8]  : thisArg
  // -----------------------------------

  // 2. We don't need to check explicitly for callable receiver here,
  // since that's the first thing the Call/CallWithArrayLike builtins
  // will do.

  // 3. Tail call with no arguments if argArray is null or undefined.
  Label no_arguments;
  __ JumpIfRoot(rbx, RootIndex::kNullValue, &no_arguments, Label::kNear);
  __ JumpIfRoot(rbx, RootIndex::kUndefinedValue, &no_arguments, Label::kNear);

  // 4a. Apply the receiver to the given argArray.
  __ TailCallBuiltin(Builtin::kCallWithArrayLike);

  // 4b. The argArray is either null or undefined, so we tail call without any
  // arguments to the receiver. Since we did not create a frame for
  // Function.prototype.apply() yet, we use a normal Call builtin here.
  __ bind(&no_arguments);
  {
    __ Move(rax, JSParameterCount(0));

    Register target = rdi;
    GenerateCall(masm, rax, target, ConvertReceiverMode::kAny,
                 RootIndex::kFunction_prototype_apply_string);
  }
}

// static
void Builtins::Generate_FunctionPrototypeCall(MacroAssembler* masm) {
  // Stack Layout:
  // rsp[0]           : Return address
  // rsp[8]           : Argument 0 (receiver: callable to call)
  // rsp[16]          : Argument 1
  //  ...
  // rsp[8 * n]       : Argument n-1
  // rsp[8 * (n + 1)] : Argument n
  // rax contains the number of arguments, n.

  // 1. Get the callable to call (passed as receiver) from the stack.
  {
    StackArgumentsAccessor args(rax);
    __ movq(rdi, args.GetReceiverOperand());
  }

  Label call;
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // The {n} stack arguments (including the receiver) are padded to an even
    // number of slots, with any padding slot above the last argument. Removing
    // the callable flips the parity of {n}, so the remaining arguments have to
    // be shifted by one slot to either add or remove the padding slot.
    Label has_this_arg, odd_argc, shifted;
    __ cmpq(rax, Immediate(JSParameterCount(0)));
    __ j(greater, &has_this_arg, Label::kNear);

    // 2a. No arguments: [callable, padding] becomes [undefined, padding] and
    // the argument count stays the same.
    __ LoadRoot(rcx, RootIndex::kUndefinedValue);
    __ movq(Operand(rsp, kSystemPointerSize), rcx);
    __ jmp(&call);

    __ bind(&has_this_arg);
    __ testb(rax, Immediate(1));
    __ j(not_zero, &odd_argc, Label::kNear);

    // 2b. Even n (no padding slot): n - 1 is odd, so the argument area keeps
    // its n slots. Move the n - 1 remaining arguments down by one slot
    // (overwriting the callable) and turn the topmost slot into padding.
    {
      Label loop;
      __ Move(rcx, 1);
      __ bind(&loop);
      __ movq(rdx,
              Operand(rsp, rcx, times_system_pointer_size, kSystemPointerSize));
      __ movq(Operand(rsp, rcx, times_system_pointer_size, 0), rdx);
      __ incq(rcx);
      __ cmpq(rcx, rax);
      __ j(less, &loop, Label::kNear);
      __ movq(Operand(rsp, rax, times_system_pointer_size, 0), Immediate(0));
      __ jmp(&shifted);
    }

    // 2c. Odd n (one padding slot): n - 1 is even, so the argument area
    // shrinks by two slots (the callable and the padding). Move the n - 1
    // remaining arguments up by one slot (the last one overwrites the
    // padding), then drop two slots below them.
    __ bind(&odd_argc);
    {
      Label loop;
      __ movq(rcx, rax);
      __ bind(&loop);
      __ movq(rdx, Operand(rsp, rcx, times_system_pointer_size, 0));
      __ movq(Operand(rsp, rcx, times_system_pointer_size, kSystemPointerSize),
              rdx);
      __ decq(rcx);
      __ cmpq(rcx, Immediate(2));
      __ j(greater_equal, &loop, Label::kNear);
      __ PopReturnAddressTo(rbx);
      __ Drop(2);
      __ PushReturnAddressFrom(rbx);
    }
    __ bind(&shifted);
  } else {
    // 2. Save the return address and drop the callable.
    __ PopReturnAddressTo(rbx);
    __ Pop(kScratchRegister);

    // 3. Make sure we have at least one argument.
    {
      Label done;
      __ cmpq(rax, Immediate(JSParameterCount(0)));
      __ j(greater, &done, Label::kNear);
      __ PushRoot(RootIndex::kUndefinedValue);
      __ incq(rax);
      __ bind(&done);
    }

    // 4. Push back the return address one slot down on the stack (overwriting
    // the original callable), making the original first argument the new
    // receiver.
    __ PushReturnAddressFrom(rbx);
  }
  __ decq(rax);  // One fewer argument (first argument is new receiver).
  __ bind(&call);

  // 5. Call the callable.
  // Since we did not create a frame for Function.prototype.call() yet,
  // we use a normal Call builtin here.

  Register target = rdi;
  GenerateCall(masm, rax, target, ConvertReceiverMode::kAny,
               RootIndex::kFunction_prototype_call_string);
}

void Builtins::Generate_ReflectApply(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax     : argc
  //  -- rsp[0]  : return address
  //  -- rsp[8]  : receiver
  //  -- rsp[16] : target         (if argc >= 1)
  //  -- rsp[24] : thisArgument   (if argc >= 2)
  //  -- rsp[32] : argumentsList  (if argc == 3)
  // -----------------------------------

  // 1. Load target into rdi (if present), argumentsList into rbx (if present),
  // remove all arguments from the stack (including the receiver), and push
  // thisArgument (if present) instead.
  {
    Label done;
    StackArgumentsAccessor args(rax);
    __ LoadRoot(rdi, RootIndex::kUndefinedValue);
    __ movq(rdx, rdi);
    __ movq(rbx, rdi);
    __ cmpq(rax, Immediate(JSParameterCount(1)));
    __ j(below, &done, Label::kNear);
    __ movq(rdi, args[1]);  // target
    __ j(equal, &done, Label::kNear);
    __ movq(rdx, args[2]);  // thisArgument
    __ cmpq(rax, Immediate(JSParameterCount(3)));
    __ j(below, &done, Label::kNear);
    __ movq(rbx, args[3]);  // argumentsList
    __ bind(&done);
    __ DropArgumentsAndPushNewReceiver(rax, rdx, rcx);
  }

  // ----------- S t a t e -------------
  //  -- rbx     : argumentsList
  //  -- rdi     : target
  //  -- rsp[0]  : return address
  //  -- rsp[8]  : thisArgument
  // -----------------------------------

  // 2. We don't need to check explicitly for callable target here,
  // since that's the first thing the Call/CallWithArrayLike builtins
  // will do.

  // 3. Apply the target to the given argumentsList.
  __ TailCallBuiltin(Builtin::kCallWithArrayLike);
}

void Builtins::Generate_ReflectConstruct(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax     : argc
  //  -- rsp[0]  : return address
  //  -- rsp[8]  : receiver
  //  -- rsp[16] : target
  //  -- rsp[24] : argumentsList
  //  -- rsp[32] : new.target (optional)
  // -----------------------------------

  // 1. Load target into rdi (if present), argumentsList into rbx (if present),
  // new.target into rdx (if present, otherwise use target), remove all
  // arguments from the stack (including the receiver), and push thisArgument
  // (if present) instead.
  {
    Label done;
    StackArgumentsAccessor args(rax);
    __ LoadRoot(rdi, RootIndex::kUndefinedValue);
    __ movq(rdx, rdi);
    __ movq(rbx, rdi);
    __ cmpq(rax, Immediate(JSParameterCount(1)));
    __ j(below, &done, Label::kNear);
    __ movq(rdi, args[1]);                     // target
    __ movq(rdx, rdi);                         // new.target defaults to target
    __ j(equal, &done, Label::kNear);
    __ movq(rbx, args[2]);  // argumentsList
    __ cmpq(rax, Immediate(JSParameterCount(3)));
    __ j(below, &done, Label::kNear);
    __ movq(rdx, args[3]);  // new.target
    __ bind(&done);
    __ DropArgumentsAndPushNewReceiver(
        rax, masm->RootAsOperand(RootIndex::kUndefinedValue), rcx);
  }

  // ----------- S t a t e -------------
  //  -- rbx     : argumentsList
  //  -- rdx     : new.target
  //  -- rdi     : target
  //  -- rsp[0]  : return address
  //  -- rsp[8]  : receiver (undefined)
  // -----------------------------------

  // 2. We don't need to check explicitly for constructor target here,
  // since that's the first thing the Construct/ConstructWithArrayLike
  // builtins will do.

  // 3. We don't need to check explicitly for constructor new.target here,
  // since that's the second thing the Construct/ConstructWithArrayLike
  // builtins will do.

  // 4. Construct the target with the given new.target and argumentsList.
  __ TailCallBuiltin(Builtin::kConstructWithArrayLike);
}

namespace {

// Allocate new stack space for |count| arguments and shift all existing
// arguments already on the stack. |pointer_to_new_space_out| points to the
// first free slot on the stack to copy additional arguments to and
// |argc_in_out| is updated to include |count|.
void Generate_AllocateSpaceAndShiftExistingArguments(
    MacroAssembler* masm, Register count, Register argc_in_out,
    Register pointer_to_new_space_out, Register scratch1, Register scratch2) {
  DCHECK(!AreAliased(count, argc_in_out, pointer_to_new_space_out, scratch1,
                     scratch2, kScratchRegister));
  // Use pointer_to_new_space_out as scratch until we set it to the correct
  // value at the end.
  Register old_rsp = pointer_to_new_space_out;
  Register new_space = kScratchRegister;
  __ movq(old_rsp, rsp);

  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // The existing {argc} arguments occupy RoundUp(argc, 2) slots and the
    // callee will drop RoundUp(argc + count, 2) slots, so only grow the stack
    // by the difference. If {argc} is odd, the first new argument reuses the
    // existing padding slot.
    __ leaq(new_space, Operand(argc_in_out, count, times_1, 1));
    __ andq(new_space, Immediate(~1));
    __ leaq(scratch1, Operand(argc_in_out, 1));
    __ andq(scratch1, Immediate(~1));
    __ subq(new_space, scratch1);
    __ shlq(new_space, Immediate(kSystemPointerSizeLog2));
  } else {
    __ leaq(new_space, Operand(count, times_system_pointer_size, 0));
  }
  __ AllocateStackSpace(new_space);

  Register copy_count = argc_in_out;
  Register current = scratch2;
  Register value = kScratchRegister;

  Label loop, entry;
  __ Move(current, 0);
  __ jmp(&entry);
  __ bind(&loop);
  __ movq(value, Operand(old_rsp, current, times_system_pointer_size, 0));
  __ movq(Operand(rsp, current, times_system_pointer_size, 0), value);
  __ incq(current);
  __ bind(&entry);
  __ cmpq(current, copy_count);
  __ j(less_equal, &loop, Label::kNear);

  // Point to the next free slot above the shifted arguments (copy_count + 1
  // slot for the return address).
  __ leaq(
      pointer_to_new_space_out,
      Operand(rsp, copy_count, times_system_pointer_size, kSystemPointerSize));
  // We use addl instead of addq here because we can omit REX.W, saving 1 byte.
  // We are especially constrained here because we are close to reaching the
  // limit for a near jump to the stackoverflow label, so every byte counts.
  __ addl(argc_in_out, count);  // Update total number of arguments.

  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // If the new argument count is odd, the slot above the last (new) argument
    // is the padding slot. It may hold a stale copy of a shifted argument, so
    // make sure it holds a valid tagged value.
    Label no_padding;
    __ testb(argc_in_out, Immediate(1));
    __ j(zero, &no_padding, Label::kNear);
    __ movq(Operand(rsp, argc_in_out, times_system_pointer_size,
                    kSystemPointerSize),
            Immediate(0));
    __ bind(&no_padding);
  }
}

}  // namespace

// static
// TODO(v8:11615): Observe Code::kMaxArguments in CallOrConstructVarargs
void Builtins::Generate_CallOrConstructVarargs(MacroAssembler* masm,
                                               Builtin target_builtin) {
  // ----------- S t a t e -------------
  //  -- rdi    : target
  //  -- rax    : number of parameters on the stack
  //  -- rbx    : arguments list (a FixedArray)
  //  -- rcx    : len (number of elements to push from args)
  //  -- rdx    : new.target (for [[Construct]])
  //  -- rsp[0] : return address
  // -----------------------------------

  if (v8_flags.debug_code) {
    // Allow rbx to be a FixedArray, or a FixedDoubleArray if rcx == 0.
    Label ok, fail;
    __ AssertNotSmi(rbx);
    Register map = r9;
    __ LoadMap(map, rbx);
    __ CmpInstanceType(map, FIXED_ARRAY_TYPE);
    __ j(equal, &ok);
    __ CmpInstanceType(map, FIXED_DOUBLE_ARRAY_TYPE);
    __ j(not_equal, &fail);
    __ Cmp(rcx, 0);
    __ j(equal, &ok);
    // Fall through.
    __ bind(&fail);
    __ Abort(AbortReason::kOperandIsNotAFixedArray);

    __ bind(&ok);
  }

  Label stack_overflow;
  // With 16-byte stack alignment the code in between grows, so the jump may
  // no longer be near.
  __ StackOverflowCheck(rcx, &stack_overflow,
                        (DEBUG_BOOL || V8_X64_16BYTE_STACK_ALIGNMENT_BOOL)
                            ? Label::kFar
                            : Label::kNear);

  // Push additional arguments onto the stack.
  // Move the arguments already in the stack,
  // including the receiver and the return address.
  // rcx: Number of arguments to make room for.
  // rax: Number of arguments already on the stack.
  // r8: Points to first free slot on the stack after arguments were shifted.
  Generate_AllocateSpaceAndShiftExistingArguments(masm, rcx, rax, r8, r9, r12);
  // Copy the additional arguments onto the stack.
  {
    Register value = r12;
    Register src = rbx, dest = r8, num = rcx, current = r9;
    __ Move(current, 0);
    Label done, push, loop;
    __ bind(&loop);
    __ cmpl(current, num);
    __ j(equal, &done, Label::kNear);
    // Turn the hole into undefined as we go.
    __ LoadTaggedField(value, FieldOperand(src, current, times_tagged_size,
                                           OFFSET_OF_DATA_START(FixedArray)));
    __ CompareRoot(value, RootIndex::kTheHoleValue);
    __ j(not_equal, &push, Label::kNear);
    __ LoadRoot(value, RootIndex::kUndefinedValue);
    __ bind(&push);
    __ movq(Operand(dest, current, times_system_pointer_size, 0), value);
    __ incl(current);
    __ jmp(&loop);
    __ bind(&done);
  }

  // Tail-call to the actual Call or Construct builtin.
  __ TailCallBuiltin(target_builtin);

  __ bind(&stack_overflow);
  // Rewrite the stack frame to capture target, arguments list and length
  // Pop return address
  __ Pop(kScratchRegister);
  constexpr int kPadding = V8_X64_16BYTE_STACK_ALIGNMENT_BOOL ? 1 : 0;
  // - receiver already on the stack.
  static_assert(SuperSpreadArgs::kReceiverOffsetFromEnd == 4 + kPadding);
  // - target
  static_assert(SuperSpreadArgs::kTargetOffsetFromEnd == 3 + kPadding);
  __ Push(rdi);
  // - arguments list
  static_assert(SuperSpreadArgs::kArglistOffsetFromEnd == 2 + kPadding);
  __ Push(rbx);
  if constexpr (kPadding > 0) {
    // - padding
    __ Push(Immediate(0));
  }
  // - len of arguments list
  static_assert(SuperSpreadArgs::kArglistLengthOffsetFromEnd == 1);
  __ SmiTag(rcx);
  __ Push(rcx);
  // - return address
  __ Push(kScratchRegister);
  // - adjust arg count
  __ addq(rax, Immediate(SuperSpreadArgs::kNumExtraArgs - 1));
  __ TailCallRuntime(Runtime::kVarargStackOverflow);
}

// static
void Builtins::Generate_CallOrConstructForwardVarargs(MacroAssembler* masm,
                                                      CallOrConstructMode mode,
                                                      Builtin target_builtin) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdx : the new target (for [[Construct]] calls)
  //  -- rdi : the target to call (can be any Object)
  //  -- rcx : start index (to support rest parameters)
  // -----------------------------------

  // Check if new.target has a [[Construct]] internal method.
  if (mode == CallOrConstructMode::kConstruct) {
    Label new_target_constructor, new_target_not_constructor;
    __ JumpIfSmi(rdx, &new_target_not_constructor, Label::kNear);
    __ LoadMap(rbx, rdx);
    __ testb(FieldOperand(rbx, offsetof(Map, bit_field_)),
             Immediate(Map::Bits1::IsConstructorBit::kMask));
    __ j(not_zero, &new_target_constructor, Label::kNear);
    __ bind(&new_target_not_constructor);
    {
      FrameScope scope(masm, StackFrame::MANUAL);
      __ EnterFrame(StackFrame::INTERNAL);
      __ PushArgument(rdx);
      __ CallRuntime(Runtime::kThrowNotConstructor);
    }
    __ bind(&new_target_constructor);
  }

  Label stack_done, stack_overflow;
  __ movq(r8, Operand(rbp, StandardFrameConstants::kArgCOffset));
  __ decq(r8);  // Exclude receiver.
  __ subl(r8, rcx);
  __ j(less_equal, &stack_done);
  {
    // ----------- S t a t e -------------
    //  -- rax : the number of arguments already in the stack
    //  -- rbp : point to the caller stack frame
    //  -- rcx : start index (to support rest parameters)
    //  -- rdx : the new target (for [[Construct]] calls)
    //  -- rdi : the target to call (can be any Object)
    //  -- r8  : number of arguments to copy, i.e. arguments count - start index
    // -----------------------------------

    // Check for stack overflow.
    // With 16-byte stack alignment the code in between grows, so the jump may
    // no longer be near.
    __ StackOverflowCheck(
        r8, &stack_overflow,
        V8_X64_16BYTE_STACK_ALIGNMENT_BOOL ? Label::kFar : Label::kNear);

    // Forward the arguments from the caller frame.
    // Move the arguments already in the stack,
    // including the receiver and the return address.
    // r8: Number of arguments to make room for.
    // rax: Number of arguments already on the stack.
    // r9: Points to first free slot on the stack after arguments were shifted.
    Generate_AllocateSpaceAndShiftExistingArguments(masm, r8, rax, r9, r12,
                                                    r15);

    // Point to the first argument to copy (skipping receiver).
    __ leaq(rcx, Operand(rcx, times_system_pointer_size,
                         CommonFrameConstants::kFixedFrameSizeAboveFp +
                             kSystemPointerSize));
    __ addq(rcx, rbp);

    // Copy the additional caller arguments onto the stack.
    // TODO(victorgomes): Consider using forward order as potentially more cache
    // friendly.
    {
      Register src = rcx, dest = r9, num = r8;
      Label loop;
      __ bind(&loop);
      __ decq(num);
      __ movq(kScratchRegister,
              Operand(src, num, times_system_pointer_size, 0));
      __ movq(Operand(dest, num, times_system_pointer_size, 0),
              kScratchRegister);
      __ j(not_zero, &loop);
    }
  }
  __ bind(&stack_done);
  // Tail-call to the actual Call or Construct builtin.
  __ TailCallBuiltin(target_builtin);

  __ bind(&stack_overflow);
  __ TailCallRuntime(Runtime::kThrowStackOverflow);
}

// static
void Builtins::Generate_CallFunction(MacroAssembler* masm,
                                     ConvertReceiverMode mode) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdi : the function to call (checked to be a JSFunction)
  // -----------------------------------

  StackArgumentsAccessor args(rax);
  __ AssertCallableFunction(rdi);
  // The extra padding code (16-byte stack alignment) in the ToObject call
  // below can push some jump targets out of near-jump range.
  constexpr Label::Distance kConvertJumpDistance =
      (DEBUG_BOOL || V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) ? Label::kFar
                                                         : Label::kNear;

  // Enter the context of the function; ToObject has to run in the function
  // context, and we also need to take the global proxy from the function
  // context in case of conversion.
  __ LoadTaggedField(rsi, FieldOperand(rdi, offsetof(JSFunction, context_)));
  Label done_convert;
  if (mode != ConvertReceiverMode::kNullOrUndefined) {
    // JSReceivers never need conversion, so only look at the callee's
    // language mode for primitive receivers.
    Label receiver_is_primitive;
    __ movq(rcx, args.GetReceiverOperand());
    __ JumpIfSmi(rcx, &receiver_is_primitive, kConvertJumpDistance);
    __ JumpIfJSAnyIsNotPrimitive(rcx, rbx, &done_convert);
    __ bind(&receiver_is_primitive);
  }
  // We need to convert the receiver for non-native sloppy mode functions.
  __ LoadTaggedField(
      rdx, FieldOperand(rdi, offsetof(JSFunction, shared_function_info_)));
  __ testl(FieldOperand(rdx, offsetof(SharedFunctionInfo, flags_)),
           Immediate(SharedFunctionInfo::Flags::IsNativeBit::kMask |
                     SharedFunctionInfo::Flags::IsStrictBit::kMask));
  __ j(not_zero, &done_convert);
  {
    // ----------- S t a t e -------------
    //  -- rax : the number of arguments
    //  -- rcx : the receiver (a primitive, unless mode is kNullOrUndefined).
    //  -- rdi : the function to call (checked to be a JSFunction)
    //  -- rsi : the function context.
    // -----------------------------------

    if (mode == ConvertReceiverMode::kNullOrUndefined) {
      // Patch receiver to global proxy.
      __ LoadGlobalProxy(rcx);
    } else {
      Label convert_to_object, convert_receiver;
      if (mode != ConvertReceiverMode::kNotNullOrUndefined) {
        Label convert_global_proxy;
        __ JumpIfRoot(rcx, RootIndex::kUndefinedValue, &convert_global_proxy,
                      kConvertJumpDistance);
        __ JumpIfNotRoot(rcx, RootIndex::kNullValue, &convert_to_object,
                         kConvertJumpDistance);
        __ bind(&convert_global_proxy);
        {
          // Patch receiver to global proxy.
          __ LoadGlobalProxy(rcx);
        }
        __ jmp(&convert_receiver);
      }
      __ bind(&convert_to_object);
      {
        // Convert receiver using ToObject.
        // TODO(bmeurer): Inline the allocation here to avoid building the frame
        // in the fast case? (fall back to AllocateInNewSpace?)
        FrameScope scope(masm, StackFrame::INTERNAL);
        __ SmiTag(rax);
        __ Push(rax);
        __ Push(rdi);
        __ movq(rax, rcx);
        __ Push(rsi);
        // 16-byte stack alignment: 3 saved registers, pad to 4 for the call.
        if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
          __ PushTaggedStackPadding();
        }
        __ CallBuiltin(Builtin::kToObject);
        if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
          __ DropStackPadding();
        }
        __ Pop(rsi);
        __ movq(rcx, rax);
        __ Pop(rdi);
        __ Pop(rax);
        __ SmiUntagUnsigned(rax);
      }
      __ bind(&convert_receiver);
    }
    __ movq(args.GetReceiverOperand(), rcx);
  }
  __ bind(&done_convert);

  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdi : the function to call (checked to be a JSFunction)
  //  -- rsi : the function context.
  // -----------------------------------

  __ InvokeFunctionCode(rdi, no_reg, rax, InvokeType::kJump);
}

namespace {

void Generate_PushBoundArguments(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdx : new.target (only in case of [[Construct]])
  //  -- rdi : target (checked to be a JSBoundFunction)
  // -----------------------------------

  // Load [[BoundArguments]] into rcx and length of that into rbx.
  Label no_bound_arguments;
  __ LoadTaggedField(
      rcx, FieldOperand(rdi, offsetof(JSBoundFunction, bound_arguments_)));
  __ movl(rbx, FieldOperand(rcx, offsetof(FixedArray, length_)));
  __ testl(rbx, rbx);
  __ j(zero, &no_bound_arguments);
  {
    // ----------- S t a t e -------------
    //  -- rax : the number of arguments
    //  -- rdx : new.target (only in case of [[Construct]])
    //  -- rdi : target (checked to be a JSBoundFunction)
    //  -- rcx : the [[BoundArguments]] (implemented as FixedArray)
    //  -- rbx : the number of [[BoundArguments]] (checked to be non-zero)
    // -----------------------------------

    // Check the stack for overflow.
    {
      Label stack_overflow;
      __ StackOverflowCheck(rbx, &stack_overflow, Label::kNear);
      Label done;
      __ jmp(&done, Label::kNear);

      __ bind(&stack_overflow);
      {
        FrameScope scope(masm, StackFrame::MANUAL);
        __ EnterFrame(StackFrame::INTERNAL);
        __ CallRuntime(Runtime::kThrowStackOverflow);
      }
      __ bind(&done);
    }

    // Save Return Address and Receiver into registers.
    __ Pop(r8);
    __ Pop(r10);

    if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      // 16-byte stack alignment: the bound arguments are inserted between the
      // receiver and the existing arguments, while the padding slot (if any)
      // lives above the existing arguments. An even number of bound arguments
      // keeps the parity of the argument count, so nothing has to change. An
      // odd number flips it, so the existing arguments (without the receiver,
      // which is in r10) have to be moved by one slot.
      Label repad_done, odd_argc;
      Register existing = r11;  // Existing arguments without the receiver.
      Register index = r9;
      Register value = r12;
      __ testb(rbx, Immediate(1));
      __ j(zero, &repad_done);
      __ leaq(existing, Operand(rax, -kJSArgcReceiverSlots));
      __ testb(rax, Immediate(1));
      __ j(not_zero, &odd_argc, Label::kNear);

      // Even argc (no padding slot), odd new argc: grow by one slot, move the
      // existing arguments down by one slot and turn the topmost slot into
      // padding.
      {
        Label loop, check;
        __ AllocateStackSpace(kSystemPointerSize);
        __ Move(index, 0);
        __ jmp(&check, Label::kNear);
        __ bind(&loop);
        __ movq(value, Operand(rsp, index, times_system_pointer_size,
                               kSystemPointerSize));
        __ movq(Operand(rsp, index, times_system_pointer_size, 0), value);
        __ incq(index);
        __ bind(&check);
        __ cmpq(index, existing);
        __ j(less, &loop, Label::kNear);
        __ movq(Operand(rsp, existing, times_system_pointer_size, 0),
                Immediate(0));
        __ jmp(&repad_done);
      }

      // Odd argc (one padding slot), even new argc: move the existing
      // arguments up by one slot (the last one overwrites the padding) and
      // shrink by one slot.
      __ bind(&odd_argc);
      {
        Label loop, check;
        __ movq(index, existing);
        __ jmp(&check, Label::kNear);
        __ bind(&loop);
        __ movq(value, Operand(rsp, index, times_system_pointer_size, 0));
        __ movq(
            Operand(rsp, index, times_system_pointer_size, kSystemPointerSize),
            value);
        __ bind(&check);
        __ decq(index);
        __ j(greater_equal, &loop, Label::kNear);
        __ DropStackPadding();
      }
      __ bind(&repad_done);
    }

    // Push [[BoundArguments]] to the stack.
    {
      Label loop;
      __ addq(rax, rbx);  // Adjust effective number of arguments.
      __ bind(&loop);
      // Instead of doing decl(rbx) here subtract kTaggedSize from the header
      // offset in order to be able to move decl(rbx) right before the loop
      // condition. This is necessary in order to avoid flags corruption by
      // pointer decompression code.
      __ LoadTaggedField(
          r12, FieldOperand(rcx, rbx, times_tagged_size,
                            OFFSET_OF_DATA_START(FixedArray) - kTaggedSize));
      __ Push(r12);
      __ decl(rbx);
      __ j(greater, &loop);
    }

    // Recover Receiver and Return Address.
    __ Push(r10);
    __ Push(r8);
  }
  __ bind(&no_bound_arguments);
}

}  // namespace

// static
void Builtins::Generate_CallBoundFunctionImpl(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdi : the function to call (checked to be a JSBoundFunction)
  // -----------------------------------
  __ AssertBoundFunction(rdi);

  // Patch the receiver to [[BoundThis]].
  StackArgumentsAccessor args(rax);
  __ LoadTaggedField(rbx,
                     FieldOperand(rdi, offsetof(JSBoundFunction, bound_this_)));
  __ movq(args.GetReceiverOperand(), rbx);

  // Push the [[BoundArguments]] onto the stack.
  Generate_PushBoundArguments(masm);

  // Call the [[BoundTargetFunction]] via the Call builtin.
  __ LoadTaggedField(rdi, FieldOperand(rdi, offsetof(JSBoundFunction,
                                                     bound_target_function_)));
  __ TailCallBuiltin(Builtins::Call());
}

// static
void Builtins::Generate_Call(MacroAssembler* masm, ConvertReceiverMode mode) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdi : the target to call (can be any Object)
  // -----------------------------------
  Register target = rdi;

  GenerateCall(masm, rax, target, mode, std::nullopt);
}

// static
void Builtins::Generate_ConstructFunction(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdx : the new target (checked to be a constructor)
  //  -- rdi : the constructor to call (checked to be a JSFunction)
  // -----------------------------------
  __ AssertConstructor(rdi);
  __ AssertFunction(rdi);

  // Calling convention for function specific ConstructStubs require
  // rbx to contain either an AllocationSite or undefined.
  __ LoadRoot(rbx, RootIndex::kUndefinedValue);

  // Jump to JSBuiltinsConstructStub or JSConstructStubGeneric.
  const TaggedRegister shared_function_info(rcx);
  __ LoadTaggedField(
      shared_function_info,
      FieldOperand(rdi, offsetof(JSFunction, shared_function_info_)));
  __ testl(
      FieldOperand(shared_function_info, offsetof(SharedFunctionInfo, flags_)),
      Immediate(SharedFunctionInfo::Flags::ConstructAsBuiltinBit::kMask));
  __ TailCallBuiltin(Builtin::kJSBuiltinsConstructStub, not_zero);

  __ TailCallBuiltin(Builtin::kJSConstructStubGeneric);
}

// static
void Builtins::Generate_ConstructBoundFunction(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdx : the new target (checked to be a constructor)
  //  -- rdi : the constructor to call (checked to be a JSBoundFunction)
  // -----------------------------------
  __ AssertConstructor(rdi);
  __ AssertBoundFunction(rdi);

  // Push the [[BoundArguments]] onto the stack.
  Generate_PushBoundArguments(masm);

  // Patch new.target to [[BoundTargetFunction]] if new.target equals target.
  {
    Label done;
    __ cmpq(rdi, rdx);
    __ j(not_equal, &done, Label::kNear);
    __ LoadTaggedField(
        rdx,
        FieldOperand(rdi, offsetof(JSBoundFunction, bound_target_function_)));
    __ bind(&done);
  }

  // Construct the [[BoundTargetFunction]] via the Construct builtin.
  __ LoadTaggedField(rdi, FieldOperand(rdi, offsetof(JSBoundFunction,
                                                     bound_target_function_)));
  __ TailCallBuiltin(Builtin::kConstruct);
}

// static
void Builtins::Generate_Construct(MacroAssembler* masm) {
  // ----------- S t a t e -------------
  //  -- rax : the number of arguments
  //  -- rdx : the new target (either the same as the constructor or
  //           the JSFunction on which new was invoked initially)
  //  -- rdi : the constructor to call (can be any Object)
  // -----------------------------------
  Register argc = rax;
  Register target = rdi;
  Register map = rcx;
  Register instance_type = r8;
  DCHECK(!AreAliased(argc, target, map, instance_type));

  StackArgumentsAccessor args(argc);

  // Check if target is a Smi.
  Label non_constructor;
  __ JumpIfSmi(target, &non_constructor);

  // Check if target has a [[Construct]] internal method.
  __ LoadMap(map, target);
  __ testb(FieldOperand(map, offsetof(Map, bit_field_)),
           Immediate(Map::Bits1::IsConstructorBit::kMask));
  __ j(zero, &non_constructor);

  // Dispatch based on instance type.
  __ CmpInstanceTypeRange(map, instance_type, FIRST_JS_FUNCTION_TYPE,
                          LAST_JS_FUNCTION_TYPE);
  __ TailCallBuiltin(Builtin::kConstructFunction, below_equal);

  // Only dispatch to bound functions after checking whether they are
  // constructors.
  __ cmpw(instance_type, Immediate(JS_BOUND_FUNCTION_TYPE));
  __ TailCallBuiltin(Builtin::kConstructBoundFunction, equal);

  // Only dispatch to proxies after checking whether they are constructors.
  __ cmpw(instance_type, Immediate(JS_PROXY_TYPE));
  __ TailCallBuiltin(Builtin::kConstructProxy, equal);

  // Called Construct on an exotic Object with a [[Construct]] internal method.
  {
    // Overwrite the original receiver with the (original) target.
    __ movq(args.GetReceiverOperand(), target);
    // Let the "call_as_constructor_delegate" take care of the rest.
    __ LoadNativeContextSlot(target,
                             Context::CALL_AS_CONSTRUCTOR_DELEGATE_INDEX);
    __ TailCallBuiltin(Builtins::CallFunction());
  }

  // Called Construct on an Object that doesn't have a [[Construct]] internal
  // method.
  __ bind(&non_constructor);
  __ TailCallBuiltin(Builtin::kConstructedNonConstructable);
}

namespace {

void Generate_OSREntry(MacroAssembler* masm, Register entry_address) {
  // Drop the return address on the stack and jump to the OSR entry
  // point of the function.
  __ Drop(1);
  // TODO(sroettger): Use the notrack prefix since not all OSR entries emit an
  // endbr instruction yet.
  __ jmp(entry_address, /*notrack=*/true);
}

enum class OsrSourceTier {
  kInterpreter,
  kBaseline,
  kMaglev,
};

void OnStackReplacement(MacroAssembler* masm, OsrSourceTier source,
                        Register maybe_target_code,
                        Register expected_osr_offset) {
  Label jump_to_optimized_code;
  {
    // If maybe_target_code is not null, no need to call into runtime.
    __ testq(maybe_target_code, maybe_target_code);
    __ j(not_equal, &jump_to_optimized_code, Label::kNear);
  }

  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    // Preserve arguments
    __ Push(expected_osr_offset);
    // 16-byte stack alignment: pad the single saved slot.
    if constexpr (ShouldPadArguments(1)) __ PushTaggedStackPadding();
    __ CallRuntime(Runtime::kCompileOptimizedOSR);
    DCHECK_EQ(maybe_target_code, rax);
    if constexpr (ShouldPadArguments(1)) __ DropStackPadding();
    __ Pop(expected_osr_offset);
  }

  // If the code object is null, just return to the caller.
  __ testq(rax, rax);
  __ j(not_equal, &jump_to_optimized_code, Label::kNear);
  __ ret(0);

  __ bind(&jump_to_optimized_code);

  if (source == OsrSourceTier::kMaglev) {
    // Maglev doesn't enter OSR'd code itself, since OSR depends on the
    // unoptimized (~= Ignition) stack frame layout. Instead, return to Maglev
    // code and let it deoptimize.
    __ ret(0);
    return;
  }

  const Register scratch(rcx);
  CHECK(!AreAliased(maybe_target_code, expected_osr_offset, scratch));

  // OSR entry tracing.
  {
    Label next;
    __ cmpb(
        __ ExternalReferenceAsOperand(
            ExternalReference::address_of_log_or_trace_osr(), kScratchRegister),
        Immediate(0));
    __ j(equal, &next, Label::kNear);

    {
      FrameScope scope(masm, StackFrame::INTERNAL);
      // Preserve arguments
      __ Push(maybe_target_code);
      __ Push(expected_osr_offset);
      __ CallRuntime(Runtime::kLogOrTraceOptimizedOSREntry, 0);
      __ Pop(expected_osr_offset);
      __ Pop(maybe_target_code);
    }

    __ bind(&next);
  }

  // The code may have been marked for deoptimization since the caller loaded
  // it, e.g. by a GC during the budget interrupt. Return to the caller in that
  // case. There are no further runtime calls between here and OSR entry.
  {
    Label not_marked;
    __ TestCodeIsMarkedForDeoptimization(maybe_target_code);
    __ j(zero, &not_marked, Label::kNear);
    __ ret(0);
    __ bind(&not_marked);
  }

  if (source == OsrSourceTier::kInterpreter) {
    // Drop the handler frame that is be sitting on top of the actual
    // JavaScript frame.
    __ leave();
  }

  // Check we are jumping to an OSR code object compiled for this exact
  // JumpLoop bytecode offset. Since expected_osr_offset >= 0, this also
  // guarantees osr_offset != BytecodeOffset::None() (-1), ensuring
  // deoptimization data is present below.
  __ movl(scratch, FieldOperand(maybe_target_code, Code::kOsrOffsetOffset));
  __ SmiUntag(expected_osr_offset);
  __ cmpl(scratch, expected_osr_offset);
  __ SbxCheck(Condition::equal, AbortReason::kExpectedOsrCode);

  __ LoadProtectedPointerField(
      scratch, FieldOperand(maybe_target_code,
                            Code::kDeoptimizationDataOrInterpreterDataOffset));

  // Check the target OSR code object was compiled for the same BytecodeArray
  // currently executing on the unoptimized frame. This also guarantees matching
  // parameter count and frame layout.
  const Register osr_bytecode = expected_osr_offset;
  __ LoadProtectedPointerField(
      osr_bytecode,
      FieldOperand(scratch, TrustedFixedArray::OffsetOfElementAt(
                                DeoptimizationData::kOsrBytecodeArrayIndex)));
  __ cmpq(osr_bytecode,
          Operand(rbp, UnoptimizedFrameConstants::kBytecodeArrayFromFp));
  __ SbxCheck(Condition::equal, AbortReason::kOsrUnexpectedBytecodeArray);

  // Load the OSR entrypoint offset from the deoptimization data.
  __ SmiUntagField(
      scratch,
      FieldOperand(scratch, TrustedFixedArray::OffsetOfElementAt(
                                DeoptimizationData::kOsrPcOffsetIndex)));

  __ LoadCodeInstructionStart(maybe_target_code, maybe_target_code,
                              kJSEntrypointTag);

  // Compute the target address = code_entry + osr_offset
  __ addq(maybe_target_code, scratch);

  Generate_OSREntry(masm, maybe_target_code);
}

}  // namespace

void Builtins::Generate_InterpreterOnStackReplacement(MacroAssembler* masm) {
  using D = OnStackReplacementDescriptor;
  static_assert(D::kParameterCount == 2);
  OnStackReplacement(masm, OsrSourceTier::kInterpreter,
                     D::MaybeTargetCodeRegister(),
                     D::ExpectedOsrOffsetRegister());
}

void Builtins::Generate_BaselineOnStackReplacement(MacroAssembler* masm) {
  using D = OnStackReplacementDescriptor;
  static_assert(D::kParameterCount == 2);
  __ movq(kContextRegister,
          MemOperand(rbp, BaselineFrameConstants::kContextOffset));
  OnStackReplacement(masm, OsrSourceTier::kBaseline,
                     D::MaybeTargetCodeRegister(),
                     D::ExpectedOsrOffsetRegister());
}

#ifdef V8_ENABLE_MAGLEV

// static
void Builtins::Generate_MaglevFunctionEntryStackCheck(MacroAssembler* masm,
                                                      bool save_new_target) {
  // Input (rax): Stack size (Smi).
  // This builtin can be invoked just after Maglev's prologue.
  // All registers are available, except (possibly) new.target.
  ASM_CODE_COMMENT(masm);
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ AssertSmi(rax);
    if (save_new_target) {
      if (PointerCompressionIsEnabled()) {
        __ AssertSmiOrHeapObjectInMainCompressionCage(
            kJavaScriptCallNewTargetRegister);
      }
      __ Push(kJavaScriptCallNewTargetRegister);
      if constexpr (ShouldPadArguments(1)) __ PushTaggedStackPadding();
    }
    // PushArgument pads the single runtime argument.
    __ PushArgument(rax);
    __ CallRuntime(Runtime::kStackGuardWithGap, 1);
    if (save_new_target) {
      if constexpr (ShouldPadArguments(1)) __ DropStackPadding();
      __ Pop(kJavaScriptCallNewTargetRegister);
    }
  }
  __ Ret();
}

#endif  // V8_ENABLE_MAGLEV

namespace {

void Generate_RestoreFrameDescriptionRegisters(MacroAssembler* masm,
                                               Register frame_description) {
  // Set the xmm (simd / double) registers.
  const RegisterConfiguration* config = RegisterConfiguration::Default();
  int simd128_regs_offset = FrameDescription::simd128_registers_offset();
  for (int i = 0; i < config->num_allocatable_simd128_registers(); ++i) {
    int code = config->GetAllocatableSimd128Code(i);
    XMMRegister xmm_reg = XMMRegister::from_code(code);
    int src_offset = code * kSimd128Size + simd128_regs_offset;
    __ movdqu(xmm_reg, Operand(frame_description, src_offset));
  }

  // Restore the non-xmm registers from the stack. Only the base registers
  // (rax..r15) are saved by Generate_DeoptimizationEntry, see the comment
  // there.
  for (int i = kNumBaseRegs - 1; i >= 0; i--) {
    Register r = Register::from_code(i);
    // Do not restore rsp and kScratchRegister.
    if (r == rsp || r == kScratchRegister) continue;
    __ popq(r);
  }
}

}  // namespace

#ifdef V8_ENABLE_CET_SHADOW_STACK
// AdaptShadowStackForDeopt assists the deoptimizer in getting continuation
// addresses placed on the shadow stack. This can only be done with a call
// instruction. Earlier in the deoptimization process, the user stack was
// seeded with return addresses into the continuations. At this stage, we
// make calls into the continuations such that the shadow stack contains
// precisely those necessary return addresses back into those continuations,
// and in the appropriate order that the shadow stack and the user stack
// perfectly match up at the points where return instructions are executed.
//
// The stack layout on entry to AdaptShadowStackForDeopt is as follows:
//
// ReturnAddress_1
// ReturnAddress_2
// ...
// ReturnAddresss_N
// LastFrameDescription (for restoring registers)
// savedRegister_1
// savedRegister_2
// ...
//
// kAdaptShadowStackCountRegister, on entry, has the value N, matching the
// number of identifiers to pop from the stack above. It is decremented each
// time AdaptShadowStackForDeopt pops a return address from the stack. This
// happens once per invocation of AdaptShadowStackForDeopt. When the value
// is 0, the function jumps to the last return address and will not be called
// again for this deoptimization process.
//
// The other cpu registers have already been populated with the required values
// to kick off execution running the builtin continuation associated with
// ReturnAddress_N on the stack above. AdaptShadowStackForDeopt uses
// kScratchRegister and kAdaptShadowStackRegister for its own work, and
// that is why those registers are additionaly saved on the stack, to be
// restored at the end of the process.

// kAdaptShadowStackDispatchFirstEntryOffset marks the "kick-off" location in
// AdaptShadowStackForDeopt for the process.
constexpr int kAdaptShadowStackDispatchFirstEntryOffset = 1;

// kAdaptShadowStackCountRegister contains the number of identifiers on
// the stack to be consumed via repeated calls into AdaptShadowStackForDeopt.
constexpr Register kAdaptShadowStackCountRegister = r11;

void Builtins::Generate_AdaptShadowStackForDeopt(MacroAssembler* masm) {
  Register count_reg = kAdaptShadowStackCountRegister;
  Register addr = rax;

  // Pop unnecessary return address on stack.
  __ popq(addr);

  // DeoptimizationEntry enters here.
  CHECK_EQ(masm->pc_offset(), kAdaptShadowStackDispatchFirstEntryOffset);

  __ decl(count_reg);
  __ popq(addr);  // Pop the next target address.

  __ pushq(count_reg);
  __ Move(kCArgRegs[0], ExternalReference::isolate_address());
  __ movq(kCArgRegs[1], addr);
  __ PrepareCallCFunction(2);
  {
    AllowExternalCallThatCantCauseGC scope(masm);
    // We should block jumps to arbitrary locations for a security reason.
    // This function will crash if the address is not in the allow list.
    // And, return the given address if it is valid.
    __ CallCFunction(ExternalReference::ensure_valid_return_address(), 2);
  }
  __ popq(count_reg);
  // Now `kReturnRegister0` is the address we want to jump to.

  __ Cmp(count_reg, 0);
  Label finished;
  __ j(equal, &finished, Label::kNear);
  // This will jump to CallToAdaptShadowStackForDeopt which call back into this
  // function and continue adapting shadow stack.
  __ jmp(kReturnRegister0);

  __ bind(&finished);
  __ movb(__ ExternalReferenceAsOperand(IsolateFieldId::kStackIsIterable),
          Immediate(1));
  __ movq(kScratchRegister, kReturnRegister0);

  __ popq(rbx);  // Restore the last FrameDescription.
  Generate_RestoreFrameDescriptionRegisters(masm, rbx);
  __ jmp(kScratchRegister);
}
#endif  // V8_ENABLE_CET_SHADOW_STACK

#if V8_ENABLE_WEBASSEMBLY

// Returns the offset beyond the last saved FP register.
int SaveWasmParams(MacroAssembler* masm) {
  // Save all parameter registers (see wasm-linkage.h). They might be
  // overwritten in the subsequent runtime call. We don't have any callee-saved
  // registers in wasm, so no need to store anything else.
  static_assert(WasmLiftoffSetupFrameConstants::kNumberOfSavedGpParamRegs + 1 ==
                    std::size(wasm::kGpParamRegisters),
                "frame size mismatch");
  for (Register reg : wasm::kGpParamRegisters) {
    __ Push(reg);
  }
  static_assert(WasmLiftoffSetupFrameConstants::kNumberOfSavedFpParamRegs ==
                    std::size(wasm::kFpParamRegisters),
                "frame size mismatch");
  __ AllocateStackSpace(kSimd128Size * std::size(wasm::kFpParamRegisters));
  int offset = 0;
  for (DoubleRegister reg : wasm::kFpParamRegisters) {
    __ movdqu(Operand(rsp, offset), reg);
    offset += kSimd128Size;
  }
  return offset;
}

// Consumes the offset beyond the last saved FP register (as returned by
// {SaveWasmParams}).
void RestoreWasmParams(MacroAssembler* masm, int offset) {
  for (DoubleRegister reg : base::Reversed(wasm::kFpParamRegisters)) {
    offset -= kSimd128Size;
    __ movdqu(reg, Operand(rsp, offset));
  }
  DCHECK_EQ(0, offset);
  __ addq(rsp, Immediate(kSimd128Size * std::size(wasm::kFpParamRegisters)));
  for (Register reg : base::Reversed(wasm::kGpParamRegisters)) {
    __ Pop(reg);
  }
}

// When this builtin is called, the topmost stack entry is the calling pc.
// This is replaced with the following:
//
// [     calling pc      ]  <-- rsp; popped by {ret}.
// [   alignment slot    ]  (only if V8_X64_16BYTE_STACK_ALIGNMENT_BOOL)
// [   feedback vector   ]
// [ Wasm instance data  ]
// [  WASM frame marker  ]
// [      saved rbp      ]  <-- rbp; this is where "calling pc" used to be.
void Builtins::Generate_WasmLiftoffFrameSetup(MacroAssembler* masm) {
  Register func_index = wasm::kLiftoffFrameSetupFunctionReg;
  Register vector = r15;
  Register calling_pc = rdi;

  __ Pop(calling_pc);
  __ Push(rbp);
  __ Move(rbp, rsp);
  __ Push(Immediate(StackFrame::TypeToMarker(StackFrame::WASM)));
  __ LoadTaggedField(
      vector, FieldOperand(kWasmImplicitArgRegister,
                           WasmTrustedInstanceData::kFeedbackVectorsOffset));
  __ LoadTaggedField(vector, FieldOperand(vector, func_index, times_tagged_size,
                                          OFFSET_OF_DATA_START(FixedArray)));
  Label allocate_vector, done;
  __ JumpIfSmi(vector, &allocate_vector);
  __ bind(&done);
  // Increment the total invocation count of the function.
  __ SmiAddConstant(FieldOperand(vector, OFFSET_OF_DATA_START(FixedArray)),
                    Smi::FromInt(1));
  __ Push(kWasmImplicitArgRegister);
  __ Push(vector);
  if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // Initialize the OSR target slot (at rbp - kOSRTargetOffset) to 0 so that
    // the 4-slot static header leaves rsp 16-byte aligned (rbp - 32 instead of
    // rbp - 24). Between this builtin's {ret} and the patched
    // {sub rsp, frame_size}, the large-frame OOL stack check path may call
    // {kWasmStackOverflow} or {kWasmHandleStackOverflow}, which requires {rsp}
    // to be 16-byte aligned.
    static_assert(wasm::kOSRTargetOffset == 4 * kSystemPointerSize);
    __ Push(Immediate(0));
  }
  __ Push(calling_pc);
  __ ret(0);

  __ bind(&allocate_vector);
  // Feedback vector doesn't exist yet. Call the runtime to allocate it.
  // We temporarily change the frame type for this, because we need special
  // handling by the stack walker in case of GC.
  // For the runtime call, we create the following stack layout:
  //
  // [ reserved slot for NativeModule ]  <-- arg[2]
  // [     defined function index     ]  <-- arg[1] for runtime func.
  // [       Wasm instance data       ]  <-- arg[0]
  // [         alignment slot         ]  (if V8_X64_16BYTE_STACK_ALIGNMENT_BOOL)
  // [ ...spilled Wasm parameters...  ]
  // [           calling pc           ]
  // [   WASM_LIFTOFF_SETUP marker    ]
  // [           saved rbp            ]
  __ movq(Operand(rbp, TypedFrameConstants::kFrameTypeOffset),
          Immediate(StackFrame::TypeToMarker(StackFrame::WASM_LIFTOFF_SETUP)));
  __ set_has_frame(true);
  __ Push(calling_pc);
  int offset = SaveWasmParams(masm);

  // Frame marker + calling_pc + 6 GP regs + 6 * 2 FP slots = 20 slots (even),
  // so the 3 runtime arguments below need one padding slot.
  static_assert((2 + WasmLiftoffSetupFrameConstants::kNumberOfSavedGpParamRegs +
                 1 +
                 WasmLiftoffSetupFrameConstants::kNumberOfSavedFpParamRegs *
                     (kSimd128Size / kSystemPointerSize)) %
                    2 ==
                0);
  if constexpr (ShouldPadArguments(3)) __ PushTaggedStackPadding();
  // Arguments to the runtime function: instance data, func_index.
  __ Push(kWasmImplicitArgRegister);
  __ SmiTag(func_index);
  __ Push(func_index);
  // Allocate a stack slot where the runtime function can spill a pointer
  // to the NativeModule.
  __ Push(rsp);
  __ Move(kContextRegister, Smi::zero());
  __ CallRuntime(Runtime::kWasmAllocateFeedbackVector, 3);
  __ movq(vector, kReturnRegister0);

  RestoreWasmParams(masm, offset);
  __ Pop(calling_pc);
  // Restore correct frame type.
  __ movq(Operand(rbp, TypedFrameConstants::kFrameTypeOffset),
          Immediate(StackFrame::TypeToMarker(StackFrame::WASM)));
  __ jmp(&done);
}

void Builtins::Generate_WasmCompileLazy(MacroAssembler* masm) {
  // The function index was pushed to the stack by the caller as int32.
  __ Pop(r15);
  // Convert to Smi for the runtime call.
  __ SmiTag(r15);

  {
    HardAbortScope hard_abort(masm);  // Avoid calls to Abort.
    FrameScope scope(masm, StackFrame::INTERNAL);

    // Save all parameters and restore them before jumping to the generated code
    // later. The spilled parameters are *not* visited by GC, but the
    // `WasmCompileLazy` runtime function does not trigger GC except for
    // exceptions (and then we unwind before using the spilled values).
    int offset = SaveWasmParams(masm);

    // Push arguments for the runtime function.
    __ Push(kWasmImplicitArgRegister);
    __ Push(r15);
    // Initialize the JavaScript context with 0. CEntry will use it to
    // set the current context on the isolate.
    __ Move(kContextRegister, Smi::zero());
    __ CallRuntime(Runtime::kWasmCompileLazy, 2);
    // The runtime function returns the jump table slot offset as a Smi. Use
    // that to compute the jump target in r15.
    __ SmiUntagUnsigned(kReturnRegister0);
    __ movq(r15, kReturnRegister0);

    RestoreWasmParams(masm, offset);
    // After the instance data register has been restored, we can add the jump
    // table start to the jump table offset already stored in r15.
    __ addq(r15,
            FieldMemOperand(kWasmImplicitArgRegister,
                            WasmTrustedInstanceData::kJumpTableStartOffset));
  }

  // Finally, jump to the jump table slot for the function.
  __ jmp(r15);
}

namespace {
enum class DebugBreakKind {
  kBreak,  // Breakpoint or stepping (WasmDebugBreak).
  kTrap,   // Trap in debug code or trap handler (WasmTrapHandlerThrowTrap).
};

void Generate_WasmDebugBreakOrTrap(MacroAssembler* masm, DebugBreakKind kind) {
  HardAbortScope hard_abort(masm);  // Avoid calls to Abort.
  EmitVZeroUpperIfSupported(masm);
  {
    FrameScope scope(masm, StackFrame::WASM_DEBUG_BREAK);

    // Save all parameter registers. They might hold live values, we restore
    // them after the runtime call (for kBreak), or allow DevTools to inspect
    // them at trap sites (for kTrap).
    // Note: For non-debug execution, saving registers and creating a
    // WASM_DEBUG_BREAK frame for trap handler traps might be redundant, but
    // traps are cold exceptional paths so this negligible overhead is fine to
    // keep the landing pad and trap handling unified.
    for (Register reg :
         base::Reversed(WasmDebugBreakFrameConstants::kPushedGpRegs)) {
      __ Push(reg);
    }

    constexpr int kFpStackSize =
        kSimd128Size * WasmDebugBreakFrameConstants::kNumPushedFpRegisters;
    __ AllocateStackSpace(kFpStackSize);
    int offset = kFpStackSize;
    for (DoubleRegister reg :
         base::Reversed(WasmDebugBreakFrameConstants::kPushedFpRegs)) {
      offset -= kSimd128Size;
      __ movdqu(Operand(rsp, offset), reg);
    }
    // 1 frame marker + 10 GP registers + 28 FP slots = 39 slots (odd); pad to
    // keep rsp 16-byte aligned for the runtime call below without shifting
    // FP-relative register offsets in WasmDebugBreakFrameConstants.
    constexpr int kSavedSlots =
        1 + WasmDebugBreakFrameConstants::kNumPushedGpRegisters +
        kFpStackSize / kSystemPointerSize;
    constexpr bool kPadFrame = ShouldPadArguments(kSavedSlots);
    if constexpr (kPadFrame) __ PushTaggedStackPadding();

    // Load instance data.
    __ movq(kScratchRegister, Operand(rbp, 0));
    __ movq(
        kWasmImplicitArgRegister,
        Operand(kScratchRegister, WasmFrameConstants::kWasmInstanceDataOffset));
    __ LoadTaggedField(
        kContextRegister,
        FieldOperand(kWasmImplicitArgRegister,
                     WasmTrustedInstanceData::kNativeContextOffset));

    if (kind == DebugBreakKind::kTrap) {
      // Reason was pushed before the frame.
      // [rbp+0]=saved rbp, [rbp+8]=return address, [rbp+16]=reason.
      __ PushArgument(Operand(rbp, 2 * kSystemPointerSize));
      __ CallRuntime(Runtime::kThrowWasmError, 1);
      __ int3();
    } else {
      __ CallRuntime(Runtime::kWasmDebugBreak, 0);
      if constexpr (kPadFrame) __ DropStackPadding();

      // Restore registers.
      for (DoubleRegister reg : WasmDebugBreakFrameConstants::kPushedFpRegs) {
        __ movdqu(reg, Operand(rsp, offset));
        offset += kSimd128Size;
      }
      __ addq(rsp, Immediate(kFpStackSize));
      for (Register reg : WasmDebugBreakFrameConstants::kPushedGpRegs) {
        __ Pop(reg);
      }
    }
  }
  if (kind == DebugBreakKind::kBreak) __ ret(0);
}
}  // namespace

void Builtins::Generate_WasmDebugBreak(MacroAssembler* masm) {
  Generate_WasmDebugBreakOrTrap(masm, DebugBreakKind::kBreak);
}

void Builtins::Generate_WasmTrapHandlerThrowTrap(MacroAssembler* masm) {
  Generate_WasmDebugBreakOrTrap(masm, DebugBreakKind::kTrap);
}

namespace {
void LoadJumpBuffer(MacroAssembler* masm, Register stack, bool load_pc) {
  __ movq(rsp, MemOperand(stack, wasm::kStackSpOffset));
  __ movq(rbp, MemOperand(stack, wasm::kStackFpOffset));
  if (load_pc) {
    __ jmp(MemOperand(stack, wasm::kStackPcOffset));
  }
  // The stack limit is set separately under the ExecutionAccess lock.
}

// Returns from the frameless tail of a stack-switching WasmFX builtin (see
// {Builtins::BypassesReturnAddressPrediction}).
void ReturnFromStackSwitchingBuiltin(MacroAssembler* masm, Builtin builtin,
                                     int bytes_to_drop) {
  if (Builtins::BypassesReturnAddressPrediction(builtin)) {
    // The caller did not push a return address prediction, so do not consume
    // one: return via an indirect jump instead of a {ret}.
    __ PopReturnAddressTo(kScratchRegister);
    if (bytes_to_drop != 0) __ addq(rsp, Immediate(bytes_to_drop));
    __ jmp(kScratchRegister);
  } else {
    __ ret(bytes_to_drop);
  }
}

// The sp saved in a stack's jump buffer is 16-byte aligned: SwitchStacks and
// WasmFXSwitch record rsp right after PrepareCallCFunction aligned it, and
// inlined WasmFXResume / frameless WasmFXSuspend record the Wasm frame's rsp
// (which is guaranteed 16-byte aligned when V8_X64_16BYTE_STACK_ALIGNMENT is
// enabled). Code that pads pushes after LoadJumpBuffer(..., false) relies on
// this.
void AssertJumpBufferSpAligned(MacroAssembler* masm) {
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    if (v8_flags.debug_code) __ CheckStackAlignment();
  }
}

void LoadTargetJumpBuffer(MacroAssembler* masm, Register target_stack) {
  MemOperand GCScanSlotPlace =
      MemOperand(rbp, WasmJspiFrameConstants::kGCScanSlotCountOffset);
  __ Move(GCScanSlotPlace, 0);
  // Switch stack!
  LoadJumpBuffer(masm, target_stack, false);
}

// Updates the stack limit and central stack info, and validates the switch.
void SwitchStacks(MacroAssembler* masm, ExternalReference fn,
                  Register target_stack, Label* saved_pc,
                  Register maybe_extra_arg,
                  const std::initializer_list<Register> keep) {
  for (auto reg : keep) {
    __ Push(reg);
  }
  {
    FrameScope scope(masm, StackFrame::MANUAL);
    DCHECK(target_stack.is_valid());
    bool is_return = (fn == ExternalReference::wasm_return_jspi_stack() ||
                      fn == ExternalReference::wasm_return_wasmfx_stack());
    DCHECK_IMPLIES(is_return, maybe_extra_arg == no_reg);
    int num_args = is_return ? 2 : maybe_extra_arg.is_valid() ? 6 : 5;
    __ PrepareCallCFunction(num_args);
    if (maybe_extra_arg.is_valid()) {
      // Copy the 6th argument before writing kCArgRegs[1] (which is rdx on
      // Win64 and can alias WasmFXResume*'s effect_handlers register).
#if V8_TARGET_OS_WIN
      __ movq(MemOperand(rsp, 5 * kSystemPointerSize), maybe_extra_arg);
#else
      DCHECK_NE(target_stack, kCArgRegs[5]);
      __ Move(kCArgRegs[5], maybe_extra_arg);
#endif
    }
    __ Move(kCArgRegs[1], target_stack);
    if (!is_return) {
      __ Move(kCArgRegs[2], rsp);
      __ Move(kCArgRegs[3], rbp);
#if V8_TARGET_OS_WIN
      __ leaq(kScratchRegister, MemOperand(saved_pc, 0));
      __ movq(MemOperand(rsp, 4 * kSystemPointerSize), kScratchRegister);
#else
      __ leaq(kCArgRegs[4], MemOperand(saved_pc, 0));
#endif
    }
    __ Move(kCArgRegs[0], ExternalReference::isolate_address());
    __ CallCFunction(fn, num_args);
  }
  for (auto reg : base::Reversed(keep)) {
    __ Pop(reg);
  }
}

void ReloadParentStack(MacroAssembler* masm, Register promise,
                       Register return_value, Register context, Register tmp1,
                       Register tmp2) {
  DCHECK_NE(tmp1, tmp2);
  Register active_stack = tmp1;
  __ LoadRootRelative(active_stack, IsolateData::active_stack_offset());

  Register parent = tmp2;
  __ Move(parent, MemOperand(active_stack, wasm::kStackParentOffset));
  // Switch stack!
  SwitchStacks(masm, ExternalReference::wasm_return_jspi_stack(), parent,
               nullptr, no_reg, {promise, return_value, context, parent});
  __ movq(tmp1, MemOperand(parent, wasm::kStackPcOffset));
  LoadJumpBuffer(masm, parent, false);
  // Callers pad their pushes assuming the restored rsp is 16-byte aligned.
  AssertJumpBufferSpAligned(masm);
  __ movq(MemOperand(rbp, WasmJspiFrameConstants::kParentReturnAddressOffset),
          tmp1);
}

// Loads the context field of the WasmTrustedInstanceData or WasmImportData
// depending on the data's type, and places the result in the input register.
void GetContextFromImplicitArg(MacroAssembler* masm, Register data) {
  __ LoadTaggedField(kScratchRegister,
                     FieldOperand(data, offsetof(HeapObject, map_)));
  __ CmpInstanceType(kScratchRegister, WASM_TRUSTED_INSTANCE_DATA_TYPE);
  Label instance;
  Label end;
  __ j(equal, &instance);
  __ LoadTaggedField(
      data, FieldOperand(data, offsetof(WasmImportData, native_context_)));
  __ jmp(&end);
  __ bind(&instance);
  __ LoadTaggedField(
      data, FieldOperand(data, WasmTrustedInstanceData::kNativeContextOffset));
  __ bind(&end);
}

void RestoreParentSuspender(MacroAssembler* masm, Register tmp1) {
  Register suspender = tmp1;
  __ LoadRootRelative(suspender, IsolateData::active_suspender_offset());
  __ LoadProtectedPointerField(
      suspender,
      FieldOperand(suspender, offsetof(WasmSuspenderObject, parent_)));
  __ StoreRootRelative(IsolateData::active_suspender_offset(), suspender);
}

void ResetWasmJspiFrameStackSlots(MacroAssembler* masm) {
  __ Move(kScratchRegister, Smi::zero());
  __ movq(MemOperand(rbp, WasmJspiFrameConstants::kImplicitArgOffset),
          kScratchRegister);
  __ movq(MemOperand(rbp, WasmJspiFrameConstants::kResultArrayOffset),
          kScratchRegister);
}

void SwitchToAllocatedStack(MacroAssembler* masm, Register wasm_instance,
                            Register wrapper_buffer, Register original_fp,
                            Register new_wrapper_buffer, Register scratch,
                            Label* suspend) {
  ResetWasmJspiFrameStackSlots(masm);
  Register stack = new_wrapper_buffer;
  __ LoadRootRelative(stack, IsolateData::active_suspender_offset());
  __ movq(stack, FieldOperand(stack, offsetof(WasmSuspenderObject, stack_)));
  SwitchStacks(masm, ExternalReference::wasm_start_stack(), stack, suspend,
               no_reg, {wasm_instance, wrapper_buffer});
  Register target_stack = scratch;
  __ LoadRootRelative(target_stack, IsolateData::active_stack_offset());
  // Save the old stack's rbp in r9, and use it to access the parameters in
  // the parent frame.
  __ movq(original_fp, rbp);
  LoadTargetJumpBuffer(masm, target_stack);
  // Return address slot. The builtin itself returns by switching to the parent
  // jump buffer and does not actually use this slot, but it is read by the
  // profiler.
  __ Push(Immediate(kNullAddress));
  // Push the loaded rbp. We know it is null, because there is no frame yet,
  // so we could also push 0 directly. In any case we need to push it, because
  // this marks the base of the stack segment for the stack frame iterator.
  __ EnterFrame(StackFrame::WASM_JSPI);
  constexpr int kStackSlots =
      WasmJspiFrameConstants::kNumSpillSlots +
      JSToWasmWrapperFrameConstants::kWrapperBufferSize / kSystemPointerSize;
  constexpr int kPadding = ArgumentPaddingSlots(
      TypedFrameConstants::kFixedSlotCountFromFp + kStackSlots);
  __ AllocateStackSpace((kStackSlots + kPadding) * kSystemPointerSize);
  __ movq(new_wrapper_buffer, rsp);
  // Copy data needed for return handling from old wrapper buffer to new one.
  // kWrapperBufferRefReturnCount will be copied too, because 8 bytes are copied
  // at the same time.
  static_assert(JSToWasmWrapperFrameConstants::kWrapperBufferRefReturnCount ==
                JSToWasmWrapperFrameConstants::kWrapperBufferReturnCount + 4);
  __ movq(kScratchRegister,
          MemOperand(wrapper_buffer,
                     JSToWasmWrapperFrameConstants::kWrapperBufferReturnCount));
  __ movq(MemOperand(new_wrapper_buffer,
                     JSToWasmWrapperFrameConstants::kWrapperBufferReturnCount),
          kScratchRegister);
  __ movq(
      kScratchRegister,
      MemOperand(
          wrapper_buffer,
          JSToWasmWrapperFrameConstants::kWrapperBufferSigRepresentationArray));
  __ movq(
      MemOperand(
          new_wrapper_buffer,
          JSToWasmWrapperFrameConstants::kWrapperBufferSigRepresentationArray),
      kScratchRegister);
}

void SwitchBackAndReturnPromise(MacroAssembler* masm, Register tmp1,
                                Register tmp2, wasm::Promise mode,
                                Label* return_promise) {
  // The return value of the wasm function becomes the parameter of the
  // FulfillPromise builtin, and the promise is the return value of this
  // wrapper.
  static const Builtin_FulfillPromise_InterfaceDescriptor desc;
  static_assert(
      kReturnRegister0 ==
      Builtin_FulfillPromise_InterfaceDescriptor::GetRegisterParameter(0));
  Register promise =
      Builtin_FulfillPromise_InterfaceDescriptor::GetRegisterParameter(0);
  Register return_value =
      Builtin_FulfillPromise_InterfaceDescriptor::GetRegisterParameter(1);
  if (mode == wasm::kPromise) {
    __ movq(return_value, kReturnRegister0);
    __ LoadRootRelative(promise, IsolateData::active_suspender_offset());
    __ LoadTaggedField(
        promise,
        FieldOperand(promise, offsetof(WasmSuspenderObject, promise_)));
  }

  __ movq(kContextRegister,
          MemOperand(rbp, WasmJspiFrameConstants::kImplicitArgOffset));
  GetContextFromImplicitArg(masm, kContextRegister);
  ReloadParentStack(masm, promise, return_value, kContextRegister, tmp1, tmp2);
  RestoreParentSuspender(masm, tmp1);

  if (mode == wasm::kPromise) {
    __ Move(MemOperand(rbp, WasmJspiFrameConstants::kGCScanSlotCountOffset), 1);
    // rsp is 16-byte aligned after ReloadParentStack; pad the 1 pushed slot.
    if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      __ PushTaggedStackPadding();
    }
    __ Push(promise);
    __ CallBuiltin(Builtin::kFulfillPromise);
    __ Pop(promise);
    if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      __ DropStackPadding();
    }
  }

  __ bind(return_promise);
  // The initial wrapper and a resume callback have different argument cleanup.
  __ jmp(MemOperand(rbp, WasmJspiFrameConstants::kParentReturnAddressOffset));
}

void GenerateExceptionHandlingLandingPad(MacroAssembler* masm,
                                         Label* return_promise) {
  int catch_handler = __ pc_offset();

  __ endbr64();

  // Restore rsp to free the reserved stack slots for the sections.
  __ leaq(rsp, MemOperand(rbp, WasmJspiFrameConstants::kLastSpillOffset));

  // The exception becomes the parameter of the RejectPromise builtin, and the
  // promise is the return value of this wrapper.
  static const Builtin_RejectPromise_InterfaceDescriptor desc;
  Register promise =
      Builtin_RejectPromise_InterfaceDescriptor::GetRegisterParameter(0);
  Register reason =
      Builtin_RejectPromise_InterfaceDescriptor::GetRegisterParameter(1);
  Register debug_event =
      Builtin_RejectPromise_InterfaceDescriptor::GetRegisterParameter(2);
  __ movq(reason, kReturnRegister0);
  __ LoadRootRelative(promise, IsolateData::active_suspender_offset());
  __ LoadTaggedField(
      promise, FieldOperand(promise, offsetof(WasmSuspenderObject, promise_)));
  __ movq(kContextRegister,
          MemOperand(rbp, WasmJspiFrameConstants::kImplicitArgOffset));
  GetContextFromImplicitArg(masm, kContextRegister);

  ReloadParentStack(masm, promise, reason, kContextRegister, r8, rdi);
  RestoreParentSuspender(masm, r8);

  __ Move(MemOperand(rbp, WasmJspiFrameConstants::kGCScanSlotCountOffset), 1);
  // rsp is 16-byte aligned after ReloadParentStack; pad the 1 pushed slot.
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    __ PushTaggedStackPadding();
  }
  __ Push(promise);
  __ LoadRoot(debug_event, RootIndex::kTrueValue);
  __ CallBuiltin(Builtin::kRejectPromise);
  __ Pop(promise);
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    __ DropStackPadding();
  }

  // Run the rest of the wrapper normally (switch to the old stack,
  // deconstruct the frame, ...).
  __ jmp(return_promise);

  masm->isolate()->builtins()->SetJSPIPromptHandlerOffset(catch_handler);
}

void JSToWasmWrapperHelper(MacroAssembler* masm, wasm::Promise mode) {
  bool stack_switch = mode == wasm::kPromise || mode == wasm::kStressSwitch;
  Label stack_overflow;

  // The first GP parameter holds the trusted instance data or the import data.
  // This is handled specially.
  constexpr int stack_params_offset =
      (std::size(wasm::kGpParamRegisters) - 1) * kSystemPointerSize +
      std::size(wasm::kFpParamRegisters) * kDoubleSize;
  __ EnterFrame(stack_switch ? StackFrame::WASM_JSPI : StackFrame::JS_TO_WASM);

  constexpr int kSpillAreaPadding =
      ArgumentPaddingSlots(TypedFrameConstants::kFixedSlotCountFromFp +
                           WasmJspiFrameConstants::kNumSpillSlots);
  __ AllocateStackSpace(
      (WasmJspiFrameConstants::kNumSpillSlots + kSpillAreaPadding) *
      kSystemPointerSize);

  // Load the implicit argument (instance data or import data) from the frame.
  __ movq(kWasmImplicitArgRegister,
          MemOperand(rbp, JSToWasmWrapperFrameConstants::kImplicitArgOffset));

  Register wrapper_buffer =
      WasmJSToWasmWrapperDescriptor::WrapperBufferRegister();
  Register original_fp = stack_switch ? r9 : rbp;
  Register new_wrapper_buffer = stack_switch ? rbx : wrapper_buffer;
  Label suspend;
  if (stack_switch) {
    SwitchToAllocatedStack(masm, kWasmImplicitArgRegister, wrapper_buffer,
                           original_fp, new_wrapper_buffer, rax, &suspend);
  }

  __ movq(MemOperand(rbp, JSToWasmWrapperFrameConstants::kWrapperBufferOffset),
          new_wrapper_buffer);
  if (stack_switch) {
    __ movq(MemOperand(rbp, WasmJspiFrameConstants::kImplicitArgOffset),
            kWasmImplicitArgRegister);
    Register result_array = kScratchRegister;
    __ movq(result_array,
            MemOperand(original_fp,
                       JSToWasmWrapperFrameConstants::kResultArrayParamOffset));
    __ movq(MemOperand(rbp, WasmJspiFrameConstants::kResultArrayOffset),
            result_array);
    __ Move(MemOperand(rbp, WasmJspiFrameConstants::kGCScanSlotCountOffset), 0);
  }

  // Calculate the stack space required for return values.
  Register result_size = rax;
  __ movq(
      result_size,
      MemOperand(
          wrapper_buffer,
          JSToWasmWrapperFrameConstants::kWrapperBufferStackReturnBufferSize));
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // Round the return buffer slot count up to even to keep rsp 16-byte
    // aligned.
    __ addq(result_size, Immediate(1));
    __ andq(result_size, Immediate(~1));
  }
  __ shlq(result_size, Immediate(kSystemPointerSizeLog2));

  // params_start should not alias with any parameter registers.
  Register params_start = r11;
  __ movq(params_start,
          MemOperand(wrapper_buffer,
                     JSToWasmWrapperFrameConstants::kWrapperBufferParamStart));
  Register params_end = rcx;
  __ movq(params_end,
          MemOperand(wrapper_buffer,
                     JSToWasmWrapperFrameConstants::kWrapperBufferParamEnd));

  // Preemptive Stack Overflow Check:
  // Before allocating stack space for return values or pushing stack
  // parameters (which could blindly overflow past the real stack limit,
  // triggering DCHECK failures or crashes due to stack overflow), we calculate
  // the total upcoming stack footprint and check if it fits.
  {
    // LocationAllocatorForParams reserves a fixed-size region of
    // `stack_params_offset` bytes at `[params_start, params_start +
    // stack_params_offset)` for all GP and FP register parameters (even if
    // unused), and places stack parameters starting at `params_start +
    // stack_params_offset`. Thus `params_end - params_start -
    // stack_params_offset` is the exact stack parameter size (>= 0).
    Register total_space = rdx;
    __ movq(total_space, params_end);
    __ subq(total_space, params_start);
    __ subq(total_space, Immediate(stack_params_offset));
    __ addq(total_space, result_size);
    if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      // Account for the optional 8-byte stack parameter alignment padding.
      __ addq(total_space, Immediate(2 * kSystemPointerSize - 1));
      __ andq(total_space, Immediate(-2 * kSystemPointerSize));
    }

    // Compare rsp against real_stack_limit + total_space, checking for
    // unsigned overflow.
    __ addq(total_space,
            __ StackLimitAsOperand(StackLimitKind::kRealStackLimit));
    __ j(carry, &stack_overflow);
    __ cmpq(rsp, total_space);
    __ j(below, &stack_overflow);
  }

  // Allocate stack space for return values.
  __ subq(rsp, result_size);
  __ movq(
      MemOperand(
          new_wrapper_buffer,
          JSToWasmWrapperFrameConstants::kWrapperBufferStackReturnBufferStart),
      rsp);
  Register call_target = rdi;
  __ LoadWasmCodePointer(
      call_target,
      MemOperand(wrapper_buffer,
                 JSToWasmWrapperFrameConstants::kWrapperBufferCallTarget));

  // Push stack parameters on the stack.
  Register last_stack_param = rbx;
  __ leaq(last_stack_param, MemOperand(params_start, stack_params_offset));

  Label loop_start;
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    // Pad when there is an odd number of 8-byte stack parameter slots.
    __ movq(kScratchRegister, params_end);
    __ subq(kScratchRegister, last_stack_param);
    __ testq(kScratchRegister, Immediate(kSystemPointerSize));
    __ j(zero, &loop_start, Label::kNear);
    __ PushTaggedStackPadding();
  }
  __ bind(&loop_start);

  Label finish_stack_params;
  __ cmpq(last_stack_param, params_end);
  __ j(above_equal, &finish_stack_params);

  // Push parameter
  __ subq(params_end, Immediate(kSystemPointerSize));
  __ pushq(MemOperand(params_end, 0));
  __ jmp(&loop_start);

  __ bind(&finish_stack_params);

  int next_offset = 0;
  for (size_t i = 1; i < std::size(wasm::kGpParamRegisters); ++i) {
    // Check that {params_start} does not overlap with any of the parameter
    // registers, so that we don't overwrite it by accident with the loads
    // below.
    DCHECK_NE(params_start, wasm::kGpParamRegisters[i]);
    __ movq(wasm::kGpParamRegisters[i], MemOperand(params_start, next_offset));
    next_offset += kSystemPointerSize;
  }

  for (size_t i = 0; i < std::size(wasm::kFpParamRegisters); ++i) {
    __ Movsd(wasm::kFpParamRegisters[i], MemOperand(params_start, next_offset));
    next_offset += kDoubleSize;
  }
  DCHECK_EQ(next_offset, stack_params_offset);

  // We do the call without a signature check here, since the wrapper loaded the
  // signature from the same trusted object as the call target to set up the
  // stack layout. We could add a signature hash and pass it through to verify
  // it here, but an attacker that could corrupt the signature could also
  // corrupt that signature hash (which is outside of the sandbox).
  __ CallWasmCodePointerNoSignatureCheck(call_target);

  wrapper_buffer = rcx;
  for (size_t i = 0; i < std::size(wasm::kGpReturnRegisters); ++i) {
    DCHECK_NE(wrapper_buffer, wasm::kGpReturnRegisters[i]);
  }

  __ movq(wrapper_buffer,
          MemOperand(rbp, JSToWasmWrapperFrameConstants::kWrapperBufferOffset));

  __ Movsd(MemOperand(
               wrapper_buffer,
               JSToWasmWrapperFrameConstants::kWrapperBufferFPReturnRegister1),
           wasm::kFpReturnRegisters[0]);
  __ Movsd(MemOperand(
               wrapper_buffer,
               JSToWasmWrapperFrameConstants::kWrapperBufferFPReturnRegister2),
           wasm::kFpReturnRegisters[1]);
  __ movq(MemOperand(
              wrapper_buffer,
              JSToWasmWrapperFrameConstants::kWrapperBufferGPReturnRegister1),
          wasm::kGpReturnRegisters[0]);
  __ movq(MemOperand(
              wrapper_buffer,
              JSToWasmWrapperFrameConstants::kWrapperBufferGPReturnRegister2),
          wasm::kGpReturnRegisters[1]);

  // Call the return value builtin with
  // rax: wasm instance.
  // rbx: the result JSArray for multi-return.
  // rcx: pointer to the byte buffer which contains all parameters.
  if (stack_switch) {
    __ movq(rbx, MemOperand(rbp, WasmJspiFrameConstants::kResultArrayOffset));
    __ movq(rax, MemOperand(rbp, WasmJspiFrameConstants::kImplicitArgOffset));
  } else {
    __ movq(rbx,
            MemOperand(rbp,
                       JSToWasmWrapperFrameConstants::kResultArrayParamOffset));
    __ movq(rax,
            MemOperand(rbp, JSToWasmWrapperFrameConstants::kImplicitArgOffset));
  }
  GetContextFromImplicitArg(masm, rax);
  __ CallBuiltin(Builtin::kJSToWasmHandleReturns);

  Label return_promise;
  if (stack_switch) {
    SwitchBackAndReturnPromise(masm, r8, rdi, mode, &return_promise);
    __ Trap();  // Unreachable.
  }
  __ bind(&suspend);
  __ endbr64();

  __ LeaveFrame(stack_switch ? StackFrame::WASM_JSPI : StackFrame::JS_TO_WASM);
  __ ret(0);

  // Catch handler for the stack-switching wrapper: reject the promise with the
  // thrown exception.
  if (mode == wasm::kPromise) {
    GenerateExceptionHandlingLandingPad(masm, &return_promise);
  }

  // OOL code for handling stack overflow.
  __ bind(&stack_overflow);
  if (stack_switch) {
    __ movq(kContextRegister,
            MemOperand(rbp, WasmJspiFrameConstants::kImplicitArgOffset));
  } else {
    __ movq(kContextRegister,
            MemOperand(rbp, JSToWasmWrapperFrameConstants::kImplicitArgOffset));
  }
  GetContextFromImplicitArg(masm, kContextRegister);
  __ AlignStackPointer();
  __ CallRuntime(Runtime::kThrowStackOverflow);
  __ Trap();
}
}  // namespace

void Builtins::Generate_JSToWasmWrapperAsm(MacroAssembler* masm) {
  JSToWasmWrapperHelper(masm, wasm::kNoPromise);
}

void Builtins::Generate_WasmReturnPromiseOnSuspendAsm(MacroAssembler* masm) {
  JSToWasmWrapperHelper(masm, wasm::kPromise);
}

void Builtins::Generate_JSToWasmStressSwitchStacksAsm(MacroAssembler* masm) {
  JSToWasmWrapperHelper(masm, wasm::kStressSwitch);
}

void Builtins::Generate_WasmToJsWrapperAsm(MacroAssembler* masm) {
  // With V8_X64_16BYTE_STACK_ALIGNMENT_BOOL, the saved FP + GP + signature
  // slots must be even so rsp stays aligned when tail-calling
  // WasmToJsWrapperCSA.
  static_assert(
      !V8_X64_16BYTE_STACK_ALIGNMENT_BOOL ||
      (std::size(wasm::kFpParamRegisters) * (kDoubleSize / kSystemPointerSize) +
       (std::size(wasm::kGpParamRegisters) - 1) + 1) %
              2 ==
          0);
  // Pop the return address into a scratch register and push it later again. The
  // return address has to be on top of the stack after all registers have been
  // pushed, so that the return instruction can find it.
  __ popq(kScratchRegister);

  int required_stack_space = std::size(wasm::kFpParamRegisters) * kDoubleSize;
  __ subq(rsp, Immediate(required_stack_space));
  for (int i = 0; i < static_cast<int>(std::size(wasm::kFpParamRegisters));
       ++i) {
    __ Movsd(MemOperand(rsp, i * kDoubleSize), wasm::kFpParamRegisters[i]);
  }
  // Push the GP registers in reverse order so that they are on the stack like
  // in an array, with the first item being at the lowest address.
  for (size_t i = std::size(wasm::kGpParamRegisters) - 1; i > 0; --i) {
    __ pushq(wasm::kGpParamRegisters[i]);
  }
  // Signature slot.
  __ pushq(rax);
  // Push the return address again.
  __ pushq(kScratchRegister);
  __ TailCallBuiltin(Builtin::kWasmToJsWrapperCSA);
}

void Builtins::Generate_WasmTrapHandlerLandingPad(MacroAssembler* masm) {
  // Push MessageTemplate::kNone as trap reason for WasmTrapHandlerThrowTrap;
  // the runtime will determine the actual trap reason from the trapping
  // instruction.
  if constexpr (ShouldPadArguments(1)) __ PushTaggedStackPadding();
  __ Push(Smi::FromInt(static_cast<int>(MessageTemplate::kNone)));
  __ addq(
      kWasmTrapHandlerFaultAddressRegister,
      Immediate(WasmFrameConstants::kTrappingInstructionReturnAddressOffset));
  __ pushq(kWasmTrapHandlerFaultAddressRegister);
#ifdef V8_ENABLE_CET_SHADOW_STACK
  // This landing pad pushes kWasmTrapHandlerFaultAddressRegister to the stack
  // as a return address, allowing `Isolate::UnwindAndFindHandler` to locate it.
  // However, this creates a mismatch in the return address count between the
  // shadow stack and the real stack. To resolve this, we push a dummy value
  // onto the shadow stack to maintain the correct count. This should be used
  // only for unwinding, not for returning.
  Label push_dummy_on_shadow_stack;
  __ call(&push_dummy_on_shadow_stack);
  __ Trap();  // Unreachable.
  __ bind(&push_dummy_on_shadow_stack);
  // Remove the return address pushed onto the real stack.
  __ addq(rsp, Immediate(kSystemPointerSize));
#endif  // V8_ENABLE_CET_SHADOW_STACK
  __ TailCallBuiltin(Builtin::kWasmTrapHandlerThrowTrap);
}

void Builtins::Generate_WasmSuspend(MacroAssembler* masm) {
  // Set up the stackframe.
  __ EnterFrame(StackFrame::WASM_JSPI);

  Register suspender = rax;

  constexpr int kSpillAreaPadding =
      ArgumentPaddingSlots(TypedFrameConstants::kFixedSlotCountFromFp +
                           WasmJspiFrameConstants::kNumSpillSlots);
  __ AllocateStackSpace(
      (WasmJspiFrameConstants::kNumSpillSlots + kSpillAreaPadding) *
      kSystemPointerSize);
  // Set a sentinel value for the spill slots visited by the GC.
  ResetWasmJspiFrameStackSlots(masm);

  Label resume;
  Register parent = rdx;
  __ LoadProtectedPointerField(
      parent, FieldOperand(suspender, offsetof(WasmSuspenderObject, parent_)));
  Register target_stack = rcx;
  __ movq(target_stack,
          FieldOperand(parent, offsetof(WasmSuspenderObject, stack_)));

  // Switch stacks.
  SwitchStacks(masm, ExternalReference::wasm_suspend_stack(), target_stack,
               &resume, no_reg, {target_stack, suspender, parent});
  __ StoreRootRelative(IsolateData::active_suspender_offset(), parent);
  parent = no_reg;
  __ LoadTaggedField(
      kReturnRegister0,
      FieldOperand(suspender, offsetof(WasmSuspenderObject, promise_)));
  MemOperand GCScanSlotPlace =
      MemOperand(rbp, WasmJspiFrameConstants::kGCScanSlotCountOffset);
  __ Move(GCScanSlotPlace, 0);
  LoadJumpBuffer(masm, target_stack, true);
  __ Trap();
  __ bind(&resume);
  __ endbr64();
  __ LeaveFrame(StackFrame::WASM_JSPI);
  __ ret(0);
}

namespace {
// Resume the suspender stored in the closure. We generate two variants of this
// builtin: the onFulfilled variant resumes execution at the saved PC and
// forwards the value, the onRejected variant throws the value.

void Generate_WasmResumeHelper(MacroAssembler* masm, wasm::OnResume on_resume) {
  __ cmpq(kJavaScriptCallArgCountRegister, Immediate(JSParameterCount(1)));
  __ Check(equal, AbortReason::kJSSignatureMismatch);

  __ EnterFrame(StackFrame::WASM_JSPI);

  Register closure = kJSFunctionRegister;  // rdi

  constexpr int kSpillAreaPadding =
      ArgumentPaddingSlots(TypedFrameConstants::kFixedSlotCountFromFp +
                           WasmJspiFrameConstants::kNumSpillSlots);
  __ AllocateStackSpace(
      (WasmJspiFrameConstants::kNumSpillSlots + kSpillAreaPadding) *
      kSystemPointerSize);
  // Set a sentinel value for the spill slots visited by the GC.
  ResetWasmJspiFrameStackSlots(masm);

  // -------------------------------------------
  // Load suspender from closure.
  // -------------------------------------------
  Register sfi = closure;
  __ LoadTaggedField(
      sfi,
      FieldMemOperand(closure, offsetof(JSFunction, shared_function_info_)));
  Register resume_data = sfi;
  __ LoadTaggedField(resume_data,
                     FieldOperand(sfi, offsetof(SharedFunctionInfo,
                                                untrusted_function_data_)));
  // Already move the suspender in the correct argument register for the C call.
  Register suspender = kCArgRegs[2];
  DCHECK(!AreAliased(suspender, resume_data));
  __ LoadTrustedPointerField(
      suspender,
      FieldOperand(resume_data, offsetof(WasmResumeData, trusted_suspender_)),
      kWasmSuspenderTrustedPointerTag, kScratchRegister);
  closure = no_reg;
  sfi = no_reg;

  // -------------------------------------------
  // Save current state.
  // -------------------------------------------
  Label suspend;
  Register active_stack = r9;
  __ LoadRootRelative(active_stack, IsolateData::active_stack_offset());

  // -------------------------------------------
  // Call the C function.
  // -------------------------------------------
  Register target_stack = rbx;
  __ movq(target_stack,
          FieldOperand(suspender, offsetof(WasmSuspenderObject, stack_)));
  // Preserve kContextRegister across SwitchStacks; the kThrow path passes it to
  // Runtime::kThrow (which needs a valid context for Isolate::Throw/debugger).
  SwitchStacks(masm, ExternalReference::wasm_resume_jspi_stack(), target_stack,
               &suspend, suspender, {target_stack, kContextRegister});
  suspender = no_reg;

  // -------------------------------------------
  // Load state from target jmpbuf (longjmp).
  // -------------------------------------------
  // Move resolved value to return register.
  __ movq(kReturnRegister0, Operand(rbp, 3 * kSystemPointerSize));
  __ Move(MemOperand(rbp, WasmJspiFrameConstants::kGCScanSlotCountOffset), 0);
  if (on_resume == wasm::OnResume::kThrow) {
    // Switch to the target stack without restoring the PC.
    LoadJumpBuffer(masm, target_stack, false);
    // Pop this frame now. The unwinder expects that the first WASM_JSPI
    // frame is the outermost one.
    __ LeaveFrame(StackFrame::WASM_JSPI);
    // Enter an INTERNAL frame so Runtime::kThrow sees a valid frame for
    // WasmReject while keeping WasmToJsWrapper's return PC paired with its
    // frame.
    __ EnterFrame(StackFrame::INTERNAL);
    // Forward the onRejected value to kThrow.
    __ PushArgument(kReturnRegister0);
    __ CallRuntime(Runtime::kThrow);
  } else {
    // Resume the stack normally.
    LoadJumpBuffer(masm, target_stack, true);
  }
  __ Trap();
  __ bind(&suspend);
  __ endbr64();
  __ LoadRoot(kReturnRegister0, RootIndex::kUndefinedValue);
  __ LeaveFrame(StackFrame::WASM_JSPI);
  // Pop receiver + parameter.
  __ ret(2 * kSystemPointerSize);
}
}  // namespace

void Builtins::Generate_WasmResume(MacroAssembler* masm) {
  Generate_WasmResumeHelper(masm, wasm::OnResume::kContinue);
}

void Builtins::Generate_WasmReject(MacroAssembler* masm) {
  Generate_WasmResumeHelper(masm, wasm::OnResume::kThrow);
}

void Builtins::Generate_WasmFXResume(MacroAssembler* masm) {
  // On x64, WasmFX resume is inlined in CodeGenerator (kArchCallWasmFunction).
  __ Trap();
}

void Builtins::Generate_WasmFXResumeThrow(MacroAssembler* masm) {
  __ EnterFrame(StackFrame::WASM_STACK_EXIT);
  Register target_stack = WasmFXResumeThrowDescriptor::GetRegisterParameter(0);
  Register tag = WasmFXResumeThrowDescriptor::GetRegisterParameter(1);
  Register array = WasmFXResumeThrowDescriptor::GetRegisterParameter(2);
  Register trusted_instance_data =
      WasmFXResumeThrowDescriptor::GetRegisterParameter(3);
  Register effect_handlers =
      WasmFXResumeThrowDescriptor::GetRegisterParameter(4);
  // If the target stack is in a suspended state, switch to it and throw the
  // exception from there.
  // If the stack has not been started yet, switching to it is invalid as it
  // does not have a stack entry frame. Instead, retire it and throw the
  // exception from the current stack.
  // Both blocks exit with the arguments of the runtime call pushed on the
  // stack.
  __ cmpq(Operand(target_stack, wasm::kStackFpOffset), Immediate(kNullAddress));
  Label throw_;
  Label retire_and_throw;
  __ j(equal, &retire_and_throw);
  Label return_;
  SwitchStacks(masm, ExternalReference::wasm_resume_wasmfx_stack(),
               target_stack, &return_, effect_handlers,
               {target_stack, tag, array, trusted_instance_data});
  // Switch to the target stack without restoring the PC.
  LoadJumpBuffer(masm, target_stack, false);
  AssertJumpBufferSpAligned(masm);
  // If the target stack was suspended via frameless WasmFXSuspend, its top
  // frame is directly WASM. Push the saved resume PC and enter a
  // WASM_STACK_EXIT frame so Runtime::kWasmThrow sees the WASM frame at its
  // exact resume PC (for GC safepoints and try/catch unwinding). Otherwise
  // (e.g. suspended via WasmFXSwitch), a WASM_STACK_EXIT frame is already on
  // top.
  Label already_exit_frame;
  __ cmpq(MemOperand(rbp, CommonFrameConstants::kContextOrFrameTypeOffset),
          Immediate(StackFrame::TypeToMarker(StackFrame::WASM_STACK_EXIT)));
  __ j(equal, &already_exit_frame);
  if (v8_flags.debug_code) {
    __ cmpq(MemOperand(rbp, CommonFrameConstants::kContextOrFrameTypeOffset),
            Immediate(StackFrame::TypeToMarker(StackFrame::WASM)));
    __ Assert(equal, AbortReason::kStackFrameTypesMustMatch);
  }
  __ pushq(MemOperand(target_stack, wasm::kStackPcOffset));
  __ EnterFrame(StackFrame::WASM_STACK_EXIT);
  if constexpr (ShouldPadArguments(TypedFrameConstants::kFixedSlotCountFromFp +
                                   3)) {
    __ PushTaggedStackPadding();
  }
  __ pushq(tag);
  __ pushq(array);
  __ pushq(trusted_instance_data);
  __ jmp(&throw_);

  __ bind(&already_exit_frame);
  if constexpr (ShouldPadArguments(3)) __ PushTaggedStackPadding();
  __ pushq(tag);
  __ pushq(array);
  __ pushq(trusted_instance_data);
  __ jmp(&throw_);

  __ bind(&retire_and_throw);
  if constexpr (ShouldPadArguments(TypedFrameConstants::kFixedSlotCountFromFp +
                                   3)) {
    __ PushTaggedStackPadding();
  }
  __ pushq(tag);
  __ pushq(array);
  __ pushq(trusted_instance_data);
  {
    FrameScope scope(masm, StackFrame::MANUAL);
    __ PrepareCallCFunction(2);
    __ Move(kCArgRegs[0], ExternalReference::isolate_address());
    __ Move(kCArgRegs[1], target_stack);
    __ CallCFunction(ExternalReference::wasm_retire_stack(), 2);
  }
  __ bind(&throw_);
  // Throw the exception.
  __ Move(kContextRegister, Smi::zero());
  __ CallRuntime(Runtime::kWasmThrow);
  __ Trap();
  __ bind(&return_);
  __ endbr64();
  // Return the arg buffer.
  __ Move(kReturnRegister0, WasmFXReturnDescriptor::GetRegisterParameter(0));
  __ LeaveFrame(StackFrame::WASM_STACK_EXIT);
  static_assert(WasmFXResumeThrowDescriptor::GetStackParameterCount() == 0);
  ReturnFromStackSwitchingBuiltin(masm, Builtin::kWasmFXResumeThrow, 0);
}

void Builtins::Generate_WasmFXResumeThrowRef(MacroAssembler* masm) {
  __ EnterFrame(StackFrame::WASM_STACK_EXIT);
  Register target_stack =
      WasmFXResumeThrowRefDescriptor::GetRegisterParameter(0);
  Register exnref = WasmFXResumeThrowRefDescriptor::GetRegisterParameter(1);
  Register effect_handlers =
      WasmFXResumeThrowRefDescriptor::GetRegisterParameter(2);
  // If the target stack is in a suspended state, switch to it and throw the
  // exception from there.
  // If the stack has not been started yet, switching to it is invalid as it
  // does not have a stack entry frame. Instead, retire it and throw the
  // exception from the current stack.
  __ cmpq(Operand(target_stack, wasm::kStackFpOffset), Immediate(kNullAddress));
  Label retire_and_throw;
  __ j(equal, &retire_and_throw);
  Label return_;
  SwitchStacks(masm, ExternalReference::wasm_resume_wasmfx_stack(),
               target_stack, &return_, effect_handlers, {target_stack, exnref});
  // Switch to the target stack without restoring the PC.
  LoadJumpBuffer(masm, target_stack, false);
  AssertJumpBufferSpAligned(masm);
  // WasmThrowRef expects to be tail-called from a WASM frame with the return
  // address on top of the stack. Leave WASM_STACK_EXIT if present (e.g.
  // suspended via WasmFXSwitch); otherwise (frameless WasmFXSuspend) the top
  // frame is already WASM, so push the saved resume PC as the return address.
  Label leave_exit_frame;
  Label tail_call_throw_ref;
  __ cmpq(MemOperand(rbp, CommonFrameConstants::kContextOrFrameTypeOffset),
          Immediate(StackFrame::TypeToMarker(StackFrame::WASM_STACK_EXIT)));
  __ j(equal, &leave_exit_frame);
  if (v8_flags.debug_code) {
    __ cmpq(MemOperand(rbp, CommonFrameConstants::kContextOrFrameTypeOffset),
            Immediate(StackFrame::TypeToMarker(StackFrame::WASM)));
    __ Assert(equal, AbortReason::kStackFrameTypesMustMatch);
  }
  __ pushq(MemOperand(target_stack, wasm::kStackPcOffset));
  __ jmp(&tail_call_throw_ref);

  __ bind(&leave_exit_frame);
  __ LeaveFrame(StackFrame::WASM_STACK_EXIT);

  __ bind(&tail_call_throw_ref);
  __ Move(WasmThrowRefDescriptor::GetRegisterParameter(0), exnref);
  __ TailCallBuiltin(Builtin::kWasmThrowRef);

  __ bind(&retire_and_throw);
  __ pushq(exnref);
  {
    FrameScope scope(masm, StackFrame::MANUAL);
    __ PrepareCallCFunction(2);
    __ Move(kCArgRegs[0], ExternalReference::isolate_address());
    __ Move(kCArgRegs[1], target_stack);
    __ CallCFunction(ExternalReference::wasm_retire_stack(), 2);
  }
  // Throw the exnref on the current stack. The builtin expects to be called
  // from a wasm frame, so leave this frame first and tail call WasmThrowRef.
  __ Pop(WasmThrowRefDescriptor::GetRegisterParameter(0));
  __ LeaveFrame(StackFrame::WASM_STACK_EXIT);
  __ TailCallBuiltin(Builtin::kWasmThrowRef);
  __ bind(&return_);
  __ endbr64();
  // Return the arg buffer.
  __ Move(kReturnRegister0, WasmFXReturnDescriptor::GetRegisterParameter(0));
  __ LeaveFrame(StackFrame::WASM_STACK_EXIT);
  static_assert(WasmFXResumeThrowRefDescriptor::GetStackParameterCount() == 0);
  ReturnFromStackSwitchingBuiltin(masm, Builtin::kWasmFXResumeThrowRef, 0);
}

void Builtins::Generate_WasmFXSuspend(MacroAssembler* masm) {
  // Frameless stub jumped to directly from a StackFrame::WASM frame (see
  // CodeGenerator::AssembleFramelessWasmFXSuspend). rbp/rsp belong to the
  // caller's WASM frame (no return address pushed; rsp is 16-byte aligned).
  if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    if (v8_flags.debug_code) __ CheckStackAlignment();
  }
  Register tag_index = WasmFXSuspendDescriptor::GetRegisterParameter(0);
  Register cont = WasmFXSuspendDescriptor::GetRegisterParameter(1);
  Register arg_buffer = WasmFXSuspendDescriptor::GetRegisterParameter(2);
  Register resume_pc = WasmFXSuspendDescriptor::ResumePCRegister();
  DCHECK_EQ(cont, rbx);
  DCHECK_EQ(arg_buffer, r15);
  DCHECK_EQ(resume_pc, r12);
#ifdef V8_TARGET_OS_WIN
  DCHECK_EQ(tag_index, r11);
  static_assert(!AreAliased(r11, rbx, r15, r12, kCArgRegs[0], kCArgRegs[1],
                            kCArgRegs[2], kCArgRegs[3], kScratchRegister,
                            kReturnRegister0, rsp, rbp));
#else
  DCHECK_EQ(tag_index, kCArgRegs[4]);
  USE(tag_index);
  static_assert(!AreAliased(rbx, r15, r12, kCArgRegs[0], kCArgRegs[1],
                            kCArgRegs[2], kCArgRegs[3], kCArgRegs[4],
                            kCArgRegs[5], kScratchRegister, kReturnRegister0,
                            rsp, rbp));
#endif

  {
    FrameScope scope(masm, StackFrame::MANUAL);
    // Save the Wasm frame's rsp before PrepareCallCFunction adjusts it, so
    // suspend_wasmfx_stack records the exact Wasm frame SP in from->jmpbuf().
    __ movq(kCArgRegs[1], rsp);
    __ PrepareCallCFunction(7);
    __ Move(kCArgRegs[0], ExternalReference::isolate_address());
    // kCArgRegs[1] already holds the original rsp.
    __ movq(kCArgRegs[2], rbp);
    __ movq(kCArgRegs[3], resume_pc);
#ifdef V8_TARGET_OS_WIN
    __ movq(MemOperand(rsp, 4 * kSystemPointerSize), tag_index);
    __ movq(MemOperand(rsp, 5 * kSystemPointerSize), cont);
    __ movq(MemOperand(rsp, 6 * kSystemPointerSize), arg_buffer);
#else
    // kCArgRegs[4] already holds tag_index.
    __ movq(kCArgRegs[5], cont);
    __ movq(MemOperand(rsp, 0), arg_buffer);
#endif
    // suspend_wasmfx_stack has DisallowGarbageCollection and cannot throw, so
    // skip writing kFastCCallCaller{PC,FP}.
    __ CallCFunction(ExternalReference::wasm_suspend_wasmfx_stack(), 7,
                     SetIsolateDataSlots::kNo);
  }

  // If suspend_wasmfx_stack returned nullptr, no handler matched.
  Register target_stack = rcx;
  __ movq(target_stack, kReturnRegister0);
  Label trap;
  __ testq(target_stack, target_stack);
  __ j(zero, &trap, Label::kNear);

  // Pass the continuation object to the handler's CatchBlockBegin in
  // kReturnRegister0.
  __ movq(kReturnRegister0, cont);

  // Switch stack and jump to the effect handler PC.
  LoadJumpBuffer(masm, target_stack, true);
  __ Trap();

  __ bind(&trap);
  // Push resume_pc as the caller Wasm frame's return address (matching the
  // recorded safepoint and source position, with rsp % 16 == 8) and tail-call
  // the trap builtin. CET shadow stacks are not supported for Wasm stack
  // switching yet (switching stacks never switches SSP), so we do not adjust
  // the shadow stack here or in Generate_WasmFXResumeThrow{,Ref}.
  __ pushq(resume_pc);
  __ TailCallBuiltin(Builtin::kThrowWasmTrapSuspend);
}

void Builtins::Generate_WasmFXSwitch(MacroAssembler* masm) {
  __ EnterFrame(StackFrame::WASM_STACK_EXIT);
  Register tag_index = WasmFXSwitchDescriptor::GetRegisterParameter(0);
  Register cont = WasmFXSwitchDescriptor::GetRegisterParameter(1);
  Register target_stack_reg = WasmFXSwitchDescriptor::GetRegisterParameter(2);
  Register arg_buffer_reg = WasmFXSwitchDescriptor::GetRegisterParameter(3);
  MemOperand sig_op(rbp, 2 * kSystemPointerSize);
  Label resume;
  __ Push(kContextRegister);
  __ Push(MemOperand(target_stack_reg, wasm::StackMemory::arg_buffer_offset()));
  {
    FrameScope scope(masm, StackFrame::MANUAL);
    __ PrepareCallCFunction(9);
#ifdef V8_TARGET_OS_WIN
    __ movq(MemOperand(rsp, 4 * kSystemPointerSize), tag_index);
    __ movq(MemOperand(rsp, 5 * kSystemPointerSize), cont);
    __ movq(MemOperand(rsp, 6 * kSystemPointerSize), target_stack_reg);
    __ movq(MemOperand(rsp, 7 * kSystemPointerSize), arg_buffer_reg);
    __ movq(kScratchRegister, sig_op);
    __ movq(MemOperand(rsp, 8 * kSystemPointerSize), kScratchRegister);
#else
    __ Move(kCArgRegs[4], tag_index);
    __ Move(kCArgRegs[5], cont);
    __ movq(MemOperand(rsp, 0), target_stack_reg);
    __ movq(MemOperand(rsp, kSystemPointerSize), arg_buffer_reg);
    __ movq(kScratchRegister, sig_op);
    __ movq(MemOperand(rsp, 2 * kSystemPointerSize), kScratchRegister);
#endif
    __ Move(kCArgRegs[0], ExternalReference::isolate_address());
    __ Move(kCArgRegs[1], rsp);
    __ Move(kCArgRegs[2], rbp);
    __ leaq(kCArgRegs[3], MemOperand(&resume, 0));
    __ CallCFunction(ExternalReference::wasm_switch_wasmfx_stack(), 9);
  }

  Label ok;
  // Standard JumpIf macro does a 32bit compare, not 64bit.
  __ testq(kReturnRegister0, kReturnRegister0);
  __ j(not_zero, &ok);

  // No handler found.
  __ Drop(1);                // Drop the pushed arg buffer.
  __ Pop(kContextRegister);  // Retrieve saved context.
  __ LeaveFrame(StackFrame::WASM_STACK_EXIT);
  __ TailCallBuiltin(Builtin::kThrowWasmTrapSuspend);

  __ bind(&ok);

  Register target_stack = WasmFXResumeDescriptor::GetRegisterParameter(0);
  __ Move(target_stack, kReturnRegister0);

  Register arg_buffer = WasmFXResumeDescriptor::GetRegisterParameter(1);
  __ Pop(arg_buffer);        // Retrieve pushed arg buffer.
  __ Pop(kScratchRegister);  // Discard saved context.

  DCHECK(!AreAliased(arg_buffer, target_stack, rsp, rbp));
  LoadJumpBuffer(masm, target_stack, true);
  __ Trap();
  __ bind(&resume);
  __ endbr64();
  __ Move(kReturnRegister0, WasmFXResumeDescriptor::GetRegisterParameter(1));
  __ LeaveFrame(StackFrame::WASM_STACK_EXIT);
  ReturnFromStackSwitchingBuiltin(
      masm, Builtin::kWasmFXSwitch,
      AddArgumentPaddingSlots(
          WasmFXSwitchDescriptor::GetStackParameterCount()) *
          kSystemPointerSize);
}

void Builtins::Generate_WasmFXReturn(MacroAssembler* masm) {
  Register arg_buffer = WasmFXReturnDescriptor::GetRegisterParameter(0);
  Register active_stack = rbx;
  DCHECK_NE(arg_buffer, active_stack);
  __ LoadRootRelative(active_stack, IsolateData::active_stack_offset());
  Register parent = rcx;
  DCHECK_NE(arg_buffer, parent);
  __ Move(parent, MemOperand(active_stack, wasm::kStackParentOffset));
  SwitchStacks(masm, ExternalReference::wasm_return_wasmfx_stack(), parent,
               nullptr, no_reg, {parent, arg_buffer});
  LoadJumpBuffer(masm, parent, true);
  __ Trap();
}

void Builtins::Generate_WasmOnStackReplace(MacroAssembler* masm) {
  MemOperand OSRTargetSlot(rbp, -wasm::kOSRTargetOffset);
  __ movq(kScratchRegister, OSRTargetSlot);
  __ Move(OSRTargetSlot, 0);
  __ jmp(kScratchRegister);
}

namespace {
static constexpr Register kOldSPRegister = r12;

void SwitchToTheCentralStackIfNeeded(MacroAssembler* masm,
                                     int r12_stack_slot_index) {
  using ER = ExternalReference;

  // Store r12 value on the stack to restore on exit from the builtin.
  __ movq(ExitFrameStackSlotOperand(r12_stack_slot_index * kSystemPointerSize),
          r12);

  // kOldSPRegister used as a switch flag, if it is zero - no switch performed
  // if it is not zero, it contains old sp value.
  __ Move(kOldSPRegister, 0);

  // Using arg1-2 regs as temporary registers, because they will be rewritten
  // before exiting to native code anyway.
  DCHECK(
      !AreAliased(kCArgRegs[0], kCArgRegs[1], kOldSPRegister, rax, rbx, r15));

  Label do_not_need_to_switch;
  __ cmpb(__ AsMemOperand(IsolateFieldId::kIsOnCentralStackFlag), Immediate(0));
  __ j(not_zero, &do_not_need_to_switch);

  // Perform switching to the central stack.

  __ movq(kOldSPRegister, rsp);

  static constexpr Register argc_input = rax;
  Register central_stack_sp = kCArgRegs[1];
  DCHECK(!AreAliased(central_stack_sp, argc_input));
  {
    FrameScope scope(masm, StackFrame::MANUAL);
    __ pushq(argc_input);

    __ Move(kCArgRegs[0], ER::isolate_address());
    __ Move(kCArgRegs[1], kOldSPRegister);
    __ PrepareCallCFunction(2);
    __ CallCFunction(ER::wasm_switch_to_the_central_stack(), 2,
                     SetIsolateDataSlots::kNo);
    __ movq(central_stack_sp, kReturnRegister0);

    __ popq(argc_input);
  }

  static constexpr int kReturnAddressSlotOffset = 1 * kSystemPointerSize;
  __ subq(central_stack_sp, Immediate(kReturnAddressSlotOffset));
  __ movq(rsp, central_stack_sp);
  // rsp should be aligned by 16 bytes,
  // but it is not guaranteed for stored SP.
  __ AlignStackPointer();

#ifdef V8_TARGET_OS_WIN
  // When we switch stack we leave home space allocated on the old stack.
  // Allocate home space on the central stack to prevent stack corruption.
  __ subq(rsp, Immediate(kWindowsHomeStackSlots * kSystemPointerSize));
#endif  // V8_TARGET_OS_WIN

  // Update the sp saved in the frame.
  // It will be used to calculate the callee pc during GC.
  // The pc is going to be on the new stack segment, so rewrite it here.
  __ movq(Operand(rbp, ExitFrameConstants::kSPOffset), rsp);

  __ bind(&do_not_need_to_switch);
}

void SwitchFromTheCentralStackIfNeeded(MacroAssembler* masm,
                                       int r12_stack_slot_index) {
  using ER = ExternalReference;

  Label no_stack_change;
  __ Cmpq(kOldSPRegister, 0);
  __ j(equal, &no_stack_change);
  __ movq(rsp, kOldSPRegister);

  {
    FrameScope scope(masm, StackFrame::MANUAL);
    __ pushq(kReturnRegister0);
    __ pushq(kReturnRegister1);

    __ Move(kCArgRegs[0], ER::isolate_address());
    __ PrepareCallCFunction(1);
    __ CallCFunction(ER::wasm_switch_from_the_central_stack(), 1,
                     SetIsolateDataSlots::kNo);

    __ popq(kReturnRegister1);
    __ popq(kReturnRegister0);
  }

  __ bind(&no_stack_change);

  // Restore previous value of r12.
  __ movq(r12,
          ExitFrameStackSlotOperand(r12_stack_slot_index * kSystemPointerSize));
}

}  // namespace

#endif  // V8_ENABLE_WEBASSEMBLY

void Builtins::Generate_CEntry(MacroAssembler* masm, int result_size,
                               ArgvMode argv_mode, bool builtin_exit_frame,
                               bool switch_to_central_stack) {
  CHECK(result_size == 1 || result_size == 2);

  using ER = ExternalReference;

  // TODO(422994386): At the moment, all C++ code expects to run unsandboxed.
  // In the future, we should be able to also run C++ builtins and runtime
  // functions in sandboxed execution mode. At that point, we'll either need a
  // dedicated CEntry variants for switching out of sandboxed execution mode or
  // we'll need to perform the mode switch at the start of the CPP function.
  // The latter is only possible if we do not want/need to eventually require
  // going through dedicated trampoline builtins for switching the sandboxing
  // mode, so that needs to be taken into account.
  __ ExitSandbox();
  // This builtins transitions out of sandboxed execution mode.
  __ SetSandboxingModeForCurrentBuiltin(CodeSandboxingMode::kUnsandboxed);

  // rax: number of arguments including receiver
  // rbx: pointer to C function  (C callee-saved)
  // rbp: frame pointer of calling JS frame (restored after C call)
  // rsp: stack pointer  (restored after C call)
  // rsi: current context (restored)
  //
  // If argv_mode == ArgvMode::kRegister:
  // r15: pointer to the first argument

  const int kSwitchToTheCentralStackSlots = switch_to_central_stack ? 1 : 0;
#ifdef V8_TARGET_OS_WIN
  // Windows 64-bit ABI only allows a single-word to be returned in register
  // rax. Larger return sizes must be written to an address passed as a hidden
  // first argument.
  static constexpr int kMaxRegisterResultSize = 1;
  const int kReservedStackSlots = kSwitchToTheCentralStackSlots +
      (result_size <= kMaxRegisterResultSize ? 0 : result_size);
#else
  // Simple results are returned in rax, and a struct of two pointers are
  // returned in rax+rdx.
  static constexpr int kMaxRegisterResultSize = 2;
  const int kReservedStackSlots = kSwitchToTheCentralStackSlots;
  CHECK_LE(result_size, kMaxRegisterResultSize);
#endif  // V8_TARGET_OS_WIN
#if V8_ENABLE_WEBASSEMBLY
  const int kR12SpillSlot = kReservedStackSlots - 1;
#endif  // V8_ENABLE_WEBASSEMBLY

  __ EnterExitFrame(kReservedStackSlots, builtin_exit_frame
                                             ? StackFrame::BUILTIN_EXIT
                                             : StackFrame::EXIT);

  // For --prof, see TickSample::kIncludeCEntryFrame.
  __ movq(__ AsMemOperand(IsolateFieldId::kCFunction), rbx);

  // Set up argv in a callee-saved register. It is reused below so it must be
  // retained across the C call. In case of ArgvMode::kRegister, r15 has
  // already been set by the caller.
  static constexpr Register kArgvRegister = r15;
  if (argv_mode == ArgvMode::kStack) {
    int offset =
        StandardFrameConstants::kFixedFrameSizeAboveFp - kReceiverOnStackSize;
    __ leaq(kArgvRegister,
            Operand(rbp, rax, times_system_pointer_size, offset));
    if constexpr (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      if (v8_flags.debug_code) {
        // 16-byte stack alignment: verify that the caller pushed the {argc}
        // stack slots (rax counts all of them, including the receiver)
        // starting from a 16-byte aligned rsp, with one padding slot above
        // them when {argc} is odd.
        __ movl(kScratchRegister, rax);
        __ andl(kScratchRegister, Immediate(1));
        __ leaq(kScratchRegister,
                Operand(kArgvRegister, kScratchRegister,
                        times_system_pointer_size, kSystemPointerSize));
        __ testq(kScratchRegister, Immediate(2 * kSystemPointerSize - 1));
        __ Check(zero, AbortReason::kUnexpectedStackPointer);
      }
    }
  }

  // rbx: pointer to builtin function  (C callee-saved).
  // rbp: frame pointer of exit frame  (restored after C call).
  // rsp: stack pointer (restored after C call).
  // rax: number of arguments including receiver
  // r15: argv pointer (C callee-saved).

#if V8_ENABLE_WEBASSEMBLY
  if (switch_to_central_stack) {
    SwitchToTheCentralStackIfNeeded(masm, kR12SpillSlot);
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  // Check stack alignment.
  if (v8_flags.debug_code) {
    __ CheckStackAlignment();
  }

  // Call C function. The arguments object will be created by stubs declared by
  // DECLARE_RUNTIME_FUNCTION().
  if (result_size <= kMaxRegisterResultSize) {
    // Pass a pointer to the Arguments object as the first argument.
    // Return result in single register (rax), or a register pair (rax, rdx).
    __ movq(kCArgRegs[0], rax);            // argc.
    __ movq(kCArgRegs[1], kArgvRegister);  // argv.
    __ Move(kCArgRegs[2], ER::isolate_address());
  } else {
#ifdef V8_TARGET_OS_WIN
    DCHECK_LE(result_size, 2);
    // Pass a pointer to the result location as the first argument.
    __ leaq(kCArgRegs[0], ExitFrameStackSlotOperand(0 * kSystemPointerSize));
    // Pass a pointer to the Arguments object as the second argument.
    __ movq(kCArgRegs[1], rax);            // argc.
    __ movq(kCArgRegs[2], kArgvRegister);  // argv.
    __ Move(kCArgRegs[3], ER::isolate_address());
#else
    UNREACHABLE();
#endif  // V8_TARGET_OS_WIN
  }

  // If ArgvMode::kStack, argc is needed after the call to drop the arguments
  // (and any padding slot) from the caller's stack, so it must be retained
  // across the call in a callee-saved register. rax is clobbered by the
  // result. argv has already been passed to the C function, so its register
  // can be reused (cf. x22 on arm64).
  static constexpr Register kArgcRegister = r15;
  static_assert(kArgcRegister == kArgvRegister);
  if (argv_mode == ArgvMode::kStack) {
    __ movq(kArgcRegister, rax);
  }
  __ call(rbx);

#ifdef V8_TARGET_OS_WIN
  if (result_size > kMaxRegisterResultSize) {
    // Read result values stored on stack.
    DCHECK_EQ(result_size, 2);
    __ movq(kReturnRegister0,
            ExitFrameStackSlotOperand(0 * kSystemPointerSize));
    __ movq(kReturnRegister1,
            ExitFrameStackSlotOperand(1 * kSystemPointerSize));
  }
#endif  // V8_TARGET_OS_WIN

  // Result is in rax or rdx:rax - do not destroy these registers!

  // Check result for exception sentinel.
  Label exception_returned;
  // The returned value may be a trusted object, living outside of the main
  // pointer compression cage, so we need to use full pointer comparison here.
  __ CompareRoot(rax, RootIndex::kException, ComparisonMode::kFullPointer);
  __ j(equal, &exception_returned);

#if V8_ENABLE_WEBASSEMBLY
  if (switch_to_central_stack) {
    SwitchFromTheCentralStackIfNeeded(masm, kR12SpillSlot);
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  // Check that there is no exception, otherwise we
  // should have returned the exception sentinel.
  if (v8_flags.debug_code) {
    Label okay;
    __ LoadRoot(kScratchRegister, RootIndex::kTheHoleValue);
    __ cmp_tagged(kScratchRegister,
                  __ AsMemOperand(IsolateFieldId::kException));
    __ j(equal, &okay, Label::kNear);
    __ int3();
    __ bind(&okay);
  }

  __ LeaveExitFrame();
  if (argv_mode == ArgvMode::kStack) {
    // Drop arguments and the receiver from the caller stack. With 16-byte
    // stack alignment, DropArguments() also drops the padding slot the caller
    // pushed above the arguments when {argc} is odd.
    __ DropArguments(kArgcRegister, rcx);
  }
  __ EnterSandbox();
  __ AssertFPCRState();
  __ ret(0);

  // Handling of exception.
  __ bind(&exception_returned);

  // Ask the runtime for help to determine the handler. This will set rax to
  // contain the current exception, don't clobber it.
  ER find_handler = ER::Create(Runtime::kUnwindAndFindExceptionHandler);
  {
    FrameScope scope(masm, StackFrame::MANUAL);
    __ Move(kCArgRegs[0], 0);  // argc.
    __ Move(kCArgRegs[1], 0);  // argv.
    __ Move(kCArgRegs[2], ER::isolate_address());
    __ PrepareCallCFunction(3);
    __ CallCFunction(find_handler, 3, SetIsolateDataSlots::kNo);
  }

#ifdef V8_ENABLE_CET_SHADOW_STACK
  // Drop frames from the shadow stack.
  __ movq(rcx, __ AsMemOperand(IsolateFieldId::kNumFramesAbovePendingHandler));
  __ IncsspqIfSupported(rcx, kScratchRegister);
#endif  // V8_ENABLE_CET_SHADOW_STACK

  __ EnterSandbox();

  // Retrieve the handler context, SP and FP.
  __ movq(rsi, __ AsMemOperand(IsolateFieldId::kPendingHandlerContext));
  __ movq(rsp, __ AsMemOperand(IsolateFieldId::kPendingHandlerSP));
  __ movq(rbp, __ AsMemOperand(IsolateFieldId::kPendingHandlerFP));

  // If the handler is a JS frame, restore the context to the frame. Note that
  // the context will be set to (rsi == 0) for non-JS frames.
  Label skip;
  __ testq(rsi, rsi);
  __ j(zero, &skip, Label::kNear);
  __ movq(Operand(rbp, StandardFrameConstants::kContextOffset), rsi);
  __ bind(&skip);

  // Clear c_entry_fp, like we do in `LeaveExitFrame`.
  __ Move(__ AsMemOperand(IsolateFieldId::kCEntryFP), 0);

  // Compute the handler entry address and jump to it.
  __ movq(rdi, __ AsMemOperand(IsolateFieldId::kPendingHandlerEntrypoint));
  __ jmp(rdi);
}

#if V8_ENABLE_WEBASSEMBLY
void Builtins::Generate_WasmHandleStackOverflow(MacroAssembler* masm) {
  using ER = ExternalReference;
  Register frame_base = WasmHandleStackOverflowDescriptor::FrameBaseRegister();
  Register gap = WasmHandleStackOverflowDescriptor::GapRegister();
  Register parameter_slots_size =
      WasmHandleStackOverflowDescriptor::ParameterSlotsSizeRegister();
  {
    DCHECK_NE(kCArgRegs[1], frame_base);
    DCHECK_NE(kCArgRegs[3], frame_base);
#ifdef V8_TARGET_OS_WIN
    Register old_fp = rdi;
    Register params_size = rsi;
    __ movq(old_fp, rbp);
    __ movq(params_size, parameter_slots_size);
    __ movq(kCArgRegs[3], gap);
    __ movq(kCArgRegs[1], rsp);
    __ movq(kCArgRegs[2], frame_base);
    __ subq(kCArgRegs[2], kCArgRegs[1]);
#else
    __ movq(kCArgRegs[5], parameter_slots_size);
    __ movq(kCArgRegs[3], gap);
    __ movq(kCArgRegs[1], rsp);
    __ movq(kCArgRegs[2], frame_base);
    __ subq(kCArgRegs[2], kCArgRegs[1]);
    __ movq(kCArgRegs[4], rbp);
#endif
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ pushq(kCArgRegs[3]);
    __ PrepareCallCFunction(6);
    // On windows put the arguments on the stack (PrepareCallCFunction
    // has created space for this).
#ifdef V8_TARGET_OS_WIN
    __ movq(Operand(rsp, 4 * kSystemPointerSize), old_fp);
    __ movq(Operand(rsp, 5 * kSystemPointerSize), params_size);
#endif
    __ Move(kCArgRegs[0], ER::isolate_address());
    __ CallCFunction(ER::wasm_grow_stack(), 6);
    __ popq(gap);
    DCHECK_NE(kReturnRegister0, gap);
  }
  Label call_runtime;
  // wasm_grow_stack returns zero if it cannot grow a stack.
  __ testq(kReturnRegister0, kReturnRegister0);
  __ j(zero, &call_runtime, Label::kNear);
  // Calculate old FP - SP offset to adjust FP accordingly to new SP.
  __ subq(rbp, rsp);
  __ addq(rbp, kReturnRegister0);
  __ movq(rsp, kReturnRegister0);
  __ ret(0);

  // If wasm_grow_stack returns zero, interruption or stack overflow
  // should be handled by runtime call.
  {
    __ bind(&call_runtime);
    __ movq(kWasmImplicitArgRegister,
            MemOperand(rbp, WasmFrameConstants::kWasmInstanceDataOffset));
    __ LoadTaggedField(
        kContextRegister,
        FieldOperand(kWasmImplicitArgRegister,
                     WasmTrustedInstanceData::kNativeContextOffset));
    FrameScope scope(masm, StackFrame::MANUAL);
    __ EnterFrame(StackFrame::INTERNAL);
    __ SmiTag(gap);
    __ PushArgument(gap);
    __ CallRuntime(Runtime::kWasmStackGuard);
    __ LeaveFrame(StackFrame::INTERNAL);
    __ ret(0);
  }
}

void Builtins::Generate_WasmReturnFromSegment(MacroAssembler* masm) {
  RegList gp_saves;
  for (Register r : wasm::kGpReturnRegisters) gp_saves.set(r);
  DoubleRegList fp_saves;
  for (XMMRegister r : wasm::kFpReturnRegisters) fp_saves.set(r);

  __ PushAll(gp_saves);
  __ PushAll(fp_saves, kSimd128Size);

  {
    FrameScope scope(masm, StackFrame::MANUAL);
    int saved_size =
        gp_saves.Count() * kSystemPointerSize + fp_saves.Count() * kSimd128Size;
    __ leaq(kCArgRegs[1], Operand(rsp, saved_size));
    __ PrepareCallCFunction(2);
    __ LoadAddress(kCArgRegs[0], ExternalReference::isolate_address());
    __ CallCFunction(ExternalReference::wasm_shrink_stack(), 2);
  }
  __ movq(rbp, kReturnRegister0);

  __ PopAll(fp_saves, kSimd128Size);
  __ PopAll(gp_saves);

  __ movq(rsp, rbp);
  __ popq(rbp);
  __ ret(0);
}
#endif  // V8_ENABLE_WEBASSEMBLY

void Builtins::Generate_DoubleToI(MacroAssembler* masm) {
  Label check_negative, process_64_bits, done;

  // Account for return address and saved regs.
  const int kArgumentOffset = 4 * kSystemPointerSize;

  MemOperand mantissa_operand(MemOperand(rsp, kArgumentOffset));
  MemOperand exponent_operand(
      MemOperand(rsp, kArgumentOffset + kDoubleSize / 2));

  // The result is returned on the stack.
  MemOperand return_operand = mantissa_operand;

  Register scratch1 = rbx;

  // Since we must use rcx for shifts below, use some other register (rax)
  // to calculate the result if ecx is the requested return register.
  Register result_reg = rax;
  // Save ecx if it isn't the return register and therefore volatile, or if it
  // is the return register, then save the temp register we use in its stead
  // for the result.
  Register save_reg = rax;
  __ pushq(rcx);
  __ pushq(scratch1);
  __ pushq(save_reg);

  __ movl(scratch1, mantissa_operand);
  __ Movsd(kScratchDoubleReg, mantissa_operand);
  __ movl(rcx, exponent_operand);

  __ andl(rcx, Immediate(HeapNumber::kExponentMask));
  __ shrl(rcx, Immediate(HeapNumber::kExponentShift));
  __ leal(result_reg, MemOperand(rcx, -HeapNumber::kExponentBias));
  __ cmpl(result_reg, Immediate(HeapNumber::kMantissaBits));
  __ j(below, &process_64_bits, Label::kNear);

  // Result is entirely in lower 32-bits of mantissa
  int delta =
      HeapNumber::kExponentBias + base::Double::kPhysicalSignificandSize;
  __ subl(rcx, Immediate(delta));
  __ xorl(result_reg, result_reg);
  __ cmpl(rcx, Immediate(31));
  __ j(above, &done, Label::kNear);
  __ shll_cl(scratch1);
  __ jmp(&check_negative, Label::kNear);

  __ bind(&process_64_bits);
  __ Cvttsd2siq(result_reg, kScratchDoubleReg);
  __ jmp(&done, Label::kNear);

  // If the double was negative, negate the integer result.
  __ bind(&check_negative);
  __ movl(result_reg, scratch1);
  __ negl(result_reg);
  __ cmpl(exponent_operand, Immediate(0));
  __ cmovl(greater, result_reg, scratch1);

  // Restore registers
  __ bind(&done);
  __ movl(return_operand, result_reg);
  __ popq(save_reg);
  __ popq(scratch1);
  __ popq(rcx);
  __ ret(0);
}

// TODO(jgruber): Instead of explicitly setting up implicit_args_ on the stack
// in CallApiCallback, we could use the calling convention to set up the stack
// correctly in the first place.
//
// TODO(jgruber): I suspect that most of CallApiCallback could be implemented
// as a C++ trampoline, vastly simplifying the assembly implementation.

void Builtins::Generate_CallApiCallbackImpl(MacroAssembler* masm,
                                            CallApiCallbackMode mode) {
  // ----------- S t a t e -------------
  // CallApiCallbackMode::kOptimizedNoProfiling/kOptimized modes:
  //  -- rdx                 : api function address
  // Both modes:
  //  -- rcx                 : arguments count (not including the receiver)
  //  -- rbx                 : FunctionTemplateInfo
  //  -- rsi                 : context
  //  -- rsp[0]              : return address
  //  -- rsp[8]              : argument 0 (receiver)
  //  -- rsp[16]             : argument 1
  //  -- ...
  //  -- rsp[argc * 8]       : argument (argc - 1)
  //  -- rsp[(argc + 1) * 8] : argument argc
  // -----------------------------------

  Register function_callback_info_arg = kCArgRegs[0];

  Register api_function_address = no_reg;
  Register argc = no_reg;
  Register func_templ = no_reg;
  Register topmost_script_having_context = no_reg;
  Register scratch = rax;
  Register scratch2 = no_reg;

  switch (mode) {
    case CallApiCallbackMode::kGeneric:
      scratch2 = r9;
      argc = CallApiCallbackGenericDescriptor::ActualArgumentsCountRegister();
      topmost_script_having_context = CallApiCallbackGenericDescriptor::
          TopmostScriptHavingContextRegister();
      func_templ =
          CallApiCallbackGenericDescriptor::FunctionTemplateInfoRegister();
      break;

    case CallApiCallbackMode::kOptimizedNoProfiling:
    case CallApiCallbackMode::kOptimized:
      // Caller context is always equal to current context because we don't
      // inline Api calls cross-context.
      topmost_script_having_context = kContextRegister;
      api_function_address =
          CallApiCallbackOptimizedDescriptor::ApiFunctionAddressRegister();
      argc = CallApiCallbackOptimizedDescriptor::ActualArgumentsCountRegister();
      func_templ =
          CallApiCallbackOptimizedDescriptor::FunctionTemplateInfoRegister();
      break;
  }
  DCHECK(!AreAliased(api_function_address, topmost_script_having_context, argc,
                     func_templ, scratch, scratch2, kScratchRegister));

  using FCA = FunctionCallbackArguments;
  using ER = ExternalReference;
  using FC = ApiCallbackExitFrameConstants;

  static_assert(FCA::kApiArgsLength == 4);
  static_assert(FCA::ApiArgIndex(FCA::kTargetIndex) == 3);
  static_assert(FCA::ApiArgIndex(FCA::kContextIndex) == 2);
  static_assert(FCA::ApiArgIndex(FCA::kReturnValueIndex) == 1);
  static_assert(FCA::ApiArgIndex(FCA::kIsolateIndex) == 0);

  // Set up v8::FunctionCallbackInfo's Api arguments on the stack as follows:
  //
  //  Current state            |  Target state
  // --------------------------+--------------------------------------------
  //                           |  ...    JS arguments
  //                           |  sp[5]: receiver        <- kReceiverIndex
  //                           |  sp[4]: target          <- kTargetIndex
  //                           |  sp[3]: context         <- kContextIndex
  //  ...    JS arguments      |  sp[2]: undefined       <- kReturnValueIndex
  //  sp[1]: receiver          |  sp[1]: isolate         <- kIsolateIndex
  //  sp[0]: return address    |  sp[0]: return address
  //

  __ StoreRootRelative(IsolateData::topmost_script_having_context_offset(),
                       topmost_script_having_context);

  __ PopReturnAddressTo(scratch);
  __ LoadAddress(kScratchRegister, ER::isolate_address());
  __ Push(func_templ);                      // kTargetIndex
  __ Push(kContextRegister);                // kContextIndex
  __ PushRoot(RootIndex::kUndefinedValue);  // kReturnValueIndex
  __ Push(kScratchRegister);                // kIsolateIndex
  __ PushReturnAddressFrom(scratch);

  if (mode == CallApiCallbackMode::kGeneric) {
    api_function_address = ReassignRegister(topmost_script_having_context);

    __ LoadExternalPointerField(
        api_function_address,
        FieldOperand(func_templ, offsetof(FunctionTemplateInfo, callback_)),
        kFunctionTemplateInfoCallbackTag, scratch);
  }

  __ EnterExitFrame(FC::getExtraSlotsCountFrom<ExitFrameConstants>(),
                    StackFrame::API_CALLBACK_EXIT);

  Operand argc_operand = Operand(rbp, FC::kFCIArgcOffset);
  {
    ASM_CODE_COMMENT_STRING(masm, "Initialize v8::FunctionCallbackInfo");
    // kArgcIndex
    // TODO(ishell): pass JSParameterCount(argc) to simplify things on the
    // caller end.
    __ movq(argc_operand, argc);
  }

  __ RecordComment("v8::FunctionCallback's argument.");
  __ leaq(function_callback_info_arg,
          Operand(rbp, FC::kFunctionCallbackInfoOffset));

  DCHECK(!AreAliased(api_function_address, function_callback_info_arg));

  ExternalReference thunk_ref = ER::invoke_function_callback(mode);
  Register no_thunk_arg = no_reg;

  Operand return_value_operand = Operand(rbp, FC::kReturnValueOffset);
  constexpr int kSlotsToDropOnReturn =
      FC::kFunctionCallbackInfoApiArgsLength + kJSArgcReceiverSlots;

  const bool with_profiling =
      mode != CallApiCallbackMode::kOptimizedNoProfiling;
  const bool handle_interceptor_result = false;
  CallApiFunctionAndReturn(masm, with_profiling, api_function_address,
                           thunk_ref, no_thunk_arg, kSlotsToDropOnReturn,
                           &argc_operand, return_value_operand,
                           handle_interceptor_result);
}

void Builtins::Generate_CallApiAccessorImpl(MacroAssembler* masm,
                                            bool for_interceptor,
                                            bool for_setter) {
  // ----------- S t a t e -------------
  //  -- rsi                 : context
  //  -- rdi (rcx on Win)    : name
  // With V8_X64_16BYTE_STACK_ALIGNMENT_BOOL:
  //  -- sp[4]               : value (only for setter case)
  //  -- sp[3]               : should_throw_on_error (only for setter case)
  //  -- sp[2]               : holder
  //  -- sp[1]               : accessor info / interceptor info
  //  -- sp[0]               : return address
  // Without V8_X64_16BYTE_STACK_ALIGNMENT_BOOL:
  //  -- rbx                 : accessor info / interceptor info
  //  -- sp[3]               : value (only for setter case)
  //  -- sp[2]               : should_throw_on_error (only for setter case)
  //  -- sp[1]               : holder
  //  -- sp[0]               : return address
  // -----------------------------------

  Register name_arg = no_reg;
  Register value_arg = no_reg;
  Register property_callback_info_arg = no_reg;

#if V8_X64_16BYTE_STACK_ALIGNMENT_BOOL
  Register callback = rbx;
#else
  Register callback = CallApiGetterDescriptor::CallbackRegister();
  // All variants pass callback in the same register.
  CHECK_EQ(callback, CallApiSetterDescriptor::CallbackRegister());
#endif
  Register scratch = rax;

  if (for_setter) {
    // Setter(Local<Name>, Local<Value>, const PropertyCallbackInfo<void>&);
    name_arg = kCArgRegs[0];
    value_arg = kCArgRegs[1];  // Will be initialized right before the call.
    property_callback_info_arg = kCArgRegs[2];
  } else {
    // Getter(Local<Name>, const PropertyCallbackInfo<void>&);
    name_arg = kCArgRegs[0];
    property_callback_info_arg = kCArgRegs[1];
  }

  // |name| is already in the required register.
  CHECK_EQ(name_arg, CallApiGetterDescriptor::NameRegister());
  CHECK_EQ(name_arg, CallApiSetterDescriptor::NameRegister());

  // |callback| is allowed to clash with |value_arg| because the latter
  // will be used only after the former is no longer necessary.
  DCHECK(!AreAliased(name_arg, value_arg, property_callback_info_arg,  // C args
                     callback, scratch, kScratchRegister));

  using PCA = PropertyCallbackArguments;
  using ER = ExternalReference;
  using FC = ApiAccessorExitFrameConstants;

  static_assert(PCA::kSetterApiArgsLength == 6);
  static_assert(PCA::ApiArgIndex(PCA::kValueIndex) == 5);
  static_assert(PCA::ApiArgIndex(PCA::kShouldThrowOnErrorIndex) == 4);

  static_assert(PCA::kGetterApiArgsLength == 4);
  static_assert(PCA::ApiArgIndex(PCA::kHolderIndex) == 3);
  static_assert(PCA::ApiArgIndex(PCA::kCallbackInfoIndex) == 2);
  static_assert(PCA::ApiArgIndex(PCA::kReturnValueIndex) == 1);
  static_assert(PCA::ApiArgIndex(PCA::kIsolateIndex) == 0);

  // Set up v8::PropertyCallbackInfo's arguments on the stack as follows
  // (with V8_X64_16BYTE_STACK_ALIGNMENT_BOOL, callback info is already passed
  // on the stack at sp[1], shifting incoming stack indices up by 1):
  //
  //  Current state            |  Target state
  // --------------------------+--------------------------------------------
  //                           |  ...
  //                           |  sp[6]: value (setter)  <- kValueIndex
  //                           |  sp[5]: throw? (setter) <- kShouldThrow..Index
  //  ...                      |  sp[4]: holder          <- kHolderIndex
  //  sp[3]: value (setter)    |  sp[3]: callback info   <- kCallbackInfoIndex
  //  sp[2]: throw? (setter)   |  sp[2]: undefined       <- kReturnValueIndex
  //  sp[1]: holder            |  sp[1]: isolate         <- kIsolateIndex
  //  sp[0]: return address    |  sp[0]: return address
  //

  RootIndex default_value =
      for_setter ? RootIndex::kTrueValue : RootIndex::kUndefinedValue;

  static_assert(
      !ShouldPadArguments(CallApiGetterDescriptor::GetStackParameterCount()));
  static_assert(
      !ShouldPadArguments(CallApiSetterDescriptor::GetStackParameterCount()));

  __ PopReturnAddressTo(scratch);
  __ LoadAddress(kScratchRegister, ER::isolate_address());
#if V8_X64_16BYTE_STACK_ALIGNMENT_BOOL
  // Callback info was passed on the stack below holder to keep the stack
  // parameter count even; load it so we can read the C++ function pointer.
  __ movq(callback, Operand(rsp, 0));  // kCallbackInfoIndex
#else
  __ Push(callback);  // kCallbackInfoIndex
#endif
  __ PushRoot(default_value);  // kReturnValueIndex
  __ Push(kScratchRegister);   // kIsolateIndex
  __ PushReturnAddressFrom(scratch);

  // Context register must not clash with the registers used so far.
  DCHECK(!AreAliased(kContextRegister, name_arg, callback, scratch));

  __ EnterExitFrame(FC::getExtraSlotsCountFrom<ExitFrameConstants>(),
                    StackFrame::API_NAMED_ACCESSOR_EXIT);

  // At this point the context register is allowed to be corrupted, it will
  // be restored by LeaveExitFrame.
  if (v8_flags.debug_code) {
    __ movq(kContextRegister, Immediate(static_cast<int32_t>(kZapValue)));
  }

  {
    ASM_CODE_COMMENT_STRING(masm, "Initialize v8::PropertyCallbackInfo");
    // kPropertyKeyIndex
    __ movq(Operand(rbp, FC::kPropertyKeyOffset), name_arg);

    // The context register (rsi) might overlap with property_callback_info_arg
    // but the context value has been saved in EnterExitFrame and thus it could
    // be used to pass arguments.
    // property_callback_info_arg = v8::PropertyCallbackInfo&
    __ leaq(property_callback_info_arg,
            Operand(rbp, FC::kPropertyCallbackInfoOffset));
  }

  DCHECK(!AreAliased(name_arg, value_arg, property_callback_info_arg,  // C args
                     callback, scratch));

#ifdef V8_ENABLE_DIRECT_HANDLE
  // name_arg = Local<Name>(name), name value was pushed to GC-ed stack space.
  // |name_arg| is already initialized above.

  if (for_setter) {
    // value_arg = Local<Value>(value), the value was passed to the builtin
    // on GC-ed stack, load it from there.
    __ movq(value_arg, Operand(rbp, FC::kValueOffset));
  }
#else
  // name_arg = Local<Name>(&name), which is &args_array[kPropertyKeyIndex].
  static_assert(PCA::kPropertyKeyIndex == 0);
  __ movq(name_arg, property_callback_info_arg);

  if (for_setter) {
    // value_arg = Local<Value>(&value), which is &args_[kValueIndex].
    static_assert(PCA::kValueIndex != 0);
    __ leaq(value_arg, Operand(property_callback_info_arg,
                               PCA::kValueIndex * kSystemPointerSize));
  }
#endif

  __ RecordComment("Load api_function_address");
  Register api_function_address = callback;

  ExternalReference thunk_ref;
  Register no_thunk_arg = no_reg;

  if (for_interceptor) {
    if (for_setter) {
      thunk_ref = ER::invoke_named_interceptor_setter_callback();
      __ LoadExternalPointerField(
          api_function_address,
          FieldOperand(callback, offsetof(InterceptorInfo, setter_)),
          kApiNamedPropertySetterCallbackTag, kScratchRegister);
    } else {
      thunk_ref = ER::invoke_named_interceptor_getter_callback();
      __ LoadExternalPointerField(
          api_function_address,
          FieldOperand(callback, offsetof(InterceptorInfo, getter_)),
          kApiNamedPropertyGetterCallbackTag, kScratchRegister);
    }
  } else {
    DCHECK(!for_setter);
    thunk_ref = ER::invoke_accessor_getter_callback();
    __ LoadExternalPointerField(
        api_function_address,
        FieldOperand(callback, offsetof(AccessorInfo, getter_)),
        kAccessorInfoGetterTag, kScratchRegister);
  }
  callback = no_reg;

  Operand return_value_operand = Operand(rbp, FC::kReturnValueOffset);
  const int kSlotsToDropOnReturn =
      for_setter ? FC::kPropertyCallbackInfoSetterApiArgsLength
                 : FC::kPropertyCallbackInfoGetterApiArgsLength;
  Operand* const kUseStackSpaceConstant = nullptr;

  const bool with_profiling = true;
  const bool handle_interceptor_result = for_interceptor;
  CallApiFunctionAndReturn(masm, with_profiling, api_function_address,
                           thunk_ref, no_thunk_arg, kSlotsToDropOnReturn,
                           kUseStackSpaceConstant, return_value_operand,
                           handle_interceptor_result);
}

void Builtins::Generate_DirectCEntry(MacroAssembler* masm) {
  __ int3();  // Unused on this architecture.
}

namespace {

void Generate_DeoptimizationEntry(MacroAssembler* masm,
                                  DeoptimizeKind deopt_kind) {
  __ ExitSandbox();
  // This builtins transitions out of sandboxed execution mode.
  __ SetSandboxingModeForCurrentBuiltin(CodeSandboxingMode::kUnsandboxed);
  EmitVZeroUpperIfSupported(masm);

  // Save all xmm (simd / double) registers, they will later be copied to the
  // deoptimizer's FrameDescription.
  static constexpr int kXmmRegsSize = kSimd128Size * XMMRegister::kNumRegisters;
  __ AllocateStackSpace(kXmmRegsSize);

  const RegisterConfiguration* config = RegisterConfiguration::Default();
  DCHECK_GE(XMMRegister::kNumRegisters,
            config->num_allocatable_simd128_registers());
  DCHECK_EQ(config->num_allocatable_simd128_registers(),
            config->num_allocatable_double_registers());
  for (int i = 0; i < config->num_allocatable_simd128_registers(); ++i) {
    int code = config->GetAllocatableSimd128Code(i);
    XMMRegister xmm_reg = XMMRegister::from_code(code);
    int offset = code * kSimd128Size;
    __ movdqu(Operand(rsp, offset), xmm_reg);
  }

  // Save all general purpose registers, they will later be copied to the
  // deoptimizer's FrameDescription. This builtin is in the snapshot and must
  // run on CPUs without APX_F, so only the base registers are saved: pushing
  // r16..r31 needs a REX2 prefix, which would #UD there. The register
  // allocator never hands out r16..r31, so they hold no deopt state.
  static_assert(
      (uint64_t{kAllocatableGeneralRegisters.bits()} >> kNumBaseRegs) == 0);
#if V8_ENABLE_WEBASSEMBLY
  static_assert((uint64_t{wasm::kLiftoffAssemblerGpCacheRegs.bits()} >>
                 kNumBaseRegs) == 0);
#endif  // V8_ENABLE_WEBASSEMBLY
  static constexpr int kNumberOfRegisters = kNumBaseRegs;
  for (int i = 0; i < kNumberOfRegisters; i++) {
    __ pushq(Register::from_code(i));
  }

  static constexpr int kSavedRegistersAreaSize =
      kNumberOfRegisters * kSystemPointerSize + kXmmRegsSize;
  static constexpr int kCurrentOffsetToReturnAddress = kSavedRegistersAreaSize;
  static constexpr int kCurrentOffsetToParentSP =
      kCurrentOffsetToReturnAddress + kPCOnStackSize;

  __ movq(__ AsMemOperand(IsolateFieldId::kCEntryFP), rbp);

  // Get the address of the location in the code object
  // and compute the fp-to-sp delta in register arg5.
  __ movq(kCArgRegs[2], Operand(rsp, kCurrentOffsetToReturnAddress));
  // Load the fp-to-sp-delta.
  __ leaq(kCArgRegs[3], Operand(rsp, kCurrentOffsetToParentSP));
  __ subq(kCArgRegs[3], rbp);
  __ negq(kCArgRegs[3]);

  // Allocate a new deoptimizer object.
  __ PrepareCallCFunction(5);
  __ Move(rax, 0);
  Label context_check;
  __ movq(rdi, Operand(rbp, CommonFrameConstants::kContextOrFrameTypeOffset));
  __ JumpIfSmi(rdi, &context_check);
  __ movq(rax, Operand(rbp, StandardFrameConstants::kFunctionOffset));
  __ bind(&context_check);
  __ movq(kCArgRegs[0], rax);
  __ Move(kCArgRegs[1], static_cast<int>(deopt_kind));
  // Args 3 and 4 are already in the right registers.

  // On windows put the arguments on the stack (PrepareCallCFunction
  // has created space for this). On linux pass the arguments in r8.
#ifdef V8_TARGET_OS_WIN
  Register arg5 = r15;
  __ LoadAddress(arg5, ExternalReference::isolate_address());
  __ movq(Operand(rsp, 4 * kSystemPointerSize), arg5);
#else
  // r8 is kCArgRegs[4] on Linux.
  __ LoadAddress(r8, ExternalReference::isolate_address());
#endif

  {
    AllowExternalCallThatCantCauseGC scope(masm);
    __ CallCFunction(ExternalReference::new_deoptimizer_function(), 5);
  }
  // Preserve deoptimizer object in register rax and get the input
  // frame descriptor pointer.
  __ movq(rbx, Operand(rax, Deoptimizer::input_offset()));

  // Fill in the input registers.
  for (int i = kNumberOfRegisters - 1; i >= 0; i--) {
    int offset =
        (i * kSystemPointerSize) + FrameDescription::registers_offset();
    __ PopQuad(Operand(rbx, offset));
  }

  // Fill in the xmm (simd / double) input registers.
  int simd128_regs_offset = FrameDescription::simd128_registers_offset();
  for (int i = 0; i < XMMRegister::kNumRegisters; i++) {
    int dst_offset = i * kSimd128Size + simd128_regs_offset;
    __ movdqu(kScratchDoubleReg, Operand(rsp, i * kSimd128Size));
    __ movdqu(Operand(rbx, dst_offset), kScratchDoubleReg);
  }
  __ addq(rsp, Immediate(kXmmRegsSize));

  // Mark the stack as not iterable for the CPU profiler which won't be able to
  // walk the stack without the return address.
  __ movb(__ ExternalReferenceAsOperand(IsolateFieldId::kStackIsIterable),
          Immediate(0));

  // Remove the return address from the stack.
  __ addq(rsp, Immediate(kPCOnStackSize));

  // Compute a pointer to the unwinding limit in register rcx; that is
  // the first stack slot not part of the input frame.
  __ movq(rcx, Operand(rbx, FrameDescription::frame_size_offset()));
  __ addq(rcx, rsp);

  // Unwind the stack down to - but not including - the unwinding
  // limit and copy the contents of the activation frame to the input
  // frame description.
  __ leaq(rdx, Operand(rbx, FrameDescription::frame_content_offset()));
  Label pop_loop_header;
  __ jmp(&pop_loop_header);
  Label pop_loop;
  __ bind(&pop_loop);
  __ Pop(Operand(rdx, 0));
  __ addq(rdx, Immediate(sizeof(intptr_t)));
  __ bind(&pop_loop_header);
  __ cmpq(rcx, rsp);
  __ j(not_equal, &pop_loop);

  // Compute the output frame in the deoptimizer.
  __ pushq(rax);
  __ PrepareCallCFunction(2);
  __ movq(kCArgRegs[0], rax);
  __ LoadAddress(kCArgRegs[1], ExternalReference::isolate_address());
  {
    AllowExternalCallThatCantCauseGC scope(masm);
    __ CallCFunction(ExternalReference::compute_output_frames_function(), 2);
  }
  __ popq(rax);
#ifdef V8_ENABLE_CET_SHADOW_STACK
  __ movq(r8, rax);
#endif  // V8_ENABLE_CET_SHADOW_STACK

  __ movq(rsp, Operand(rax, Deoptimizer::caller_frame_top_offset()));

  // Replace the current (input) frame with the output frames.
  Label outer_push_loop, inner_push_loop, outer_loop_header, inner_loop_header;
  // Outer loop state: rax = current FrameDescription**, rdx = one past the
  // last FrameDescription**.
  __ movl(rdx, Operand(rax, Deoptimizer::output_count_offset()));
  __ movq(rax, Operand(rax, Deoptimizer::output_offset()));
  __ leaq(rdx, Operand(rax, rdx, times_system_pointer_size, 0));
  __ jmp(&outer_loop_header);
  __ bind(&outer_push_loop);
  // Inner loop state: rbx = current FrameDescription*, rcx = loop index.
  __ movq(rbx, Operand(rax, 0));
  __ movq(rcx, Operand(rbx, FrameDescription::frame_size_offset()));
  __ jmp(&inner_loop_header);
  __ bind(&inner_push_loop);
  __ subq(rcx, Immediate(sizeof(intptr_t)));
  __ Push(Operand(rbx, rcx, times_1, FrameDescription::frame_content_offset()));
  __ bind(&inner_loop_header);
  __ testq(rcx, rcx);
  __ j(not_zero, &inner_push_loop);
  __ addq(rax, Immediate(kSystemPointerSize));
  __ bind(&outer_loop_header);
  __ cmpq(rax, rdx);
  __ j(below, &outer_push_loop);

  // Push pc and continuation from the last output frame.
  __ PushQuad(Operand(rbx, FrameDescription::pc_offset()));
  __ movq(rax, Operand(rbx, FrameDescription::continuation_offset()));
  // Skip pushing the continuation if it is zero. This is used as a marker for
  // wasm deopts that do not use a builtin call to finish the deopt.
  Label push_registers;
  __ testq(rax, rax);
  __ j(zero, &push_registers);
  __ Push(rax);
  __ bind(&push_registers);
  // Push the registers from the last output frame.
  for (int i = 0; i < kNumberOfRegisters; i++) {
    Register r = Register::from_code(i);
    // Do not restore rsp and kScratchRegister.
    if (r == rsp || r == kScratchRegister) continue;
    int offset =
        (i * kSystemPointerSize) + FrameDescription::registers_offset();
    __ PushQuad(Operand(rbx, offset));
  }

#ifdef V8_ENABLE_CET_SHADOW_STACK
  // Check v8_flags.cet_compatible.
  Label shadow_stack_push;
  __ cmpb(__ ExternalReferenceAsOperand(
              ExternalReference::address_of_cet_compatible_flag(),
              kScratchRegister),
          Immediate(0));
  __ j(not_equal, &shadow_stack_push);
#endif  // V8_ENABLE_CET_SHADOW_STACK

  Generate_RestoreFrameDescriptionRegisters(masm, rbx);

  __ movb(__ ExternalReferenceAsOperand(IsolateFieldId::kStackIsIterable),
          Immediate(1));

  __ EnterSandbox();

  // Return to the continuation point.
  __ ret(0);

#ifdef V8_ENABLE_CET_SHADOW_STACK
  // Push candidate return addresses for shadow stack onto the stack.
  __ bind(&shadow_stack_push);

  // push the last FrameDescription onto the stack for restoring xmm registers
  // later.
  __ pushq(rbx);

  // r8 = deoptimizer
  __ movl(kAdaptShadowStackCountRegister,
          Operand(r8, Deoptimizer::shadow_stack_count_offset()));
  __ movq(rax, Operand(r8, Deoptimizer::shadow_stack_offset()));

  Label check_more_pushes, next_push;
  __ Move(kScratchRegister, 0);
  __ jmp(&check_more_pushes, Label::kNear);
  __ bind(&next_push);
  // rax points to the start of the shadow stack array.
  __ pushq(Operand(rax, kScratchRegister, times_system_pointer_size, 0));
  __ incl(kScratchRegister);
  __ bind(&check_more_pushes);
  __ cmpl(kScratchRegister, kAdaptShadowStackCountRegister);
  __ j(not_equal, &next_push);

  // We drop 1 word from the shadow stack. It contains the return address from
  // DeoptimizationEntry.
  __ Move(rax, 1);
  __ IncsspqIfSupported(rax, kScratchRegister);

  // Now, kick off the process of getting our continuations onto the shadow
  // stack. Note that the stack has 2 extra words to be popped at the end
  // of the process:
  // 1) the kAdaptShadowStackCountRegister
  // 2) kScratchRegister
  __ movq(kScratchRegister,
          Operand(kRootRegister, IsolateData::BuiltinEntrySlotOffset(
                                     Builtin::kAdaptShadowStackForDeopt)));
  // We don't enter at the start of AdaptShadowStackForDeopt, because that
  // is designed to be called by builtin continuations in order to get
  // return addresses into those continuations on the stack. Therefore, we
  // have to make a special entry at kAdaptShadowStackDispatchFirstEntryOffset.
  __ addq(kScratchRegister,
          Immediate(kAdaptShadowStackDispatchFirstEntryOffset));
  __ jmp(kScratchRegister);

  __ int3();
#endif  // V8_ENABLE_CET_SHADOW_STACK
}

}  // namespace

#ifdef V8_DUMPLING
// TODO(mdanylo): shares a lot with Generate_DeoptimizationEntry. Refactor?
void Builtins::Generate_DumpFrame(MacroAssembler* masm) {
  __ ExitSandbox();
  __ SetSandboxingModeForCurrentBuiltin(CodeSandboxingMode::kUnsandboxed);

  constexpr int kXmmRegsSize = kSimd128Size * XMMRegister::kNumRegisters;
  __ AllocateStackSpace(kXmmRegsSize);

  const RegisterConfiguration* config = RegisterConfiguration::Default();
  for (int i = 0; i < config->num_allocatable_simd128_registers(); ++i) {
    int code = config->GetAllocatableSimd128Code(i);
    XMMRegister xmm_reg = XMMRegister::from_code(code);
    int offset = code * kSimd128Size;
    __ movdqu(Operand(rsp, offset), xmm_reg);
  }

  // Base registers only, see Generate_DeoptimizationEntry.
  constexpr int kNumberOfRegisters = kNumBaseRegs;
  for (int i = 0; i < kNumberOfRegisters; i++) {
    __ pushq(Register::from_code(i));
  }

  constexpr int kSavedRegistersAreaSize =
      kNumberOfRegisters * kSystemPointerSize + kXmmRegsSize;

  constexpr int kCurrentOffsetToReturnAddress = kSavedRegistersAreaSize;

  constexpr int kCurrentOffsetToParentSP =
      kCurrentOffsetToReturnAddress + kPCOnStackSize;

  __ movq(__ AsMemOperand(IsolateFieldId::kCEntryFP), rbp);

  __ movq(kCArgRegs[2], Operand(rsp, kCurrentOffsetToReturnAddress));

  // TODO(mdanylo): avoid this fixup?
  // There's quite a lot to unpack here.
  // The assembly listing looks the following way in deoptimizing
  // (non-dumping) mode
  // ....
  // jump to deopt point: J
  // ....
  // deopt_point_x: go to this builtin and deoptimizer
  // deopt_point_(x+1): <- from_
  // ....
  // In deoptimizing mode from_ is set correctly from the start.
  // In dumping mode we need to fixup from because assembly looks this way:
  // ....
  // jump to deopt point: J
  // call DumpFrame builtin
  // some random instruction <- from_
  // ....
  // deopt_point_x
  // deopt_point_(x+1) <- from_ should actually be set here to calculate
  // deopt_exit_index correctly
  // ....
  // we know DumpFrame builtin size (5 bytes), we know that last 4 bytes of J
  // is the offset to deopt point. Therefore we can calculate from_.
  // This fixup can be also done in Deoptimizer class, but we prefer to have
  // from_ set correctly from the start there.
  {
    Register from_reg = kCArgRegs[2];
    constexpr int kCallDumpFrameBuiltinInstructionSize = 5;
    constexpr int kJumpDeoptPointOffsetSize = 4;

    __ movsxlq(kScratchRegister,
               Operand(from_reg, -(kCallDumpFrameBuiltinInstructionSize +
                                   kJumpDeoptPointOffsetSize)));

    __ addq(from_reg, kScratchRegister);
    __ subq(from_reg, Immediate(kCallDumpFrameBuiltinInstructionSize -
                                Deoptimizer::kEagerDeoptExitSize));
  }

  __ leaq(kCArgRegs[3], Operand(rsp, kCurrentOffsetToParentSP));
  __ subq(kCArgRegs[3], rbp);
  __ negq(kCArgRegs[3]);
  __ PrepareCallCFunction(5);

  Label context_check;
  __ movq(rdi, Operand(rbp, CommonFrameConstants::kContextOrFrameTypeOffset));
  __ JumpIfSmi(rdi, &context_check);
  __ movq(rax, Operand(rbp, StandardFrameConstants::kFunctionOffset));
  __ bind(&context_check);
  __ movq(kCArgRegs[0], rax);

  __ Move(kCArgRegs[1], static_cast<int>(DeoptimizeKind::kEager));

  __ LoadAddress(r8, ExternalReference::isolate_address());

  {
    AllowExternalCallThatCantCauseGC scope(masm);
    __ CallCFunction(ExternalReference::new_deoptimizer_function(), 5);
  }

  __ movq(rbx, Operand(rax, Deoptimizer::input_offset()));

  for (int i = 0; i < kNumberOfRegisters; i++) {
    int dst_offset =
        (i * kSystemPointerSize) + FrameDescription::registers_offset();

    int src_offset = (kNumberOfRegisters - 1 - i) * kSystemPointerSize;

    __ movq(kScratchRegister, Operand(rsp, src_offset));
    __ movq(Operand(rbx, dst_offset), kScratchRegister);
  }

  constexpr int kSimd128RegsOffset =
      FrameDescription::simd128_registers_offset();
  constexpr int kXmmBaseOffset = kNumberOfRegisters * kSystemPointerSize;

  for (int i = 0; i < XMMRegister::kNumRegisters; i++) {
    int dst_offset = i * kSimd128Size + kSimd128RegsOffset;
    __ movdqu(kScratchDoubleReg,
              Operand(rsp, kXmmBaseOffset + (i * kSimd128Size)));
    __ movdqu(Operand(rbx, dst_offset), kScratchDoubleReg);
  }

  __ movq(rcx, Operand(rbx, FrameDescription::frame_size_offset()));

  __ leaq(rdx, Operand(rbx, FrameDescription::frame_content_offset()));

  __ leaq(r8, Operand(rsp, kCurrentOffsetToParentSP));

  __ movb(__ ExternalReferenceAsOperand(IsolateFieldId::kStackIsIterable),
          Immediate(0));

  Label copy_loop, copy_done;
  __ testq(rcx, rcx);
  __ j(zero, &copy_done);

  __ bind(&copy_loop);
  __ movq(kScratchRegister, Operand(r8, 0));
  __ movq(Operand(rdx, 0), kScratchRegister);

  __ addq(r8, Immediate(kSystemPointerSize));
  __ addq(rdx, Immediate(kSystemPointerSize));
  __ subq(rcx, Immediate(kSystemPointerSize));
  __ j(not_zero, &copy_loop);
  __ bind(&copy_done);
  __ pushq(rax);

  __ PrepareCallCFunction(2);
  __ movq(kCArgRegs[0], rax);
  __ LoadAddress(kCArgRegs[1], ExternalReference::isolate_address());

  {
    AllowExternalCallThatCantCauseGC scope(masm);
    __ CallCFunction(ExternalReference::compute_output_frames_function(), 2);
  }

  __ popq(rax);

  __ leaq(kScratchRegister, Operand(rsp, kSavedRegistersAreaSize));
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ PushArgument(kScratchRegister);  // Padded (16-byte stack alignment).
    __ Move(rsi, 0);
    __ CallRuntime(Runtime::kPrintDumpedFrame, 1);
  }

  for (int i = kNumberOfRegisters - 1; i >= 0; i--) {
    Register r = Register::from_code(i);
    if (r == rsp) {
      __ popq(kScratchRegister);
    } else {
      __ popq(Register::from_code(i));
    }
  }

  for (int i = 0; i < config->num_allocatable_simd128_registers(); ++i) {
    int code = config->GetAllocatableSimd128Code(i);
    XMMRegister xmm_reg = XMMRegister::from_code(code);
    int offset = code * kSimd128Size;
    __ movdqu(xmm_reg, Operand(rsp, offset));
  }
  __ addq(rsp, Immediate(kXmmRegsSize));

  __ movb(__ ExternalReferenceAsOperand(IsolateFieldId::kStackIsIterable),
          Immediate(1));

  __ EnterSandbox();

  __ ret(0);
}
#endif  // V8_DUMPLING

void Builtins::Generate_DeoptimizationEntry_Eager(MacroAssembler* masm) {
  Generate_DeoptimizationEntry(masm, DeoptimizeKind::kEager);
}

void Builtins::Generate_DeoptimizationEntry_Lazy(MacroAssembler* masm) {
  Generate_DeoptimizationEntry(masm, DeoptimizeKind::kLazy);
}

void Builtins::Generate_DeoptimizationEntry_LazyAfterFastCall(
    MacroAssembler* masm) {
  // We get here directly after returning from a call to an API function from
  // generated code. As such, we'll have left sandboxed execution mode for the
  // call but haven't yet entered it again. Do so now.
  __ EnterSandbox();

  // The deoptimizer may have been triggered right after the return of a fast
  // API call. In that case, exception handling and possible stack unwinding
  // did not happen yet.
  // We check here if a there is a pending exception by comparing the
  // exception stored in the isolate with the no-exception sentinel
  // (the_hole_value). If there is an exception, we call PropagateException to
  // trigger stack unwinding.
  Label no_exception;
  __ movq(rax, __ AsMemOperand(IsolateFieldId::kException));
  __ CompareRoot(rax, RootIndex::kTheHoleValue);

  __ j(equal, &no_exception);

  __ EnterFrame(StackFrame::INTERNAL);
  const RegList kCalleeSaveRegisters = {C_CALL_CALLEE_SAVE_REGISTERS};
  const DoubleRegList kCalleeSaveFPRegisters = {
      C_CALL_CALLEE_SAVE_FP_REGISTERS};
  __ PushAll(kCalleeSaveFPRegisters);
  __ PushAll(kCalleeSaveRegisters);
  __ Move(kContextRegister, Context::kNoContext);
  // We have to reset IsolateData::fast_c_call_caller_fp(), because otherwise
  // the  stack unwinder thinks that we are still within the fast C call.
  if (v8_flags.debug_code) {
    __ movq(rax,
            __ ExternalReferenceAsOperand(IsolateFieldId::kFastCCallCallerFP));
    __ testq(rax, rax);
    __ Assert(not_equal, AbortReason::kFastCallFallbackInvalid);
  }
  __ movq(__ ExternalReferenceAsOperand(IsolateFieldId::kFastCCallCallerFP),
          Immediate(0));
  __ CallRuntime(Runtime::FunctionId::kPropagateException);
  __ PopAll(kCalleeSaveRegisters);
  __ PopAll(kCalleeSaveFPRegisters);
  __ LeaveFrame(StackFrame::INTERNAL);
  __ TailCallBuiltin(Builtin::kDeoptimizationEntry_Lazy);

  __ bind(&no_exception);
  // LINT.IfChange(DeoptAfterFastCallSetReturnValue)
  // Deoptimization expects that the return value of the API call is in the
  // return register. As we only allow deoptimization if the return type is
  // void, the return value is always `undefined`.
  // TODO(crbug.com/418936518): Handle the return value in an actual
  // deoptimization continuation.
  __ LoadRoot(kReturnRegister0, RootIndex::kUndefinedValue);
  // LINT.ThenChange()
  __ TailCallBuiltin(Builtin::kDeoptimizationEntry_Lazy);
}

// If there is baseline code on the shared function info, converts an
// interpreter frame into a baseline frame and continues execution in baseline
// code. Otherwise execution continues with bytecode.
void Builtins::Generate_InterpreterOnStackReplacement_ToBaseline(
    MacroAssembler* masm) {
  Label start;
  __ bind(&start);

  // Get function from the frame.
  Register closure = rdi;
  __ movq(closure, MemOperand(rbp, StandardFrameConstants::kFunctionOffset));

  // Get the InstructionStream object from the shared function info.
  Register code_obj = rbx;
  Register shared_function_info(code_obj);
  __ LoadTaggedField(
      shared_function_info,
      FieldOperand(closure, offsetof(JSFunction, shared_function_info_)));

  ResetSharedFunctionInfoAge(masm, shared_function_info);

  __ LoadTrustedPointerField(
      code_obj,
      FieldOperand(shared_function_info,
                   offsetof(SharedFunctionInfo, trusted_function_data_)),
      kCodeTrustedPointerTag, kScratchRegister);

  // For OSR entry it is safe to assume we always have baseline code.
  if (v8_flags.debug_code) {
    __ IsObjectType(code_obj, CODE_TYPE, kScratchRegister);
    __ Assert(equal, AbortReason::kExpectedBaselineData);
  }
  AssertCodeIsBaseline(masm, code_obj, r11);

  // Load the feedback cell and feedback vector.
  Register feedback_cell = r8;
  Register feedback_vector = r11;
  __ LoadTaggedField(
      feedback_cell,
      FieldOperand(closure, offsetof(JSFunction, feedback_cell_)));
  __ LoadTaggedField(
      feedback_vector,
      FieldOperand(feedback_cell, offsetof(FeedbackCell, value_)));

  Label install_baseline_code;
  // Check if feedback vector is valid. If not, call prepare for baseline to
  // allocate it.
  __ IsObjectType(feedback_vector, FEEDBACK_VECTOR_TYPE, kScratchRegister);
  __ j(not_equal, &install_baseline_code);

  // Save bytecode offset from the stack frame.
  __ SmiUntagUnsigned(
      kInterpreterBytecodeOffsetRegister,
      MemOperand(rbp, InterpreterFrameConstants::kBytecodeOffsetFromFp));
  // Replace bytecode offset with feedback cell.
  static_assert(InterpreterFrameConstants::kBytecodeOffsetFromFp ==
                BaselineFrameConstants::kFeedbackCellFromFp);
  __ movq(MemOperand(rbp, BaselineFrameConstants::kFeedbackCellFromFp),
          feedback_cell);
  feedback_cell = no_reg;
  // Update feedback vector cache.
  static_assert(InterpreterFrameConstants::kFeedbackVectorFromFp ==
                BaselineFrameConstants::kFeedbackVectorFromFp);
  __ movq(MemOperand(rbp, InterpreterFrameConstants::kFeedbackVectorFromFp),
          feedback_vector);
  feedback_vector = no_reg;

  // Compute baseline pc for bytecode offset.
  Register get_baseline_pc = r11;
  __ LoadAddress(get_baseline_pc,
                 ExternalReference::baseline_pc_for_next_executed_bytecode());

  __ subq(kInterpreterBytecodeOffsetRegister,
          Immediate(BytecodeArray::kHeaderSize - kHeapObjectTag));

  // Get bytecode array from the stack frame.
  __ movq(kInterpreterBytecodeArrayRegister,
          MemOperand(rbp, InterpreterFrameConstants::kBytecodeArrayFromFp));
  // We only expect to be called from JumpLoop, which clobbers the accumulator,
  // so we don't need to spill/preserve it.
  AssertBytecodeEqual(masm, kInterpreterBytecodeArrayRegister,
                      kInterpreterBytecodeOffsetRegister,
                      interpreter::Bytecode::kJumpLoop);
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ PrepareCallCFunction(3);
    __ movq(kCArgRegs[0], code_obj);
    __ movq(kCArgRegs[1], kInterpreterBytecodeOffsetRegister);
    __ movq(kCArgRegs[2], kInterpreterBytecodeArrayRegister);
    __ CallCFunction(get_baseline_pc, 3);
  }
  __ LoadCodeInstructionStart(code_obj, code_obj, kJSEntrypointTag);
  __ addq(code_obj, kReturnRegister0);
  // Load undefined into the accumulator so it holds a valid tagged value.
  __ LoadRoot(kInterpreterAccumulatorRegister, RootIndex::kUndefinedValue);

  Generate_OSREntry(masm, code_obj);
  __ Trap();  // Unreachable.

  __ bind(&install_baseline_code);
  {
    FrameScope scope(masm, StackFrame::INTERNAL);
    __ PushArgument(closure);
    __ CallRuntime(Runtime::kInstallBaselineCode, 1);
  }
  // Retry from the start after installing baseline code.
  __ jmp(&start);
}

void Builtins::Generate_RestartFrameTrampoline(MacroAssembler* masm) {
  Generate_CallToAdaptShadowStackForDeopt(masm, true);
  masm->isolate()->heap()->SetDeoptPCOffsetAfterAdaptShadowStack(
      masm->pc_offset());

  // Restart the current frame:
  // - Look up current function on the frame.
  // - Leave the frame.
  // - Restart the frame by calling the function.

  __ movq(rdi, Operand(rbp, StandardFrameConstants::kFunctionOffset));
  __ movq(rax, Operand(rbp, StandardFrameConstants::kArgCOffset));

  // If the actual argument count for the previous invocation is smaller than
  // the formal parameter count then use the latter as the actual argument
  // count for the next invocation instead of the former.
  // This approach avoids dropping adapted parameters for simplicity while
  // keeping the caller stack balanced after the call.
  __ movq(rcx, Operand(rbp, UnoptimizedFrameConstants::kBytecodeArrayFromFp));
  __ movzxwq(rcx, FieldOperand(rcx, offsetof(BytecodeArray, parameter_size_)));
  __ cmpq(rax, rcx);
  __ cmovq(kLessThan, rax, rcx);

  __ LeaveFrame(StackFrame::INTERPRETED);

  // The arguments are already in the stack, but we might need to adapt them
  // if the function signature changed.
  __ InvokeFunction(rdi, no_reg, rax, InvokeType::kJump,
                    ArgumentAdaptionMode::kAdapt);
}

#undef __

}  // namespace internal
}  // namespace v8

#endif  // V8_TARGET_ARCH_X64
