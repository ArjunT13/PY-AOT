#!/usr/bin/env python3
"""Runs the PY-AOT test suite: the cases in tests/cases.txt, and a check of the
runtime's float printing against Python's repr().
"""
import argparse
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
TIMEOUT = 120


class Failure(Exception):
    pass


def run(cmd, stdin_text=""):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, timeout=TIMEOUT,
                          input=stdin_text)


def joined(lines):
    while lines and not lines[-1].strip():
        lines = lines[:-1]
    return "\n".join(lines) + "\n"


def parse_cases(path):
    cases, case, section = [], None, None
    for line in path.read_text().splitlines():
        header = re.match(r"=== (run|error|ir) (\S+)(.*)$", line)
        if header:
            case = {"kind": header[1], "name": header[2], "options": header[3].split(),
                    "source": [], "stdin": [], "expected": None}
            cases.append(case)
            section = "source"
        elif case and re.match(r"--- (stdin|expected)$", line):
            section = line[4:]
            case[section] = []
        elif case:  # lines before the first case are comments about the file
            case[section].append(line)
    for case in cases:
        source = joined(case["source"])
        if "crlf" in case["options"]:
            source = source.replace("\n", "\r\n")
        if "no-final-newline" in case["options"]:
            source = source.rstrip("\r\n")
        case["source"] = source
        case["stdin"] = joined(case["stdin"]) if case["stdin"] else ""
        if case["expected"] is not None:
            case["expected"] = joined(case["expected"])
    return cases


def directives(case, name):
    prefix = f"# {name}:"
    return [line[len(prefix):].strip() for line in case["source"].splitlines() if line.startswith(prefix)]


def last_line(text):
    lines = text.strip().splitlines()
    # CPython 3.10+ adds spelling suggestions to NameError; they vary by version.
    return re.sub(r"\. Did you mean: .*\?$", "", lines[-1]) if lines else ""


class Runner:
    def __init__(self, compiler, python, workdir):
        self.compiler = compiler
        self.python = python
        self.workdir = Path(workdir)

    def write(self, case):
        path = self.workdir / f"{case['name']}.py"
        path.write_bytes(case["source"].encode())
        return path

    def compile(self, *args):
        result = run([self.compiler, *args])
        if re.search(r"ERROR: (Address|Leak)Sanitizer|runtime error:", result.stderr):
            raise Failure(f"sanitizer report from the compiler\n{result.stderr}")
        return result

    def check_output(self, case, src, exe, label):
        result = run([exe], case["stdin"])
        if case["expected"] is not None:
            expected, error_line, reference = case["expected"], None, "the expected output"
        else:
            ref = run([self.python, src], case["stdin"])
            expected, reference = ref.stdout, "CPython"
            error_line = last_line(ref.stderr) if ref.returncode != 0 else None
        if error_line is None and result.returncode != 0:
            raise Failure(f"{label}: exited with status {result.returncode}\n{result.stderr}")
        if error_line is not None:
            if result.returncode != 1:
                raise Failure(f"{label}: CPython raised '{error_line}', but the program exited with "
                              f"status {result.returncode}\n{result.stderr}")
            if last_line(result.stderr) != error_line:
                raise Failure(f"{label}: CPython ended with '{error_line}', the program with "
                              f"'{last_line(result.stderr)}'")
        if result.stdout != expected:
            raise Failure(f"{label}: output differs from {reference}\n--- expected\n{expected}--- got\n"
                          f"{result.stdout}")

    def test_run(self, case):
        src = self.write(case)
        for opt in ("-O0", "-O3"):
            exe = self.workdir / f"{case['name']}{opt}"
            result = self.compile(src, "-o", exe, opt)
            if result.returncode != 0:
                raise Failure(f"{opt}: compilation failed\n{result.stderr}")
            self.check_output(case, src, exe, opt)

    def test_error(self, case):
        wanted = directives(case, "expect-error")
        if not wanted:
            raise Failure("the case has no '# expect-error:' line")
        result = self.compile(self.write(case), "-o", self.workdir / case["name"])
        if result.returncode == 0:
            raise Failure("compiled, but an error was expected")
        if "internal error" in result.stderr:
            raise Failure(f"internal compiler error\n{result.stderr}")
        missing = [w for w in wanted if w not in result.stderr]
        if missing:
            raise Failure("expected error not reported: " + "; ".join(missing) + f"\n{result.stderr}")

    def test_ir(self, case):
        src = self.write(case)
        exe = self.workdir / case["name"]
        result = self.compile(src, "-o", exe, "-O3", "--emit-llvm", "--remarks")
        if result.returncode != 0:
            raise Failure(f"compilation failed\n{result.stderr}")
        ir = {"pre": Path(f"{exe}.ll").read_text(), "opt": Path(f"{exe}.opt.ll").read_text()}
        problems = []
        for stage in ("pre", "opt"):
            for pattern in directives(case, f"ir-{stage}"):
                if not re.search(pattern, ir[stage]):
                    problems.append(f"ir-{stage}: no match for /{pattern}/")
            for pattern in directives(case, f"ir-{stage}-not"):
                m = re.search(pattern, ir[stage])
                if m:
                    problems.append(f"ir-{stage}-not: /{pattern}/ matches {m.group(0)!r}")
        for spec in directives(case, "remark"):
            line, _, pattern = spec.partition(":")
            regex = rf"{re.escape(src.name)}:{line.strip()}:\d+: {pattern.strip()}"
            if not re.search(regex, result.stderr):
                problems.append(f"no remark matching /{regex}/")
        if problems:
            raise Failure("\n".join(problems) + f"\ncompiler output:\n{result.stderr}")
        self.check_output(case, src, exe, "-O3")


FLOAT_DRIVER = r"""
#define main runtime_main
#include "runtime.c"
#undef main
int pyaot_main(void) { return 0; }
int main(void) {
    unsigned long long bits;
    while (scanf("%llx", &bits) == 1) {
        double d;
        memcpy(&d, &bits, sizeof d);
        rt_print_float(d);
        putchar('\n');
    }
    return 0;
}
"""


def check_float_format(workdir, count, seed=1):
    rng = random.Random(seed)
    values = [0.0, -0.0, float("inf"), float("-inf"), float("nan"), 5e-324, 2.2250738585072014e-308,
              1.7976931348623157e308, 1e-4, 1e-5, 9.999999999999999e-5, 1e16, 9999999999999998.0,
              1e15, 0.1, 0.2, 0.30000000000000004, 123456789.125, 2.0 ** 53, 2.0 ** 53 + 2]
    values += [2.0 ** e for e in range(-1074, 1024)]
    values += [-(2.0 ** e) for e in range(-1074, 1024, 7)]
    values += [round(rng.uniform(-1e6, 1e6), rng.randint(0, 8)) for _ in range(count // 4)]
    values += [rng.uniform(0.5, 2) * 10.0 ** rng.randint(-8, 20) for _ in range(count // 4)]
    while len(values) < count:
        v = struct.unpack("<d", struct.pack("<Q", rng.getrandbits(64)))[0]
        if v == v:
            values.append(v)

    driver = Path(workdir) / "float_driver.c"
    exe = Path(workdir) / "float_driver"
    driver.write_text(FLOAT_DRIVER)
    cc = os.environ.get("CC", "cc")
    build = run([cc, "-std=c11", "-O2", f"-I{ROOT / 'src'}", driver, "-o", exe, "-lm"])
    if build.returncode != 0:
        raise Failure(f"building the float driver failed\n{build.stderr}")
    feed = "\n".join(format(struct.unpack("<Q", struct.pack("<d", v))[0], "x") for v in values)
    printed = run([exe], feed).stdout.split()
    bad = [(v, got) for v, got in zip(values, printed) if got != repr(v)]
    if len(printed) != len(values) or bad:
        raise Failure(f"{len(bad)} of {len(values)} values differ from repr(), e.g. "
                      + ", ".join(f"{v!r} printed as {got}" for v, got in bad[:5]))
    return len(values)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--compiler", default=str(ROOT / "build" / "pyaot"))
    ap.add_argument("--python", default=sys.executable, help="CPython used as the reference")
    ap.add_argument("-k", default="", help="only run cases whose name contains this text")
    ap.add_argument("--float-count", type=int, default=50_000, help="values for the float check (0 skips it)")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    if not os.path.exists(args.compiler):
        sys.exit(f"compiler not found: {args.compiler} (run make first)")

    passed = failed = 0

    def report(name, error=None):
        nonlocal passed, failed
        if error is None:
            passed += 1
            if args.verbose:
                print(f"PASS  {name}")
        else:
            failed += 1
            print(f"FAIL  {name}\n      " + str(error).replace("\n", "\n      "))

    with tempfile.TemporaryDirectory(prefix="pyaot-tests-") as tmp:
        runner = Runner(os.path.abspath(args.compiler), args.python, tmp)
        for case in parse_cases(TESTS / "cases.txt"):
            name = f"{case['kind']} {case['name']}"
            if args.k not in case["name"]:
                continue
            try:
                getattr(runner, f"test_{case['kind']}")(case)
                report(name)
            except (Failure, subprocess.TimeoutExpired) as exc:
                report(name, exc)
        if args.float_count > 0 and not args.k:
            try:
                n = check_float_format(tmp, args.float_count)
                report(f"float printing ({n} values against repr())")
            except (Failure, subprocess.TimeoutExpired) as exc:
                report("float printing", exc)

    print(f"\n{passed} passed, {failed} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
