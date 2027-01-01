"""Compiled code in a running interpreter: entered, replaced and freed."""

import gc
import os
import shutil
import subprocess
import threading
import time
from concurrent import interpreters

import pytest

from quasar import _quasar


def _fresh():
    """A function with a code object of its own."""
    namespace = {}
    exec("def add(a, b):\n    return a + b", namespace)
    return namespace["add"]


def _deopts():
    return _quasar.stats()["deopts"]


def _settled():
    """Frees what earlier code left behind; returns the code memory in use."""
    gc.collect()
    assert _quasar.reclaim_code() == 0
    return _quasar.code_bytes()


def test_calls_run_the_compiled_code_until_it_is_discarded():
    add = _fresh()
    # Enough calls for the interpreter to specialize the call site.
    assert {add(1, 2) for _ in range(1000)} == {3}
    # deopt_after=1 gives away that compiled code was entered.
    _quasar.compile(add, 1)
    before = _deopts()
    assert {add(1, 2) for _ in range(1000)} == {3}
    assert _deopts() == before + 1
    _quasar.compile(add, 1)
    _quasar.discard(add)
    assert add(1, 2) == 3
    assert _deopts() == before + 1


def test_code_replaced_while_it_runs_is_kept():
    add = _fresh()
    _settled()

    class Replaces:
        def __add__(self, other):
            _quasar.discard(add)
            assert _quasar.reclaim_code() == 1
            _quasar.compile(add)
            assert add(1, 2) == 3
            return "survived"

    _quasar.compile(add)
    assert add(Replaces(), None) == "survived"
    assert _quasar.reclaim_code() == 0


def test_a_dropped_function_gives_its_code_back():
    empty = _settled()
    add = _fresh()
    _quasar.compile(add)
    assert _quasar.code_bytes() > empty
    del add
    assert _settled() == empty


def test_holds_up_while_four_threads_call_and_the_code_changes():
    def total(n, step):
        s = 0
        while n:
            s += step
            n -= 1
        return s

    done = threading.Event()
    failures = []
    start = threading.Barrier(5)

    class Sleeps:
        def __radd__(self, other):
            # Leaves the thread detached with the code still running.
            time.sleep(0)
            return other + 1

    def work():
        start.wait()
        step = Sleeps()
        while not done.is_set():
            for _ in range(20):
                if total(10, 3) != 30 or total(10, step) != 10:
                    failures.append(True)

    workers = [threading.Thread(target=work) for _ in range(4)]
    for worker in workers:
        worker.start()
    start.wait()
    try:
        for round_ in range(1000):
            _quasar.compile(total, round_ % 40)
            if round_ % 50 == 0:
                _quasar.discard(total)
            _quasar.reclaim_code()
    finally:
        done.set()
        for worker in workers:
            worker.join()
    assert not failures
    assert _quasar.reclaim_code() == 0


def test_a_forked_child_leaves_the_parents_code_alone():
    add = _fresh()
    _quasar.compile(add)
    child = os.fork()
    if child == 0:
        ok = False
        try:
            ok = add(1, 2) == 3
            _quasar.compile(add, 1)
            before = _deopts()
            ok = ok and add(2, 3) == 5 and _deopts() == before + 1
            ok = ok and _quasar.reclaim_code() == 0
        finally:
            os._exit(0 if ok else 1)
    _, status = os.waitpid(child, 0)
    assert os.waitstatus_to_exitcode(status) == 0
    before = _deopts()
    assert add(1, 2) == 3
    assert _deopts() == before


def test_many_functions_are_compiled_and_dropped_by_several_threads():
    empty = _settled()
    failures = []

    def work():
        kept = []
        for i in range(300):
            add = _fresh()
            _quasar.compile(add)
            if add(i, 1) != i + 1:
                failures.append(i)
            if i % 3 == 0:
                kept.append(add)
        if any(add(1, 2) != 3 for add in kept):
            failures.append("kept")

    workers = [threading.Thread(target=work) for _ in range(4)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    assert not failures
    assert _settled() == empty


def test_compiled_code_can_still_go_to_another_interpreter():
    # CPython will not share a code object that carries extra data (co_extra).
    add = _fresh()
    _quasar.compile(add)
    interpreter = interpreters.create()
    try:
        assert interpreter.call(add, 1, 2) == 3
    finally:
        interpreter.close()


@pytest.mark.skipif(shutil.which("nm") is None, reason="needs binutils")
def test_the_extension_exports_only_its_entry_point():
    listing = subprocess.run(
        ["nm", "--dynamic", "--defined-only", _quasar.__file__],
        check=True,
        capture_output=True,
        text=True,
        # The sanitizer runtime is injected for Python, not for nm.
        env={k: v for k, v in os.environ.items() if k != "LD_PRELOAD"},
    ).stdout
    assert [line.split()[-1] for line in listing.splitlines()] == [
        "PyInit__quasar"
    ]
