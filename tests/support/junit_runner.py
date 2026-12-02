"""Pure-stdlib unittest runner with glob/substring filtering, strict-skip, and JUnit XML output."""
from __future__ import annotations

import argparse
import fnmatch
import pathlib
import sys
import time
import unittest
import xml.etree.ElementTree as ET

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))


def _iter_cases(suite: unittest.TestSuite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from _iter_cases(item)
        else:
            yield item


def _matches_any(test_id: str, patterns: list[str]) -> bool:
    if not patterns:
        return True
    for pat in patterns:
        if "*" in pat or "?" in pat or "[" in pat:
            if fnmatch.fnmatchcase(test_id, pat) or fnmatch.fnmatchcase(test_id, f"*{pat}*"):
                return True
        elif pat in test_id:
            return True
    return False


class _RecordingResult(unittest.TextTestResult):
    def __init__(self, stream, descriptions, verbosity):
        super().__init__(stream, descriptions, verbosity)
        self.records: list[tuple[str, str, float, str, str]] = []
        self._starts: dict[str, float] = {}

    def startTest(self, test: unittest.TestCase) -> None:
        self._starts[test.id()] = time.perf_counter()
        super().startTest(test)

    def _elapsed(self, test: unittest.TestCase) -> float:
        t0 = self._starts.pop(test.id(), None)
        return (time.perf_counter() - t0) if t0 is not None else 0.0

    def addSuccess(self, test: unittest.TestCase) -> None:
        super().addSuccess(test)
        self.records.append((test.id(), "pass", self._elapsed(test), "", ""))

    def addFailure(self, test: unittest.TestCase, err) -> None:
        super().addFailure(test, err)
        self.records.append((test.id(), "failure", self._elapsed(test), str(err[1]), self._exc_info_to_string(err, test)))

    def addError(self, test: unittest.TestCase, err) -> None:
        super().addError(test, err)
        self.records.append((test.id(), "error", self._elapsed(test), str(err[1]), self._exc_info_to_string(err, test)))

    def addSkip(self, test: unittest.TestCase, reason: str) -> None:
        super().addSkip(test, reason)
        self.records.append((test.id(), "skipped", self._elapsed(test), reason, ""))


def write_junit_xml(path: pathlib.Path, suite_name: str, records: list[tuple[str, str, float, str, str]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    failures = sum(1 for r in records if r[1] == "failure")
    errors = sum(1 for r in records if r[1] == "error")
    skipped = sum(1 for r in records if r[1] == "skipped")
    total_time = sum(r[2] for r in records)
    root = ET.Element(
        "testsuite",
        attrib={
            "name": suite_name,
            "tests": str(len(records)),
            "failures": str(failures),
            "errors": str(errors),
            "skipped": str(skipped),
            "time": f"{total_time:.3f}",
        },
    )
    for test_id, status, elapsed, msg, detail in records:
        parts = test_id.rsplit(".", 1)
        classname = parts[0] if len(parts) == 2 else suite_name
        name = parts[-1]
        tc = ET.SubElement(root, "testcase", attrib={"classname": classname, "name": name, "time": f"{elapsed:.3f}"})
        if status == "failure":
            el = ET.SubElement(tc, "failure", attrib={"message": msg})
            el.text = detail
        elif status == "error":
            el = ET.SubElement(tc, "error", attrib={"message": msg})
            el.text = detail
        elif status == "skipped":
            ET.SubElement(tc, "skipped", attrib={"message": msg})
    tree = ET.ElementTree(root)
    ET.indent(tree, space="  ")
    tree.write(path, encoding="utf-8", xml_declaration=True)


def run_discovered(
    start_dir: str,
    *,
    pattern: str = "test_*.py",
    filters: list[str] | None = None,
    fail_fast: bool = False,
    strict_skip: bool = False,
    junit_path: pathlib.Path | None = None,
    suite_name: str = "e2e",
) -> int:
    loader = unittest.TestLoader()
    discovered = loader.discover(start_dir=start_dir, pattern=pattern, top_level_dir=str(REPO_ROOT))
    filtered = unittest.TestSuite()
    for case in _iter_cases(discovered):
        if _matches_any(case.id(), filters or []):
            filtered.addTest(case)

    if filtered.countTestCases() == 0:
        sys.stderr.write(f"No tests matched in {start_dir} (filters={filters or []})\n")
        return 1

    runner = unittest.TextTestRunner(
        verbosity=2,
        failfast=fail_fast,
        resultclass=_RecordingResult,
    )
    res: _RecordingResult = runner.run(filtered)  # type: ignore[assignment]
    if junit_path is not None:
        write_junit_xml(junit_path, suite_name, res.records)
    if not res.wasSuccessful():
        return 1
    if strict_skip and res.skipped:
        sys.stderr.write(f"FAILED: --strict-skip rejected {len(res.skipped)} skipped test(s)\n")
        return 1
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--start-dir", required=True)
    ap.add_argument("--pattern", default="test_*.py")
    ap.add_argument("--filter", action="append", default=[])
    ap.add_argument("--fail-fast", action="store_true")
    ap.add_argument("--strict-skip", action="store_true")
    ap.add_argument("--junit", type=str, default=None)
    ap.add_argument("--suite-name", default="unittest")
    args = ap.parse_args()
    return run_discovered(
        args.start_dir,
        pattern=args.pattern,
        filters=args.filter,
        fail_fast=args.fail_fast,
        strict_skip=args.strict_skip,
        junit_path=pathlib.Path(args.junit) if args.junit else None,
        suite_name=args.suite_name,
    )


if __name__ == "__main__":
    raise SystemExit(main())
