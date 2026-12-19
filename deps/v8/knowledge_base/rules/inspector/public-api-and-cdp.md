---
name: v8/inspector-public-api-and-cdp
description: Evolve include/v8-inspector*.h without breaking embedders that implement its interfaces, expose debugging features through the protocol, and add new include/js_protocol.pdl surface as experimental with expected outcomes modeled as data.
rubric: correctness
severity: should_fix
citations:
  - path: docs/api.md
    quote: >-
      do not add a new pure virtual function to an existing class. New virtual
      functions should have default implementation.
  - path: include/APIDesign.md
    quote: |-
      All debugging capabilities of V8 should be exposed via the inspector protocol.
      The exception to this are profiling features exposed via v8-profiler.h.
      Changes to the inspector protocol need to ensure backwards compatibility and
      commitment to maintain.
---

**Rule.** When changing `include/v8-inspector*.h` or `include/js_protocol.pdl`:

1. Embedders implement `V8InspectorClient`, `V8Inspector::Channel`,
   `V8Inspector::ManagedChannel`, and `V8InspectorSession::Inspectable`. Give
   new virtual methods there a default implementation, and change a signature
   in steps: add an overload whose default forwards to the old one (like
   `consoleAPIMessage()`), and remove the old one only after embedders migrated.
2. Expose new debugging features through the protocol rather than new C++
   embedder API; profiling features in `v8-profiler.h` are the exception.
3. Mark new domains, commands, events, parameters, and types `experimental`.
4. Model expected outcomes as return values, not errors. For example,
   `Debugger.nextWasmDisassemblyChunk` returns an empty chunk at the end of the
   stream.

Do not flag changes that intentionally stabilize an existing experimental item,
or new non-virtual helpers.

**Why.** A new pure virtual or changed signature breaks embedder builds or
silently bypasses their overrides, non-experimental protocol items cannot be
changed incompatibly later, and clients should not need to match error strings
to detect normal outcomes.
