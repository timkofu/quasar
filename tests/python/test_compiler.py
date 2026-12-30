"""Compiled code behaves as the interpreter does.

Each random program is built twice, one copy is compiled, and both are run on
their own copies of the same arguments. Everything that can be seen is compared:
the result or the exception with its traceback, when objects are finalized, and
the locals and position of the frame wherever the program lets a probe look.
"""

import gc
import random
import signal
import sys
import threading
import time
import warnings

import pytest

from quasar import _quasar

PARAMETERS = ("a", "b", "c")
TARGETS = PARAMETERS + ("v", "w", "x")
CONSTANTS = (
    "None True False 0 1 2 -1 7 256 257 1000000000000000000000 1.5 -0.0 "
    "'ab' '' (1,2)"
).split()
monitoring = sys.monitoring


class Probe:
    """Records what a frame looks like when the program hands it a value."""

    def __init__(self):
        self.seen = []

    def __repr__(self):
        return "Probe()"

    def __matmul__(self, other):
        frame = sys._getframe(1)
        self.seen.append(
            (frame.f_lineno, frame.f_lasti, _locals(frame), _describe(other))
        )
        return other


class Noisy:
    """Says when it is finalized."""

    def __init__(self, log):
        self.log = log

    def __repr__(self):
        return "Noisy()"

    def __del__(self):
        self.log.append("finalized")


class Odd:
    """Operators that return odd things or raise, so error paths run too."""

    __hash__ = None

    def __init__(self, log):
        self.log = log

    def __repr__(self):
        return "Odd()"

    def __bool__(self):
        raise ValueError("no truth")

    def __add__(self, other):
        return "added"

    def __radd__(self, other):
        return other

    def __mul__(self, other):
        return Noisy(self.log)

    def __lt__(self, other):
        return self

    def __gt__(self, other):
        return 1

    def __eq__(self, other):
        return "equal"

    def __neg__(self):
        return Noisy(self.log)

    def __invert__(self):
        raise KeyError("invert")

    def __getitem__(self, key):
        return key


# Each call makes a value of its own: the programs may change it.
VALUES = (
    *(
        lambda log, value=value: value
        for value in (-6, -1, 0, 1, 2, 5, 255, 257, 10**20, 0.0, -1.5)
    ),
    *(lambda log, value=value: value for value in ("", "ab", (3,), None)),
    lambda log: float("inf"),
    lambda log: float("nan"),
    lambda log: True,
    lambda log: False,
    lambda log: [],
    lambda log: [1, 2],
    lambda log: {0: "x", 1: 2},
    Noisy,
    Odd,
)


def _describe(value):
    return f"{type(value).__name__}:{value!r}"


def _locals(frame):
    return tuple(
        sorted(
            (name, _describe(value))
            for name, value in frame.f_locals.items()
            if name != "p"
        )
    )


def _run(func, values):
    """Calls func on fresh arguments; returns everything that can be seen."""
    probe = Probe()
    # Held here for the whole call. The interpreter hands the callee the
    # caller's references, so a rebound argument dies at once; compiled code is
    # called like C calls Python and only borrows them.
    arguments = [make(probe.seen) for make in values]
    try:
        result = func(*arguments, probe)
    except Exception as error:
        entries = []
        step = error.__traceback__.tb_next
        while step is not None:
            frame = step.tb_frame
            entries.append(
                (
                    frame.f_code.co_name,
                    step.tb_lineno,
                    step.tb_lasti,
                    _locals(frame) if frame.f_code.co_name == "f" else (),
                )
            )
            step = step.tb_next
        outcome = ("raised", _describe(error), entries)
        del error, step, frame
    else:
        outcome = ("returned", _describe(result))
        del result
    return outcome, probe.seen


def _build(source):
    namespace = {}
    with warnings.catch_warnings():
        # "is" with a literal is as good a case as any other.
        warnings.simplefilter("ignore", SyntaxWarning)
        exec(source, namespace)
    return namespace["f"]


class Programs:
    """Random functions using what the compiler supports."""

    def __init__(self, rng):
        self.rng = rng

    def source(self):
        lines = ["def f(a, b, c, p):", "    fuel = 4"]
        for name in ("v", "w", "x"):
            if self.rng.random() < 0.7:
                lines.append(f"    {name} = {self.expr(1)}")
        lines += self.block(depth=2, in_loop=False, indent="    ")
        lines.append(f"    return p @ {self.name()}")
        # Never runs; it makes the names locals whatever else the program does.
        lines.append("    v = w = x = 0")
        return "\n".join(lines)

    def name(self):
        return self.rng.choice(TARGETS)

    def atom(self):
        if self.rng.random() < 0.7:
            return self.name()
        return self.rng.choice(CONSTANTS)

    def expr(self, depth):
        if depth <= 0 or self.rng.random() < 0.3:
            return self.atom()
        first = self.expr(depth - 1)
        second = self.expr(depth - 1)
        third = self.atom()
        small = self.rng.randrange(4)
        operator = self.rng.choice(("+", "-", "&", "|", "^", "//", "%", "/"))
        compare = self.rng.choice(("==", "!=", "<", "<=", ">", ">="))
        return self.rng.choice(
            (
                f"({first} {operator} {second})",
                f"({first} {compare} {second})",
                f"({first} * {small})",
                f"(2 ** ({first} & 7))",
                f"({first} << {small})",
                f"({first} >> {small})",
                f"({first} @ {second})",
                f"{self.name()}[{second}]",
                f"(-{first})",
                f"(+{first})",
                f"(~{first})",
                f"(not {first})",
                f"({first} < {second} < {third})",
                f"({first} is {second})",
                f"({first} is not None)",
                f"({first} and {second})",
                f"({first} or {second})",
                f"({first} if {second} else {third})",
                f"(p @ {first})",
            )
        )

    def condition(self):
        first = self.expr(1)
        second = self.atom()
        compare = self.rng.choice(("==", "!=", "<", "<=", ">", ">="))
        return self.rng.choice(
            (
                first,
                f"{first} {compare} {second}",
                f"not {first}",
                f"{first} is None",
                f"{first} is not None",
                f"{first} and {second}",
                f"{first} or {second}",
                f"0 < {first} < {second}",
            )
        )

    def statement(self, depth, in_loop, indent):
        kind = self.rng.randrange(14 if depth > 0 else 9)
        target, other = self.name(), self.name()
        inner = indent + "    "
        if kind == 0:
            operator = self.rng.choice(("+", "-", "&", "|", "^", "//", "%"))
            return [f"{indent}{target} {operator}= {self.expr(1)}"]
        if kind == 1:
            return [f"{indent}{target}, {other} = {other}, {target}"]
        if kind == 2:
            return [f"{indent}{target} = {other} = {self.expr(2)}"]
        if kind == 3:
            return [f"{indent}p @ {self.expr(2)}"]
        if kind == 4:
            return [f"{indent}{target} += {self.rng.choice((target, other))}"]
        if kind == 5 and in_loop:
            return [
                f"{indent}if {self.condition()}:",
                f"{inner}{self.rng.choice(('break', 'continue'))}",
            ]
        if kind == 6:
            return [
                f"{indent}if {self.condition()}:",
                f"{inner}return {self.expr(2)}",
            ]
        if kind < 9:
            return [f"{indent}{target} = {self.expr(3)}"]
        if kind < 12:
            lines = [f"{indent}if {self.condition()}:"]
            lines += self.block(depth - 1, in_loop, inner)
            if self.rng.random() < 0.5:
                lines.append(f"{indent}else:")
                lines += self.block(depth - 1, in_loop, inner)
            return lines
        guard = self.rng.choice(("", f" and ({self.condition()})"))
        return [
            f"{indent}while fuel{guard}:",
            f"{inner}fuel -= 1",
            *self.block(depth - 1, True, inner),
        ]

    def block(self, depth, in_loop, indent):
        lines = []
        for _ in range(self.rng.randint(1, 4)):
            lines += self.statement(depth, in_loop, indent)
        return lines


@pytest.mark.filterwarnings("ignore:Bitwise inversion:DeprecationWarning")
@pytest.mark.parametrize("batch", range(8))
def test_random_programs_behave_as_interpreted(batch):
    deopts = _quasar.stats()["deopts"]
    for seed in range(batch * 100, (batch + 1) * 100):
        rng = random.Random(seed)
        source = Programs(rng).source()
        interpreted = _build(source)
        compiled = _build(source)
        calls = [rng.choices(VALUES, k=len(PARAMETERS)) for _ in range(4)]
        expected = [_run(interpreted, values) for values in calls]
        _quasar.compile(compiled)
        for values, want in zip(calls, expected, strict=True):
            assert _run(compiled, values) == want, f"seed {seed}\n{source}"
        # The same again, handing over to the interpreter somewhere inside.
        for values, want in zip(calls, expected, strict=True):
            _quasar.compile(compiled, rng.randrange(1, 30))
            assert _run(compiled, values) == want, f"seed {seed}\n{source}"
        _quasar.reclaim_code()
    # Compiled code did run, and was left in the middle of a good many calls.
    assert _quasar.stats()["deopts"] - deopts > 100


def test_wide_operands_and_long_jumps_are_read_right():
    # Past 256, constants, locals and jumps need EXTENDED_ARG.
    lines = ["def f(a, n):"]
    lines += [f"    x{i} = {i}.5" for i in range(300)]
    lines += ["    while n:", "        if n > 0:"]
    lines += [f"            a += x{i}" for i in range(300)]
    # A store followed by a load on one line is a single instruction.
    lines += ["        n -= 1; a = a", "    return a"]
    source = "\n".join(lines)
    interpreted = _build(source)
    compiled = _build(source)
    want = interpreted(1, 3)
    _quasar.compile(compiled)
    assert compiled(1, 3) == want
    for deopt_after in (1, 700, 1500, 2500):
        _quasar.compile(compiled, deopt_after)
        deopts = _quasar.stats()["deopts"]
        assert compiled(1, 3) == want, deopt_after
        assert _quasar.stats()["deopts"] == deopts + 1, deopt_after


CALLS = [
    ((), {}),
    ((1,), {}),
    ((1, 2), {}),
    ((1, 2, 3), {}),
    ((1, 2, 3, 4, 5), {}),
    ((), {"a": 1}),
    ((), {"b": 2, "a": 1}),
    ((1,), {"a": 1}),
    ((1,), {"c": 3}),
    ((1,), {"d": 4}),
    ((1, 2), {"z": 0}),
]


@pytest.mark.parametrize(
    "signature",
    [
        "a",
        "a, b=2",
        "a, b=2, *, c=3",
        "a, *, c",
        "a, /, b=2",
        "a, *b",
        "a, **d",
        "a=1, *b, c=3, **d",
    ],
)
def test_arguments_bind_as_they_do_for_the_interpreter(signature):
    source = f"def f({signature}):\n    return a + a"
    interpreted = _build(source)
    compiled = _build(source)
    _quasar.compile(compiled)

    def outcome(func, args, kwargs):
        try:
            return "returned", func(*args, **kwargs)
        except TypeError as error:
            return "raised", str(error)

    for args, kwargs in CALLS:
        assert outcome(compiled, args, kwargs) == outcome(
            interpreted, args, kwargs
        ), (args, kwargs)


@pytest.mark.skipif(
    hasattr(sys, "gettotalrefcount"),
    reason="the debug allocator copies a str to resize it",
)
def test_a_str_that_only_a_local_holds_is_appended_to_in_place():
    source = (
        "def f(part, n):\n"
        "    text = ''\n"
        "    while n:\n"
        "        text += part\n"
        "        n -= 1\n"
        "    return text\n"
    )
    interpreted = _build(source)
    compiled = _build(source)
    _quasar.compile(compiled)

    def timed(func):
        started = time.perf_counter()
        assert func("xyz", 200_000) == "xyz" * 200_000
        return time.perf_counter() - started

    # Copying the str each time would move tens of gigabytes.
    usual = timed(interpreted)
    assert timed(compiled) < 10 * usual + 0.5


def test_a_str_can_be_appended_to_itself():
    def double(text, n):
        while n:
            text += text
            n -= 1
        return text

    _quasar.compile(double)
    part = "ab" * 50
    assert double(part, 6) == part * 64
    assert part == "ab" * 50


@pytest.mark.parametrize("deopt_after", [0, 1, 7, 40])
def test_compiled_code_returns_every_reference(deopt_after):
    def churn(x, y, items, n):
        total = x
        while n:
            total = total + y
            kept, total = total, -total
            total = -total
            if kept is not x and not kept < x:
                total += items[0]
            n -= 1
        return total

    values = (float("1.5"), float("2.5"), [float("3.5")])
    tracked = (*values, values[2][0])
    _quasar.compile(churn, deopt_after)
    before = [sys.getrefcount(value) for value in tracked]
    for _ in range(100):
        churn(*values, 10)
    assert [sys.getrefcount(value) for value in tracked] == before


def test_an_operator_can_write_the_locals_of_compiled_code():
    class Writer:
        def __add__(self, other):
            sys._getframe(1).f_locals["x"] = 100
            return 1

    def f(w, x):
        y = w + 0
        return x + y

    _quasar.compile(f)
    assert f(Writer(), 5) == 101


@pytest.mark.parametrize("local", [False, True], ids=["all code", "this code"])
def test_a_tool_that_starts_watching_gets_every_event(local):
    tool = monitoring.DEBUGGER_ID
    events = monitoring.events
    source = (
        "def f(w, n):\n"
        "    x = w + 0\n"
        "    y = x + 1\n"
        "    while n:\n"
        "        n -= 1\n"
        "        y = y + x\n"
        "    return y\n"
    )

    def watch(func):
        seen = []

        def on_line(code, line):
            if code is func.__code__:
                seen.append(("line", line))

        def on_return(code, offset, value):
            if code is func.__code__:
                seen.append(("return", offset, value))

        class Starts:
            def __add__(self, other):
                monitoring.use_tool_id(tool, "test")
                monitoring.register_callback(tool, events.LINE, on_line)
                monitoring.register_callback(tool, events.PY_RETURN, on_return)
                mask = events.LINE | events.PY_RETURN
                if local:
                    monitoring.set_local_events(tool, func.__code__, mask)
                else:
                    monitoring.set_events(tool, mask)
                return 1

        try:
            seen.append(("result", func(Starts(), 3)))
        finally:
            monitoring.set_events(tool, 0)
            monitoring.set_local_events(tool, func.__code__, 0)
            monitoring.register_callback(tool, events.LINE, None)
            monitoring.register_callback(tool, events.PY_RETURN, None)
            monitoring.free_tool_id(tool)
        return seen

    interpreted = _build(source)
    compiled = _build(source)
    _quasar.compile(compiled)
    expected = watch(interpreted)
    assert ("line", 3) in expected
    deopts = _quasar.stats()["deopts"]
    assert watch(compiled) == expected
    assert _quasar.stats()["deopts"] == deopts + 1
    # Nothing watches any more, so compiled code runs again.
    assert compiled(1, 3) == interpreted(1, 3)
    assert _quasar.stats()["deopts"] == deopts + 1


def test_a_debugger_can_start_tracing_a_compiled_frame():
    def watch(func):
        seen = []

        def trace(frame, event, arg):
            if frame.f_code is func.__code__:
                seen.append((event, frame.f_lineno))
            return trace

        class Starts:
            def __add__(self, other):
                sys._getframe(1).f_trace = trace
                sys.settrace(trace)
                return 1

        previous = sys.gettrace()
        try:
            func(Starts())
        finally:
            sys.settrace(previous)
        return seen

    source = "def f(w):\n    x = w + 0\n    y = x + 1\n    return y\n"
    interpreted = _build(source)
    compiled = _build(source)
    _quasar.compile(compiled)
    expected = watch(interpreted)
    assert ("line", 3) in expected
    assert watch(compiled) == expected


def test_recursion_through_an_operator_ends_in_recursion_error():
    class Again:
        depth = 0

        def __add__(self, other):
            Again.depth += 1
            return add(self, other)

    def add(x, y):
        return x + y

    _quasar.compile(add)
    for _ in range(2):  # what the first one used up was given back
        Again.depth = 0
        with pytest.raises(RecursionError):
            add(Again(), 1)
        assert Again.depth > 100
    assert add(1, 2) == 3


def test_a_compiled_loop_lets_the_world_stop():
    def spin(flag, i):
        while flag[0]:
            i += 1
        return i

    _quasar.compile(spin)
    flag = [True]
    worker = threading.Thread(target=spin, args=(flag, 0))
    worker.start()
    try:
        for _ in range(20):
            gc.collect()  # stops every thread
    finally:
        flag[0] = False
        worker.join()


def test_a_signal_handler_can_raise_out_of_a_compiled_loop():
    class Interrupt(Exception):
        pass

    def interrupt(signum, frame):
        raise Interrupt(frame.f_code.co_name)

    def spin(n):
        while n:
            pass
        return n

    _quasar.compile(spin)
    previous = signal.signal(signal.SIGALRM, interrupt)
    try:
        signal.setitimer(signal.ITIMER_REAL, 0.05)
        with pytest.raises(Interrupt, match="spin"):
            spin(1)
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, previous)


def test_threads_compiling_and_calling_the_same_code_agree():
    def total(n, step):
        s = 0
        while n:
            s += step
            n -= 1
        return s

    start = threading.Barrier(4)
    failures = []

    def work(worker):
        start.wait()
        for round_ in range(200):
            try:
                _quasar.compile(total, (round_ % 3) * (worker + round_) % 50)
            except RuntimeError as error:
                if "another thread" not in str(error):
                    failures.append(str(error))
            if total(20, worker) != 20 * worker:
                failures.append((worker, round_))
            if worker == 0:
                _quasar.reclaim_code()

    workers = [threading.Thread(target=work, args=(i,)) for i in range(4)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    assert not failures


def _a_generator(a):
    yield a


def _a_closure(a):
    def inner():
        return a

    return inner


def _a_handler(a):
    try:
        return a + a
    except TypeError:
        return 0


def _a_global(a):
    return len(a)


def _a_for_loop(a):
    for _item in a:
        pass


def _an_attribute(a):
    return a.__class__


@pytest.mark.parametrize(
    ("func", "reason"),
    [
        (_a_generator, "generator"),
        (_a_closure, "cell or free"),
        (_a_handler, "exception handlers"),
        (_a_global, "unsupported instruction: LOAD_GLOBAL at offset"),
        (_a_for_loop, "unsupported instruction: GET_ITER at offset"),
        (_an_attribute, "unsupported instruction: LOAD_ATTR at offset"),
    ],
)
def test_what_is_not_supported_is_refused_with_the_reason(func, reason):
    refused = _quasar.stats()["refused"]
    for _ in range(2):  # the answer is remembered, and counted once
        with pytest.raises(RuntimeError, match=reason):
            _quasar.compile(func)
    assert _quasar.stats()["refused"] <= refused + 1
    assert func((1,)) is not NotImplemented
