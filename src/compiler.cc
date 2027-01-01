#include "compiler.h"

#include <asmjit/core.h>
#include <opcode.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory_resource>
#include <optional>
#include <span>
#include <vector>

#include "code_cache.h"
#include "codegen.h"
#include "internal/pycore_ceval.h"            // _PyEval_BinaryOps
#include "internal/pycore_interp.h"           // the common constants
#include "internal/pycore_intrinsics.h"       // INTRINSIC_UNARY_POSITIVE
#include "internal/pycore_long.h"             // the small ints
#include "internal/pycore_opcode_metadata.h"  // _PyOpcode_Caches
#include "internal/pycore_opcode_utils.h"     // NUM_COMMON_CONSTANTS
#include "internal/pycore_stackref.h"         // the tags
#include "ir.h"
#include "ir_builder.h"
#include "ir_verifier.h"
#include "runtime.h"

namespace quasar {
namespace {

// What the parts that do not include CPython's headers take from them.
static_assert(ir::kSmallInts == _PY_NSMALLPOSINTS);
static_assert(ir::kCommonConstants == NUM_COMMON_CONSTANTS);
static_assert(ir::kUnaryPositive == INTRINSIC_UNARY_POSITIVE);
static_assert(Py_TAG_REFCNT == 1 && PyStackRef_NULL_BITS == 1);

// In code units. A longer function is machine-written, and its code would crowd
// everything else out of the cache.
constexpr Py_ssize_t kTooLong = 65536;

// What rules a code object out before its instructions are looked at.
const char* Unsupported(const PyCodeObject* code) {
  const auto flags = static_cast<unsigned>(code->co_flags);
  if ((flags & unsigned{CO_OPTIMIZED}) == 0) {
    return "not the code of a function";
  }
  if ((flags & (unsigned{CO_GENERATOR} | unsigned{CO_COROUTINE} |
                unsigned{CO_ASYNC_GENERATOR})) != 0) {
    return "a generator or coroutine";
  }
  if (code->co_ncellvars != 0 || code->co_nfreevars != 0) {
    return "cell or free variables";
  }
  if (PyBytes_GET_SIZE(code->co_exceptiontable) != 0) {
    return "exception handlers";
  }
  if (Py_SIZE(code) >= kTooLong) {
    return "too long";
  }
  return nullptr;
}

std::uintptr_t Address(const void* object) {
  return reinterpret_cast<std::uintptr_t>(object);
}

// CPython's table of the binary operators, as addresses.
std::span<const std::uintptr_t> BinaryOps() {
  static const auto table = [] {
    std::array<std::uintptr_t, NB_OPARG_LAST + 1> addresses{};
    std::ranges::transform(
        std::span(_PyEval_BinaryOps, addresses.size()), addresses.begin(),
        [](binaryfunc op) { return reinterpret_cast<std::uintptr_t>(op); });
    return addresses;
  }();
  return table;
}

// Translates `bytecode` into machine code in `holder`, or says why not. Needs
// no interpreter.
std::optional<ir::Refusal> Translate(std::span<const std::uint8_t> bytecode,
                                     const ir::CodeShape& shape,
                                     const CodegenInput& input,
                                     std::pmr::memory_resource* arena,
                                     asmjit::CodeHolder& holder) {
  const auto decoded = ir::Decode(bytecode, std::span(_PyOpcode_Caches), arena);
  const auto function = ir::Build(decoded, shape, arena);
  if (!function.has_value()) {
    return function.error();
  }
  // Always, not only in tests: wrong IR would become wrong machine code.
  if (const char* broken = ir::Verify(*function, shape)) {
    return ir::Refusal{.reason = broken};
  }
  if (holder.init(asmjit::Environment::host()) != asmjit::Error::kOk ||
      Generate(*function, input, holder) != asmjit::Error::kOk) {
    return ir::Refusal{.reason = "the code could not be assembled"};
  }
  return std::nullopt;
}

// Everything that compiling is, once the record has been claimed.
Compiled Build(PyCodeObject* code, Record& record,
               const CompileOptions& options) {
  if (const char* reason = Unsupported(code)) {
    record.refusal = {.reason = reason};
    return Compiled::kRefused;
  }
  // Without the instrumentation and specialization of the running copies.
  PyObject* bytes = PyCode_GetCode(code);
  if (bytes == nullptr) {
    return Compiled::kFailed;
  }
  std::pmr::monotonic_buffer_resource arena;
  const auto count =
      static_cast<std::size_t>(PyTuple_GET_SIZE(code->co_consts));
  std::pmr::vector<std::uintptr_t> consts(&arena);
  consts.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    consts.push_back(
        Address(PyTuple_GET_ITEM(code->co_consts, static_cast<Py_ssize_t>(i))));
  }
  std::array<std::uintptr_t, NUM_COMMON_CONSTANTS> common{};
  std::ranges::transform(PyInterpreterState_Get()->common_consts,
                         common.begin(), Address);
  const Constants constants{
      .consts = consts,
      .common = common,
      .binary_ops = BinaryOps(),
      .small_int_zero = Address(&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS]),
      .small_int_size = sizeof(_PyLong_SMALL_INTS[0]),
      .none = Address(Py_None),
      .false_object = Address(Py_False),
      .true_object = Address(Py_True),
      .unicode_type = Address(&PyUnicode_Type),
      .request_bits = _PY_EVAL_EVENTS_MASK,
      .monitoring = Address(static_cast<const void*>(&code->_co_monitoring)),
  };
  const ir::CodeShape shape{
      .locals = static_cast<std::uint32_t>(code->co_nlocalsplus),
      .constants = static_cast<std::uint32_t>(count),
      .stack_size = static_cast<std::uint32_t>(code->co_stacksize),
  };
  const Layout layout = RuntimeLayout();
  const Helpers helpers = RuntimeHelpers();
  const CodegenInput input{
      .layout = layout,
      .helpers = helpers,
      .constants = constants,
      .locals = shape.locals,
      .stress = options.deopt_after > 0 || options.stress > 0};
  const std::span bytecode(
      reinterpret_cast<const std::uint8_t*>(PyBytes_AS_STRING(bytes)),
      static_cast<std::size_t>(PyBytes_GET_SIZE(bytes)));

  asmjit::CodeHolder holder;
  std::optional<ir::Refusal> refusal;
  std::expected<const CodeBlock*, CodeCacheError> published =
      std::unexpected(CodeCacheError::kFailed);
  // Nothing from here on touches a Python object, so other threads need not
  // wait for this one to stop the world.
  Py_BEGIN_ALLOW_THREADS;
  refusal = Translate(bytecode, shape, input, &arena, holder);
  if (!refusal.has_value()) {
    published = SharedCodeCache().Publish(holder);
  }
  Py_END_ALLOW_THREADS;
  Py_DECREF(bytes);
  if (refusal.has_value()) {
    record.refusal = *refusal;
    return Compiled::kRefused;
  }
  if (!published.has_value() && published.error() == CodeCacheError::kFull) {
    // Make room of what has been retired.
    ReclaimCode();
    published = SharedCodeCache().Publish(holder);
  }
  if (!published.has_value()) {
    switch (published.error()) {
      case CodeCacheError::kFull:
        return Compiled::kNoRoom;
      case CodeCacheError::kUnsupported:
        record.refusal = {
            .reason = "the kernel lacks membarrier's SYNC_CORE command"};
        return Compiled::kRefused;
      case CodeCacheError::kFailed:
        break;
    }
    PyErr_NoMemory();
    return Compiled::kFailed;
  }
  // Before the block: a call that sees it may run it at once.
  record.stress.store(options.stress, std::memory_order_relaxed);
  record.countdown.store(
      options.stress > 0
          ? static_cast<std::int64_t>(
                1 + Counts().compiled.load(std::memory_order_relaxed) %
                        options.stress)
          : options.deopt_after,
      std::memory_order_relaxed);
  record.block.store(*published, std::memory_order_release);
  return Compiled::kDone;
}

}  // namespace

Compiled Compile(PyCodeObject* code, Record& record,
                 const CompileOptions& options) {
  using State = Record::State;
  State state = State::kNew;
  if (!record.state.compare_exchange_strong(state, State::kBusy,
                                            std::memory_order_acq_rel)) {
    if (state == State::kCompiled) {
      return Compiled::kDone;
    }
    return state == State::kRefused ? Compiled::kRefused : Compiled::kBusy;
  }
  const Compiled result = Build(code, record, options);
  State next = State::kNew;  // to be tried again
  if (result == Compiled::kDone) {
    next = State::kCompiled;
    Counts().compiled.fetch_add(1, std::memory_order_relaxed);
  } else if (result == Compiled::kRefused) {
    next = State::kRefused;
    Counts().refused.fetch_add(1, std::memory_order_relaxed);
  }
  record.state.store(next, std::memory_order_release);
  return result;
}

void Discard(Record& record) {
  Record::State state = Record::State::kCompiled;
  if (!record.state.compare_exchange_strong(state, Record::State::kBusy,
                                            std::memory_order_acq_rel)) {
    return;
  }
  if (const CodeBlock* block =
          record.block.exchange(nullptr, std::memory_order_acq_rel)) {
    SharedCodeCache().Retire(block);
  }
  record.state.store(Record::State::kNew, std::memory_order_release);
}

}  // namespace quasar
