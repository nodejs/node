# V8 Debugger Security

`src/debug/` implements V8's internal debugger and embedder debug interface. It inherits V8's overall threat model, OS-sandboxed process model, Rule of Two compliance, compromised-embedder assumptions, and bug reporting from [V8 Security Guidance](../../SECURITY.md). This document describes only debugger-specific deltas.

## Scope and Precedence

*   **Reachable without a debugger:** Vulnerabilities in `src/debug/` reachable from ordinary untrusted JavaScript or WebAssembly execution without an active debugger session follow [V8 Security Guidance](../../SECURITY.md) and reproduce per [Reproducing Security Bugs](../../docs/security/reproducing-bugs.md) (e.g., `d8 --run-as-security-poc` or Chrome).
*   **Debugger-only entry points:** Code paths reachable only when a debugger delegate or Chrome DevTools Protocol (CDP) session is active follow the severity, client-trust, `contextGroupId` isolation, and reproduction rules in [V8 Inspector Security](../inspector/SECURITY.md).

## Local Deltas and Non-Bugs

*   **Side-effect-free debug evaluation:** Side-effect detection during eager console evaluation and autocomplete (`throwOnSideEffect`) is a best-effort UX heuristic rather than a general sandbox. Mutating JavaScript state in the inspected context is not a security bug unless it causes memory corruption, crosses a `contextGroupId` isolation boundary, or lets page script stash privileged Console Command Line API helpers across cross-origin frames sharing a `contextGroupId`.
*   **Debugger-only assertions and developer flags:** `DCHECK` failures are assumed to indicate memory corruption unless proven otherwise; debugger-only `DCHECK` failures and deterministic safe release `CHECK` or `SBXCHECK` crashes have no security impact only once release execution is confirmed safe without memory corruption or security boundary violations (such as cross-`contextGroupId` leaks). Code paths gated behind off-by-default developer flags (such as `--wasm-gdb-remote`) also have no security impact (see [Triaging Security Bugs](../../docs/security/triaging.md)).
