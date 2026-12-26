"""Generated code in a running interpreter: entered, replaced and freed."""

import gc
import os
import shutil
import subprocess
import threading
import time

import pytest

from quasar import _quasar


def _target():
    """A function whose interpreted form is told apart by passing -1."""

    def target(body):
        return body(-1)

    return target


def _same(number):
    return number


def test_calls_run_the_generated_code_until_it_is_removed():
    target = _target()
    # Enough calls for the interpreter to specialize the call site.
    assert {target(_same) for _ in range(1000)} == {-1}
    for number in (1, 2):
        _quasar.install_code(target, number)
        assert {target(_same) for _ in range(1000)} == {number}
    _quasar.remove_code(target)
    assert target(_same) == -1
    _quasar.install_code(target, 3)
    assert target(_same) == 3
    _quasar.remove_code(target)
    assert _quasar.reclaim_code() == 0
    assert _quasar.code_bytes() == 0


def test_code_replaced_while_it_runs_is_kept():
    target = _target()
    _quasar.install_code(target, 1)

    def replace(number):
        _quasar.install_code(target, 2)
        assert _quasar.reclaim_code() == 1
        assert target(_same) == 2
        return number

    assert target(replace) == 1
    assert _quasar.reclaim_code() == 0
    _quasar.remove_code(target)


def test_a_dropped_function_gives_its_code_back():
    target = _target()
    _quasar.install_code(target, 1)
    del target
    gc.collect()
    assert _quasar.reclaim_code() == 0
    assert _quasar.code_bytes() == 0


def test_holds_up_while_four_threads_call_and_the_code_changes():
    target = _target()
    done = threading.Event()
    failures = []
    start = threading.Barrier(5)

    def body(number):
        # Sleeping leaves the thread detached with the code still running.
        time.sleep(0)
        return number

    def work():
        start.wait()
        last = 0
        while not done.is_set():
            for _ in range(100):
                number = target(body)
                if number == -1:
                    continue
                if number < last:
                    failures.append((last, number))
                last = number

    workers = [threading.Thread(target=work) for _ in range(4)]
    for worker in workers:
        worker.start()
    start.wait()
    try:
        for number in range(1, 2001):
            _quasar.install_code(target, number)
            if number % 100 == 0:
                _quasar.remove_code(target)
                gc.collect()
            _quasar.reclaim_code()
    finally:
        done.set()
        for worker in workers:
            worker.join()
    assert not failures
    assert _quasar.reclaim_code() == 0
    assert _quasar.code_bytes() == 0


def test_a_forked_child_leaves_the_parents_code_alone():
    target = _target()
    _quasar.install_code(target, 1)
    child = os.fork()
    if child == 0:
        ok = False
        try:
            ok = target(_same) == 1
            _quasar.install_code(target, 2)
            ok = ok and _quasar.reclaim_code() == 0 and target(_same) == 2
        finally:
            os._exit(0 if ok else 1)
    _, status = os.waitpid(child, 0)
    assert os.waitstatus_to_exitcode(status) == 0
    assert target(_same) == 1
    _quasar.remove_code(target)
    assert _quasar.reclaim_code() == 0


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
