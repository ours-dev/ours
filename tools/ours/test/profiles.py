"""The profiles of build/profiles.json: what to build, the machine to boot it
on and what to run there.

//build/verify/BUILD.gn reads the same file and makes a step of each profile
that boots, so a change to the file's shape is a change to both.

`slow_ktests` are the kernel tests that take over a second. `./ours commit`
leaves them out unless a changed file defines their suite; every other run has
them."""

from __future__ import annotations

from ours import command
import dataclasses
import json
import re
import subprocess
from pathlib import Path

FILE = "build/profiles.json"
# What a profile may say of the machine; each is the `./ours qemu`
# variable of the same name in capitals. A disk is a file of one invocation, so
# `./ours test` takes it and a profile does not.
MACHINE = ("smp", "mem", "numa", "memless", "slit")
BOOT_RUNS = ("dbg", "rel")
SANITIZER_RUNS = ("host-asan", "host-tsan", "host-lsan", "host-tysan")
RUNS = ("host", *SANITIZER_RUNS, *BOOT_RUNS, "ktest")
# The build argument a machine with memory nodes needs to see them.
NUMA_ARG = "mm_numa=true"


class ProfileError(Exception):
    pass


@dataclasses.dataclass(frozen=True)
class Profile:
    name: str
    run: tuple[str, ...]
    why: str = ""
    machine: dict[str, int] = dataclasses.field(default_factory=dict)
    gn_args: tuple[str, ...] = ()

    @property
    def boots(self) -> tuple[str, ...]:
        return tuple(entry for entry in self.run if entry in BOOT_RUNS)

    @property
    def sanitizers(self) -> tuple[str, ...]:
        return tuple(entry for entry in self.run if entry in SANITIZER_RUNS)


@dataclasses.dataclass(frozen=True)
class Profiles:
    profiles: dict[str, Profile]  # in the file's order
    sets: dict[str, tuple[str, ...]]
    slow_ktests: tuple[str, ...] = ()

    def get(self, name: str) -> Profile:
        if name not in self.profiles:
            raise ProfileError(f"no profile {name!r}; there are: {', '.join(self.profiles)}"
                               + (f"; sets: {', '.join(self.sets)}" if self.sets else ""))
        return self.profiles[name]

    def build_dir(self, base: Path, gn_args: tuple[str, ...]) -> Path:
        """Where a kernel built with |gn_args| goes: |base| itself with none,
        else a directory inside it that every profile building alike shares."""
        if not gn_args:
            return base
        named = next((p.name for p in self.profiles.values() if p.gn_args == gn_args), None)
        return base / f"verify-{named or re.sub(r'[^A-Za-z0-9]+', '-', ' '.join(gn_args)).strip('-')}"


def read_profile(entry: dict) -> Profile:
    name = entry.get("name", "?")
    if unknown := sorted(set(entry) - {"name", "why", "gn_args", "run", *MACHINE}):
        raise ProfileError(f"profile {name}: unknown key {', '.join(unknown)}")
    run = tuple(entry.get("run", ()))
    if not run:
        raise ProfileError(f"profile {name} runs nothing")
    if unknown := [r for r in run if r not in RUNS]:
        raise ProfileError(f"profile {name}: unknown run {', '.join(unknown)}")
    profile = Profile(name, run, entry.get("why", ""),
                      {key: entry[key] for key in MACHINE if key in entry},
                      tuple(entry.get("gn_args", ())))
    if "ktest" in run and "dbg" not in run:
        raise ProfileError(f"profile {name}: the kernel's tests run in the dbg image, "
                           "so it must boot dbg")
    if profile.sanitizers and len(profile.sanitizers) != len(run):
        raise ProfileError(f"profile {name}: {', '.join(profile.sanitizers)} are built and run "
                           "by ninja, so a profile with one has nothing else")
    return profile


def load(root: Path) -> Profiles:
    declared = json.loads((root / FILE).read_text())
    found: dict[str, Profile] = {}
    for entry in declared["profiles"]:
        profile = read_profile(entry)
        if profile.name in found:
            raise ProfileError(f"profile {profile.name} is declared twice")
        found[profile.name] = profile
    booting = [p.name for p in found.values() if p.boots]
    sets: dict[str, tuple[str, ...]] = {}
    for entry in declared["sets"]:
        name, members = entry["name"], tuple(entry["profiles"])
        if name in found or name in sets:
            raise ProfileError(f"the name {name} is used twice")
        if unknown := [member for member in members if member not in found]:
            raise ProfileError(f"set {name}: no profile {', '.join(unknown)}")
        # GN makes each boot wait for the one before it in the file.
        booted = [member for member in members if member in booting]
        if sorted(booted, key=booting.index) != booting[:len(booted)]:
            raise ProfileError(f"set {name}: its boots must be the first {len(booted)} that boot "
                               f"in {FILE}: {', '.join(booting[:len(booted)])}")
        sets[name] = members
    return Profiles(found, sets, tuple(declared.get("slow_ktests", ())))


def configure(root: Path, out: Path, product: str, gn_args: tuple[str, ...]) -> bool:
    """Makes |out| a build directory of |product|. One with |gn_args| is a
    profile's own, and is configured again when they change; one without is
    the caller's, and is left alone once it exists."""
    wanted = json.dumps([product, list(gn_args)])
    marker = out / "verify_args.json"
    if (out / "build.ninja").is_file() \
            and (not gn_args or (marker.is_file() and marker.read_text() == wanted)):
        return True
    print(f"configure  running ./ours configure {product} --out {out}", flush=True)
    setting = command("configure", product, "--out", out, root=root)
    for arg in gn_args:
        setting += ["--args", arg]
    done = subprocess.run(setting, cwd=root, capture_output=True, text=True)
    if done.returncode != 0:
        print(done.stdout[-2000:] + done.stderr[-2000:])
        print("configure  FAILED")
        return False
    if gn_args:
        marker.write_text(wanted)
    return True
