---
name: v8/official-architectures-only
description: Do not flag missing updates for community-maintained architecture ports on CLs targeting officially supported architectures.
rubric: change_scope
severity: nit
citations:
  - path: docs/security/triaging.md
    quote: >-
      V8 does contain architecture ports or projects that are not officially
      supported by Chromium.
---

**Rule.** Only `x64`, `ia32`, `arm64`, and `arm` are officially supported V8
architectures. On CLs modifying those ports, do not flag missing updates or
build/runtime breakage on community-maintained ports (`riscv32`, `riscv64`,
`loong64`, `mips64`, `ppc64`, `s390x`), and do not ask the author to update or
CC port owners unless the CL already edits or explicitly targets that port.

**Why.** Community ports are maintained asynchronously by their respective port
teams after upstream changes land (see `docs/ports.md`).
