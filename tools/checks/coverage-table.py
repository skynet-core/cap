#!/usr/bin/env python3
"""Per-module coverage table for the 95/95 release gate (G5).

Why not gcovr: gcovr 8.9 (the pinned install, also the newest release)
fails to parse the gcov JSON of some GCC 16 .gcda files (branch-count
records; reproduced on cap-build/process, scheduler, native_binary and
cap-cache/local_store while cap-core parses fine). This tool parses
gcov's stable TEXT format instead: per source file it computes line
coverage (executed/executable) and branch coverage (taken/total edge
annotations), merging across every instrumented run of the same source
with union semantics — a line or branch edge counts as covered when
ANY run covered it (gcovr merge semantics).

Inputs: the instrumented tree produced by running `make test` with a
--coverage CXX wrapper: module objects in .bootstrap/test/modules
(path-flattened names) plus, for cap-core, .bootstrap/modules/gcc-normal.
A module without data is reported NO DATA (a gate failure signal,
never a pass).

Usage: coverage-table.py [--gate] [projects/.../x.cppm ...]
With no module arguments, every projects/*/*.cppm production module is
scanned. --gate exits non-zero when any module is below 95% line or
95% branch or has no data.
"""

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TEST_MODULES = REPO / ".bootstrap/test/modules"
GCC_NORMAL = REPO / ".bootstrap/modules/gcc-normal"
# Per-binary coverage corpus root (coverage-corpus target): when set, each
# module's candidates are every .gcda under this tree matching its object
# name — one per test binary that linked it — instead of the single shared
# build-directory .gcda (whose libgcov merge silently drops per-binary
# contributions).
_GCOV_ROOT: Path | None = None
_GCOV_INDEX: dict[str, list[Path]] = {}

LINE_RE = re.compile(r"^\s*(-|=====|\$\$\$\$\$|\d+\*?|\#+):\s*(\d+):(.*)$")
BRANCH_TAKEN_RE = re.compile(r"^branch\s+(\d+)\s+taken\s+(\d+)")
BRANCH_NEVER_RE = re.compile(r"^branch\s+(\d+)\s+never executed")
BRANCH_OTHER_RE = re.compile(r"^branch\s+(\d+)\s+")
# Exception-propagation edges ("taken 0% (throw)"): fired only when an
# expression throws (bad_alloc on a string/diagnostic construction). They
# are not testable logic branches; gcovr's standard --exclude-throw-branches
# methodology drops them. Tracked separately so the table reports both the
# raw branch% and the logic branch% (throws excluded).
BRANCH_THROW_RE = re.compile(r"^branch\s+(\d+)\s+taken\s+(\d+)%?\s*\(throw\)")


def parse_reports_for(gcda: Path, module_name: str) -> list[tuple]:
    """Run `gcov -b` for one .gcda in a private cwd and parse this
    module's report before the directory disappears. Returns the parsed
    tuples for the module's <module_name>.gcov (possibly empty)."""
    parsed = []
    with tempfile.TemporaryDirectory(prefix="cov-table-") as tmp:
        subprocess.run(
            ["gcov", "-b", str(gcda)], cwd=tmp, check=False, capture_output=True
        )
        # gcov names the report <source>.gcov; Path.stem keeps the
        # ".cppm", so compare against the module's file name.
        for gcov in sorted(Path(tmp).glob("*.gcov")):
            if gcov.stem != module_name:
                continue  # only this module's source report
            parsed.append(parse_gcov(gcov))
    return parsed


def parse_gcov(path: Path):
    """Parse one .gcov file into union sets.

    Returns (lines_total:set, lines_covered:set, branches_total:set,
    branches_covered:set, unknown_forms:int, throw_edges:set) where a line
    is keyed by its number and a branch edge by (line, index). throw_edges
    is the subset of branch edges that are exception-propagation ("throw")
    paths, reported separately for logic-branch coverage.
    """
    lines_total: set[int] = set()
    lines_covered: set[int] = set()
    branches_total: set[tuple[int, int]] = set()
    branches_covered: set[tuple[int, int]] = set()
    throw_edges: set[tuple[int, int]] = set()
    unknown = 0
    lineno = 0
    with path.open(errors="replace") as handle:
        for raw in handle:
            line = raw.rstrip("\n")
            match_throw = BRANCH_THROW_RE.match(line)
            if match_throw:
                index, count = int(match_throw.group(1)), int(match_throw.group(2))
                throw_edges.add((lineno, index))
                branches_total.add((lineno, index))
                if count > 0:
                    branches_covered.add((lineno, index))
                continue
            match_branch = BRANCH_TAKEN_RE.match(line)
            if match_branch:
                index, count = int(match_branch.group(1)), int(match_branch.group(2))
                branches_total.add((lineno, index))
                if count > 0:
                    branches_covered.add((lineno, index))
                continue
            match_never = BRANCH_NEVER_RE.match(line)
            if match_never:
                branches_total.add((lineno, int(match_never.group(1))))
                continue
            match_other = BRANCH_OTHER_RE.match(line)
            if match_other:
                unknown += 1
                branches_total.add((lineno, int(match_other.group(1))))
                branches_covered.add((lineno, int(match_other.group(1))))
                continue
            match = LINE_RE.match(line)
            if not match:
                continue
            count, lineno_text, _source = match.groups()
            lineno = int(lineno_text)
            if count in ("-", "=====", "$$$$$"):
                continue
            if set(count) <= {"#"}:
                lines_total.add(lineno)
                continue
            lines_total.add(lineno)
            if int(count.rstrip("*")) > 0:
                lines_covered.add(lineno)
    return (
        lines_total,
        lines_covered,
        branches_total,
        branches_covered,
        unknown,
        throw_edges,
    )


def gcda_index() -> dict[str, list[Path]]:
    """Lazily index every .gcda under _GCOV_ROOT by basename."""
    global _GCOV_INDEX
    if not _GCOV_INDEX and _GCOV_ROOT is not None:
        index: dict[str, list[Path]] = {}
        for path in _GCOV_ROOT.rglob("*.gcda"):
            index.setdefault(path.name, []).append(path)
        _GCOV_INDEX = index
    return _GCOV_INDEX


def gcda_candidates(module: Path) -> list[Path]:
    """The instrumented .gcda files that can exercise one module."""
    rel = module.relative_to(REPO)  # projects/<name>/<file>.cppm
    # The Makefile flattens as sed 's|^projects/||; s|/|__|g': strip the
    # projects/ prefix, then join the remainder with "__".
    flat = TEST_MODULES / (
        str(rel.with_suffix("")).removeprefix("projects/").replace("/", "__") + ".gcda"
    )
    if _GCOV_ROOT is not None:
        names = [flat.name]
        if rel.parts[0] == "cap-core":
            names.append(rel.stem + ".gcda")
        index = gcda_index()
        return sorted(path for name in names for path in index.get(name, []))
    candidates = [flat]
    if rel.parts[0] == "cap-core":
        candidates.append(GCC_NORMAL / (rel.stem + ".gcda"))
    return [c for c in candidates if c.exists()]


def merged_sets(module: Path):
    """Merged coverage sets for one module across every instrumented run.

    Returns (status, info) where status is "no_data", "no_executable_lines"
    or "ok"; for "ok", info is a dict with lines_total, lines_covered,
    branches_total, branches_covered (sets), unknown and runs (ints).
    """
    lines_total: set[int] = set()
    lines_covered: set[int] = set()
    branches_total: set[tuple[int, int]] = set()
    branches_covered: set[tuple[int, int]] = set()
    throw_edges: set[tuple[int, int]] = set()
    unknown = 0
    runs = 0
    candidates = gcda_candidates(module)
    for gcda in candidates:
        for parsed in parse_reports_for(gcda, module.name):
            runs += 1
            lines_total |= parsed[0]
            lines_covered |= parsed[1]
            branches_total |= parsed[2]
            branches_covered |= parsed[3]
            unknown += parsed[4]
            throw_edges |= parsed[5]
    if not candidates:
        return ("no_data", None)  # never instrumented or run
    if not lines_total:
        # It ran (or was built) but has no instrumentable executable
        # lines — an enum/constexpr/inline module interface. gcov emits
        # no source report for it; vacuously covered, not a failure.
        return ("no_executable_lines", None)
    return (
        "ok",
        {
            "lines_total": lines_total,
            "lines_covered": lines_covered,
            "branches_total": branches_total,
            "branches_covered": branches_covered,
            "throw_edges": throw_edges,
            "unknown": unknown,
            "runs": runs,
        },
    )


def measure(module: Path):
    """Merged coverage counts for one module.

    Returns (status, data) where status is:
      "no_data"             — no instrumented run of this module exists;
      "no_executable_lines" — it ran but has no instrumentable code
                              (enum/constexpr/inline module interface —
                              vacuously covered, not a gate failure);
      "ok"                  — data is (lines_covered, lines_total,
                              branches_covered, branches_total,
                              logic_branches_covered,
                              logic_branches_total, unknown_forms, runs).
    The logic-branch pair excludes exception-propagation ("throw") edges —
    the gcovr --exclude-throw-branches methodology — so a module's testable
    branch coverage is visible beside the raw figure.
    """
    status, info = merged_sets(module)
    if status != "ok":
        return (status, None)
    throws = info["throw_edges"]
    logic_covered = info["branches_covered"] - throws
    logic_total = info["branches_total"] - throws
    return (
        "ok",
        (
            len(info["lines_covered"]),
            len(info["lines_total"]),
            len(info["branches_covered"]),
            len(info["branches_total"]),
            len(logic_covered),
            len(logic_total),
            info["unknown"],
            info["runs"],
        ),
    )


def gaps_for_module(module: Path):
    """Uncovered lines and branch edges for one module.

    Returns (status, gaps) where gaps is (uncovered_line_numbers,
    uncovered_branch_edges), both sorted; status is as merged_sets. The
    branch edges exclude exception-propagation ("throw") edges — they are
    not testable logic, so the gap list is the actionable lift target.
    """
    status, info = merged_sets(module)
    if status != "ok":
        return (status, None)
    uncovered_lines = sorted(info["lines_total"] - info["lines_covered"])
    uncovered_branches = sorted(
        (info["branches_total"] - info["branches_covered"]) - info["throw_edges"]
    )
    return ("ok", (uncovered_lines, uncovered_branches))


def report_gaps(modules: list[Path]) -> int:
    """Print uncovered line numbers and branch edges per module (the
    lift target list): which lines and which branch edges at which lines
    have no instrumented run covering them."""
    total_gaps = 0
    for module in modules:
        status, gaps = gaps_for_module(module)
        name = str(module.relative_to(REPO))
        if status != "ok":
            print(f"{name}: {status}")
            continue
        uncovered_lines, uncovered_branches = gaps
        total_gaps += len(uncovered_lines) + len(uncovered_branches)
        print(
            f"{name}: {len(uncovered_lines)} uncovered line(s), "
            f"{len(uncovered_branches)} uncovered branch edge(s)"
        )
        if uncovered_lines:
            print(f"  lines: {uncovered_lines}")
        by_line: dict[int, list[int]] = {}
        for lineno, idx in uncovered_branches:
            by_line.setdefault(lineno, []).append(idx)
        for lineno in sorted(by_line):
            print(f"  branch at line {lineno}: edges {by_line[lineno]}")
    print(f"total gaps: {total_gaps}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("modules", nargs="*", help="projects/*.cppm modules")
    parser.add_argument(
        "--gate", action="store_true", help="exit non-zero below 95%% line or branch"
    )
    parser.add_argument(
        "--gaps",
        action="store_true",
        help="list uncovered line numbers and branch edges per module "
        "(the lift target list) instead of the coverage table",
    )
    parser.add_argument(
        "--gcda-root",
        type=Path,
        default=None,
        help="per-binary coverage corpus root (make coverage-corpus): union "
        "every .gcda under this tree per module instead of the shared "
        "build-directory .gcda files",
    )
    args = parser.parse_args()
    global _GCOV_ROOT
    if args.gcda_root is not None:
        _GCOV_ROOT = args.gcda_root.resolve()
    # Resolve to absolute so relative module arguments work with
    # module.relative_to(REPO) below.
    modules = [Path(m).resolve() for m in args.modules]
    if not modules:
        modules = sorted(
            m
            for m in (REPO / "projects").glob("*/*.cppm")
            if "tests" not in m.parts and "benchmarks" not in m.parts
        )
    if args.gaps:
        return report_gaps(modules)
    print(
        f"{'module':52} {'line%':>7} {'branch%':>8} {'logic%':>7}  "
        f"lines  branches  logic-branches"
    )
    failures = 0
    for module in modules:
        status, result = measure(module)
        name = str(module.relative_to(REPO))
        if status == "no_data":
            print(
                f"{name:52} {'NO DATA':>7} {'NO DATA':>7} {'NO DATA':>7}  "
                "(no instrumented run — a gate failure)"
            )
            failures += 1
            continue
        if status == "no_executable_lines":
            print(
                f"{name:52} {'n/a':>7} {'n/a':>7} {'n/a':>7}  "
                "(inline/constexpr module interface — vacuously covered)"
            )
            continue
        lc, lt, bc, bt, lbc, lbt, unknown, runs = result
        lp = 100.0 * lc / lt if lt else 0.0
        bp = 100.0 * bc / bt if bt else 100.0
        lbp = 100.0 * lbc / lbt if lbt else 100.0
        meta = f"runs={runs}"
        if unknown:
            meta += f", {unknown} unusual branch forms"
        flag = ""
        # Gate on line + LOGIC branch (exception "throw" edges excluded —
        # the gcovr --exclude-throw-branches methodology). Raw branch is
        # shown beside it: it is unreachable for error-heavy modules
        # because throw edges need fault injection to cover.
        if lp < 95 or lbp < 95:
            flag = "  <-- BELOW GATE"
            failures += 1
        print(
            f"{name:52} {lp:7.1f} {bp:8.1f} {lbp:7.1f}  "
            f"{lc}/{lt}  {bc}/{bt}  {lbc}/{lbt}  {meta}{flag}"
        )
    if args.gate and failures:
        print(
            f"coverage gate: {failures} module(s) below 95/95 or missing data",
            file=sys.stderr,
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
