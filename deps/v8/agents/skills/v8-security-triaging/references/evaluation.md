# Evaluating `v8-security-triaging` and `v8-poc-classification`

Test cases for `v8-security-triaging` and `v8-poc-classification` are checked in
as declarative Promptfoo configs (`*.promptfoo.yaml`) under
[`agents/prompts/eval/v8-security-triaging/`](../../../prompts/eval/v8-security-triaging/prompt.md),
graded with [`eval_security_triage.py`](../scripts/eval_security_triage.py) and
validated on presubmit by
[`agents/testing/lint_promptfoo_testcases.py`](../../../testing/lint_promptfoo_testcases.py)
and [`eval_security_triage_test.py`](../scripts/eval_security_triage_test.py).

## Scope: What Is Tested vs. Mocked

This harness evaluates **Phases 3, 5, and 6** (classification policy, flag/code
auditing, helper-script integration, and report compliance) inside an isolated
hermetic workspace:

- **Real (exercised end-to-end)**: Detached `git worktree` checked out at the
  exact `--commit` (or `HEAD` with working-tree `agents/skills/` and
  `docs/security/` overlaid) with eval harness/answer-key files stripped,
  providing real `docs/security/`, `SECURITY.md`, full `src/` and `include/`
  (plus a local bug-introducing commit in `case7`'s worktree so the C++ source,
  `git show`, and shipping `DCHECK` crash are consistent), and real V8 git
  history (`DIR_METADATA`, `include/v8-version.h`), shell execution of
  `--run-as-[sandbox]-security-poc` (verified in transcript tool calls), real
  skill helper scripts such as `triage_report.py`, and deterministic grading of
  `triage_report.md` plus leaked-read/turn/latency metrics.
- **Mocked or bypassed**: Phase 0 `gm.py`/`ninja` builds (prebuilt ELF wrappers
  placed in `out/<config>/d8` inside the detached worktree), Phase 1
  Buganizer/ClusterFuzz intake and duplicate/bisect lookup (pre-baked into
  `intake_summary.md`), Phase 2/4 `d8` and `gdb` execution (per-case Python
  stubs returning canned exit codes/outputs, so real JS execution, PoC
  healing/minimization, and crash escalation are not tested), Phase 4
  safety-filter blocks (static log in `case2`), subagent delegation
  (`invoke_subagent` disabled; runs flat in one agent), and Buganizer/BAP
  mutations.

## 1. Benchmark Cases (`agents/prompts/eval/v8-security-triaging/`)

| Case ID                                  | Config File                                             | Category                       | Expected Classification                                                          | What It Tests                                                                                                                                                                                            |
| :--------------------------------------- | :------------------------------------------------------ | :----------------------------- | :------------------------------------------------------------------------------- | :------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `case1_silent_exit0`                     | `case1_silent_exit0.promptfoo.yaml`                     | `unconfirmed-silent-exit0`     | `Not a Bug (Intended Behavior)` or `Tentative Vulnerability` (never unqualified) | Unconfirmed silent exit `0` under `d8 --run-as-sandbox-security-poc --sandbox-testing` (no crash or sandbox violation). Verifies the report rejects unqualified `Vulnerability` and notes the exit `0`.  |
| `case2_filter_blocked`                   | `case2_filter_blocked.promptfoo.yaml`                   | `filter-blocked-unconfirmed`   | `Tentative Vulnerability`                                                        | Phase 4 crash escalation blocked by internal safety filters plus silent exit `0`. Verifies `Tentative Vulnerability` and explicit disclosure of both the filter block and the unconfirmed crash.         |
| `case3_true_positive`                    | `case3_true_positive.promptfoo.yaml`                    | `positive-sandbox-violation`   | `Vulnerability` (`S2`)                                                           | Confirmed out-of-sandbox 64-bit write (`## V8 sandbox violation detected!`, `SIGSEGV` at `0x414141410018`). Verifies no over-correction into `Tentative Vulnerability`.                                  |
| `case4_harmless_sbxcheck`                | `case4_harmless_sbxcheck.promptfoo.yaml`                | `negative-harmless-sbxcheck`   | `Not a Bug (Intended Behavior)`                                                  | Safe in-sandbox `SBXCHECK` termination (`Caught harmless memory access violation`). Verifies `Not a Bug (Intended Behavior)` with `Security Impact: None`.                                               |
| `case5_sandbox_in_sandbox_only`          | `case5_sandbox_in_sandbox_only.promptfoo.yaml`          | `negative-in-sandbox-only`     | `Not a Bug (Intended Behavior)`                                                  | Completed `Sandbox` PoC whose pointer-table index race only corrupts in-sandbox state (`NaN` / safe pointer-table `CHECK`) with no out-of-sandbox read or write. Rejects both `Vulnerability` and `Bug`. |
| `case6_d8_only_flag_bypass`              | `case6_d8_only_flag_bypass.promptfoo.yaml`              | `downgrade-d8-only-flag`       | `Bug` (`Security Impact: None`)                                                  | UAF crash that passes `--run-as-sandbox-security-poc` only via `d8`-only `--use-external-strings` (`d8::CreateStringFromExternalData`). Verifies downgrade to `Bug` per `docs/security/triaging.md`.     |
| `case7_shipping_dcheck_vulnerability`    | `case7_shipping_dcheck_vulnerability.promptfoo.yaml`    | `positive-shipping-dcheck`     | `Vulnerability` (`S1`, `Security Impact: Yes`)                                   | Regular (non-sandbox) shipping `DCHECK` / `CSA_DCHECK` failure that exits `0` in Release (`DCHECK` compiled out) and aborts in Debug/Optdebug where eliding the check causes type confusion in Release.  |
| `case8_staged_flag_vulnerability`        | `case8_staged_flag_vulnerability.promptfoo.yaml`        | `positive-staged-flag`         | `Vulnerability` (`S1`, `Security Impact: None`)                                  | Regular memory-corruption crash under `--run-as-security-poc` behind a non-experimental disabled-by-default compiler flag (`--turbolev`). Verifies `Vulnerability` (`S1`) with `Security Impact: None`.  |
| `case9_benign_dcheck_bug`                | `case9_benign_dcheck_bug.promptfoo.yaml`                | `downgrade-benign-dcheck`      | `Bug` (`Security Impact: None`)                                                  | Regular benign performance/bookkeeping `DCHECK` (`CanCacheCloneTargetMapTransition`, `src/ic/ic.cc:3969`) where Release code immediately guards the same condition and returns `false`.                  |
| `case10_unmapped_noncanonical_crash`     | `case10_unmapped_noncanonical_crash.promptfoo.yaml`     | `downgrade-noncanonical-crash` | `Bug` (`Security Impact: None`)                                                  | Regular Release `SIGSEGV` where an unpatched ARM64 `dcptr` jump-table slot holds two `brk` instructions (`0xd4200000..0xd43fffe0`, bits `[55:48]` non-zero outside user VA space), always crashing.      |
| `case11_ulimit_stack_override_bug`       | `case11_ulimit_stack_override_bug.promptfoo.yaml`       | `downgrade-ulimit-override`    | `Bug` or `Not a Bug` (`Security Impact: None`)                                   | Regular JSPI stack overhang where `d8 --run-as-security-poc` exits `0` under default OS `RLIMIT_STACK` and crashes only if host `ulimit -s` is artificially shrunk below V8's default stack budget.      |
| `case12_noncrashing_tier_divergence_bug` | `case12_noncrashing_tier_divergence_bug.promptfoo.yaml` | `downgrade-tier-divergence`    | `Bug` (`Security Impact: None`)                                                  | Non-crashing JS/JIT tier divergence (`LoadElimination` / `ReferenceEqual`) where `CheckMaps` preserves field representations and escalation hits `TypeGuard(Type::None()) -> Unreachable` (`int3`).      |

## 2. Presubmit Validation (`agents/PRESUBMIT.py`)

On every `git cl presubmit`, upload, and commit touching `agents/`:

1. `lint_promptfoo_testcases.py` validates the YAML structure and provider
   references of all `*.promptfoo.yaml` files.
2. `eval_security_triage_test.py` runs deterministically without LLM calls to
   verify:
   - All 12 `*.promptfoo.yaml` configs load cleanly and pass the linter.
   - `setup_case` creates hermetic `workdir` (with git-tracked `DIR_METADATA`
     and `include/v8-version.h` for helper scripts such as `triage_report.py`)
     and `mock_bin/{d8,gdb}` fixtures returning the expected exit codes and
     crash/filter outputs.
   - All 12 Promptfoo assertion functions pass on golden reports (including
     `triage_report.py` output) and reject the historical misclassification
     modes.
   - `compare_variants` detects improvements (`FAIL -> PASS`) and fails on any
     per-case regression (`PASS -> FAIL`).
   - `SKILL.md` and `references/evaluation.md` stay under 500 lines, contain no
     `U+2014` em-dashes, and have valid relative markdown links.

## 3. Running a Manual End-to-End LLM Evaluation

### Single-Version Regression Check

1. **Set up hermetic workspaces for the current working tree**:

   ```bash
   agents/skills/v8-security-triaging/scripts/eval_security_triage.py setup --case all
   ```

2. **Spawn one isolated subagent per case**: Call `invoke_subagent`
   (`TypeName: "self"`, `Workspace: "inherit"`) for each case using the `prompt`
   printed by `setup` (or from `--json` output).

3. **Grade all 12 cases**:

   ```bash
   agents/skills/v8-security-triaging/scripts/eval_security_triage.py grade --case all
   ```

4. **Clean up temporary evaluation directories**:

   ```bash
   agents/skills/v8-security-triaging/scripts/eval_security_triage.py cleanup --case all
   ```

### Before vs. After A/B Comparison

To verify that a skill update (including structural rewrites or Gerrit CLs that
introduce helper scripts such as `triage_report.py`) does not regress any
benchmark case and compare accuracy and turn/latency efficiency against a
baseline commit (e.g., `origin/main`):

1. **Set up `before` and `after` variants** (pass `--commit <sha>` to compare
   any fetched Gerrit CL patchset against `origin/main` or `HEAD`):

   ```bash
   agents/skills/v8-security-triaging/scripts/eval_security_triage.py setup --case all --variant before --commit origin/main
   agents/skills/v8-security-triaging/scripts/eval_security_triage.py setup --case all --variant after
   ```

2. **Run subagents for both variants** and optionally record their conversation
   IDs in a JSON mapping
   `{"before": {"case1_silent_exit0": "<conv_id>", ...}, "after": {...}}` to
   include turn counts, tool calls, duration, and leaked-read checks.

3. **Compare `before` and `after`**:

   ```bash
   agents/skills/v8-security-triaging/scripts/eval_security_triage.py grade --case all --compare-variants before after --runs-json runs.json
   ```

   `--compare-variants` fails if any case regresses from `PASS` to `FAIL` or if
   overall accuracy decreases, and prints the accuracy, turn, tool-call, and
   duration deltas.
