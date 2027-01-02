# Architecture rules

The design is summarized in the [README](../README.md). This file holds the
rules the implementation must follow and the reasons for them. Each comes from
CPython 3.15.3's source (free-threaded build) unless a link says otherwise, and
each is where a bug is most likely to appear. Change a rule only together with
the evidence that it no longer holds.

## What the interpreter gives us

**Type feedback is per thread.** The specializing interpreter rewrites bytecode
into typed forms with inline caches (type versions, dictionary-keys versions,
function versions). In the free-threaded build each thread executes its own copy
of a code object's bytecode (`co_tlbc`), created unspecialized, so what one
thread learned another has not (though a new thread inherits the copy of a
finished one). The compiler reads the triggering thread's copy, which needs no
stop-the-world: only the owner specializes it, and `sys.monitoring` rewrites
bytecode only with the world stopped. Reading another thread's copy, to merge
it in, would need one. The free-threaded specializer is also narrower than the GIL build's: some forms need
a uniquely referenced iterator or deferred reference counting on a descriptor,
and globals are not specialized while their dictionaries are locked. Annotations
are never consulted.

**Entry points.**

- *Calls:* `PyFunction_SetVectorcall`. The specializer refuses to emit
  `CALL_PY_*` for a non-default vectorcall, and the unspecialized `CALL`,
  `CALL_KW` and `CALL_FUNCTION_EX` paths require the default one before
  inlining. Each swap is a stop-the-world operation, so swap only when a
  function has been compiled, never at function creation. A compiled function
  borrows its arguments from the caller, as any callee reached through
  vectorcall does, so an argument it rebinds lives until the call returns,
  where the interpreter would free it at once. The price is the inlining: a call
  into compiled code takes the generic path, about 28 ns more than an inlined
  one (3.15.3t), and property getters and `__getitem__` are no longer inlined
  either. So a hot function is compiled, and its calls sent there, only if it
  has a loop, whose rounds can repay that. Under `sys.monitoring` such a call is
  reported like a call to C, with `C_RETURN`, as CPython tells the two apart by
  the vectorcall.
- *Running frames:* a `sys.monitoring` callback on `JUMP`, `PY_START` or
  `PY_RESUME` can run native code on the monitored frame, set
  `frame->instr_ptr` and return; the interpreter continues there. Enabling
  events instruments frames that are already running. Offsets are relative to
  the thread's own bytecode (`_PyFrame_GetBytecode`). Quasar enters a hot loop
  at its header this way, with the values already in the frame. However the
  compiled code leaves, the callback returns and the interpreter goes on where
  the frame says: after a return, at the `RETURN_VALUE` that takes the value off
  the stack.
- Quasar's tool id is `sys.monitoring.OPTIMIZER_ID`. Higher ids are called
  first, so it runs before debuggers and coverage tools.

**Hot detection** counts `PY_START` and backward `JUMP` events in one shared
table of atomic counters. A hot site is compiled. The events of a function
entry, and of anything refused, then return `DISABLE`, which bounds the shared
writes; a compiled loop stays counted, so that a frame back in the interpreter
can move into it again. `DISABLE` on a jump stops the world (about 4 ms per
location with four busy threads on 2 cores), so forward jumps, which raise the
same event, are counted too and disabled only when hot. Events that extensions
fire through the C API are disabled and ignored. It was chosen over periodic stop-the-world stack
sampling by measurement (3.15.3t, 2 cores): about 23 ns per counted event and
none after disabling, against pauses of 3 to 4 ms per sample once busy threads
and the sampler outnumbered the cores. A disabled location stays disabled
across `free_tool_id()`; only `sys.monitoring.restart_events()` re-arms it.
Being a monitoring tool shows: code that expects none finds one, and `pdb` stops
a line later after `set_trace()`, as it does under any tool that watches
`PY_START`, `JUMP` or `LINE`.

**Events are off inside a callback.** CPython raises `tstate->tracing` while a
callback runs, so code run from the callback would hide its callees from
debuggers, coverage and our own counters. It also sets `what_event`, which lets
code move a frame by assigning `f_lineno`. Lowering the one and clearing the
other around the compiled run makes it behave as if entered by the interpreter
(checked on 3.15.3t). This is private state: keep the manipulation in one place
and test it on every 3.15.x. With another monitoring tool active, do not enter
by on-stack replacement at all.

**Invalidation inputs.** Watchers exist for dictionaries, types, functions,
code (create and destroy) and contexts. None exists for `__class__`
reassignment ([PEP 853 discussion](https://discuss.python.org/t/110671)).
The interpreter re-checks its guards on every execution; so do we. A guard may
be dropped only when a watcher, a stop-the-world and an "am I still valid"
check after every safepoint together cover it.

## Rules for compiled code

1. **GC visibility.** The free-threaded GC finds deferred references only by
   walking each thread's frames (`localsplus` up to `stackpointer`) and
   `c_stack_refs` (`gc_visit_thread_stacks`, `Python/gc_free_threading.c`). A
   live reference held only in a register or native stack slot across a
   safepoint is a use-after-free. Spill to the `_PyInterpreterFrame` and set
   `stackpointer` before anything that can collect, run Python or block.
2. **Safepoints.** Poll `tstate->eval_breaker` at entry, on every back-edge and
   before returning, and call `_Py_HandlePending`. A loop without a poll hangs
   every stop-the-world. One comparison, of `eval_breaker` with the
   instrumentation version last seen with no tool watching, covers pending
   requests and newly enabled instrumentation. Events set on one code object
   change no version, so they are read from it. Compiled code raises no events:
   it also checks both after anything that can run Python code, and leaves for
   the interpreter at the next bytecode boundary once a tool watches.
3. **No shared writes on hot paths.** Reference counting is biased, deferred,
   immortal or per-thread (`_Py_THREAD_INCREF_OBJECT` for heap types and code).
   [CinderX PR #216](https://github.com/facebookincubator/cinderx/pull/216)
   measured per-call atomic counting of the code object at 0.32x throughput on
   two threads, against 1.95x with a deferred reference.
4. **Lock discipline.** A plain mutex held across a call that can detach for
   stop-the-world hangs the process (same PR). Use `PyMutex`, or hold nothing.
5. **Guard and action are one atomic step.** Another thread can mutate between
   a check and its use. Copy the matching micro-op in `Python/bytecodes.c`:
   loads use try-incref-and-compare (`_LOAD_ATTR_INSTANCE_VALUE`); writes lock
   the object, re-check, and unlock before any decref. Do not invent protocols.
6. **A decref can run any Python code** (finalizers). Afterwards re-check
   validity unless the type has no finalizer (exact `int`, `float`, `str`).
7. **Lazy imports (PEP 810).** A global may be a lazy proxy. The specializer
   will not cache one, and neither may we.
8. **Frame pointers (PEP 831, on by default).** Reserve `rbp` in generated code
   so profilers and unwinders keep working.
9. **Python semantics.** Integers are unbounded, so check for overflow; never
   re-box an unchanged value (it breaks `is`); keep the recursion and C-stack
   checks.
10. **Symbols.** CPython is built with `-fvisibility=hidden`. Exported and
    usable: `_PyEval_StopTheWorld`, `_PyType_LookupRefAndVersion`,
    `_PyCode_GetTLBC`, frame push and pop, `_PyEval_EvalFrameDefault`,
    `_Py_Instrument`. Not exported: `_PyType_LookupStackRefAndVersion`,
    `_PyObject_GC_Link`, `_PyMem_FreeDelayed`, `_Py_qsbr_advance`. Code
    reclamation is therefore ours to build. Re-check with `nm -D` on every
    3.15.x.

## The compiler's IR

`co_code` becomes basic blocks of SSA instructions, and one invariant keeps the
first tier simple: the live values of a block are the frame's operand stack, in
the interpreter's order. Every value has a home the garbage collector already
walks, edges need no moves, and the interpreter can take over at a bytecode
boundary with nothing to rebuild. What the builder does not understand it
refuses, so the code stays interpreted. A verifier checks what code generation
relies on, including that every loop passes a periodic check.

Compiling is meant to be cheap in memory as well as time. Each compilation has
one arena, freed in one step. Instructions and blocks are contiguous arrays
that refer to each other by 32-bit index, what is known about them goes into
arrays rather than hash maps, and one table says what each operation takes and
leaves. The work runs detached from the interpreter, and the machine code goes
into a cache whose byte limit comes from the machine's memory.

## The machine

The hardware is read once, at `activate()` (`src/hardware.h`): the CPU's vector
and register extensions that the kernel saves, the caches, the CPUs and memory
this process may use (affinity and cgroup limits) and, where udev or the EDAC
driver publishes them, the kind and speed of RAM. Nothing needs privileges.
Whatever is sized or chosen by the hardware takes it from there:

| Read | Decides |
|---|---|
| Memory the process may use | how much code is kept before old code must be reclaimed |
| Vector width and registers (AVX2, AVX-512, APX) | vectorized loops and register allocation (not yet written) |
| L1, L2 and L3 | how far to inline and unroll, and how loops over data are blocked (not yet written) |
| CPUs | how many compiler threads run beside the program (not yet written) |

The clock and the kind of RAM are reported and decide nothing: neither changes
which instructions run best.

## Code lifecycle

1. Published code is immutable. Inline caches are data: an immutable record
   behind one pointer, swapped atomically, frozen once megamorphic.
2. Code memory is a dual-mapped `memfd` (a writable and an executable view of
   the same pages), from AsmJit's allocator. There is no `mprotect` flipping,
   whose TLB shootdowns hit every thread. Freed memory is filled with `int3`.
3. Call `membarrier` with `SYNC_CORE` before publishing: on a strict reading of
   the Intel and AMD manuals a thread must serialize its instruction stream
   after code is written under it
   ([discussion](https://lore.kernel.org/lkml/CALCETrV_0+1S6PTxY20ex5au8oNz5TVxn+HXvxta-ZVv03nckQ@mail.gmail.com/)).
4. Each entry into compiled code is recorded on its thread (`Activation`, two
   thread-local writes). A retired block is freed only during a stop-the-world
   that finds it in no thread's record. Interpreter frames cannot answer this:
   the evaluator unlinks a resumed frame and then drops its references, which
   can reach a safepoint while the compiled caller has yet to be returned to,
   and a frame does not say which version of the code it entered.
5. The two views stay shared across `fork()`. From a fork on, parent and child
   never write or free the pages that existed before it, and each allocates its
   own.
6. Replacing a function's code is one atomic store: its vectorcall stays, so
   recompiling stops no thread. Invalidation empties that slot, restores the
   vectorcall and sets the code's invalid flag. Running code checks the flag at
   safepoints, after calls and after decrefs that could run finalizers.
7. Every compiled activation has a real `_PyInterpreterFrame`, in the state a
   call leaves it in at `RESUME`: arguments bound, cells made, free variables
   copied. Its `instr_ptr` must be past the instructions before `RESUME`, or
   `sys._getframe()` and tracebacks skip it. Deoptimization stores every new
   value before releasing any old one (a decref can run any code) and sets
   `instr_ptr` and `stackpointer`. A frame entered from a monitoring callback
   then just returns. A frame entered by vectorcall has skipped `RESUME`, so
   deoptimization does that work: it moves the frame to this thread's bytecode
   copy and instruments stale code. It then unlinks the frame from
   `tstate->current_frame` and calls `_PyEval_EvalFrame` (the default
   evaluator, or a PEP 523 one), which links it again. That call counts the
   frame against the recursion limit, so compiled code that counted it must
   give the count back first. The interpreter raises a line event when the next
   instruction is on another line than the one before, and a frame handed over
   in the middle has no instruction before, so compiled code says which ran last
   and the event is raised for it (`_Py_call_instrumentation_line`).
8. Never compile while attached to the interpreter, and never hold a plain
   mutex across a call that can detach.
9. What is kept per code object (a record) sits in a map of ours
   (`src/pointer_map.h`), read without a lock, and a code watcher drops it when
   the code goes. Not in `co_extra`: CPython will not give a code object that
   carries extra data to another interpreter, and calls the free function of
   every `co_extra` user on it. A thread is in the map only between two of its
   safepoints, so a table that was outgrown is freed after a stop-the-world.

## Testing and measurement

- **Layers.** Code that does not need an interpreter (IR, passes, register
  allocation, encoding) must not include `Python.h`, so GoogleTest can exercise
  it directly. Everything that touches frames, GC, deoptimization or hooks is
  tested through pytest in a real interpreter.
- **Differential.** Run CPython's test suite and generated programs with and
  without the JIT and compare. Run the suite also with a monitoring tool that
  does nothing in place of the JIT: what fails both ways is what CPython does
  under any tool.
- **Stress modes, from the first compiler milestone:** compile on first use,
  fail every guard (until there are guards: deoptimize at one bytecode
  boundary after another), a hostile thread running `gc.collect()`, turning
  monitoring tools on and off, replacing `__code__` and, once code depends on
  them, mutating types and globals, forced invalidation. An IR verifier runs
  after every pass.
- **Sanitizers.** ASan, UBSan and the integer checks run on every commit, also
  against a debug CPython for its frame assertions. TSan needs a CPython built
  with it and cannot see generated code; a test mode that emits `__tsan_*`
  calls is worth considering.
- **Scaling.** Report throughput(N threads) / throughput(1 thread) next to the
  interpreter's, and fail CI if the JIT scales worse. Benchmarks: pyperformance,
  `Tools/ftscalingbench`, and our own.
- **Profiling.** `PyUnstable_WritePerfMapEntry`, with `rbp` reserved.

## Open questions

- CPU baseline: whether to require a minimum x64 level (for example AVX2 and
  BMI2) and refuse to activate below it.
- Whether a baseline template tier is ever needed (see the README).
