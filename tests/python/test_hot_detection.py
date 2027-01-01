"""Tests for finding hot functions and loops (hot detection).

detect_hot() hands every site that gets hot to a Python callable. The counters
are hashed, so the tests look only for their own functions among the reports.
"""

import dis
import subprocess
import sys
import textwrap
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


def _opname(func, offset):
    """The instruction at `offset` as it runs, instrumentation included."""
    return dis.opname[func.__code__._co_code_adaptive[offset]]


def test_a_forward_jump_is_disabled_only_once_it_is_hot(detect):
    # Disabling an event stops the world, so code that runs a few times must
    # not cause it.
    def func(flag):
        x = (1 if flag else 2) + flag
        while flag > 9:
            flag -= 1
        return x

    jump = next(
        i.offset
        for i in dis.get_instructions(func)
        if i.opname == "JUMP_FORWARD"
    )
    reports = detect(10)
    func(True)
    assert _opname(func, jump) == "INSTRUMENTED_JUMP_FORWARD"
    for _ in range(20):
        func(True)
    assert _opname(func, jump) == "JUMP_FORWARD"
    # A forward jump closes no loop, however hot.
    assert _count(reports, func.__code__) == 0


def _event_ids(*events):
    return [event.bit_length() - 1 for event in events]


def test_events_fired_from_c_are_not_taken_for_the_caller(detect):
    # Extensions such as Cython fire events themselves, for their own code.
    testcapi = pytest.importorskip("_testcapi")
    codelike = testcapi.CodeLike(2)
    ids = _event_ids(monitoring.events.PY_START, monitoring.events.JUMP)

    def fire():
        testcapi.monitoring_enter_scope(codelike, *ids)
        try:
            testcapi.fire_event_py_start(codelike, 0)
            testcapi.fire_event_jump(codelike, 1, 0)  # Backward.
        finally:
            testcapi.monitoring_exit_scope()

    reports = detect(1)
    fire()
    assert _count(reports, fire) == 1  # Its own call, not the fired event.
    assert _count(reports, codelike) == 0


def test_an_event_fired_without_a_python_frame_is_ignored():
    pytest.importorskip("_testcapi")
    # A crash here would take the test run with it, hence the subprocess.
    code = textwrap.dedent("""
        import functools, sys, _testcapi
        from quasar import _quasar
        codelike = _testcapi.CodeLike(1)
        reports = []
        _quasar.detect_hot(lambda *report: reports.append(report), 1)
        start = sys.monitoring.events.PY_START.bit_length() - 1
        _testcapi.monitoring_enter_scope(codelike, start)
        _testcapi.call_in_temporary_c_thread(
            functools.partial(_testcapi.fire_event_py_start, codelike, 0))
        _testcapi.monitoring_exit_scope()
        print(reports)
    """)
    result = subprocess.run(
        [sys.executable, "-c", code],
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.stdout.strip() == "[]", result.stderr


@pytest.mark.parametrize("args", [(), (None,), (None, "x", "y")])
def test_the_callbacks_reject_arguments_monitoring_would_not_pass(detect, args):
    # register_callback() hands the old callback to whoever replaces it.
    detect(10)
    for event in (monitoring.events.PY_START, monitoring.events.JUMP):
        callback = monitoring.register_callback(
            monitoring.OPTIMIZER_ID, event, None
        )
        with pytest.raises(TypeError):
            callback(*args)


def test_a_sink_that_asks_for_more_hears_of_the_site_again():
    reports = []

    def loop(n):
        i = 0
        while i < n:
            i += 1

    def again(*report):
        reports.append(report)
        return True

    _quasar.detect_hot(again, 10)
    try:
        loop(100)
    finally:
        _quasar.stop_detecting()
    header = next(
        i.argval for i in dis.get_instructions(loop) if "BACKWARD" in i.opname
    )
    assert reports.count((loop.__code__, header)) >= 9
