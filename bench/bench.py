#!/usr/bin/env python3
"""Benchmarks PY-AOT against C, NumPy, Numba and CPython on the kernels in
bench/kernels.txt
"""
import argparse
import gc
import hashlib
import json
import math
import os
import platform
import random
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path

BENCH = Path(__file__).resolve().parent
ROOT = BENCH.parent

TIME_RE = re.compile(r"\[pyaot\] pyaot_main returned -?\d+ in ([\d.]+) ms")

# name, extra inputs, elements per repetition
KERNELS = [("saxpy", [0.25], lambda n: n), ("dot", [], lambda n: n), ("stencil", [], lambda n: 2 * (n - 2))]
IMPLS = ["PY-AOT", "C", "NumPy", "Numba", "CPython"]  # order of the report
VALIDATION_REPS = 2
PYTHON_COUNTS = [1, 5, 9, 13, 17]
PADDING_MAX = 4096  # bytes of random environment padding for native runs
MIN_R2 = 0.99


def log(text, end="\n"):
    print(text, end=end, file=sys.stderr, flush=True)


# Statistics
def median_ci(values, confidence=0.95):
    s = sorted(values)
    n = len(s)
    cdf, j = 0.0, -1
    for k in range(n + 1):
        cdf += math.comb(n, k) / 2 ** n
        if cdf > (1 - confidence) / 2:
            j = k - 1
            break
    return (s[j], s[n - 1 - j]) if j >= 0 else None


def least_squares(xs, ys):
    mx, my = statistics.fmean(xs), statistics.fmean(ys)
    sxx = sum((x - mx) ** 2 for x in xs)
    slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx
    ss_tot = sum((y - my) ** 2 for y in ys)
    ss_res = sum((y - my - slope * (x - mx)) ** 2 for x, y in zip(xs, ys))
    return slope, (1 - ss_res / ss_tot) if ss_tot > 0 else 1.0


def bootstrap(stat, groups, resamples=4000, seed=12345):
    rng = random.Random(seed)
    values = sorted(stat([rng.choices(g, k=len(g)) for g in groups]) for _ in range(resamples))
    return stat(groups), values[int(0.025 * resamples)], values[int(0.975 * resamples) - 1]


def ratio_of_medians(groups):
    numerator, denominator = groups
    return statistics.median(numerator) / statistics.median(denominator)


def geomean_of_ratios(groups):
    ratios = [ratio_of_medians(groups[i:i + 2]) for i in range(0, len(groups), 2)]
    if min(ratios) <= 0:
        return math.nan
    return math.exp(sum(map(math.log, ratios)) / len(ratios))


# Kernels and native programs
def stdin_text(n, reps, params):
    return "\n".join(str(v) for v in [n, reps, *params]) + "\n"


def run_program(cmd, stdin, padding=0):
    env = dict(os.environ, PYAOT_REPORT_TIME="1", PYAOT_BENCH_PADDING="x" * padding)
    result = subprocess.run([str(c) for c in cmd], input=stdin, capture_output=True, text=True, env=env)
    if result.returncode != 0:
        sys.exit(f"{' '.join(map(str, cmd))} failed:\n{result.stderr}")
    m = TIME_RE.search(result.stderr)
    if not m:
        sys.exit(f"{cmd[0]} did not report its time:\n{result.stderr}")
    return float(m.group(1)), result.stdout.strip()

def native_sampler(exe, n, params, counts):
    def sample(rng):
        times = {}
        for r in rng.sample(counts, len(counts)):
            times[r], _ = run_program([exe], stdin_text(n, r, params), rng.randrange(PADDING_MAX))
        return [times[r] for r in counts]
    return sample


def call_sampler(rep, counts):
    def sample(rng):
        times = {}
        gc.disable()
        try:
            rep()
            for r in rng.sample(counts, len(counts)):
                t0 = time.perf_counter_ns()
                for _ in range(r):
                    rep()
                times[r] = (time.perf_counter_ns() - t0) / 1e6
        finally:
            gc.enable()
        return [times[r] for r in counts]
    return sample


def cpython_sampler(src, n, params):
    body = "".join("    " + line + "\n" for line in src.read_text().splitlines())
    code = compile("def program():\n" + body + "    pass\nprogram()\n", str(src), "exec")

    def run_once(reps):
        values = iter(stdin_text(n, reps, params).split())
        env = {"__name__": "__main__", "input": lambda *prompt: next(values), "print": lambda *a: None}
        t0 = time.perf_counter_ns()
        exec(code, env)
        return (time.perf_counter_ns() - t0) / 1e6

    def sample(rng):
        times = {}
        gc.disable()
        try:
            for r in rng.sample(PYTHON_COUNTS, len(PYTHON_COUNTS)):
                times[r] = run_once(r)
        finally:
            gc.enable()
        return [times[r] for r in PYTHON_COUNTS]
    return sample


def read_kernels(workdir):
    files, current = {}, None
    for line in (BENCH / "kernels.txt").read_text().splitlines(keepends=True):
        m = re.match(r"=== (header|py|c) (\S+)", line)
        if m:
            kind, name = m[1], m[2]
            suffix = {"header": "", "py": ".py", "c": ".c"}[kind]
            current = workdir / (name + suffix)
            files[(kind, name)] = current
            current.write_text("")
        elif current is not None:
            with current.open("a") as f:
                f.write(line)
    return files


def vectorization_report(compiler, src, workdir):
    result = subprocess.run([str(compiler), str(src), "-c", "-o", str(workdir / "remarks.o"), "--remarks"],
                            capture_output=True, text=True)
    lines = src.read_text().splitlines()
    loops, inside = [], False
    for number, text in enumerate(lines, 1):
        if text.startswith("for r in range(reps):"):
            inside = True
        elif inside and text and not text.startswith(" "):
            inside = False
        elif inside and text.startswith("    for "):
            loops.append(number)
    notes = []
    for line in loops:
        here = re.findall(rf"{re.escape(src.name)}:{line}:\d+: (.*)", result.stderr)
        body = re.findall(rf"{re.escape(src.name)}:{line + 1}:\d+: (loop not vectorized: .*)", result.stderr)
        done = [re.search(r"width: (\d+), interleaved count: (\d+)", r) for r in here if r.startswith("vectorized")]
        if done:
            notes.append(f"line {line}: vectorized, {done[0].group(1)} lanes x {done[0].group(2)}")
        else:
            reasons = [r.split(": ", 1)[1] for r in here + body if r.startswith("loop not vectorized: ")]
            notes.append(f"line {line}: not vectorized" + (f" ({reasons[0]})" if reasons else ""))
    return notes


def numpy_factories():
    import numpy as np

    def seq_sum(v):  # left-to-right, as the program's checksum loop (np.sum is pairwise)
        return float(np.cumsum(v)[-1])

    def saxpy(n, params):
        (a,) = params
        i = np.arange(n, dtype=np.float64)
        X, Y = 1.0 + i * 1e-6, 0.5 - i * 1e-7

        def rep():
            Y[:] += a * X
            X[0] = Y[n - 1] * 1e-6
        return rep, lambda: seq_sum(Y)

    def dot(n, params):
        i = np.arange(n, dtype=np.float64)
        A, B = 1.0 + i * 1e-6, 2.0 - i * 1e-6
        state = {"s": 0.0}

        def rep():
            state["s"] = float(np.dot(A, B))  # sums in another order: compared with a tolerance
            A[0] = state["s"] * 1e-9
        return rep, lambda: state["s"]

    def stencil(n, params):
        A = 1.0 + np.arange(n, dtype=np.float64) * 1e-6
        B = A.copy()

        def rep():
            B[1:-1] = (A[:-2] + A[1:-1] + A[2:]) / 3.0
            A[1:-1] = (B[:-2] + B[1:-1] + B[2:]) / 3.0
        return rep, lambda: seq_sum(A)

    return {"saxpy": saxpy, "dot": dot, "stencil": stencil}


def numba_factories():
    import numpy as np
    from numba import njit

    @njit
    def seq_sum(v):
        s = 0.0
        for i in range(v.shape[0]):
            s = s + v[i]
        return s

    @njit
    def saxpy_rep(a, X, Y):
        n = X.shape[0]
        for i in range(n):
            Y[i] = a * X[i] + Y[i]
        X[0] = Y[n - 1] * 1e-6

    @njit
    def dot_rep(A, B):
        s = 0.0
        for i in range(A.shape[0]):
            s = s + A[i] * B[i]
        A[0] = s * 1e-9
        return s

    @njit
    def stencil_rep(A, B):
        n = A.shape[0]
        for i in range(n - 2):
            B[i + 1] = (A[i] + A[i + 1] + A[i + 2]) / 3.0
        for i in range(n - 2):
            A[i + 1] = (B[i] + B[i + 1] + B[i + 2]) / 3.0

    def saxpy(n, params):
        (a,) = params
        i = np.arange(n, dtype=np.float64)
        X, Y = 1.0 + i * 1e-6, 0.5 - i * 1e-7
        return (lambda: saxpy_rep(a, X, Y)), (lambda: seq_sum(Y))

    def dot(n, params):
        i = np.arange(n, dtype=np.float64)
        A, B = 1.0 + i * 1e-6, 2.0 - i * 1e-6
        state = {"s": 0.0}

        def rep():
            state["s"] = dot_rep(A, B)
        return rep, (lambda: state["s"])

    def stencil(n, params):
        A = 1.0 + np.arange(n, dtype=np.float64) * 1e-6
        B = A.copy()
        return (lambda: stencil_rep(A, B)), (lambda: seq_sum(A))

    return {"saxpy": saxpy, "dot": dot, "stencil": stencil}


def optional(factory):
    try:
        return factory()
    except ImportError:
        return {}


# Environment
def first_line(cmd):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=30).stdout.strip().splitlines()[0]
    except (OSError, subprocess.TimeoutExpired, IndexError):
        return None


def sources_digest():
    """SHA-256 over the compiler's sources and this benchmark, to tie results
    to the code that produced them."""
    paths = [p for p in (ROOT / "src").iterdir() if p.suffix in (".h", ".cpp", ".l", ".y", ".c")]
    h = hashlib.sha256()
    for path in sorted(paths + [BENCH / "kernels.txt", BENCH / "bench.py"]):
        h.update(path.relative_to(ROOT).as_posix().encode() + b"\0" + path.read_bytes() + b"\0")
    return "sha256 " + h.hexdigest()


def git_commit():
    try:
        head = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--short=12", "HEAD"],
                              capture_output=True, text=True, timeout=10)
        if head.returncode != 0:
            return None
        changed = subprocess.run(["git", "-C", str(ROOT), "diff", "--quiet", "HEAD", "--", "src", "bench/bench.py",
                                  "bench/kernels.txt"], timeout=10).returncode != 0
        return head.stdout.strip() + (" with uncommitted changes" if changed else "")
    except (OSError, subprocess.TimeoutExpired):
        return None


def power_source():
    if not shutil.which("pmset"):  # macOS only
        return None
    out = subprocess.run(["pmset", "-g", "batt"], capture_output=True, text=True).stdout
    return "AC power" if "AC Power" in out else "battery" if "Battery Power" in out else None


def environment(compiler, cc):
    env = {"machine": platform.machine(), "system": platform.system(), "python": platform.python_version(),
           # PY-AOT's and LLVM's versions only; the host details are not recorded
           "PY-AOT": re.sub(r", host [^)]*", "", first_line([compiler, "--version"]) or ""),
           "cc": cc and first_line([cc, "--version"])}
    for module in ("numpy", "numba"):
        try:
            env[module] = __import__(module).__version__
        except ImportError:
            env[module] = None
    env.update(power=power_source(), date=datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M UTC"),
               sources=sources_digest(), git=git_commit())
    return env


# Measurement
def counts_up_to(reps):
    return sorted({round(1 + k * (reps - 1) / 4) for k in range(5)})


def measure(args):
    if not Path(args.compiler).exists():
        sys.exit(f"compiler not found at {args.compiler}; run make first")
    cc = args.cc if args.cc and shutil.which(args.cc) else None
    c_flags = ["-O3", "-ffp-contract=off"] + (["-march=native"] if platform.machine() in ("x86_64", "AMD64") else [])
    numpy_impls, numba_impls = optional(numpy_factories), optional(numba_factories)
    counts, n, rng = counts_up_to(args.reps), args.n, random.Random(args.seed)
    settings = {"n": n, "runs": args.runs, "warmup": args.warmup, "counts": counts, "python_counts": PYTHON_COUNTS,
                "seed": args.seed, "padding_max": PADDING_MAX, "cc": cc, "c_flags": c_flags if cc else None}
    env = environment(args.compiler, cc)

    kernels = []
    with tempfile.TemporaryDirectory(prefix="pyaot-bench-") as tmp:
        tmp = Path(tmp)
        files = read_kernels(tmp)
        for name, params, elements_of in KERNELS:
            if name not in args.kernels:
                continue
            src = files[("py", name)]
            log(f"[{name}] building and checking results")
            stdin = stdin_text(n, VALIDATION_REPS, params)
            expected = subprocess.run([sys.executable, str(src)], input=stdin, capture_output=True, text=True,
                                      check=True).stdout.strip()
            entries = {}  # label -> (counts, sampler, result)

            exe = tmp / f"pyaot_{name}"
            build = subprocess.run([args.compiler, str(src), "-o", str(exe)], capture_output=True, text=True)
            if build.returncode != 0:
                sys.exit(f"PY-AOT failed on {name}:\n{build.stderr}")
            out = run_program([exe], stdin)[1]
            entries["PY-AOT"] = (counts, native_sampler(exe, n, params, counts),
                                 "exact" if out == expected else f"differs: {out}")
            if cc:
                cexe = tmp / f"c_{name}"
                subprocess.run([cc, *c_flags, f"-I{tmp}", str(files[("c", name)]), "-o", str(cexe)], check=True)
                out = run_program([cexe], stdin)[1]
                entries["C"] = (counts, native_sampler(cexe, n, params, counts),
                                "exact" if float(out) == float(expected) else f"differs: {out}")
            for label, impls in (("NumPy", numpy_impls), ("Numba", numba_impls)):
                if name not in impls:
                    continue
                rep, result = impls[name](n, params)
                for _ in range(VALIDATION_REPS):
                    rep()
                value = result()
                close = label == "NumPy" and name == "dot"
                ok = math.isclose(value, float(expected), rel_tol=1e-9) if close else value == float(expected)
                rep, _ = impls[name](n, params)
                entries[label] = (counts, call_sampler(rep, counts),
                                  ("close" if close else "exact") if ok else f"differs: {value!r}")
            entries["CPython"] = (PYTHON_COUNTS, cpython_sampler(src, n, params), "exact")

            labels = [label for label in IMPLS if label in entries]
            rows = {label: {"impl": label, "counts": entries[label][0], "times": [], "result": entries[label][2]}
                    for label in labels}
            orders = []
            for i in range(args.warmup + args.runs):
                order = rng.sample(labels, len(labels))
                for label in order:
                    times = entries[label][1](rng)
                    if i >= args.warmup:
                        rows[label]["times"].append(times)
                if i >= args.warmup:
                    orders.append(order)
                log(f"\r[{name}] round {i + 1} of {args.warmup + args.runs}", end="")
            log("")
            kernels.append({"kernel": name, "elements": elements_of(n),
                            "vectorization": vectorization_report(args.compiler, src, tmp),
                            "rows": [rows[label] for label in labels], "orders": orders})
    return {"environment": env, "settings": settings, "kernels": kernels}


def fmt_ns(v):
    return f"{v:.3f}" if v < 10 else f"{v:.1f}"


def fmt_ratio(v):
    if v >= 100:
        return f"{v:.0f}"
    if v >= 10:
        return f"{v:.1f}"
    if v >= 1:
        return f"{v:.2f}"
    return f"{v:.3g}"


def with_ci(fmt, point, lo, hi):
    return f"{fmt(point)} [{fmt(lo)}, {fmt(hi)}]"


def report(data):
    env, s = data["environment"], data["settings"]
    for key, value in env.items():
        print(f"{key:8s} {value}")
    print(f"\nn = {s['n']}; {s['runs']} rounds after {s['warmup']} warm-up round{'s' if s['warmup'] != 1 else ''}, "
          f"implementations in a new random order each round (seed {s['seed']})")
    print(f"repetition counts {', '.join(map(str, s['counts']))} (CPython {', '.join(map(str, s['python_counts']))}); "
          f"native runs get 0 to {s['padding_max'] - 1} bytes of random environment padding")
    if s["cc"]:
        print(f"C: {s['cc']} {' '.join(s['c_flags'])}")

    summary = {}
    for k in data["kernels"]:
        per = 1e6 / k["elements"]  # ms per repetition -> ns per element
        fits = {r["impl"]: [least_squares(r["counts"], t) for t in r["times"]] for r in k["rows"]}
        slopes = {label: [f[0] for f in f_] for label, f_ in fits.items()}
        print(f"\n{k['kernel']}: {k['elements']} elements per repetition; " + "; ".join(k["vectorization"]))
        print(f"  {'':9s} {'ns/element [95% CI]':>24s} {'time / PY-AOT [95% CI]':>24s} {'fit R^2':>8s}  result")
        base = slopes["PY-AOT"]
        for r in k["rows"]:
            label, x = r["impl"], slopes[r["impl"]]
            med, ci = statistics.median(x), median_ci(x)
            ns = fmt_ns(med * per) + (f" [{fmt_ns(ci[0] * per)}, {fmt_ns(ci[1] * per)}]" if ci else "")
            rel = "1" if label == "PY-AOT" else with_ci(fmt_ratio, *bootstrap(ratio_of_medians, [x, base]))
            r2 = statistics.median(f[1] for f in fits[label])
            note = "" if r2 >= MIN_R2 else f"  (fit R^2 below {MIN_R2}: unreliable)"
            print(f"  {label:9s} {ns:>24s} {rel:>24s} {r2:8.4f}  {r['result']}{note}")
            if label != "PY-AOT":
                summary.setdefault(label, []).extend([x, base])

    print("\nGeometric mean over the kernels of (other time / PY-AOT time) [95% CI]; above 1 means PY-AOT is faster:")
    for label in IMPLS:
        if label in summary:
            text = with_ci(fmt_ratio, *bootstrap(geomean_of_ratios, summary[label], seed=54321))
            print(f"  vs {label:8s} {text}   over {len(summary[label]) // 2} kernels")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--compiler", default=str(ROOT / "build" / "pyaot"))
    ap.add_argument("--cc", default=os.environ.get("CC", "cc"), help="C compiler for the C versions ('' skips them)")
    ap.add_argument("--n", type=int, default=250_000)
    ap.add_argument("--runs", type=int, default=20, help="measured rounds")
    ap.add_argument("--warmup", type=int, default=2, help="discarded rounds before them")
    ap.add_argument("--reps", type=int, default=81, help="largest repetition count (native, NumPy, Numba)")
    ap.add_argument("--seed", type=int, default=1, help="seed for the run order and the environment padding")
    ap.add_argument("--kernels", nargs="+", default=[k[0] for k in KERNELS])
    ap.add_argument("--json", help="also save the environment, the settings and every timing to this file")
    ap.add_argument("--from-json", help="print the report from a file saved with --json, without measuring")
    args = ap.parse_args()

    if args.from_json:
        data = json.loads(Path(args.from_json).read_text())
        report(data)
        same = data["environment"].get("sources") == sources_digest()
        log("The compiler and benchmark sources in this checkout are the ones that were measured." if same else
            "The compiler or benchmark sources in this checkout differ from the ones that were measured.")
        return
    if args.reps < 5:
        sys.exit("--reps must be at least 5")
    data = measure(args)
    report(data)
    if args.json:
        Path(args.json).write_text(json.dumps(data, indent=1) + "\n")
        log(f"wrote {args.json}")


if __name__ == "__main__":
    main()
