#include "kraftwerk/Dialect/Mach/MachOps.h"
#include "kraftwerk/Dialect/Mach/FlagSemantics.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Matchers.h"
#include "mlir/IR/OpImplementation.h"
#include "mlir/IR/PatternMatch.h"

using namespace mlir;
using namespace kraftwerk::mach;

#include "kraftwerk/Dialect/Mach/MachEnums.cpp.inc"

#define GET_OP_CLASSES
#include "kraftwerk/Dialect/Mach/MachOps.cpp.inc"

static unsigned widthOf(Type t) { return cast<IntegerType>(t).getWidth(); }

//===----------------------------------------------------------------------===//
// SliceOp
//===----------------------------------------------------------------------===//

LogicalResult SliceOp::verify() {
  uint64_t in = widthOf(getInput().getType());
  uint64_t out = widthOf(getType());
  if (uint64_t(getOffset()) + out > in)
    return emitOpError("bit range [")
           << getOffset() << ", " << getOffset() + out
           << ") exceeds input width " << in;
  return success();
}

OpFoldResult SliceOp::fold(FoldAdaptor adaptor) {
  unsigned off = getOffset();
  unsigned width = widthOf(getType());
  Value input = getInput();

  // Full-width slice is the input itself.
  if (input.getType() == getType())
    return input;

  if (auto c = dyn_cast_if_present<IntegerAttr>(adaptor.getInput()))
    return IntegerAttr::get(getType(), c.getValue().extractBits(width, off));

  // slice(slice(x, o1), o2) -> slice(x, o1 + o2)
  if (auto inner = input.getDefiningOp<SliceOp>()) {
    getInputMutable().assign(inner.getInput());
    setOffset(off + inner.getOffset());
    return getResult();
  }

  // Slices of an insert: read the inserted value or the untouched base.
  if (auto ins = input.getDefiningOp<InsertOp>()) {
    unsigned io = ins.getOffset();
    unsigned iw = widthOf(ins.getValue().getType());
    if (off >= io && off + width <= io + iw) {
      if (off == io && width == iw)
        return ins.getValue();
      getInputMutable().assign(ins.getValue());
      setOffset(off - io);
      return getResult();
    }
    if (off + width <= io || off >= io + iw) {
      getInputMutable().assign(ins.getDest());
      return getResult();
    }
  }

  // Slices of a concat: read the part that holds the range.
  if (auto cat = input.getDefiningOp<ConcatOp>()) {
    unsigned po = 0;
    for (Value part : cat.getParts()) {
      unsigned pw = widthOf(part.getType());
      if (off >= po && off + width <= po + pw) {
        if (off == po && width == pw)
          return part;
        getInputMutable().assign(part);
        setOffset(off - po);
        return getResult();
      }
      po += pw;
    }
  }

  // Slices of an extension or truncation.
  if (auto ext = input.getDefiningOp<arith::ExtUIOp>()) {
    unsigned sw = widthOf(ext.getIn().getType());
    if (off + width <= sw) {
      if (off == 0 && width == sw)
        return ext.getIn();
      getInputMutable().assign(ext.getIn());
      return getResult();
    }
    if (off >= sw)
      return IntegerAttr::get(getType(), 0);
  }
  // The low bits of a sign extension are the input's.
  if (auto ext = input.getDefiningOp<arith::ExtSIOp>()) {
    unsigned sw = widthOf(ext.getIn().getType());
    if (off + width <= sw) {
      if (off == 0 && width == sw)
        return ext.getIn();
      getInputMutable().assign(ext.getIn());
      return getResult();
    }
  }
  if (auto tr = input.getDefiningOp<arith::TruncIOp>()) {
    getInputMutable().assign(tr.getIn());
    return getResult();
  }
  return {};
}

//===----------------------------------------------------------------------===//
// ConcatOp
//===----------------------------------------------------------------------===//

LogicalResult ConcatOp::verify() {
  uint64_t sum = 0;
  for (Value p : getParts())
    sum += widthOf(p.getType());
  if (getParts().empty() || sum != widthOf(getType()))
    return emitOpError("parts are ")
           << sum << " bits wide, the result " << widthOf(getType());
  return success();
}

OpFoldResult ConcatOp::fold(FoldAdaptor adaptor) {
  if (getParts().size() == 1)
    return getParts()[0];
  // All constant: one constant.
  if (llvm::all_of(adaptor.getParts(), [](Attribute a) {
        return isa_and_present<IntegerAttr>(a);
      })) {
    APInt r(widthOf(getType()), 0);
    unsigned off = 0;
    for (Attribute a : adaptor.getParts()) {
      APInt v = cast<IntegerAttr>(a).getValue();
      r.insertBits(v, off);
      off += v.getBitWidth();
    }
    return IntegerAttr::get(getType(), r);
  }
  // Consecutive slices of one value covering it: the value.
  Value src;
  unsigned off = 0;
  for (Value p : getParts()) {
    auto s = p.getDefiningOp<SliceOp>();
    if (!s || s.getOffset() != off || (src && s.getInput() != src))
      return {};
    src = s.getInput();
    off += widthOf(p.getType());
  }
  if (src && src.getType() == getType())
    return src;
  return {};
}

//===----------------------------------------------------------------------===//
// BitcastOp
//===----------------------------------------------------------------------===//

static uint64_t totalBits(Type t) {
  if (auto v = dyn_cast<VectorType>(t))
    return v.getNumElements() * v.getElementTypeBitWidth();
  if (auto i = dyn_cast<IntegerType>(t))
    return i.getWidth();
  return 0;
}

LogicalResult BitcastOp::verify() {
  uint64_t in = totalBits(getInput().getType());
  uint64_t out = totalBits(getType());
  if (!in || in != out)
    return emitOpError("needs integer or integer-vector types of equal width");
  return success();
}

OpFoldResult BitcastOp::fold(FoldAdaptor) {
  if (getInput().getType() == getType())
    return getInput();
  if (auto inner = getInput().getDefiningOp<BitcastOp>()) {
    if (inner.getInput().getType() == getType())
      return inner.getInput();
    getInputMutable().assign(inner.getInput());
    return getResult();
  }
  return {};
}

//===----------------------------------------------------------------------===//
// InsertOp
//===----------------------------------------------------------------------===//

LogicalResult InsertOp::verify() {
  uint64_t dst = widthOf(getDest().getType());
  uint64_t val = widthOf(getValue().getType());
  if (uint64_t(getOffset()) + val > dst)
    return emitOpError("bit range [")
           << getOffset() << ", " << getOffset() + val
           << ") exceeds destination width " << dst;
  return success();
}

OpFoldResult InsertOp::fold(FoldAdaptor adaptor) {
  unsigned off = getOffset();
  Value value = getValue();
  Value dest = getDest();

  // Full-width insert replaces the destination.
  if (value.getType() == dest.getType())
    return value;

  auto cv = dyn_cast_if_present<IntegerAttr>(adaptor.getValue());
  auto cd = dyn_cast_if_present<IntegerAttr>(adaptor.getDest());
  if (cv && cd) {
    APInt r = cd.getValue();
    r.insertBits(cv.getValue(), off);
    return IntegerAttr::get(getType(), r);
  }

  // insert(slice(x, o) into x[o]) -> x
  if (auto s = value.getDefiningOp<SliceOp>())
    if (s.getInput() == dest && s.getOffset() == off)
      return dest;

  // insert(v into insert(w into x[o])[o]), same width -> insert(v into x[o])
  if (auto inner = dest.getDefiningOp<InsertOp>())
    if (inner.getOffset() == off &&
        inner.getValue().getType() == value.getType()) {
      getDestMutable().assign(inner.getDest());
      return getResult();
    }
  return {};
}

//===----------------------------------------------------------------------===//
// FlagOpOp
//===----------------------------------------------------------------------===//

LogicalResult FlagOpOp::verify() {
  FlagOp kind = getKind();
  auto args = getArgs();
  if (args.size() != flagOpArity(kind))
    return emitOpError("'") << stringifyFlagOp(kind) << "' takes "
                            << flagOpArity(kind) << " operands, got "
                            << args.size();
  if (!isFlagDefined(getFlag(), kind))
    return emitOpError("'") << stringifyFlagOp(kind) << "' does not define "
                            << stringifyFlagKind(getFlag());
  Type ty = args[0].getType();
  if (widthOf(ty) < 8)
    return emitOpError("operands must be at least 8 bits wide");
  if (args.size() > 1 && args[1].getType() != ty)
    return emitOpError("operand types must match");
  if (args.size() > 2 && !args[2].getType().isInteger(1))
    return emitOpError("carry operand must be i1");
  return success();
}

OpFoldResult FlagOpOp::fold(FoldAdaptor adaptor) {
  // CF and OF of a bitwise operation are always clear.
  if (getKind() == FlagOp::logic &&
      (getFlag() == FlagKind::cf || getFlag() == FlagKind::of))
    return IntegerAttr::get(getType(), 0);
  SmallVector<APInt, 3> vals;
  for (Attribute a : adaptor.getArgs()) {
    auto c = dyn_cast_if_present<IntegerAttr>(a);
    if (!c)
      return {};
    vals.push_back(c.getValue());
  }
  bool v = evalFlag(getFlag(), getKind(), vals);
  return IntegerAttr::get(getType(), APInt(1, v));
}

//===----------------------------------------------------------------------===//
// Memory
//===----------------------------------------------------------------------===//

static LogicalResult verifyAccessWidth(Operation *op, Type t) {
  if (widthOf(t) % 8 != 0)
    return op->emitOpError("access width must be a multiple of 8 bits");
  return success();
}

LogicalResult LoadOp::verify() { return verifyAccessWidth(*this, getType()); }

LogicalResult StoreOp::verify() {
  return verifyAccessWidth(*this, getValue().getType());
}

//===----------------------------------------------------------------------===//
// Store-to-load forwarding
//
// A load looks back along its memory chain. Addresses are compared as
// base + constant offset (same SSA base, or both absolute): a store to
// bytes disjoint from the load's is skipped, a store covering them gives
// the value (little endian), anything else (another base, a partial
// overlap, a merge or a call) stops the walk. Exact, and independent of
// any stack-pointer analysis: obfuscated code parks constants in stack
// slots it addresses through a merged rsp, where stack promotion cannot
// follow it.
//===----------------------------------------------------------------------===//

namespace {
/// addr = base + off, base null for an absolute address.
std::pair<Value, int64_t> baseOffset(Value a) {
  int64_t off = 0;
  for (unsigned i = 0; i < 8; ++i) {
    APInt c;
    if (matchPattern(a, m_ConstantInt(&c)))
      return {Value(), off + c.getSExtValue()};
    if (auto add = a.getDefiningOp<arith::AddIOp>()) {
      if (matchPattern(add.getRhs(), m_ConstantInt(&c))) {
        off += c.getSExtValue();
        a = add.getLhs();
        continue;
      }
      if (matchPattern(add.getLhs(), m_ConstantInt(&c))) {
        off += c.getSExtValue();
        a = add.getRhs();
        continue;
      }
    }
    if (auto sub = a.getDefiningOp<arith::SubIOp>())
      if (matchPattern(sub.getRhs(), m_ConstantInt(&c))) {
        off -= c.getSExtValue();
        a = sub.getLhs();
        continue;
      }
    break;
  }
  return {a, off};
}

/// The value of the `size` bytes at base + lo in memory state `tok`, built
/// from stores along the chain (shifts, truncations, and masks where a
/// narrower store wrote part of them), or null. Never reads an earlier
/// memory state: the token is linear (lowering reads real memory).
/// With a null `rw` only checks that it can (engaged result, null value).
std::optional<Value> valueAt(PatternRewriter *rw, Location loc, Value base,
                             int64_t lo, int64_t size, Value tok,
                             unsigned depth) {
  if (depth > 8)
    return std::nullopt;
  for (unsigned steps = 0; steps < 1024; ++steps) {
    auto st = tok.getDefiningOp<StoreOp>();
    if (!st) {
      // Into the only predecessor: its memory state is this block's, and
      // what it defines dominates the load. A base that is an argument of
      // this block becomes the incoming value.
      auto arg = dyn_cast<BlockArgument>(tok);
      if (!arg)
        return std::nullopt;
      Block *blk = arg.getOwner();
      // Exactly one incoming edge: a block with one predecessor can still
      // be entered over two edges with different operands
      // (cond_br %c, ^b(%x), ^b(%y)).
      if (blk->isEntryBlock() || blk->hasNoPredecessors() ||
          std::next(blk->pred_begin()) != blk->pred_end())
        return std::nullopt;
      Block *pred = *blk->pred_begin();
      if (pred == blk)
        return std::nullopt;
      auto br = dyn_cast<BranchOpInterface>(pred->getTerminator());
      if (!br)
        return std::nullopt;
      SuccessorOperands so =
          br.getSuccessorOperands(blk->pred_begin().getSuccessorIndex());
      Value in = so[arg.getArgNumber()];
      if (!in)
        return std::nullopt;
      if (base) {
        auto barg = dyn_cast<BlockArgument>(base);
        if (barg && barg.getOwner() == blk) {
          Value inBase = so[barg.getArgNumber()];
          if (!inBase)
            return std::nullopt;
          auto [b2, o2] = baseOffset(inBase);
          base = b2;
          lo += o2;
        } else if (base.getParentBlock() == blk) {
          return std::nullopt; // defined here: no earlier store can use it
        }
      }
      tok = in;
      continue;
    }
    auto [sbase, slo] = baseOffset(st.getAddr());
    if (sbase != base)
      return std::nullopt;
    int64_t ssize = widthOf(st.getValue().getType()) / 8;
    if (lo + size <= slo || slo + ssize <= lo) {
      tok = st.getMem();
      continue;
    }
    Value v = st.getValue();
    if (lo >= slo && lo + size <= slo + ssize) {
      // Covered: the loaded bytes of the stored value (little endian).
      if (!rw)
        return Value();
      PatternRewriter &rewriter = *rw;
      Type ty = rewriter.getIntegerType(8 * size);
      if (lo > slo)
        v = arith::ShRUIOp::create(
            rewriter, loc, v,
            arith::ConstantIntOp::create(rewriter, loc, v.getType(),
                                         8 * (lo - slo)));
      if (size < ssize)
        v = arith::TruncIOp::create(rewriter, loc, ty, v);
      return v;
    }
    if (slo >= lo && slo + ssize <= lo + size) {
      // A narrower store inside the loaded bytes: insert it into the value
      // the bytes had before.
      std::optional<Value> oldv =
          valueAt(rw, loc, base, lo, size, st.getMem(), depth + 1);
      if (!oldv)
        return std::nullopt;
      if (!rw)
        return Value();
      PatternRewriter &rewriter = *rw;
      Type ty = rewriter.getIntegerType(8 * size);
      Value old = *oldv;
      unsigned shift = 8 * (slo - lo);
      APInt mask = APInt::getBitsSet(8 * size, shift, shift + 8 * ssize);
      Value keep = arith::AndIOp::create(
          rewriter, loc, old,
          arith::ConstantOp::create(rewriter, loc, ty,
                                    rewriter.getIntegerAttr(ty, ~mask)));
      Value ins = arith::ExtUIOp::create(rewriter, loc, ty, v);
      if (shift)
        ins = arith::ShLIOp::create(
            rewriter, loc, ins,
            arith::ConstantIntOp::create(rewriter, loc, ty, shift));
      return arith::OrIOp::create(rewriter, loc, keep, ins);
    }
    return std::nullopt; // partial overlap
  }
  return std::nullopt;
}

struct ForwardStoreToLoad : OpRewritePattern<LoadOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(LoadOp ld,
                                PatternRewriter &rewriter) const override {
    auto [base, lo] = baseOffset(ld.getAddr());
    int64_t size = widthOf(ld.getType()) / 8;
    // Check first: a pattern that fails must not have changed anything.
    if (!valueAt(nullptr, ld.getLoc(), base, lo, size, ld.getMem(), 0))
      return failure();
    OpBuilder::InsertionGuard g(rewriter);
    rewriter.setInsertionPoint(ld);
    Value v = *valueAt(&rewriter, ld.getLoc(), base, lo, size, ld.getMem(), 0);
    rewriter.replaceOp(ld, v);
    return success();
  }
};
} // namespace

void LoadOp::getCanonicalizationPatterns(RewritePatternSet &results,
                                         MLIRContext *ctx) {
  results.add<ForwardStoreToLoad>(ctx);
}

//===----------------------------------------------------------------------===//
// Flag-condition canonicalization
//
// Rewrites flags (and the condition-code combinations of them) whose
// meaning is a plain integer comparison into arith.cmpi. Each rewrite is a
// standard identity of the flag definitions in FlagSemantics.cpp, which
// kraftwerk-flagcheck validates against hardware.
//===----------------------------------------------------------------------===//

namespace {

using arith::CmpIPredicate;

/// Matches `mach.flag <f>, <kind>(...)` and returns it.
FlagOpOp matchFlag(Value v, FlagKind f, FlagOp kind) {
  auto op = v.getDefiningOp<FlagOpOp>();
  if (op && op.getFlag() == f && op.getKind() == kind)
    return op;
  return {};
}

/// zf/cf of sub, zf of inc/dec, zf/sf of logic -> cmpi.
struct FlagToCmp : OpRewritePattern<FlagOpOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(FlagOpOp op,
                                PatternRewriter &rewriter) const override {
    auto args = op.getArgs();
    std::optional<CmpIPredicate> pred;
    Value lhs, rhs;
    if (op.getKind() == FlagOp::sub) {
      lhs = args[0];
      rhs = args[1];
      if (op.getFlag() == FlagKind::zf)
        pred = CmpIPredicate::eq;
      else if (op.getFlag() == FlagKind::cf)
        pred = CmpIPredicate::ult;
    } else if ((op.getKind() == FlagOp::dec || op.getKind() == FlagOp::inc) &&
               op.getFlag() == FlagKind::zf) {
      // dec a sets ZF iff a == 1; inc a iff a == -1.
      lhs = args[0];
      pred = CmpIPredicate::eq;
      rhs = arith::ConstantOp::create(
          rewriter, op.getLoc(), lhs.getType(),
          rewriter.getIntegerAttr(lhs.getType(),
                                  op.getKind() == FlagOp::dec ? 1 : -1));
    } else if (op.getKind() == FlagOp::logic) {
      lhs = args[0];
      if (op.getFlag() == FlagKind::zf)
        pred = CmpIPredicate::eq;
      else if (op.getFlag() == FlagKind::sf)
        pred = CmpIPredicate::slt;
      if (pred)
        rhs = arith::ConstantOp::create(
            rewriter, op.getLoc(), lhs.getType(),
            rewriter.getIntegerAttr(lhs.getType(), 0));
    }
    if (!pred)
      return failure();
    rewriter.replaceOpWithNewOp<arith::CmpIOp>(op, *pred, lhs, rhs);
    return success();
  }
};

/// sf(sub a,b) ^ of(sub a,b) -> a <s b   (the L condition)
struct SignedLessFromFlags : OpRewritePattern<arith::XOrIOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(arith::XOrIOp op,
                                PatternRewriter &rewriter) const override {
    if (!op.getType().isInteger(1))
      return failure();
    for (auto [x, y] : {std::pair(op.getLhs(), op.getRhs()),
                        std::pair(op.getRhs(), op.getLhs())}) {
      auto sf = matchFlag(x, FlagKind::sf, FlagOp::sub);
      auto of = matchFlag(y, FlagKind::of, FlagOp::sub);
      if (sf && of && sf.getArgs() == of.getArgs()) {
        rewriter.replaceOpWithNewOp<arith::CmpIOp>(
            op, CmpIPredicate::slt, sf.getArgs()[0], sf.getArgs()[1]);
        return success();
      }
    }
    return failure();
  }
};

/// (a <u b) | (a == b) -> a <=u b; same for signed (the BE / LE conditions).
struct OrEqualCmp : OpRewritePattern<arith::OrIOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(arith::OrIOp op,
                                PatternRewriter &rewriter) const override {
    auto l = op.getLhs().getDefiningOp<arith::CmpIOp>();
    auto r = op.getRhs().getDefiningOp<arith::CmpIOp>();
    if (!l || !r || l.getLhs() != r.getLhs() || l.getRhs() != r.getRhs())
      return failure();
    if (r.getPredicate() != CmpIPredicate::eq)
      std::swap(l, r);
    if (r.getPredicate() != CmpIPredicate::eq)
      return failure();
    CmpIPredicate p;
    switch (l.getPredicate()) {
    case CmpIPredicate::ult: p = CmpIPredicate::ule; break;
    case CmpIPredicate::slt: p = CmpIPredicate::sle; break;
    case CmpIPredicate::ugt: p = CmpIPredicate::uge; break;
    case CmpIPredicate::sgt: p = CmpIPredicate::sge; break;
    default: return failure();
    }
    rewriter.replaceOpWithNewOp<arith::CmpIOp>(op, p, l.getLhs(),
                                               l.getRhs());
    return success();
  }
};

} // namespace

void FlagOpOp::getCanonicalizationPatterns(RewritePatternSet &results,
                                           MLIRContext *context) {
  // SignedLessFromFlags must see sf/of before FlagToCmp touches them; it
  // only consumes sf/of, which FlagToCmp never rewrites for sub.
  results.add<FlagToCmp, SignedLessFromFlags, OrEqualCmp>(context);
}

//===----------------------------------------------------------------------===//
// Rotates through the carry by a constant (rcl/rcr)
//
// The semantics rotate the w+1 bits CF:a. With a constant count n
// (1 <= n <= w; rcr by n is rcl by w+1-n), the low w bits are
//   (a << n) | (CF << (n-1)) | (a >> (w+1-n))
// (no first term for n == w, no last for n == 1): w-bit arithmetic that
// MBA simplification and LLVM understand, instead of i33/i65 rotates.
//===----------------------------------------------------------------------===//

namespace {
std::optional<std::pair<Value, int64_t>> constShift(Value v, bool left) {
  APInt k;
  if (left) {
    if (auto s = v.getDefiningOp<arith::ShLIOp>())
      if (matchPattern(s.getRhs(), m_ConstantInt(&k)))
        return std::make_pair(s.getLhs(), k.getSExtValue());
  } else if (auto s = v.getDefiningOp<arith::ShRUIOp>()) {
    if (matchPattern(s.getRhs(), m_ConstantInt(&k)))
      return std::make_pair(s.getLhs(), k.getSExtValue());
  }
  return std::nullopt;
}

/// x == zext(a : iw) | (zext(c : i1) << w) (either order): a and c.
std::optional<std::pair<Value, Value>> carryConcat(Value x, unsigned w) {
  auto o = x.getDefiningOp<arith::OrIOp>();
  if (!o)
    return std::nullopt;
  for (auto [lo, hi] : {std::pair{o.getLhs(), o.getRhs()},
                        std::pair{o.getRhs(), o.getLhs()}}) {
    auto za = lo.getDefiningOp<arith::ExtUIOp>();
    auto sh = constShift(hi, true);
    if (!za || !sh || sh->second != int64_t(w))
      continue;
    auto zc = sh->first.getDefiningOp<arith::ExtUIOp>();
    if (!zc || widthOf(za.getIn().getType()) != w ||
        widthOf(zc.getIn().getType()) != 1)
      continue;
    return std::make_pair(za.getIn(), zc.getIn());
  }
  return std::nullopt;
}

struct NarrowCarryRotate : OpRewritePattern<arith::TruncIOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(arith::TruncIOp tr,
                                PatternRewriter &rewriter) const override {
    unsigned w = widthOf(tr.getType());
    if (widthOf(tr.getIn().getType()) != w + 1)
      return failure();
    auto o = tr.getIn().getDefiningOp<arith::OrIOp>();
    if (!o)
      return failure();
    for (auto [l, r] : {std::pair{o.getLhs(), o.getRhs()},
                        std::pair{o.getRhs(), o.getLhs()}}) {
      auto sl = constShift(l, true), sr = constShift(r, false);
      if (!sl || !sr || sl->first != sr->first ||
          sl->second + sr->second != int64_t(w) + 1 || sl->second < 1 ||
          sl->second > int64_t(w))
        continue;
      auto ac = carryConcat(sl->first, w);
      if (!ac)
        continue;
      auto [a, c] = *ac;
      int64_t n = sl->second;
      Location loc = tr.getLoc();
      Type ty = tr.getType();
      auto cst = [&](int64_t v) {
        return arith::ConstantIntOp::create(rewriter, loc, ty, v);
      };
      Value cf = arith::ExtUIOp::create(rewriter, loc, ty, c);
      Value res = n > 1 ? Value(arith::ShLIOp::create(rewriter, loc, cf, cst(n - 1)))
                        : cf;
      if (n < int64_t(w))
        res = arith::OrIOp::create(
            rewriter, loc, arith::ShLIOp::create(rewriter, loc, a, cst(n)), res);
      if (n > 1)
        res = arith::OrIOp::create(
            rewriter, loc, res,
            arith::ShRUIOp::create(rewriter, loc, a, cst(int64_t(w) + 1 - n)));
      rewriter.replaceOp(tr, res);
      return success();
    }
    return failure();
  }
};
} // namespace

namespace {
/// The rotate in mach form: r = or(shl(X, n), shr(X, w+1-n)) with
/// X = concat(a : iw, cf : i1), 1 <= n <= w: a, cf, n.
struct CarryRotate {
  Value a, cf;
  int64_t n;
};
std::optional<CarryRotate> carryRotate(Value r) {
  auto o = r.getDefiningOp<arith::OrIOp>();
  if (!o)
    return std::nullopt;
  unsigned w1 = widthOf(r.getType());
  for (auto [l, rr] : {std::pair{o.getLhs(), o.getRhs()},
                       std::pair{o.getRhs(), o.getLhs()}}) {
    auto sl = constShift(l, true), sr = constShift(rr, false);
    if (!sl || !sr || sl->first != sr->first ||
        sl->second + sr->second != int64_t(w1) || sl->second < 1 ||
        sl->second >= int64_t(w1))
      continue;
    auto cat = sl->first.getDefiningOp<ConcatOp>();
    if (!cat || cat.getParts().size() != 2 ||
        widthOf(cat.getParts()[0].getType()) != w1 - 1 ||
        widthOf(cat.getParts()[1].getType()) != 1)
      continue;
    return CarryRotate{cat.getParts()[0], cat.getParts()[1], sl->second};
  }
  return std::nullopt;
}

/// mach form of NarrowCarryRotate: slice(r)[0] : i(w+1) -> iw, and the new
/// CF slice(shr(r, w))[0] -> i1, which is bit w-n of a.
struct NarrowCarryRotateSlice : OpRewritePattern<SliceOp> {
  using OpRewritePattern::OpRewritePattern;
  LogicalResult matchAndRewrite(SliceOp sl,
                                PatternRewriter &rewriter) const override {
    if (sl.getOffset() != 0)
      return failure();
    Location loc = sl.getLoc();
    unsigned w = widthOf(sl.getType());
    Value in = sl.getInput();
    if (w == 1) {
      // The carry out: bit w of the rotated value.
      auto sh = constShift(in, false);
      if (!sh)
        return failure();
      auto cr = carryRotate(sh->first);
      if (!cr || sh->second != int64_t(widthOf(cr->a.getType())))
        return failure();
      int64_t wa = widthOf(cr->a.getType());
      rewriter.replaceOpWithNewOp<SliceOp>(sl, sl.getType(), cr->a,
                                           uint32_t(wa - cr->n));
      return success();
    }
    if (widthOf(in.getType()) != w + 1)
      return failure();
    auto cr = carryRotate(in);
    if (!cr)
      return failure();
    Type ty = sl.getType();
    int64_t n = cr->n;
    auto cst = [&](int64_t v) {
      return arith::ConstantIntOp::create(rewriter, loc, ty, v);
    };
    Value cf = arith::ExtUIOp::create(rewriter, loc, ty, cr->cf);
    Value res =
        n > 1 ? Value(arith::ShLIOp::create(rewriter, loc, cf, cst(n - 1))) : cf;
    if (n < int64_t(w))
      res = arith::OrIOp::create(
          rewriter, loc, arith::ShLIOp::create(rewriter, loc, cr->a, cst(n)), res);
    if (n > 1)
      res = arith::OrIOp::create(
          rewriter, loc, res,
          arith::ShRUIOp::create(rewriter, loc, cr->a, cst(int64_t(w) + 1 - n)));
    rewriter.replaceOp(sl, res);
    return success();
  }
};
} // namespace

void MachDialect::getCanonicalizationPatterns(RewritePatternSet &results) const {
  results.add<NarrowCarryRotate, NarrowCarryRotateSlice>(getContext());
}
