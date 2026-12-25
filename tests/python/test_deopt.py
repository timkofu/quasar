"""Tests for handing compiled code back to the interpreter (deoptimization).

The hooks stand in for compiled code. deopt_on_call() swaps a function's
vectorcall: each call binds the arguments into a new frame, asks `state` where
compiled code would have got to, as (offset, locals, stack), and resumes the
interpreter there. deopt_frame() rewrites a frame the interpreter is running,
from a sys.monitoring callback, as a loop entered on the stack would leave.
"""

import dis
import gc
import sys
import threading
import traceback
import types

import pytest

from quasar import _quasar

NULL = _quasar.NULL
monitoring = sys.monitoring


def _offset(func, opname):
    """Returns the byte offset of the first `opname` instruction of `func`."""
    return next(
        i.offset for i in dis.get_instructions(func) if i.opname == opname
    )


def _after(func, opname):
    """Returns the byte offset following the first `opname` instruction."""
    instructions = list(dis.get_instructions(func))
    names = [i.opname for i in instructions]
    return instructions[names.index(opname) + 1].offset


def _start(func):
    """Returns the byte offset of the instruction after RESUME."""
    return _after(func, "RESUME")


def _locals(func, /, **values):
    """Builds the locals of a state: every slot NULL unless named."""
    code = func.__code__
    names = code.co_varnames
    names += tuple(n for n in code.co_cellvars if n not in names)
    names += code.co_freevars
    assert values.keys() <= set(names)
    return tuple(values.get(name, NULL) for name in names)


def _resume(func, offset, stack=(), /, **values):
    """Makes every call of `func` continue at `offset` with this state."""
    state = (offset, _locals(func, **values), stack)
    _quasar.deopt_on_call(func, lambda *args, **kwargs: state)


@pytest.fixture
def tool():
    """A sys.monitoring tool id, released with its events and callbacks."""
    tool_id = monitoring.DEBUGGER_ID
    monitoring.use_tool_id(tool_id, "quasar tests")
    yield tool_id
    monitoring.clear_tool_id(tool_id)
    monitoring.free_tool_id(tool_id)
    monitoring.restart_events()


def test_resumes_with_values_on_the_evaluation_stack():
    def scale(a, b):
        return a * (b + 1)

    # At `b + 1` the stack holds a, b and 1.
    _resume(scale, _offset(scale, "BINARY_OP"), (10, 5, 1))
    assert scale(0, 0) == 60


@pytest.mark.parametrize("virtual", [True, False])
def test_resumes_inside_a_for_loop(virtual):
    def total(items):
        s = 0
        for x in items:
            s += x
        return s

    # A list is looped over in place, with its index as a tagged integer on the
    # stack. Any other iterable is an iterator followed by NULL.
    items = [1, 2, 3, 4]
    stack = (
        (items, _quasar.tagged_int(2)) if virtual else (iter(items[2:]), NULL)
    )
    _resume(total, _offset(total, "FOR_ITER"), stack, items=items, s=100)
    assert total(items) == 107


def test_restores_cells_and_free_variables():
    def outer():
        y = 5

        def inner(a):
            def add():
                return a + y

            a += 1
            return add()

        return inner

    inner = outer()
    a = types.CellType(10)
    (y,) = inner.__closure__
    # This is past COPY_FREE_VARS and MAKE_CELL: the cells come from the state.
    _resume(inner, _start(inner), a=a, y=y)
    assert inner(0) == 16
    assert a.cell_contents == 11


def test_handlers_catch_what_the_resumed_code_raises():
    def lookup(table, key):
        prefix = "missing "
        try:
            return table[key]
        except KeyError as error:
            return prefix + error.args[0]

    offset = _offset(lookup, "LOAD_FAST_BORROW_LOAD_FAST_BORROW")
    _resume(lookup, offset, table={}, key="k", prefix="no ")
    assert lookup(None, None) == "no k"


def test_an_exception_can_be_delivered_to_a_handler():
    def lookup(table, key):
        prefix = "missing "
        try:
            return table[key]
        except KeyError as error:
            return prefix + error.args[0], sys.exception()

    # What the interpreter does when a covered instruction raises: cut the stack
    # to the handler's depth, push the exception and jump.
    entry = dis.Bytecode(lookup).exception_entries[0]
    assert (entry.depth, entry.lasti) == (0, False)
    error = KeyError("k")
    _resume(lookup, entry.target, (error,), prefix="no ")
    assert lookup({}, "k") == ("no k", error)


def test_exceptions_reach_the_caller_with_the_right_lines():
    def fail(x):
        y = x + 1
        z = y * 2
        raise ValueError(z)

    store_z = [
        i.offset for i in dis.get_instructions(fail) if i.opname == "STORE_FAST"
    ][1]
    _resume(fail, store_z, (7,))
    with pytest.raises(ValueError, match="7") as caught:
        fail(0)
    last = traceback.extract_tb(caught.value.__traceback__)[-1]
    assert (last.name, last.lineno) == (
        "fail",
        fail.__code__.co_firstlineno + 3,
    )


def test_frames_can_be_inspected():
    tag = "free"

    def report(a):
        def read():  # Makes `a` a cell.
            return a

        frame = sys._getframe()
        return frame.f_lineno, read(), frame.f_back.f_code, tag

    seen = []

    def state(a):
        # "Compiled code" is running: its frame already shows the arguments and
        # the free variables, and `a` is in a cell, as after a call.
        frame = sys._getframe(1)
        seen.append((frame.f_code, frame.f_lineno, dict(frame.f_locals)))
        cells = [r for r in gc.get_referrers(a) if type(r) is types.CellType]
        assert [cell.cell_contents for cell in cells] == [a]
        (tag,) = report.__closure__
        cell = types.CellType("restored")
        return _start(report), _locals(report, a=cell, tag=tag), ()

    _quasar.deopt_on_call(report, state)
    first = report.__code__.co_firstlineno
    here = sys._getframe().f_code
    assert report(["passed"]) == (first + 5, "restored", here, "free")
    assert seen == [(report.__code__, first, {"a": ["passed"], "tag": "free"})]


def test_binds_arguments_like_a_call():
    def gather(a, b=2, *rest, c, **extra):
        return a, b, rest, c, extra

    def state(*args, **kwargs):
        bound = sys._getframe(1).f_locals
        return _start(gather), _locals(gather, **bound), ()

    _quasar.deopt_on_call(gather, state)
    assert gather(1, c=3) == (1, 2, (), 3, {})
    assert gather(1, 4, 5, c=6, d=7) == (1, 4, (5,), 6, {"d": 7})
    # More arguments than the fixed buffer for them holds.
    assert gather(*range(12), c=0) == (0, 1, tuple(range(2, 12)), 0, {})
    with pytest.raises(TypeError, match="keyword-only argument"):
        gather(1)


def test_calls_made_by_resumed_code_deoptimize_too():
    calls = []

    def factorial(n):
        return 1 if n <= 1 else n * factorial(n - 1)

    def state(n):
        calls.append(n)
        (cell,) = factorial.__closure__
        return (
            _start(factorial),
            _locals(factorial, n=n, factorial=cell),
            (),
        )

    _quasar.deopt_on_call(factorial, state)
    assert factorial(5) == 120
    assert calls == [5, 4, 3, 2, 1]


def test_endless_recursion_raises():
    def down(n):
        return down(n + 1)

    def state(n):
        (cell,) = down.__closure__
        return _start(down), _locals(down, n=n, down=cell), ()

    _quasar.deopt_on_call(down, state)
    with pytest.raises(RecursionError):
        down(0)


def test_reference_counts_stay_balanced():
    def first(a, b):
        def unused():  # Makes `b` a cell.
            return b

        pair = [a, b]
        return pair[0]

    marker = object()
    _resume(
        first,
        _offset(first, "BUILD_LIST"),
        (marker, marker),
        a=marker,
        b=types.CellType(marker),
    )
    before = sys.getrefcount(marker)
    for _ in range(100):
        assert first(marker, marker) is marker
    assert sys.getrefcount(marker) == before


def test_errors_in_compiled_code_release_the_frame():
    def identity(a):
        return a

    marker = object()
    _quasar.deopt_on_call(identity, lambda a: 1 / 0)
    before = sys.getrefcount(marker)
    for _ in range(100):
        with pytest.raises(ZeroDivisionError):
            identity(marker)
    assert sys.getrefcount(marker) == before


@pytest.mark.parametrize(
    "state",
    [
        (4, (), ()),  # Too few locals.
        (4, (1,), (1,) * 99),  # Deeper than co_stacksize.
        (9999, (1,), ()),  # Past the end of the code.
        (3, (1,), ()),  # Inside an instruction.
    ],
)
def test_rejects_a_state_that_does_not_fit_the_frame(state):
    def identity(a):
        return a

    _quasar.deopt_on_call(identity, lambda a: state)
    with pytest.raises(ValueError, match="does not fit"):
        identity(1)


def test_generators_are_not_supported_yet():
    def numbers():
        yield 1

    with pytest.raises(TypeError, match="generator"):
        _quasar.deopt_on_call(numbers, lambda: None)


def test_monitoring_sees_resumed_code(tool):
    lines = []
    monitoring.register_callback(
        tool,
        monitoring.events.LINE,
        lambda code, line: lines.append((code.co_name, line)),
    )
    monitoring.set_events(tool, monitoring.events.LINE)
    # Compiled after monitoring started, so it is not instrumented yet. RESUME
    # would do that, and a resume in the middle of the code skips it.
    namespace = {}
    exec("def fresh():\n a = 1\n a += 1\n return a\n", namespace)
    fresh = namespace["fresh"]
    _resume(fresh, _offset(fresh, "LOAD_FAST_BORROW"), a=5)
    assert fresh() == 6
    # No event for line 3: the resume is in the middle of it.
    assert [line for name, line in lines if name == "fresh"] == [4]


# A loop is entered on its back edge, and a frame that is only starting on
# PY_START.
@pytest.mark.parametrize("event_name", ["JUMP", "PY_START"])
@pytest.mark.parametrize(
    "after,stack,expected",
    [
        # Back into the loop, over another list.
        ("GET_ITER", ([100, 200], _quasar.tagged_int(0)), 1300),
        # Past the loop, dropping what was on the stack.
        ("POP_ITER", (), 1000),
    ],
)
def test_a_running_frame_can_be_rewritten(
    tool, event_name, after, stack, expected
):
    def count(items):
        total = 0
        # Only the loop's stack entry holds this copy.
        for x in list(items):
            total += x
        return total

    class Number(int):
        pass

    def leave(code, *_):
        _quasar.deopt_frame(
            code, _after(count, after), _locals(count, total=1000), stack
        )
        return monitoring.DISABLE

    event = getattr(monitoring.events, event_name)
    monitoring.register_callback(tool, event, leave)
    monitoring.set_local_events(tool, count.__code__, event)
    one = Number(1)
    before = sys.getrefcount(one)
    assert count([one, 2, 3]) == expected
    # The exit released the copy, and `x`.
    assert sys.getrefcount(one) == before


def test_a_running_frame_is_only_rewritten_from_monitoring():
    with pytest.raises(RuntimeError, match="monitoring"):
        _quasar.deopt_frame(sys._getframe().f_code, 0, (), ())


def test_holds_up_on_four_threads_while_gc_runs(tool):
    def total(items):
        s = 0
        for x in items:
            s += x
        return s, _quasar.on_thread_bytecode(sys._getframe())

    def count(items):
        n = 0
        for x in items:
            n += x
        return n

    items = list(range(100))
    _resume(
        total,
        _offset(total, "FOR_ITER"),
        (items, _quasar.tagged_int(0)),
        items=items,
        s=0,
    )
    leave = _after(count, "POP_ITER")  # `return n`

    def on_jump(code, source, destination):
        _quasar.deopt_frame(code, leave, _locals(count, n=-1), ())

    monitoring.register_callback(tool, monitoring.events.JUMP, on_jump)
    monitoring.set_local_events(tool, count.__code__, monitoring.events.JUMP)

    results = []
    start = threading.Barrier(5)
    done = threading.Event()

    def work():
        start.wait()
        seen = {(total(items), count(items))}
        while not done.is_set():
            seen.add((total(items), count(items)))
        results.append(seen)

    workers = [threading.Thread(target=work) for _ in range(4)]
    for worker in workers:
        worker.start()
    start.wait()
    for _ in range(100):
        gc.collect()
    done.set()
    for worker in workers:
        worker.join()
    assert results == [{((4950, True), -1)}] * 4
