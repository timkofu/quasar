// Checks the invariants that code generation relies on, so that a bug in the
// builder or in a later pass is refused rather than turned into machine code.
#ifndef QUASAR_IR_VERIFIER_H_
#define QUASAR_IR_VERIFIER_H_

#include "ir.h"

namespace quasar::ir {

// What is wrong with `function`, or nullptr if nothing is.
const char* Verify(const Function& function, const CodeShape& shape);

}  // namespace quasar::ir

#endif  // QUASAR_IR_VERIFIER_H_
