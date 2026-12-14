# V8 Inspector Security Framework

This document defines V8 Inspector (`src/inspector/`, the Chrome DevTools Protocol implementation in V8) deltas on top of [V8 Security Guidance](../../SECURITY.md), which covers V8's overall threat model, OS-sandboxed process model, Rule of Two compliance, compromised-embedder assumptions, and Chromium security policies.

## Evaluating Severity

The severity of a security vulnerability in the V8 Inspector is determined by the level of user interaction required to trigger it.

*   **High Severity:** Vulnerabilities that can be exploited with minimal user interaction, such as simply opening DevTools (establishing a CDP connection and starting a session) or those that trigger automatically upon connection.
*   **Low Severity:**
    *   Vulnerabilities requiring the user to perform a complex series of manual steps within the DevTools UI.
    *   Issues that assume the attacker already possesses an established CDP connection (e.g., via a malicious debugger extension or a compromised client).
*   **CDP-Only Assertions:** `DCHECK` failures are assumed to indicate memory corruption unless proven otherwise. CDP-only `DCHECK` failures and deterministic safe release `CHECK` or `SBXCHECK` crashes have no security impact only once release execution is confirmed safe without memory corruption or security boundary violations (such as cross-`contextGroupId` leaks); see [Triaging Security Bugs](../../docs/security/triaging.md).

## Reproductions and Proof-of-Concepts

To be considered a valid security vulnerability, a proof-of-concept (PoC) or reproduction **must** be reproducible using the `inspector-test` harness, or in Chrome when embedder integration is involved.

*   **Invalid Reproductions:** Reproductions using `d8 --enable-inspector` (removed in https://crbug.com/573042262) are **invalid**. `d8` processed CDP traffic synchronously, which could lead to behaviors—such as specific re-entrancy patterns—that do not exist in production environments like Chrome or the `inspector-test` harness.
*   **Rationale:** For example, re-entering the V8 Inspector while a CDP event is still on the stack is impossible in Chrome or `inspector-test`, but may appear possible in `d8` due to its synchronous nature.
*   **Test-Only Cross-Context Helpers:** Reproductions in `inspector-test` that rely on test-only bindings (such as `inspector.addInspectedObject`) to pass JavaScript references or construct synchronous call stacks across distinct context groups in ways that Blink's `BindingSecurity` prevents across origins are **invalid**, unless the same cross-context-group state can be reached in production Chrome (for example, via a Blink nested message loop such as `window.alert()` or `window.print()`).

## Security Goals and Boundaries

The V8 Inspector operates under the following security principles:

*   **Privileged Access:** Access to the Chrome DevTools Protocol is inherently privileged. While the V8 Inspector itself cannot enforce connection security, embedders must ensure that establishing a CDP connection requires explicit, non-trivial user authorization.
*   **Trusted vs. Untrusted CDP Clients:** Untrusted clients should only be granted access to CDP domains that can be strictly scoped to the specific frame or worker context group they are authorized to inspect. For example, the `HeapProfiler` domain is restricted because heap snapshots expose the memory layout and content of the entire V8 isolate, potentially leaking data from other contexts.
    *   **Context Group Mapping vs. Shared Isolate:** In Chrome, a `contextGroupId` maps to a top-level frame tree (`LocalFrameRoot` / tab) or worker, not a security origin or ECMA-262 Agent Cluster. In-process cross-origin same-site iframes share their parent tab's `contextGroupId`, while same-site popups (`window.open`) in the same `BrowsingInstance` have separate `contextGroupId`s yet share the same `v8::Isolate`, compilation cache, call stack, and `V8Debugger`. Because a `v8::Isolate` is not a security boundary, full origin isolation requires embedder-level process/isolate separation or isolate-wide permission checks.
    *   **Cross-Context-Group Execution and State Access:** Within a shared isolate, untrusted CDP clients (`V8Inspector::kUntrusted`, such as `chrome.debugger` extensions) must not be able to execute JavaScript in, mutate state of, or inspect runtime variable values from execution contexts belonging to another `contextGroupId` (for example, via shared compilation cache state, `Runtime.terminateExecution`, `Runtime.getHeapUsage`, or evaluating on another context group's stack frame when a Blink nested message loop puts multiple context groups on the paused V8 stack).
    *   **Cross-Context-Group Stack Traces:** Stack trace location metadata (`functionName`, `scriptId`, `url`, `lineNumber`, `columnNumber` in `Runtime.StackTrace` or `Debugger.getStackTrace`) attached to console messages, exceptions, or async stack traces may include frames from other context groups when a call chain or nested message loop spans context groups in the same `v8::Isolate`. Exposing stack trace frame locations across context groups sharing an isolate is **working as intended** and is not considered a security vulnerability.
*   **Memory Corruption:** Memory corruption within the V8 Inspector or the V8 heap triggered via CDP is treated like regular JavaScript memory corruption under [V8 Security Guidance](../../SECURITY.md) when an untrusted page triggers it with minimal user interaction (e.g., opening DevTools), whereas issues requiring complex manual steps in the DevTools UI or assuming an already-established CDP connection (such as an extension with the `debugger` permission sending crafted command sequences) are Low Severity per [Evaluating Severity](#evaluating-severity).
*   **Data Access:** Providing access to data outside established security boundaries (e.g., local filesystem paths) is only permissible if it can be guaranteed that the user already has legitimate access to that data.
*   **Social Engineering:** Tricking a user into performing unsafe actions, such as executing malicious code via the console, is considered a UX or social engineering challenge rather than a protocol vulnerability.
*   **Inspector Detection:** Preventing inspected code from detecting the presence of the V8 Inspector is a non-goal. It is not considered a vulnerability if a script can determine whether it is being debugged or if a CDP session is active.

## Reporting Vulnerabilities

To report a security issue, follow [V8 Security Guidance](../../SECURITY.md#reporting-security-bugs) and specify that the issue pertains to the V8 Inspector.
