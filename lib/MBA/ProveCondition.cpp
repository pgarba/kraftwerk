//===- ProveCondition.cpp - Opaque predicates in arith code ---------------===//
//
// proveConstantCondition decides whether an i1 value computed by arith ops
// is the same for every input: its cone (up to 300 ops, eight inputs that
// the cone does not compute itself) is evaluated on sample inputs, and if
// every sample agrees, Z3 must prove the value constant. Used by control
// flow resolution for opaque predicates (Resolve.h, proveCondition); the
// caller expands mach.flag/slice/insert into arith first.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/MBA/MBA.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/IR/Matchers.h"
#include "llvm/ADT/DenseMap.h"

#include <z3++.h>

#include <random>
#include <set>

using namespace mlir;
using llvm::APInt;

namespace {

unsigned widthOf(Value v) {
  auto t = dyn_cast<IntegerType>(v.getType());
  return t ? t.getWidth() : 0;
}

bool supported(Operation *op) {
  if (!op || op->getNumResults() != 1 || !widthOf(op->getResult(0)))
    return false;
  return isa<arith::AddIOp, arith::SubIOp, arith::MulIOp, arith::AndIOp,
             arith::OrIOp, arith::XOrIOp, arith::ShLIOp, arith::ShRUIOp,
             arith::ShRSIOp, arith::ExtUIOp, arith::ExtSIOp, arith::TruncIOp,
             arith::CmpIOp, arith::SelectOp, arith::MaxUIOp, arith::MinUIOp,
             arith::MaxSIOp, arith::MinSIOp>(op);
}

struct Cone {
  std::vector<Operation *> ops; // operands first
  std::vector<Value> leaves;
};

bool build(Value root, Cone &c, unsigned maxOps, unsigned maxLeaves) {
  std::set<void *> seen;
  std::function<bool(Value)> visit = [&](Value v) -> bool {
    if (!seen.insert(v.getAsOpaquePointer()).second)
      return true;
    if (matchPattern(v, m_Constant()))
      return true;
    Operation *op = v.getDefiningOp();
    if (!supported(op)) {
      if (!widthOf(v))
        return false;
      c.leaves.push_back(v);
      return c.leaves.size() <= maxLeaves;
    }
    if (c.ops.size() >= maxOps)
      return false;
    for (Value o : op->getOperands())
      if (!visit(o))
        return false;
    c.ops.push_back(op);
    return true;
  };
  return visit(root);
}

std::optional<APInt> constOf(Value v) {
  APInt k;
  if (matchPattern(v, m_ConstantInt(&k)))
    return k;
  return std::nullopt;
}

std::optional<APInt> evaluate(const Cone &c, Value root,
                              const std::vector<APInt> &in) {
  llvm::DenseMap<Value, APInt> val;
  for (unsigned k = 0; k < c.leaves.size(); ++k)
    val[c.leaves[k]] = in[k];
  auto get = [&](Value v) -> std::optional<APInt> {
    if (auto k = constOf(v))
      return k;
    auto it = val.find(v);
    if (it == val.end())
      return std::nullopt;
    return it->second;
  };
  for (Operation *op : c.ops) {
    unsigned w = widthOf(op->getResult(0));
    auto a = get(op->getOperand(0));
    if (!a)
      return std::nullopt;
    std::optional<APInt> b;
    if (op->getNumOperands() > 1) {
      b = get(op->getOperand(1));
      if (!b)
        return std::nullopt;
    }
    APInt r(w, 0);
    if (isa<arith::AddIOp>(op)) r = *a + *b;
    else if (isa<arith::SubIOp>(op)) r = *a - *b;
    else if (isa<arith::MulIOp>(op)) r = *a * *b;
    else if (isa<arith::AndIOp>(op)) r = *a & *b;
    else if (isa<arith::OrIOp>(op)) r = *a | *b;
    else if (isa<arith::XOrIOp>(op)) r = *a ^ *b;
    else if (isa<arith::ShLIOp, arith::ShRUIOp, arith::ShRSIOp>(op)) {
      if (b->uge(w))
        return std::nullopt; // poison
      r = isa<arith::ShLIOp>(op)    ? a->shl(*b)
          : isa<arith::ShRUIOp>(op) ? a->lshr(*b)
                                    : a->ashr(*b);
    } else if (isa<arith::ExtUIOp>(op)) r = a->zext(w);
    else if (isa<arith::ExtSIOp>(op)) r = a->sext(w);
    else if (isa<arith::TruncIOp>(op)) r = a->trunc(w);
    else if (auto cmp = dyn_cast<arith::CmpIOp>(op)) {
      bool v = false;
      switch (cmp.getPredicate()) {
      case arith::CmpIPredicate::eq: v = *a == *b; break;
      case arith::CmpIPredicate::ne: v = *a != *b; break;
      case arith::CmpIPredicate::ult: v = a->ult(*b); break;
      case arith::CmpIPredicate::ule: v = a->ule(*b); break;
      case arith::CmpIPredicate::ugt: v = a->ugt(*b); break;
      case arith::CmpIPredicate::uge: v = a->uge(*b); break;
      case arith::CmpIPredicate::slt: v = a->slt(*b); break;
      case arith::CmpIPredicate::sle: v = a->sle(*b); break;
      case arith::CmpIPredicate::sgt: v = a->sgt(*b); break;
      case arith::CmpIPredicate::sge: v = a->sge(*b); break;
      }
      r = APInt(1, v);
    } else if (auto sel = dyn_cast<arith::SelectOp>(op)) {
      auto f = get(sel.getFalseValue());
      if (!f)
        return std::nullopt;
      r = a->isZero() ? *f : *b;
    } else if (isa<arith::MaxUIOp>(op)) r = llvm::APIntOps::umax(*a, *b);
    else if (isa<arith::MinUIOp>(op)) r = llvm::APIntOps::umin(*a, *b);
    else if (isa<arith::MaxSIOp>(op)) r = llvm::APIntOps::smax(*a, *b);
    else if (isa<arith::MinSIOp>(op)) r = llvm::APIntOps::smin(*a, *b);
    else
      return std::nullopt;
    val[op->getResult(0)] = r;
  }
  return val[root];
}

std::optional<z3::expr> encode(z3::context &z, const Cone &c, Value root,
                               const std::vector<z3::expr> &vars) {
  llvm::DenseMap<Value, unsigned> idx;
  std::vector<z3::expr> terms;
  for (unsigned k = 0; k < c.leaves.size(); ++k) {
    idx[c.leaves[k]] = terms.size();
    terms.push_back(vars[k]);
  }
  auto get = [&](Value v) -> std::optional<z3::expr> {
    if (auto k = constOf(v)) {
      llvm::SmallString<64> s;
      k->toStringUnsigned(s, 10);
      return z.bv_val(s.c_str(), k->getBitWidth());
    }
    auto it = idx.find(v);
    if (it == idx.end())
      return std::nullopt;
    return terms[it->second];
  };
  for (Operation *op : c.ops) {
    unsigned w = widthOf(op->getResult(0));
    auto a = get(op->getOperand(0));
    if (!a)
      return std::nullopt;
    std::optional<z3::expr> b;
    if (op->getNumOperands() > 1) {
      b = get(op->getOperand(1));
      if (!b)
        return std::nullopt;
    }
    std::optional<z3::expr> r;
    if (isa<arith::AddIOp>(op)) r = *a + *b;
    else if (isa<arith::SubIOp>(op)) r = *a - *b;
    else if (isa<arith::MulIOp>(op)) r = *a * *b;
    else if (isa<arith::AndIOp>(op)) r = *a & *b;
    else if (isa<arith::OrIOp>(op)) r = *a | *b;
    else if (isa<arith::XOrIOp>(op)) r = *a ^ *b;
    else if (isa<arith::ShLIOp>(op)) r = z3::shl(*a, *b);
    else if (isa<arith::ShRUIOp>(op)) r = z3::lshr(*a, *b);
    else if (isa<arith::ShRSIOp>(op)) r = z3::ashr(*a, *b);
    else if (isa<arith::ExtUIOp>(op)) r = z3::zext(*a, w - a->get_sort().bv_size());
    else if (isa<arith::ExtSIOp>(op)) r = z3::sext(*a, w - a->get_sort().bv_size());
    else if (isa<arith::TruncIOp>(op)) r = a->extract(w - 1, 0);
    else if (auto cmp = dyn_cast<arith::CmpIOp>(op)) {
      z3::expr cond = z.bool_val(false);
      switch (cmp.getPredicate()) {
      case arith::CmpIPredicate::eq: cond = *a == *b; break;
      case arith::CmpIPredicate::ne: cond = *a != *b; break;
      case arith::CmpIPredicate::ult: cond = z3::ult(*a, *b); break;
      case arith::CmpIPredicate::ule: cond = z3::ule(*a, *b); break;
      case arith::CmpIPredicate::ugt: cond = z3::ugt(*a, *b); break;
      case arith::CmpIPredicate::uge: cond = z3::uge(*a, *b); break;
      case arith::CmpIPredicate::slt: cond = *a < *b; break;
      case arith::CmpIPredicate::sle: cond = *a <= *b; break;
      case arith::CmpIPredicate::sgt: cond = *a > *b; break;
      case arith::CmpIPredicate::sge: cond = *a >= *b; break;
      }
      r = z3::ite(cond, z.bv_val(1, 1), z.bv_val(0, 1));
    } else if (auto sel = dyn_cast<arith::SelectOp>(op)) {
      auto f = get(sel.getFalseValue());
      if (!f)
        return std::nullopt;
      r = z3::ite(*a == z.bv_val(1, 1), *b, *f);
    } else if (isa<arith::MaxUIOp>(op)) r = z3::ite(z3::ugt(*a, *b), *a, *b);
    else if (isa<arith::MinUIOp>(op)) r = z3::ite(z3::ult(*a, *b), *a, *b);
    else if (isa<arith::MaxSIOp>(op)) r = z3::ite(*a > *b, *a, *b);
    else if (isa<arith::MinSIOp>(op)) r = z3::ite(*a < *b, *a, *b);
    else
      return std::nullopt;
    idx[op->getResult(0)] = terms.size();
    terms.push_back(*r);
  }
  return terms[idx[root]];
}

std::vector<std::vector<APInt>> samples(const std::vector<unsigned> &widths) {
  std::mt19937_64 rng(0x726573);
  std::vector<std::vector<APInt>> out;
  auto special = [](unsigned w, unsigned k) {
    switch (k % 7) {
    case 0: return APInt(w, 0);
    case 1: return APInt(w, 1, false, true);
    case 2: return APInt::getAllOnes(w);
    case 3: return APInt::getSignedMinValue(w);
    case 4: return APInt::getSignedMaxValue(w);
    case 5: return w > 1 ? APInt(w, 2, false, true) : APInt(w, 0);
    default: return APInt::getAllOnes(w) - 1;
    }
  };
  for (unsigned k = 0; k < 160; ++k) {
    std::vector<APInt> in;
    for (unsigned j = 0; j < widths.size(); ++j) {
      unsigned w = widths[j];
      if (k < 21) {
        in.push_back(special(w, k / (j % 3 + 1) + j));
      } else {
        APInt v(w, 0);
        for (unsigned q = 0; q < (w + 63) / 64; ++q)
          v |= APInt(64, rng()).zextOrTrunc(w).shl(64 * q);
        in.push_back(v);
      }
    }
    out.push_back(std::move(in));
  }
  return out;
}

} // namespace

std::optional<bool> kraftwerk::mba::proveConstantCondition(Value cond) {
  if (widthOf(cond) != 1 || matchPattern(cond, m_Constant()))
    return std::nullopt;
  Cone c;
  if (!build(cond, c, 300, 8) || c.ops.size() < 2 || c.leaves.empty())
    return std::nullopt;
  std::vector<unsigned> widths;
  for (Value l : c.leaves)
    widths.push_back(widthOf(l));
  std::optional<bool> value;
  for (auto &in : samples(widths)) {
    auto v = evaluate(c, cond, in);
    if (!v)
      return std::nullopt;
    if (value && *value != v->getBoolValue())
      return std::nullopt;
    value = v->getBoolValue();
  }
  z3::context z;
  std::vector<z3::expr> vars;
  for (unsigned k = 0; k < widths.size(); ++k)
    vars.push_back(z.bv_const(("c" + std::to_string(k)).c_str(), widths[k]));
  auto e = encode(z, c, cond, vars);
  if (!e)
    return std::nullopt;
  z3::solver s(z);
  z3::params p(z);
  p.set("timeout", 2000u);
  s.set(p);
  s.add(*e != z.bv_val(*value ? 1 : 0, 1));
  if (s.check() != z3::unsat)
    return std::nullopt;
  return value;
}
