#!/usr/bin/env python3
"""The comment checkers, one program.

    ./ours check eyesight PATH... | --all | --changed [--staged] | --production
        flags, or with --fix removes, short comments that restate the code
        and go stale: one-line labels on the next statement, stub
        placeholders, blocks that hold only a comment. --discouragement
        reports deferral-tone phrases instead; --audit lists candidates and
        exits 0; --no-heuristic matches only the listed patterns.
    ./ours check external-refs PATH... | --production
        reports single-line comments that name an external OS or test
        framework. Edits nothing.
    ./ours check comments
        both of the above over every non-test C++ file under kernel/ and
        system/.

--all walks kernel/, system/, benches/, build/, tools/ (not vendor/).
--changed takes the paths git diff names since HEAD under those trees. Each
exits 1 when it reports something it did not fix.
"""

from __future__ import annotations

from ours import ROOT
import argparse
import re
import subprocess
import sys
from pathlib import Path


SCAN_ROOTS = ("kernel", "system", "benches", "build", "tools")
PRODUCTION_ROOTS = ("kernel", "system")
SKIP_PATH_PARTS = (
    "vendor",
    "prebuilt",
    "out",
    "node_modules",
)
SKIP_FILES: set[str] = set()

CPP_SUFFIXES = {".cpp", ".hpp", ".h", ".cc", ".cxx", ".c"}

EYESIGHT_LINE = re.compile(
    r"""^\s*//(?![/!])\s*(?:
        Adjust\ the\ |
        Check\ the\ \|
        Trigger\ the\ |
        If\ we\ reach\ at\ here\b |
        Clear\ the\ signal\ suspending\.?\s*$ |
        To\ insert\s*$ |
        Grabs\ this\ scheduler'?s?\ runqueue\ lock\.?\s*$ |
        Before\ to\ switch\ context |
        No\ any\ thread\ active |
        Mark\ this\ thread\ suspend\ so |
        Dequeue\ from\ the\ scheduler\ which |
        onto\ the\ selected\ scheudler |
        Compensates\ the\ \|
        Received\ a\ inactive\ thread |
        Note\ it\ has\ completely |
        Initialize\ PIC\s*$ |
        Build\ the\ map\ between\ CpuNum\ and\ APIC |
        Initialize\ the\ nodemask |
        Set\ system\ call\ entry |
        Set\ stack\ pointer\ which |
        Create\ a\ shadow\ of\ CR4 |
        ICW2:\ Slave\ PIC |
        ICW3:\ tell\ Slave |
        Check\ if\ \|thread\|\ is\ able\ to\ preempt |
        Mark\ this\ thread\ preemptible |
        Disable\ the\ TSC\ deadline\ timer |
        Enable\ X\[2\]-APIC |
        Save\ ID\ of\ this\ local\ APIC |
        Disable\ global\ paging |
        Reload\ CR3\ and\ flush\ all\ TLB |
        Enable\ global\ paging |
        Let\ the\ main\ thread\ become\ an\ idle\ thread |
        Physical\ time\.\s*$ |
        Let\ the\ 2nd\ page\ store\ data |
        Disable\ the\ TSC\ deadline |
        Give\ current\ CPU\ a\ chance\ to\ reschedule |
        Do\ nothing\ to\ a\ dead\ thread |
        Prevent\ error\ operation |
        Avoid\ confliction |
        Inplacement\ new\ to\ re-construct |
        For\ debug\s*$ |
        Unmap\ low\ address |
        Then\ need\ we\ create\ MMIO\ for\ per\ IoApic |
        By\ default\ to\ let\ timer\ work\ on\ periodic\ mode |
        The\ owner\ stays\.?\s*$ |
        A\ new\ owner\.?\s*$ |
        No\ owner:\ the\ old\ one |
        On\ to\ the\ owner,\ if\ there\ is\ one |
        Acquires\ \|thread\|'s\ lock\ before |
        recompute\ it's\ effective\ profile |
        A\ Kill\ exits\ the\ thread\ here |
        Held\ again\ on\ the\ way\ back\ from\ the\ park\.?\s*$ |
        Operate\ an\ illegal\ VMA |
        Traverse\ up\.?\s*$ |
        Retry\ fast\ path\ after\ waking\ up |
        onto\ runqueue\ again\.?\s*$ |
        Enrollment\ into\ the\ global\ list |
        Nothing\ fails\ from\ here |
        Now\ we\ do\ not\ support\ to\ allocate\ frames\ from\ kmalloc |
        The\ first\ device\ this\ CPU\ ever\ gets |
        The\ leaver\ may\ have\ been\ the\ earliest |
        It\ fired,\ so\ nothing\ is\ armed\ any\ more |
        send\ ICW[234]\s*$ |
        Enable\ system\ call\.\ It\ is\ required\ by\ Intel |
        Copy\ existing\ items |
        The\ arguments\.?\s*$ |
        The\ handle\.?\s*$ |
        The\ operation\.?\s*$ |
        The\ range\.?\s*$ |
        The\ protection\.?\s*$ |
        The\ rights\.?\s*$ |
        The\ detach\.?\s*$ |
        The\ header\.?\s*$ |
        The\ options\ and\ the\ arguments\.?\s*$ |
        On\ BSP,\ we\ need\ to\ calibrate |
        When\ this\ device\ is\ sleeping,\ wake\ it\ up\ now\.?\s*$ |
        Force\ to\ enable\ 32-bit\ timer\.?\s*$ |
        Reject\ duplicate\ names\.?\s*$ |
        Padding\ only\ at\ the\ end\ of\ the\ last\ group\.?\s*$ |
        High\ half\ address\ space\.?\s*$ |
        Reject\ nested\ or\ overlapping\ patches\.?\s*$ |
        The\ dynamic\ CPU-Local\ allocator\ for\ BP\ will\ be\ installed\.?\s*$ |
        Make\ Thread\::Current\ work\.?\s*$ |
        Brings\ the\ page\ allocator\ up\ on\ its\ way\ through |
        The\ 2nd\ stage\ has\ finished\.\ Bring\ up\ userboot\.?\s*$ |
        Attempt\ to\ kill\ a\ thread\ in\ dead\ state |
        Invoke\ it\ before\ to\ handle |
        Adjust\ the\ vlag\.?\s*$ |
        Compensates\ the\ \|
        Note\ it\ has\ completely\ consumed |
        Check\ the\ \|ctx\|\ is\ a\ delayed |
        Received\ a\ inactive\ thread |
        Commit\ those\ uncovered\ units\ in\ for\ loop\ above\.?\s*$ |
        ThreadDispatcher::on_(suspend|resume)\(\)\ answers\ only\ Ok\.?\s*$ |
        suspend_or_kill\(\)\ answers\ only\ Ok\.?\s*$ |
        The\ handles\ named\.?\s*$ |
        The\ handle\ moved\.?\s*$ |
        The\ mapping\ holds\ the\ VMO\.?\s*$ |
        The\ handle,\ and\ the\ entry\.?\s*$ |
        The\ size\ is\ where\ vmo_read\ stops\.?\s*$ |
        The\ handle\ first,\ whatever\ the\ (operation|size) |
        The\ hand-over\.?\s*$ |
        What\ a\ test\ sets\.?\s*$ |
        What\ a\ test\ reads\ back\.?\s*$ |
        The\ last\ thing\ this\ thread\ does\ with |
        Nothing\ moved\.?\s*$ |
        The\ threads\ of\ the\ concurrent\ test\.?\s*$ |
        What\ take_pages\(\)\ refuses\.?\s*$ |
        The\ table\ full:\s* |
        The\ sleeper,\ asleep\ on\ the\ target\.?\s*$ |
        The\ next\ page\ is\ fine\.?\s*$ |
        The\ padding\ is\ zero\.?\s*$ |
        The\ last\ path\ without\ its\ NUL\.?\s*$ |
        The\ connection\ went\ away\.?\s*$ |
        The\ same\ method\ declared\ twice\.?\s*$ |
        The\ bounds,\ each\ by\ one\ over\.?\s*$ |
        What\ the\ system\ calls\ copy\ today\.?\s*$ |
        GetInfo's\ answer\.?\s*$ |
        Past\ the\ LV's\ end:\s*refused\.?\s*$ |
        Past\ the\ end,\ and\ an\ empty\ count\.?\s*$ |
        A\ wrong\ size\.?\s*$ |
        An\ entry\.?\s*$ |
        Last\ touch\ of\ \|[^|]+\|(\s*by\ this\ thread)?\.\s*$ |
        Last\ touch\ of\ \|[^|]+\|,\s*by\ this\ thread\.\s*$ |
        No\ FADT\.?\s*$ |
        A\ FADT\ that\ points\ nowhere\.?\s*$ |
        One\ reader,\ page\ 0\.?\s*$ |
        And\ one\ to\ detach\.?\s*$ |
        A\ misaligned\ argument\ is\ refused\.?\s*$ |
        A\ hidden\ node\.?\s*$ |
        A\ clone\ of\ a\ clone\.?\s*$ |
        Looking\ is\ not\ using\.?\s*$ |
        Back\ to\ its\ own,\ whatever\ happened\.?\s*$ |
        An\ action\ with\ no\ cancel\ hook\.?\s*$ |
        And\ the\ successor\ is\ served\ normally\.?\s*$ |
        Exactly\ filling\ the\ payload\ is\ fine\.?\s*$ |
        A\ larger\ alignment\ rounds\ further\.?\s*$ |
        Guards\ over\ declared\ locks\.?\s*$ |
        Ordered\ and\ multiple\ guards\.?\s*$ |
        A\ one-way\ request\ with\ a\ txid\.?\s*$ |
        No\ status\ at\ all\.?\s*$ |
        Two\ notifications,\ two\ completions\ taken\.?\s*$ |
        Only\ the\ launcher's\ own\.?\s*$ |
        As\ a\ namespace\ entry\.?\s*$ |
        All\ 62\ in\ one\ message\.?\s*$ |
        An\ ordinal\ Launcher\ does\ not\ have\.?\s*$ |
        Shorter\ than\ a\ header\.?\s*$ |
        No\ bridge\ to\ an\ unprovisioned\ bus\.?\s*$ |
        Refused,\ so\ still\ the\ caller's\.?\s*$ |
        Releasing\ it\ again\ changes\ nothing\.?\s*$ |
        Both\ stay\ for\ the\ next\ request\.?\s*$ |
        complete\(\)\ writes\ the\ reply\ itself\.?\s*$ |
        Another\ node\ is\ another\ value\.?\s*$ |
        Growing\ keeps\ what\ is\ there\.?\s*$ |
        Erased:\ unlinked\ again,\ the\ others\ stay\.?\s*$ |
        Cut\ inside\ the\ fixed\ part\.?\s*$ |
        No\ handles\.?\s*$ |
        One-way:\ no\ txid\.?\s*$ |
        Bytes\ after\ the\ last\ NUL\.?\s*$ |
        Cut\ before\ the\ paths\.?\s*$ |
        Two\ handles,\ both\ present\ and\ valid\.?\s*$ |
        Another\ method's\ ordinal\.?\s*$ |
        Another\ request's\ reply\.?\s*$ |
        A\ failure\ that\ carries\ a\ process\.?\s*$ |
        A\ handle\.?\s*$ |
        Open\ is\ one-way:\ no\ txid\.?\s*$ |
        No\ handle,\ no\ publish\.?\s*$ |
        An\ empty\ field\ names\ nothing\.?\s*$ |
        Zero\ elements\ need\ no\ buffer\.?\s*$ |
        Early\ stop\ in\ for_each_in_range\.?\s*$ |
        take_all_from\ \+\ drain\.?\s*$ |
        A\ failure\ that\ carries\ data\ anyway\.?\s*$ |
        A\ txid\ nobody\ may\ use\.?\s*$ |
        Both\ ride\ the\ bare\ status\ form\.?\s*$ |
        Reported,\ and\ fatal\.?\s*$ |
        A\ refused\ add\ takes\ nothing\.?\s*$ |
        One\ segment\ after\ it,\ and\ several\.?\s*$ |
        From\ a\ directory\ further\ down\.?\s*$ |
        A\ protocol\ that\ is\ neither\.?\s*$ |
        Flags\ the\ kind\ does\ not\ take\.?\s*$ |
        A\ directory\ that\ cannot\ enumerate\.?\s*$ |
        Every\ slot\ but\ one\ is\ taken\.?\s*$ |
        Four\ connections\ to\ the\ handler's\ objects\.?\s*$ |
        Node\.Close:\ answered,\ then\ released\.?\s*$ |
        It\ hands\ out\ its\ VMO\ still\.?\s*$ |
        It\ opens\ again,\ and\ reads\ again\.?\s*$ |
        Adding\ is\ not\ calling\.?\s*$ |
        A\ request\ carries\ no\ handle\.?\s*$ |
        A\ body\ next\ to\ a\ failure\.?\s*$ |
        A\ reply\ to\ another\ request\.?\s*$ |
        A\ body\ next\ to\ a\ failure,\ each\ field\.?\s*$ |
        Its\ packet\ queued,\ not\ yet\ taken\.?\s*$ |
        Read\ for\ the\ trap\ alone\.?\s*$ |
        Lacks\ bump\ and\ peek\.?\s*$ |
        Only\ callables\ matching\ the\ signature\ construct\.?\s*$ |
        Compile-time\ safe\ upcast\ helper\.?\s*$ |
        Every\ PV\ needs\ its\ own\ uuid\.?\s*$ |
        Remote\ zones\ nearest\ node\ first\.?\s*$ |
        One\ NOP\ instruction\ inside\ the\ record\.?\s*$ |
        Windowed\ MappingEnumerator\ \+\ early\ break\.?\s*$ |
        Both\ owned:\ nothing\ to\ claim\.?\s*$ |
        No\ answer:\ just\ the\ peer's\ death\.?\s*$ |
        No\ answer:\ the\ connection\ just\ dies\.?\s*$ |
        [0-9]+\.\ Connecting\ needs\ CONNECT\.?\s*$ |
        [0-9]+\.\ The\ walk\ to\ the\ node\.?\s*$ |
        [0-9]+\.\ The\ path's\ syntax\.?\s*$ |
        And\ an\ Open\ the\ checks\ pass\ does\.?\s*$
    )""",
    re.VERBOSE,
)

EYESIGHT_DOC = re.compile(r"^\s*///\s*CRTP\ base\ class\.\s*$")

GN_FRAGMENT = frozenset({"one", "node:", "override."})

MEANING = re.compile(
    r"used to|because|must|would |otherwise|\|thread\||TA_|assert|FIXME|TODO|"
    r"lock order|race|invariant|waker|waiter|discipline|PI lock|run queue|"
    r"see |docs/|Scheduler::|Thread::|OwnedWait|docs/repairs|--|`|"
    r"\[[\[=]|\d+\.",
    re.IGNORECASE,
)

IMPERATIVE = re.compile(
    r"^(?:Disable|Enable|Reload|Save|Unmap|Prevent|Avoid|Initialize|Shutdown|"
    r"Before enable|After the state|Give current|Let the main|Let the 2nd|Set system|"
    r"Create a shadow|Build the map|Physical time\.?\s*$|Disable global|"
    r"Enable global|Reload CR3|Disable the TSC|Enable X|Save ID of)",
    re.IGNORECASE,
)

TEST_PATH = re.compile(r"(^|/)(tests?|test)/|_test\.(cpp|hpp)$|/test/")

# Subjective deferral in production comments steers readers away from open work.
DISCOURAGEMENT_PHRASE = re.compile(
    r"""(?ix)
    not\ worth |
    deliberately\ absent |
    nothing\ acts\ on |
    left\ unreconciled |
    for\ no\ one'?s\ benefit |
    no\ answer\ yet |
    no\ answer\ of\ its\ own |
    worse\ than\ nothing |
    low\ benefit |
    (?:won'?t|don'?t)\ bother |
    \bfor\ now\b
    """,
)


EXTERNAL = re.compile(r"\bZircon\b|\bFuchsia\b|zircon/|fuchsia-boot|\bGoogleTest\b", re.IGNORECASE)


def repo_relative(path: Path) -> str:
    try:
        return path.relative_to(ROOT).as_posix()
    except ValueError:
        return path.as_posix()


def under_scan(path: Path) -> bool:
    rel = repo_relative(path)
    if rel in SKIP_FILES:
        return False
    if any(part in SKIP_PATH_PARTS for part in path.parts):
        return False
    return any(rel == root or rel.startswith(f"{root}/") for root in SCAN_ROOTS)


def is_production_cpp(path: Path) -> bool:
    rel = repo_relative(path)
    if path.suffix not in CPP_SUFFIXES:
        return False
    if TEST_PATH.search(rel):
        return False
    if not any(rel == root or rel.startswith(f"{root}/") for root in PRODUCTION_ROOTS):
        return False
    if any(part in SKIP_PATH_PARTS for part in path.parts):
        return False
    return True


def iter_sources(paths: list[Path], *, all_roots: bool, production: bool) -> list[Path]:
    if all_roots or production:
        roots = PRODUCTION_ROOTS if production else SCAN_ROOTS
        out: list[Path] = []
        for root_name in roots:
            root = ROOT / root_name
            if not root.is_dir():
                continue
            for path in root.rglob("*"):
                if not path.is_file():
                    continue
                if production:
                    if is_production_cpp(path):
                        out.append(path)
                    continue
                if path.suffix in CPP_SUFFIXES or path.name.endswith(".gn"):
                    if under_scan(path):
                        out.append(path)
        return sorted(out)
    return sorted(p for p in paths if p.is_file() and under_scan(p))


def changed_files(*, staged: bool) -> list[Path]:
    args = ["git", "diff", "--name-only"]
    if staged:
        args.append("--cached")
    else:
        args.append("HEAD")
    proc = subprocess.run(args, cwd=ROOT, capture_output=True, text=True, check=False)
    if not staged:
        proc2 = subprocess.run(
            ["git", "diff", "--name-only", "--cached", "HEAD"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        names = {line.strip() for line in proc.stdout.splitlines() if line.strip()}
        names |= {line.strip() for line in proc2.stdout.splitlines() if line.strip()}
    else:
        names = {line.strip() for line in proc.stdout.splitlines() if line.strip()}
    return [ROOT / n for n in names if (ROOT / n).is_file()]


def migrate_thread_body(lines: list[str]) -> str:
    i = 0
    while i < len(lines):
        if lines[i].strip().startswith("auto Scheduler::migrate_thread"):
            break
        i += 1
    else:
        return ""
    while i < len(lines) and "{" not in lines[i]:
        i += 1
    if i >= len(lines):
        return ""
    depth = 0
    chunks: list[str] = []
    while i < len(lines):
        depth += lines[i].count("{") - lines[i].count("}")
        chunks.append(lines[i])
        if depth == 0:
            break
        i += 1
    return "".join(chunks)


def next_code_line(lines: list[str], idx: int) -> str | None:
    for j in range(idx + 1, len(lines)):
        stripped = lines[j].strip()
        if not stripped:
            continue
        if stripped.startswith("//") or stripped.startswith("/*") or stripped.startswith("*"):
            return None
        if stripped.startswith("#"):
            continue
        return stripped
    return None


def prev_is_comment_continuation(lines: list[str], idx: int) -> bool:
    if idx == 0:
        return False
    prev = lines[idx - 1].strip()
    if not prev.startswith("//"):
        return False
    return not re.search(r"[.:;—\-]\s*$", prev)


def heuristic_eyesight_line(lines: list[str], idx: int) -> bool:
    line = lines[idx]
    match = re.match(r"^\s*//([^/!].*)$", line)
    if not match:
        return False
    text = match.group(1).strip()
    if len(text) < 5 or len(text) > 52:
        return False
    if MEANING.search(text):
        return False
    if prev_is_comment_continuation(lines, idx):
        return False
    nxt = next_code_line(lines, idx)
    if not nxt:
        return False
    if not IMPERATIVE.match(text):
        return False
    words = [w.lower() for w in re.findall(r"[A-Za-z]{4,}", text)]
    nxt_lower = nxt.lower()
    return any(word in nxt_lower for word in words)


def rewrite_migrate_thread(lines: list[str]) -> tuple[list[str], list[str]]:
    body = migrate_thread_body(lines)
    if not body or "is_state_ready()" not in body:
        return lines, []
    reports: list[str] = []
    out: list[str] = []
    i = 0
    while i < len(lines):
        if lines[i].strip().startswith("auto Scheduler::migrate_thread"):
            while i < len(lines):
                out.append(lines[i])
                if "{" in lines[i]:
                    i += 1
                    break
                i += 1
            out.append("    (void)thread;\n")
            depth = 1
            while i < len(lines) and depth > 0:
                depth += lines[i].count("{") - lines[i].count("}")
                i += 1
            out.append("}\n")
            reports.append("migrate_thread: replaced stub comment branches")
            continue
        out.append(lines[i])
        i += 1
    return out, reports


def process_cpp(path: Path, fix: bool, *, heuristic: bool) -> list[str]:
    rel = repo_relative(path)
    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
    reports: list[str] = []
    to_drop: set[int] = set()
    use_heuristic = heuristic and not TEST_PATH.search(rel)

    for idx, line in enumerate(lines):
        if EYESIGHT_LINE.match(line) or EYESIGHT_DOC.match(line):
            reports.append(f"{rel}:{idx + 1}: eyesight line")
            to_drop.add(idx)
        elif use_heuristic and heuristic_eyesight_line(lines, idx):
            reports.append(f"{rel}:{idx + 1}: heuristic eyesight")
            to_drop.add(idx)

    for idx, line in enumerate(lines):
        if re.match(
            r"^\s*if\s*\(rqs\.m_transient_state\s*==\s*TransientState::Migrating\)\s*\{\s*$",
            line,
        ):
            if idx + 1 < len(lines) and re.match(r"^\s*\}\s*$", lines[idx + 1]):
                reports.append(f"{rel}:{idx + 1}: empty if block")
                to_drop.add(idx)
                to_drop.add(idx + 1)

    new_lines = [line for idx, line in enumerate(lines) if idx not in to_drop]

    if rel == "kernel/kernel/task/scheduler.cpp" and any(
        "Scheduler::migrate_thread" in line for line in new_lines
    ):
        migrated, extra = rewrite_migrate_thread(new_lines)
        if extra:
            for msg in extra:
                reports.append(f"{rel}: {msg}")
            new_lines = migrated

    if fix and (to_drop or new_lines != lines):
        path.write_text("".join(new_lines), encoding="utf-8")
    return reports


def process_gn(path: Path, fix: bool) -> list[str]:
    rel = repo_relative(path)
    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
    reports: list[str] = []
    to_drop: set[int] = set()
    for idx, line in enumerate(lines):
        stripped = line.strip()
        if not stripped.startswith("#") or stripped.startswith("#!"):
            continue
        body = stripped[1:].strip()
        if len(body) < 12 and body in GN_FRAGMENT:
            reports.append(f"{rel}:{idx + 1}: fragment gn comment")
            to_drop.add(idx)
    if fix and to_drop:
        path.write_text(
            "".join(line for idx, line in enumerate(lines) if idx not in to_drop),
            encoding="utf-8",
        )
    return reports


def audit_cpp(path: Path) -> list[str]:
    """Report probable eyesight not matched by EYESIGHT_LINE (informational)."""
    if TEST_PATH.search(repo_relative(path)):
        return []
    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
    reports: list[str] = []
    rel = repo_relative(path)
    for idx in range(len(lines)):
        if EYESIGHT_LINE.match(lines[idx]) or EYESIGHT_DOC.match(lines[idx]):
            continue
        if not heuristic_eyesight_line(lines, idx):
            continue
        text = re.match(r"^\s*//([^/!].*)$", lines[idx])
        if text:
            reports.append(f"{rel}:{idx + 1}: audit: {text.group(1).strip()[:60]}")
    return reports


def cpp_comment_text(line: str) -> str | None:
    if line.lstrip().startswith("/*") or line.lstrip().startswith("*"):
        return None
    match = re.match(r"^\s*(?://|///)(?![/!])(.*)$", line)
    return match.group(1) if match else None


def audit_discouragement_cpp(path: Path) -> list[str]:
    """Flag deferral-tone phrases in non-test C/C++ comments."""
    rel = repo_relative(path)
    if TEST_PATH.search(rel):
        return []
    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
    reports: list[str] = []
    for idx, line in enumerate(lines):
        body = cpp_comment_text(line)
        if body and DISCOURAGEMENT_PHRASE.search(body):
            reports.append(f"{rel}:{idx + 1}: discouragement: {body.strip()[:72]}")
    return reports


def eyesight(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("paths", nargs="*", type=Path)
    parser.add_argument("--all", action="store_true")
    parser.add_argument("--changed", action="store_true")
    parser.add_argument(
        "--staged",
        action="store_true",
        help="with --changed, only paths staged for commit (for pre-commit)",
    )
    parser.add_argument("--fix", action="store_true")
    parser.add_argument(
        "--no-heuristic",
        action="store_true",
        help="only match explicit EYESIGHT_LINE patterns (default: heuristic on too)",
    )
    parser.add_argument(
        "--audit",
        action="store_true",
        help="print heuristic candidates not already in EYESIGHT_LINE; exit 0",
    )
    parser.add_argument(
        "--discouragement",
        action="store_true",
        help="non-test C/C++ only: subjective deferral phrases in comments; exit 1",
    )
    parser.add_argument(
        "--production",
        action="store_true",
        help="kernel/ and system/ non-test C/C++ only (full production tree)",
    )
    args = parser.parse_args(argv)

    if args.production and args.all:
        parser.error("--production and --all are mutually exclusive")

    if args.changed:
        paths = changed_files(staged=args.staged)
    elif args.all or args.production:
        paths = []
    else:
        paths = [p if p.is_absolute() else ROOT / p for p in args.paths]
        if not paths:
            parser.print_help()
            return 2

    heuristic = not args.no_heuristic
    sources = iter_sources(
        paths,
        all_roots=args.all,
        production=args.production,
    )
    if args.production:
        sources = [p for p in sources if p.suffix in CPP_SUFFIXES]
    all_reports: list[str] = []
    for path in sources:
        if path.suffix in CPP_SUFFIXES:
            if args.discouragement:
                all_reports.extend(audit_discouragement_cpp(path))
            elif args.audit:
                all_reports.extend(audit_cpp(path))
            else:
                all_reports.extend(process_cpp(path, args.fix, heuristic=heuristic))
        elif path.name.endswith(".gn"):
            if not args.audit and not args.discouragement:
                all_reports.extend(process_gn(path, args.fix))

    for report in all_reports:
        print(report)
    if args.audit:
        return 0
    if all_reports and not args.fix:
        return 1
    return 0


def external_references(path: Path) -> list[str]:
    rel = repo_relative(path)
    reports: list[str] = []
    for idx, line in enumerate(path.read_text(encoding="utf-8").splitlines()):
        body = cpp_comment_text(line)
        if body and EXTERNAL.search(body):
            reports.append(f"{rel}:{idx + 1}: {body.strip()[:90]}")
    return reports


def external_refs(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("paths", nargs="*", type=Path)
    parser.add_argument("--production", action="store_true",
                        help="all non-test C/C++ under kernel/ and system/")
    args = parser.parse_args(argv)
    if not args.paths and not args.production:
        parser.print_help()
        return 2
    if args.production or not args.paths:
        sources = iter_sources([], all_roots=False, production=True)
    else:
        sources = [p if p.is_absolute() else ROOT / p for p in args.paths]
    reports = [report for path in sources for report in external_references(path)]
    for report in reports:
        print(report)
    return 1 if reports else 0


def production(argv: list[str]) -> int:
    """Every rule, over every production source."""
    argparse.ArgumentParser(description=__doc__,
                            formatter_class=argparse.RawDescriptionHelpFormatter).parse_args(argv)
    sources = iter_sources([], all_roots=False, production=True)
    print(f"production C++ files: {len(sources)}")
    failed = False
    for path in sources:
        reports = process_cpp(path, fix=False, heuristic=True)
        reports.extend(audit_discouragement_cpp(path))
        reports.extend(audit_cpp(path))
        reports.extend(external_references(path))
        if reports:
            failed = True
            for report in reports:
                print(report, file=sys.stderr)
    return 1 if failed else 0


MODES = {"eyesight": eyesight, "external-refs": external_refs, "production": production}


def main(argv: list[str]) -> int:
    if not argv:
        return production([])
    if argv[0] in ("-h", "--help"):
        print(__doc__.strip())
        return 0
    if argv[0] not in MODES:
        print(f"ours: check comments takes one of: {', '.join(MODES)}", file=sys.stderr)
        return 2
    return MODES[argv[0]](argv[1:])
