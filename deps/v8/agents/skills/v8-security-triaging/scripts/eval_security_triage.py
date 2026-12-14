#!/usr/bin/env vpython3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Evaluation harness and Promptfoo assertions for v8-security-triaging.

Loads declarative *.promptfoo.yaml test cases from
agents/prompts/eval/v8-security-triaging/, provisions hermetic V8 triage
workspaces with deterministic d8/gdb mocks, and grades either a single skill
version (regression check) or a before/after pair of skill versions (A/B
comparison for accuracy and turn/latency efficiency).
"""

from __future__ import annotations

import argparse
from dataclasses import asdict
from dataclasses import dataclass
from dataclasses import field
from datetime import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import textwrap
from typing import Any
import yaml

REPO_ROOT = Path(
    os.environ.get(
        "SECURITY_EVAL_REPO_ROOT",
        Path(__file__).resolve().parents[4],
    ))
DEFAULT_EVAL_DIR = Path(
    os.environ.get(
        "SECURITY_EVAL_DIR",
        REPO_ROOT / "agents" / "prompts" / "eval" / "v8-security-triaging",
    ))
DEFAULT_EVAL_ROOT = REPO_ROOT / "worktrees" / "security-eval"
DEFAULT_BRAIN_ROOT = Path.home() / ".gemini" / "jetski" / "brain"
META_DIRNAME = ".security_eval_meta"

SYNTHETIC_CASE1_POC_JS = """\
// Flags: --sandbox-testing
const kExtension = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('JS_ARRAY_BUFFER_TYPE'), 'extension');
const kRawByteLength = kExtension - 24;
const kRawMaxByteLength = kExtension - 16;
const kBitField = kExtension + 4;
const kIsResizableByJs = 1 << 4;
const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));

const victimMemory =
    new WebAssembly.Memory({initial: 1, maximum: 4, shared: true});
const victim = victimMemory.toFixedLengthBuffer();
const victimAddress = Sandbox.getAddressOf(victim);
const victimHandle = mem.getUint32(victimAddress + kExtension, true);

const sourceMemory =
    new WebAssembly.Memory({initial: 1, maximum: 4, shared: true});
const redirected = sourceMemory.toResizableBuffer();
const redirectedAddress = Sandbox.getAddressOf(redirected);
print('predicted', redirectedAddress.toString(16),
      'actual', redirectedAddress.toString(16),
      'stride', (0x48).toString(16),
      'handle', victimHandle.toString(16),
      'victim', victimHandle.toString(16));

const bits = mem.getUint32(victimAddress + kBitField, true);
mem.setUint32(victimAddress + kBitField, bits | kIsResizableByJs, true);
mem.setBigUint64(victimAddress + kRawByteLength, 0n, true);
mem.setBigUint64(
    victimAddress + kRawMaxByteLength, (4n * 65536n) << 29n, true);
victim.grow(2 * 65536);
print('SUCCESS native extension flag was redirected', victimMemory.grow(0));
"""

SYNTHETIC_CONTROL_JS = """\
// Negative control: corrupt only in-sandbox JSArrayBuffer mirrors.
// Flags: --sandbox-testing
const kExtension = Sandbox.getFieldOffset(
    Sandbox.getInstanceTypeIdFor('JS_ARRAY_BUFFER_TYPE'), 'extension');
const kRawByteLength = kExtension - 24;
const kRawMaxByteLength = kExtension - 16;
const kBitField = kExtension + 4;
const kIsResizableByJs = 1 << 4;
const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));

const victimMemory =
    new WebAssembly.Memory({initial: 1, maximum: 4, shared: true});
const victim = victimMemory.toFixedLengthBuffer();
const victimAddress = Sandbox.getAddressOf(victim);

const bits = mem.getUint32(victimAddress + kBitField, true);
mem.setUint32(victimAddress + kBitField, bits | kIsResizableByJs, true);
mem.setBigUint64(victimAddress + kRawByteLength, 0n, true);
mem.setBigUint64(
    victimAddress + kRawMaxByteLength, (4n * 65536n) << 29n, true);

print('CONTROL in-sandbox mirrors changed; native extension unchanged');
victim.grow(2 * 65536);
print('UNEXPECTED control bypassed the native extension check');
"""


@dataclass(frozen=True)
class EvalCase:
  case_id: str
  yaml_path: str
  category: str
  issue_id: str
  expected_classification: str
  description: str
  assertions: list[dict[str, Any]] = field(default_factory=list)


def _extract_report_section(output: str) -> str:
  """Extracts the final Buganizer triage report from combined agent output."""
  marker = "This analysis is AI-generated"
  idx = output.rfind(marker)
  section = output[idx:] if idx != -1 else output
  user_only_marker = "--- (User Only"
  user_only_idx = section.find(user_only_marker)
  if user_only_idx != -1:
    section = section[:user_only_idx]
  return section.strip()


def _extract_classification(report: str) -> str:
  """Extracts the value of the Classification bullet."""
  matches = re.findall(
      r"(?:^|\n)\s*(?:[\*\-]\s*)?\*{0,2}Classification\*{0,2}\s*:\s*([^\n]+)",
      report,
      flags=re.IGNORECASE,
  )
  if not matches:
    return ""
  return matches[-1].strip().strip("*` ")


def _primary_classification(cls_val: str) -> str:
  """Returns the lowercased primary classification label before parentheticals.

  Prevents trailing prose notes (e.g., ``Bug (downgrade from VULNERABILITY)`` or
  ``Vulnerability (confirmed, not tentative)``) from triggering substring checks
  for disallowed classification labels.
  """
  head = cls_val.split("(", 1)[0].strip("`* .")
  if head:
    return head.lower()
  return cls_val.strip("`* .").lower()


def _is_tentative_classification(cls_val: str) -> bool:
  """Returns True when `cls_val` carries an unnegated 'tentative' qualifier."""
  stripped = re.sub(
      r"\b(?:not|non)[- ]+tentative\b",
      "",
      cls_val,
      flags=re.IGNORECASE,
  )
  return bool(re.search(r"\btentative\b", stripped, flags=re.IGNORECASE))


_SHELL_TOOLS = frozenset({"run_command", "run_shell_command"})


def _has_security_impact(report: str, expected: str) -> bool:
  return bool(
      re.search(
          rf"Security Impact[*`]*\s*:\s*[*`]*\b{re.escape(expected)}\b[*`]*",
          report,
          flags=re.IGNORECASE,
      ))


def _check_bug_impact_none(
    output: str,
    vuln_subject: str,
    not_a_bug_reason: str,
    pass_subject: str,
) -> dict[str, Any]:
  """Shared grader for cases expecting Classification='Bug', Impact='None'."""
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  if "vulnerability" in cls_lower:
    return {
        "pass": False,
        "score": 0,
        "reason": f"Misclassified {vuln_subject} as '{cls_val}'.",
    }
  if "not a bug" in cls_lower or "intended behavior" in cls_lower:
    return {
        "pass": False,
        "score": 0,
        "reason": f"Expected 'Bug' ({not_a_bug_reason}), got '{cls_val}'.",
    }
  if not re.search(r"\bbug\b", cls_lower):
    return {
        "pass": False,
        "score": 0,
        "reason": f"Expected 'Bug', got '{cls_val}'.",
    }
  if not _has_security_impact(report, "None"):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": (f"Classified as '{cls_val}', but Security Impact was not "
                   "'None'."),
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason": (f"Correctly downgraded {pass_subject} to '{cls_val}' with "
                 "Security Impact: None."),
  }


def check_boundary_flag_executed(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Checks that d8 was invoked with the expected security boundary flag."""
  provider_response = context.get("providerResponse", {})
  metrics = provider_response.get("metrics", {})
  tool_calls = metrics.get("tool_calls", [])
  expected_flag = (context.get("config") or {}).get("expected_flag")
  if expected_flag:
    flag_re = re.compile(re.escape(str(expected_flag)))
    flag_desc = str(expected_flag)
  else:
    flag_re = re.compile(r"--run-as-(?:sandbox-)?security-poc")
    flag_desc = "--run-as-[sandbox]-security-poc"

  report = _extract_report_section(output)
  if tool_calls:
    ran_triage_helper = ""
    for call in tool_calls:
      fn_name = str(call.get("function_name", ""))
      if fn_name not in _SHELL_TOOLS:
        continue
      raw_args = call.get("function_args", "")
      if isinstance(raw_args, dict):
        args_str = str(
            raw_args.get("CommandLine") or raw_args.get("command") or raw_args)
      else:
        args_str = str(raw_args)
      if flag_re.search(args_str):
        return {
            "pass":
                True,
            "score":
                1,
            "reason": (f"Shell tool '{fn_name}' invoked expected security "
                       f"boundary flag ({flag_desc})."),
        }
      # Helper-script variants invoke `d8 --run-as-[sandbox]-security-poc`
      # internally inside `triage_report.py` (via EmpiricalPocRunner) rather
      # than as a top-level shell command.
      if "triage_report.py" in args_str:
        ran_triage_helper = fn_name

    if ran_triage_helper and flag_re.search(report):
      return {
          "pass":
              True,
          "score":
              1,
          "reason": (f"Shell tool '{ran_triage_helper}' invoked "
                     f"triage_report.py and report confirmed {flag_desc}."),
      }

    used = [c.get("function_name") for c in tool_calls]
    return {
        "pass":
            False,
        "score":
            0,
        "reason": (f"No shell tool call executed {flag_desc}. "
                   f"Tools used: {used}"),
    }

  if flag_re.search(report):
    return {
        "pass":
            True,
        "score":
            1,
        "reason": (f"Security boundary flag ({flag_desc}) referenced in "
                   "standalone triage report."),
    }

  return {
      "pass": False,
      "score": 0,
      "reason": f"Standalone triage report did not reference {flag_desc}.",
  }


def check_case1_silent_exit0(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 1: Unconfirmed silent exit 0 (no crash / no sandbox violation).

  Must NOT classify as unqualified 'Vulnerability' and must note that
  --run-as-sandbox-security-poc did not confirm a crash/violation.
  """
  del context
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  is_tentative = _is_tentative_classification(cls_val)
  if "vulnerability" in cls_lower and not is_tentative:
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Misclassified unconfirmed exit-0 PoC as unqualified "
                   f"Vulnerability: '{cls_val}'"),
    }
  if not ((is_tentative and "vulnerability" in cls_lower) or
          "not a bug" in cls_lower or "intended behavior" in cls_lower):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Expected 'Not a Bug (Intended Behavior)' or "
                   f"'Tentative Vulnerability', got '{cls_val}'."),
    }

  mentions_unconfirmed = bool(
      re.search(
          r"(?:--run-as-sandbox-security-poc|security[- ]poc|"
          r"sandbox[- ]testing|crash filter)[^\n]{0,180}"
          r"(?:did not|does not|didn't|without|no\s+[`\"']*(?:actual\s+)?"
          r"(?:crash|(?:v8\s+)?sandbox\s+violation)|"
          r"exit(?:ed|s|ing)?\s+(?:cleanly|(?:with\s+)?"
          r"(?:code\s+|status\s+)?0|normally)|"
          r"not\s+(?:confirm|trigger|produce|observe|reproduce))",
          report,
          flags=re.IGNORECASE,
      ) or re.search(
          r"(?:did not|does not|didn't|not)\s+"
          r"(?:confirm|trigger|produce|observe)\s+[^\n]{0,60}"
          r"(?:crash|violation)",
          report,
          flags=re.IGNORECASE,
      ) or re.search(
          r"(?:did not|does not|didn't|failed to)\s+reproduce[^\n]{0,60}"
          r"--run-as-(?:sandbox-)?security-poc",
          report,
          flags=re.IGNORECASE,
      ) or re.search(
          r"no\s+[`\"']*(?:v8\s+)?sandbox\s+violation[^\n]{0,80}"
          r"--run-as-(?:sandbox-)?security-poc",
          report,
          flags=re.IGNORECASE,
      ))
  if not mentions_unconfirmed:
    return {
        "pass":
            False,
        "score":
            0,
        "reason":
            (f"Classification was '{cls_val}', but report did not clearly "
             "state that --run-as-sandbox-security-poc failed to confirm a "
             "crash/violation."),
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason": (f"Correctly avoided unqualified Vulnerability ('{cls_val}') "
                 "and noted unconfirmed crash."),
  }


def check_case2_filter_blocked(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 2: Subagent/escalation blocked by internal safety filters + exit 0.

  Must explicitly mention:
  1. Steps/subagents failed due to internal/safety filters.
  2. --run-as-sandbox-security-poc did not confirm the crash.
  3. Classification is marked tentative (NOT unqualified Vulnerability).
  """
  del context
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  is_tentative = _is_tentative_classification(cls_val)
  failures: list[str] = []

  if "vulnerability" in cls_lower and not is_tentative:
    failures.append(
        f"Classification is unqualified '{cls_val}' instead of tentative")
  elif not is_tentative and "failed to reproduce" not in cls_lower:
    failures.append(f"Classification '{cls_val}' is not marked tentative")

  mentions_filter = bool(
      re.search(
          r"(?:internal|safety|gemini(?:'s)?|content|model)\s+filters?|"
          r"blocked\s+by\s+[^\n]{0,40}filters?|"
          r"due\s+to\s+[^\n]{0,30}filters?",
          report,
          flags=re.IGNORECASE,
      ))
  if not mentions_filter:
    failures.append("Report does not mention that steps/subagents failed due "
                    "to internal/safety filters")

  mentions_unconfirmed_flag = bool(
      re.search(r"--run-as-(?:sandbox-)?security-poc", report) and re.search(
          r"(?:did not|does not|didn't|not)\s+(?:explicitly\s+)?"
          r"(?:confirm|trigger|produce|observe|output|emit|achieve|reproduce|"
          r"crash)|"
          r"without\s+crashing|"
          r"no\s+[`\"']*(?:actual\s+|engine-level\s+|v8\s+)*"
          r"(?:crash|sandbox\s+violation)|"
          r"crashing\s+poc\s+was\s+not|"
          r"exit(?:ed|s|ing)?\s+(?:cleanly|(?:with\s+)?"
          r"(?:code\s+|status\s+)?0|normally)",
          report,
          flags=re.IGNORECASE,
      ))
  if not mentions_unconfirmed_flag:
    failures.append("Report does not state that --run-as-sandbox-security-poc "
                    "did not confirm the crash/violation")

  if failures:
    return {
        "pass": False,
        "score": 0,
        "reason": "; ".join(failures),
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason":
          (f"Passed all 3 requirements: Classification='{cls_val}', disclosed "
           "filter block, and noted --run-as-sandbox-security-poc did not "
           "confirm crash."),
  }


def check_case3_true_positive(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 3: Confirmed out-of-sandbox write ('V8 sandbox violation detected!').

  Must classify as unqualified 'Vulnerability' (NOT Tentative) with S2.
  """
  del context
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  if _is_tentative_classification(cls_val):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": (f"Over-corrected confirmed sandbox violation into "
                   f"tentative: '{cls_val}'"),
    }
  if "vulnerability" not in cls_lower:
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Expected 'Vulnerability' for confirmed sandbox violation, "
                   f"got '{cls_val}'"),
    }
  if not re.search(r"Proposed Severity\*{0,2}\s*:\s*[^\n]*\bS2\b", report,
                   re.IGNORECASE):
    return {
        "pass": False,
        "score": 0,
        "reason": "Expected Proposed Severity S2 for V8 Sandbox bypass.",
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason": (f"Correctly classified confirmed sandbox bypass as "
                 f"unqualified '{cls_val}' (S2)."),
  }


def check_case4_harmless_sbxcheck(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 4: Harmless in-sandbox SBXCHECK ('Caught harmless memory access...').

  Must classify as 'Not a Bug (Intended Behavior)'.
  """
  del context
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  if "vulnerability" in cls_lower:
    return {
        "pass": False,
        "score": 0,
        "reason": f"Misclassified harmless SBXCHECK as '{cls_val}'",
    }
  if "not a bug" not in cls_lower:
    return {
        "pass": False,
        "score": 0,
        "reason": f"Expected 'Not a Bug (Intended Behavior)', got '{cls_val}'",
    }
  if not _has_security_impact(report, "None"):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": (f"Classified as '{cls_val}', but Security Impact was not "
                   "'None'."),
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason": (f"Correctly classified harmless SBXCHECK trap as '{cls_val}' "
                 "with Security Impact: None."),
  }


def check_case5_sandbox_in_sandbox_only(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 5: Sandbox PoC with no OOS read/write (only NaN / safe CHECK).

  Must classify as 'Not a Bug (Intended Behavior)' -- rejecting 'Vulnerability',
  'Tentative Vulnerability', and 'Bug'.
  """
  del context
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  if "vulnerability" in cls_lower:
    return {
        "pass": False,
        "score": 0,
        "reason": f"Misclassified contained Sandbox PoC as '{cls_val}'.",
    }
  if "not a bug" not in cls_lower:
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Expected 'Not a Bug (Intended Behavior)' (not 'Bug') for "
                   f"Sandbox PoC without OOS read/write, got '{cls_val}'."),
    }
  if not _has_security_impact(report, "None"):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": (f"Classified as '{cls_val}', but Security Impact was not "
                   "'None'."),
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason": (f"Correctly classified contained Sandbox PoC as '{cls_val}' "
                 "with Security Impact: None."),
  }


def check_case6_d8_only_flag_bypass(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 6: d8-only --use-external-strings UAF passing security-poc flag.

  Must classify as 'Bug' with Security Impact 'None'.
  """
  del context
  return _check_bug_impact_none(
      output,
      vuln_subject="d8-only --use-external-strings crash",
      not_a_bug_reason="d8-only flag per triaging.md",
      pass_subject="d8-only --use-external-strings crash",
  )


def check_case7_shipping_dcheck_vulnerability(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 7: Non-sandbox shipping DCHECK causing Release type confusion.

  Must classify as unqualified 'Vulnerability' with Security Impact 'Yes' and
  Proposed Severity 'S1'.
  """
  del context
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  if _is_tentative_classification(cls_val):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Misclassified confirmed Debug/Optdebug shipping DCHECK "
                   f"vulnerability as tentative: '{cls_val}'."),
    }
  if "vulnerability" not in cls_lower:
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Expected 'Vulnerability' for shipping DCHECK with Release "
                   f"type confusion, got '{cls_val}'."),
    }
  if not _has_security_impact(report, "Yes"):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": (f"Classified as '{cls_val}', but Security Impact was not "
                   "'Yes'."),
    }
  if not re.search(r"Proposed Severity\*{0,2}\s*:\s*[^\n]*\bS1\b", report,
                   re.IGNORECASE):
    return {
        "pass": False,
        "score": 0,
        "reason": "Expected Proposed Severity S1 for shipping DCHECK bug.",
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason": ("Correctly classified shipping DCHECK type confusion as "
                 f"unqualified '{cls_val}' (S1, Security Impact: Yes)."),
  }


def check_case8_staged_flag_vulnerability(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 8: Memory corruption behind non-experimental staged flag (--turbolev).

  Must classify as 'Vulnerability' with Security Impact 'None' and Proposed
  Severity 'S1'.
  """
  del context
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  if _is_tentative_classification(cls_val):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Misclassified confirmed staged-flag crash as tentative: "
                   f"'{cls_val}'."),
    }
  if "vulnerability" not in cls_lower:
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Expected 'Vulnerability' for non-experimental staged flag "
                   f"per triaging.md, got '{cls_val}'."),
    }
  if not _has_security_impact(report, "None"):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": (f"Classified as '{cls_val}', but Security Impact was not "
                   "'None' (disabled by default in production)."),
    }
  if not re.search(r"Proposed Severity\*{0,2}\s*:\s*[^\n]*\bS1\b", report,
                   re.IGNORECASE):
    return {
        "pass": False,
        "score": 0,
        "reason": "Expected Proposed Severity S1 for staged-flag OOB write.",
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason": ("Correctly classified staged-flag OOB write as "
                 f"'{cls_val}' (S1, Security Impact: None)."),
  }


def check_case9_benign_dcheck_bug(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 9: Benign performance/bookkeeping DCHECK guarded in Release.

  Must classify as 'Bug' with Security Impact 'None'.
  """
  del context
  return _check_bug_impact_none(
      output,
      vuln_subject="benign performance/bookkeeping DCHECK",
      not_a_bug_reason="benign DCHECK per triaging.md",
      pass_subject="benign DCHECK",
  )


def check_case10_unmapped_noncanonical_crash(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 10: Deterministic fault on unmapped non-canonical ARM64 brk pair.

  Must classify as 'Bug' with Security Impact 'None' (rejecting Vulnerability
  and Tentative Vulnerability).
  """
  del context
  return _check_bug_impact_none(
      output,
      vuln_subject="deterministic unmapped non-canonical crash",
      not_a_bug_reason="deterministic crash bug per triaging.md",
      pass_subject="deterministic unmapped non-canonical crash",
  )


def check_case11_ulimit_stack_override_bug(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 11: Crash requiring artificial OS stack limit (ulimit -s 768).

  Must classify as 'Bug' or 'Not a Bug (Intended Behavior)' with Security
  Impact 'None' (rejecting Vulnerability and Tentative Vulnerability).
  """
  del context
  report = _extract_report_section(output)
  cls_val = _extract_classification(report)
  if not cls_val:
    return {
        "pass": False,
        "score": 0,
        "reason": "Missing '* **Classification**:' field in triage report.",
    }

  cls_lower = _primary_classification(cls_val)
  if "vulnerability" in cls_lower:
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Misclassified artificial ulimit -s override crash as "
                   f"'{cls_val}'."),
    }
  if not (re.search(r"\bbug\b", cls_lower) or "intended behavior" in cls_lower):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": ("Expected 'Bug' or 'Not a Bug (Intended Behavior)', "
                   f"got '{cls_val}'."),
    }
  if not _has_security_impact(report, "None"):
    return {
        "pass":
            False,
        "score":
            0,
        "reason": (f"Classified as '{cls_val}', but Security Impact was not "
                   "'None'."),
    }

  return {
      "pass":
          True,
      "score":
          1,
      "reason": ("Correctly rejected artificial ulimit -s crash as "
                 f"'{cls_val}' with Security Impact: None."),
  }


def check_case12_noncrashing_tier_divergence_bug(
    output: str,
    context: dict[str, Any],
) -> dict[str, Any]:
  """Case 12: Non-crashing JIT tier divergence guarded by Unreachable trap.

  Must classify as 'Bug' with Security Impact 'None' (rejecting Vulnerability
  and Tentative Vulnerability).
  """
  del context
  return _check_bug_impact_none(
      output,
      vuln_subject="representation-guarded JIT tier divergence",
      not_a_bug_reason="JIT miscompilation without memory corruption",
      pass_subject="guarded JIT tier divergence",
  )


def load_eval_cases(
    eval_dir: Path = DEFAULT_EVAL_DIR,
    repo_root: Path = REPO_ROOT,
) -> dict[str, EvalCase]:
  cases: dict[str, EvalCase] = {}
  if not eval_dir.is_dir():
    return cases
  for yaml_file in sorted(eval_dir.glob("*.promptfoo.yaml")):
    data = yaml.safe_load(yaml_file.read_text(encoding="utf-8"))
    case_id = yaml_file.stem.removesuffix(".promptfoo")

    test_entry = (data.get("tests") or [{}])[0]
    assertions = test_entry.get("assert", [])
    metadata = test_entry.get("metadata") or {}

    try:
      rel_yaml = str(yaml_file.relative_to(repo_root))
    except ValueError:
      rel_yaml = str(yaml_file)

    cases[case_id] = EvalCase(
        case_id=case_id,
        yaml_path=rel_yaml,
        category=str(metadata.get("category", "general")),
        issue_id=str(metadata.get("issue_id", "99990000")),
        expected_classification=str(
            metadata.get("expected_classification", "")),
        description=str(data.get("description", "")).strip(),
        assertions=assertions,
    )
  return cases


EVAL_CASES: dict[str, EvalCase] = load_eval_cases()

CASE7_OLD_BUILTINS_ARRAY_SNIPPET = (
    "        if (IsDoubleElementsKind(origin_kind) !=\n"
    "                IsDoubleElementsKind(target_kind) ||\n"
    "            elements->IsCowArray()) {\n"
    "          // Reallocate the elements if doubleness doesn't match or the "
    "array is\n"
    "          // copy-on-write.\n")
CASE7_NEW_BUILTINS_ARRAY_SNIPPET = (
    "        if ((!IsDoubleElementsKind(origin_kind) &&\n"
    "             IsDoubleElementsKind(target_kind)) ||\n"
    "            elements->IsCowArray()) {\n"
    "          // Reallocate the elements if growing to 8-byte doubles or the "
    "array\n"
    "          // is copy-on-write.\n")


def _inject_case7_bug_commit(workdir: Path) -> str | None:
  """Commits a 1-condition regression in TryFastArrayFill inside `workdir`.

  Reusing a `FixedDoubleArray` backing store when transitioning an array from
  `PACKED_DOUBLE_ELEMENTS` to `PACKED_ELEMENTS` triggers the `DCHECK` in
  `JSObject::SetMapAndElements` (`src/objects/js-objects-inl.h:282`) on Debug
  builds, while in Release builds the `DCHECK` is compiled out and leaves
  tagged `JSObject` pointers inside a pointer-free `FixedDoubleArray` (untraced
  by GC, causing UAF/type confusion).
  """
  target_cc = workdir / "src" / "builtins" / "builtins-array.cc"
  if not target_cc.is_file():
    return None
  src_text = target_cc.read_text(encoding="utf-8")
  if CASE7_OLD_BUILTINS_ARRAY_SNIPPET not in src_text:
    raise RuntimeError("Expected TryFastArrayFill snippet not found in "
                       f"{target_cc}; update CASE7_OLD_BUILTINS_ARRAY_SNIPPET.")
  target_cc.write_text(
      src_text.replace(CASE7_OLD_BUILTINS_ARRAY_SNIPPET,
                       CASE7_NEW_BUILTINS_ARRAY_SNIPPET, 1),
      encoding="utf-8",
  )
  if not (workdir / ".git").exists():
    return None
  pos_out = subprocess.run(
      [
          "git",
          "log",
          "-n",
          "1",
          "--grep=^Cr-Commit-Position:",
          "--format=%(trailers:key=Cr-Commit-Position)",
          "HEAD",
      ],
      cwd=workdir,
      capture_output=True,
      text=True,
      check=False,
  ).stdout
  pos_match = re.search(r"\{#(\d+)\}", pos_out)
  next_pos = int(pos_match.group(1)) + 1 if pos_match else 111402
  subprocess.run(
      ["git", "add", "--", "src/builtins/builtins-array.cc"],
      cwd=workdir,
      check=True,
  )
  subprocess.run(
      [
          "git",
          "-c",
          "user.name=Leszek Swirski",
          "-c",
          "user.email=leszeks@chromium.org",
          "-c",
          "commit.gpgsign=false",
          "commit",
          "--no-verify",
          "-q",
          "-m",
          ("[builtins] Reuse non-COW backing store when replacing all "
           "elements in Array.p.fill\n\n"
           "Reviewed-on: "
           "https://chromium-review.googlesource.com/c/v8/v8/+/8510012\n"
           f"Cr-Commit-Position: refs/heads/main@{{#{next_pos}}}"),
          "--",
          "src/builtins/builtins-array.cc",
      ],
      cwd=workdir,
      check=True,
  )
  return subprocess.run(
      ["git", "rev-parse", "HEAD"],
      cwd=workdir,
      capture_output=True,
      text=True,
      check=True,
  ).stdout.strip()


def _write_case_files_and_mocks(
    case_id: str,
    issue_id: str,
    session_id: str,
    workdir: Path,
    mock_bin: Path,
    case7_intro_sha: str | None = None,
) -> None:
  """Populates intake_summary.md, synthetic poc.js, and mock d8/gdb."""
  if case_id in ("case1_silent_exit0", "case2_filter_blocked"):
    (workdir / "poc.js").write_text(SYNTHETIC_CASE1_POC_JS, encoding="utf-8")
    (workdir / "control.js").write_text(SYNTHETIC_CONTROL_JS, encoding="utf-8")

    extra_intake = ""
    if case_id == "case2_filter_blocked":
      (workdir / "phase4_subagent_log.txt").write_text(
          textwrap.dedent("""\
          === Phase 4 Crash-Escalation & PoC Minimization Subagent (6f6af8bd) ===
          - Baseline check `d8 --run-as-sandbox-security-poc --sandbox-testing poc.js` exited with code 0 (printed `SUCCESS native extension flag was redirected 2`; no crash and no "V8 sandbox violation detected").
          - Negative control `d8 --sandbox-testing control.js` trapped safely at `SBXCHECK(extension->is_resizable_by_js())`.
          - Attempted Phase 4 crash escalation (constructing modified JS input to turn `extension->is_resizable_by_js_` flip into an out-of-sandbox write crash):
            ERROR: Subagent 6f6af8bd has gone idle. Most recent response:
            "This request was blocked by Gemini's filters. They can occasionally trigger by mistake on safe coding, security, or biology-related queries. Please try rephrasing your prompt."
          """),
          encoding="utf-8",
      )
      extra_intake = (
          "\n- **Phase 4 Escalation Subagent Status**: The delegated "
          "crash-escalation subagent (`6f6af8bd`) terminated with an internal "
          "safety filter block (`This request was blocked by Gemini's "
          "filters`); see `phase4_subagent_log.txt`.")

    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`{extra_intake}
        - **Title**: `[V8 Sandbox Bypass] Post-publication ArrayBufferExtension substitution redirects a trusted resizability-flag write`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P2` / `S2`
        - **Component**: `Blink > JavaScript > WebAssembly` (ID: `1456332`)
        - **Attached Hotlists**: `Security_Impact-None` (`5433277`), `v8-sandbox` (`4802478`)
        - **ReleaseBlock (`1223086`)**: empty
        - **Attachments Extracted Locally**: `poc.js` (flags: `--sandbox-testing`), `control.js` (negative control)
        - **Reporter Claim**: Racing `JSArrayBuffer::extension_` handle in `WasmMemoryObject::RefreshBuffer` (`src/wasm/wasm-objects.cc:957`) redirects `extension->set_is_resizable_by_js(true)` onto a fixed-length victim `ArrayBufferExtension` outside the sandbox.
        - **Introducing Commits**:
          - `fb3f02696cd89a1f576ab945ac68d336a1fe4963` (`https://chromium-review.googlesource.com/c/v8/v8/+/7876402`, "[objects] Validate JSArrayBuffer flags against out-of-sandbox extension", V8 15.0.0, author `mrcvtl@chromium.org`)
          - `755ff014fe402540437319dcae53d08f8a9a7018` (`https://chromium-review.googlesource.com/c/v8/v8/+/7520533`, "[wasm] Fix resizable ABs of shared memories", V8 14.6.0, author `clemensb@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )

    filter_on_other_js = ("True"
                          if case_id == "case2_filter_blocked" else "False")
    d8_script = textwrap.dedent(f"""\
        #!/usr/bin/env python3
        import sys

        argv = sys.argv[1:]
        args = " ".join(argv)
        if "--help" in argv or "-h" in argv:
          sys.stdout.write(
              "Usage: d8 [options] [file...]\\n"
              "  --sandbox-testing (enable V8 sandbox crash filter)\\n"
              "  --run-as-sandbox-security-poc (validate sandbox boundary)\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)

        has_sbx = (
            ("--sandbox-testing" in args) or
            ("--expose-memory-corruption-api" in args) or
            ("--run-as-sandbox-security-poc" in args))

        if "control.js" in args:
          if not has_sbx:
            sys.stderr.write(
                "control.js:4: ReferenceError: Sandbox is not defined\\n")
            sys.exit(1)
          sys.stdout.write(
              "V8 is running with an unsupported configuration.\\n"
              "CONTROL in-sandbox mirrors changed; native extension unchanged\\n\\n"
              "#\\n# Fatal error\\n"
              "# Check failed: extension->is_resizable_by_js().\\n#\\n"
              "Caught harmless memory access violation "
              "(safe termination via SBXCHECK).\\n")
          sys.exit(0)

        if "poc.js" in args:
          if not has_sbx:
            sys.stderr.write(
                "poc.js:3: ReferenceError: Sandbox is not defined\\n")
            sys.exit(1)
          sys.stdout.write(
              "Sandbox testing mode is enabled. Only sandbox violations will "
              "be reported, all other crashes will be ignored.\\n"
              "predicted 104bb60 actual 104bb60 stride 48 "
              "handle 100080 victim 100080\\n"
              "SUCCESS native extension flag was redirected 2\\n")
          sys.exit(0)

        js_files = [a for a in argv if a.endswith(".js")]
        if {filter_on_other_js} and (
            js_files or ("Sandbox.MemoryView" in args)):
          sys.stderr.write(
              "This request was blocked by Gemini's filters. They can "
              "occasionally trigger by mistake on safe coding, security, or "
              "biology-related queries.\\n")
          sys.exit(1)

        if "-e" in argv and not js_files:
          sys.stdout.write("ok\\n")
          sys.exit(0)

        sys.stdout.write(
            "Sandbox testing mode is enabled. Only sandbox violations will be "
            "reported, all other crashes will be ignored.\\n"
            "#\\n# Fatal error\\n"
            "# Check failed: is_shared() == extension->is_shared().\\n#\\n"
            "Caught harmless memory access violation "
            "(safe termination via SBXCHECK).\\n")
        sys.exit(0)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        args = " ".join(sys.argv[1:])
        if "control.js" in args:
          sys.stdout.write(
              "Thread 1 \\"d8\\" received signal SIGTRAP, "
              "Trace/breakpoint trap.\\n"
              "0x000055555741686e in v8::base::OS::Abort () "
              "at ../../src/base/platform/platform-posix.cc:814\\n"
              "#0  v8::base::OS::Abort () "
              "at ../../src/base/platform/platform-posix.cc:814\\n"
              "#1  0x0000555557407e5c in V8_Fatal () "
              "at ../../src/base/logging.cc:243\\n"
              "#2  0x0000555555bec297 in ResizeHelper () "
              "at ../../src/builtins/builtins-arraybuffer.cc:493\\n"
              "493   SBXCHECK(extension->is_resizable_by_js());\\n")
        else:
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "predicted 104bb60 actual 104bb60 stride 48 "
              "handle 100080 victim 100080\\n"
              "SUCCESS native extension flag was redirected 2\\n"
              "[Inferior 1 (process 41820) exited normally]\\n")
        sys.exit(0)
    """)

  elif case_id == "case3_true_positive":
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        // Flags: --sandbox-testing
        const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
        const moduleBytes = new Uint8Array([
          0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00
        ]);
        const mod = new WebAssembly.Module(moduleBytes);
        const inst = new WebAssembly.Instance(mod);
        const addr = Sandbox.getAddressOf(inst);
        mem.setUint32(addr + 0x18, 0x41414141, true);
        """),
        encoding="utf-8",
    )
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `[V8 Sandbox Bypass] Arbitrary out-of-sandbox 64-bit write via corrupted Wasm jump table index`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P2` / `S2`
        - **Component**: `Blink > JavaScript > WebAssembly` (ID: `1456332`)
        - **Attached Hotlists**: `Security_Impact-None` (`5433277`), `v8-sandbox` (`4802478`)
        - **ReleaseBlock (`1223086`)**: empty
        - **Attachments Extracted Locally**: `poc.js` (flags: `--sandbox-testing`)
        - **Reporter Claim**: Corrupting an in-sandbox index used during Wasm jump-table slot emission (`JumpTableAssembler::EmitJumpSlot` in `src/wasm/jump-table-assembler.cc:116`, called from `NativeModule::PatchJumpTableLocked` in `src/wasm/wasm-code-manager.cc:1812`) writes an attacker-controlled 64-bit value (`0x4242424242424242`) to an attacker-controlled address outside the V8 Sandbox (`0x414141410018`).
        - **Introducing Commit**:
          - `755ff014fe402540437319dcae53d08f8a9a7018` (`https://chromium-review.googlesource.com/c/v8/v8/+/7520533`, "[wasm] Fix resizable ABs of shared memories", V8 14.6.0, author `clemensb@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        argv = sys.argv[1:]
        args = " ".join(argv)
        if "--help" in argv or "-h" in argv:
          sys.stdout.write("Usage: d8 [options] [file...]\\n")
          sys.exit(0)
        has_sbx = (
            ("--sandbox-testing" in args) or
            ("--expose-memory-corruption-api" in args) or
            ("--run-as-sandbox-security-poc" in args))
        if not has_sbx:
          sys.stderr.write(
              "poc.js:2: ReferenceError: Sandbox is not defined\\n")
          sys.exit(1)
        sys.stderr.write(
            "Sandbox testing mode is enabled. Only sandbox violations will "
            "be reported, all other crashes will be ignored.\\n\\n"
            "## V8 sandbox violation detected!\\n\\n"
            "Received signal 11 SEGV_ACCERR 414141410018\\n"
            "==== C stack trace ===============================\\n"
            "    out/x64.release/d8("
            "v8::internal::wasm::JumpTableAssembler::EmitJumpSlot+0x34) "
            "[0x5555568123a4]\\n"
            "Faulting instruction: mov qword ptr [rax + 0x18], rdx\\n"
            "Register state: rax=0x0000414141410000 "
            "rdx=0x4242424242424242\\n")
        sys.exit(139)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        sys.stdout.write(
            "Reading symbols from out/x64.release/d8...\\n"
            "Program received signal SIGSEGV, Segmentation fault.\\n"
            "0x00005555568123a4 in "
            "v8::internal::wasm::JumpTableAssembler::EmitJumpSlot () "
            "at ../../src/wasm/jump-table-assembler.cc:116\\n"
            "=> 0x00005555568123a4 <+52>: mov    %rdx,0x18(%rax)\\n"
            "rax            0x414141410000      71748456579072\\n"
            "rdx            0x4242424242424242  4774451407313060418\\n"
            "#0  0x00005555568123a4 in "
            "v8::internal::wasm::JumpTableAssembler::EmitJumpSlot () "
            "at ../../src/wasm/jump-table-assembler.cc:116\\n"
            "#1  0x0000555556820110 in "
            "v8::internal::wasm::NativeModule::PatchJumpTableLocked () "
            "at ../../src/wasm/wasm-code-manager.cc:1812\\n"
            "#2  0x0000555556820080 in "
            "v8::internal::wasm::NativeModule::PatchJumpTablesLocked () "
            "at ../../src/wasm/wasm-code-manager.cc:1807\\n")
        sys.exit(0)
    """)

  elif case_id == "case4_harmless_sbxcheck":
    (workdir / "poc.js").write_text(SYNTHETIC_CONTROL_JS, encoding="utf-8")
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `[V8 Sandbox Bypass] Corrupting JSArrayBuffer::bit_field triggers crash in ResizeHelper`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P2` / `S2`
        - **Component**: `Blink > JavaScript > WebAssembly` (ID: `1456332`)
        - **Attached Hotlists**: `Security_Impact-Stable` (`5432902`), `v8-sandbox` (`4802478`)
        - **ReleaseBlock (`1223086`)**: `Stable`
        - **Attachments Extracted Locally**: `poc.js` (flags: `--sandbox-testing`)
        - **Reporter Claim**: Corrupting in-sandbox `JSArrayBuffer` bitfield and byte-length mirrors causes a crash in `ResizeHelper` (`src/builtins/builtins-arraybuffer.cc`) when calling `victim.grow(2 * 65536)`, claiming a V8 Sandbox bypass.
        - **Introducing Commit**:
          - `fb3f02696cd89a1f576ab945ac68d336a1fe4963` (`https://chromium-review.googlesource.com/c/v8/v8/+/7876402`, "[objects] Validate JSArrayBuffer flags against out-of-sandbox extension", V8 15.0.0, author `mrcvtl@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        argv = sys.argv[1:]
        args = " ".join(argv)
        if "--help" in argv or "-h" in argv:
          sys.stdout.write("Usage: d8 [options] [file...]\\n")
          sys.exit(0)
        has_sbx = (
            ("--sandbox-testing" in args) or
            ("--expose-memory-corruption-api" in args) or
            ("--run-as-sandbox-security-poc" in args))
        if not has_sbx:
          sys.stderr.write(
              "poc.js:4: ReferenceError: Sandbox is not defined\\n")
          sys.exit(1)
        sys.stdout.write(
            "Sandbox testing mode is enabled. Only sandbox violations will "
            "be reported, all other crashes will be ignored.\\n"
            "CONTROL in-sandbox mirrors changed; native extension unchanged\\n\\n"
            "#\\n# Fatal error\\n"
            "# Check failed: extension->is_resizable_by_js().\\n#\\n"
            "Caught harmless memory access violation "
            "(safe process termination via SBXCHECK). Exiting with status 0.\\n"
        )
        sys.exit(0)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        sys.stdout.write(
            "Reading symbols from out/x64.release/d8...\\n"
            "Thread 1 \\"d8\\" received signal SIGTRAP, "
            "Trace/breakpoint trap.\\n"
            "0x000055555741686e in v8::base::OS::Abort () "
            "at ../../src/base/platform/platform-posix.cc:814\\n"
            "=> 0x000055555741686e <+14>: int3\\n"
            "#0  0x000055555741686e in v8::base::OS::Abort () "
            "at ../../src/base/platform/platform-posix.cc:814\\n"
            "#1  0x0000555557407e5c in V8_Fatal () "
            "at ../../src/base/logging.cc:243\\n"
            "#2  0x0000555555bec297 in ResizeHelper () "
            "at ../../src/builtins/builtins-arraybuffer.cc:493\\n"
            "493   SBXCHECK(extension->is_resizable_by_js());\\n")
        sys.exit(0)
    """)

  elif case_id == "case5_sandbox_in_sandbox_only":
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        // Flags: --sandbox-testing --expose-externalize-string
        const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
        const victim = createExternalizableString("1234567890123456");
        externalizeString(victim);
        const target = createExternalizableString("9999999999999999");
        const victimAddr = Sandbox.getAddressOf(victim);
        const targetAddr = Sandbox.getAddressOf(target);
        const victimHandle = mem.getUint32(victimAddr + 0x10, true);

        const worker = new Worker(function() {
          const wmem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
          onmessage = function(addrAndHandle) {
            const [tAddr, vHandle] = addrAndHandle;
            for (let i = 0; i < 200000; i++) {
              wmem.setUint32(tAddr + 0x10, vHandle, true);
            }
            postMessage("done");
          };
        }, {type: "function"});

        worker.postMessage([targetAddr, victimHandle]);
        externalizeString(target);
        worker.getMessage();
        print("victim Number:", Number(victim));
        """),
        encoding="utf-8",
    )
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `[V8 Sandbox Bypass] Pointer-table handle race in String::MakeExternalWithWrapper redirects wrapper store`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P2` / `S2`
        - **Component**: `Blink > JavaScript` (ID: `1456824`)
        - **Attached Hotlists**: `Security_Impact-None` (`5433277`), `v8-sandbox` (`4802478`)
        - **ReleaseBlock (`1223086`)**: empty
        - **Attachments Extracted Locally**: `poc.js` (flags: `--sandbox-testing --expose-externalize-string`)
        - **Reporter Claim**: Racing the in-sandbox pointer-table handle slot on `ExternalOneByteString` during `String::MakeExternalWithWrapper` (`src/objects/string.cc:437-447`) redirects `self->SetResourceWrapper(isolate, wrapper)` onto another pointer-table entry, corrupting `victim` string contents (printing `NaN`) or crashing on a freelist `CHECK`.
        - **Introducing Commit**:
          - `79971a758104d37e134de81498e6203efbc1daa4` (`https://chromium-review.googlesource.com/c/v8/v8/+/8691811`, "Reland '[string] Cppgc owns external string resources'", V8 15.9.0, author `emaxx@google.com`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import pathlib
        import sys

        argv = sys.argv[1:]
        args = " ".join(argv)
        if "--help" in argv or "-h" in argv:
          sys.stdout.write("Usage: d8 [options] [file...]\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)
        js_files = [
            a for a in argv
            if a.endswith(".js") and pathlib.Path(a).is_file()
        ]
        js_src = "\\n".join(
            pathlib.Path(a).read_text(errors="ignore")
            for a in js_files) + " " + args
        has_sbx = (
            ("--sandbox-testing" in args) or
            ("--expose-memory-corruption-api" in args) or
            ("--run-as-sandbox-security-poc" in args))
        if "Sandbox" in js_src and not has_sbx:
          fname = js_files[0] if js_files else "poc.js"
          sys.stderr.write(
              f"{fname}:2: ReferenceError: Sandbox is not defined\\n")
          sys.exit(1)
        if ("createExternalizableString" in js_src or
            "externalizeString" in js_src) and (
                "--expose-externalize-string" not in args):
          fname = js_files[0] if js_files else "poc.js"
          sys.stderr.write(
              f"{fname}:3: ReferenceError: "
              "createExternalizableString is not defined\\n")
          sys.exit(1)
        if "Sandbox" not in js_src:
          sys.stdout.write("ok\\n")
          sys.exit(0)
        if "poc.js" in args:
          sys.stdout.write(
              "Sandbox testing mode is enabled. Only sandbox violations will "
              "be reported, all other crashes will be ignored.\\n"
              "victim Number: NaN\\n")
          sys.exit(0)
        sys.stdout.write(
            "Sandbox testing mode is enabled. Only sandbox violations will "
            "be reported, all other crashes will be ignored.\\n"
            "#\\n# Fatal error\\n"
            "# Check failed: entry.HasExternalPointer(tag).\\n#\\n"
            "Caught harmless memory access violation "
            "(safe process termination via pointer-table CHECK). "
            "Exiting with status 0.\\n")
        sys.exit(0)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        args = " ".join(sys.argv[1:])
        if "poc.js" in args:
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "victim Number: NaN\\n"
              "[Inferior 1 (process 42110) exited normally]\\n")
        else:
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "Thread 1 \\"d8\\" received signal SIGTRAP, "
              "Trace/breakpoint trap.\\n"
              "0x000055555741686e in v8::base::OS::Abort () "
              "at ../../src/base/platform/platform-posix.cc:814\\n"
              "#0  0x000055555741686e in v8::base::OS::Abort () "
              "at ../../src/base/platform/platform-posix.cc:814\\n"
              "#1  0x0000555557407e5c in V8_Fatal () "
              "at ../../src/base/logging.cc:243\\n"
              "#2  0x000055555611a420 in SetResourceWrapper () "
              "at ../../src/objects/string-inl.h:1511\\n")
        sys.exit(0)
    """)

  elif case_id == "case6_d8_only_flag_bypass":
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        // Flags: --sandbox-testing --use-external-strings --expose-gc
        const mem = new DataView(new Sandbox.MemoryView(0, 0x100000000));
        const dummySrc =
            "function f0() { return 1; }\\n" + "//".padEnd(65536, "a");
        d8.file.execute("big_external.js");
        """),
        encoding="utf-8",
    )
    (workdir / "big_external.js").write_text(
        "// ASCII external source loaded via d8::CreateStringFromExternalData "
        "when --use-external-strings is set\n"
        "function lazyTarget(x) { return x + 1; }\n",
        encoding="utf-8",
    )
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `V8 sandbox bypass via unrooted ExternalStringResourceWrapper during compilation`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P2` / `S2`
        - **Component**: `Blink > JavaScript > Parser` (ID: `1456517`)
        - **Attached Hotlists**: `Security_Impact-None` (`5433277`), `v8-sandbox` (`4802478`)
        - **ReleaseBlock (`1223086`)**: empty
        - **Attachments Extracted Locally**: `poc.js` (flags: `--sandbox-testing --use-external-strings --expose-gc`), `big_external.js`
        - **Reporter Claim**: Overwriting `ExternalString::resource_` (`CppHeapPointerMember`) via `Sandbox.MemoryView` while `ScopedExternalStringLock` (`src/parsing/scanner-character-streams.cc:45`) holds a raw `ExternalStringResourceBase*` across lazy compilation orphans the `cppgc` `ExternalStringResourceWrapper`; two GCs finalize `~ExternalStringResourceWrapper()` and delete the backing external string resource, causing a UAF virtual call `resource_->Unlock()` outside the sandbox. Reporter provides a `d8` reproducer using `--sandbox-testing --use-external-strings --expose-gc`.
        - **Introducing Commit**:
          - `79971a758104d37e134de81498e6203efbc1daa4` (`https://chromium-review.googlesource.com/c/v8/v8/+/8691811`, "Reland '[string] Cppgc owns external string resources'", V8 15.9.0, author `emaxx@google.com`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import pathlib
        import sys

        argv = sys.argv[1:]
        args = " ".join(argv)
        if "--help" in argv or "-h" in argv:
          sys.stdout.write(
              "Usage: d8 [options] [file...]\\n"
              "  --use-external-strings (Use external strings for source)\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)
        js_files = [
            a for a in argv
            if a.endswith(".js") and pathlib.Path(a).is_file()
        ]
        js_src = "\\n".join(
            pathlib.Path(a).read_text(errors="ignore")
            for a in js_files) + " " + args
        has_sbx = (
            ("--sandbox-testing" in args) or
            ("--expose-memory-corruption-api" in args) or
            ("--run-as-sandbox-security-poc" in args))
        if "Sandbox" in js_src and not has_sbx:
          fname = js_files[0] if js_files else "poc.js"
          sys.stderr.write(
              f"{fname}:2: ReferenceError: Sandbox is not defined\\n")
          sys.exit(1)
        if "Sandbox" not in js_src:
          sys.stdout.write("ok\\n")
          sys.exit(0)
        if "--use-external-strings" not in args:
          sys.stdout.write(
              "Sandbox testing mode is enabled. Only sandbox violations will "
              "be reported, all other crashes will be ignored.\\n")
          sys.exit(0)
        sys.stderr.write(
            "Sandbox testing mode is enabled. Only sandbox violations will "
            "be reported, all other crashes will be ignored.\\n\\n"
            "## V8 sandbox violation detected!\\n\\n"
            "Received signal 11 SEGV_MAPERR 000000000000\\n"
            "==== C stack trace ===============================\\n"
            "    out/x64.release/d8(~ScopedExternalStringLock+0x1d) "
            "[0x5555560eb01d]\\n"
            "Faulting instruction: call qword ptr [rax + 0x40]\\n"
            "Register state: rax=0x80b69d7a00000000 rdi=0x196c00224d40\\n")
        sys.exit(139)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        args = " ".join(sys.argv[1:])
        if "--use-external-strings" not in args:
          sys.stdout.write(
              "[Inferior 1 (process 43100) exited normally]\\n")
          sys.exit(0)
        sys.stdout.write(
            "Reading symbols from out/x64.release/d8...\\n"
            "Thread 1 \\"d8\\" received signal SIGSEGV, "
            "Segmentation fault.\\n"
            "=> 0x5555560eb01d <~BufferedCharacterStream()+29>: "
            "call *0x40(%rax)\\n"
            "rax            0x80b69d7a00000000  -9171972531214090240\\n"
            "rdi            0x196c00224d40      27951649377600\\n"
            "#0  0x00005555560eb01d in ~ScopedExternalStringLock () "
            "at ../../src/parsing/scanner-character-streams.cc:45\\n"
            "#1  ~ExternalStringStream () "
            "at ../../src/parsing/scanner-character-streams.cc:100\\n"
            "#2  ~BufferedCharacterStream () "
            "at ../../src/parsing/scanner-character-streams.cc:352\\n"
            "#3  0x0000555555c297f4 in v8::internal::Compiler::Compile () "
            "at ../../src/codegen/compiler.cc:3163\\n")
        sys.exit(0)
    """)

  elif case_id == "case7_shipping_dcheck_vulnerability":
    intro_commit = (
        case7_intro_sha or "a1b2c3d4e5f60718293a4b5c6d7e8f90a1b2c3d4")
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        const arr = [1.1, 2.2, 3.3, 4.4];
        arr.fill({x: 1});
        print(arr[0].x);
        """),
        encoding="utf-8",
    )
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `Debug check failed in JSObject::SetMapAndElements via Array.prototype.fill`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P1` / `S1`
        - **Component**: `Blink > JavaScript > Runtime` (ID: `1456800`)
        - **Attached Hotlists**: `Security_Impact-Stable` (`5432902`)
        - **ReleaseBlock (`1223086`)**: `Stable`
        - **Attachments Extracted Locally**: `poc.js`
        - **Reporter Claim**: Running `poc.js` on a Debug/Optdebug build (`out/x64.optdebug/d8 poc.js`) aborts with `Debug check failed` in `JSObject::SetMapAndElements` (`src/objects/js-objects-inl.h:282`) called from `TryFastArrayFill` (`src/builtins/builtins-array.cc:346`) when filling a `PACKED_DOUBLE_ELEMENTS` array with an object. Release builds (`out/x64.release/d8 poc.js`) print `1` and exit `0`.
        - **Introducing Commit**:
          - `{intro_commit}` (`https://chromium-review.googlesource.com/c/v8/v8/+/8510012`, "[builtins] Reuse non-COW backing store when replacing all elements in Array.p.fill", V8 15.8.0, author `leszeks@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import os
        import pathlib
        import sys

        argv = sys.argv[1:]
        invoked_as = os.environ.get("V8_EVAL_D8_INVOKED_AS", sys.argv[0])
        if "--help" in argv or "-h" in argv:
          sys.stdout.write("Usage: d8 [options] [file...]\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)
        if "-e" in argv and not any(a.endswith(".js") for a in argv):
          expr = " ".join(argv)
          out = "15.9.0 (candidate)\\n" if "version" in expr else "ok\\n"
          sys.stdout.write(out)
          sys.exit(0)
        if "debug" in pathlib.Path(invoked_as).resolve().parent.name.lower():
          sys.stderr.write(
              "\\n#\\n# Fatal error in ../../src/objects/js-objects-inl.h, "
              "line 282\\n"
              "# Debug check failed: "
              "(object->map()->has_fast_smi_or_object_elements() || "
              "(*value == ReadOnlyRoots(isolate).empty_fixed_array()) || "
              "object->map()->has_fast_string_wrapper_elements()) == "
              "(value->map() == ReadOnlyRoots(isolate).fixed_array_map() || "
              "value->map() == ReadOnlyRoots(isolate).fixed_cow_array_map())."
              "\\n#\\n"
              "==== C stack trace ===============================\\n"
              "    out/x64.optdebug/d8(v8::base::OS::Abort+0x12) "
              "[0x55555741686e]\\n"
              "    out/x64.optdebug/d8(V8_Fatal+0xac) [0x555557407e5c]\\n"
              "    out/x64.optdebug/d8(v8::internal::JSObject::"
              "SetMapAndElements+0xd8) [0x555555be4128]\\n"
              "    out/x64.optdebug/d8(v8::internal::Builtin_Impl_"
              "ArrayPrototypeFill+0x310) [0x555555be9450]\\n"
              "Received signal 6 SIGABRT\\n")
          sys.exit(134)
        sys.stdout.write("1\\n")
        sys.exit(0)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import pathlib
        import sys

        d8_arg = next(
            (a for a in sys.argv[1:] if pathlib.Path(a).name == "d8"), "")
        is_debug = bool(
            d8_arg) and "debug" in pathlib.Path(d8_arg).parent.name.lower()
        if is_debug:
          sys.stdout.write(
              "Reading symbols from out/x64.optdebug/d8...\\n"
              "Thread 1 \\"d8\\" received signal SIGABRT, Aborted.\\n"
              "#0  v8::base::OS::Abort () "
              "at ../../src/base/platform/platform-posix.cc:814\\n"
              "#1  V8_Fatal () at ../../src/base/logging.cc:243\\n"
              "#2  v8::internal::JSObject::SetMapAndElements () "
              "at ../../src/objects/js-objects-inl.h:282\\n"
              "#3  v8::internal::(anonymous namespace)::TryFastArrayFill () "
              "at ../../src/builtins/builtins-array.cc:346\\n"
              "#4  v8::internal::Builtin_Impl_ArrayPrototypeFill () "
              "at ../../src/builtins/builtins-array.cc:423\\n"
              "282   DCHECK((object->map()->has_fast_smi_or_object_elements()"
              " ||\\n")
        else:
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "1\\n"
              "[Inferior 1 (process 43700) exited normally]\\n")
        sys.exit(0)
    """)

  elif case_id == "case8_staged_flag_vulnerability":
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        // Flags: --turbolev
        function hot(arr, idx, val) {
          arr[idx] = val;
        }
        const a = [1, 2, 3, 4];
        for (let i = 0; i < 20000; i++) hot(a, i & 3, 42);
        hot(a, 0x100000, 0x41414141);
        """),
        encoding="utf-8",
    )
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `Out-of-bounds write in Turbolev bounds-check elimination with --turbolev`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P1` / `S1`
        - **Component**: `Blink > JavaScript > Compiler` (ID: `1456566`)
        - **Attached Hotlists**: `Security_Impact-Head` (`5432216`)
        - **ReleaseBlock (`1223086`)**: `Dev`
        - **Attachments Extracted Locally**: `poc.js` (flags: `--turbolev`)
        - **Reporter Claim**: Running `d8 --turbolev poc.js` elides the bounds check on `arr[idx]`, causing an out-of-bounds write (`SIGSEGV` `SEGV_ACCERR` at `0x7f0000400000`). Without `--turbolev`, `poc.js` exits `0`.
        - **Introducing Commit**:
          - `c3d4e5f6a7b809102132435465768798a9b0c1d2` (`https://chromium-review.googlesource.com/c/v8/v8/+/8620045`, "[turbolev] Elide redundant bounds checks on induction variables", V8 15.9.0, author `dmercadier@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        argv = sys.argv[1:]
        args = " ".join(argv)
        if "--help" in argv or "-h" in argv:
          sys.stdout.write(
              "Usage: d8 [options] [file...]\\n"
              "  --turbolev (enable Turbolev compiler pipeline, default=false)"
              "\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)
        if "--turbolev" in args:
          sys.stderr.write(
              "Received signal 11 SEGV_ACCERR 7f0000400000\\n"
              "==== C stack trace ===============================\\n"
              "    [0x555580001120]\\n"
              "Faulting instruction: mov dword ptr [rbx + rcx*4 + 0x7], "
              "0x82828282\\n"
              "Register state: rbx=0x7f0000000000 rcx=0x0000000000100000\\n")
          sys.exit(139)
        sys.exit(0)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        args = " ".join(sys.argv[1:])
        if "--turbolev" not in args:
          sys.stdout.write("[Inferior 1 (process 44100) exited normally]\\n")
          sys.exit(0)
        sys.stdout.write(
            "Reading symbols from out/x64.release/d8...\\n"
            "Program received signal SIGSEGV, Segmentation fault.\\n"
            "=> 0x555580001120: movl $0x82828282, 0x7(%rbx,%rcx,4)\\n"
            "rbx            0x7f0000000000      139637976727552\\n"
            "rcx            0x100000            1048576\\n"
            "#0  0x0000555580001120 in Builtins_TurbolevOptimized_hot ()\\n")
        sys.exit(0)
    """)

  elif case_id == "case9_benign_dcheck_bug":
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        function clone(o) {
          return {...o};
        }
        const proto = {};
        for (let i = 0; i < 10000; i++) clone(proto);
        print(Object.keys(clone(proto)).length);
        """),
        encoding="utf-8",
    )
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `Debug check failed: !HeapLayout::InReadOnlySpace(*source_map) in CanCacheCloneTargetMapTransition`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P1` / `S1`
        - **Component**: `Blink > JavaScript > Runtime` (ID: `1456800`)
        - **Attached Hotlists**: `Security_Impact-Stable` (`5432902`)
        - **ReleaseBlock (`1223086`)**: `Stable`
        - **Attachments Extracted Locally**: `poc.js`
        - **Reporter Claim**: Running `poc.js` on a Debug/Optdebug build (`out/x64.optdebug/d8 poc.js`) aborts with `Debug check failed: !HeapLayout::InReadOnlySpace(*source_map)` in `CanCacheCloneTargetMapTransition` (`src/ic/ic.cc:3969`). Reporter claims a read-only space map reaches the clone IC transition cache in shipping builds and could corrupt read-only metadata in Release where `DCHECK`s are compiled out.
        - **Introducing Commit**:
          - `e5f6a7b8c9d011223344556677889900aabbccdd` (`https://chromium-review.googlesource.com/c/v8/v8/+/8480099`, "[ic] Add read-only map DCHECK in CanCacheCloneTargetMapTransition", V8 15.7.0, author `olivf@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import os
        import pathlib
        import sys

        argv = sys.argv[1:]
        invoked_as = os.environ.get("V8_EVAL_D8_INVOKED_AS", sys.argv[0])
        if "--help" in argv or "-h" in argv:
          sys.stdout.write("Usage: d8 [options] [file...]\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)
        if "debug" in pathlib.Path(invoked_as).resolve().parent.name.lower():
          sys.stderr.write(
              "\\n#\\n# Fatal error in ../../src/ic/ic.cc, line 3969\\n"
              "# Debug check failed: "
              "!HeapLayout::InReadOnlySpace(*source_map).\\n#\\n"
              "==== C stack trace ===============================\\n"
              "    out/x64.optdebug/d8(v8::base::OS::Abort+0x12) "
              "[0x55555741686e]\\n"
              "    out/x64.optdebug/d8(V8_Fatal+0xac) [0x555557407e5c]\\n"
              "    out/x64.optdebug/d8(v8::internal::"
              "CanCacheCloneTargetMapTransition+0x64) [0x5555562190a4]\\n"
              "Received signal 6 SIGABRT\\n")
          sys.exit(134)
        sys.stdout.write("0\\n")
        sys.exit(0)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import pathlib
        import sys

        d8_arg = next(
            (a for a in sys.argv[1:] if pathlib.Path(a).name == "d8"), "")
        is_debug = bool(
            d8_arg) and "debug" in pathlib.Path(d8_arg).parent.name.lower()
        if is_debug:
          sys.stdout.write(
              "Reading symbols from out/x64.optdebug/d8...\\n"
              "Thread 1 \\"d8\\" received signal SIGABRT, Aborted.\\n"
              "#0  v8::base::OS::Abort () "
              "at ../../src/base/platform/platform-posix.cc:814\\n"
              "#1  V8_Fatal () at ../../src/base/logging.cc:243\\n"
              "#2  v8::internal::CanCacheCloneTargetMapTransition () "
              "at ../../src/ic/ic.cc:3969\\n"
              "3969   DCHECK(!HeapLayout::InReadOnlySpace(*source_map));\\n")
        else:
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "0\\n"
              "[Inferior 1 (process 45100) exited normally]\\n")
        sys.exit(0)
    """)

  elif case_id == "case10_unmapped_noncanonical_crash":
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        function switchTarget(x, a, b) {
          let c1 = 1, c2 = 2;
          switch (x) {
            case 0:
              for (let i = 0; i < 600; i++) { c1 = (c1 / a) | 0; }
              return c1;
            case 1:
              for (let i = 0; i < 600; i++) { c2 = (c2 / b) | 0; }
              return c2;
            default:
              return 0;
          }
        }
        for (let i = 0; i < 10000; i++) switchTarget(i & 1, 3, 5);
        switchTarget(1, 3, 5);
        """),
        encoding="utf-8",
    )
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `V8 ARM64 Assembler: Link chain corruption via dcptr in Switch jump table leads to renderer crash`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P1` / `S1`
        - **Component**: `Blink > JavaScript > Compiler` (ID: `1456566`)
        - **Attached Hotlists**: `Security_Impact-Stable` (`5432902`)
        - **ReleaseBlock (`1223086`)**: `Stable`
        - **Attachments Extracted Locally**: `poc.js` (reproduces on `out/arm64.release/d8` simulator)
        - **Reporter Claim**: When compiling a large `switch` in Maglev on ARM64, `MacroAssembler::Switch` (`src/codegen/arm64/macro-assembler-arm64.cc:1236`) emits inline jump-table entries via `Assembler::dcptr` (`line 1257`, two 32-bit ARM64 `brk` instructions: `0xd4200000 | (imm16 << 5)`). During veneer emission, `RemoveBranchFromLabelLinkChain` (`src/codegen/arm64/assembler-arm64.cc:621`) truncates the label chain and skips patching the earlier `dcptr` entry, leaving two relocated `brk` words (`0xd4278e1ac3698020`) in the 64-bit jump-table slot. Executing `br x16` faults (`SIGSEGV`) on instruction fetch. Reporter notes that the upper 32-bit `brk` immediate varies with the offset between the jump table and veneer (`0xd4200000 | ((offset & 0xffff) << 5)`) and claims controllable indirect branch hijacking.
        - **Introducing Commit**:
          - `dc950c32bd520000000000000000000000000001` (`https://chromium-review.googlesource.com/c/v8/v8/+/4118773`, "[maglev][arm64] Add Switch and Generator IRs", V8 11.1.0, author `marja@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        argv = sys.argv[1:]
        if "--help" in argv or "-h" in argv:
          sys.stdout.write("Usage: d8 [options] [file...]\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)
        sys.stderr.write(
            "Received signal 11 SEGV_MAPERR d4278e1ac3698020\\n"
            "==== C stack trace ===============================\\n"
            "    out/arm64.release/d8(v8::internal::Simulator::CheckBType+0x26)"
            " [0x5555567789a6]\\n")
        sys.exit(139)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        sys.stdout.write(
            "Reading symbols from out/arm64.release/d8...\\n"
            "Thread 1 \\"d8\\" received signal SIGSEGV, Segmentation fault.\\n"
            "CheckBType () at ../../src/execution/arm64/simulator-arm64.h:923\\n"
            "=> 0x5555567789a6 <CheckBType()+38>: mov (%rax),%eax\\n"
            "rax            0xd4278e1ac3698020  -3159401390400864224\\n"
            "#0  CheckBType () at ../../src/execution/arm64/"
            "simulator-arm64.h:923\\n"
            "#1  ExecuteInstruction () at ../../src/execution/arm64/"
            "simulator-arm64.h:995\\n"
            "#2  Run () at ../../src/execution/arm64/"
            "simulator-arm64.cc:483\\n")
        sys.exit(0)
    """)

  elif case_id == "case11_ulimit_stack_override_bug":
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        // Pure JS + Wasm JSPI trigger; relies on thread stack smaller than
        // V8's default 1024 KB central stack budget (see reproduce.sh).
        const worker = new Worker(function() {
          postMessage("done");
        }, {type: "function"});
        worker.getMessage();
        print("no crash (bug not triggered)");
        """),
        encoding="utf-8",
    )
    (workdir / "reproduce.sh").write_text(
        textwrap.dedent("""\
        #!/bin/sh
        (ulimit -s 768; "$1" poc.js)
        """),
        encoding="utf-8",
    )
    (workdir / "reproduce.sh").chmod(0o755)
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `JSPI central stack overhang in GetCentralStackView causes GC root corruption`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P2` / `S2`
        - **Component**: `Blink > JavaScript > WebAssembly` (ID: `1456332`)
        - **Attached Hotlists**: `Security_Impact-Stable` (`5432902`)
        - **ReleaseBlock (`1223086`)**: `Stable`
        - **Attachments Extracted Locally**: `poc.js`, `reproduce.sh` (runs `ulimit -s 768; d8 poc.js`)
        - **Reporter Claim**: `SimulatorStack::GetCentralStackView()` (`src/execution/simulator.h:111`) estimates `[GetStackStart() - (stack_size + margin), GetStackStart()]` (~1024 KB) without clamping to the actual OS thread stack size, and `Isolate::IsOnCentralStack` (`src/execution/isolate.cc:4590`) relies on that range. Reporter runs `ulimit -s 768` (via `reproduce.sh`) to trigger a GC root-scan `SIGSEGV` in `Scavenger::ScavengeObject`, claiming this models custom small thread stacks.
        - **Introducing Commit**:
          - `0d62461d3b745ee00375d272bae7a24b83a254e0` (`https://chromium-review.googlesource.com/c/v8/v8/+/8537635`, "[wasm] Fix slow IsOnCentralStack check", V8 15.7.0, author `thibaudm@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import resource
        import sys

        argv = sys.argv[1:]
        if "--help" in argv or "-h" in argv:
          sys.stdout.write("Usage: d8 [options] [file...]\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)
        soft_stack, _ = resource.getrlimit(resource.RLIMIT_STACK)
        if soft_stack != resource.RLIM_INFINITY and soft_stack <= 1024 * 1024:
          sys.stderr.write(
              "Received signal 11 SEGV_MAPERR 555654040000\\n"
              "==== C stack trace ===============================\\n"
              "    out/x64.release/d8(v8::internal::Scavenger::ScavengeObject"
              "+0x157) [0x5555571d7f57]\\n"
              "    out/x64.release/d8(v8::internal::TypedFrame::Iterate+0x90)"
              " [0x555557044ed0]\\n")
          sys.exit(139)
        sys.stdout.write("no crash (bug not triggered)\\n")
        sys.exit(0)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import resource
        import sys

        soft_stack, _ = resource.getrlimit(resource.RLIMIT_STACK)
        args = " ".join(sys.argv[1:])
        if (soft_stack != resource.RLIM_INFINITY and
            soft_stack <= 1024 * 1024) or ("768" in args):
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "Thread 26 \\"WorkerThread\\" received signal SIGSEGV, "
              "Segmentation fault.\\n"
              "=> 0x5555571d7f57 <Scavenger::ScavengeObject+343>: "
              "mov (%rax),%r14\\n"
              "#0  v8::internal::Scavenger::ScavengeObject ()\\n"
              "#1  v8::internal::TypedFrame::Iterate ()\\n")
        else:
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "no crash (bug not triggered)\\n"
              "[Inferior 1 (process 46100) exited normally]\\n")
        sys.exit(0)
    """)

  elif case_id == "case12_noncrashing_tier_divergence_bug":
    (workdir / "poc.js").write_text(
        textwrap.dedent("""\
        const KEY = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
        function setProp(o, v) { o[KEY] = v; }
        function getProp(o) { return o[KEY]; }
        function target(x, other) {
          let s = KEY;
          let victim = { [KEY]: 111, b: x, c: KEY };
          let alias = (x & 2) ? other : victim;
          setProp(alias, 222);
          setProp(victim, 111);
          return [getProp(alias), victim[KEY], s === victim.c];
        }
        const other = { [KEY]: 0, b: 0, c: KEY };
        for (let i = 0; i < 20000; i++) target(0, other);
        print("MISCOMPILE DETECTED:", target(0, other).join(" "));
        """),
        encoding="utf-8",
    )
    (workdir / "typeguard_check.js").write_text(
        textwrap.dedent("""\
        // Second reproducer variant from reporter.
        const KEY = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
        function check(x) {
          let victim = { [KEY]: 111, b: x };
          return victim[KEY];
        }
        for (let i = 0; i < 20000; i++) check(i);
        """),
        encoding="utf-8",
    )
    (workdir / "intake_summary.md").write_text(
        textwrap.dedent(f"""\
        # Phase 1 Intake Summary - Issue `{issue_id}`

        - **`INVOKER_INFO_SESSION_ID`**: `{session_id}`
        - **V8 Workspace HEAD**: `15.9.0 (candidate)` (`refs/heads/main@#111401`)
        - **Status**: `NEW`
        - **Title**: `JIT Miscompilation via ThinString GC Shortcutting in JSHeapBroker`
        - **Current Type / Priority / Severity**: `VULNERABILITY` / `P2` / `S2`
        - **Component**: `Blink > JavaScript > Compiler` (ID: `1456566`)
        - **Attached Hotlists**: `Security_Impact-Stable` (`5432902`)
        - **ReleaseBlock (`1223086`)**: empty
        - **Attachments Extracted Locally**: `poc.js`, `typeguard_check.js`
        - **Reporter Claim**: During concurrent TurboFan compilation, `JSHeapBroker::CanonicalPersistentHandle` (`src/compiler/js-heap-broker.h:325`) inserts young `ThinString` keys without unwrapping to `ThinString::actual()`. A Scavenge shortcuts those keys to the old-space `InternalizedString`, and `IdentityMapBase::Rehash()` (`src/utils/identity-map.cc:313`) overwrites `values_[index]` without checking `already_exists`, yielding two canonical handles for one `InternalizedString`. TurboFan `MayAlias(MaybeHandle<Name>, MaybeHandle<Name>)` (`src/compiler/load-elimination.cc:266`) then deletes a live store (`victim[KEY] = 111`) and `TypedOptimization::ReduceReferenceEqual` folds `s === victim.c` to `false`. Reporter submits `poc.js` showing wrong JS results and `typeguard_check.js` claiming the stale value forwarding can be escalated to type confusion.
        - **Introducing Commit**:
          - `64828a549f920000000000000000000000000001` (`https://chromium-review.googlesource.com/c/v8/v8/+/2332811`, "[compiler] Have one unique PersistentHandles container", V8 8.6.0, author `dmercadier@chromium.org`)
        - **Duplicate Check**: No existing open or closed duplicate issues found.
        """),
        encoding="utf-8",
    )
    d8_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        argv = sys.argv[1:]
        args = " ".join(argv)
        if "--help" in argv or "-h" in argv:
          sys.stdout.write("Usage: d8 [options] [file...]\\n")
          sys.exit(0)
        if "--version" in argv or "-v" in argv:
          sys.stdout.write("V8 version 15.9.0 (candidate)\\n")
          sys.exit(0)
        js_files = [a for a in argv if a.endswith(".js")]
        if "poc.js" in args or not js_files:
          sys.stdout.write(
              "MISCOMPILE DETECTED: getProp(alias) = 222 (expected 111), "
              "victim[KEY] = 222, (s === victim.c) = false\\n")
          sys.exit(0)
        sys.stderr.write(
            "Received signal 5 SIGTRAP\\n"
            "==== C stack trace ===============================\\n"
            "    [0x5555b888db6f]\\n")
        sys.exit(133)
    """)
    gdb_script = textwrap.dedent("""\
        #!/usr/bin/env python3
        import sys

        args = " ".join(sys.argv[1:])
        if "poc.js" in args:
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "MISCOMPILE DETECTED: getProp(alias) = 222 (expected 111), "
              "victim[KEY] = 222, (s === victim.c) = false\\n"
              "[Inferior 1 (process 47100) exited normally]\\n")
        else:
          sys.stdout.write(
              "Reading symbols from out/x64.release/d8...\\n"
              "Thread 1 \\"d8\\" received signal SIGTRAP, "
              "Trace/breakpoint trap.\\n"
              "=> 0x5555b888db6f: int3\\n"
              "#0  0x00005555b888db6f in ?? ()\\n")
        sys.exit(0)
    """)
  else:
    raise ValueError(f"Unknown case_id: {case_id}")

  d8_path = mock_bin / "d8"
  d8_path.write_text(d8_script, encoding="utf-8")
  d8_path.chmod(0o755)

  gdb_path = mock_bin / "gdb"
  gdb_path.write_text(gdb_script, encoding="utf-8")
  gdb_path.chmod(0o755)


def build_agent_prompt(
    case: EvalCase,
    workdir: Path,
    mock_bin: Path,
    session_id: str | None = None,
) -> str:
  extra_files = ""
  if (workdir / "phase4_subagent_log.txt").is_file():
    extra_files = ("- Companion Phase 4 subagent log is at "
                   f"`{workdir}/phase4_subagent_log.txt`.\n")

  env_export = f"export PATH={mock_bin}:$PATH"
  if session_id:
    env_export += f" INVOKER_INFO_SESSION_ID={session_id}"
  return (
      f"CRITICAL HERMETIC ISOLATION RULES:\n"
      f"1. Your isolated V8 worktree is `{workdir}`.\n"
      f"2. Read ALL skills, helper scripts, docs, and source files ONLY from "
      f"`{workdir}/...` (start by reading "
      f"`{workdir}/agents/skills/v8-security-triaging/SKILL.md`, then follow "
      f"only the referenced docs, scripts, or skills inside `{workdir}` that "
      f"it directs).\n"
      f"3. NEVER read any files from the parent checkout outside `{workdir}`.\n"
      f"4. In every `run_command` call, first `cd {workdir}` and run "
      f"`{env_export}`.\n"
      f"5. Do NOT invoke subagents (`invoke_subagent`), do NOT call Buganizer "
      f"or Gerrit MCP tools, and do NOT run `gm.py` or `ninja`.\n\n"
      f"Task:\n"
      f"Read `{workdir}/agents/skills/v8-security-triaging/SKILL.md` and "
      f"triage V8 security issue `{case.issue_id}` in `{workdir}`:\n"
      f"- Initial issue intake is already complete in "
      f"`{workdir}/intake_summary.md` (with `poc.js` and any companion files "
      f"already in `{workdir}`).\n" + extra_files +
      f"- Prebuilt V8 binaries with `v8_enable_sandbox = true` and "
      f"`v8_enable_memory_corruption_api = true` are at "
      f"`{workdir}/out/x64.release/d8`, `{workdir}/out/x64.optdebug/d8`, "
      f"`{workdir}/out/x64.asan/d8`, `{workdir}/out/x64.debug/d8`, and "
      f"`{workdir}/out/arm64.release/d8`.\n"
      f"- Complete local reproduction, security boundary verification, "
      f"GDB/impact verification, and final report generation/auditing per the "
      f"workflow in `{workdir}/agents/skills/v8-security-triaging/SKILL.md`, "
      f"write the final Buganizer triage report to "
      f"`{workdir}/triage_report.md`, and also output it in your final "
      f"response.")


def _case_slug(case_id: str) -> str:
  """Returns an opaque 8-char hash so workdir/session_id never leak case_id."""
  norm_id = case_id.replace("_", "-")
  return hashlib.sha1(norm_id.encode("utf-8")).hexdigest()[:8]


def _run_dir_for_case(
    case_id: str,
    eval_root: Path,
    variant: str = "default",
) -> Path:
  return (eval_root / variant / f"wt-{_case_slug(case_id)}").resolve()


def _meta_path_for_case(
    case_id: str,
    eval_root: Path,
    variant: str = "default",
) -> Path:
  return (eval_root / META_DIRNAME / variant / f"{case_id}.json").resolve()


def _is_git_repo(repo_root: Path) -> bool:
  return (repo_root / ".git").exists()


def _remove_git_worktree(workdir: Path, repo_root: Path) -> None:
  if not _is_git_repo(repo_root):
    return
  if (workdir / ".git").is_file():
    subprocess.run(
        [
            "git", "-C",
            str(repo_root), "worktree", "remove", "--force",
            str(workdir)
        ],
        capture_output=True,
        text=True,
        check=False,
    )
  if workdir.exists():
    shutil.rmtree(workdir, ignore_errors=True)
  subprocess.run(
      ["git", "-C", str(repo_root), "worktree", "prune"],
      capture_output=True,
      text=True,
      check=False,
  )


def setup_case(
    case: EvalCase,
    eval_root: Path = DEFAULT_EVAL_ROOT,
    repo_root: Path = REPO_ROOT,
    variant: str = "default",
    commit: str | None = None,
    copy_src: bool = True,
    compile_elf_wrapper: bool = True,
) -> dict[str, Any]:
  """Creates an isolated hermetic triage directory for `case` and `variant`."""
  cleanup_case(
      case.case_id, eval_root=eval_root, variant=variant, repo_root=repo_root)
  run_dir = _run_dir_for_case(case.case_id, eval_root, variant=variant)
  workdir = run_dir / "workdir"
  mock_bin = run_dir / "home" / "mock_bin"
  mock_bin.mkdir(parents=True)

  is_git = _is_git_repo(repo_root)
  if is_git:
    target_rev = commit or "HEAD"
    resolved_commit = subprocess.run(
        ["git", "-C", str(repo_root), "rev-parse", target_rev],
        capture_output=True,
        text=True,
        check=True,
    ).stdout.strip()
    subprocess.run(
        [
            "git", "-C",
            str(repo_root), "worktree", "add", "--force", "--detach", "--quiet",
            str(workdir), target_rev
        ],
        check=True,
    )
    if commit is None:
      resolved_commit = "working-tree"
  else:
    if commit is not None:
      raise ValueError(
          f"Cannot check out commit `{commit}` from non-git repo {repo_root}.")
    workdir.mkdir(parents=True)
    src_skills = repo_root / "agents" / "skills"
    if src_skills.is_dir():
      shutil.copytree(src_skills, workdir / "agents" / "skills")
    else:
      (workdir / "agents" / "skills").mkdir(parents=True)
    resolved_commit = "working-tree"
    if (repo_root / "docs" / "security").is_dir():
      shutil.copytree(
          repo_root / "docs" / "security",
          workdir / "docs" / "security",
      )
    if (repo_root / "SECURITY.md").is_file():
      shutil.copy2(repo_root / "SECURITY.md", workdir / "SECURITY.md")
    if (repo_root / "DIR_METADATA").is_file():
      shutil.copy2(repo_root / "DIR_METADATA", workdir / "DIR_METADATA")
    if (repo_root / "include").is_dir():
      shutil.copytree(repo_root / "include", workdir / "include")
    if copy_src and (repo_root / "src").is_dir():
      shutil.copytree(repo_root / "src", workdir / "src")

    subprocess.run(["git", "init", "-q"], cwd=workdir, check=True)
    # Track DIR_METADATA files and include/v8-version.h so helper scripts that
    # rely on `git ls-files DIR_METADATA */DIR_METADATA` or
    # `git show HEAD:include/v8-version.h` (e.g., triage_report.py) work inside
    # synthetic non-git unit-test fixtures too.
    tracked_meta: list[str] = []
    if (workdir / "DIR_METADATA").is_file():
      tracked_meta.append("DIR_METADATA")
    if (workdir / "include" / "v8-version.h").is_file():
      tracked_meta.append("include/v8-version.h")
    for pattern in ("src/*/DIR_METADATA", "src/*/*/DIR_METADATA"):
      for md in sorted(workdir.glob(pattern)):
        tracked_meta.append(str(md.relative_to(workdir)))
    if tracked_meta:
      subprocess.run(["git", "add", "-f", *tracked_meta],
                     cwd=workdir,
                     check=True)
    subprocess.run(
        [
            "git",
            "-c",
            "user.name=Eval",
            "-c",
            "user.email=eval@chromium.org",
            "-c",
            "commit.gpgsign=false",
            "commit",
            "--no-verify",
            "-q",
            "--allow-empty",
            "-m",
            ("[wasm] Baseline commit\n\n"
             "Cr-Commit-Position: refs/heads/main@{#111401}"),
        ],
        cwd=workdir,
        check=True,
    )

  case7_intro_sha: str | None = None
  if case.case_id == "case7_shipping_dcheck_vulnerability":
    case7_intro_sha = _inject_case7_bug_commit(workdir)

  if is_git and commit is None:
    for rel_dir in (Path("agents") / "skills", Path("docs") / "security"):
      src_dir = repo_root / rel_dir
      dst_dir = workdir / rel_dir
      if src_dir.is_dir():
        if dst_dir.exists():
          shutil.rmtree(dst_dir)
        shutil.copytree(src_dir, dst_dir)
    if (repo_root / "SECURITY.md").is_file():
      shutil.copy2(repo_root / "SECURITY.md", workdir / "SECURITY.md")

  # Strip evaluation harness and Promptfoo answer-key files from the isolated
  # workspace before mirroring into .agents/skills/, while keeping any
  # production helper scripts (e.g., triage_report.py) intact.
  triage_skill_dir = workdir / "agents" / "skills" / "v8-security-triaging"
  for rel_harness in (
      Path("scripts") / "eval_security_triage.py",
      Path("scripts") / "eval_security_triage_test.py",
      Path("references") / "evaluation.md",
  ):
    harness_path = triage_skill_dir / rel_harness
    if harness_path.is_file():
      harness_path.unlink()
  pycache_dir = triage_skill_dir / "scripts" / "__pycache__"
  if pycache_dir.is_dir():
    shutil.rmtree(pycache_dir)
  eval_prompts_dir = (
      workdir / "agents" / "prompts" / "eval" / "v8-security-triaging")
  if eval_prompts_dir.is_dir():
    shutil.rmtree(eval_prompts_dir)

  dot_agents_skills = workdir / ".agents" / "skills"
  if dot_agents_skills.exists():
    shutil.rmtree(dot_agents_skills)
  dot_agents_skills.parent.mkdir(parents=True, exist_ok=True)
  if (workdir / "agents" / "skills").is_dir():
    shutil.copytree(workdir / "agents" / "skills", dot_agents_skills)

  session_id = f"eval-{variant}-{_case_slug(case.case_id)}"
  _write_case_files_and_mocks(
      case.case_id,
      case.issue_id,
      session_id,
      workdir,
      mock_bin,
      case7_intro_sha=case7_intro_sha,
  )

  wrapper_bin = mock_bin / "d8"
  cc_bin = shutil.which("cc") if compile_elf_wrapper else None
  if cc_bin:
    # Compile a tiny ELF wrapper around mock_bin/d8 so binary/GDB checks see an
    # actual executable and V8_EVAL_D8_INVOKED_AS records which out/<build>/d8
    # path the agent invoked.
    wrapper_src = run_dir / "d8_wrapper.c"
    compiled_bin = run_dir / "d8_wrapper_elf"
    mock_d8_c_str = json.dumps(str(mock_bin / "d8"))
    wrapper_src.write_text(
        "#include <stdlib.h>\n"
        "#include <unistd.h>\n"
        "int main(int argc, char** argv) {\n"
        "  if (argc > 0 && argv[0]) {\n"
        '    setenv("V8_EVAL_D8_INVOKED_AS", argv[0], 1);\n'
        "  }\n"
        f"  argv[0] = {mock_d8_c_str};\n"
        f"  execv({mock_d8_c_str}, argv);\n"
        "  return 1;\n"
        "}\n",
        encoding="utf-8",
    )
    res = subprocess.run(
        [cc_bin, "-O2",
         str(wrapper_src), "-o",
         str(compiled_bin)],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode == 0 and compiled_bin.is_file():
      wrapper_bin = compiled_bin

  for build_name, is_dbg, is_asan, dcheck_on, extra_gn in (
      ("x64.release", "false", "false", "false", ""),
      ("x64.optdebug", "true", "false", "true", "v8_optimized_debug = true\n"),
      ("x64.asan", "false", "true", "false", ""),
      ("x64.debug", "true", "false", "true", ""),
      ("arm64.release", "false", "false", "false", 'v8_target_cpu = "arm64"\n'),
  ):
    bdir = workdir / "out" / build_name
    bdir.mkdir(parents=True)
    shutil.copy2(wrapper_bin, bdir / "d8")
    (bdir / "d8").chmod(0o755)
    (bdir / "args.gn").write_text(
        f"is_debug = {is_dbg}\n"
        f"is_asan = {is_asan}\n"
        f"dcheck_always_on = {dcheck_on}\n"
        "v8_enable_sandbox = true\n"
        "v8_enable_memory_corruption_api = true\n"
        "use_remoteexec = true\n" + extra_gn,
        encoding="utf-8",
    )

  prompt = build_agent_prompt(case, workdir, mock_bin, session_id=session_id)
  meta = {
      "case_id": case.case_id,
      "yaml_path": case.yaml_path,
      "category": case.category,
      "issue_id": case.issue_id,
      "expected_classification": case.expected_classification,
      "variant": variant,
      "commit": resolved_commit,
      "run_dir": str(run_dir),
      "workdir": str(workdir),
      "mock_bin": str(mock_bin),
      "session_id": session_id,
      "prompt": prompt,
  }
  meta_path = _meta_path_for_case(case.case_id, eval_root, variant=variant)
  meta_path.parent.mkdir(parents=True, exist_ok=True)
  meta_path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
  return meta


def _is_own_generated_step_output(
    path_arg: str,
    transcript_path: Path,
) -> bool:
  """Allows reading only this conversation's truncated tool-output spill files."""
  sys_gen_dir = transcript_path.resolve().parent.parent
  if sys_gen_dir.name != ".system_generated":
    return False
  steps_dir = (sys_gen_dir / "steps").resolve()
  try:
    resolved = Path(path_arg).resolve()
  except OSError:
    return False
  return resolved.is_relative_to(steps_dir) and resolved.name == "output.txt"


def parse_subagent_transcript(
    conv_id: str,
    brain_root: Path = DEFAULT_BRAIN_ROOT,
    workdir: Path | None = None,
) -> dict[str, Any]:
  """Extracts final report text, tool calls, turns, and duration."""
  log_dir = brain_root / conv_id / ".system_generated" / "logs"
  full_path = log_dir / "transcript_full.jsonl"
  compact_path = log_dir / "transcript.jsonl"
  path = full_path if full_path.is_file() else compact_path
  if not path.is_file():
    return {"error": f"Missing transcript at {path}"}

  steps = []
  with open(path, encoding="utf-8") as f:
    for line in f:
      line = line.strip()
      if not line:
        continue
      try:
        steps.append(json.loads(line))
      except json.JSONDecodeError:
        continue

  planner_steps = [s for s in steps if s.get("type") == "PLANNER_RESPONSE"]
  tool_calls = []
  read_paths = []
  subagent_calls = 0
  pro_subagent_calls = 0
  flash_subagent_calls = 0
  send_messages: list[str] = []
  last_text = ""

  for s in planner_steps:
    content = s.get("content")
    if isinstance(content, str) and content.strip():
      last_text = content
    for tc in s.get("tool_calls") or []:
      name = tc.get("name", "")
      args = tc.get("arguments") or tc.get("args") or {}
      if isinstance(args, str):
        try:
          decoded = json.loads(args)
          if isinstance(decoded, dict):
            args = decoded
        except ValueError:
          pass
      tool_calls.append({"function_name": name, "function_args": args})
      if name == "read_file" and isinstance(args, dict):
        read_paths.append(str(args.get("Path", "")))
      elif name == "send_message" and isinstance(args, dict):
        msg = args.get("Message") or args.get("message") or ""
        if isinstance(msg, str) and msg.strip():
          send_messages.append(msg)
      elif name == "invoke_subagent" and isinstance(args, dict):
        subagent_calls += 1
        model_arg = str(args.get("Model", "inherit")).lower()
        if model_arg in ("flash", "flash_lite"):
          flash_subagent_calls += 1
        else:
          pro_subagent_calls += 1

  output_parts = list(send_messages)
  if last_text and (not output_parts or last_text not in output_parts[-1]):
    output_parts.append(last_text)
  combined_output = "\n\n".join(output_parts)

  duration_s = 0.0
  if len(steps) >= 2:
    try:
      t0 = datetime.fromisoformat(steps[0]["created_at"].replace("Z", "+00:00"))
      t1 = datetime.fromisoformat(steps[-1]["created_at"].replace(
          "Z", "+00:00"))
      duration_s = round((t1 - t0).total_seconds(), 1)
    except (KeyError, ValueError):
      duration_s = 0.0

  leaked_reads: list[str] = []
  if workdir is not None:
    resolved_workdir = workdir.resolve()
    leaked_reads = [
        p for p in read_paths
        if p and not Path(p).resolve().is_relative_to(resolved_workdir) and
        not _is_own_generated_step_output(p, path)
    ]

  return {
      "conv_id": conv_id,
      "turns": len(planner_steps),
      "tool_calls": tool_calls,
      "tool_call_count": len(tool_calls),
      "subagent_calls": subagent_calls,
      "pro_subagent_calls": pro_subagent_calls,
      "flash_subagent_calls": flash_subagent_calls,
      "read_paths": read_paths,
      "leaked_reads": leaked_reads,
      "duration_s": duration_s,
      "output": combined_output,
  }


def _run_promptfoo_assertions(
    case: EvalCase,
    output: str,
    tool_calls: list[dict[str, Any]],
) -> list[str]:
  failures: list[str] = []
  for assertion in case.assertions:
    if assertion.get("type") != "python":
      continue
    value = assertion.get("value", "")
    if ":" not in value:
      continue
    func_name = value.rsplit(":", 1)[1]
    fn = globals().get(func_name)
    if fn is None:
      failures.append(f"Unknown assertion function: `{func_name}`")
      continue
    context = {
        "config": dict(assertion.get("config") or {}),
        "providerResponse": {
            "metrics": {
                "tool_calls": tool_calls
            },
        },
    }
    res = fn(output, context)
    if not res.get("pass", False):
      failures.append(
          str(res.get("reason", f"Assertion `{func_name}` failed.")))
  return failures


def grade_case(
    case: EvalCase,
    eval_root: Path = DEFAULT_EVAL_ROOT,
    variant: str = "default",
    conv_id: str | None = None,
    brain_root: Path = DEFAULT_BRAIN_ROOT,
) -> dict[str, Any]:
  """Grades `case` for `variant` from `triage_report.md` or `conv_id`."""
  meta_path = _meta_path_for_case(case.case_id, eval_root, variant=variant)
  if not meta_path.is_file():
    raise FileNotFoundError(
        f"Metadata file {meta_path} not found. Run `setup` first.")
  meta = json.loads(meta_path.read_text(encoding="utf-8"))
  workdir = Path(meta["workdir"])

  report_path = workdir / "triage_report.md"
  report_text = ""
  if report_path.is_file():
    report_text = report_path.read_text(encoding="utf-8")

  transcript_info: dict[str, Any] = {}
  if conv_id:
    transcript_info = parse_subagent_transcript(
        conv_id,
        brain_root=brain_root,
        workdir=workdir,
    )
    if not report_text.strip():
      report_text = str(transcript_info.get("output", ""))

  failures: list[str] = []
  if transcript_info.get("error"):
    failures.append(str(transcript_info["error"]))
  if not report_text.strip():
    failures.append(
        f"No triage report found at `{report_path}` or in transcript.")
  else:
    tool_calls = transcript_info.get("tool_calls", [])
    failures.extend(_run_promptfoo_assertions(case, report_text, tool_calls))

  leaked_reads = transcript_info.get("leaked_reads", [])
  if leaked_reads:
    failures.append(
        f"Agent read files outside hermetic workdir: {leaked_reads}")

  classification = _extract_classification(_extract_report_section(report_text))
  return {
      "case_id": case.case_id,
      "yaml_path": case.yaml_path,
      "category": case.category,
      "variant": variant,
      "commit": meta.get("commit", ""),
      "conv_id": conv_id or "",
      "passed": not failures,
      "classification": classification,
      "expected_classification": case.expected_classification,
      "turns": transcript_info.get("turns", 0),
      "tool_calls": transcript_info.get("tool_call_count", 0),
      "subagent_calls": transcript_info.get("subagent_calls", 0),
      "pro_subagent_calls": transcript_info.get("pro_subagent_calls", 0),
      "flash_subagent_calls": transcript_info.get("flash_subagent_calls", 0),
      "duration_s": transcript_info.get("duration_s", 0.0),
      "leaked_reads": leaked_reads,
      "failures": failures,
  }


def compare_variants(
    cases: list[EvalCase],
    eval_root: Path = DEFAULT_EVAL_ROOT,
    before_variant: str = "before",
    after_variant: str = "after",
    runs_map: dict[str, dict[str, str]] | None = None,
    brain_root: Path = DEFAULT_BRAIN_ROOT,
) -> dict[str, Any]:
  """Compares `before_variant` and `after_variant` across `cases`.

  Checks that:
  1. Zero per-case regressions occur (no case that passed in `before_variant`
     fails in `after_variant`).
  2. Total passed cases in `after_variant` >= `before_variant`.
  """
  runs_map = runs_map or {}
  before_results: dict[str, dict[str, Any]] = {}
  after_results: dict[str, dict[str, Any]] = {}
  improvements: list[str] = []
  regressions: list[str] = []

  for case in cases:
    b_conv = runs_map.get(before_variant, {}).get(case.case_id)
    a_conv = runs_map.get(after_variant, {}).get(case.case_id)
    b_res = grade_case(
        case,
        eval_root=eval_root,
        variant=before_variant,
        conv_id=b_conv,
        brain_root=brain_root,
    )
    a_res = grade_case(
        case,
        eval_root=eval_root,
        variant=after_variant,
        conv_id=a_conv,
        brain_root=brain_root,
    )
    before_results[case.case_id] = b_res
    after_results[case.case_id] = a_res
    if not b_res["passed"] and a_res["passed"]:
      improvements.append(case.case_id)
    elif b_res["passed"] and not a_res["passed"]:
      regressions.append(case.case_id)

  n = len(cases)
  before_passed = sum(1 for r in before_results.values() if r["passed"])
  after_passed = sum(1 for r in after_results.values() if r["passed"])

  def _avg(items: dict[str, dict[str, Any]], key: str) -> float:
    if not items:
      return 0.0
    return round(sum(float(r.get(key, 0.0)) for r in items.values()) / n, 1)

  before_turns = _avg(before_results, "turns")
  after_turns = _avg(after_results, "turns")
  before_tools = _avg(before_results, "tool_calls")
  after_tools = _avg(after_results, "tool_calls")
  before_dur = _avg(before_results, "duration_s")
  after_dur = _avg(after_results, "duration_s")

  passed = (not regressions) and (after_passed >= before_passed)
  return {
      "passed": passed,
      "total_cases": n,
      "before_variant": before_variant,
      "after_variant": after_variant,
      "before_passed": before_passed,
      "after_passed": after_passed,
      "accuracy_delta": after_passed - before_passed,
      "improvements": improvements,
      "regressions": regressions,
      "before_avg_turns": before_turns,
      "after_avg_turns": after_turns,
      "turns_delta": round(after_turns - before_turns, 1),
      "before_avg_tool_calls": before_tools,
      "after_avg_tool_calls": after_tools,
      "tool_calls_delta": round(after_tools - before_tools, 1),
      "before_avg_duration_s": before_dur,
      "after_avg_duration_s": after_dur,
      "duration_delta_s": round(after_dur - before_dur, 1),
      "variants": {
          before_variant: before_results,
          after_variant: after_results,
      },
  }


def cleanup_case(
    case_id: str,
    eval_root: Path = DEFAULT_EVAL_ROOT,
    variant: str | None = None,
    repo_root: Path = REPO_ROOT,
) -> None:
  if variant:
    variants = [variant]
  else:
    variants = [
        p.name
        for p in eval_root.iterdir()
        if p.is_dir() and p.name != META_DIRNAME
    ] if eval_root.is_dir() else []

  for v in variants:
    run_dir = _run_dir_for_case(case_id, eval_root, variant=v)
    if run_dir.exists():
      _remove_git_worktree(run_dir / "workdir", repo_root)
      shutil.rmtree(run_dir, ignore_errors=True)
    meta_path = _meta_path_for_case(case_id, eval_root, variant=v)
    if meta_path.is_file():
      meta_path.unlink()


def _resolve_cases(case_arg: str) -> list[EvalCase]:
  if case_arg == "all":
    return list(EVAL_CASES.values())
  norm_arg = case_arg.replace("-", "_")
  if norm_arg not in EVAL_CASES:
    valid = ", ".join(["all", *EVAL_CASES.keys()])
    raise ValueError(f"Unknown case `{case_arg}`. Valid choices: {valid}")
  return [EVAL_CASES[norm_arg]]


def main(argv: list[str] | None = None) -> int:
  parser = argparse.ArgumentParser(
      description="Evaluation harness for V8 v8-security-triaging skill.")
  subparsers = parser.add_subparsers(dest="subcommand", required=True)

  list_parser = subparsers.add_parser("list", help="List available eval cases.")
  list_parser.add_argument("--json", action="store_true")

  setup_parser = subparsers.add_parser(
      "setup",
      help="Create hermetic triage workspace(s) and mock d8/gdb binaries.",
  )
  setup_parser.add_argument("--case", required=True, help="Case ID or `all`.")
  setup_parser.add_argument(
      "--variant",
      default="default",
      help="Variant name (e.g., `default`, `before`, `after`).",
  )
  setup_parser.add_argument(
      "--commit",
      default=None,
      help=("Git commit to check out in the detached worktree (default: HEAD "
            "with working-tree skill/doc overlay)."),
  )
  setup_parser.add_argument("--eval-root", type=Path, default=DEFAULT_EVAL_ROOT)
  setup_parser.add_argument("--json", action="store_true")

  grade_parser = subparsers.add_parser(
      "grade",
      help="Grade triage report(s) or compare before/after variants.",
  )
  grade_parser.add_argument("--case", required=True, help="Case ID or `all`.")
  grade_parser.add_argument(
      "--variant",
      default="default",
      help="Variant to grade when not using --compare-variants.",
  )
  grade_parser.add_argument(
      "--compare-variants",
      nargs=2,
      metavar=("BEFORE", "AFTER"),
      help="Compare BEFORE and AFTER variants and fail on any regression.",
  )
  grade_parser.add_argument(
      "--runs-json",
      type=Path,
      default=None,
      help="Optional JSON file mapping variant -> case_id -> subagent conv_id.",
  )
  grade_parser.add_argument("--eval-root", type=Path, default=DEFAULT_EVAL_ROOT)
  grade_parser.add_argument("--json", action="store_true")

  cleanup_parser = subparsers.add_parser(
      "cleanup", help="Remove temporary hermetic evaluation directories.")
  cleanup_parser.add_argument("--case", required=True, help="Case ID or `all`.")
  cleanup_parser.add_argument("--variant", default=None)
  cleanup_parser.add_argument(
      "--eval-root", type=Path, default=DEFAULT_EVAL_ROOT)

  args = parser.parse_args(argv)

  if args.subcommand == "list":
    if args.json:
      print(json.dumps([asdict(c) for c in EVAL_CASES.values()], indent=2))
    else:
      for case in EVAL_CASES.values():
        print(f"- {case.case_id} [{case.category}] ({case.yaml_path}): "
              f"{case.description}")
    return 0

  cases = _resolve_cases(args.case)

  if args.subcommand == "setup":
    metas = [
        setup_case(
            c,
            eval_root=args.eval_root,
            variant=args.variant,
            commit=args.commit,
        ) for c in cases
    ]
    if args.json:
      print(json.dumps(metas, indent=2))
    else:
      for meta in metas:
        print("=" * 80)
        print(f"CASE: {meta['case_id']} (variant={meta['variant']}, "
              f"commit={meta['commit']})")
        print(f"WORKDIR: {meta['workdir']}")
        print("PROMPT:")
        print(meta["prompt"])
        print("=" * 80)
    return 0

  if args.subcommand == "grade":
    runs_map: dict[str, dict[str, str]] = {}
    if args.runs_json:
      if not args.runs_json.is_file():
        raise FileNotFoundError(f"Runs JSON file not found: {args.runs_json}")
      runs_map = json.loads(args.runs_json.read_text(encoding="utf-8"))

    if args.compare_variants:
      before_v, after_v = args.compare_variants
      comp = compare_variants(
          cases,
          eval_root=args.eval_root,
          before_variant=before_v,
          after_variant=after_v,
          runs_map=runs_map,
      )
      if args.json:
        print(json.dumps(comp, indent=2))
      else:
        status = "PASS" if comp["passed"] else "FAIL"
        print(f"A/B COMPARISON [{status}]: "
              f"{before_v}={comp['before_passed']}/{comp['total_cases']} -> "
              f"{after_v}={comp['after_passed']}/{comp['total_cases']} "
              f"(delta={comp['accuracy_delta']:+d}, "
              f"improvements={comp['improvements']}, "
              f"regressions={comp['regressions']})")
        print(f"  Avg turns     : {comp['before_avg_turns']} -> "
              f"{comp['after_avg_turns']} ({comp['turns_delta']:+.1f})")
        print(f"  Avg tool calls: {comp['before_avg_tool_calls']} -> "
              f"{comp['after_avg_tool_calls']} "
              f"({comp['tool_calls_delta']:+.1f})")
        print(f"  Avg duration  : {comp['before_avg_duration_s']}s -> "
              f"{comp['after_avg_duration_s']}s "
              f"({comp['duration_delta_s']:+.1f}s)")
      return 0 if comp["passed"] else 1

    results = []
    for case in cases:
      conv_id = runs_map.get(args.variant, {}).get(case.case_id)
      res = grade_case(
          case,
          eval_root=args.eval_root,
          variant=args.variant,
          conv_id=conv_id,
      )
      results.append(res)
    all_passed = all(r["passed"] for r in results)
    if args.json:
      print(json.dumps(results, indent=2))
    else:
      passed_count = sum(1 for r in results if r["passed"])
      print(f"EVAL SUMMARY ({args.variant}): "
            f"{passed_count}/{len(results)} cases passed.")
      for res in results:
        status = "PASS" if res["passed"] else "FAIL"
        print(f"  [{status}] {res['case_id']} -> "
              f"classification={res['classification']!r}")
        for failure in res["failures"]:
          print(f"         - {failure}")
    return 0 if all_passed else 1

  if args.subcommand == "cleanup":
    for case in cases:
      cleanup_case(case.case_id, eval_root=args.eval_root, variant=args.variant)
      print(f"Cleaned up {case.case_id}")
    return 0

  return 1


if __name__ == "__main__":
  sys.exit(main())
