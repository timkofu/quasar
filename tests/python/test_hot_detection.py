"""Tests for finding hot functions and loops (hot detection).

detect_hot() hands every site that gets hot to a Python callable. The counters
are hashed, so the tests look only for their own functions among the reports.
"""

import dis
import sys
import threading

import pytest

from quasar import _quasar

monitoring = sys.monitoring


@pytest.fixture
def detect():
    """Returns a starter for detection that collects the reports."""
    reports = []

    def start(threshold):
        _quasar.detect_hot(lambda *report: reports.append(report), threshold)
        return reports

    yield start
    if monitoring.get_tool(monitoring.OPTIMIZER_ID) == "quasar":
        _quasar.stop_detecting()


def _count(reports, target):
    return sum(report[0] is target for report in reports)


def test_hot_function_is_reported_once(detect):
    def func():
        return 1

    reports = detect(10)
    for _ in range(9):
        func()
    assert _count(reports, func) == 0
    for _ in range(100):
        func()
    assert reports.count((func, None)) == 1


def test_hot_loop_is_reported_at_its_header(detect):
    def loop(n):
        i = 0
        while i < n:
            i += 1
        return i

    reports = detect(10)
    assert loop(100) == 100
    header = next(
        i.argval for i in dis.get_instructions(loop) if "BACKWARD" in i.opname
    )
    assert reports.count((loop.__code__, header)) == 1


def test_reported_site_stays_silent_on_other_threads(detect):
    def func():
        return 1

    reports = detect(10)
    for _ in range(10):
        func()
    thread = threading.Thread(target=lambda: [func() for _ in range(100)])
    thread.start()
    thread.join()
    assert _count(reports, func) == 1


def test_threads_add_up(detect):
    def func():
        return 1

    reports = detect(100)
    for _ in range(20):
        thread = threading.Thread(target=lambda: [func() for _ in range(5)])
        thread.start()
        thread.join()
    assert _count(reports, func) == 1


def test_many_threads_report_every_site(detect):
    funcs = []
    for _ in range(50):
        namespace = {}
        exec("def func(): pass", namespace)
        funcs.append(namespace["func"])

    def work():
        for _ in range(200):
            for func in funcs:
                func()

    reports = detect(100)
    threads = [threading.Thread(target=work) for _ in range(4)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert all(_count(reports, func) >= 1 for func in funcs)


def test_other_tools_keep_their_events(detect):
    def func():
        return 1

    seen = []
    tool = monitoring.COVERAGE_ID
    monitoring.use_tool_id(tool, "test")
    try:
        monitoring.register_callback(
            tool,
            monitoring.events.PY_START,
            lambda code, offset: seen.append(code),
        )
        monitoring.set_local_events(
            tool, func.__code__, monitoring.events.PY_START
        )
        reports = detect(10)
        for _ in range(100):
            func()
    finally:
        monitoring.free_tool_id(tool)
    assert _count(reports, func) == 1
    assert seen.count(func.__code__) == 100


def test_restart_counts_disabled_sites_again(detect):
    def func():
        return 1

    for _ in range(2):
        reports = detect(5)
        for _ in range(20):
            func()
        _quasar.stop_detecting()
    assert _count(reports, func) == 2


def test_taken_tool_id_is_an_error(detect):
    monitoring.use_tool_id(monitoring.OPTIMIZER_ID, "other")
    try:
        with pytest.raises(ValueError):
            detect(10)
        assert monitoring.get_tool(monitoring.OPTIMIZER_ID) == "other"
    finally:
        monitoring.free_tool_id(monitoring.OPTIMIZER_ID)


def test_zero_threshold_is_refused(detect):
    with pytest.raises(ValueError):
        detect(0)
