---
name: v8/inspector-value-mirror-slot-independence
description: Keep ValueMirror and RemoteObject output for a JS value independent of the property, such as [[Prototype]], through which the value was reached.
rubric: correctness
severity: blocking
citations:
  - path: src/inspector/value-mirror.h
    quote: |-
      static std::unique_ptr<ValueMirror> create(v8::Local<v8::Context> context,
                                                   v8::Local<v8::Value> value);
  - path: src/inspector/value-mirror.cc
    quote: |-
      String16 descriptionForObject(v8::Isolate* isolate,
                                    v8::Local<v8::Object> object) {
        return constructorNameForObject(isolate, object);
      }
---

**Rule.** In `src/inspector/`, given the same caller-chosen `WrapOptions`, a JS
value's `RemoteObject` (`type`, `subtype`, `className`, `description`, preview)
depends only on the value. It must be the same whether the value is evaluated
standalone, found in a collection, or reached through a named, private, or
internal property such as `[[Prototype]]`. Do not change these fields based on
the property name or parent object. This covers modes, flags (including
`WrapOptions` fields), `create*` variants, mirror subclasses, and later
`setDescription()` or `setClassName()` calls in `InjectedScript` or protocol
agents.

Do not flag preview limits, synthetic mirrors such as `LocationMirror`, or code
that decides which properties to list or which getters to call, such as preview
allowlists and blocklists or the `__proto__` getter skip.

**Why.** The same object must look the same wherever it appears, or DevTools
shows conflicting labels, such as `description` disagreeing with `className`.
Property-specific labels belong in the frontend.

## Example

Bad:

```cpp
ValueMirrorMode mode = propertyName == "[[Prototype]]"
                           ? ValueMirrorMode::kPrototype
                           : ValueMirrorMode::kDefault;
auto wrapper = createValueMirror(context, value, mode);
```

Good:

```cpp
auto wrapper = ValueMirror::create(context, value);
mirrors->emplace_back(InternalPropertyMirror{propertyName, std::move(wrapper)});
```
