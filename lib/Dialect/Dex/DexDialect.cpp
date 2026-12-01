//===- DexDialect.cpp - Decoded Dalvik bytecode ---------------------------===//

#include "kraftwerk/Dialect/Dex/DexDialect.h"
#include "kraftwerk/Dialect/Dex/DexOps.h"

#include "mlir/IR/Builders.h"
#include "mlir/IR/DialectImplementation.h"
#include "mlir/IR/OpImplementation.h"

using namespace mlir;
using namespace kraftwerk::dex;

#include "kraftwerk/Dialect/Dex/DexOpsDialect.cpp.inc"

void DexDialect::initialize() {
  addOperations<
#define GET_OP_LIST
#include "kraftwerk/Dialect/Dex/DexOps.cpp.inc"
      >();
}

int64_t kraftwerk::dex::getDexPc(Operation *op) {
  if (auto l = dyn_cast<FileLineColLoc>(op->getLoc()))
    return l.getLine();
  return -1;
}

//===----------------------------------------------------------------------===//
// Custom directives: registers print as `v3`, lists as `{v1, v2}`, ranges as
// `{v4 .. v7}` (count 0: `{}` with the first register kept as `{v4 .. }`).
//===----------------------------------------------------------------------===//

static ParseResult parseRegNumber(OpAsmParser &p, int64_t &out) {
  StringRef kw;
  SMLoc loc = p.getCurrentLocation();
  if (p.parseKeyword(&kw))
    return failure();
  if (!kw.consume_front("v") || kw.getAsInteger(10, out) || out < 0 || out > 0xffff)
    return p.emitError(loc, "expected a register `vN`");
  return success();
}

static ParseResult parseReg(OpAsmParser &p, IntegerAttr &attr) {
  int64_t n;
  if (parseRegNumber(p, n))
    return failure();
  attr = p.getBuilder().getI32IntegerAttr(int32_t(n));
  return success();
}

static void printReg(OpAsmPrinter &p, Operation *, IntegerAttr attr) {
  p << "v" << attr.getValue().getZExtValue();
}

static ParseResult parseRegList(OpAsmParser &p, DenseI32ArrayAttr &attr) {
  SmallVector<int32_t> regs;
  if (p.parseCommaSeparatedList(OpAsmParser::Delimiter::Braces, [&]() -> ParseResult {
        int64_t n;
        if (parseRegNumber(p, n))
          return failure();
        regs.push_back(int32_t(n));
        return success();
      }))
    return failure();
  attr = p.getBuilder().getDenseI32ArrayAttr(regs);
  return success();
}

static void printRegList(OpAsmPrinter &p, Operation *, DenseI32ArrayAttr attr) {
  p << "{";
  llvm::interleaveComma(attr.asArrayRef(), p, [&](int32_t r) { p << "v" << r; });
  p << "}";
}

static ParseResult parseRegRange(OpAsmParser &p, IntegerAttr &first, IntegerAttr &count) {
  int64_t a, b;
  if (p.parseLBrace() || parseRegNumber(p, a) || p.parseKeyword("to") || parseRegNumber(p, b) ||
      p.parseRBrace())
    return failure();
  first = p.getBuilder().getI32IntegerAttr(int32_t(a));
  count = p.getBuilder().getI32IntegerAttr(int32_t(b - a + 1));
  return success();
}

static void printRegRange(OpAsmPrinter &p, Operation *, IntegerAttr first, IntegerAttr count) {
  int64_t a = first.getValue().getZExtValue();
  int64_t n = count.getValue().getZExtValue();
  p << "{v" << a << " to v" << (a + n - 1) << "}";
}

#define GET_OP_CLASSES
#include "kraftwerk/Dialect/Dex/DexOps.cpp.inc"
