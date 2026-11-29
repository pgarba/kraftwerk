//===- Resolve.cpp - Iterative control-flow resolution --------------------===//
//
// liftFunctionResolved repeats: lift (with what is known so far), simplify
// a copy (canonicalize/CSE without region simplification, so blocks keep
// their identity and address; read-only image loads; stack promotion), then
// look at the reachable code:
//
// - a conditional branch the simplifier turned into an unconditional one
//   has a constant condition: the next lift decodes only the taken side
//   (the other becomes a stub that continues at its address, so the lift
//   stays exact; a decision whose stub is reachable again is revoked);
// - a mach.jump_indirect whose target is constant gets that target;
// - a jump table: target = K + ext(load(C + idx * s)) or load(C + idx * s),
//   with the index range bounded by dominating comparisons (ConstantRange
//   over arith, refined on the branch edges) and the table in a read-only
//   segment, gets every executable entry.
//
// The lifter turns known targets into cf.switch with a mach.jump_indirect
// default, so incomplete or over-approximated target sets are never wrong.
// Iteration stops when nothing new is learnt.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Target/X86/Resolve.h"
#include "kraftwerk/Conversion/Passes.h"

#include "kraftwerk/Dialect/Mach/MachOps.h"
#include "kraftwerk/Support/BinaryImage.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Dominance.h"
#include "mlir/IR/Matchers.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Transforms/GreedyPatternRewriteDriver.h"
#include "mlir/Transforms/Passes.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/InstrTypes.h"

#include <set>

using namespace mlir;
using namespace kraftwerk;
using namespace kraftwerk::x86;
using llvm::ConstantRange;

namespace {

std::optional<uint64_t> addrOf(Location loc) {
  auto nl = dyn_cast<NameLoc>(loc);
  if (!nl)
    return std::nullopt;
  StringRef n = nl.getName().getValue();
  n.consume_front("0x");
  uint64_t a;
  if (n.getAsInteger(16, a))
    return std::nullopt;
  return a;
}

std::optional<int64_t> constOf(Value v) {
  APInt c;
  if (matchPattern(v, m_ConstantInt(&c)) && c.getBitWidth() <= 64)
    return c.getSExtValue();
  return std::nullopt;
}

llvm::CmpInst::Predicate toLLVM(arith::CmpIPredicate p) {
  using P = arith::CmpIPredicate;
  using L = llvm::CmpInst;
  switch (p) {
  case P::eq: return L::ICMP_EQ;
  case P::ne: return L::ICMP_NE;
  case P::slt: return L::ICMP_SLT;
  case P::sle: return L::ICMP_SLE;
  case P::sgt: return L::ICMP_SGT;
  case P::sge: return L::ICMP_SGE;
  case P::ult: return L::ICMP_ULT;
  case P::ule: return L::ICMP_ULE;
  case P::ugt: return L::ICMP_UGT;
  case P::uge: return L::ICMP_UGE;
  }
  llvm_unreachable("predicate");
}

/// The single constant `v` has on every path: a constant, or block
/// arguments/selects through which only that constant flows (a register
/// holding the image base across loops).
std::optional<int64_t> uniqueConstant(Value v) {
  if (auto k = constOf(v))
    return k;
  std::optional<int64_t> found;
  llvm::DenseSet<Value> seen;
  SmallVector<Value> work{v};
  while (!work.empty()) {
    Value x = work.pop_back_val();
    if (auto k = constOf(x)) {
      if (found && *found != *k)
        return std::nullopt;
      found = k;
      continue;
    }
    if (!seen.insert(x).second)
      continue;
    if (seen.size() > 20000)
      return std::nullopt;
    if (auto sel = x.getDefiningOp<arith::SelectOp>()) {
      work.push_back(sel.getTrueValue());
      work.push_back(sel.getFalseValue());
      continue;
    }
    auto arg = dyn_cast<BlockArgument>(x);
    if (!arg || arg.getOwner()->isEntryBlock())
      return std::nullopt;
    Block *blk = arg.getOwner();
    for (auto it = blk->pred_begin(); it != blk->pred_end(); ++it) {
      auto br = dyn_cast<BranchOpInterface>((*it)->getTerminator());
      if (!br)
        return std::nullopt;
      Value in = br.getSuccessorOperands(it.getSuccessorIndex())
                     [arg.getArgNumber()];
      if (!in)
        return std::nullopt;
      work.push_back(in);
    }
  }
  return found;
}

/// addr = C + sum(scale * value) for the affine parts of an address.
struct Affine {
  int64_t c = 0;
  SmallVector<std::pair<Value, int64_t>> terms;
};
bool decompose(Value v, int64_t scale, Affine &out, unsigned depth = 0);

/// Unsigned ranges of integer values, refined by the conditions of the
/// branch edges that lead to the point of use.
class RangeAnalysis {
public:
  RangeAnalysis(func::FuncOp fn, const BinaryImage &image)
      : dom(fn), image(image) {}

  ConstantRange rangeAt(Value v, Block *at, unsigned depth = 0) {
    unsigned w = v.getType().getIntOrFloatBitWidth();
    if (depth > 24)
      return ConstantRange::getFull(w);
    // Memoized: without it, merges of merges (and table loads feeding
    // tables) are re-evaluated once per path, exponentially. Every result
    // is an over-approximation (also those cut short by the depth limit or
    // a cycle), so reusing one is sound.
    auto key = std::make_pair(v, at);
    auto it = memo.find(key);
    if (it != memo.end())
      return it->second;
    ConstantRange r = refine(structural(v, at, depth), v, at);
    memo.try_emplace(key, r);
    return r;
  }

private:
  DominanceInfo dom;
  const BinaryImage &image;
  llvm::DenseSet<Value> active; // block arguments being evaluated
  llvm::DenseMap<std::pair<Value, Block *>, ConstantRange> memo;

  /// Conditions on the single-predecessor edges from `at` up the chain.
  ConstantRange refine(ConstantRange r, Value v, Block *at) {
    Block *blk = at;
    for (unsigned steps = 0; blk && steps < 32; ++steps) {
      Block *pred = blk->getSinglePredecessor();
      if (!pred)
        break;
      if (auto br = dyn_cast<cf::CondBranchOp>(pred->getTerminator()))
        if (br.getTrueDest() != br.getFalseDest())
          r = r.intersectWith(
              edgeRegion(br.getCondition(), v, br.getTrueDest() == blk, r));
      blk = pred;
    }
    return r;
  }

  /// Values of `v` allowed on the edge where `cond` is `taken`, given that
  /// `v` is already known to lie in `cur`.
  ConstantRange edgeRegion(Value cond, Value v, bool taken,
                           const ConstantRange &cur) {
    unsigned w = cur.getBitWidth();
    auto full = ConstantRange::getFull(w);
    // not(c) is xori(c, true).
    if (auto x = cond.getDefiningOp<arith::XOrIOp>())
      if (auto k = constOf(x.getRhs()); k && (*k & 1))
        return edgeRegion(x.getLhs(), v, !taken, cur);
    auto cmp = cond.getDefiningOp<arith::CmpIOp>();
    if (!cmp)
      return full;
    auto pred = toLLVM(cmp.getPredicate());
    Value side = cmp.getLhs(), other = cmp.getRhs();
    if (!constOf(other)) {
      std::swap(side, other);
      pred = llvm::CmpInst::getSwappedPredicate(pred);
    }
    auto k = constOf(other);
    if (!k)
      return full;
    // The compared value is v, or its low bits (cmp ebp, 6 bounds rbp when
    // its upper bits are known to be zero).
    unsigned sw = side.getType().getIntOrFloatBitWidth();
    bool lowBits = false;
    if (side != v) {
      Value in;
      if (auto sl = side.getDefiningOp<mach::SliceOp>(); sl && sl.getOffset() == 0)
        in = sl.getInput();
      else if (auto tr = side.getDefiningOp<arith::TruncIOp>())
        in = tr.getIn();
      if (in != v || cur.getUnsignedMax().getActiveBits() > sw)
        return full;
      lowBits = true;
    }
    if (!taken)
      pred = llvm::CmpInst::getInversePredicate(pred);
    ConstantRange r = ConstantRange::makeAllowedICmpRegion(
        pred, ConstantRange(APInt(sw, uint64_t(*k), /*isSigned=*/true)));
    return lowBits ? r.zeroExtend(w) : r;
  }

  ConstantRange structural(Value v, Block *at, unsigned depth) {
    unsigned w = v.getType().getIntOrFloatBitWidth();
    auto full = ConstantRange::getFull(w);
    APInt c;
    if (matchPattern(v, m_ConstantInt(&c)))
      return ConstantRange(c);
    if (auto arg = dyn_cast<BlockArgument>(v)) {
      Block *blk = arg.getOwner();
      if (blk->isEntryBlock() || !active.insert(v).second)
        return full;
      ConstantRange u = ConstantRange::getEmpty(w);
      for (auto it = blk->pred_begin(); it != blk->pred_end(); ++it) {
        auto br = dyn_cast<BranchOpInterface>((*it)->getTerminator());
        Value in = br ? br.getSuccessorOperands(it.getSuccessorIndex())
                            [arg.getArgNumber()]
                      : Value();
        if (!in) {
          u = full;
          break;
        }
        ConstantRange r = rangeAt(in, *it, depth + 1);
        if (auto cbr = dyn_cast<cf::CondBranchOp>((*it)->getTerminator()))
          if (cbr.getTrueDest() != cbr.getFalseDest())
            r = r.intersectWith(edgeRegion(cbr.getCondition(), in,
                                           cbr.getTrueDest() == blk, r));
        u = u.unionWith(r);
      }
      active.erase(v);
      return u;
    }
    Operation *op = v.getDefiningOp();
    auto sub = [&](Value x) { return rangeAt(x, at, depth + 1); };
    if (auto e = dyn_cast<arith::ExtUIOp>(op))
      return sub(e.getIn()).zeroExtend(w);
    if (auto e = dyn_cast<arith::ExtSIOp>(op))
      return sub(e.getIn()).signExtend(w);
    if (auto t = dyn_cast<arith::TruncIOp>(op))
      return sub(t.getIn()).truncate(w);
    // A load from a read-only table at a bounded index: the values there
    // (two-level jump tables index a byte table first).
    if (auto ld = dyn_cast<mach::LoadOp>(op))
      return tableLoadRange(ld, at, depth, w);
    // A value inserted into zero (xor edx, edx; seta dl).
    if (auto ins = dyn_cast<mach::InsertOp>(op)) {
      APInt d;
      if (matchPattern(ins.getDest(), m_ConstantInt(&d)) && d.isZero())
        return sub(ins.getValue())
            .zeroExtend(w)
            .shl(ConstantRange(APInt(w, ins.getOffset())));
      return full;
    }
    if (auto s = dyn_cast<mach::SliceOp>(op)) {
      ConstantRange in = sub(s.getInput());
      if (s.getOffset() == 0)
        return in.truncate(w);
      return full;
    }
    if (auto a = dyn_cast<arith::AddIOp>(op))
      return sub(a.getLhs()).add(sub(a.getRhs()));
    if (auto a = dyn_cast<arith::SubIOp>(op))
      return sub(a.getLhs()).sub(sub(a.getRhs()));
    if (auto a = dyn_cast<arith::MulIOp>(op))
      return sub(a.getLhs()).multiply(sub(a.getRhs()));
    if (auto a = dyn_cast<arith::AndIOp>(op))
      return sub(a.getLhs()).binaryAnd(sub(a.getRhs()));
    if (auto a = dyn_cast<arith::ShLIOp>(op))
      return sub(a.getLhs()).shl(sub(a.getRhs()));
    if (auto a = dyn_cast<arith::ShRUIOp>(op))
      return sub(a.getLhs()).lshr(sub(a.getRhs()));
    if (auto a = dyn_cast<arith::SelectOp>(op))
      return sub(a.getTrueValue()).unionWith(sub(a.getFalseValue()));
    if (auto a = dyn_cast<arith::MinUIOp>(op))
      return sub(a.getLhs()).umin(sub(a.getRhs()));
    return full;
  }

  ConstantRange tableLoadRange(mach::LoadOp ld, Block *at, unsigned depth,
                               unsigned w) {
    auto full = ConstantRange::getFull(w);
    Affine a;
    if (!decompose(ld.getAddr(), 1, a) || a.terms.size() != 1 ||
        a.terms[0].second <= 0)
      return full;
    ConstantRange r = rangeAt(a.terms[0].first, at, depth + 1);
    if (r.isFullSet() || r.isWrappedSet() || r.isEmptySet() ||
        (r.getUnsignedMax() - r.getUnsignedMin()).ugt(4096))
      return full;
    ConstantRange out = ConstantRange::getEmpty(w);
    for (uint64_t i = r.getUnsignedMin().getZExtValue();
         i <= r.getUnsignedMax().getZExtValue(); ++i) {
      ArrayRef<uint8_t> bytes = image.readOnlyBytes(
          uint64_t(a.c) + i * uint64_t(a.terms[0].second), w / 8);
      if (bytes.empty())
        return full;
      APInt v(w, 0);
      for (unsigned b = 0; b < w / 8; ++b)
        v.insertBits(APInt(8, bytes[b]), 8 * b);
      out = out.unionWith(ConstantRange(v));
    }
    return out;
  }
};

bool decompose(Value v, int64_t scale, Affine &out, unsigned depth) {
  if (depth > 16)
    return false;
  if (auto k = uniqueConstant(v)) {
    out.c += scale * *k;
    return true;
  }
  if (auto a = v.getDefiningOp<arith::AddIOp>())
    return decompose(a.getLhs(), scale, out, depth + 1) &&
           decompose(a.getRhs(), scale, out, depth + 1);
  if (auto a = v.getDefiningOp<arith::SubIOp>())
    return decompose(a.getLhs(), scale, out, depth + 1) &&
           decompose(a.getRhs(), -scale, out, depth + 1);
  if (auto m = v.getDefiningOp<arith::MulIOp>()) {
    if (auto k = constOf(m.getRhs()))
      return decompose(m.getLhs(), scale * *k, out, depth + 1);
    if (auto k = constOf(m.getLhs()))
      return decompose(m.getRhs(), scale * *k, out, depth + 1);
  }
  if (auto s = v.getDefiningOp<arith::ShLIOp>())
    if (auto k = constOf(s.getRhs()); k && *k >= 0 && *k < 32)
      return decompose(s.getLhs(), scale << *k, out, depth + 1);
  out.terms.push_back({v, scale});
  return true;
}

class Resolver {
public:
  Resolver(const BinaryImage &image, const ResolveOptions &opts)
      : image(image), opts(opts) {}

  /// Targets of `target` (the operand of a jump_indirect), or empty.
  std::vector<uint64_t> targetsOf(Value target, Block *at, RangeAnalysis &ra,
                                  bool &isTable, uint64_t jumpAddr = 0) {
    isTable = false;
    if (auto k = constOf(target)) {
      if (image.isExecutable(uint64_t(*k)))
        return {uint64_t(*k)};
      return {};
    }
    // A merge of constants (block arguments, selects): code shared between
    // places that pass their continuation in a register.
    {
      std::vector<uint64_t> set;
      llvm::DenseSet<Value> seen;
      if (constantsOf(target, set, seen, 0) && !set.empty()) {
        std::vector<uint64_t> out;
        for (uint64_t t : set)
          if (image.isExecutable(t) && !llvm::is_contained(out, t))
            out.push_back(t);
        if (!out.empty())
          return out;
      }
    }
    // target = K + ext(entry) or entry, entry = load(C + idx * s).
    int64_t base = 0;
    Value entry = target;
    bool sext = false;
    if (auto add = target.getDefiningOp<arith::AddIOp>()) {
      if (auto k = uniqueConstant(add.getRhs())) {
        base = *k;
        entry = add.getLhs();
      } else if (auto k2 = uniqueConstant(add.getLhs())) {
        base = *k2;
        entry = add.getRhs();
      }
    }
    if (auto e = entry.getDefiningOp<arith::ExtSIOp>()) {
      entry = e.getIn();
      sext = true;
    } else if (auto e = entry.getDefiningOp<arith::ExtUIOp>()) {
      entry = e.getIn();
    }
    auto ld = entry.getDefiningOp<mach::LoadOp>();
    if (!ld)
      return {};
    unsigned ew = ld.getType().getIntOrFloatBitWidth();
    if (ew != 32 && ew != 64)
      return {};
    Affine a;
    if (!decompose(ld.getAddr(), 1, a) || a.terms.size() != 1)
      return {};
    auto [idx, scale] = a.terms[0];
    if (scale <= 0)
      return {};
    auto tableEntry = [&](uint64_t i) -> std::optional<uint64_t> {
      uint64_t addr = uint64_t(a.c) + i * uint64_t(scale);
      ArrayRef<uint8_t> bytes = image.readOnlyBytes(addr, ew / 8);
      if (bytes.empty())
        return std::nullopt;
      uint64_t e = 0;
      for (unsigned j = 0; j < ew / 8; ++j)
        e |= uint64_t(bytes[j]) << (8 * j);
      if (ew == 32)
        e = sext ? uint64_t(int64_t(int32_t(e))) : uint64_t(uint32_t(e));
      return uint64_t(base) + e;
    };
    ConstantRange r = ra.rangeAt(idx, at);
    std::vector<uint64_t> out;
    // A table is contiguous and does not reach into the next known
    // function (MSVC puts tables in .text, right before it). An index range
    // wider than the table (a proven but loose bound) ends at the first
    // entry that is not a code address. Cases only say "if the target is
    // X, continue at X", so dropping some keeps the lift exact.
    const std::vector<uint64_t> &starts = image.functions();
    auto nextStart = std::upper_bound(starts.begin(), starts.end(),
                                      uint64_t(a.c));
    uint64_t limit = nextStart == starts.end() ? ~0ull : *nextStart;
    auto inTable = [&](uint64_t i) {
      return uint64_t(a.c) + i * uint64_t(scale) + ew / 8 <= limit;
    };
    bool bounded = !r.isFullSet() && !r.isWrappedSet() && !r.isEmptySet() &&
                   !(r.getUnsignedMax() - r.getUnsignedMin())
                        .ugt(opts.maxTableEntries);
    if (bounded) {
      uint64_t lo = r.getUnsignedMin().getZExtValue();
      uint64_t hi = r.getUnsignedMax().getZExtValue();
      for (uint64_t i = lo; i <= hi && inTable(i); ++i) {
        auto t = tableEntry(i);
        if (!t && i == lo)
          return {}; // not a constant table
        if (!t || !image.isExecutable(*t))
          break;
        if (!llvm::is_contained(out, *t))
          out.push_back(*t);
      }
      if (out.empty())
        return {};
    } else {
      // No bound in sight (often checked by the caller). Cases are only
      // "if target == X go to X", so any set is correct: take entries from
      // index 0 while they point at code near the jump.
      uint64_t jmp = jumpAddr;
      for (uint64_t i = 0; i < opts.maxScannedEntries && inTable(i); ++i) {
        auto t = tableEntry(i);
        if (!t || !image.isExecutable(*t) ||
            (*t > jmp ? *t - jmp : jmp - *t) > opts.scanDistance)
          break;
        if (!llvm::is_contained(out, *t))
          out.push_back(*t);
      }
      if (out.empty())
        return {};
    }
    isTable = true;
    return out;
  }

  /// Collects the values `v` can have if all of them are constants that
  /// flow through block arguments and selects; false otherwise. A worklist,
  /// since every block passes the whole state on (long chains).
  bool constantsOf(Value v, std::vector<uint64_t> &out,
                   llvm::DenseSet<Value> &seen, unsigned) {
    SmallVector<Value> work{v};
    while (!work.empty()) {
      Value x = work.pop_back_val();
      if (seen.size() > 50000 || out.size() > opts.maxTableEntries)
        return false;
      if (auto k = constOf(x)) {
        if (!llvm::is_contained(out, uint64_t(*k)))
          out.push_back(uint64_t(*k));
        continue;
      }
      if (!seen.insert(x).second)
        continue;
      if (auto sel = x.getDefiningOp<arith::SelectOp>()) {
        work.push_back(sel.getTrueValue());
        work.push_back(sel.getFalseValue());
        continue;
      }
      auto arg = dyn_cast<BlockArgument>(x);
      if (!arg || arg.getOwner()->isEntryBlock())
        return false;
      Block *blk = arg.getOwner();
      if (blk->hasNoPredecessors())
        continue; // unreachable: contributes nothing
      for (auto it = blk->pred_begin(); it != blk->pred_end(); ++it) {
        auto br = dyn_cast<BranchOpInterface>((*it)->getTerminator());
        if (!br)
          return false;
        SuccessorOperands so = br.getSuccessorOperands(it.getSuccessorIndex());
        Value in = so[arg.getArgNumber()];
        if (!in)
          return false;
        work.push_back(in);
      }
    }
    return true;
  }

  const BinaryImage &image;
  const ResolveOptions &opts;
};

/// The successor a terminator takes for sure, if its condition is constant.
Block *constantSuccessor(Operation *term) {
  if (auto br = dyn_cast<cf::CondBranchOp>(term)) {
    APInt c;
    if (matchPattern(br.getCondition(), m_ConstantInt(&c)))
      return c.isZero() ? br.getFalseDest() : br.getTrueDest();
  }
  if (auto sw = dyn_cast<cf::SwitchOp>(term)) {
    APInt c;
    if (!matchPattern(sw.getFlag(), m_ConstantInt(&c)))
      return nullptr;
    if (auto cases = sw.getCaseValues())
      for (auto [i, v] : llvm::enumerate(cases->getValues<APInt>()))
        if (v == c)
          return sw.getCaseDestinations()[i];
    return sw.getDefaultDestination();
  }
  return nullptr;
}

/// Blocks reachable from the entry, not following edges that a constant
/// condition rules out.
llvm::DenseSet<Block *> reachable(func::FuncOp fn) {
  llvm::DenseSet<Block *> seen;
  SmallVector<Block *> work{&fn.getBody().front()};
  while (!work.empty()) {
    Block *b = work.pop_back_val();
    if (!seen.insert(b).second)
      continue;
    if (Block *only = constantSuccessor(b->getTerminator())) {
      work.push_back(only);
      continue;
    }
    for (Block *s : b->getSuccessors())
      work.push_back(s);
  }
  return seen;
}

/// Canonicalization with every pattern except control flow's, so blocks
/// (and the lifter's block addresses) stay as they are and a constant
/// condition stays visible on its branch.
struct CanonicalizeKeepCFGPass
    : PassWrapper<CanonicalizeKeepCFGPass, OperationPass<func::FuncOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(CanonicalizeKeepCFGPass)
  StringRef getArgument() const override { return "kraftwerk-canonicalize-keep-cfg"; }
  LogicalResult initialize(MLIRContext *ctx) override {
    RewritePatternSet pats(ctx);
    for (Dialect *d : ctx->getLoadedDialects())
      if (d->getNamespace() != cf::ControlFlowDialect::getDialectNamespace())
        d->getCanonicalizationPatterns(pats);
    for (RegisteredOperationName op : ctx->getRegisteredOperations())
      if (op.getDialectNamespace() !=
          cf::ControlFlowDialect::getDialectNamespace())
        op.getCanonicalizationPatterns(pats, ctx);
    patterns = std::make_shared<FrozenRewritePatternSet>(std::move(pats));
    return success();
  }
  void runOnOperation() override {
    GreedyRewriteConfig cfg;
    cfg.setRegionSimplificationLevel(GreedySimplifyRegionLevel::Disabled);
    (void)applyPatternsGreedily(getOperation(), *patterns, cfg);
  }
  std::shared_ptr<FrozenRewritePatternSet> patterns;
};

void addSimplify(OpPassManager &pm, const BinaryImage &image,
                 const PromoteStackOptions &stack) {
  auto canon = [&] {
    pm.addNestedPass<func::FuncOp>(std::make_unique<CanonicalizeKeepCFGPass>());
    pm.addPass(createCSEPass());
  };
  canon();
  pm.addNestedPass<func::FuncOp>(createFoldImageLoadsPass(image));
  // With a calling convention, callee-saved registers survive calls (a
  // table index kept in rbx/rbp across a call stays bounded).
  if (stack.convention != Convention::None)
    pm.addNestedPass<func::FuncOp>(createPruneStatePass(stack.convention));
  for (int round = 0; round < 2; ++round) {
    pm.addNestedPass<func::FuncOp>(createPromoteStackPass(stack));
    canon();
  }
}

} // namespace

FailureOr<func::FuncOp> kraftwerk::x86::liftFunctionResolved(
    ModuleOp module, const BinaryImage &image, uint64_t entry, StringRef name,
    const LiftOptions &options, const ResolveOptions &resolve,
    ResolveStats *stats) {
  MLIRContext *ctx = module.getContext();
  LiftOptions opts = options;
  opts.stubUntranslatable = true;
  opts.emitStateWrapper = false;
  ResolveStats local;
  ResolveStats &st = stats ? *stats : local;
  Resolver resolver(image, resolve);
  std::set<uint64_t> revokedBranches;

  for (unsigned iter = 0; iter < resolve.maxIterations; ++iter) {
    if (resolve.cancel && resolve.cancel->load())
      return emitError(UnknownLoc::get(ctx), "resolution cancelled");
    st.iterations = iter + 1;
    OwningOpRef<ModuleOp> scratch = ModuleOp::create(UnknownLoc::get(ctx));
    LiftOptions::Info info;
    opts.info = &info;
    auto fn = liftFunction(*scratch, image, entry, name, opts);
    opts.info = nullptr;
    if (failed(fn))
      return failure();
    PassManager pm(ctx);
    addSimplify(pm, image, resolve.stack);
    if (failed(pm.run(*scratch)))
      return failure();

    bool changed = false;
    llvm::DenseSet<Block *> live = reachable(*fn);
    RangeAnalysis ra(*fn, image);
    for (Block *blk : live) {
      Operation *term = blk->getTerminator();
      auto at = addrOf(term->getLoc());
      if (!at)
        continue;
      // A jcc whose condition is constant.
      if (auto br = dyn_cast<cf::CondBranchOp>(term)) {
        Block *only = constantSuccessor(br);
        if (!only || !info.condBranches.count(*at) ||
            opts.branchTaken.count(*at) || revokedBranches.count(*at))
          continue;
        auto dst = info.blockAddrs.find(only);
        if (dst == info.blockAddrs.end())
          continue;
        opts.branchTaken[*at] = dst->second;
        ++st.foldedBranches;
        changed = true;
        continue;
      }
      auto jmp = dyn_cast<mach::JumpIndirectOp>(term);
      if (!jmp)
        continue;
      // A reachable stub of a branch decision: the proof no longer holds.
      if (info.stubs.count(*at)) {
        for (auto &[jcc, untaken] : info.untaken)
          if (untaken == *at && !opts.branchProven.count(jcc) &&
              opts.branchTaken.erase(jcc)) {
            // Never decided again: a revoked decision could otherwise come
            // back while the code that broke it is not lifted, and cycle.
            revokedBranches.insert(jcc);
            ++st.revoked;
            changed = true;
          }
        continue;
      }
      if (!info.indirectJumps.count(*at))
        continue;
      bool isTable = false;
      std::vector<uint64_t> targets =
          resolver.targetsOf(jmp.getTarget(), blk, ra, isTable, *at);
      if (targets.empty())
        continue;
      auto &known = opts.indirectTargets[*at];
      bool added = false;
      for (uint64_t t : targets)
        if (!llvm::is_contained(known, t)) {
          known.push_back(t);
          added = true;
        }
      if (added) {
        changed = true;
        if (isTable)
          ++st.tables;
        else
          ++st.constantTargets;
      }
    }
    // Opaque predicates: conditions that do not fold but are constant for
    // all inputs. The prover sees a copy with mach ops expanded into arith;
    // the copy keeps the block structure (no region simplification), so its
    // blocks map to the original ones by position.
    if (resolve.proveCondition) {
      std::vector<std::pair<uint64_t, cf::CondBranchOp>> cands;
      for (Block *blk : live)
        if (auto br = dyn_cast<cf::CondBranchOp>(blk->getTerminator()))
          if (auto at = addrOf(br->getLoc());
              at && info.condBranches.count(*at) &&
              !opts.branchTaken.count(*at) && !revokedBranches.count(*at) &&
              !constantSuccessor(br) && br.getTrueDest() != br.getFalseDest())
            cands.push_back({*at, br});
      if (!cands.empty()) {
        OwningOpRef<ModuleOp> copy = ModuleOp::create(UnknownLoc::get(ctx));
        auto clone = cast<func::FuncOp>(fn->getOperation()->clone());
        copy->push_back(clone);
        RewritePatternSet pats(ctx);
        populateMachExpandPatterns(pats);
        GreedyRewriteConfig cfg;
        cfg.setRegionSimplificationLevel(GreedySimplifyRegionLevel::Disabled);
        (void)applyPatternsGreedily(clone, std::move(pats), cfg);
        llvm::DenseMap<Block *, Block *> toClone;
        for (auto [a, b] : llvm::zip(fn->getBody(), clone.getBody()))
          toClone[&a] = &b;
        for (auto &[at, br] : cands) {
          Block *cb = toClone.lookup(br->getBlock());
          auto cbr = cb ? dyn_cast<cf::CondBranchOp>(cb->getTerminator())
                        : cf::CondBranchOp();
          if (!cbr)
            continue;
          std::optional<bool> v = resolve.proveCondition(cbr.getCondition());
          if (!v)
            continue;
          auto dst = info.blockAddrs.find(*v ? br.getTrueDest()
                                             : br.getFalseDest());
          if (dst == info.blockAddrs.end())
            continue;
          opts.branchTaken[at] = dst->second;
          opts.branchProven.insert(at);
          ++st.provenBranches;
          ++st.foldedBranches;
          changed = true;
        }
      }
    }
    if (!changed)
      break;
  }

  // Final lift with everything learnt.
  opts.emitStateWrapper = options.emitStateWrapper;
  auto fn = liftFunction(module, image, entry, name, opts);
  if (succeeded(fn)) {
    st.unresolved = 0;
    fn->walk([&](mach::JumpIndirectOp) { ++st.unresolved; });
  }
  st.indirectTargets = opts.indirectTargets;
  st.branchTaken = opts.branchTaken;
  st.branchProven = opts.branchProven;
  return fn;
}
