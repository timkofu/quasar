"""The JIT as a program meets it: activate(), and everything that follows.

Activation lasts as long as the process and takes over whatever gets hot in it,
so each test runs a program of its own. Stress makes compiled code hand back to
the interpreter over and over, which also shows that it ran.
"""

import os
import subprocess
import sys
import textwrap

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))


def _run(program):
    """Runs `program` in a new interpreter in development mode.

    It can import quasar and the other test modules. It has to end normally.
    """
    source = f"import sys; sys.path.insert(0, {HERE!r})\n"
    source += textwrap.dedent(program)
    result = subprocess.run(
        [sys.executable, "-X", "dev", "-c", source],
        capture_output=True,
        text=True,
        timeout=600,
        check=False,
    )
    assert result.returncode == 0, result.stderr
    return result.stdout


def test_hot_functions_and_loops_are_compiled():
    _run("""
        import quasar
        from quasar import _quasar

        def add(a, b):
            return a + b

        def total(n):
            s = i = 0
            while i < n:
                s += i
                i += 1
            return s

        quasar.activate()
        assert _quasar.stats()["compiled"] == 0
        assert total(10_000) == sum(range(10_000))  # the loop gets hot
        assert _quasar.stats()["compiled"] == 1, _quasar.stats()
        # Hot too, but without a loop: calls of it stay the interpreter's.
        for i in range(2_000):
            assert add(i, 1) == i + 1
        assert _quasar.stats()["compiled"] == 1, _quasar.stats()
        assert total(10) == 45
    """)


@pytest.mark.parametrize("every_function", [False, True])
def test_a_function_without_a_loop_is_compiled_only_on_request(every_function):
    _run(f"""
        from quasar import _quasar

        def add(a, b):
            return a + b

        _quasar.activate(10, 0, {every_function})
        for i in range(100):
            assert add(i, 1) == i + 1
        assert _quasar.stats()["compiled"] == int({every_function}), (
            _quasar.stats()
        )
    """)


def test_a_loop_that_is_already_running_moves_into_compiled_code():
    _run("""
        from quasar import _quasar

        def total(n):
            s = i = 0
            while i < n:
                s += i
                i += 1
            return s

        # There is one call, so only the running loop can have been compiled
        # code, and each time it hands back shows that it was.
        _quasar.activate(1000, 50)
        assert total(100_000) == sum(range(100_000))
        assert _quasar.stats()["deopts"] > 10, _quasar.stats()
    """)


@pytest.mark.parametrize("stress", [0, 1, 13])
def test_random_programs_behave_the_same_with_the_jit_on(stress):
    _run(f"""
        import random, warnings
        from quasar import _quasar
        from test_compiler import PARAMETERS, VALUES, Programs, _build, _run

        warnings.simplefilter("ignore", DeprecationWarning)
        cases = []
        for seed in range(1000, 1300):
            rng = random.Random(seed)
            source = Programs(rng).source()
            calls = [rng.choices(VALUES, k=len(PARAMETERS)) for _ in range(4)]
            interpreted = _build(source)
            expected = [_run(interpreted, values) for values in calls]
            cases.append((seed, source, calls, expected))

        # Everything is hot at once: loops move over in their first round.
        _quasar.activate(1, {stress}, True)
        for seed, source, calls, expected in cases:
            func = _build(source)
            for _ in range(2):
                for values, want in zip(calls, expected, strict=True):
                    got = _run(func, values)
                    assert got == want, f"seed {{seed}}\\n{{source}}"
            _quasar.reclaim_code()
        stats = _quasar.stats()
        assert stats["compiled"] > 200, stats
        assert {stress} == 0 or stats["deopts"] > 300, stats
    """)


@pytest.mark.parametrize("api", ["monitoring", "settrace"])
@pytest.mark.parametrize("starter", ["operator", "finalizer"])
def test_a_tool_that_starts_watching_mid_loop_gets_every_event(api, starter):
    _run(f"""
        import sys, textwrap
        from quasar import _quasar

        api, starter = {api!r}, {starter!r}
        monitoring = sys.monitoring
        events = monitoring.events
        TOOL = monitoring.DEBUGGER_ID
        source = textwrap.dedent('''
            def work(w, n):
                i = s = 0
                while i < n:
                    if i == 5_000:
                        w + 0
                        s = s + 1
                    i += 1
                return s
        ''')

        def watch():
            namespace = {{}}
            exec(source, namespace)
            work = namespace["work"]
            seen = []

            def trace(frame, event, arg):
                if frame.f_code is work.__code__:
                    seen.append((event, frame.f_lineno))
                return trace

            def on(name):
                def callback(code, *rest):
                    if code is work.__code__:
                        seen.append((name, rest[0]))
                return callback

            def start(frame):
                if api == "settrace":
                    frame.f_trace = trace
                    sys.settrace(trace)
                    return
                monitoring.use_tool_id(TOOL, "test")
                wanted = 0
                for name in ("LINE", "JUMP", "PY_RETURN"):
                    event = getattr(events, name)
                    monitoring.register_callback(TOOL, event, on(name))
                    wanted |= event
                monitoring.set_events(TOOL, wanted)

            class Finalized:
                def __init__(self, frame):
                    self.frame = frame

                def __del__(self):
                    start(self.frame)

            class Starts:
                def __add__(self, other):
                    if starter == "operator":
                        return start(sys._getframe(1))
                    return Finalized(sys._getframe(1))

            try:
                assert work(Starts(), 5_100) == 1
            finally:
                if api == "settrace":
                    sys.settrace(None)
                else:
                    monitoring.set_events(TOOL, 0)
                    for event in (events.LINE, events.JUMP, events.PY_RETURN):
                        monitoring.register_callback(TOOL, event, None)
                    monitoring.free_tool_id(TOOL)
            return seen

        expected = watch()
        assert len(expected) > 100, expected
        # The loop is hot long before the tool starts, so it runs compiled.
        _quasar.activate(1_000)
        seen = watch()
        assert seen == expected, (seen[:8], expected[:8])
        assert _quasar.stats()["compiled"] == 1, _quasar.stats()
        assert _quasar.stats()["deopts"] == 1, _quasar.stats()
    """)


def test_a_signal_gets_out_of_a_compiled_loop():
    _run("""
        import signal
        import quasar
        from quasar import _quasar

        class Alarm(Exception):
            pass

        def spin():
            i = 0
            while True:
                i += 1

        def ring(signum, frame):
            assert frame.f_code is spin.__code__
            raise Alarm

        quasar.activate()
        signal.signal(signal.SIGALRM, ring)
        signal.setitimer(signal.ITIMER_REAL, 1.0)
        try:
            spin()
        except Alarm as alarm:
            frames = []
            step = alarm.__traceback__
            while step:
                frames.append(step.tb_frame.f_code.co_name)
                step = step.tb_next
            assert frames == ["<module>", "spin", "ring"], frames
        else:
            raise AssertionError("no alarm")
        assert _quasar.stats()["compiled"] == 1, _quasar.stats()
    """)


def test_other_threads_cannot_upset_compiled_code():
    _run("""
        import gc, sys, threading, time
        from quasar import _quasar

        def mix(n):
            s = i = 0
            while i < n:
                if i & 1:
                    s += i * 3
                else:
                    s -= i // 7
                i += 1
            return s

        def text(n):
            t = ""
            while n:
                t += "x"
                n -= 1
            return t

        def fail(n):
            i = 0
            while i < n:
                i += 1
            return i + ""

        def small(a, b):
            return (a * b + a) % 97 > 3

        def nested(n):
            total = i = 0
            while i < n:
                j = 0
                while j < i:
                    total += i ^ j
                    j += 1
                i += 1
            return total

        functions = [mix, text, fail, small, nested]

        def outcome(func, *args):
            try:
                return func(*args)
            except TypeError as error:
                step = error.__traceback__.tb_next
                return str(error), step.tb_lineno, dict(step.tb_frame.f_locals)

        cases = [(mix, (3_000,)), (text, (500,)), (fail, (300,)),
                 (small, (13, 7)), (nested, (60,))]
        expected = [outcome(func, *args) for func, args in cases]

        _quasar.activate(20, 301, True)
        stop = threading.Event()
        failures = []
        threading.excepthook = lambda hook: failures.append(hook.exc_value)

        def work():
            while not stop.is_set():
                for (func, args), want in zip(cases, expected, strict=True):
                    for _ in range(3):
                        assert outcome(func, *args) == want, func.__name__

        def disturb():
            monitoring = sys.monitoring
            tool = 3
            watch = monitoring.events.JUMP | monitoring.events.PY_START
            while not stop.is_set():
                gc.collect()
                for func in functions:
                    _quasar.discard(func)
                _quasar.reclaim_code()
                time.sleep(0.01)
                monitoring.use_tool_id(tool, "disturb")
                monitoring.register_callback(tool, monitoring.events.JUMP,
                                             lambda *event: None)
                monitoring.set_events(tool, watch)
                time.sleep(0.001)
                monitoring.set_events(tool, 0)
                monitoring.register_callback(tool, monitoring.events.JUMP, None)
                monitoring.free_tool_id(tool)
                threading.settrace_all_threads(lambda *event: None)
                threading.settrace_all_threads(None)
                for func in functions:
                    func.__code__ = func.__code__.replace()
                time.sleep(0.01)

        threads = [threading.Thread(target=work) for _ in range(3)]
        threads.append(threading.Thread(target=disturb))
        for thread in threads:
            thread.start()
        time.sleep(3)
        stop.set()
        for thread in threads:
            thread.join()
        assert not failures, failures
        stats = _quasar.stats()
        assert stats["compiled"] > 20 and stats["deopts"] > 20, stats
    """)


def test_recursion_through_a_compiled_loop_ends_in_recursionerror():
    _run("""
        from quasar import _quasar

        def down(w):
            i = 0
            while i < 2:
                i += 1
                w + 0

        class Again:
            def __add__(self, other):
                down(self)

        _quasar.activate(1)
        try:
            down(Again())
        except RecursionError:
            pass
        else:
            raise AssertionError("no limit")
    """)


def test_compiled_code_goes_on_after_fork():
    _run("""
        import os, warnings
        import quasar

        def total(n):
            s = i = 0
            while i < n:
                s += i
                i += 1
            return s

        def other(n):
            while n:
                n -= 1
            return n

        quasar.activate()
        assert total(10_000) == 49_995_000
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", DeprecationWarning)
            child = os.fork()
        if child == 0:
            # What was compiled before, and what gets compiled now.
            right = total(10_000) == 49_995_000 and other(10_000) == 0
            os._exit(0 if right else 1)
        assert os.waitpid(child, 0)[1] == 0
        assert total(10_000) == 49_995_000 and other(10_000) == 0
    """)


def test_hot_code_runs_while_the_interpreter_shuts_down():
    out = _run("""
        import atexit
        import quasar

        def total(n):
            s = i = 0
            while i < n:
                s += i
                i += 1
            return s

        class Late:
            def __del__(self):
                print("late", total(10_000))

        quasar.activate()
        atexit.register(lambda: print("exit", total(10_000)))
        keep = Late()
    """)
    assert out.split() == ["exit", "49995000", "late", "49995000"]
