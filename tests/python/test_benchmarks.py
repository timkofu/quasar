"""The benchmarks stay within what Quasar compiles, and compute the same."""

import pathlib
import runpy

from quasar import _quasar

SCRIPT = pathlib.Path(__file__).parents[2] / "benchmarks" / "run.py"

# Arguments small enough for the sanitizer builds.
SMALL = {"collatz": (2_000,), "mandelbrot": (20, 50)}


def test_the_benchmarks_compile_and_agree_with_the_interpreter():
    benchmarks = runpy.run_path(str(SCRIPT))["BENCHMARKS"]
    for name, (function, _, _) in benchmarks.items():
        expected = function(*SMALL[name])
        _quasar.compile(function)  # raises if it cannot
        assert function(*SMALL[name]) == expected, name
