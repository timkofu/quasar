"""Quasar: a JIT compiler for free-threaded CPython 3.15 on x64 Linux.

Usage:

    import quasar
    quasar.activate()

From that call on, hot code in the process is compiled to native code. Code
that Quasar cannot handle keeps running in the interpreter, unchanged.

Status: pre-alpha. Hot loops of local variables, constants, operators and
branches are compiled, with the functions that hold them, without type
specialization yet; the rest stays interpreted.
"""

import sys

# Quasar is 64-bit only. This comes before the extension module is imported: a
# 32-bit interpreter could not load it, and the loader's error says less.
if sys.maxsize <= 2**32:
    raise ImportError("Quasar needs a 64-bit (x64) Python; this one is 32-bit.")

from quasar import _quasar

__all__ = ["activate"]
__version__ = _quasar.__version__


def activate() -> None:
    """Turns the JIT on for every thread in this process.

    Safe to call more than once; later calls do nothing.

    Raises:
        RuntimeError: The interpreter is running with the GIL enabled. Quasar's
            generated code assumes there is no GIL, so it refuses to start
            rather than run in a configuration nobody tests. Typical causes
            are PYTHON_GIL=1, -X gil=1, or an imported extension module that
            does not declare support for free threading.
        ValueError: Another tool holds sys.monitoring.OPTIMIZER_ID, which
            Quasar finds hot code with.
    """
    # sys._is_gil_enabled() is the documented way to ask; the leading
    # underscore marks it as CPython-specific, which is fine: Quasar is too.
    if sys._is_gil_enabled():
        raise RuntimeError(
            "quasar.activate() needs the GIL to be disabled; run python3.15t "
            "with PYTHON_GIL=0 (or without -X gil=1) and check that no "
            "imported extension module re-enabled it."
        )
    _quasar.activate()
