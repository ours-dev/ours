#!/usr/bin/env python3
"""The layout of tools/ours (.agents/tasks/ours-layout/DESIGN.md): one place
per tool, every program a command, and no file naming a path that is gone."""
from __future__ import annotations

import re
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import ROOT, cli, command  # noqa: E402
from ours.build import configure  # noqa: E402

PACKAGE = ROOT / "tools/ours"
# Loaded by path by a debugger or an MCP client, not started through ./ours.
LOADED_BY_PATH = {"emu.lldb_mcp", "emu.lldb_ours"}
# A main() another command calls, in its own process.
CALLED = {"setup.prebuilt", "setup.llvm_coverage", "setup.llvm_runtimes", "emu.device"}

# Scripts whose names are gone: naming one at all is stale.
RENAMED = """boot_check kshell_run kshell_run_icount qemu_boot qemu_debug qemu_device
vmware_boot emu_instances boot_logdir format_cpp format_gn formatting lint_docs
lint_eyesight_comments verify_production_comments clean_external_comment_refs
fetch_prebuilt fetch_ccache fetch_llvm_coverage fetch_llvm_runtimes install_hooks
new_worktree make_gpt_disk make_vg_disk cov_host cov_kernel bench_ab perf_stats
fuzz_host named_tests host_tests gen_api_docs gen_debug_menu activate""".split()
OLD_PATH = re.compile(
    r"(?<![\w-])(?:scripts/[\w]+\.(?:py|txt)|tools/(?:set|ours)\.py"
    r"|(?:" + "|".join(RENAMED) + r")\.py\b|(?:boot_check|kshell_run)\b)")
# Records of what was, and trees that are not ours.
RECORDS = (".agents/tasks/", "docs/changes/", "docs/repairs/", "docs/design/", "docs/perf/",
           ".agents/skills/skill-creator/", "vendor/", "tools/ours/tests/test_layout.py")


def tracked() -> list[str]:
    listed = subprocess.run(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
                            cwd=ROOT, capture_output=True, text=True, check=True).stdout
    return [path for path in listed.split("\0") if path and (ROOT / path).is_file()]


def programs() -> set[str]:
    """The modules of the package that are programs: those with a main()."""
    return {".".join(path.relative_to(PACKAGE).with_suffix("").parts)
            for path in PACKAGE.rglob("*.py")
            if "tests" not in path.parts and re.search(r"^def main\(", path.read_text(), re.M)}


class Layout(unittest.TestCase):
    def test_the_old_places_are_empty(self):
        old = [p for p in tracked() if p.startswith(("scripts/", ".agents/skills/verify/scripts/"))
               or p in ("tools/ours.py", "tools/set.py", "tools/gen_debug_menu.py")]
        self.assertEqual(old, [])

    def test_every_program_is_a_command(self):
        commands = {module for module, _ in cli.FORWARDS.values()} | set(cli.BUILTIN)
        self.assertEqual(programs() - commands - LOADED_BY_PATH - CALLED - {"cli"}, set())
        self.assertEqual(commands - programs(), set())

    def test_configure_refreshes_the_debug_menu_through_ours(self):
        # Run by its path, the module cannot import the package it is in.
        with mock.patch.object(configure.subprocess, "run") as run:
            configure._refresh_debug_menu()
        self.assertEqual(run.call_args.args[0], command("build", "ide", "--quiet"))
        self.assertEqual(subprocess.run(command("build", "ide", "--check"), capture_output=True).returncode, 0)

    def test_build_scripts_are_named_with_underscores(self):
        self.assertEqual([path for path in tracked()
                          if path.startswith("build/") and path.endswith(".py") and "-" in Path(path).name], [])

    def test_no_module_is_started_by_its_path(self):
        # `./ours` is the one way in, so that where a tool lives can change.
        run = re.compile(r"python3 (?:\./)?tools/ours/")
        found = [f"{path}: {match.group(0)}" for path in tracked() if not path.startswith(RECORDS)
                 for match in run.finditer((ROOT / path).read_text(errors="ignore"))]
        self.assertEqual(found, [])

    def test_no_file_names_a_path_that_is_gone(self):
        stale = []
        for path in tracked():
            if path.startswith(RECORDS):
                continue
            text = (ROOT / path).read_text(errors="ignore")
            for number, line in enumerate(text.splitlines(), 1):
                if match := OLD_PATH.search(line):
                    stale.append(f"{path}:{number}: {match.group(0)}")
        self.assertEqual(stale, [])


if __name__ == "__main__":
    unittest.main()
