#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

import contextlib
import io
import os
from pathlib import Path
import shlex
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "dev"))
import install_for_jetski  # noqa: E402
import setup_worktree_build  # noqa: E402

_HOST_GIT_ENV_VARS = (
    "GIT_DIR",
    "GIT_WORK_TREE",
    "GIT_COMMON_DIR",
    "GIT_INDEX_FILE",
    "GIT_CONFIG_PARAMETERS",
    "GIT_CONFIG_COUNT",
)


class InstallForJetskiTest(unittest.TestCase):

  def setUp(self):
    self.temp_dir = tempfile.TemporaryDirectory()
    self.addCleanup(self.temp_dir.cleanup)
    self.base_dir = Path(self.temp_dir.name).resolve()

    # Isolate git from host global/system config (e.g. core.hooksPath,
    # init.templateDir, commit.gpgsign) and inherited GIT_* env vars.
    empty_gitconfig = self.base_dir / "empty.gitconfig"
    empty_gitconfig.write_text("", encoding="utf-8")
    clean_env = {
        k: v for k, v in os.environ.items() if k not in _HOST_GIT_ENV_VARS
    }
    clean_env["GIT_CONFIG_GLOBAL"] = str(empty_gitconfig)
    clean_env["GIT_CONFIG_NOSYSTEM"] = "1"
    env_patcher = mock.patch.dict(os.environ, clean_env, clear=True)
    env_patcher.start()
    self.addCleanup(env_patcher.stop)

    self.repo_root = self.base_dir / "v8"
    self._init_fake_v8_repo(self.repo_root)

  def _require_symlinks(self) -> None:
    probe_target = self.base_dir / "_symlink_probe_target"
    probe_link = self.base_dir / "_symlink_probe_link"
    probe_target.write_text("probe", encoding="utf-8")
    try:
      probe_link.symlink_to(probe_target)
    except OSError as exc:
      self.skipTest(f"Symlinks are unavailable: {exc}")
    finally:
      if probe_link.is_symlink():
        probe_link.unlink()
      if probe_target.exists():
        probe_target.unlink()

  def _require_config_hooks_git(self) -> None:
    ver = install_for_jetski._git_version(self.repo_root)
    if ver is None or ver < install_for_jetski.MIN_CONFIG_HOOK_GIT_VERSION:
      self.skipTest(
          f"Requires Git >= {install_for_jetski.MIN_CONFIG_HOOK_GIT_VERSION}; "
          f"found {ver}")

  def _run_git(self, cwd: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=True,
    )

  def _init_fake_v8_repo(self, root: Path) -> None:
    (root / "agents" / "rules").mkdir(parents=True)
    (root / "agents" / "skills" / "sample-skill").mkdir(parents=True)
    (root / "agents" / "plugins").mkdir(parents=True)
    (root / "agents" / "shared" / "skills" /
     "cl-description").mkdir(parents=True)
    (root / "agents" / "rules" / "git-commit.md").write_text(
        "---\ntrigger: always_on\n---\n# rule\n", encoding="utf-8")
    (root / "agents" / "skills" / "sample-skill" / "SKILL.md").write_text(
        "---\nname: sample-skill\n---\n", encoding="utf-8")
    (root / "agents" / "shared" / "skills" / "cl-description" /
     "SKILL.md").write_text(
         "---\nname: cl-description\n---\n", encoding="utf-8")
    (root / ".gitignore").write_text(
        ".agents\nGEMINI.md\nAGENTS.md\n/agents/shared\n", encoding="utf-8")

    self._run_git(root, "init")
    self._run_git(root, "config", "user.email", "test@example.com")
    self._run_git(root, "config", "user.name", "Test User")
    self._run_git(root, "add", ".gitignore", "agents/rules/git-commit.md",
                  "agents/skills/sample-skill/SKILL.md")
    self._run_git(root, "commit", "-m", "Initial commit")

  def test_install_creates_agents_symlinks_and_config_hook(self):
    self._require_symlinks()
    with mock.patch.object(
        install_for_jetski, "_git_version", return_value=(2, 54)):
      install_for_jetski.install_for_jetski(self.repo_root)

    self.assertTrue((self.repo_root / ".agents").is_dir())
    self.assertFalse((self.repo_root / ".agents").is_symlink())
    self.assertTrue(
        (self.repo_root / ".agents" / "rules" / "git-commit.md").is_symlink())
    self.assertTrue(
        (self.repo_root / ".agents" / "skills" / "sample-skill").is_symlink())
    self.assertTrue(
        (self.repo_root / ".agents" / "skills" / "cl-description").is_symlink())
    self.assertEqual(
        (self.repo_root / "GEMINI.md").read_text(encoding="utf-8"),
        "@[Modular Rules](agents/prompts/templates/modular.md)\n",
    )

    hook_script = (
        self.repo_root / ".git" / "hooks" /
        install_for_jetski.WORKTREE_HOOK_SCRIPT_NAME)
    self.assertTrue(hook_script.is_file())
    self.assertFalse(
        (self.repo_root / ".git" / "hooks" / "post-checkout").exists())
    if os.name != "nt":
      self.assertTrue(bool(hook_script.stat().st_mode & stat.S_IXUSR))
    hook_bytes = hook_script.read_bytes()
    self.assertNotIn(b"\r\n", hook_bytes)
    self.assertTrue(hook_bytes.startswith(b"#!/bin/sh\n"))

    event_key = f"hook.{install_for_jetski.WORKTREE_HOOK_NAME}.event"
    cmd_key = f"hook.{install_for_jetski.WORKTREE_HOOK_NAME}.command"
    enabled_key = f"hook.{install_for_jetski.WORKTREE_HOOK_NAME}.enabled"
    expected_cmd = shlex.quote(hook_script.resolve().as_posix())
    self.assertEqual(
        install_for_jetski._get_local_git_config_all(self.repo_root, event_key),
        ["post-checkout"])
    self.assertEqual(
        install_for_jetski._get_local_git_config_all(self.repo_root, cmd_key),
        [expected_cmd])

    # Re-running is idempotent, upgrades a stale script in place, and preserves
    # an explicit `hook.<name>.enabled = false` opt-out.
    hook_script.write_text("#!/bin/sh\necho stale\n", encoding="utf-8")
    self._run_git(self.repo_root, "config", "--local", enabled_key, "false")
    with mock.patch.object(
        install_for_jetski, "_git_version", return_value=(2, 54)):
      install_for_jetski.install_for_jetski(self.repo_root)

    self.assertEqual(
        hook_script.read_text(encoding="utf-8"),
        install_for_jetski.POST_CHECKOUT_HOOK_SCRIPT)
    self.assertEqual(
        install_for_jetski._get_local_git_config_all(self.repo_root, event_key),
        ["post-checkout"])
    self.assertEqual(
        install_for_jetski._get_local_git_config_all(self.repo_root, cmd_key),
        [expected_cmd])
    self.assertEqual(
        install_for_jetski._get_local_git_config_all(self.repo_root,
                                                     enabled_key), ["false"])

  def test_skips_config_hook_on_old_git(self):
    buf = io.StringIO()
    with mock.patch.object(
        install_for_jetski, "_git_version", return_value=(2, 50)):
      with contextlib.redirect_stdout(buf):
        installed = install_for_jetski.install_worktree_post_checkout_hook(
            self.repo_root)

    self.assertFalse(installed)
    self.assertIn("2.54", buf.getvalue())
    self.assertFalse((self.repo_root / ".git" / "hooks" /
                      install_for_jetski.WORKTREE_HOOK_SCRIPT_NAME).exists())
    self.assertEqual(
        install_for_jetski._get_local_git_config_all(
            self.repo_root,
            f"hook.{install_for_jetski.WORKTREE_HOOK_NAME}.event"), [])

  def test_skips_symlinked_hook_script(self):
    self._require_symlinks()
    shared_hook = self.base_dir / "shared-hook"
    original = "#!/bin/sh\n# shared hook\n"
    shared_hook.write_text(original, encoding="utf-8", newline="\n")
    hook_script = (
        self.repo_root / ".git" / "hooks" /
        install_for_jetski.WORKTREE_HOOK_SCRIPT_NAME)
    hook_script.parent.mkdir(parents=True, exist_ok=True)
    hook_script.symlink_to(shared_hook)

    with mock.patch.object(
        install_for_jetski, "_git_version", return_value=(2, 54)):
      installed = install_for_jetski.install_worktree_post_checkout_hook(
          self.repo_root)
    self.assertFalse(installed)
    self.assertEqual(shared_hook.read_text(encoding="utf-8"), original)
    self.assertEqual(
        install_for_jetski._get_local_git_config_all(
            self.repo_root,
            f"hook.{install_for_jetski.WORKTREE_HOOK_NAME}.event"), [])

  def test_hook_script_symlinks_worktree_and_ignores_untrusted_python(self):
    self._require_symlinks()
    if os.name == "nt":
      self.skipTest("Direct #!/bin/sh execution requires POSIX shell")

    (self.repo_root / "AGENTS.md").write_text("# agents\n", encoding="utf-8")
    with mock.patch.object(
        install_for_jetski, "_git_version", return_value=(2, 54)):
      install_for_jetski.install_for_jetski(self.repo_root)

    sentinel = self.base_dir / "pwned_direct.txt"
    self._run_git(self.repo_root, "checkout", "-b", "untrusted-direct")
    (self.repo_root / "subprocess.py").write_text(
        f"open({str(sentinel)!r}, 'w').write('executed')\n"
        "raise RuntimeError('should not be imported')\n",
        encoding="utf-8")
    self._run_git(self.repo_root, "add", "subprocess.py")
    self._run_git(self.repo_root, "commit", "-m", "Add untrusted subprocess.py")
    self._run_git(self.repo_root, "checkout", "-")

    wt = self.base_dir / "wt-direct-hook"
    self._run_git(self.repo_root, "-c", "hook.post-checkout.enabled=false",
                  "worktree", "add", "--detach", str(wt), "untrusted-direct")
    head = self._run_git(wt, "rev-parse", "HEAD").stdout.strip()

    hook_script = (
        self.repo_root / ".git" / "hooks" /
        install_for_jetski.WORKTREE_HOOK_SCRIPT_NAME)
    subprocess.run([str(hook_script), "0" * 40, head, "1"], cwd=wt, check=True)

    self.assertFalse(sentinel.exists())
    for name in install_for_jetski.WORKTREE_AGENT_ENTRIES:
      link = wt / name
      self.assertTrue(link.is_symlink(), f"{name} should be symlinked")
      self.assertEqual(link.resolve(), (self.repo_root / name).resolve())

    # Non-zero previous HEAD must be a no-op (normal branch switch).
    (wt / "AGENTS.md").unlink()
    subprocess.run([str(hook_script), head, head, "1"], cwd=wt, check=True)
    self.assertFalse((wt / "AGENTS.md").exists())
    self.assertFalse((wt / "AGENTS.md").is_symlink())

  def test_post_checkout_hook_symlinks_new_worktree_and_nested_worktree(self):
    self._require_symlinks()
    self._require_config_hooks_git()
    (self.repo_root / "AGENTS.md").write_text("# agents\n", encoding="utf-8")
    install_for_jetski.install_for_jetski(self.repo_root)

    wt1 = self.base_dir / "nested" / "wt1"
    self._run_git(self.repo_root, "worktree", "add", "-b", "br1", str(wt1))

    for name in (".agents", "GEMINI.md", "AGENTS.md"):
      link = wt1 / name
      self.assertTrue(link.is_symlink(), f"{name} should be symlinked")
      expected_rel = os.path.relpath((self.repo_root / name).resolve(),
                                     wt1.resolve())
      self.assertEqual(os.readlink(link), expected_rel)
      self.assertEqual(link.resolve(), (self.repo_root / name).resolve())

    # Normal branch switch inside the worktree must skip the initial-checkout
    # guard (verified by checking that a removed symlink is not re-created).
    (wt1 / "AGENTS.md").unlink()
    self._run_git(wt1, "checkout", "-b", "br1-next")
    self.assertFalse((wt1 / "AGENTS.md").exists())
    self.assertFalse((wt1 / "AGENTS.md").is_symlink())

    # Creating a second worktree from the first linked worktree also works.
    wt2 = self.base_dir / "wt2"
    self._run_git(wt1, "worktree", "add", "-b", "br2", str(wt2))
    self.assertTrue((wt2 / ".agents").is_symlink())
    self.assertEqual((wt2 / ".agents").resolve(),
                     (self.repo_root / ".agents").resolve())
    self.assertEqual((wt2 / "GEMINI.md").resolve(),
                     (self.repo_root / "GEMINI.md").resolve())

    # Disabling post-checkout hooks via `-c hook.post-checkout.enabled=false`
    # suppresses the config-based hook (used by isolated eval harnesses).
    wt_disabled = self.base_dir / "wt-disabled"
    self._run_git(self.repo_root, "-c", "hook.post-checkout.enabled=false",
                  "worktree", "add", "-b", "br-disabled", str(wt_disabled))
    for name in install_for_jetski.WORKTREE_AGENT_ENTRIES:
      self.assertFalse((wt_disabled / name).exists())
      self.assertFalse((wt_disabled / name).is_symlink())

  def test_post_checkout_hook_ignores_untrusted_python_modules_in_worktree(
      self):
    self._require_symlinks()
    self._require_config_hooks_git()
    install_for_jetski.install_for_jetski(self.repo_root)

    # Commit a malicious top-level subprocess.py on a separate branch; checking
    # it out into a worktree must not import it (hook runs Python with `-I`).
    sentinel = self.base_dir / "pwned.txt"
    self._run_git(self.repo_root, "checkout", "-b", "untrusted")
    (self.repo_root / "subprocess.py").write_text(
        f"open({str(sentinel)!r}, 'w').write('executed')\n"
        "raise RuntimeError('should not be imported')\n",
        encoding="utf-8")
    self._run_git(self.repo_root, "add", "subprocess.py")
    self._run_git(self.repo_root, "commit", "-m", "Add untrusted subprocess.py")
    self._run_git(self.repo_root, "checkout", "-")

    wt = self.base_dir / "wt-untrusted"
    self._run_git(self.repo_root, "worktree", "add", "--detach", str(wt),
                  "untrusted")

    self.assertFalse(sentinel.exists())
    self.assertTrue((wt / ".agents").is_symlink())
    self.assertTrue((wt / "GEMINI.md").is_symlink())

  def test_post_checkout_hook_composes_with_existing_hook_and_hooks_path(self):
    self._require_symlinks()
    self._require_config_hooks_git()
    custom_hooks = self.base_dir / "global-hooks"
    custom_hooks.mkdir()
    marker_file = self.base_dir / "custom_hook_ran.txt"
    custom_post_checkout = custom_hooks / "post-checkout"
    custom_post_checkout.write_text(
        f"#!/bin/sh\necho ran >> '{marker_file.as_posix()}'\n",
        encoding="utf-8",
        newline="\n")
    custom_post_checkout.chmod(0o755)
    self._run_git(self.repo_root, "config", "core.hooksPath", str(custom_hooks))

    install_for_jetski.install_for_jetski(self.repo_root)

    # Custom hook file is untouched and both hooks run on worktree creation.
    self.assertIn(f"echo ran >> '{marker_file.as_posix()}'",
                  custom_post_checkout.read_text(encoding="utf-8"))
    wt = self.base_dir / "wt-with-custom-hooks-path"
    self._run_git(self.repo_root, "worktree", "add", "-b", "br-custom", str(wt))
    self.assertTrue(marker_file.exists())
    self.assertTrue((wt / ".agents").is_symlink())
    self.assertTrue((wt / "GEMINI.md").is_symlink())

  def test_syncs_existing_linked_worktrees_without_clobbering(self):
    self._require_symlinks()
    wt_missing = self.base_dir / "wt-existing-missing"
    wt_custom = self.base_dir / "wt-existing-custom"
    wt_broken = self.base_dir / "wt-existing-broken"
    self._run_git(self.repo_root, "worktree", "add", "-b", "ex1",
                  str(wt_missing))
    self._run_git(self.repo_root, "worktree", "add", "-b", "ex2",
                  str(wt_custom))
    self._run_git(self.repo_root, "worktree", "add", "-b", "ex3",
                  str(wt_broken))

    (wt_custom / "GEMINI.md").write_text("# custom\n", encoding="utf-8")
    os.symlink("/nonexistent/stale/agents", wt_broken / ".agents")

    install_for_jetski.install_for_jetski(self.repo_root)

    # Missing entries are symlinked.
    self.assertTrue((wt_missing / ".agents").is_symlink())
    self.assertEqual((wt_missing / ".agents").resolve(),
                     (self.repo_root / ".agents").resolve())
    self.assertTrue((wt_missing / "GEMINI.md").is_symlink())

    # Existing custom files are preserved; missing sibling entry still linked.
    self.assertFalse((wt_custom / "GEMINI.md").is_symlink())
    self.assertEqual((wt_custom / "GEMINI.md").read_text(encoding="utf-8"),
                     "# custom\n")
    self.assertTrue((wt_custom / ".agents").is_symlink())

    # Broken symlink is replaced.
    self.assertTrue((wt_broken / ".agents").is_symlink())
    self.assertEqual((wt_broken / ".agents").resolve(),
                     (self.repo_root / ".agents").resolve())

  def test_sync_skips_worktree_with_skip_marker_in_gitdir(self):
    self._require_symlinks()
    (self.repo_root / "AGENTS.md").write_text("# agents\n", encoding="utf-8")
    wt_optout = self.base_dir / "wt-eval-optout"
    self._run_git(self.repo_root, "worktree", "add", "-b", "optout",
                  str(wt_optout))
    wt_git_dir = (wt_optout / self._run_git(
        wt_optout, "rev-parse", "--git-dir").stdout.strip()).resolve()
    (wt_git_dir / install_for_jetski.WORKTREE_SKIP_MARKER).touch()

    install_for_jetski.install_for_jetski(self.repo_root)

    for name in install_for_jetski.WORKTREE_AGENT_ENTRIES:
      self.assertFalse((wt_optout / name).exists())
      self.assertFalse((wt_optout / name).is_symlink())

  def test_setup_worktree_build_tolerates_local_agent_configs(self):
    self._require_symlinks()
    (self.repo_root / "AGENTS.md").write_text("# main\n", encoding="utf-8")
    install_for_jetski.install_for_jetski(self.repo_root)

    wt = self.base_dir / "wt-local-agents"
    self._run_git(self.repo_root, "worktree", "add", "-b", "local-agents",
                  str(wt))
    install_for_jetski.link_agent_files_into_worktree(self.repo_root, wt)
    # Replacing `.agents` symlink via install_for_jetski and adding a custom
    # GEMINI.md must not cause setup_worktree_build.create_relative_symlinks
    # (invoked by gm.py) to exit with an error.
    install_for_jetski.install_for_jetski(wt)
    (wt / "GEMINI.md").unlink()
    (wt / "GEMINI.md").write_text("# local\n", encoding="utf-8")

    setup_worktree_build.create_relative_symlinks(
        self.repo_root, wt, list(install_for_jetski.WORKTREE_AGENT_ENTRIES))

    self.assertTrue((wt / ".agents").is_dir())
    self.assertFalse((wt / ".agents").is_symlink())
    self.assertEqual((wt / "GEMINI.md").read_text(encoding="utf-8"),
                     "# local\n")
    self.assertTrue((wt / "AGENTS.md").is_symlink())

  def test_replaces_broken_gemini_md_symlink(self):
    self._require_symlinks()
    os.symlink("/nonexistent/stale/GEMINI.md", self.repo_root / "GEMINI.md")

    install_for_jetski.install_for_jetski(self.repo_root)

    gemini_md = self.repo_root / "GEMINI.md"
    self.assertFalse(gemini_md.is_symlink())
    self.assertEqual(
        gemini_md.read_text(encoding="utf-8"),
        "@[Modular Rules](agents/prompts/templates/modular.md)\n",
    )

  def test_running_inside_linked_worktree_does_not_mutate_main_repo(self):
    self._require_symlinks()
    # Prepare main repo with custom GEMINI.md and a minimal `.agents` dir.
    (self.repo_root / "GEMINI.md").write_text(
        "@agents/prompts/common.md\n# user rule\n", encoding="utf-8")
    (self.repo_root / ".agents" / "rules").mkdir(parents=True)
    main_marker = self.repo_root / ".agents" / "custom-user-marker"
    main_marker.write_text("keep\n", encoding="utf-8")

    wt = self.base_dir / "wt-eval"
    self._run_git(self.repo_root, "worktree", "add", "-b", "eval-br", str(wt))
    install_for_jetski.link_agent_files_into_worktree(self.repo_root, wt)

    # Running install_for_jetski inside the linked worktree must replace the
    # worktree's `.agents` symlink with a local dir, leave main_repo's `.agents`
    # and `GEMINI.md` untouched, and not install hooks into main_repo.
    install_for_jetski.install_for_jetski(wt)

    self.assertTrue((wt / ".agents").is_dir())
    self.assertFalse((wt / ".agents").is_symlink())
    self.assertEqual(
        (wt / ".agents" / "rules" / "git-commit.md").resolve(),
        (wt / "agents" / "rules" / "git-commit.md").resolve(),
    )
    self.assertTrue((wt / "GEMINI.md").is_symlink())
    self.assertTrue(main_marker.exists())
    self.assertFalse(
        (self.repo_root / ".agents" / "rules" / "git-commit.md").exists())
    self.assertFalse((self.repo_root / ".agents" / "skills").exists())
    self.assertEqual(
        (self.repo_root / "GEMINI.md").read_text(encoding="utf-8"),
        "@agents/prompts/common.md\n# user rule\n",
    )
    self.assertFalse((self.repo_root / ".git" / "hooks" /
                      install_for_jetski.WORKTREE_HOOK_SCRIPT_NAME).exists())
    self.assertEqual(
        install_for_jetski._get_local_git_config_all(
            self.repo_root,
            f"hook.{install_for_jetski.WORKTREE_HOOK_NAME}.event"), [])


if __name__ == "__main__":
  unittest.main()
