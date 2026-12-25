from __future__ import annotations

import contextlib
import io
import os
import shutil
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock


sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.setup import llvm_runtimes as fetch  # noqa: E402

COMMIT = "c" * 40
OTHER_COMMIT = "d" * 40
HOST = fetch.RuntimeHost(
    asset="Test-Host",
    runtime_dir="testos",
    runtimes={
        "asan": ("libclang_rt.asan_test.dylib", 0o755),
        "ubsan": ("libclang_rt.ubsan_test.dylib", 0o755),
        "fuzzer": ("libclang_rt.fuzzer_test.a", 0o644),
        "tsan": ("libclang_rt.tsan_test.dylib", 0o755),
        "lsan": ("libclang_rt.lsan_test.dylib", 0o755),
        "tysan": ("libclang_rt.tysan_test.dylib", 0o755),
    },
)


def script(text: str) -> bytes:
    return ("#!/bin/sh\n" + text + "\n").encode()


def fake_compiler(base: Path, version: str = "23.1.0-rc3", commit: str = COMMIT,
                  banner: str | None = None, resource_dir: Path | None = None) -> Path:
    directory = base / "llvm-23"
    (directory / "bin").mkdir(parents=True, exist_ok=True)
    res_dir = resource_dir or (directory / "lib" / "clang" / version.split(".")[0])
    banner = banner or f"clang version {version} (https://github.com/llvm/llvm-project {commit})"
    clang = directory / "bin" / "clang"
    clang.write_bytes(script(
        f'if [ "$1" = "--print-resource-dir" ]; then echo "{res_dir}"; '
        f'else echo "{banner}"; fi'))
    clang.chmod(0o755)
    return directory


def fake_archive(releases: Path, version: str = "23.1.0-rc3", commit: str = COMMIT,
                 include: tuple[str, ...] = tuple(HOST.runtimes)) -> Path:
    top = f"LLVM-{version}-Test-Host"
    path = releases / f"llvmorg-{version}" / f"{top}.tar.xz"
    path.parent.mkdir(parents=True, exist_ok=True)
    major = version.split(".")[0]
    with tarfile.open(path, "w:xz") as archive:
        def add_file(name: str, data: bytes, mode: int = 0o755) -> None:
            info = tarfile.TarInfo(f"{top}/{name}")
            info.size = len(data)
            info.mode = mode
            archive.addfile(info, io.BytesIO(data))

        def add_link(name: str, target: str) -> None:
            info = tarfile.TarInfo(f"{top}/{name}")
            info.type = tarfile.SYMTYPE
            info.linkname = target
            archive.addfile(info)

        add_file("bin/clang-23", b"\0junk\0" + commit.encode() + b"\0junk\0")
        add_link("bin/clang", "clang-23")
        for kind in include:
            filename, mode = HOST.runtimes[kind]
            add_file(f"lib/clang/{major}/lib/{HOST.runtime_dir}/{filename}",
                     f"runtime:{kind}".encode(), mode)
    return path


# Taken before any test replaces it with the fake host.
REAL_DETECT_HOST = fetch.detect_host


class FetchLlvmRuntimes(unittest.TestCase):
    def setUp(self):
        self.base = Path(tempfile.mkdtemp()).resolve()
        self.addCleanup(shutil.rmtree, self.base, ignore_errors=True)
        self.releases = self.base / "releases"
        self.url = self.releases.as_uri()
        patcher = mock.patch.object(fetch, "detect_host", return_value=HOST)
        patcher.start()
        self.addCleanup(patcher.stop)

    def run_main(self, directory: Path, *extra: str) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            code = fetch.main(["--clang-dir", str(directory), "--base-url", self.url, *extra])
        return code, out.getvalue()

    def leftovers(self, directory: Path) -> list[str]:
        return [p.name for p in directory.iterdir() if p.name.startswith(".fetch")]

    def test_the_macos_host_names_a_runtime_for_every_sanitizer(self):
        with mock.patch.object(fetch.platform, "system", return_value="Darwin"), \
             mock.patch.object(fetch.platform, "machine", return_value="arm64"):
            names = {kind: name for kind, (name, _) in REAL_DETECT_HOST().runtimes.items()}
        self.assertEqual(set(names), set(fetch.ALL_KINDS))
        for kind in ("tsan", "lsan", "tysan"):
            self.assertEqual(names[kind], f"libclang_rt.{kind}_osx_dynamic.dylib")

    def test_problems_reports_only_requested_missing_kinds(self):
        directory = fake_compiler(self.base)
        compiler = fetch.find_compiler(directory)
        missing_all = fetch.problems(compiler, HOST)
        self.assertEqual(len(missing_all), len(HOST.runtimes))
        missing_san = fetch.problems(compiler, HOST, kinds=("asan", "ubsan"))
        self.assertEqual(len(missing_san), 2)
        self.assertTrue(all("fuzzer" not in line for line in missing_san))

    def test_installs_all_runtimes_and_sets_modes(self):
        directory = fake_compiler(self.base)
        fake_archive(self.releases)
        code, output = self.run_main(directory)
        self.assertEqual(code, 0, output)
        rt_dir = directory / "lib/clang/23/lib/testos"
        self.assertTrue((rt_dir / "libclang_rt.asan_test.dylib").is_file())
        self.assertTrue(os.access(rt_dir / "libclang_rt.asan_test.dylib", os.X_OK))
        self.assertTrue((rt_dir / "libclang_rt.ubsan_test.dylib").is_file())
        self.assertTrue((rt_dir / "libclang_rt.fuzzer_test.a").is_file())
        self.assertEqual(self.leftovers(directory), [])
        self.assertEqual(fetch.problems(fetch.find_compiler(directory), HOST), [])

    def test_only_flag_installs_selected_subset(self):
        directory = fake_compiler(self.base)
        fake_archive(self.releases)
        code, output = self.run_main(directory, "--only", "asan", "--only", "ubsan")
        self.assertEqual(code, 0, output)
        rt_dir = directory / "lib/clang/23/lib/testos"
        self.assertTrue((rt_dir / "libclang_rt.asan_test.dylib").is_file())
        self.assertTrue((rt_dir / "libclang_rt.ubsan_test.dylib").is_file())
        self.assertFalse((rt_dir / "libclang_rt.fuzzer_test.a").exists())
        self.assertEqual(
            fetch.problems(fetch.find_compiler(directory), HOST, kinds=("asan", "ubsan")), [])
        self.assertEqual(
            len(fetch.problems(fetch.find_compiler(directory), HOST, kinds=("fuzzer",))), 1)

    def test_second_run_downloads_nothing(self):
        directory = fake_compiler(self.base)
        fake_archive(self.releases)
        self.assertEqual(self.run_main(directory)[0], 0)
        shutil.rmtree(self.releases)
        code, output = self.run_main(directory)
        self.assertEqual(code, 0, output)
        self.assertIn("Already available", output)

    def test_mismatched_commit_changes_nothing(self):
        directory = fake_compiler(self.base)
        fake_archive(self.releases, commit=OTHER_COMMIT)
        code, output = self.run_main(directory)
        self.assertEqual(code, 1)
        self.assertIn("was not built from commit", output)
        self.assertFalse((directory / "lib").exists())
        self.assertEqual(self.leftovers(directory), [])

    def test_distribution_compiler_without_commit_cannot_fetch(self):
        directory = fake_compiler(self.base, banner="Debian clang version 22.1.0 (++2026-1)")
        code, output = self.run_main(directory)
        self.assertEqual(code, 1)
        self.assertIn("without an upstream release commit", output)

    def test_refuses_to_write_outside_compiler_directory(self):
        outside = self.base / "system-lib"
        outside.mkdir()
        directory = fake_compiler(self.base, resource_dir=outside)
        fake_archive(self.releases)
        code, output = self.run_main(directory)
        self.assertEqual(code, 1)
        self.assertIn("outside", output)
        self.assertEqual(list(outside.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
