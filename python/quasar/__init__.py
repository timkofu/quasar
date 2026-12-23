"""Quasar: a JIT compiler for free-threaded CPython 3.15 on x86-64 Linux.

Usage:

    import quasar
    quasar.activate()

From that call on, hot code in the process is compiled to native code. Code
that Quasar cannot handle keeps running in the interpreter, unchanged.

Status: pre-alpha. The JIT does not exist yet; activate() only records that it
was called.
"""

import sys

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
