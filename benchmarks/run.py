"""Times code that Quasar compiles, without and with it.

    python3.15t benchmarks/run.py

needs Quasar installed, or its build on PYTHONPATH, and prints the table that
the README shows. Each benchmark runs in new processes, without and with
quasar.activate() in turn, so that drift in the machine's speed reaches both.
The best time of each counts: noise only adds time.
"""

import platform
import subprocess
import sys
import time

# Processes per benchmark and mode, and timed calls in each, after the calls
# that let the code get hot.
ROUNDS = 5
REPEATS = 5
WARMUP = 2
MODES = ("cpython", "quasar")


def collatz(limit):
    """Counts the Collatz steps from every start below `limit`."""
    total = 0
    start = 1
    while start < limit:
        n = start
        while n != 1:
            if n & 1:
                n = 3 * n + 1
            else:
                n >>= 1
            total += 1
        start += 1
    return total


def mandelbrot(side, limit):
    """Counts escape iterations over a `side` by `side` grid of points."""
    total = 0
    row = 0
    while row < side:
        ci = 2.4 * row / side - 1.2
        column = 0
        while column < side:
            cr = 3.0 * column / side - 2.2
            zr = zi = 0.0
            i = 0
            while i < limit:
                zr2 = zr * zr
                zi2 = zi * zi
                if zr2 + zi2 > 4.0:
                    break
                zi = 2.0 * zr * zi + ci
                zr = zr2 - zi2 + cr
                i += 1
            total += i
            column += 1
        row += 1
    return total


# Name: (function, arguments, the name in the table).
BENCHMARKS = {
    "collatz": (collatz, (30_000,), "Collatz steps (integer loop)"),
    "mandelbrot": (mandelbrot, (200, 100), "Mandelbrot set (float loop)"),
}


def measure(name, mode):
    """Prints the best time of a call, in nanoseconds, and its result."""
    function, arguments, _ = BENCHMARKS[name]
    if mode == "quasar":
        import quasar

        quasar.activate()
    for _ in range(WARMUP):
        result = function(*arguments)
    best = float("inf")
    for _ in range(REPEATS):
        start = time.perf_counter_ns()
        function(*arguments)
        best = min(best, time.perf_counter_ns() - start)
    print(best, result)


def cpu_name():
    """Returns the processor's model name."""
    with open("/proc/cpuinfo", encoding="utf-8") as lines:
        for line in lines:
            if line.startswith("model name"):
                return line.split(":", 1)[1].strip()
    return platform.machine()


def main():
    """Runs every benchmark and prints the table."""
    best = {(name, mode): float("inf") for name in BENCHMARKS for mode in MODES}
    results = {}
    for _ in range(ROUNDS):
        for name, mode in best:
            output = subprocess.run(
                [sys.executable, __file__, name, mode],
                capture_output=True,
                text=True,
                check=True,
            ).stdout
            elapsed, result = output.split()
            best[name, mode] = min(best[name, mode], int(elapsed))
            if results.setdefault(name, result) != result:
                sys.exit(f"{name}: results differ: {results[name]}, {result}")
    version = platform.python_version()
    print(f"| Benchmark | CPython {version}t | With Quasar | Speed-up |")
    print("|---|--:|--:|--:|")
    for name, (_, _, title) in BENCHMARKS.items():
        cpython, quasar = best[name, "cpython"], best[name, "quasar"]
        print(
            f"| {title} | {cpython / 1e6:.1f} ms | {quasar / 1e6:.1f} ms "
            f"| {cpython / quasar:.2f}x |"
        )
    print(f"\nBest of {ROUNDS * REPEATS} calls on {cpu_name()}.")


if __name__ == "__main__":
    if len(sys.argv) == 3:
        measure(*sys.argv[1:])
    else:
        main()
