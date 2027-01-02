# Quasar

[![ci](https://github.com/timkofu/quasar/actions/workflows/ci.yml/badge.svg)](https://github.com/timkofu/quasar/actions/workflows/ci.yml)

A JIT compiler for free-threaded CPython 3.15 on x64 Linux.

```python
import quasar

quasar.activate()  # from here on, hot code is compiled to native code
```

> **Status: pre-alpha.** `activate()` compiles hot loops, and the functions that
> hold them, when they use only local variables, constants, operators, branches
> and `while` loops; the rest stays interpreted. Compiled code does not specialize on types yet and is
> slower than the interpreter's, so activating Quasar speeds nothing up yet.
> There is no stable release. See the [roadmap](#roadmap).

## Benchmarks

What Quasar compiles today, timed against the same interpreter without it by
[`benchmarks/run.py`](benchmarks/run.py). Speed-up is CPython's time over
Quasar's: below 1x, Quasar is the slower.

| Benchmark | CPython 3.15.3t | With Quasar | Speed-up |
|---|--:|--:|--:|
| Collatz steps (integer loop) | 148.8 ms | 152.9 ms | 0.97x |
| Mandelbrot set (float loop) | 127.3 ms | 160.2 ms | 0.79x |

Best of 25 calls on an Intel Xeon at 2.30 GHz.

## Scope

Quasar is narrow on purpose:

- **CPython 3.15, free-threaded build** (`python3.15t`). Newer versions come
  after v0.1 works.
- **x64 Linux, kernel 7.x.** 64-bit only. Nothing else is supported or planned.
- **Stock interpreter.** Quasar is an extension module: no CPython fork and no
  copy of the interpreter.
- **No trust in type hints.** They can be wrong. Quasar compiles what the
  running program actually does and guards it.

The narrowness is the point. One Python version, one instruction set and one OS
let the compiler build CPython's object layout, frame layout and
reference-counting protocol into the generated code, where a portable JIT has to
call generic helpers.

## How it works

```
 Python program (unchanged)
        |
        v
 tier 0: CPython's specializing interpreter
   runs everything, collects type feedback, and is the fallback for any code
   Quasar does not compile or no longer trusts          <-----------+
        |  a function or loop gets hot (sys.monitoring counters)    |
        v                                                           |
 snapshot, on the thread that got hot:                                  |
   bytecode, this thread's inline caches, versions of what the      |
   code depends on; watchers armed                                  |
        |                                                           |
        v  background thread, detached from the interpreter         |
 SSA control-flow-graph IR -> speculate on feedback ->              |
   inline, remove guards and refcounts, unbox ->                    |
   register allocation -> x64 machine code (AsmJit)                 |
        |                                                           |
        v                                                           |
 publish: serialize instruction streams (membarrier), revalidate    |
   dependencies, install                                            |
     - new calls: the function's vectorcall slot is swapped         |
     - running loops, module-level code: a sys.monitoring callback  |
       redirects the frame (on-stack replacement)                   |
        |                                                           |
        v                                                           |
 compiled code runs; a failed guard writes the state back to an     |
   interpreter frame and resumes at the exact bytecode ------------+
```

**Entering compiled code.** Swapping a function's vectorcall makes every call
site reach the compiled entry, including call sites the interpreter has already
specialized; functions that are not compiled are untouched. Code that is already
running (a long loop in a function called once, module-level code, a generator)
is entered from a `sys.monitoring` callback, which may run native code on the
monitored frame and set where the interpreter continues. Both paths have been
checked on 3.15.3t, including with four threads.

**Speculation.** Compiled code speculates only on what the interpreter observed
with no counterexample, and keeps its guards. A failed guard deoptimizes: live
values go back into a real interpreter frame and execution resumes at the exact
bytecode. Exits are counted per site; recompilation backs off, and after a cap
the site stays generic.

**Free threading.** Published code is immutable. Type feedback is per thread
(each thread has its own copy of the bytecode), so the compiler snapshots it
rather than sharing it. Compiled code keeps live references where the garbage
collector can find them, polls for pending stop-the-world requests, and shares
no mutable state on the fast path.

The rules this imposes on the implementation, and why, are in
[docs/architecture.md](docs/architecture.md).

## Why this architecture

Six designs were weighed; the first is the baseline everything else builds on.
The "Ceiling" and "Fit here" columns are our assessment from how each design
works, not measurements. The evidence that bears on them is listed below the
table.

| Architecture (examples) | What it optimizes | Ceiling | Warm-up | Fit here | Verdict |
|---|---|---|---|---|---|
| **Specializing interpreter** (CPython 3.11+) | One bytecode at a time, through inline caches | Low: dispatch and reference-count traffic remain | None | It is the baseline | Kept as tier 0 and as the deoptimization target |
| **Template / copy-and-patch baseline** (V8 Sparkplug, Deegen, the CPython 3.15 JIT's stencils) | Removes dispatch; each bytecode becomes fixed machine code | Low to moderate: nothing is optimized across bytecodes | Fastest | Easy to build | Not first; a possible later tier if warm-up matters |
| **Tracing JIT** (LuaJIT, PyPy, the CPython 3.15 JIT) | One hot linear path, inlined across calls | High on loops with one stable path; weak on branchy, polymorphic code | Needs a recording phase | An extension has no cheap recording hook, and CPython's own JIT does not support free threading | Rejected |
| **Basic-block versioning** (Ruby YJIT) | Type-specialized copies of blocks, created lazily as execution reaches them | Moderate to high | Very fast | Emits and rewrites code while threads run, i.e. shared mutable code | Rejected |
| **LLVM-backed compilation** (Numba-style) | Whatever LLVM can do, over typed code | High on typed numeric code | Slow: compile latency | Needs types we refuse to trust; heavy dependency | Rejected |
| **Speculative method JIT** (V8 Maglev and TurboFan, JavaScriptCore DFG and FTL, HotSpot C2, CinderX, Ruby ZJIT) | The whole function, with inlined callees, as one graph | **Highest** | Slowest to pay off; tier 0 covers the gap | Compiled once, off-thread, into immutable code | **Chosen** |

**Why the method JIT has the highest ceiling**

1. **Scope.** The compiler sees a function's whole control-flow graph and its
   inlined callees at once. A type check proven once covers every use it
   dominates, reference-count operations on temporaries cancel, integers and
   floats stay unboxed in registers across loop iterations, and allocations
   that never escape are removed. A trace sees one path; a versioned block sees
   one block.
2. **Input.** Feedback comes from what the program did, collected by CPython's
   own specializing interpreter, never from annotations. Guards plus
   deoptimization keep a wrong assumption slow instead of incorrect.
3. **Fixed target.** With one Python version, one ISA and one OS, object
   layouts, the reference-count protocol (immortal, biased, deferred) and the
   frame layout can be inlined into fast paths instead of being reached
   through helper calls.
4. **Free threading.** Immutable code built off-thread from a snapshot means
   running threads share nothing mutable on the fast path. That is what allows
   removing work (guards, refcounts) rather than adding synchronization.
5. **Headroom.** Inlining, unboxing and escape analysis are additional passes
   over the same IR. A baseline or trace design has nowhere to put them.

**Costs we accept**

- It is the slowest design to pay off, and the largest to build. Tier 0 stays
  in place, compilation happens in the background, and thresholds adapt.
- It has the heaviest correctness burden: deoptimization, GC visibility and
  invalidation. The answer is an IR verifier after every pass, stress modes
  (compile on first call, fail every guard, hostile threads) and differential
  testing against the interpreter from the first compiler milestone.
- Ruby's ZJIT made the same bet and has not yet cashed it in (see below), so
  this is a bet, not a result. Measurements decide whether it holds.

**What would change the decision.** If measurements show compile latency or
deoptimization storms dominating typical programs, a baseline template tier can
be added beneath the optimizer. It would share the IR and deoptimization
machinery, so this design does not close that door.

**Evidence**

- CPython 3.15's JIT gives 7-8% geomean on x64 Linux
  ([What's New](https://github.com/python/cpython/blob/v3.15.3/Doc/whatsnew/3.15.rst)),
  and does not work on free-threaded builds
  ([gh-133171](https://github.com/python/cpython/issues/133171)). Its roadmap,
  [PEP 836](https://peps.python.org/pep-0836/), was withdrawn on 2026-10-19
  ([discussion](https://discuss.python.org/t/pep-836-jit-go-brrr-the-path-to-a-supported-jit-compiler-for-cpython/108010/57));
  it had planned a method-based front end for maintainability and to see calls
  and generators.
- Ruby's ZJIT is a method-based SSA JIT built to raise the ceiling above YJIT's
  basic-block versioning; in Ruby 4.0 it beat the interpreter but not yet YJIT
  ([ZJIT launch](https://bernsteinbear.com/blog/launch-zjit/)).
- A baseline JIT generated by Deegen for Lua is 33% slower than LuaJIT's
  optimizing JIT ([paper](https://arxiv.org/abs/2411.11469)).
- V8's Maglev compiles about 10x slower than Sparkplug and about 10x faster
  than TurboFan ([blog](https://v8.dev/blog/maglev)); TurboFan moved back from
  sea-of-nodes to a control-flow graph
  ([blog](https://v8.dev/blog/leaving-the-sea-of-nodes)).
- JavaScriptCore speculates only when failure is nearly impossible, counts
  exits and recompiles with growing thresholds
  ([post](https://webkit.org/?p=10308)).
- CinderX, the closest prior art, is a method JIT with its own copy of the
  interpreter. It builds free-threaded wheels but skips their tests as not yet
  stable. MIT licensed.

## Requirements

- Linux on x64, kernel 7.x targeted. 32-bit builds and interpreters are refused.
- CPython 3.15 free-threaded build. Tested on 3.15.3.
- To build from source: Clang 23 or newer and CMake 3.28 or newer.
  `tools/setup-toolchain.sh` installs the pinned Clang, checksummed.

## Development

GitHub Actions builds and tests every push and pull request. The workflow
(`.github/workflows/ci.yml`) runs:

- **lint**: clang-format, ruff.
- **test**: both suites for the `release` and `asan` presets (ASan, UBSan and
  the integer checks), on Ubuntu 24.04 and 26.04 (kernel 7.0), plus
  clang-tidy.
- **test (debug CPython)**: the `asan` preset against a CPython built with
  `--with-pydebug`, whose assertions check the interpreter frames Quasar
  writes.
- **wheel**: builds a manylinux wheel and runs the Python tests against the
  installed package.

`record.yml` then saves each run's outcome as a git note on the commit:
`git fetch origin refs/notes/ci:refs/notes/ci && git log --notes=ci`.

```
.clang.cfg               compiler flags shared by CMake, clangd and manual use
.clang-format            Google style
.clang-tidy              a small set of bug-finding checks
CMakeLists.txt, CMakePresets.json, cmake/   build; presets: release, asan
src/                     C++: the _quasar extension module
python/quasar/           the Python package
benchmarks/              Quasar against the interpreter alone
tests/cpp/, tests/python/    GoogleTest and pytest suites
tools/setup-toolchain.sh pinned Clang 23 download
tools/setup-debug-python.sh  debug CPython build; prints the interpreter's path
tools/release-notes.sh   change list for a release
docs/architecture.md     design rules and invariants
```

To build locally:

```sh
export PATH="$(tools/setup-toolchain.sh):$PATH" CC=clang CXX=clang++
python3.15t -m pip install pytest
cmake --preset asan -DPython_EXECUTABLE="$(which python3.15t)"
cmake --build --preset asan && ctest --preset asan
```

Conventions: the Google style guides where they help (C++ formatting and no
exceptions; Python at 80 columns with Google-style docstrings, enforced by
ruff), and one rule without exceptions: comments explain *why*, not what.

## Releases

Pushing a `v<version>` tag that matches `version.txt` runs CI on that commit and
then publishes a GitHub release that lists the changes, with the wheel under
Assets (`.github/workflows/release.yml`). Install a downloaded wheel with
`python3.15t -m pip install quasar_jit-*.whl`.

## Roadmap

| Stage | Content |
|---|---|
| M0 Harness | Build, CI and releases; CPython debug and TSan builds; differential and benchmark runners |
| M1 Prototypes | Hot detection; vectorcall swap and OSR redirect under load; per-thread feedback snapshot; frame push and deoptimization round trip; code allocator |
| M2 Minimal compiler | Locals, arithmetic, branches, loop entry by OSR; everything else refused |
| M3 Speculation | Ints and floats, globals, attributes, calls; guard and refcount elimination |
| M4 Peak | Inlining, unboxing, escape analysis |
| M5 Reach | Compiled generators; adopting PEP 853 on 3.16 |

## Related work

- [PEP 853](https://peps.python.org/pep-0853/) (Draft, targets Python 3.16)
  proposes an API for third-party JITs: triggers on call and back-edge counts,
  attaching machine code to a code or function object, and watchers. It does not
  mention free threading. Quasar uses today's hooks and will adopt the PEP where
  it helps.
- CPython's built-in JIT is experimental, and LWN reports it is likely to be
  removed from the main branch soon
  ([LWN](https://lwn.net/Articles/1102102/)).
- [CinderX](https://github.com/facebookincubator/cinderx) (Meta) is read
  closely for design lessons.

## License

MIT. See [LICENSE](LICENSE).
