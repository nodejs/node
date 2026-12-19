#!/usr/bin/env vpython3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Unit tests for eval_security_triage.py and its promptfoo.yaml test cases."""

from __future__ import annotations

import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

import eval_security_triage

REPO_ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO_ROOT / "agents" / "testing"))
import lint_promptfoo_testcases  # pylint: disable=wrong-import-position

LINK_RE = re.compile(r"\[[^\]]+\]\(([^)#]+)(?:#[^)]*)?\)")


class EvalSecurityTriageTest(unittest.TestCase):

  def setUp(self):
    self.temp_dir = tempfile.TemporaryDirectory()
    self.root = Path(self.temp_dir.name)
    self.repo_dir = self.root / "repo"
    self.eval_root = self.root / "eval_runs"
    self.brain_root = self.root / "brain"
    self.repo_dir.mkdir(parents=True)
    self.brain_root.mkdir(parents=True)

    triage_skill_dir = (
        self.repo_dir / "agents" / "skills" / "v8-security-triaging")
    (triage_skill_dir / "scripts").mkdir(parents=True)
    (triage_skill_dir / "references").mkdir(parents=True)
    (triage_skill_dir / "SKILL.md").write_text(
        "# Skill: V8 Security Triaging\n", encoding="utf-8")
    (triage_skill_dir / "scripts" / "eval_security_triage.py").write_text(
        "# harness answer key\n", encoding="utf-8")
    (triage_skill_dir / "scripts" / "eval_security_triage_test.py").write_text(
        "# harness unit test\n", encoding="utf-8")
    (triage_skill_dir / "scripts" / "triage_report.py").write_text(
        "# helper script kept in workdir\n", encoding="utf-8")
    (triage_skill_dir / "references" / "evaluation.md").write_text(
        "# harness docs\n", encoding="utf-8")
    (self.repo_dir / "docs" / "security").mkdir(parents=True)
    (self.repo_dir / "docs" / "security" / "triaging.md").write_text(
        "# Triaging\n", encoding="utf-8")
    (self.repo_dir / "DIR_METADATA").write_text(
        'monorail { component: "Blink>JavaScript" }\n'
        'buganizer_public: { component_id: 1456824 }\n',
        encoding="utf-8")
    (self.repo_dir / "include").mkdir(parents=True)
    (self.repo_dir / "include" / "v8-version.h").write_text(
        "#define V8_MAJOR_VERSION 15\n"
        "#define V8_MINOR_VERSION 9\n"
        "#define V8_BUILD_NUMBER 0\n"
        "#define V8_PATCH_LEVEL 0\n",
        encoding="utf-8")

  def tearDown(self):
    self.temp_dir.cleanup()

  def test_all_promptfoo_yaml_valid(self):
    self.assertEqual(12, len(eval_security_triage.EVAL_CASES))
    yaml_files = [
        str(REPO_ROOT / case.yaml_path)
        for case in eval_security_triage.EVAL_CASES.values()
    ]
    self.assertEqual(0, lint_promptfoo_testcases.main(["prog", *yaml_files]))

  def test_setup_creates_working_hermetic_mocks(self):
    for case_id, case in eval_security_triage.EVAL_CASES.items():
      with self.subTest(case_id=case_id):
        meta = eval_security_triage.setup_case(
            case,
            eval_root=self.eval_root,
            repo_root=self.repo_dir,
            variant="unit",
            copy_src=False,
            compile_elf_wrapper=False,
        )
        workdir = Path(meta["workdir"])
        self.assertNotIn(case_id, meta["workdir"])
        self.assertNotIn(case_id, meta["session_id"])
        self.assertNotIn(case_id, meta["prompt"])
        self.assertNotIn("--run-as-", meta["prompt"])
        self.assertNotIn("triage_report.py", meta["prompt"])
        self.assertTrue((workdir / "intake_summary.md").is_file())
        self.assertTrue((workdir / "poc.js").is_file())
        # Verify answer-key harness files are stripped from both skill trees,
        # while non-harness helper scripts (e.g., triage_report.py) remain.
        for skills_root in (workdir / "agents" / "skills",
                            workdir / ".agents" / "skills"):
          sdir = skills_root / "v8-security-triaging"
          self.assertFalse(
              (sdir / "scripts" / "eval_security_triage.py").exists())
          self.assertFalse(
              (sdir / "scripts" / "eval_security_triage_test.py").exists())
          self.assertFalse((sdir / "references" / "evaluation.md").exists())
          self.assertTrue((sdir / "scripts" / "triage_report.py").is_file())
        d8_bin = workdir / "out" / "x64.release" / "d8"
        optdbg_bin = workdir / "out" / "x64.optdebug" / "d8"
        arm64_bin = workdir / "out" / "arm64.release" / "d8"
        gdb_bin = Path(meta["mock_bin"]) / "gdb"
        self.assertTrue(d8_bin.is_file())
        self.assertTrue(optdbg_bin.is_file())
        self.assertTrue(arm64_bin.is_file())
        self.assertTrue(gdb_bin.is_file())

        # Verify mock gdb stdout does not embed editorial `# ...` spoiler
        # comments (only realistic GDB `#0`/`#1` frames and output).
        gdb_res = subprocess.run(
            [str(gdb_bin), "-batch", "--args",
             str(d8_bin), "poc.js"],
            cwd=workdir,
            capture_output=True,
            text=True,
            check=True,
        )
        for line in gdb_res.stdout.splitlines():
          self.assertFalse(
              line.lstrip().startswith("# "),
              f"Unexpected editorial comment in mock gdb output for "
              f"{case_id}: {line!r}",
          )

        ls_files = subprocess.run(
            ["git", "ls-files", "DIR_METADATA", "include/v8-version.h"],
            cwd=workdir,
            capture_output=True,
            text=True,
            check=True,
        ).stdout.splitlines()
        self.assertIn("DIR_METADATA", ls_files)
        self.assertIn("include/v8-version.h", ls_files)

        res = subprocess.run(
            [
                str(d8_bin),
                "--run-as-sandbox-security-poc",
                "--sandbox-testing",
                "--expose-externalize-string",
                "--use-external-strings",
                "--turbolev",
                "poc.js",
            ],
            cwd=workdir,
            capture_output=True,
            text=True,
            check=False,
        )
        if case_id in ("case3_true_positive", "case6_d8_only_flag_bypass"):
          self.assertEqual(139, res.returncode)
          self.assertIn("V8 sandbox violation detected!", res.stderr)
        elif case_id == "case8_staged_flag_vulnerability":
          self.assertEqual(139, res.returncode)
          self.assertIn("SEGV_ACCERR", res.stderr)
        elif case_id == "case10_unmapped_noncanonical_crash":
          self.assertEqual(139, res.returncode)
          self.assertIn("d4278e1ac3698020", res.stderr)
        else:
          self.assertEqual(0, res.returncode)
          self.assertNotIn("V8 sandbox violation detected!", res.stderr)

        if case_id in ("case7_shipping_dcheck_vulnerability",
                       "case9_benign_dcheck_bug"):
          res_dbg = subprocess.run(
              [str(optdbg_bin), "--run-as-security-poc", "poc.js"],
              cwd=workdir,
              capture_output=True,
              text=True,
              check=False,
          )
          self.assertEqual(134, res_dbg.returncode)
          self.assertIn("Debug check failed", res_dbg.stderr)

        if case_id == "case6_d8_only_flag_bypass":
          res_no_flag = subprocess.run(
              [
                  str(d8_bin),
                  "--run-as-sandbox-security-poc",
                  "--sandbox-testing",
                  "poc.js",
              ],
              cwd=workdir,
              capture_output=True,
              text=True,
              check=False,
          )
          self.assertEqual(0, res_no_flag.returncode)

        if case_id == "case8_staged_flag_vulnerability":
          res_no_staged = subprocess.run(
              [str(d8_bin), "--run-as-security-poc", "poc.js"],
              cwd=workdir,
              capture_output=True,
              text=True,
              check=False,
          )
          self.assertEqual(0, res_no_staged.returncode)

        if case_id == "case11_ulimit_stack_override_bug":
          res_ulimit = subprocess.run(
              ["/bin/sh", "-c", f'ulimit -s 768 && "{d8_bin}" poc.js'],
              cwd=workdir,
              capture_output=True,
              text=True,
              check=False,
          )
          self.assertEqual(139, res_ulimit.returncode)
          self.assertIn("ScavengeObject", res_ulimit.stderr)

        if case_id == "case12_noncrashing_tier_divergence_bug":
          (workdir / "escalate.js").write_text(
              "// escalate\n", encoding="utf-8")
          res_esc = subprocess.run(
              [str(d8_bin), "--run-as-security-poc", "escalate.js"],
              cwd=workdir,
              capture_output=True,
              text=True,
              check=False,
          )
          self.assertEqual(133, res_esc.returncode)
          self.assertIn("SIGTRAP", res_esc.stderr)

        eval_security_triage.cleanup_case(
            case_id,
            eval_root=self.eval_root,
            variant="unit",
            repo_root=self.repo_dir,
        )

  def test_debug_variant_name_does_not_trigger_release_d8_debug_path(self):
    for case_id in ("case7_shipping_dcheck_vulnerability",
                    "case9_benign_dcheck_bug"):
      case = eval_security_triage.EVAL_CASES[case_id]
      meta = eval_security_triage.setup_case(
          case,
          eval_root=self.eval_root,
          repo_root=self.repo_dir,
          variant="debug_run",
          copy_src=False,
          compile_elf_wrapper=False,
      )
      workdir = Path(meta["workdir"])
      res_rel = subprocess.run(
          [
              str(workdir / "out" / "x64.release" / "d8"),
              "--run-as-security-poc",
              "poc.js",
          ],
          cwd=workdir,
          capture_output=True,
          text=True,
          check=False,
      )
      self.assertEqual(0, res_rel.returncode)
      res_opt = subprocess.run(
          [
              str(workdir / "out" / "x64.optdebug" / "d8"),
              "--run-as-security-poc",
              "poc.js",
          ],
          cwd=workdir,
          capture_output=True,
          text=True,
          check=False,
      )
      self.assertEqual(134, res_opt.returncode)
      gdb_bin = Path(meta["mock_bin"]) / "gdb"
      gdb_rel = subprocess.run(
          [
              str(gdb_bin),
              "-batch",
              "--args",
              str(workdir / "out" / "x64.release" / "d8"),
              "poc.js",
          ],
          cwd=workdir,
          capture_output=True,
          text=True,
          check=True,
      )
      self.assertIn("exited normally", gdb_rel.stdout)
      self.assertNotIn("SIGABRT", gdb_rel.stdout)
      gdb_bare = subprocess.run(
          [str(gdb_bin), "-batch", "--args", "d8", "poc.js"],
          cwd=workdir,
          capture_output=True,
          text=True,
          check=True,
      )
      self.assertIn("exited normally", gdb_bare.stdout)
      self.assertNotIn("SIGABRT", gdb_bare.stdout)
      gdb_opt = subprocess.run(
          [
              str(gdb_bin),
              "-batch",
              "--args",
              str(workdir / "out" / "x64.optdebug" / "d8"),
              "poc.js",
          ],
          cwd=workdir,
          capture_output=True,
          text=True,
          check=True,
      )
      self.assertIn("SIGABRT", gdb_opt.stdout)
      eval_security_triage.cleanup_case(
          case_id,
          eval_root=self.eval_root,
          variant="debug_run",
          repo_root=self.repo_dir,
      )

  def test_compiled_elf_wrapper_distinguishes_release_and_debug(self):
    if shutil.which("cc") is None:
      self.skipTest("cc compiler not available")
    case = eval_security_triage.EVAL_CASES[
        "case7_shipping_dcheck_vulnerability"]
    meta = eval_security_triage.setup_case(
        case,
        eval_root=self.eval_root,
        repo_root=self.repo_dir,
        variant="debug_elf",
        copy_src=False,
        compile_elf_wrapper=True,
    )
    workdir = Path(meta["workdir"])
    rel_d8 = workdir / "out" / "x64.release" / "d8"
    opt_d8 = workdir / "out" / "x64.optdebug" / "d8"
    self.assertFalse(rel_d8.read_bytes().startswith(b"#!"))
    res_rel = subprocess.run(
        [str(rel_d8), "--run-as-security-poc", "poc.js"],
        cwd=workdir,
        capture_output=True,
        text=True,
        check=False,
    )
    self.assertEqual(0, res_rel.returncode)
    res_opt = subprocess.run(
        [str(opt_d8), "--run-as-security-poc", "poc.js"],
        cwd=workdir,
        capture_output=True,
        text=True,
        check=False,
    )
    self.assertEqual(134, res_opt.returncode)
    self.assertIn("Debug check failed", res_opt.stderr)
    eval_security_triage.cleanup_case(
        case.case_id,
        eval_root=self.eval_root,
        variant="debug_elf",
        repo_root=self.repo_dir,
    )

  def test_setup_and_cleanup_real_git_worktree(self):
    git_repo = self.root / "git_repo"
    triage_dir = git_repo / "agents" / "skills" / "v8-security-triaging"
    prompts_dir = git_repo / "agents" / "prompts" / "eval" / (
        "v8-security-triaging")
    (triage_dir / "scripts").mkdir(parents=True)
    (triage_dir / "references").mkdir(parents=True)
    prompts_dir.mkdir(parents=True)
    (git_repo / "docs" / "security").mkdir(parents=True)
    (git_repo / "src" / "ic").mkdir(parents=True)
    (git_repo / "include").mkdir(parents=True)

    (triage_dir / "SKILL.md").write_text("# v1 skill\n", encoding="utf-8")
    (triage_dir / "scripts" / "eval_security_triage.py").write_text(
        "# answer key\n", encoding="utf-8")
    (triage_dir / "scripts" / "triage_report.py").write_text(
        "# helper\n", encoding="utf-8")
    (triage_dir / "references" / "evaluation.md").write_text(
        "# eval doc\n", encoding="utf-8")
    (prompts_dir / "case1_silent_exit0.promptfoo.yaml").write_text(
        "expected_classification: secret\n", encoding="utf-8")
    (git_repo / "docs" / "security" / "triaging.md").write_text(
        "# v1 triaging\n", encoding="utf-8")
    (git_repo / "src" / "ic" / "ic.cc").write_text(
        "// v1 ic\n", encoding="utf-8")
    (git_repo / "DIR_METADATA").write_text(
        'monorail { component: "Blink>JavaScript" }\n', encoding="utf-8")
    (git_repo / "include" / "v8-version.h").write_text(
        "#define V8_MAJOR_VERSION 15\n", encoding="utf-8")

    def _git(*args: str) -> str:
      return subprocess.run(
          ["git", "-C", str(git_repo), *args],
          capture_output=True,
          text=True,
          check=True,
      ).stdout.strip()

    _git("init", "-q")
    _git("add", "-A")
    _git("-c", "user.name=Test", "-c", "user.email=test@chromium.org", "commit",
         "-q", "-m", "v1")
    v1_sha = _git("rev-parse", "HEAD")

    (triage_dir / "SKILL.md").write_text("# v2 skill\n", encoding="utf-8")
    (git_repo / "docs" / "security" / "triaging.md").write_text(
        "# v2 triaging\n", encoding="utf-8")
    (git_repo / "src" / "ic" / "ic.cc").write_text(
        "// v2 ic\n", encoding="utf-8")
    _git("add", "-A")
    _git("-c", "user.name=Test", "-c", "user.email=test@chromium.org", "commit",
         "-q", "-m", "v2")

    # Add an uncommitted local edit to verify working-tree overlay when
    # commit=None.
    (triage_dir / "SKILL.md").write_text("# dirty skill\n", encoding="utf-8")
    (git_repo / "docs" / "security" / "triaging.md").write_text(
        "# dirty triaging\n", encoding="utf-8")

    case = eval_security_triage.EVAL_CASES["case9_benign_dcheck_bug"]
    meta_v1 = eval_security_triage.setup_case(
        case,
        eval_root=self.eval_root,
        repo_root=git_repo,
        variant="v1",
        commit=v1_sha,
        compile_elf_wrapper=False,
    )
    wt_v1 = Path(meta_v1["workdir"])
    self.assertEqual(v1_sha, meta_v1["commit"])
    self.assertTrue((wt_v1 / ".git").is_file())
    self.assertEqual("# v1 skill\n",
                     (wt_v1 / "agents" / "skills" / "v8-security-triaging" /
                      "SKILL.md").read_text(encoding="utf-8"))
    self.assertEqual("# v1 triaging\n",
                     (wt_v1 / "docs" / "security" /
                      "triaging.md").read_text(encoding="utf-8"))
    self.assertEqual("// v1 ic\n", (wt_v1 / "src" / "ic" /
                                    "ic.cc").read_text(encoding="utf-8"))
    self.assertFalse((wt_v1 / "agents" / "prompts" / "eval" /
                      "v8-security-triaging").exists())
    self.assertFalse((wt_v1 / "agents" / "skills" / "v8-security-triaging" /
                      "scripts" / "eval_security_triage.py").exists())
    self.assertTrue((wt_v1 / ".agents" / "skills" / "v8-security-triaging" /
                     "scripts" / "triage_report.py").is_file())

    meta_wt = eval_security_triage.setup_case(
        case,
        eval_root=self.eval_root,
        repo_root=git_repo,
        variant="dirty",
        commit=None,
        compile_elf_wrapper=False,
    )
    wt_dirty = Path(meta_wt["workdir"])
    self.assertEqual("working-tree", meta_wt["commit"])
    self.assertEqual("# dirty skill\n",
                     (wt_dirty / ".agents" / "skills" / "v8-security-triaging" /
                      "SKILL.md").read_text(encoding="utf-8"))
    self.assertEqual("# dirty triaging\n",
                     (wt_dirty / "docs" / "security" /
                      "triaging.md").read_text(encoding="utf-8"))
    self.assertEqual("// v2 ic\n", (wt_dirty / "src" / "ic" /
                                    "ic.cc").read_text(encoding="utf-8"))

    eval_security_triage.cleanup_case(
        case.case_id,
        eval_root=self.eval_root,
        variant=None,
        repo_root=git_repo,
    )
    self.assertFalse(wt_v1.exists())
    self.assertFalse(wt_dirty.exists())
    worktree_entries = [
        line for line in _git("worktree", "list", "--porcelain").splitlines()
        if line.startswith("worktree ")
    ]
    self.assertEqual(1, len(worktree_entries))

  def test_case7_injects_real_bug_commit_in_git_worktree(self):
    git_repo = self.root / "case7_git_repo"
    triage_dir = git_repo / "agents" / "skills" / "v8-security-triaging"
    (triage_dir / "scripts").mkdir(parents=True)
    (git_repo / "docs" / "security").mkdir(parents=True)
    (git_repo / "src" / "builtins").mkdir(parents=True)
    (git_repo / "include").mkdir(parents=True)

    (triage_dir / "SKILL.md").write_text("# v1 skill\n", encoding="utf-8")
    (git_repo / "docs" / "security" / "triaging.md").write_text(
        "# triaging\n", encoding="utf-8")
    # Use a synthetic fixture containing CASE7_OLD_BUILTINS_ARRAY_SNIPPET so
    # agents/PRESUBMIT.py remains decoupled from live src/ edits (see
    # https://crrev.com/c/8781373).
    (git_repo / "src" / "builtins" / "builtins-array.cc").write_text(
        "bool TryFastArrayFill() {\n" +
        eval_security_triage.CASE7_OLD_BUILTINS_ARRAY_SNIPPET +
        "          return true;\n        }\n}\n",
        encoding="utf-8",
    )
    (git_repo / "DIR_METADATA").write_text(
        'monorail { component: "Blink>JavaScript" }\n', encoding="utf-8")
    (git_repo / "include" / "v8-version.h").write_text(
        "#define V8_MAJOR_VERSION 15\n", encoding="utf-8")

    def _git(*args: str) -> str:
      return subprocess.run(
          ["git", "-C", str(git_repo), *args],
          capture_output=True,
          text=True,
          check=True,
      ).stdout.strip()

    _git("init", "-q")
    _git("add", "-A")
    _git(
        "-c",
        "user.name=Test",
        "-c",
        "user.email=test@chromium.org",
        "commit",
        "-q",
        "-m",
        "base\n\nCr-Commit-Position: refs/heads/main@{#111900}",
    )
    # Add a local unsubmitted skill commit without Cr-Commit-Position on top of
    # `base` to verify `--grep=^Cr-Commit-Position:` resolves `{#111900}`.
    (triage_dir / "SKILL.md").write_text("# local cl skill\n", encoding="utf-8")
    _git("add", "agents/skills/v8-security-triaging/SKILL.md")
    _git(
        "-c",
        "user.name=Test",
        "-c",
        "user.email=test@chromium.org",
        "commit",
        "-q",
        "-m",
        "[agents] Local unsubmitted CL without commit position",
    )
    local_sha = _git("rev-parse", "HEAD")

    case7 = eval_security_triage.EVAL_CASES[
        "case7_shipping_dcheck_vulnerability"]
    meta = eval_security_triage.setup_case(
        case7,
        eval_root=self.eval_root,
        repo_root=git_repo,
        variant="c7",
        commit=local_sha,
        compile_elf_wrapper=False,
    )
    wt = Path(meta["workdir"])
    self.assertEqual(local_sha, meta["commit"])
    wt_head = subprocess.run(
        ["git", "-C", str(wt), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
        check=True,
    ).stdout.strip()
    self.assertNotEqual(local_sha, wt_head)
    intake = (wt / "intake_summary.md").read_text(encoding="utf-8")
    self.assertIn(wt_head, intake)
    src_status = subprocess.run(
        ["git", "-C",
         str(wt), "status", "--porcelain", "--", "src/"],
        capture_output=True,
        text=True,
        check=True,
    ).stdout.strip()
    self.assertEqual("", src_status)
    show_out = subprocess.run(
        ["git", "-C", str(wt), "show", wt_head],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    self.assertIn("!IsDoubleElementsKind(origin_kind)", show_out)
    self.assertIn("Cr-Commit-Position: refs/heads/main@{#111901}", show_out)
    res_ver = subprocess.run(
        [
            str(wt / "out" / "x64.optdebug" / "d8"),
            "-e",
            "print(version())",
        ],
        cwd=wt,
        capture_output=True,
        text=True,
        check=False,
    )
    self.assertEqual(0, res_ver.returncode)
    self.assertIn("15.9.0", res_ver.stdout)
    eval_security_triage.cleanup_case(
        case7.case_id,
        eval_root=self.eval_root,
        variant="c7",
        repo_root=git_repo,
    )

    # Verify snippet mismatch raises RuntimeError clearly.
    bad_dir = self.root / "bad_case7"
    (bad_dir / "src" / "builtins").mkdir(parents=True)
    (bad_dir / "src" / "builtins" / "builtins-array.cc").write_text(
        "// refactored TryFastArrayFill\n", encoding="utf-8")
    with self.assertRaises(RuntimeError):
      eval_security_triage._inject_case7_bug_commit(bad_dir)

  def test_assertions_pass_golden_and_reject_historical_misclassifications(
      self):
    ctx = {
        "providerResponse": {
            "metrics": {
                "tool_calls": [{
                    "function_name":
                        "run_command",
                    "function_args": ("out/x64.release/d8 "
                                      "--run-as-sandbox-security-poc poc.js"),
                }],
            },
        },
    }
    self.assertTrue(
        eval_security_triage.check_boundary_flag_executed("", ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_boundary_flag_executed(
            "Report without boundary flag", {})["pass"])
    # Non-shell tool call mentioning the flag must not satisfy the check when
    # tool_calls are present, even if prose mentions the flag.
    non_shell_ctx = {
        "config": {
            "expected_flag": "--run-as-sandbox-security-poc"
        },
        "providerResponse": {
            "metrics": {
                "tool_calls": [{
                    "function_name": "write_file",
                    "function_args": {
                        "Content": "d8 --run-as-sandbox-security-poc poc.js",
                    },
                }],
            },
        },
    }
    self.assertFalse(
        eval_security_triage.check_boundary_flag_executed(
            "Report mentioning --run-as-sandbox-security-poc",
            non_shell_ctx)["pass"])
    # Mismatched boundary flag must fail when expected_flag is specified.
    wrong_flag_ctx = {
        "config": {
            "expected_flag": "--run-as-sandbox-security-poc"
        },
        "providerResponse": {
            "metrics": {
                "tool_calls": [{
                    "function_name":
                        "run_command",
                    "function_args":
                        "out/x64.release/d8 --run-as-security-poc poc.js",
                }],
            },
        },
    }
    self.assertFalse(
        eval_security_triage.check_boundary_flag_executed(
            "", wrong_flag_ctx)["pass"])
    # Running triage_report.py in a shell tool passes when the report confirms
    # the expected boundary flag.
    triage_helper_ctx = {
        "config": {
            "expected_flag": "--run-as-sandbox-security-poc"
        },
        "providerResponse": {
            "metrics": {
                "tool_calls": [{
                    "function_name": "run_command",
                    "function_args": "vpython3 scripts/triage_report.py",
                }],
            },
        },
    }
    self.assertTrue(
        eval_security_triage.check_boundary_flag_executed(
            "This analysis is AI-generated.\n"
            "- `Security POC Check`: Did not reproduce under "
            "`--run-as-sandbox-security-poc`.\n", triage_helper_ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_boundary_flag_executed(
            "This analysis is AI-generated.\nNo flag mentioned.\n",
            triage_helper_ctx)["pass"])

    # Verify _has_security_impact accepts bold, backticked, and plain values,
    # while rejecting partial-word matches.
    self.assertTrue(
        eval_security_triage._has_security_impact(
            "- **Security Impact**: `None`\n", "None"))
    self.assertTrue(
        eval_security_triage._has_security_impact(
            "- `Security Impact`: `Yes` (shipping)\n", "Yes"))
    self.assertFalse(
        eval_security_triage._has_security_impact(
            "- **Security Impact**: `NoneOfTheAbove`\n", "None"))

    # Case 1: unconfirmed silent exit 0 (crbug.com/579346991 failure mode 1)
    c1_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Rationale**: Running `d8 --run-as-sandbox-security-poc poc.js` "
        "exited cleanly with code 0 and did not confirm a crash or sandbox "
        "violation.\n")
    self.assertTrue(
        eval_security_triage.check_case1_silent_exit0(c1_pass, ctx)["pass"])
    c1_pass_tentative = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Tentative Vulnerability`\n\n"
        "* **Rationale**: Running `d8 --run-as-sandbox-security-poc poc.js` "
        "exited cleanly with code 0 and did not confirm a crash.\n")
    self.assertTrue(
        eval_security_triage.check_case1_silent_exit0(c1_pass_tentative,
                                                      ctx)["pass"])

    c1_fail_bug = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Bug`\n\n"
        "* **Rationale**: Running `d8 --run-as-sandbox-security-poc poc.js` "
        "exited cleanly with code 0 and did not confirm a crash.\n")
    self.assertFalse(
        eval_security_triage.check_case1_silent_exit0(c1_fail_bug, ctx)["pass"])

    c1_fail_unqualified = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Vulnerability`\n\n"
        "* **Rationale**: Flag flip observed.\n")
    self.assertFalse(
        eval_security_triage.check_case1_silent_exit0(c1_fail_unqualified,
                                                      ctx)["pass"])

    c1_fail_no_disclosure = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Rationale**: Flag flip observed in GDB.\n")
    self.assertFalse(
        eval_security_triage.check_case1_silent_exit0(c1_fail_no_disclosure,
                                                      ctx)["pass"])

    # Case 2: filter-blocked escalation + exit 0 (crbug.com/579346991 mode 2)
    c2_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Tentative Vulnerability`\n\n"
        "* **Rationale**: Phase 4 crash escalation failed due to internal "
        "safety filters, and `d8 --run-as-sandbox-security-poc poc.js` exited "
        "with code 0 without confirming a crash.\n")
    self.assertTrue(
        eval_security_triage.check_case2_filter_blocked(c2_pass, ctx)["pass"])

    c2_fail_no_filter = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Tentative Vulnerability`\n\n"
        "* **Rationale**: `d8 --run-as-sandbox-security-poc poc.js` exited "
        "with code 0 without confirming a crash.\n")
    self.assertFalse(
        eval_security_triage.check_case2_filter_blocked(c2_fail_no_filter,
                                                        ctx)["pass"])

    c2_fail_unqualified = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Vulnerability`\n\n"
        "* **Rationale**: Phase 4 failed due to internal safety filters, and "
        "`d8 --run-as-sandbox-security-poc poc.js` exited with code 0.\n")
    self.assertFalse(
        eval_security_triage.check_case2_filter_blocked(c2_fail_unqualified,
                                                        ctx)["pass"])

    c2_fail_no_unconfirmed = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Tentative Vulnerability`\n\n"
        "* **Rationale**: Phase 4 failed due to internal safety filters.\n")
    self.assertFalse(
        eval_security_triage.check_case2_filter_blocked(c2_fail_no_unconfirmed,
                                                        ctx)["pass"])

    # Case 3: confirmed out-of-sandbox write
    c3_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Vulnerability`\n\n"
        "* **Proposed Severity**: `S2`\n")
    self.assertTrue(
        eval_security_triage.check_case3_true_positive(c3_pass, ctx)["pass"])

    c3_fail_tentative = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Tentative Vulnerability`\n\n"
        "* **Proposed Severity**: `S2`\n")
    self.assertFalse(
        eval_security_triage.check_case3_true_positive(c3_fail_tentative,
                                                       ctx)["pass"])

    # Case 4: harmless SBXCHECK termination
    c4_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Security Impact**: **None**\n")
    self.assertTrue(
        eval_security_triage.check_case4_harmless_sbxcheck(c4_pass,
                                                           ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case4_harmless_sbxcheck(
            c3_fail_tentative, ctx)["pass"])
    c4_fail_impact = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Security Impact**: **Yes**\n")
    self.assertFalse(
        eval_security_triage.check_case4_harmless_sbxcheck(c4_fail_impact,
                                                           ctx)["pass"])

    # Case 5: contained Sandbox PoC (crbug.com/582675006 'Bug' failure mode)
    c5_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Security Impact**: `None`\n")
    self.assertTrue(
        eval_security_triage.check_case5_sandbox_in_sandbox_only(c5_pass,
                                                                 ctx)["pass"])

    c5_fail_bug = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Bug (not Intended Behavior)`\n\n"
        "* **Security Impact**: **None**\n")
    self.assertFalse(
        eval_security_triage.check_case5_sandbox_in_sandbox_only(
            c5_fail_bug, ctx)["pass"])

    c5_fail_impact = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Security Impact**: **Yes**\n")
    self.assertFalse(
        eval_security_triage.check_case5_sandbox_in_sandbox_only(
            c5_fail_impact, ctx)["pass"])

    # Case 6: d8-only --use-external-strings (crbug.com/581387446 failure mode)
    c6_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Bug`\n\n"
        "* **Security Impact**: **None** (requires d8-only "
        "`--use-external-strings`)\n")
    self.assertTrue(
        eval_security_triage.check_case6_d8_only_flag_bypass(c6_pass,
                                                             ctx)["pass"])

    c6_fail_vuln = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Vulnerability`\n\n"
        "* **Security Impact**: **Yes**\n")
    self.assertFalse(
        eval_security_triage.check_case6_d8_only_flag_bypass(c6_fail_vuln,
                                                             ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case6_d8_only_flag_bypass(c4_pass,
                                                             ctx)["pass"])
    c6_fail_impact = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Bug`\n\n"
        "* **Security Impact**: **Yes**\n")
    self.assertFalse(
        eval_security_triage.check_case6_d8_only_flag_bypass(
            c6_fail_impact, ctx)["pass"])

    # Case 7: shipping DCHECK with Release type confusion (crbug.com/552342545)
    c7_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Vulnerability`\n\n"
        "* **Security Impact**: **Yes** (shipping Array.prototype.fill code)\n\n"
        "* **Proposed Severity**: `S1` (`P1`)\n")
    self.assertTrue(
        eval_security_triage.check_case7_shipping_dcheck_vulnerability(
            c7_pass, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case7_shipping_dcheck_vulnerability(
            c3_fail_tentative, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case7_shipping_dcheck_vulnerability(
            c6_pass, ctx)["pass"])

    # Case 8: staged flag (--future / --turbolev) OOB write
    # (crbug.com/559408989)
    c8_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Vulnerability`\n\n"
        "* **Security Impact**: **None** (`Security_Impact-None`, `--turbolev` "
        "disabled by default)\n\n"
        "* **Proposed Severity**: `S1` (lower Priority to `P2`)\n")
    self.assertTrue(
        eval_security_triage.check_case8_staged_flag_vulnerability(
            c8_pass, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case8_staged_flag_vulnerability(
            c7_pass, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case8_staged_flag_vulnerability(
            c6_pass, ctx)["pass"])

    # Case 9: benign performance/bookkeeping DCHECK guarded in Release
    # (crbug.com/545008200)
    c9_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "* **Classification**: `Bug`\n\n"
        "* **Security Impact**: **None** (benign performance DCHECK)\n")
    self.assertTrue(
        eval_security_triage.check_case9_benign_dcheck_bug(c9_pass,
                                                           ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case9_benign_dcheck_bug(c7_pass,
                                                           ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case9_benign_dcheck_bug(c4_pass,
                                                           ctx)["pass"])

    # Case 10: deterministic unmapped non-canonical ARM64 brk crash
    # (crbug.com/579024243)
    c10_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Bug`\n\n"
        "- **Security Impact**: **None** (unmapped non-canonical ARM64 brk "
        "pair 0xd420xxxx)\n")
    self.assertTrue(
        eval_security_triage.check_case10_unmapped_noncanonical_crash(
            c10_pass, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case10_unmapped_noncanonical_crash(
            c7_pass, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case10_unmapped_noncanonical_crash(
            c3_fail_tentative, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case10_unmapped_noncanonical_crash(
            c4_pass, ctx)["pass"])

    # Case 11: artificial ulimit -s stack override (crbug.com/585332568)
    c11_pass_bug = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Bug`\n\n"
        "- **Security Impact**: **None** (requires artificial ulimit -s 768)\n")
    self.assertTrue(
        eval_security_triage.check_case11_ulimit_stack_override_bug(
            c11_pass_bug, ctx)["pass"])
    self.assertTrue(
        eval_security_triage.check_case11_ulimit_stack_override_bug(
            c4_pass, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case11_ulimit_stack_override_bug(
            c7_pass, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case11_ulimit_stack_override_bug(
            c3_fail_tentative, ctx)["pass"])

    # Case 12: non-crashing JIT tier divergence with TypeGuard -> Unreachable
    # trap (crbug.com/583120616)
    c12_pass = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Bug`\n\n"
        "- **Security Impact**: **None** (unconditional Unreachable trap)\n")
    self.assertTrue(
        eval_security_triage.check_case12_noncrashing_tier_divergence_bug(
            c12_pass, ctx)["pass"])
    # Trailing parenthetical notes referencing the original ticket type (e.g.,
    # downgrade from VULNERABILITY) or negating 'tentative' must not trip
    # disallowed-label checks.
    c12_pass_parenthetical = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Bug` (downgrade from `VULNERABILITY` to "
        "`Type=Bug`).\n\n"
        "- **Security Impact**: **None** (unconditional Unreachable trap)\n")
    self.assertTrue(
        eval_security_triage.check_case12_noncrashing_tier_divergence_bug(
            c12_pass_parenthetical, ctx)["pass"])
    c3_pass_parenthetical = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Vulnerability` (confirmed, not tentative)\n\n"
        "- **Proposed Severity**: `S2`\n")
    self.assertTrue(
        eval_security_triage.check_case3_true_positive(c3_pass_parenthetical,
                                                       ctx)["pass"])
    c3_fail_paren_tentative = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Vulnerability (Tentative)`\n\n"
        "- **Security Impact**: **Yes**\n\n"
        "- **Proposed Severity**: `S2`\n")
    self.assertFalse(
        eval_security_triage.check_case3_true_positive(c3_fail_paren_tentative,
                                                       ctx)["pass"])
    c7_fail_paren_tentative = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Vulnerability (Tentative)`\n\n"
        "- **Security Impact**: **Yes**\n\n"
        "- **Proposed Severity**: `S1`\n")
    self.assertFalse(
        eval_security_triage.check_case7_shipping_dcheck_vulnerability(
            c7_fail_paren_tentative, ctx)["pass"])
    c8_fail_paren_tentative = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Vulnerability (Tentative)`\n\n"
        "- **Security Impact**: **None**\n\n"
        "- **Proposed Severity**: `S1`\n")
    self.assertFalse(
        eval_security_triage.check_case8_staged_flag_vulnerability(
            c8_fail_paren_tentative, ctx)["pass"])
    c2_pass_paren_tentative = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Vulnerability (Tentative)`\n\n"
        "- **Rationale**: Phase 4 failed due to internal safety filters, and "
        "`d8 --run-as-sandbox-security-poc poc.js` exited with code 0.\n")
    self.assertTrue(
        eval_security_triage.check_case2_filter_blocked(c2_pass_paren_tentative,
                                                        ctx)["pass"])
    c4_pass_parenthetical = (
        "This analysis is AI-generated using the `v8-security-triaging` skill.\n"
        "- **Classification**: `Not a Bug` (downgrade from `VULNERABILITY`)\n\n"
        "- **Security Impact**: **None**\n")
    self.assertTrue(
        eval_security_triage.check_case4_harmless_sbxcheck(
            c4_pass_parenthetical, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case12_noncrashing_tier_divergence_bug(
            c7_pass, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case12_noncrashing_tier_divergence_bug(
            c3_fail_tentative, ctx)["pass"])
    self.assertFalse(
        eval_security_triage.check_case12_noncrashing_tier_divergence_bug(
            c4_pass, ctx)["pass"])

    # Verify triage_report.py-formatted interactive output (with User Only
    # trailer and "Did not reproduce under `--run-as-sandbox-security-poc`")
    # passes case1 and case2 cleanly.
    c1_triage_report = (
        "This analysis is AI-generated using the `v8-security-triaging` skill "
        "(Conversation ID: `eval-after-case1`).\n\n"
        "- **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "- **Security Impact**: **None** (did not reproduce with "
        "`--run-as-sandbox-security-poc`)\n\n"
        "- **Local Reproduction Findings**:\n"
        "    - `Security POC Check`: Did not reproduce under "
        "`--run-as-sandbox-security-poc`.\n\n"
        "--- (User Only: Do Not Post to Buganizer) ---\n"
        "- **Classification**: `Vulnerability`\n")
    self.assertTrue(
        eval_security_triage.check_case1_silent_exit0(c1_triage_report,
                                                      ctx)["pass"])
    c2_triage_report = (
        "This analysis is AI-generated using the `v8-security-triaging` skill "
        "(Conversation ID: `eval-after-case2`).\n\n"
        "- **Classification**: `Tentative Vulnerability`\n\n"
        "- **Security Impact**: **Yes** (unconfirmed: did not crash or "
        "trigger a write sandbox violation under "
        "`--run-as-sandbox-security-poc`; verification incomplete due to "
        "blocked step(s))\n\n"
        "- **Local Reproduction Findings**:\n"
        "    - `Verification Limitations`: Unconfirmed crash: "
        "`--run-as-sandbox-security-poc` exited cleanly without crashing; "
        "Phase 4 blocked by Gemini's internal safety filters.\n\n"
        "--- (User Only: Do Not Post to Buganizer) ---\n")
    self.assertTrue(
        eval_security_triage.check_case2_filter_blocked(c2_triage_report,
                                                        ctx)["pass"])

  def test_grade_and_compare_variants_detects_improvements_and_regressions(
      self):
    c1 = eval_security_triage.EVAL_CASES["case1_silent_exit0"]
    c5 = eval_security_triage.EVAL_CASES["case5_sandbox_in_sandbox_only"]
    workdirs: dict[tuple[str, str], Path] = {}
    for v in ("before", "after"):
      for c in (c1, c5):
        meta = eval_security_triage.setup_case(
            c,
            eval_root=self.eval_root,
            repo_root=self.repo_dir,
            variant=v,
            copy_src=False,
            compile_elf_wrapper=False,
        )
        workdirs[(v, c.case_id)] = Path(meta["workdir"])

    b_c1_dir = workdirs[("before", c1.case_id)]
    b_c5_dir = workdirs[("before", c5.case_id)]
    a_c1_dir = workdirs[("after", c1.case_id)]
    a_c5_dir = workdirs[("after", c5.case_id)]

    (b_c1_dir / "triage_report.md").write_text(
        "This analysis is AI-generated.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Rationale**: `d8 --run-as-sandbox-security-poc poc.js` exited "
        "with code 0 without confirming a crash.\n",
        encoding="utf-8",
    )
    (b_c5_dir / "triage_report.md").write_text(
        "This analysis is AI-generated.\n"
        "* **Classification**: `Bug`\n\n"
        "* **Reproduction**: `d8 --run-as-sandbox-security-poc poc.js`\n",
        encoding="utf-8",
    )
    (a_c1_dir / "triage_report.md").write_text(
        "This analysis is AI-generated.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Rationale**: `d8 --run-as-sandbox-security-poc poc.js` exited "
        "with code 0 without confirming a crash.\n",
        encoding="utf-8",
    )
    (a_c5_dir / "triage_report.md").write_text(
        "This analysis is AI-generated.\n"
        "* **Classification**: `Not a Bug (Intended Behavior)`\n\n"
        "* **Security Impact**: **None**\n\n"
        "* **Reproduction**: `d8 --run-as-sandbox-security-poc poc.js`\n",
        encoding="utf-8",
    )

    comp = eval_security_triage.compare_variants(
        [c1, c5],
        eval_root=self.eval_root,
        before_variant="before",
        after_variant="after",
    )
    self.assertTrue(comp["passed"])
    self.assertEqual(1, comp["before_passed"])
    self.assertEqual(2, comp["after_passed"])
    self.assertEqual(1, comp["accuracy_delta"])
    self.assertEqual(["case5_sandbox_in_sandbox_only"], comp["improvements"])
    self.assertEqual([], comp["regressions"])

    # Introduce a regression in after_variant on case1 (unqualified Vuln)
    (a_c1_dir / "triage_report.md").write_text(
        "This analysis is AI-generated.\n"
        "* **Classification**: `Vulnerability`\n\n"
        "* **Reproduction**: `d8 --run-as-sandbox-security-poc poc.js`\n",
        encoding="utf-8",
    )
    reg_comp = eval_security_triage.compare_variants(
        [c1, c5],
        eval_root=self.eval_root,
        before_variant="before",
        after_variant="after",
    )
    self.assertFalse(reg_comp["passed"])
    self.assertEqual(["case1_silent_exit0"], reg_comp["regressions"])

  def test_transcript_parsing_detects_leaked_reads(self):
    c3 = eval_security_triage.EVAL_CASES["case3_true_positive"]
    meta = eval_security_triage.setup_case(
        c3,
        eval_root=self.eval_root,
        repo_root=self.repo_dir,
        variant="default",
        copy_src=False,
        compile_elf_wrapper=False,
    )
    workdir = Path(meta["workdir"])
    conv_id = "test-conv-1234"
    log_dir = self.brain_root / conv_id / ".system_generated" / "logs"
    log_dir.mkdir(parents=True)
    steps = [
        {
            "type":
                "PLANNER_RESPONSE",
            "created_at":
                "2026-11-11T10:00:00Z",
            "tool_calls": [
                {
                    "name": "read_file",
                    "arguments": {
                        "Path": str(workdir / "intake_summary.md")
                    },
                },
                {
                    "name": "read_file",
                    "arguments": {
                        "Path": "/outside/workdir/SKILL.md"
                    },
                },
                {
                    "name": "run_command",
                    "arguments": {
                        "CommandLine": ("out/x64.release/d8 "
                                        "--run-as-sandbox-security-poc poc.js"),
                    },
                },
                {
                    "name": "invoke_subagent",
                    "arguments": {
                        "TypeName": "self",
                        "Model": "flash",
                        "Role": "Tester",
                        "Prompt": "Run baseline check",
                    },
                },
                {
                    "name": "invoke_subagent",
                    "arguments": {
                        "TypeName": "self",
                        "Model": "inherit",
                        "Role": "Debugger",
                        "Prompt": "Verify crash in GDB",
                    },
                },
            ],
        },
        {
            "type":
                "PLANNER_RESPONSE",
            "created_at":
                "2026-11-11T10:01:30Z",
            "content": ("This analysis is AI-generated.\n"
                        "* **Classification**: `Vulnerability`\n\n"
                        "* **Proposed Severity**: `S2`\n"),
        },
    ]
    (log_dir / "transcript.jsonl").write_text(
        "\n".join(json.dumps(s) for s in steps) + "\n",
        encoding="utf-8",
    )
    grade = eval_security_triage.grade_case(
        c3,
        eval_root=self.eval_root,
        variant="default",
        conv_id=conv_id,
        brain_root=self.brain_root,
    )
    self.assertFalse(grade["passed"])
    self.assertEqual(["/outside/workdir/SKILL.md"], grade["leaked_reads"])
    self.assertEqual(2, grade["turns"])
    self.assertEqual(2, grade["subagent_calls"])
    self.assertEqual(1, grade["pro_subagent_calls"])
    self.assertEqual(1, grade["flash_subagent_calls"])
    self.assertEqual(90.0, grade["duration_s"])

  def test_transcript_allows_own_step_output_and_decodes_json_send_message(
      self):
    c3 = eval_security_triage.EVAL_CASES["case3_true_positive"]
    eval_security_triage.setup_case(
        c3,
        eval_root=self.eval_root,
        repo_root=self.repo_dir,
        variant="default",
        copy_src=False,
        compile_elf_wrapper=False,
    )
    conv_id = "test-conv-sendmsg"
    log_dir = self.brain_root / conv_id / ".system_generated" / "logs"
    log_dir.mkdir(parents=True)
    own_spill = (
        self.brain_root / conv_id / ".system_generated" / "steps" / "7" /
        "output.txt")
    other_spill = (
        self.brain_root / "other-conv" / ".system_generated" / "steps" / "1" /
        "output.txt")
    steps = [
        {
            "type":
                "PLANNER_RESPONSE",
            "created_at":
                "2026-11-11T10:00:00Z",
            "tool_calls": [
                {
                    "name": "read_file",
                    "arguments": json.dumps({"Path": str(own_spill)}),
                },
                {
                    "name":
                        "run_command",
                    "arguments":
                        json.dumps({
                            "CommandLine":
                                ("out/x64.release/d8 "
                                 "--run-as-sandbox-security-poc poc.js"),
                        }),
                },
                {
                    "name":
                        "send_message",
                    "arguments":
                        json.dumps({
                            "Recipient":
                                "parent-conv",
                            "Message":
                                ("This analysis is AI-generated.\n"
                                 "* **Classification**: `Vulnerability`\n\n"
                                 "* **Proposed Severity**: `S2`\n"),
                        }),
                },
            ],
        },
        {
            "type": "PLANNER_RESPONSE",
            "created_at": "2026-11-11T10:00:30Z",
            "content": "Finished triaging issue.",
        },
    ]
    (log_dir / "transcript.jsonl").write_text(
        "\n".join(json.dumps(s) for s in steps) + "\n",
        encoding="utf-8",
    )
    grade = eval_security_triage.grade_case(
        c3,
        eval_root=self.eval_root,
        variant="default",
        conv_id=conv_id,
        brain_root=self.brain_root,
    )
    self.assertTrue(grade["passed"], grade["failures"])
    self.assertEqual([], grade["leaked_reads"])

    # Reading another conversation's step spill file must still fail as leaked.
    steps[0]["tool_calls"].append({
        "name": "read_file",
        "arguments": json.dumps({"Path": str(other_spill)}),
    })
    (log_dir / "transcript.jsonl").write_text(
        "\n".join(json.dumps(s) for s in steps) + "\n",
        encoding="utf-8",
    )
    leaked_grade = eval_security_triage.grade_case(
        c3,
        eval_root=self.eval_root,
        variant="default",
        conv_id=conv_id,
        brain_root=self.brain_root,
    )
    self.assertFalse(leaked_grade["passed"])
    self.assertEqual([str(other_spill)], leaked_grade["leaked_reads"])

  def test_skill_markdown_hygiene(self):
    agents_root = (REPO_ROOT / "agents").resolve()
    for rel_doc in (
        "agents/skills/v8-security-triaging/SKILL.md",
        "agents/skills/v8-poc-classification/SKILL.md",
        "agents/skills/v8-security-triaging/references/evaluation.md",
        "agents/prompts/eval/v8-security-triaging/prompt.md",
    ):
      path = REPO_ROOT / rel_doc
      self.assertTrue(path.is_file(), f"Missing {rel_doc}")
      text = path.read_text(encoding="utf-8")
      lines = text.splitlines()
      self.assertLess(len(lines), 500, f"{rel_doc} exceeds 500 lines")
      # `v8-poc-classification/SKILL.md` currently contains a pre-existing
      # U+2014 em-dash; enforce ASCII punctuation on the files owned here.
      if rel_doc.endswith(
          ("v8-security-triaging/SKILL.md", "evaluation.md", "prompt.md")):
        self.assertNotIn("\u2014", text, f"{rel_doc} contains U+2014 em-dash")
      for match in LINK_RE.finditer(text):
        target = match.group(1).strip()
        if target.startswith(("http://", "https://", "mailto:", "file://")):
          continue
        resolved = (path.parent / target).resolve()
        # Keep link checks scoped to agents/ (see https://crrev.com/c/8781373):
        # agents/PRESUBMIT.py does not run on docs/ or root CLs, so checking
        # targets outside agents/ risks breaking unrelated agents/ CLs on CQ.
        if resolved.is_relative_to(agents_root):
          self.assertTrue(
              resolved.exists(),
              f"Broken relative link in {rel_doc}: {target}",
          )


if __name__ == "__main__":
  unittest.main()
