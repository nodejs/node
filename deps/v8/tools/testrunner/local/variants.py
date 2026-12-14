# Copyright 2016 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

# Use this to run several variants of the tests.
ALL_VARIANT_FLAGS = {
    "assert_types": ["--assert-types", "--maglev-assert-types"],
    "wasm_assert_types": ["--wasm-assert-types", "--no-liftoff"],
    "verify_turboshaft": ["--verify-turboshaft"],
    "code_serializer": ["--cache=code"],
    "default": [],
    "dumpling_test": [
        "--no-sparkplug",
        "--maglev-dumping",
        "--turbofan-dumping",
        "--predictable",
        "--dump-out-filename=/dev/null",
    ],
    "dumpling_reference": [
        "--no-maglev",
        "--no-turbofan",
        "--sparkplug-dumping",
        "--interpreter-dumping",
        "--predictable",
        "--dump-out-filename=/dev/null",
    ],
    "future": ["--future"],
    "gc_stats": ["--gc-stats=1"],
    # Alias of exhaustive variants, but triggering new test framework features.
    "infra_staging": [],
    "interpreted_regexp": ["--regexp-interpret-all"],
    "stress_regexp_jit": ["--regexp-tier-up-ticks=0"],
    "experimental_regexp": ["--default-to-experimental-regexp-engine"],
    # TODO(437003349): Remove once the project is complete.
    "regexp_assemble_from_bc": ["--regexp-assemble-from-bytecode"],
    "jitless": ["--jitless", "--wasm-jitless-if-available-for-testing"],
    # Jit-fuzzing variants pass --no-fail as most test conditions are violated.
    # We only look for dchecks and crashes. As a result, negative tests like
    # in the bugs/* directory are not supported.
    "jit_fuzzing": ["--fuzzing", "--jit-fuzzing", "--no-fail"],
    "jit_fuzzing_maglev": [
        "--fuzzing",
        "--jit-fuzzing",
        "--optimize-on-next-call-optimizes-to-maglev",
        "--no-fail",
    ],
    "sparkplug": ["--sparkplug"],
    "maglev": ["--maglev"],
    "maglev_future": ["--maglev", "--maglev-future"],
    "maglev_no_turbofan": [
        "--maglev", "--no-turbofan",
        "--optimize-on-next-call-optimizes-to-maglev"
    ],
    # combination for maglev_no_turbofan and regexp_assemble_from_bc
    # TODO(437003349): Remove once the project is complete.
    "maglev_no_turbofan_regexp_from_bc": [
        "--maglev", "--no-turbofan",
        "--optimize-on-next-call-optimizes-to-maglev",
        "--regexp-assemble-from-bytecode"
    ],
    "stress_maglev": [
        "--maglev", "--stress-maglev",
        "--optimize-on-next-call-optimizes-to-maglev"
    ],
    "stress_maglev_tracing": [
        "--maglev",
        "--stress-maglev",
        "--optimize-on-next-call-optimizes-to-maglev",
        "--trace-maglev-graph-building",
        "--trace-maglev-loop-speeling",
        "--trace-maglev-inlining",
        "--trace-maglev-phi-untagging",
        "--trace-maglev-regalloc",
        "--trace-maglev-escape-analysis",
        "--print-maglev-code",
        "--print-maglev-deopt-verbose",
        "--print-maglev-graph",
        "--print-maglev-graphs",
    ],
    "stress_maglev_future": [
        "--maglev", "--maglev-future", "--stress-maglev",
        "--optimize-on-next-call-optimizes-to-maglev"
    ],
    "stress_maglev_no_turbofan": [
        "--maglev", "--no-turbofan", "--stress-maglev",
        "--optimize-on-next-call-optimizes-to-maglev"
    ],
    "stress_maglev_non_eager_inlining": [
        "--maglev", "--stress-maglev", "--maglev-non-eager-inlining",
        "--max-maglev-inlined-bytecode-size-small=0",
        "--optimize-on-next-call-optimizes-to-maglev"
    ],
    "conservative_stack_scanning": [
        "--conservative-stack-scanning",
        "--scavenger-conservative-object-pinning",
        "--stress-scavenger-conservative-object-pinning"
    ],
    "precise_pinning": [
        "--precise-object-pinning", "--scavenger-precise-object-pinning"
    ],
    # Turboshaft with Maglev as a frontend
    "turbolev": ["--turbolev"],
    "turbolev_future": ["--turbolev-future"],
    "stress_turbolev_future": [
        "--turbolev-future",
        "--max-turbolev-eager-inlined-bytecode-size=0",
    ],
    "concurrent_sparkplug": ["--concurrent-sparkplug", "--sparkplug"],
    "always_sparkplug": ["--always-sparkplug", "--sparkplug"],
    # Sparkplug bytecode-register cache (x64/ARM64; inert elsewhere).
    "sparkplug_reg_cache": [
        "--sparkplug",
        "--always-sparkplug",
        "--sparkplug-reg-cache",
    ],
    # This combines two orthogonal variants always_sparkplug and
    # stress_regexp_jit to use bot resources more effectively.
    "always_sparkplug_and_stress_regexp_jit": [
        "--always-sparkplug",
        "--sparkplug",
        "--regexp-tier-up-ticks=0",
    ],
    "no_lfa": ["--no-lazy-feedback-allocation"],
    "no_memory_protection_keys": ["--no-memory-protection-keys"],
    # No optimization means disable all optimizations. OptimizeFunctionOnNextCall
    # would not force optimization too. It turns into a Nop. Please see
    # https://chromium-review.googlesource.com/c/452620/ for more discussion.
    # For WebAssembly, we test "Liftoff-only" in the nooptimization variant and
    # "TurboFan-only" in the stress variant. The WebAssembly configuration is
    # independent of JS optimizations, so we can combine those configs. We
    # disable lazy compilation to have one test variant that tests eager
    # compilation. "Liftoff-only" and eager compilation is not a problem,
    # because test functions do typically not get optimized to TurboFan anyways.
    "nooptimization": [
        "--disable-optimizing-compilers", "--no-wasm-lazy-compilation"
    ],
    "rehash_snapshot": ["--rehash-snapshot"],
    "slow_path": ["--force-slow-path"],
    "stress": [
        "--no-liftoff",
        "--stress-lazy-source-positions",
        "--no-wasm-generic-wrapper",
        "--no-wasm-lazy-compilation",
    ],
    "stress_concurrent_allocation": ["--stress-concurrent-allocation"],
    "stress_concurrent_inlining": ["--stress-concurrent-inlining"],
    "stress_js_bg_compile_wasm_code_gc": [
        "--stress-background-compile", "--stress-wasm-code-gc"
    ],
    "stress_maglev_tests_with_turbofan": [
        "--turbofan", "--optimize-maglev-optimizes-to-turbofan"
    ],
    "stress_wasm_stack_switching": ["--stress-wasm-stack-switching"],
    "stress_incremental_marking": ["--stress-incremental-marking"],
    "stress_snapshot": ["--stress-snapshot"],
    "scavenger_chaos_mode": ["--scavenger-chaos-mode"],
    # Trigger stress sampling allocation profiler with sample interval = 2^14
    "stress_sampling": ["--stress-sampling-allocation-profiler=16384"],
    "no_wasm_traps": ["--no-wasm-trap-handler"],
    "instruction_scheduling": [
        "--turbo-instruction-scheduling", "--no-liftoff"
    ],
    "stress_instruction_scheduling": [
        "--turbo-stress-instruction-scheduling", "--no-liftoff"
    ],
    "turbofan_random_rescheduling": [
        "--no-liftoff",
        # TODO(nicohartmann): Enable randomized JS rescheduling.
        "--wasm-random-rescheduling"
    ],
    "validate_generated_code": ["--validate-generated-code"],
    "ecma402_icu4x_plural_rules": ["--ecma402-icu4x-plural-rules"],
    # Google3 variant.
    "google3": [],
}

# Note these are specifically for the case when Turbofan is either fully
# disabled (i.e. not part of the binary), or when all codegen is disallowed (in
# jitless mode).
kIncompatibleFlagsForNoTurbofan = [
    "--turbofan", "--liftoff", "--maglev", "--turbolev", "--turbolev-future",
    "--stress-concurrent-inlining", "--turboshaft"
]

kIncompatibleFlagsForNoLiftoff = [
    "--liftoff-only",
    "--wasm-dynamic-tiering",
    "--wasm-deopt",
]

# Flags that lead to a contradiction with the flags provided by the respective
# variant. This depends on the flags specified in ALL_VARIANT_FLAGS and on the
# implications defined in flag-definitions.h.
INCOMPATIBLE_FLAGS_PER_VARIANT = {
    "dumpling_test": [
        "--always-sparkplug",
        "--concurrent-recompilation",
        "--lazy-compile-dispatcher",
        "--parallel-compile-tasks-for-eager-toplevel",
        "--parallel-compile-tasks-for-lazy",
        "--stress-concurrent-allocation",
        "--stress-concurrent-inlining",
    ],
    "dumpling_reference":
        kIncompatibleFlagsForNoTurbofan + [
            "--concurrent-recompilation",
            "--lazy-compile-dispatcher",
            "--parallel-compile-tasks-for-eager-toplevel",
            "--parallel-compile-tasks-for-lazy",
            "--stress-concurrent-allocation",
            "--stress-concurrent-inlining",
        ],
    "jitless":
        kIncompatibleFlagsForNoTurbofan + [
            "--track-field-types",
            "--sparkplug",
            "--concurrent-sparkplug",
            "--always-sparkplug",
            "--regexp-tier-up",
            "--no-regexp-interpret-all",
            "--interpreted-frames-native-stack",
            "--additive-safe-int-feedback",
            "--script-context-cells",
        ],
    "nooptimization": [
        "--turbofan",
        "--turboshaft",
        "--wasm-in-js-inlining-body",
        "--wasm-in-js-inlining-wrapper",
        "--turbolev",
        "--turbolev-future",
        "--maglev",
        "--no-liftoff",
        "--wasm-tier-up",
        "--wasm-dynamic-tiering",
        "--track-field-types",
        "--stress-concurrent-inlining",
        "--additive-safe-int-feedback",
        "--script-context-cells",
    ],
    "stress_concurrent_allocation": [
        "--single-threaded", "--single-threaded-gc", "--predictable"
    ],
    "stress_concurrent_inlining": [
        "--single-threaded", "--predictable", "--lazy-feedback-allocation",
        "--assert-types", "--turboshaft-assert-types",
        "--no-concurrent-recompilation", "--no-turbofan", "--jitless"
    ],
    # The fast API tests initialize an embedder object that never needs to be
    # serialized to the snapshot, so we don't have a
    # SerializeInternalFieldsCallback for it, so they are incompatible with
    # stress_snapshot.
    "stress_snapshot": ["--expose-fast-api"],
    "stress":
        kIncompatibleFlagsForNoLiftoff,
    "instruction_scheduling":
        kIncompatibleFlagsForNoLiftoff,
    "stress_instruction_scheduling":
        kIncompatibleFlagsForNoLiftoff,
    "turbofan_random_rescheduling":
        kIncompatibleFlagsForNoLiftoff,
    "sparkplug": ["--jitless"],
    "concurrent_sparkplug": ["--jitless"],
    "maglev": ["--jitless"],
    "maglev_future": ["--jitless"],
    "maglev_no_turbofan": [
        "--jitless",
        "--stress-concurrent-inlining",
    ],
    "maglev_no_turbofan_regexp_from_bc": [
        "--jitless",
        "--stress-concurrent-inlining",
        "--no-regexp-tier-up",
        "--regexp-interpret-all",
    ],
    "stress_maglev": ["--jitless"],
    "stress_maglev_tracing": ["--jitless"],
    "stress_maglev_non_eager_inlining": ["--jitless"],
    "stress_maglev_future": ["--jitless"],
    "stress_maglev_no_turbofan": [
        "--jitless",
        "--stress-concurrent-inlining",
    ],
    "stress_maglev_tests_with_turbofan": ["--jitless"],
    "turbolev": ["--jitless"],
    "turbolev_future": ["--jitless", "--no-turbolev"],
    "stress_turbolev_future": ["--jitless", "--no-turbolev"],
    "always_sparkplug": ["--jitless"],
    "always_sparkplug_and_stress_regexp_jit": ["--jitless"],
    "sparkplug_reg_cache": ["--jitless"],
    "code_serializer": [
        "--cache=after-execute", "--cache=full-code-cache", "--cache=none"
    ],
    "interpreted_regexp": ["--regexp-tier-up"],
    "stress_regexp_jit": ["--regexp-interpret-all"],
    "experimental_regexp": ["--no-enable-experimental-regexp-engine"],
    "regexp_assemble_from_bc": [
        "--no-regexp-tier-up", "--regexp-interpret-all", "--jitless"
    ],
    "assert_types": [
        "--concurrent-recompilation",
        "--stress_concurrent_inlining",
    ],
    "wasm_assert_types": [
        # 'wasm_assert_types' disables Liftoff, which conflicts with flags that
        # require Liftoff support.
        "--liftoff-only",
        "--wasm-dynamic-tiering",
        "--wasm-deopt",
    ],
    "verify_turboshaft": ["--jitless"],
}


# Note this can get it wrong if the flag name starts with the characters "--no"
# where "no" is part of the flag name, e.g. "--nobodys-perfect". In that case
# the negation "--bodys-perfect" would be returned. This is a weakness we accept
# and hope to never run into.
def negate_flag(flag):
  # Exclude flags with values, like --regexp-tier-up-ticks=0
  if '=' in flag:
    return None
  if flag.startswith("--no-"):
    return "--" + flag.removeprefix("--no-")
  if flag.startswith("--no"):
    return "--" + flag.removeprefix("--no")
  return "--no-" + flag.removeprefix("--")


for _variant, _flags in ALL_VARIANT_FLAGS.items():
  # Create a new list to avoid modifying constants.
  _incompatible = list(INCOMPATIBLE_FLAGS_PER_VARIANT.get(_variant, []))
  for _flag in _flags:
    _negated = negate_flag(_flag)
    if _negated and _negated not in _incompatible:
      _incompatible.append(_negated)
  INCOMPATIBLE_FLAGS_PER_VARIANT[_variant] = _incompatible

# Flags that lead to a contradiction under certain build variables.
# This corresponds to the build variables usable in status files as generated
# in _get_statusfile_variables in base_runner.py.
# The conflicts might be directly contradictory flags or be caused by the
# implications defined in flag-definitions.h.
# The keys of the following map support negation through '!', e.g. rule
#
#   "!code_comments": [...]
#
# applies when the code_comments build variable is NOT set.
INCOMPATIBLE_FLAGS_PER_BUILD_VARIABLE = {
    "!code_comments": ["--code-comments"],
    "!DEBUG_defined": [
        "--check_handle_count",
        "--code_stats",
        "--dump_wasm_module",
        "--enable_testing_opcode_in_wasm",
        "--no-wasm-opt",
        "--print_ast",
        "--print_break_location",
        "--print_global_handles",
        "--print_handles",
        "--print_scopes",
        "--regexp_possessive_quantifier",
        "--trace_backing_store",
        "--trace_contexts",
        "--trace_isolates",
        "--trace_lazy",
        "--trace_liftoff",
        "--trace_module_status",
        "--trace_normalization",
        "--trace_turbo_escape",
        "--trace_wasm_compiler",
        "--trace_wasm_decoder",
        "--trace_wasm_instances",
        "--trace_wasm_lazy_compilation",
        "--trace_wasm_native_heap",
        "--trace_wasm_serialization",
        "--trace_wasm_stack_switching",
        "--trace_wasm_streaming",
    ],
    "!verify_heap": ["--verify-heap"],
    "!debug_code": ["--debug-code"],
    "!disassembler": [
        "--print_all_code", "--print_code", "--print_opt_code",
        "--print_code_verbose", "--print_builtin_code", "--print_regexp_code"
    ],
    "single_generation": [
        "--shared-strings",
        "--shared-heap",
        "--wasm-shared",
    ],
    "!slow_dchecks": ["--enable-slow-asserts"],
    "!gdbjit": ["--gdbjit", "--gdbjit_full", "--gdbjit_dump"],
    "!has_maglev": ["--maglev"],
    "!has_turbofan": kIncompatibleFlagsForNoTurbofan,
    "has_jitless": INCOMPATIBLE_FLAGS_PER_VARIANT["jitless"] + ["--no-jitless"],
    "lite_mode": INCOMPATIBLE_FLAGS_PER_VARIANT["jitless"] + ["--no-jitless"],
    "verify_predictable": [
        "--parallel-compile-tasks-for-eager-toplevel",
        "--parallel-compile-tasks-for-lazy", "--concurrent-recompilation",
        "--stress-concurrent-allocation", "--stress-concurrent-inlining",
        "--wasm-test-streaming"
    ],
    "dict_prototypes": ["--stress-concurrent-inlining"],
}

# Flags that lead to a contradiction when a certain extra-flag is present.
# Such extra-flags are defined for example in infra/testing/builders.pyl or in
# standard_runner.py.
# The conflicts might be directly contradictory flags or be caused by the
# implications defined in flag-definitions.h.
INCOMPATIBLE_FLAGS_PER_EXTRA_FLAG = {
    "--concurrent-recompilation": [
        "--predictable", "--assert-types", "--turboshaft-assert-types",
        "--single-threaded"
    ],
    # Conflicts when extra-flags (e.g. --gc-stress) and a test specify
    # different values.
    "--concurrent-recompilation-delay=*": [
        "--concurrent-recompilation-delay=*"
    ],
    "--parallel-compile-tasks-for-eager-toplevel": ["--predictable"],
    "--parallel-compile-tasks-for-lazy": ["--predictable"],
    "--gc-interval=*": ["--gc-interval=*"],
    "--stress_concurrent_allocation":
        INCOMPATIBLE_FLAGS_PER_VARIANT["stress_concurrent_allocation"],
    "--stress-concurrent-inlining":
        INCOMPATIBLE_FLAGS_PER_VARIANT["stress_concurrent_inlining"],
    "--turboshaft-assert-types": [
        "--concurrent-recompilation", "--stress-concurrent-inlining"
    ],
    "--wasm-generate-compilation-hints": ["--single-threaded"],
    "--trace-wasm-generate-compilation-hints": ["--single-threaded"],
    "--no-turbo-fast-api-calls": ["--expose-fast-api"],
}

SLOW_VARIANTS = set([
  'stress',
  'stress_snapshot',
  'nooptimization',
])

FAST_VARIANTS = set([
  'default'
])


def _variant_order_key(v):
  if v in SLOW_VARIANTS:
    return 0
  if v in FAST_VARIANTS:
    return 100
  return 50

ALL_VARIANTS = sorted(ALL_VARIANT_FLAGS.keys(),
                      key=_variant_order_key)

# For internal integrity checking.
REQUIRED_BUILD_VARIABLES = [
    var.lstrip('!') for var in INCOMPATIBLE_FLAGS_PER_BUILD_VARIABLE.keys()
]

# Check {SLOW,FAST}_VARIANTS entries
for variants in [SLOW_VARIANTS, FAST_VARIANTS]:
  for v in variants:
    assert v in ALL_VARIANT_FLAGS
