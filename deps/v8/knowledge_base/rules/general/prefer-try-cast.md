---
name: v8/prefer-try-cast
description: Prefer TryCast<Foo>(value, &out) (or TryCast(value, &out)) over paired Is<Foo>(value) / IsFoo(value) checks followed by Cast<Foo>(value).
rubric: readability
severity: should_fix
citations:
  - path: src/objects/casting.h
    quote: >-
      TryCast<T>(value, &out) casts value to a tagged object of type T and
      writes the value to out, returning true if the cast succeeded and false if
      it failed.
  - path: docs/heap/pointer-tagging.md
    quote: >-
      Runs Is<T>(value); if true, assigns *out = UncheckedCast<T>(value) and
      returns true.
---

**Rule.** Prefer `TryCast` over pairing a runtime type check (`Is<Foo>(value)`
or legacy `IsFoo(value)`) with a subsequent downcast (`Cast<Foo>(value)`,
`SbxCast<Foo>(value)`, `TrustedCast<Foo>(value)`, `CheckedCast<Foo>(value)`, or
`UncheckedCast<Foo>(value)`):

1. **Combine guarded check-and-cast pairs with `TryCast`**: Whenever a branch or
   early-return guard tests `Is<Foo>(value)` / `IsFoo(value)` and then casts
   `value` to `Foo`, replace the pair with `TryCast<Foo>(value, &out)` (or
   `TryCast(value, &out)`, deducing `Foo` from `out`). Use C++17 `if`
   initializers (`if (Tagged<Foo> foo; TryCast(value, &foo))`) so the narrowed
   variable stays scoped to the branch where the check succeeded, including in
   `else if` chains and `&&` conditions.
2. **Applies to tagged holders, handles, C++ hierarchies, and IR nodes**:
   `v8::internal::TryCast` supports `Tagged<T>`, `DirectHandle<T>`,
   `IndirectHandle<T>`, and non-GCed C++ base pointers/references with
   `CastTraits<T>`. For compiler IR nodes that provide a pointer-returning
   member `TryCast<Op>()` (such as Maglev `NodeBase::TryCast<T>()` and
   Turboshaft `Operation::TryCast<Op>()`), likewise prefer `TryCast<Op>()` over
   paired `Is<Op>()` + `Cast<Op>()`.
3. **Scope**:
   - Do not flag `Is<Foo>(value)` / `IsFoo(value)` when `value` is not cast to
     `Foo` afterward (for example, returning a boolean, asserting a `DCHECK`, or
     branching without using `value` as `Foo`).
   - Do not flag casts from an untrusted `Object` / `HeapObject` to a
     `TrustedObject` subclass, where `TryCast` is statically disallowed
     (use `OutsideSandboxCast<T>` instead).
   - Do not flag `IsFoo(value, cage_base)` or other overloads that require an
     extra `PtrComprCageBase` / `Isolate` parameter not accepted by `TryCast`,
     or types that do not define `CastTraits`.
   - Do not flag disjunctive conditions (such as `if (Is<Foo>(a) || Is<Bar>(b))`)
     where `Foo` is not guaranteed to hold in the guarded block.

**Why.** Pairing `Is<Foo>` with `Cast<Foo>` (or `SbxCast` / `CheckedCast`)
duplicates the runtime type check: `Cast<Foo>` re-runs `Is<Foo>` in debug
builds, and `SbxCast` / `CheckedCast` re-run it in release builds too. It also
helps avoid TOCTOU (Time-of-Check to Time-of-Use) issues: calling
`Is<Foo>(expr)` and then `Cast<Foo>(expr)` re-evaluates `expr` (which can
re-fetch a mutable or in-sandbox field between the check and the cast) and
reads an in-sandbox object's map twice. `TryCast` evaluates the expression and
checks the type once, performs `UncheckedCast` on success, narrows the static
type immediately in the condition, and prevents mismatched `Is<A>` / `Cast<B>`
bugs.

## Examples

Bad:

```cpp
// 1. Separate Is<T> and Cast<T> in a conditional branch:
if (Is<JSArray>(obj)) {
  Tagged<JSArray> array = Cast<JSArray>(obj);
  ProcessArray(array);
}

// 2. Repeated Cast<T> inside a compound condition:
if (Is<JSFunction>(obj) && Cast<JSFunction>(obj)->shared()->is_wrapped()) {
  HandleWrapped(Cast<JSFunction>(obj));
}

// 3. Early-return guard followed by Cast<T>:
if (!Is<String>(handle)) return;
DirectHandle<String> str = Cast<String>(handle);
UseString(str);

// 4. Separate Is<T> and SbxCast<T> on a 1:N TrustedObject union:
if (Is<BytecodeArray>(data)) {
  Tagged<BytecodeArray> bytecode = SbxCast<BytecodeArray>(data);
  InspectBytecode(bytecode);
}
```

Good:

```cpp
// 1. Narrow once with an if-initializer and TryCast:
if (Tagged<JSArray> array; TryCast(obj, &array)) {
  ProcessArray(array);
}

// 2. Reuse the narrowed variable in the rest of the condition and body:
if (Tagged<JSFunction> fn; TryCast(obj, &fn) && fn->shared()->is_wrapped()) {
  HandleWrapped(fn);
}

// 3. Combine the early-return guard and cast:
DirectHandle<String> str;
if (!TryCast(handle, &str)) return;
UseString(str);

// 4. Single check-and-cast for 1:N TrustedObject narrowing:
if (Tagged<BytecodeArray> bytecode; TryCast(data, &bytecode)) {
  InspectBytecode(bytecode);
}
```
