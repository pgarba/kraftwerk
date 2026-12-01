#ifndef KRAFTWERK_DIALECT_DEX_DEXOPS_H
#define KRAFTWERK_DIALECT_DEX_DEXOPS_H

#include "kraftwerk/Dialect/Dex/DexDialect.h"
#include "mlir/Bytecode/BytecodeOpInterface.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/OpDefinition.h"
#include "mlir/IR/OpImplementation.h"

namespace kraftwerk::dex {
/// The dex pc of an op (from its location), or -1.
int64_t getDexPc(mlir::Operation *op);
} // namespace kraftwerk::dex

#define GET_OP_CLASSES
#include "kraftwerk/Dialect/Dex/DexOps.h.inc"

#endif
