"""Tests for copying the interpreter's type feedback (feedback snapshots).

A snapshot is laid out like co_code. Where the calling thread's bytecode is
specialized it holds the specialized opcode and its inline cache.
"""

import opcode
import sys
import threading

from quasar import _quasar

WARM = 100
_NAMES = {number: name for name, number in opcode.opmap.items()}
_NAMES |= {number: name for name, number in opcode._specialized_opmap.items()}
_CACHES = {
    opcode.opmap[name]: units
    for name, units in opcode._inline_cache_entries.items()
}


def _instructions(code):
    """Yields (name, base name, cache bytes) for each instruction."""
    snapshot = _quasar.snapshot_feedback(code)
    plain = code.co_code
    assert len(snapshot) == len(plain)
    offset = 0
    while offset < len(plain):
        base = plain[offset]
        end = offset + 2 + 2 * _CACHES.get(base, 0)
        assert snapshot[offset + 1] == plain[offset + 1]  # the argument
        yield _NAMES[snapshot[offset]], _NAMES[base], snapshot[offset + 2 : end]
        offset = end


def _specialized(code):
    """Returns the specialized opcodes, after checking everything else."""
    names = set()
    for name, base, cache in _instructions(code):
        assert not name.startswith("INSTRUMENTED_")
        assert cache[:2] in (b"", b"\0\0")  # no counter
        if name == base:
            assert not any(cache)
        else:
            names.add(name)
    return names


def _make_add():
    """Returns a new function each time, so no earlier test has warmed it."""
    namespace = {}
    exec("def add(a, b):\n    return a + b\n", namespace)
    return namespace["add"]


def test_code_that_never_ran_has_no_feedback():
    add = _make_add()
    assert _quasar.snapshot_feedback(add.__code__) == add.__code__.co_code


def test_specialized_instructions_keep_their_opcode():
    add = _make_add()
    for _ in range(WARM):
        add(1, 2)
    assert "BINARY_OP_ADD_INT" in _specialized(add.__code__)


class _Point:
    def __init__(self):
        self.x = 1


_SCALE = 3


def _read(point):
    return point.x * _SCALE


def test_inline_caches_are_copied():
    point = _Point()
    for _ in range(WARM):
        _read(point)
    caches = {
        base: cache
        for name, base, cache in _instructions(_read.__code__)
        if name != base
    }
    # The counter is dropped; versions and offsets remain.
    assert any(caches["LOAD_ATTR"])
    assert any(caches["LOAD_GLOBAL"])


def test_each_thread_sees_its_own_feedback():
    add = _make_add()
    code = add.__code__
    barrier = threading.Barrier(3)
    seen = {}

    def work(key, value):
        barrier.wait()
        for _ in range(WARM):
            add(value, value)
        barrier.wait()  # all have specialized before any snapshot
        seen[key] = _specialized(code)

    cases = {"int": 1, "float": 1.0, "str": "a"}
    threads = [
        threading.Thread(target=work, args=case) for case in cases.items()
    ]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()

    assert "BINARY_OP_ADD_INT" in seen["int"]
    assert "BINARY_OP_ADD_FLOAT" in seen["float"]
    assert "BINARY_OP_ADD_UNICODE" in seen["str"]
    adds = {f"BINARY_OP_ADD_{kind}" for kind in ("INT", "FLOAT", "UNICODE")}
    assert all(len(names & adds) == 1 for names in seen.values())
    # The main thread has not run the function, so it learns nothing from the
    # others. (A new thread would not do here: CPython hands it the bytecode
    # copy of a finished thread, feedback and all.)
    assert _quasar.snapshot_feedback(code) == code.co_code


def test_snapshot_of_instrumented_code():
    def loop(n):
        total = 0
        for i in range(n):
            total += i
        while n:
            n -= 1
        return total

    reports = []

    def sink(*report):
        if report[0] is loop.__code__:
            reports.append(_specialized(loop.__code__))

    # Hot detection rewrites the backward jumps while the loop runs.
    _quasar.detect_hot(sink, 50)
    try:
        loop(1000)
    finally:
        _quasar.stop_detecting()
    assert reports
    assert "BINARY_OP_SUBTRACT_INT" in set().union(*reports)


def test_snapshots_while_other_threads_rewrite_bytecode():
    monitoring = sys.monitoring
    tool = monitoring.PROFILER_ID
    add = _make_add()
    done = threading.Event()

    def respecialize():
        while not done.is_set():
            for value in (1, 1.0, "a"):
                for _ in range(WARM):
                    add(value, value)

    def instrument():
        # Each switch stops the world and rewrites every thread's copy.
        while not done.is_set():
            monitoring.set_events(tool, monitoring.events.LINE)
            monitoring.set_events(tool, 0)

    monitoring.use_tool_id(tool, "test")
    monitoring.register_callback(tool, monitoring.events.LINE, lambda *_: None)
    threads = [threading.Thread(target=f) for f in (respecialize, instrument)]
    try:
        for thread in threads:
            thread.start()
        for i in range(2000):
            add(i, i)
            _specialized(add.__code__)
    finally:
        done.set()
        for thread in threads:
            thread.join()
        monitoring.register_callback(tool, monitoring.events.LINE, None)
        monitoring.free_tool_id(tool)
