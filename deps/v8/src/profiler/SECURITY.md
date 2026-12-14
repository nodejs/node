# V8 Profiler Security

`src/profiler/` (along with `include/v8-profiler.h`) implements V8's CPU and heap profilers. It inherits V8's overall threat model, OS-sandboxed process model, Rule of Two compliance, compromised-embedder assumptions, and bug reporting from [V8 Security Guidance](../../SECURITY.md). Applicable security rules depend on which exposure surface reaches the code.

## Exposure Surfaces

*   **Web-exposed JS Self-Profiling (`window.Profiler`):** CPU profiling reachable directly from untrusted web script with DevTools closed (`Document-Policy: js-profiling`) follows [V8 Security Guidance](../../SECURITY.md). It must maintain memory safety and preserve per-context sample filtering and cross-origin script metadata restrictions so cross-origin script URLs or stack frames are not leaked.
*   **Trusted-only CDP profiling (`Profiler` and `HeapProfiler` domains):** Full heap snapshots and isolate-wide CPU profiles span all contexts sharing an isolate and are exposed only to fully trusted Chrome DevTools Protocol (CDP) sessions. Issues on these surfaces follow [V8 Inspector Security](../inspector/SECURITY.md), and including cross-context data from a shared isolate in trusted-session profiles or heap snapshots is intended behavior.
*   **Untrusted CDP object queries (`Runtime.queryObjects`):** Prototype-matching heap object queries reachable from untrusted CDP sessions (such as debugger extensions) follow [V8 Inspector Security](../inspector/SECURITY.md) and must filter returned objects to the caller's authorized `contextGroupId`.

## Local Non-Bugs

*   **CDP-only assertions:** `DCHECK` failures are assumed to indicate memory corruption unless proven otherwise; `DCHECK` failures and deterministic safe release `CHECK` or `SBXCHECK` crashes reachable only via CDP profiling or object-query commands (and not reachable from ordinary script or `window.Profiler`) have no security impact only once release execution is confirmed safe without memory corruption or security boundary violations (such as cross-`contextGroupId` leaks); see [Triaging Security Bugs](../../docs/security/triaging.md).
