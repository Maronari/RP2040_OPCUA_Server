"""Build the portable computed kernel against independent Decimal vectors."""
import argparse
from decimal import Decimal as D, localcontext
import math
from pathlib import Path
import random
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
MAX = sys.float_info.max
TINY = math.ulp(0.0)


def literal(value):
    if math.isnan(value):
        return "NAN"
    if math.isinf(value):
        return "INFINITY" if value > 0 else "-INFINITY"
    return float(value).hex()


def vector(op, x, expected, *, y=0, a=0, b=0, window=0, tick=0, reset=True, tolerance=0):
    status = expected if isinstance(expected, str) else "COMPUTED_OK"
    value = expected if status == "COMPUTED_OK" else 0
    arity = 2 if 2 <= op <= 6 else 1
    return (f"{{{{{literal(a)}, {literal(b)}, {op}, {arity}, {window}}}, "
            f"{{{literal(x)}, {literal(y)}, {tick}u, false}}, "
            f"{int(reset)}, {status}, {literal(value)}, {literal(tolerance)}}},\n")


def points():
    rng = random.Random(72)
    pairs = [(4, 4), (-3, 5), (5, -3), (3, -2), (-4, -4), (-0.0, 1),
             (0, -0.0), (1, 0), (MAX, MAX), (MAX, -MAX), (MAX, TINY), (TINY, 1)]
    pairs.extend((rng.uniform(-1e10, 1e10), rng.uniform(-1e10, 1e10)) for _ in range(64))
    for x, y in pairs:
        u, v = D(x), D(y)
        results = [u + v, u - v, u / v if v else None, min(u, v), max(u, v)]
        for op, result in enumerate(results, 2):
            expected = float(result) if result is not None else math.inf
            yield vector(op, x, expected if math.isfinite(expected) else "COMPUTED_RANGE_ERROR", y=y)
    # Round the product independently. The third case distinguishes FMA from two operations.
    for a, x, b in [(-2, 3, 1), (2, MAX, -MAX), (1 + 2**-27, 1 - 2**-27, -1),
                    (0, MAX, -4), (0.5, TINY, 0), (1, TINY, 0)]:
        product = float(D(a) * D(x))
        expected = float(D(product) + D(b)) if math.isfinite(product) else "COMPUTED_RANGE_ERROR"
        yield vector(1, x, expected, a=a, b=b)
    for op in range(2, 7):
        yield vector(op, 1, "COMPUTED_RANGE_ERROR", y=math.nan)


def windows():
    for op in (7, 8):
        for n in range(2, 33):
            # Two wraps, including repeated values and scaling in both directions.
            data = [(-1)**i * (i % 7 + 1) for i in range(2 * n + 1)]
            yield from window_vectors(op, n, data)
        for data in ([0, -0.0], [MAX, -MAX, MAX], [MAX, MAX], [TINY, TINY],
                     [TINY, MAX, -1, 0], [-3, 4, -4]):
            yield from window_vectors(op, 2, data)
        yield from window_vectors(op, 3, [MAX, 1, -MAX])
        yield from window_vectors(op, 3, [1, 2, 6, 4])
        yield from window_vectors(op, 32, [math.ldexp(1.0, i * 32 - 512) for i in range(32)])


def window_vectors(op, n, data):
    for i, x in enumerate(data):
        expected, tolerance = "COMPUTED_NEED_MORE", 0
        if i + 1 >= n:
            terms = [D(t) for t in data[i + 1 - n:i + 1]]
            if op == 7:
                # Preserve the unit term between opposite DBL_MAX values.
                ref = sum(terms) / n
            else:
                with localcontext() as rms:
                    rms.prec = 100
                    ref = (sum(t * t for t in terms) / n).sqrt()
            expected = float(ref)
            if abs(expected) not in (TINY, MAX) and (expected or n > 2):
                tolerance = 1e-12 + 1e-12 * abs(expected)
                if op == 7 and min(terms) < 0 < max(terms):
                    tolerance += 64 * sys.float_info.epsilon * float(max(map(abs, terms)))
        yield vector(op, x, expected, window=n, reset=i == 0, tolerance=tolerance)


def changes():
    for op in (9, 10):
        for values in ([(7, 1), (5, 251), (5, 501)], [(1, 0), (3, 2**31 - 1)],
                       [(-MAX, 0), (MAX, 2000)], [(0, 0), (MAX, 1)]):
            for i, (x, tick) in enumerate(values):
                expected = "COMPUTED_NEED_MORE"
                if i:
                    old, start = values[i - 1]
                    delta = float(D(x) - D(old))
                    expected = delta if op == 9 else float(D(delta) * 1000 / (tick - start))
                    if not math.isfinite(delta) or not math.isfinite(expected):
                        expected = "COMPUTED_RANGE_ERROR"
                tolerance = abs(expected) * 1e-12 if op == 10 and isinstance(expected, float) else 0
                yield vector(op, x, expected, tick=tick, reset=i == 0, tolerance=tolerance)
    yield vector(9, 2, "COMPUTED_NEED_MORE")
    yield vector(9, 3, 1, reset=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="computed-math-") as directory, localcontext() as ctx:
        out = Path(directory)
        with (out / "vectors.inc").open("w", encoding="ascii") as stream:
            # Keep exact dyadic products through the half-smallest-subnormal tie.
            ctx.prec = 1600
            stream.writelines(points())
            stream.writelines(windows())
            stream.writelines(changes())
            for op in range(1, 11):
                stream.write(vector(op, -math.inf, "COMPUTED_RANGE_ERROR",
                                    window=2 if op in (7, 8) else 0))
        flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []
        exe = out / "computed_math.exe"
        subprocess.run([args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                        "-ffp-contract=off", *flags, "-Idrivers/include", "-Iservices/include",
                        f"-I{out}", "drivers/src/computed_channel.c",
                        "static/tests/computed/computed_math_test.c", "-lm", "-o", str(exe)],
                       cwd=ROOT, check=True, timeout=90)
        subprocess.run([str(exe)], check=True, timeout=15)


if __name__ == "__main__":
    main()
