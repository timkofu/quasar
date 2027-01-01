"""Tests for the import and activation contract of the quasar package."""

import os
import subprocess
import sys
import textwrap


def _run_python(code, **env):
    """Runs `code` in a fresh interpreter and returns the CompletedProcess.

    PYTHON_GIL is removed from the inherited environment first: if it were set
    to 0, the interpreter would ignore extension modules that fail to declare
    free-threading support, and the GIL test below could not fail.
    """
    child_env = {k: v for k, v in os.environ.items() if k != "PYTHON_GIL"}
    child_env.update(env)
    # -W error turns the RuntimeWarning that CPython emits when an extension
    # re-enables the GIL into an ImportError, which is easier to read.
    return subprocess.run(
        [sys.executable, "-W", "error", "-c", textwrap.dedent(code)],
        env=child_env,
        capture_output=True,
        text=True,
        check=False,
    )


def test_a_32_bit_interpreter_is_refused():
    # The refusal has to be Quasar's own, raised before the extension module is
    # loaded. sys.maxsize is how an interpreter's word size is told.
    result = _run_python("""
        import sys
        sys.maxsize = 2**31 - 1
        import quasar
    """)
    assert result.returncode != 0
    assert "64-bit" in result.stderr


def test_import_keeps_gil_disabled():
    # The whole point of Quasar is free threading. If _quasar stops declaring
    # Py_MOD_GIL_NOT_USED, importing it silently turns the GIL back on.
    result = _run_python("""
        import quasar, sys
        print(sys._is_gil_enabled())
    """)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "False"


# Activation lasts as long as the process, so each of these runs in one of its
# own.
def test_activate_is_idempotent():
    result = _run_python("""
        import quasar
        quasar.activate()
        quasar.activate()
        print(quasar._quasar.is_active())
    """)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "True"


def test_activate_needs_the_monitoring_id_of_an_optimizer():
    result = _run_python("""
        import sys
        import quasar
        monitoring = sys.monitoring
        monitoring.use_tool_id(monitoring.OPTIMIZER_ID, "another")
        try:
            quasar.activate()
        except ValueError:
            print("refused", quasar._quasar.is_active())
        monitoring.free_tool_id(monitoring.OPTIMIZER_ID)
        quasar.activate()
        print(quasar._quasar.is_active())
    """)
    assert result.returncode == 0, result.stderr
    assert result.stdout.split() == ["refused", "False", "True"]


def test_activate_refuses_to_run_with_the_gil():
    result = _run_python(
        """
        import quasar
        try:
            quasar.activate()
        except RuntimeError:
            print("refused", quasar._quasar.is_active())
        """,
        PYTHON_GIL="1",
    )
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "refused False"
