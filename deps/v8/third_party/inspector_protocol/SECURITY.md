# V8 Inspector Protocol Security

`third_party/inspector_protocol/` contains the rolled `.pdl` protocol code generator and the runtime CBOR/JSON message parser, serializer, and command dispatcher used by the V8 Inspector. It inherits V8's overall threat model, OS-sandboxed process model, Rule of Two compliance, compromised-embedder assumptions, and bug reporting from [V8 Security Guidance](../../SECURITY.md).

## Scope and Local Deltas

*   **Build-time generator scripts:** `.pdl` code-generation scripts and templates do not ship in production binaries and are out of scope per [V8 Security Guidance](../../SECURITY.md#scope).
*   **Runtime protocol handling:** Runtime message parsing, serialization, and command dispatch execute only on active Chrome DevTools Protocol (CDP) sessions and follow [V8 Inspector Security](../../src/inspector/SECURITY.md). They must maintain memory safety over malformed CDP wire inputs and untrusted JavaScript payloads, enforce bounded input length and nesting checks, and preserve `sessionId` and response `id` framing.
*   **Non-bugs:** Structured protocol parse or parameter errors, schema-only protocol definitions, and CDP-only `DCHECK` or deterministic safe release `CHECK` crashes on malformed CDP inputs once release execution is confirmed safe without memory corruption or security boundary violations have no security impact (see [Triaging Security Bugs](../../docs/security/triaging.md)).
