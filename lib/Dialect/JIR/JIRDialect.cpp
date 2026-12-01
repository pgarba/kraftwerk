//===- JIRDialect.cpp - Java-level SSA ------------------------------------===//

#include "kraftwerk/Dialect/JIR/JIRDialect.h"
#include "kraftwerk/Dialect/JIR/JIROps.h"

#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Builders.h"
#include "llvm/ADT/DenseSet.h"
#include "mlir/IR/DialectImplementation.h"
#include "mlir/IR/Matchers.h"
#include "mlir/IR/PatternMatch.h"
#include "llvm/ADT/TypeSwitch.h"

#include <cmath>

using namespace mlir;
using namespace kraftwerk::jir;

#include "kraftwerk/Dialect/JIR/JIROpsDialect.cpp.inc"

#define GET_TYPEDEF_CLASSES
#include "kraftwerk/Dialect/JIR/JIROpsTypes.cpp.inc"

void JIRDialect::initialize() {
  addOperations<
#define GET_OP_LIST
#include "kraftwerk/Dialect/JIR/JIROps.cpp.inc"
      >();
  registerTypes();
}

void JIRDialect::registerTypes() {
  addTypes<
#define GET_TYPEDEF_LIST
#include "kraftwerk/Dialect/JIR/JIROpsTypes.cpp.inc"
      >();
}

Operation *JIRDialect::materializeConstant(OpBuilder &builder, Attribute value, Type type,
                                           Location loc) {
  if (isa<RefType>(type) && isa<UnitAttr>(value))
    return NullOp::create(builder, loc, type);
  if (auto t = dyn_cast<TypedAttr>(value))
    if (t.getType() == type && arith::ConstantOp::isBuildableWith(value, type))
      return arith::ConstantOp::create(builder, loc, type, t);
  return nullptr;
}

int64_t kraftwerk::jir::javaFToI(double v, unsigned bits) {
  if (std::isnan(v))
    return 0;
  double lo = bits == 32 ? -2147483648.0 : -9223372036854775808.0;
  double hi = bits == 32 ? 2147483647.0 : 9223372036854775807.0;
  if (v <= lo)
    return bits == 32 ? INT32_MIN : INT64_MIN;
  if (v >= hi)
    return bits == 32 ? INT32_MAX : INT64_MAX;
  return int64_t(v);
}

bool kraftwerk::jir::mayThrow(Operation *op) {
  return isa<ConstClassOp, ConstOpaqueOp, NewOp, NewArrayOp, FilledNewArrayOp, FillArrayOp,
             ArrayLengthOp, AloadOp, AstoreOp, GetFieldOp, PutFieldOp, GetStaticOp, PutStaticOp,
             InvokeOp, CheckCastOp, InstanceOfOp, MonitorOp, DivOp>(op);
}

bool kraftwerk::jir::splitProto(StringRef proto, std::vector<std::string> &params,
                               std::string &ret) {
  params.clear();
  if (!proto.consume_front("("))
    return false;
  while (!proto.empty() && proto.front() != ')') {
    size_t n = 0;
    while (n < proto.size() && proto[n] == '[')
      ++n;
    if (n >= proto.size())
      return false;
    if (proto[n] == 'L') {
      size_t semi = proto.find(';', n);
      if (semi == StringRef::npos)
        return false;
      n = semi + 1;
    } else {
      ++n;
    }
    params.push_back(proto.take_front(n).str());
    proto = proto.drop_front(n);
  }
  if (!proto.consume_front(")") || proto.empty())
    return false;
  ret = proto.str();
  return true;
}

StringRef kraftwerk::jir::protoOfMethod(StringRef method) {
  size_t p = method.find('(');
  return p == StringRef::npos ? StringRef() : method.drop_front(p);
}

static std::string staticDescriptorImpl(Value v, llvm::DenseSet<Value> &visiting) {
  if (Operation *def = v.getDefiningOp()) {
    return llvm::TypeSwitch<Operation *, std::string>(def)
        .Case([](NewOp o) { return o.getType().str(); })
        .Case([](NewArrayOp o) { return o.getType().str(); })
        .Case([](FilledNewArrayOp o) { return o.getType().str(); })
        .Case([](ConstStringOp) { return std::string("Ljava/lang/String;"); })
        .Case([](ConstClassOp) { return std::string("Ljava/lang/Class;"); })
        .Case([](CheckCastOp o) { return o.getType().str(); })
        .Case([](GetFieldOp o) { return o.getField().rsplit(':').second.str(); })
        .Case([](GetStaticOp o) { return o.getField().rsplit(':').second.str(); })
        .Case([&](InvokeOp o) -> std::string {
          if (v != o->getResult(0))
            return "Ljava/lang/Throwable;";
          std::vector<std::string> ps;
          std::string ret;
          StringRef proto = o.getProto() ? *o.getProto() : protoOfMethod(o.getMethod());
          return splitProto(proto, ps, ret) ? ret : std::string();
        })
        .Case([&](AloadOp o) -> std::string {
          if (v != o->getResult(0))
            return "Ljava/lang/Throwable;";
          std::string a = staticDescriptorImpl(o.getArray(), visiting);
          return a.size() > 1 && a[0] == '[' ? a.substr(1) : std::string();
        })
        .Default([&](Operation *op) -> std::string {
          if (mayThrow(op) && v == op->getResults().back() && op->hasAttr("in_try"))
            return "Ljava/lang/Throwable;";
          return "";
        });
  }
  auto arg = cast<BlockArgument>(v);
  Block *blk = arg.getOwner();
  if (blk->isEntryBlock()) {
    auto f = dyn_cast<func::FuncOp>(blk->getParentOp());
    if (!f)
      return "";
    StringRef name = f.getSymName();
    std::vector<std::string> ps;
    std::string ret;
    if (!splitProto(protoOfMethod(name), ps, ret))
      return "";
    unsigned i = arg.getArgNumber();
    if (!f->hasAttr("jir.static")) {
      if (i == 0)
        return name.split("->").first.str();
      --i;
    }
    return i < ps.size() ? ps[i] : std::string();
  }
  if (!visiting.insert(v).second)
    return "?"; // cycle: no information from this path
  std::string common = "?";
  for (auto it = blk->pred_begin(); it != blk->pred_end(); ++it) {
    auto br = dyn_cast<BranchOpInterface>((*it)->getTerminator());
    if (!br)
      return "";
    SuccessorOperands so = br.getSuccessorOperands(it.getSuccessorIndex());
    if (arg.getArgNumber() >= so.size())
      return ""; // malformed (or still being built)
    if (arg.getArgNumber() < so.getProducedOperandCount()) {
      // The exception of a handler: the catch type, or Throwable.
      if (auto d = dyn_cast<DispatchOp>(br.getOperation())) {
        StringRef t = cast<StringAttr>(d.getTypes()[it.getSuccessorIndex() - 1]).getValue();
        std::string ty = t.empty() ? "Ljava/lang/Throwable;" : t.str();
        if (common == "?" || common == ty) common = ty;
        else common = "Ljava/lang/Throwable;";
        continue;
      }
      return "";
    }
    Value in = so[arg.getArgNumber()];
    if (in.getDefiningOp<NullOp>())
      continue;
    std::string d = staticDescriptorImpl(in, visiting);
    if (d == "?")
      continue;
    if (common == "?")
      common = d;
    else if (common != d)
      return "";
  }
  return common;
}

std::string kraftwerk::jir::staticDescriptor(Value v) {
  if (!isa<RefType>(v.getType()))
    return "";
  llvm::DenseSet<Value> visiting;
  std::string d = staticDescriptorImpl(v, visiting);
  return d == "?" ? std::string() : d;
}

//===----------------------------------------------------------------------===//
// Folders
//===----------------------------------------------------------------------===//

OpFoldResult NullOp::fold(FoldAdaptor) { return UnitAttr::get(getContext()); }

LogicalResult DivOp::fold(FoldAdaptor adaptor, SmallVectorImpl<OpFoldResult> &results) {
  auto l = dyn_cast_or_null<IntegerAttr>(adaptor.getLhs());
  auto r = dyn_cast_or_null<IntegerAttr>(adaptor.getRhs());
  if (!l || !r || r.getValue().isZero())
    return failure();
  APInt a = l.getValue(), b = r.getValue(), v;
  if (b.isAllOnes() && a.isMinSignedValue())
    v = getRem() ? APInt::getZero(a.getBitWidth()) : a;
  else
    v = getRem() ? a.srem(b) : a.sdiv(b);
  results.push_back(IntegerAttr::get(l.getType(), v));
  if (getInTry())
    results.push_back(UnitAttr::get(getContext()));
  return success();
}

OpFoldResult FToIOp::fold(FoldAdaptor adaptor) {
  auto f = dyn_cast_or_null<FloatAttr>(adaptor.getValue());
  if (!f)
    return {};
  unsigned bits = getType().getIntOrFloatBitWidth();
  return IntegerAttr::get(getType(), javaFToI(f.getValueAsDouble(), bits));
}

OpFoldResult CmpOp::fold(FoldAdaptor adaptor) {
  Type i32 = IntegerType::get(getContext(), 32);
  if (auto l = dyn_cast_or_null<IntegerAttr>(adaptor.getLhs()))
    if (auto r = dyn_cast_or_null<IntegerAttr>(adaptor.getRhs())) {
      int64_t a = l.getInt(), b = r.getInt();
      return IntegerAttr::get(i32, a < b ? -1 : a > b ? 1 : 0);
    }
  if (auto l = dyn_cast_or_null<FloatAttr>(adaptor.getLhs()))
    if (auto r = dyn_cast_or_null<FloatAttr>(adaptor.getRhs())) {
      double a = l.getValueAsDouble(), b = r.getValueAsDouble();
      int v = a < b ? -1 : a > b ? 1 : a == b ? 0 : getNanGreater() ? 1 : -1;
      return IntegerAttr::get(i32, v);
    }
  if (getLhs() == getRhs() && isa<IntegerType>(getLhs().getType()))
    return IntegerAttr::get(i32, 0);
  return {};
}

OpFoldResult RefEqOp::fold(FoldAdaptor adaptor) {
  Type i1 = IntegerType::get(getContext(), 1);
  if (getLhs() == getRhs())
    return IntegerAttr::get(i1, 1);
  if (isa_and_nonnull<UnitAttr>(adaptor.getLhs()) && isa_and_nonnull<UnitAttr>(adaptor.getRhs()))
    return IntegerAttr::get(i1, 1);
  // Fresh objects and string literals are never null.
  auto nonNull = [](Value v) { return v.getDefiningOp<NewOp>() || v.getDefiningOp<NewArrayOp>() ||
                                      v.getDefiningOp<ConstStringOp>() || v.getDefiningOp<FilledNewArrayOp>(); };
  if ((nonNull(getLhs()) && isa_and_nonnull<UnitAttr>(adaptor.getRhs())) ||
      (nonNull(getRhs()) && isa_and_nonnull<UnitAttr>(adaptor.getLhs())))
    return IntegerAttr::get(i1, 0);
  return {};
}

//===----------------------------------------------------------------------===//
// jir.dispatch
//
//   jir.dispatch %e : !jir.ref<"...">, ^ok(%a : i32), ["T" ^h(%b : i32), "" ^h2]
//===----------------------------------------------------------------------===//

SuccessorOperands DispatchOp::getSuccessorOperands(unsigned index) {
  if (index == 0)
    return SuccessorOperands(getNormalOperandsMutable());
  // Handlers receive the exception as their first argument.
  return SuccessorOperands(1, getHandlerOperandsMutable()[index - 1]);
}

LogicalResult DispatchOp::verify() {
  if (getTypes().size() != getHandlers().size())
    return emitOpError("needs one type per handler");
  for (Block *h : getHandlers())
    if (h->getNumArguments() < 1 || !isa<RefType>(h->getArgument(0).getType()))
      return emitOpError("handler blocks take the exception as first argument");
  return success();
}

void DispatchOp::print(OpAsmPrinter &p) {
  p << " " << getException() << " : " << getException().getType() << ", ";
  p.printSuccessorAndUseList(getNormal(), getNormalOperands());
  p << ", [";
  for (unsigned i = 0; i < getHandlers().size(); ++i) {
    if (i)
      p << ", ";
    p << cast<StringAttr>(getTypes()[i]) << " ";
    p.printSuccessorAndUseList(getHandlers()[i], getHandlerOperands()[i]);
  }
  p << "]";
  p.printOptionalAttrDict((*this)->getAttrs(),
                          {"types", "handler_sizes", "operandSegmentSizes"});
}

ParseResult DispatchOp::parse(OpAsmParser &p, OperationState &st) {
  OpAsmParser::UnresolvedOperand exc;
  Type excType;
  Block *normal;
  SmallVector<Value> normalOps;
  if (p.parseOperand(exc) || p.parseColonType(excType) || p.parseComma() ||
      p.parseSuccessorAndUseList(normal, normalOps) || p.parseComma() || p.parseLSquare())
    return failure();
  if (p.resolveOperand(exc, excType, st.operands))
    return failure();
  st.addOperands(normalOps);
  st.addSuccessors(normal);
  SmallVector<Attribute> types;
  SmallVector<int32_t> sizes;
  if (failed(p.parseOptionalRSquare())) {
    do {
      std::string t;
      Block *h;
      SmallVector<Value> ops;
      if (p.parseString(&t) || p.parseSuccessorAndUseList(h, ops))
        return failure();
      types.push_back(p.getBuilder().getStringAttr(t));
      sizes.push_back(int32_t(ops.size()));
      st.addOperands(ops);
      st.addSuccessors(h);
    } while (succeeded(p.parseOptionalComma()));
    if (p.parseRSquare())
      return failure();
  }
  if (p.parseOptionalAttrDict(st.attributes))
    return failure();
  int32_t total = 0;
  for (int32_t s : sizes)
    total += s;
  st.addAttribute("types", p.getBuilder().getArrayAttr(types));
  st.addAttribute("handler_sizes", p.getBuilder().getDenseI32ArrayAttr(sizes));
  st.addAttribute("operandSegmentSizes",
                  p.getBuilder().getDenseI32ArrayAttr({1, int32_t(normalOps.size()), total}));
  return success();
}

namespace {
/// A null exception (the op cannot throw any more) branches to `normal`.
struct DispatchOnNull : OpRewritePattern<DispatchOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(DispatchOp op, PatternRewriter &rw) const override {
    if (!matchPattern(op.getException(), m_Op<NullOp>()))
      return failure();
    rw.replaceOpWithNewOp<cf::BranchOp>(op, op.getNormal(), op.getNormalOperands());
    return success();
  }
};
} // namespace

namespace {
/// Division by a constant other than 0 and -1 cannot throw and has C's
/// semantics: arith.divsi / arith.remsi.
struct DivByConstant : OpRewritePattern<DivOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(DivOp op, PatternRewriter &rw) const override {
    APInt c;
    if (!matchPattern(op.getRhs(), m_ConstantInt(&c)) || c.isZero() || c.isAllOnes())
      return failure();
    Value r = op.getRem() ? Value(arith::RemSIOp::create(rw, op.getLoc(), op.getLhs(), op.getRhs()))
                          : Value(arith::DivSIOp::create(rw, op.getLoc(), op.getLhs(), op.getRhs()));
    SmallVector<Value> repl = {r};
    if (op.getInTry())
      repl.push_back(NullOp::create(rw, op.getLoc(), RefType::get(op.getContext())));
    rw.replaceOp(op, repl);
    return success();
  }
};
} // namespace

void DivOp::getCanonicalizationPatterns(RewritePatternSet &results, MLIRContext *ctx) {
  results.add<DivByConstant>(ctx);
}

void DispatchOp::getCanonicalizationPatterns(RewritePatternSet &results, MLIRContext *ctx) {
  results.add<DispatchOnNull>(ctx);
}

#define GET_OP_CLASSES
#include "kraftwerk/Dialect/JIR/JIROps.cpp.inc"
