#!/usr/bin/env python3
# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
from __future__ import annotations

import os
import os.path
from pathlib import Path
import re
import shlex
import stat
import subprocess

OPT_IN_SKILLS = {
    "cl-priority-prefix": (
        "v8.presubmit-priority-prefix",
        "V8_PRESUBMIT_PRIORITY_PREFIX",
    ),
}

# Shared skills from `agents/shared/skills/` (chromium/agents.git DEPS) to
# symlink into `.agents/skills/`.
#
# Omitted shared skills:
# - `chromium_memory_tools`: Targets Chromium's `tools/memory/` utilities.
# - `git-dependent-branches`: Mandates `git new-branch` before every edit/commit,
#   conflicting with V8's `v8-workflow` worktree isolation.
# - `jj`: Targets Chromium's `tools/jj/` setup and `jj upload` workflow.
# - `json_schema_compiler`: Targets Chrome Extension API IDL/JSON schemas.
# - `skia-autoroll-status`: Queries Skia autorollers in Chromium.
# - `skill-creation`: Duplicates V8's `agents/rules/writing-skills.md` and
#   references Chromium-only `//agents/prompts/eval` `.promptfoo.yaml` tests and
#   the `linux-prompt-evals` trybot.
# - `utr`: Targets Chromium's `tools/utr/` Universal Test Runner.
SHARED_SKILLS = (
    # Drafting and wrapping Chromium/V8 CL descriptions and commit messages.
    "cl-description",
    # Querying public Gerrit CLs, comments, and checks via `gerrit_client.py`.
    "gerrit-cli",
    # Chromium Gerrit CL workflow with `git cl`.
    "git-cl-helper",
    # Inspecting repository files and commits at older Git revisions.
    "time-travel-code-explorer",
)

# Gitignored root agent entries to symlink from the main checkout into linked
# git worktrees. Matches tools/dev/setup_worktree_build.py's relative symlink
# layout so subsequent `gm.py` runs treat these symlinks as no-ops.
WORKTREE_AGENT_ENTRIES = (".agents", "GEMINI.md", "AGENTS.md")

# Optional sentinel file placed inside a linked worktree's gitdir (e.g.
# `.git/worktrees/<name>/v8-skip-agent-links`) by isolated eval harnesses to opt
# out of `sync_existing_worktrees()` without dirtying the working tree.
WORKTREE_SKIP_MARKER = "v8-skip-agent-links"

WORKTREE_HOOK_NAME = "v8-worktree-agents"
WORKTREE_HOOK_SCRIPT_NAME = "v8-worktree-agents-post-checkout"
MIN_CONFIG_HOOK_GIT_VERSION = (2, 54)

# Installed as a standalone script at
# `<main_repo>/.git/hooks/v8-worktree-agents-post-checkout` and registered via
# Git 2.54+ config-based hooks (`hook.v8-worktree-agents.*` in local
# `.git/config`) so any tool that creates a linked git worktree via
# `git worktree add` (including Jetski, subagent branching, and manual CLI
# usage) gets `.agents`, `GEMINI.md`, and `AGENTS.md` symlinked before the
# first agent turn, without running a full gclient sync or modifying any
# existing `.git/hooks/post-checkout` or `core.hooksPath`.
#
# The fast shell guard checks for an all-zero previous HEAD (initial checkout,
# supporting both SHA-1 and SHA-256), branch checkout flag `$3 = 1`, and a
# regular `.git` file (linked worktree), adding zero subprocess overhead to
# normal `git checkout` / `git switch` operations. Python is invoked with `-I`
# (isolated mode) so `cwd` is excluded from `sys.path` and checking out an
# untrusted ref containing top-level `.py` files (e.g. `subprocess.py`) cannot
# execute arbitrary code.
POST_CHECKOUT_HOOK_SCRIPT = f"""#!/bin/sh
# Managed by V8 agents/scripts/install_for_jetski.py.
# Disable with: git config hook.{WORKTREE_HOOK_NAME}.enabled false
case "${{1:-}}" in
  ''|*[!0]*) ;;
  *)
    if [ "${{3:-}}" = "1" ] && [ -f .git ]; then
      _v8_py=$(command -v python3 || command -v python || true)
      if [ -n "$_v8_py" ]; then
        "$_v8_py" -I - <<'PYEOF' || true
import os
from pathlib import Path
import subprocess

wt = Path.cwd().resolve()
res = subprocess.run(
    ["git", "rev-parse", "--git-common-dir"],
    cwd=wt,
    capture_output=True,
    text=True,
    check=False,
)
if res.returncode == 0 and res.stdout.strip():
  common_dir = (wt / res.stdout.strip()).resolve()
  # Only link from a non-bare main checkout (skips submodules and bare repos).
  if common_dir.name == ".git":
    main_repo = common_dir.parent
    if main_repo != wt:
      for name in {WORKTREE_AGENT_ENTRIES!r}:
        target = main_repo / name
        link = wt / name
        if target.exists() and not link.exists():
          try:
            if link.is_symlink():
              link.unlink()
            resolved = target.resolve()
            try:
              link_target = os.path.relpath(resolved, link.parent.resolve())
            except ValueError:
              # Cross-drive paths on Windows cannot be represented relatively.
              link_target = str(resolved)
            os.symlink(link_target, link, target_is_directory=target.is_dir())
          except OSError:
            pass
PYEOF
      fi
    fi
    ;;
esac
"""


def is_skill_enabled(skill_name: str, repo_root: Path) -> bool:
  if skill_name not in OPT_IN_SKILLS:
    return True
  git_cfg_key, env_var = OPT_IN_SKILLS[skill_name]
  env_val = os.environ.get(env_var, "").strip().lower()
  if env_val in ("0", "false"):
    return False
  if env_val in ("1", "true"):
    return True
  res = subprocess.run(
      ["git", "config", "--bool", git_cfg_key],
      cwd=repo_root,
      capture_output=True,
      text=True,
      check=False,
  )
  return res.returncode == 0 and res.stdout.strip().lower() == "true"


def create_symlink(src: Path, dest: Path) -> None:
  try:
    symlink = Path(os.path.relpath(src, dest.parent))
    dest.symlink_to(symlink, target_is_directory=src.is_dir())
    print(f"Symlinked {src.name} to {symlink}")
  except OSError as e:
    print(f"Failed to create symlink for {src.name}: {e}")


def link_agent_files_into_worktree(main_repo: Path,
                                   worktree_dir: Path) -> list[str]:
  """Symlinks missing root agent entries from main_repo into worktree_dir.

  Uses the same relative symlink format as tools/dev/setup_worktree_build.py
  and never overwrites existing files, directories, or valid symlinks.
  """
  main_resolved = main_repo.resolve()
  wt_resolved = worktree_dir.resolve()
  if main_resolved == wt_resolved:
    return []

  linked = []
  for name in WORKTREE_AGENT_ENTRIES:
    target = main_resolved / name
    link = wt_resolved / name
    if not target.exists() or link.exists():
      continue
    try:
      if link.is_symlink():
        # Broken symlink; replace it with a working link to main_repo.
        link.unlink()
      resolved = target.resolve()
      try:
        link_target = os.path.relpath(resolved, link.parent.resolve())
      except ValueError:
        # Cross-drive paths on Windows cannot be represented relatively.
        link_target = str(resolved)
      os.symlink(link_target, link, target_is_directory=target.is_dir())
      linked.append(name)
    except OSError as e:
      print(f"Failed to symlink {name} into worktree {worktree_dir}: {e}")
  return linked


def _is_main_git_repo(repo_root: Path) -> bool:
  """Returns True when repo_root is a main git checkout (not a worktree)."""
  dot_git = repo_root / ".git"
  return dot_git.is_dir() and not dot_git.is_symlink()


def _git_version(repo_root: Path) -> tuple[int, int] | None:
  """Returns the local git `(major, minor)` version, or None if unavailable."""
  try:
    res = subprocess.run(
        ["git", "--version"],
        cwd=repo_root,
        capture_output=True,
        text=True,
        check=False,
    )
  except OSError:
    return None
  if res.returncode != 0:
    return None
  match = re.search(r"(\d+)\.(\d+)", res.stdout)
  if not match:
    return None
  return int(match.group(1)), int(match.group(2))


def _get_local_git_config_all(repo_root: Path, key: str) -> list[str]:
  res = subprocess.run(
      ["git", "config", "--local", "--get-all", key],
      cwd=repo_root,
      capture_output=True,
      text=True,
      check=False,
  )
  if res.returncode != 0:
    return []
  return res.stdout.splitlines()


def install_worktree_post_checkout_hook(repo_root: Path) -> bool:
  """Installs/updates a Git 2.54+ config-based post-checkout hook.

  Registers `hook.v8-worktree-agents.{event,command}` in local `.git/config`
  pointing at a standalone script under `.git/hooks/`, composing cleanly with
  any existing `post-checkout` hook or `core.hooksPath`. Skipped when
  `repo_root` is a linked worktree (e.g. eval sandboxes) or when Git < 2.54.
  """
  if not _is_main_git_repo(repo_root):
    return False

  git_ver = _git_version(repo_root)
  if git_ver is None or git_ver < MIN_CONFIG_HOOK_GIT_VERSION:
    ver_str = f"{git_ver[0]}.{git_ver[1]}" if git_ver is not None else "unknown"
    req_str = (
        f"{MIN_CONFIG_HOOK_GIT_VERSION[0]}.{MIN_CONFIG_HOOK_GIT_VERSION[1]}")
    print(f"Skipping automatic worktree hook installation (requires Git >= "
          f"{req_str} for config-based hooks; found {ver_str}).")
    return False

  hooks_dir = repo_root / ".git" / "hooks"
  hooks_dir.mkdir(parents=True, exist_ok=True)
  hook_script = hooks_dir / WORKTREE_HOOK_SCRIPT_NAME

  if hook_script.is_symlink():
    print(f"Skipping worktree hook installation: {hook_script} is a symlink.")
    return False

  script_existed = hook_script.exists()
  script_changed = True
  if script_existed:
    try:
      script_changed = (
          hook_script.read_text(encoding="utf-8") != POST_CHECKOUT_HOOK_SCRIPT)
    except (OSError, UnicodeDecodeError):
      script_changed = True

  if script_changed:
    hook_script.write_text(
        POST_CHECKOUT_HOOK_SCRIPT, encoding="utf-8", newline="\n")

  mode = hook_script.stat().st_mode
  hook_script.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

  event_key = f"hook.{WORKTREE_HOOK_NAME}.event"
  command_key = f"hook.{WORKTREE_HOOK_NAME}.command"
  expected_command = shlex.quote(hook_script.resolve().as_posix())

  cur_events = _get_local_git_config_all(repo_root, event_key)
  cur_commands = _get_local_git_config_all(repo_root, command_key)
  config_existed = bool(cur_events or cur_commands)
  config_changed = (
      cur_events != ["post-checkout"] or cur_commands != [expected_command])

  if config_changed:
    for key, value in (
        (event_key, "post-checkout"),
        (command_key, expected_command),
    ):
      res = subprocess.run(
          ["git", "config", "--local", "--replace-all", key, value],
          cwd=repo_root,
          capture_output=True,
          text=True,
          check=False,
      )
      if res.returncode != 0:
        print(f"Failed to configure {key}: {res.stderr.strip()}")
        return False

  if not script_existed or not config_existed:
    print(f"Installed worktree hook '{WORKTREE_HOOK_NAME}' in local git config")
  elif script_changed or config_changed:
    print(f"Updated worktree hook '{WORKTREE_HOOK_NAME}' in local git config")
  return True


def _worktree_git_dir(worktree_dir: Path) -> Path | None:
  """Returns the per-worktree gitdir path for a linked git worktree, if any."""
  dot_git = worktree_dir / ".git"
  if not dot_git.is_file():
    return None
  try:
    lines = dot_git.read_text(encoding="utf-8").splitlines()
  except (OSError, UnicodeDecodeError):
    return None
  if not lines:
    return None
  first_line = lines[0].strip()
  if not first_line.startswith("gitdir:"):
    return None
  raw = first_line[len("gitdir:"):].strip()
  if not raw:
    return None
  return (worktree_dir / raw).resolve()


def sync_existing_worktrees(repo_root: Path) -> int:
  """Symlinks missing root agent entries into existing linked git worktrees."""
  if not _is_main_git_repo(repo_root):
    return 0

  res = subprocess.run(
      ["git", "worktree", "list", "--porcelain", "-z"],
      cwd=repo_root,
      capture_output=True,
      text=True,
      check=False,
  )
  if res.returncode != 0:
    return 0

  main_resolved = repo_root.resolve()
  updated_count = 0
  for token in res.stdout.split("\0"):
    if not token.startswith("worktree "):
      continue
    wt_path = Path(token[len("worktree "):])
    if not wt_path.is_dir() or not (wt_path / ".git").is_file():
      continue
    if wt_path.resolve() == main_resolved:
      continue
    wt_git_dir = _worktree_git_dir(wt_path)
    if wt_git_dir is not None and (wt_git_dir / WORKTREE_SKIP_MARKER).exists():
      continue
    linked = link_agent_files_into_worktree(main_resolved, wt_path)
    if linked:
      updated_count += 1
      print(f"Linked {', '.join(linked)} into worktree {wt_path}")
  return updated_count


def install_for_jetski(repo_root: Path) -> None:
  agents_src = repo_root / "agents"
  agents_dest = repo_root / ".agents"

  # 1. Replace any `.agents` symlink (including legacy `.agents -> agents` or a
  # worktree symlink pointing to the main repo's `.agents`) with a local
  # directory so this checkout is configured without mutating another checkout.
  if agents_dest.is_symlink():
    target = agents_dest.readlink()
    print(f"Removing symlink .agents -> {target}")
    agents_dest.unlink()

  # 2. Ensure .agents is a real directory
  agents_dest.mkdir(parents=True, exist_ok=True)

  # Cleanup top-level dead symlinks and legacy subdirectories in .agents/
  for item in agents_dest.iterdir():
    if item.is_symlink() and (not item.exists() or item.name == "shared"):
      print(f"Removing top-level symlink {item}")
      item.unlink()
    elif (item.is_dir() and not item.is_symlink() and
          not (agents_src / item.name).exists()):
      for sub_item in item.iterdir():
        if sub_item.is_symlink() and not sub_item.exists():
          print(f"Removing dead symlink {sub_item}")
          sub_item.unlink()
      if not any(item.iterdir()):
        print(f"Removing empty legacy directory {item}")
        item.rmdir()

  # 3. Process top-level items in agents/
  for item in agents_src.iterdir():
    # Skip hidden files/dirs and shared DEPS directory
    if item.name.startswith(".") or item.name == "shared":
      continue

    dest_item = agents_dest / item.name

    if item.name not in ["skills", "rules", "plugins"]:
      # For other items, symlink directly
      if not dest_item.exists():
        create_symlink(item, dest_item)
      continue

    # Create real directory in .agents/
    if dest_item.is_symlink():
      print(f"Removing top-level symlink {dest_item}")
      dest_item.unlink()
    dest_item.mkdir(parents=True, exist_ok=True)

    # Cleanup dead or removed shared-skill symlinks
    for sub_item in dest_item.iterdir():
      if sub_item.is_symlink():
        is_removed_shared_skill = (
            item.name == "skills" and
            "shared/skills/" in str(sub_item.readlink()) and
            sub_item.name not in SHARED_SKILLS)
        if not sub_item.exists() or is_removed_shared_skill:
          print(f"Removing symlink {sub_item}")
          sub_item.unlink()

    # Symlink individual items inside
    for sub_item in item.iterdir():
      dest_sub = dest_item / sub_item.name
      if item.name == "skills" and not is_skill_enabled(sub_item.name,
                                                        repo_root):
        if dest_sub.is_symlink():
          print(f"Removing disabled opt-in skill symlink {dest_sub}")
          dest_sub.unlink()
        continue
      if not dest_sub.exists():
        create_symlink(sub_item, dest_sub)

    if item.name == "skills":
      for shared_skill_name in SHARED_SKILLS:
        shared_skill = agents_src / "shared" / "skills" / shared_skill_name
        if shared_skill.exists():
          dest_sub = dest_item / shared_skill_name
          if not dest_sub.exists():
            create_symlink(shared_skill, dest_sub)

  modular_rule = "@[Modular Rules](agents/prompts/templates/modular.md)"
  gemini_md_path = repo_root / "GEMINI.md"
  if gemini_md_path.is_symlink():
    if gemini_md_path.exists():
      # Never write through a symlink to another checkout's GEMINI.md.
      print(f"Skipping {gemini_md_path} update since it is a symlink.")
    else:
      gemini_md_path.unlink()
      gemini_md_path.write_text(f"{modular_rule}\n", encoding="utf-8")
      print(f"Replaced broken symlink and created {gemini_md_path}")
  elif not gemini_md_path.exists():
    gemini_md_path.write_text(f"{modular_rule}\n", encoding="utf-8")
    print(f"Created {gemini_md_path}")
  else:
    content = gemini_md_path.read_text(encoding="utf-8")
    updated = False
    if "@agents/prompts/templates/modular.md" in content:
      content = content.replace("@agents/prompts/templates/modular.md",
                                modular_rule)
      updated = True
    if "@agents/prompts/common.md" in content:
      if modular_rule in content:
        content = content.replace("@agents/prompts/common.md\n", "")
        content = content.replace("@agents/prompts/common.md", "")
      else:
        content = content.replace("@agents/prompts/common.md", modular_rule)
        if not content.endswith("\n"):
          content += "\n"
      updated = True

    if updated:
      gemini_md_path.write_text(content, encoding="utf-8")
      print(f"Upgraded legacy rules in {gemini_md_path}")
    else:
      print(f"Skipping {gemini_md_path} creation since it already exists.")

  # 4. In main git checkouts, ensure future and existing linked git worktrees
  # automatically receive symlinks to the root agent configs.
  install_worktree_post_checkout_hook(repo_root)
  sync_existing_worktrees(repo_root)


def main() -> None:
  repo_root = Path(__file__).resolve().parents[2]
  install_for_jetski(repo_root)


if __name__ == "__main__":
  main()
