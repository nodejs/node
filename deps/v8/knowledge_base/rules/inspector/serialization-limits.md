---
name: v8/inspector-serialization-limits
description: Charge request-scoped budgets before serializing page-controlled values, bound recursion, and turn oversized values or invalid CDP input into protocol errors instead of crashes.
rubric: correctness
severity: should_fix
citations:
  - path: src/inspector/value-mirror.cc
    quote: |-
      // Take all the elements from the budget upfront, so that we fail early
        // (before serializing any of the elements) if they don't fit.
  - path: src/inspector/SECURITY.md
    quote: >-
      `DCHECK` failures are assumed to indicate memory corruption unless proven
      otherwise.
---

**Rule.** In `src/inspector/`, page JS controls the size and shape of the values
that DevTools serializes, and CDP clients control command parameters:

1. In recursive serializers (`toProtocolValue()`, `V8DeepSerializer`, custom
   previews), charge one request-scoped budget (`ProtocolValueBudget`,
   `CustomPreviewBudget`) for every element, property, and string, and charge
   each length before reserving or iterating over it.
2. Open a `v8::HandleScope` inside each loop over page-controlled elements or
   properties.
3. Bound recursion depth (`kMaxProtocolDepth`, `kMaxCustomPreviewDepth`), and
   return a protocol error, not a `CHECK` failure, when a depth or size limit
   is hit, including in CBOR to JSON conversion.
4. Check the length of page-controlled strings before `toV8String()`, which
   only `DCHECK`s `v8::String::kMaxLength` and calls `ToLocalChecked()`.
5. Validate CDP parameters and agent state (`enabled()`, ranges after unit
   conversion) before changing any state, and reject bad input with
   `Response::ServerError()` instead of asserting.

Do not flag fixed-size protocol objects that do not recurse into page values, or
`toV8String()` on literals and short identifiers.

**Why.** Sparse arrays, repeated `x = [x, x]` graphs, and huge strings have
caused renderer OOMs, hangs, and release crashes when DevTools serialized them.
