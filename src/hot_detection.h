// Hot detection: finds the functions and loops worth compiling, through
// sys.monitoring under the tool id OPTIMIZER_ID.
//
// Calls are counted on PY_START and loops on backward JUMPs. A location that
// becomes hot is reported, and unless the report asks for more, its event is
// disabled, so code that has been decided on runs as it would without
// monitoring. Forward jumps raise the same event: they are counted only to be
// disabled once hot, never reported. Counting needs no instrumentation of our
// own, and on-stack replacement needs these events anyway.

#ifndef QUASAR_SRC_HOT_DETECTION_H_
#define QUASAR_SRC_HOT_DETECTION_H_

#include <Python.h>

#include <cstdint>

namespace quasar {

// Starts counting in all threads. When a site has run `threshold` times, calls
// sink(target, offset) on the thread that ran it: (function, None) for calls,
// or (code, loop_header_offset) for a loop, with the offset in bytes. If the
// sink returns True the site is counted afresh and reported again. Even
// otherwise it can be (another back-edge of the same loop, another function of
// the same code), so the sink must tolerate repeats. An exception from the
// sink propagates into the monitored code.
//
// Returns false with an exception set, for example when another tool holds
// OPTIMIZER_ID.
bool StartHotDetection(PyObject* sink, std::uint32_t threshold);

// Stops counting and releases the tool id. Returns false with an exception set.
bool StopHotDetection();

}  // namespace quasar

#endif  // QUASAR_SRC_HOT_DETECTION_H_
