#ifndef KRAFTWERK_DIALECT_JIR_JIROPS_H
#define KRAFTWERK_DIALECT_JIR_JIROPS_H

#include "kraftwerk/Dialect/JIR/JIRDialect.h"
#include "mlir/Bytecode/BytecodeOpInterface.h"
#include "mlir/IR/BuiltinTypes.h"
#include "mlir/IR/OpDefinition.h"
#include "mlir/IR/OpImplementation.h"
#include "mlir/Interfaces/ControlFlowInterfaces.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"

#include <string>
#include <vector>

#define GET_TYPEDEF_CLASSES
#include "kraftwerk/Dialect/JIR/JIROpsTypes.h.inc"

#define GET_OP_CLASSES
#include "kraftwerk/Dialect/JIR/JIROps.h.inc"

namespace kraftwerk::jir {
/// Java's float-to-integer conversion (saturating, NaN -> 0).
int64_t javaFToI(double v, unsigned bits);
/// The static type descriptor of a reference value, from its definitions
/// ("" if unknown or if definitions disagree).
std::string staticDescriptor(mlir::Value v);
/// Parameter descriptors and return descriptor of "(...)R"; false if malformed.
bool splitProto(llvm::StringRef proto, std::vector<std::string> &params, std::string &ret);
/// The proto part of "Lcls;->name(args)ret".
llvm::StringRef protoOfMethod(llvm::StringRef method);
/// Whether `op` is a jir op that may throw (it then may carry `in_try`).
bool mayThrow(mlir::Operation *op);
} // namespace kraftwerk::jir

#endif
