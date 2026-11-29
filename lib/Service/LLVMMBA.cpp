//===- LLVMMBA.cpp - Simplify MBAs in LLVM IR by fitting and proving ------===//
//
// Obfuscators hide simple operations behind carries and wide intermediate
// values (rcr/adc chains become i65 arithmetic, rotates, selects of carry
// bits), which the mach-level SiMBA pass cannot take apart. Here every
// integer expression cone with one or two variable inputs is evaluated on
// sample inputs; when a simple form fits all samples (x ^ c, x + c,
// a*x + c, x & c, x | c, or a*x + b*y + c*(x & y) + d), Z3 must prove it
// equal to the cone for all inputs before it replaces the cone.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Service/LLVMMBA.h"

#ifdef KRAFTWERK_HAVE_SIMBA

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Transforms/Utils/Local.h"

#include <z3++.h>

#include <random>
#include <set>

using namespace kraftwerk;
using namespace kraftwerk::service;
using llvm::APInt;

namespace {

bool supported(const llvm::Instruction *i) {
  if (!i->getType()->isIntegerTy() || i->getType()->getIntegerBitWidth() > 128)
    return false;
  if (auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(i)) {
    switch (bo->getOpcode()) {
    case llvm::Instruction::Add:
    case llvm::Instruction::Sub:
    case llvm::Instruction::Mul:
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
    case llvm::Instruction::AShr:
      return true;
    default:
      return false;
    }
  }
  if (llvm::isa<llvm::ZExtInst, llvm::SExtInst, llvm::TruncInst,
                llvm::ICmpInst, llvm::SelectInst, llvm::FreezeInst>(i))
    return true;
  if (auto *ii = llvm::dyn_cast<llvm::IntrinsicInst>(i)) {
    switch (ii->getIntrinsicID()) {
    case llvm::Intrinsic::fshl:
    case llvm::Intrinsic::fshr:
    case llvm::Intrinsic::bswap:
    case llvm::Intrinsic::umin:
    case llvm::Intrinsic::umax:
    case llvm::Intrinsic::smin:
    case llvm::Intrinsic::smax:
      return true;
    default:
      return false;
    }
  }
  return false;
}

struct Cone {
  std::vector<llvm::Instruction *> ops; // operands before users
  std::vector<llvm::Value *> leaves;
  bool arith = false, bitwise = false, wide = false;
};

bool buildCone(llvm::Instruction *root, Cone &c, unsigned maxOps) {
  std::set<llvm::Value *> seen;
  std::function<bool(llvm::Value *)> visit = [&](llvm::Value *v) -> bool {
    if (!seen.insert(v).second)
      return true;
    if (llvm::isa<llvm::Constant>(v))
      return true;
    auto *i = llvm::dyn_cast<llvm::Instruction>(v);
    // An extension of an outside value is an input itself (the extended
    // value), so narrow inputs can join full-width forms.
    if (i && i != root && llvm::isa<llvm::ZExtInst, llvm::SExtInst>(i)) {
      auto *src = llvm::dyn_cast<llvm::Instruction>(i->getOperand(0));
      if (!src || !supported(src)) {
        c.leaves.push_back(v);
        return true;
      }
    }
    if (!i || !supported(i) || i->getFunction() != root->getFunction()) {
      if (!v->getType()->isIntegerTy())
        return false;
      c.leaves.push_back(v);
      return true;
    }
    if (c.ops.size() >= maxOps)
      return false;
    for (llvm::Value *o : i->operands())
      if (!llvm::isa<llvm::Function>(o) && !visit(o))
        return false;
    c.ops.push_back(i);
    unsigned op = i->getOpcode();
    if (op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
        op == llvm::Instruction::Mul)
      c.arith = true;
    if (op == llvm::Instruction::And || op == llvm::Instruction::Or ||
        op == llvm::Instruction::Xor || op == llvm::Instruction::LShr ||
        op == llvm::Instruction::AShr || llvm::isa<llvm::SelectInst>(i) ||
        llvm::isa<llvm::IntrinsicInst>(i))
      c.bitwise = true;
    if (i->getType()->getIntegerBitWidth() >
        root->getType()->getIntegerBitWidth())
      c.wide = true;
    return true;
  };
  return visit(root);
}

/// Evaluates the cone with the leaves set to `in`.
std::optional<APInt> evaluate(const Cone &c, llvm::Instruction *root,
                              const std::vector<APInt> &in) {
  llvm::DenseMap<llvm::Value *, APInt> val;
  for (unsigned k = 0; k < c.leaves.size(); ++k)
    val[c.leaves[k]] = in[k];
  auto get = [&](llvm::Value *v) -> std::optional<APInt> {
    if (auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v))
      return ci->getValue();
    auto it = val.find(v);
    if (it == val.end())
      return std::nullopt; // poison/undef constants and the like
    return it->second;
  };
  for (llvm::Instruction *i : c.ops) {
    unsigned w = i->getType()->getIntegerBitWidth();
    auto a = get(i->getOperand(0));
    if (!a)
      return std::nullopt;
    APInt r(w, 0);
    if (auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(i)) {
      auto b = get(bo->getOperand(1));
      if (!b)
        return std::nullopt;
      switch (bo->getOpcode()) {
      case llvm::Instruction::Add: r = *a + *b; break;
      case llvm::Instruction::Sub: r = *a - *b; break;
      case llvm::Instruction::Mul: r = *a * *b; break;
      case llvm::Instruction::And: r = *a & *b; break;
      case llvm::Instruction::Or: r = *a | *b; break;
      case llvm::Instruction::Xor: r = *a ^ *b; break;
      case llvm::Instruction::Shl:
        if (b->uge(w)) return std::nullopt;
        r = a->shl(*b);
        break;
      case llvm::Instruction::LShr:
        if (b->uge(w)) return std::nullopt;
        r = a->lshr(*b);
        break;
      case llvm::Instruction::AShr:
        if (b->uge(w)) return std::nullopt;
        r = a->ashr(*b);
        break;
      default: return std::nullopt;
      }
    } else if (llvm::isa<llvm::ZExtInst>(i)) {
      r = a->zext(w);
    } else if (llvm::isa<llvm::SExtInst>(i)) {
      r = a->sext(w);
    } else if (llvm::isa<llvm::TruncInst>(i)) {
      r = a->trunc(w);
    } else if (llvm::isa<llvm::FreezeInst>(i)) {
      r = *a;
    } else if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(i)) {
      auto b = get(cmp->getOperand(1));
      if (!b)
        return std::nullopt;
      r = APInt(1, llvm::ICmpInst::compare(*a, *b, cmp->getPredicate()));
    } else if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(i)) {
      auto t = get(sel->getTrueValue()), f = get(sel->getFalseValue());
      if (!t || !f)
        return std::nullopt;
      r = a->isZero() ? *f : *t;
    } else if (auto *ii = llvm::dyn_cast<llvm::IntrinsicInst>(i)) {
      switch (ii->getIntrinsicID()) {
      case llvm::Intrinsic::bswap: r = a->byteSwap(); break;
      case llvm::Intrinsic::fshl:
      case llvm::Intrinsic::fshr: {
        auto b = get(ii->getOperand(1)), s = get(ii->getOperand(2));
        if (!b || !s)
          return std::nullopt;
        unsigned sh = unsigned(s->urem(w));
        APInt hi = a->zext(2 * w).shl(w) | b->zext(2 * w);
        r = ii->getIntrinsicID() == llvm::Intrinsic::fshl
                ? hi.shl(sh).lshr(w).trunc(w)
                : hi.lshr(sh).trunc(w);
        break;
      }
      case llvm::Intrinsic::umin:
      case llvm::Intrinsic::umax:
      case llvm::Intrinsic::smin:
      case llvm::Intrinsic::smax: {
        auto b = get(ii->getOperand(1));
        if (!b)
          return std::nullopt;
        auto id = ii->getIntrinsicID();
        r = id == llvm::Intrinsic::umin   ? llvm::APIntOps::umin(*a, *b)
            : id == llvm::Intrinsic::umax ? llvm::APIntOps::umax(*a, *b)
            : id == llvm::Intrinsic::smin ? llvm::APIntOps::smin(*a, *b)
                                          : llvm::APIntOps::smax(*a, *b);
        break;
      }
      default: return std::nullopt;
      }
    } else {
      return std::nullopt;
    }
    val[i] = r;
  }
  return val[root];
}

/// The cone as a Z3 bit-vector term over the leaves `vars`.
std::optional<z3::expr> encode(z3::context &z, const Cone &c,
                               llvm::Instruction *root,
                               const std::vector<z3::expr> &vars) {
  llvm::DenseMap<llvm::Value *, unsigned> idx;
  std::vector<z3::expr> terms;
  for (unsigned k = 0; k < c.leaves.size(); ++k) {
    idx[c.leaves[k]] = terms.size();
    terms.push_back(vars[k]);
  }
  auto get = [&](llvm::Value *v) -> std::optional<z3::expr> {
    if (auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v)) {
      llvm::SmallString<64> s;
      ci->getValue().toStringUnsigned(s, 10);
      return z.bv_val(s.c_str(), ci->getBitWidth());
    }
    auto it = idx.find(v);
    if (it == idx.end())
      return std::nullopt;
    return terms[it->second];
  };
  for (llvm::Instruction *i : c.ops) {
    unsigned w = i->getType()->getIntegerBitWidth();
    auto a = get(i->getOperand(0));
    if (!a)
      return std::nullopt;
    std::optional<z3::expr> r;
    if (auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(i)) {
      auto b = get(bo->getOperand(1));
      if (!b)
        return std::nullopt;
      switch (bo->getOpcode()) {
      case llvm::Instruction::Add: r = *a + *b; break;
      case llvm::Instruction::Sub: r = *a - *b; break;
      case llvm::Instruction::Mul: r = *a * *b; break;
      case llvm::Instruction::And: r = *a & *b; break;
      case llvm::Instruction::Or: r = *a | *b; break;
      case llvm::Instruction::Xor: r = *a ^ *b; break;
      case llvm::Instruction::Shl: r = z3::shl(*a, *b); break;
      case llvm::Instruction::LShr: r = z3::lshr(*a, *b); break;
      case llvm::Instruction::AShr: r = z3::ashr(*a, *b); break;
      default: return std::nullopt;
      }
    } else if (llvm::isa<llvm::ZExtInst>(i)) {
      r = z3::zext(*a, w - a->get_sort().bv_size());
    } else if (llvm::isa<llvm::SExtInst>(i)) {
      r = z3::sext(*a, w - a->get_sort().bv_size());
    } else if (llvm::isa<llvm::TruncInst>(i)) {
      r = a->extract(w - 1, 0);
    } else if (llvm::isa<llvm::FreezeInst>(i)) {
      r = *a;
    } else if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(i)) {
      auto b = get(cmp->getOperand(1));
      if (!b)
        return std::nullopt;
      z3::expr cond = z.bool_val(false);
      switch (cmp->getPredicate()) {
      case llvm::CmpInst::ICMP_EQ: cond = *a == *b; break;
      case llvm::CmpInst::ICMP_NE: cond = *a != *b; break;
      case llvm::CmpInst::ICMP_ULT: cond = z3::ult(*a, *b); break;
      case llvm::CmpInst::ICMP_ULE: cond = z3::ule(*a, *b); break;
      case llvm::CmpInst::ICMP_UGT: cond = z3::ugt(*a, *b); break;
      case llvm::CmpInst::ICMP_UGE: cond = z3::uge(*a, *b); break;
      case llvm::CmpInst::ICMP_SLT: cond = *a < *b; break;
      case llvm::CmpInst::ICMP_SLE: cond = *a <= *b; break;
      case llvm::CmpInst::ICMP_SGT: cond = *a > *b; break;
      case llvm::CmpInst::ICMP_SGE: cond = *a >= *b; break;
      default: return std::nullopt;
      }
      r = z3::ite(cond, z.bv_val(1, 1), z.bv_val(0, 1));
    } else if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(i)) {
      auto t = get(sel->getTrueValue()), f = get(sel->getFalseValue());
      if (!t || !f)
        return std::nullopt;
      r = z3::ite(*a == z.bv_val(1, 1), *t, *f);
    } else if (auto *ii = llvm::dyn_cast<llvm::IntrinsicInst>(i)) {
      switch (ii->getIntrinsicID()) {
      case llvm::Intrinsic::bswap: {
        z3::expr acc = a->extract(7, 0);
        for (unsigned k = 1; k < w / 8; ++k)
          acc = z3::concat(acc, a->extract(8 * k + 7, 8 * k));
        r = acc;
        break;
      }
      case llvm::Intrinsic::fshl:
      case llvm::Intrinsic::fshr: {
        auto b = get(ii->getOperand(1)), s = get(ii->getOperand(2));
        if (!b || !s)
          return std::nullopt;
        z3::expr cat = z3::concat(*a, *b);
        z3::expr sh = z3::zext(z3::urem(*s, z.bv_val(w, w)), w);
        r = ii->getIntrinsicID() == llvm::Intrinsic::fshl
                ? z3::shl(cat, sh).extract(2 * w - 1, w)
                : z3::lshr(cat, sh).extract(w - 1, 0);
        break;
      }
      case llvm::Intrinsic::umin:
      case llvm::Intrinsic::umax:
      case llvm::Intrinsic::smin:
      case llvm::Intrinsic::smax: {
        auto b = get(ii->getOperand(1));
        if (!b)
          return std::nullopt;
        auto id = ii->getIntrinsicID();
        z3::expr lt = id == llvm::Intrinsic::umin || id == llvm::Intrinsic::umax
                          ? z3::ult(*a, *b)
                          : *a < *b;
        bool takeA = id == llvm::Intrinsic::umin || id == llvm::Intrinsic::smin;
        r = takeA ? z3::ite(lt, *a, *b) : z3::ite(lt, *b, *a);
        break;
      }
      default: return std::nullopt;
      }
    } else {
      return std::nullopt;
    }
    idx[i] = terms.size();
    terms.push_back(*r);
  }
  return terms[idx[root]];
}

/// A simple replacement: kind and constants.
struct Form {
  enum Kind { XorC, AddC, Affine, AndC, OrC, Linear2, LinearN } kind;
  APInt a, b, c, d; // meaning depends on kind
  std::string text;
  std::vector<APInt> coef = {}; // LinearN: one per leaf, constant in d
};

std::string hexs(const APInt &v) {
  llvm::SmallString<40> s;
  v.toStringUnsigned(s, 16);
  return "0x" + std::string(s);
}

std::vector<std::vector<APInt>> samples(unsigned n, unsigned w) {
  std::mt19937_64 rng(0x4d4241);
  std::vector<APInt> special = {APInt(w, 0),
                                APInt(w, 1),
                                APInt(w, 2),
                                APInt::getAllOnes(w),
                                APInt::getAllOnes(w) - 1,
                                APInt::getSignedMinValue(w),
                                APInt::getSignedMaxValue(w),
                                APInt::getSplat(w, APInt(8, 0x55)),
                                APInt::getSplat(w, APInt(8, 0xaa))};
  std::vector<std::vector<APInt>> out;
  auto rnd = [&] {
    APInt v(w, 0);
    for (unsigned k = 0; k < (w + 63) / 64; ++k)
      v |= APInt(64, rng()).zextOrTrunc(w).shl(64 * k);
    return v;
  };
  for (unsigned k = 0; k < 96; ++k) {
    std::vector<APInt> in;
    for (unsigned j = 0; j < n; ++j)
      in.push_back(k < special.size() * special.size()
                       ? special[(j ? k / special.size() : k) % special.size()]
                       : rnd());
    out.push_back(std::move(in));
  }
  return out;
}

std::optional<Form> fit(const Cone &c, llvm::Instruction *root) {
  unsigned w = root->getType()->getIntegerBitWidth();
  unsigned n = c.leaves.size();
  for (llvm::Value *l : c.leaves)
    if (l->getType()->getIntegerBitWidth() != w)
      return std::nullopt;
  auto f = [&](std::vector<APInt> in) { return evaluate(c, root, in); };
  auto S = samples(n, w);
  auto matches = [&](auto &&g) {
    for (auto &in : S) {
      auto v = f(in);
      if (!v || *v != g(in))
        return false;
    }
    return true;
  };
  APInt zero(w, 0), one(w, 1), ones = APInt::getAllOnes(w);
  if (n == 1) {
    auto f0 = f({zero}), f1 = f({one}), fm = f({ones});
    if (!f0 || !f1 || !fm)
      return std::nullopt;
    APInt c0 = *f0;
    if (matches([&](auto &in) { return in[0] ^ c0; }))
      return Form{Form::XorC, c0, APInt(), APInt(), APInt(), "x ^ " + hexs(c0)};
    if (matches([&](auto &in) { return in[0] + c0; }))
      return Form{Form::AddC, c0, APInt(), APInt(), APInt(), "x + " + hexs(c0)};
    APInt a = *f1 - c0;
    if (matches([&](auto &in) { return a * in[0] + c0; }))
      return Form{Form::Affine, a, c0, APInt(), APInt(),
                  hexs(a) + " * x + " + hexs(c0)};
    if (matches([&](auto &in) { return in[0] & *fm; }))
      return Form{Form::AndC, *fm, APInt(), APInt(), APInt(), "x & " + hexs(*fm)};
    if (matches([&](auto &in) { return in[0] | c0; }))
      return Form{Form::OrC, c0, APInt(), APInt(), APInt(), "x | " + hexs(c0)};
    return std::nullopt;
  }
  if (n == 2) {
    auto f00 = f({zero, zero}), f10 = f({one, zero}), f01 = f({zero, one}),
         f11 = f({one, one});
    if (!f00 || !f10 || !f01 || !f11)
      return std::nullopt;
    APInt d = *f00, a = *f10 - d, b = *f01 - d, cc = *f11 - a - b - d;
    if (matches([&](auto &in) {
          return a * in[0] + b * in[1] + cc * (in[0] & in[1]) + d;
        }))
      return Form{Form::Linear2, a, b, cc, d,
                  hexs(a) + "*x + " + hexs(b) + "*y + " + hexs(cc) +
                      "*(x&y) + " + hexs(d)};
    return std::nullopt;
  }
  if (n >= 3 && n <= 4) {
    // Purely linear: sum of coef_i * x_i + d (terms that cancel).
    std::vector<APInt> z(n, zero);
    auto fz = f(z);
    if (!fz)
      return std::nullopt;
    Form form{Form::LinearN, APInt(), APInt(), APInt(), *fz};
    std::string text;
    for (unsigned k = 0; k < n; ++k) {
      std::vector<APInt> e = z;
      e[k] = one;
      auto fe = f(e);
      if (!fe)
        return std::nullopt;
      form.coef.push_back(*fe - *fz);
      text += hexs(form.coef.back()) + "*x" + std::to_string(k) + " + ";
    }
    if (!matches([&](auto &in) {
          APInt r = form.d;
          for (unsigned k = 0; k < n; ++k)
            r += form.coef[k] * in[k];
          return r;
        }))
      return std::nullopt;
    form.text = text + hexs(form.d);
    return form;
  }
  return std::nullopt;
}

llvm::Value *build(llvm::IRBuilder<> &b, const Form &f,
                   const std::vector<llvm::Value *> &leaves,
                   unsigned &opsOut) {
  llvm::Type *t = leaves[0]->getType();
  auto k = [&](const APInt &v) { return llvm::ConstantInt::get(t, v); };
  unsigned before = 0;
  (void)before;
  llvm::Value *x = leaves[0];
  switch (f.kind) {
  case Form::XorC: opsOut = 1; return b.CreateXor(x, k(f.a));
  case Form::AddC: opsOut = 1; return b.CreateAdd(x, k(f.a));
  case Form::Affine:
    opsOut = 2;
    return b.CreateAdd(b.CreateMul(x, k(f.a)), k(f.b));
  case Form::AndC: opsOut = 1; return b.CreateAnd(x, k(f.a));
  case Form::OrC: opsOut = 1; return b.CreateOr(x, k(f.a));
  case Form::LinearN: {
    llvm::Value *r = nullptr;
    opsOut = 0;
    APInt one(f.d.getBitWidth(), 1);
    for (unsigned j = 0; j < f.coef.size(); ++j) {
      const APInt &cf = f.coef[j];
      if (cf.isZero())
        continue;
      llvm::Value *term = leaves[j];
      if (cf.isAllOnes() && r) {
        r = b.CreateSub(r, term);
        ++opsOut;
        continue;
      }
      if (cf != one) {
        term = b.CreateMul(term, k(cf));
        ++opsOut;
      }
      if (r) {
        r = b.CreateAdd(r, term);
        ++opsOut;
      } else {
        r = term;
      }
    }
    if (!f.d.isZero() || !r) {
      r = r ? b.CreateAdd(r, k(f.d)) : k(f.d);
      ++opsOut;
    }
    return r;
  }
  case Form::Linear2: {
    llvm::Value *y = leaves[1];
    const APInt &a = f.a, &bb = f.b, &c = f.c, &d = f.d;
    unsigned w = a.getBitWidth();
    APInt one(w, 1), m1 = APInt::getAllOnes(w), m2 = APInt::getAllOnes(w) - 1;
    llvm::Value *r = nullptr;
    opsOut = 1;
    // Recognized shapes first.
    if (a == one && bb == one && c == m2) r = b.CreateXor(x, y);
    else if (a == one && bb == one && c == m1) r = b.CreateOr(x, y);
    else if (a.isZero() && bb.isZero() && c == one) r = b.CreateAnd(x, y);
    else if (a == one && bb == one && c.isZero()) r = b.CreateAdd(x, y);
    else if (a == one && bb == m1 && c.isZero()) r = b.CreateSub(x, y);
    else if (a == m1 && bb == one && c.isZero()) r = b.CreateSub(y, x);
    if (r) {
      if (!d.isZero()) {
        r = b.CreateAdd(r, k(d));
        ++opsOut;
      }
      return r;
    }
    // General: a*x + b*y + c*(x & y) + d, skipping zero terms.
    opsOut = 0;
    auto term = [&](const APInt &coef, llvm::Value *v) -> llvm::Value * {
      if (coef.isZero())
        return nullptr;
      ++opsOut;
      if (coef == one)
        return v;
      ++opsOut;
      return b.CreateMul(v, k(coef));
    };
    for (llvm::Value *tv :
         {term(a, x), term(bb, y),
          c.isZero() ? nullptr : term(c, b.CreateAnd(x, y))})
      if (tv)
        r = r ? b.CreateAdd(r, tv) : tv;
    if (!d.isZero() || !r)
      r = r ? b.CreateAdd(r, k(d)) : k(d);
    return r;
  }
  }
  return nullptr;
}

} // namespace

unsigned service::simplifyLLVMMBA(llvm::Module &m,
                                  std::vector<std::string> *examples) {
  unsigned done = 0;
  z3::context z;
  for (llvm::Function &fn : m) {
    if (fn.isDeclaration())
      continue;
    std::vector<llvm::Instruction *> roots;
    for (llvm::Instruction &i : llvm::instructions(fn))
      if (supported(&i) && i.getType()->getIntegerBitWidth() >= 8 &&
          i.getType()->getIntegerBitWidth() <= 64)
        roots.push_back(&i);
    for (llvm::Instruction *root : roots) {
      if (root->use_empty())
        continue;
      Cone c;
      if (!buildCone(root, c, 200) || c.ops.size() < 3 || c.leaves.empty() ||
          c.leaves.size() > 4)
        continue;
      bool mixed = (c.arith && c.bitwise) || c.wide;
      if (c.leaves.size() <= 2 ? !mixed || c.ops.size() < 4 : !c.arith)
        continue;
      auto form = fit(c, root);
      if (!form)
        continue;
      // Proof for all inputs.
      std::vector<z3::expr> vars;
      for (unsigned k = 0; k < c.leaves.size(); ++k)
        vars.push_back(z.bv_const(("v" + std::to_string(k)).c_str(),
                                  c.leaves[k]->getType()->getIntegerBitWidth()));
      auto lhs = encode(z, c, root, vars);
      if (!lhs)
        continue;
      unsigned w = root->getType()->getIntegerBitWidth();
      auto K = [&](const APInt &v) {
        llvm::SmallString<64> s;
        v.toStringUnsigned(s, 10);
        return z.bv_val(s.c_str(), w);
      };
      z3::expr rhs = z.bv_val(0, w);
      switch (form->kind) {
      case Form::XorC: rhs = vars[0] ^ K(form->a); break;
      case Form::AddC: rhs = vars[0] + K(form->a); break;
      case Form::Affine: rhs = vars[0] * K(form->a) + K(form->b); break;
      case Form::AndC: rhs = vars[0] & K(form->a); break;
      case Form::OrC: rhs = vars[0] | K(form->a); break;
      case Form::Linear2:
        rhs = vars[0] * K(form->a) + vars[1] * K(form->b) +
              (vars[0] & vars[1]) * K(form->c) + K(form->d);
        break;
      case Form::LinearN:
        rhs = K(form->d);
        for (unsigned j = 0; j < form->coef.size(); ++j)
          rhs = rhs + vars[j] * K(form->coef[j]);
        break;
      }
      z3::solver s(z);
      z3::params p(z);
      p.set("timeout", 3000u);
      s.set(p);
      s.add(*lhs != rhs);
      if (s.check() != z3::unsat)
        continue;
      // Only operations used by nothing outside the cone disappear.
      std::set<llvm::Instruction *> dead{root};
      for (auto it = c.ops.rbegin(); it != c.ops.rend(); ++it) {
        llvm::Instruction *op = *it;
        if (op == root || op->use_empty())
          continue;
        bool allDead = true;
        for (llvm::User *u : op->users())
          allDead &= dead.count(llvm::dyn_cast<llvm::Instruction>(u)) > 0;
        if (allDead)
          dead.insert(op);
      }
      llvm::IRBuilder<> b(root);
      unsigned newOps = 0;
      llvm::Value *v = build(b, *form, c.leaves, newOps);
      if (!v || newOps >= dead.size()) {
        // Remove everything build() created (the whole unused chain).
        if (v)
          llvm::RecursivelyDeleteTriviallyDeadInstructions(v);
        continue;
      }
      if (examples && examples->size() < 20)
        examples->push_back(llvm::formatv("{0}: {1} ops -> {2}",
                                          root->getName().empty()
                                              ? std::string("value")
                                              : root->getName().str(),
                                          c.ops.size(), form->text)
                                .str());
      root->replaceAllUsesWith(v);
      ++done;
    }
  }
  return done;
}

#else

unsigned kraftwerk::service::simplifyLLVMMBA(llvm::Module &,
                                             std::vector<std::string> *) {
  return 0;
}

#endif

//===----------------------------------------------------------------------===//
// Stack provenance
//===----------------------------------------------------------------------===//

namespace {
struct StackAddr {
  llvm::AllocaInst *alloca = nullptr;
  llvm::APInt off{64, 0};
  llvm::Value *var = nullptr; // at most one non-constant term
};

std::optional<StackAddr> stackAddr(llvm::Value *v, unsigned depth = 0) {
  if (depth > 16)
    return std::nullopt;
  if (auto *p = llvm::dyn_cast<llvm::PtrToIntInst>(v))
    if (auto *a = llvm::dyn_cast<llvm::AllocaInst>(p->getPointerOperand()))
      if (p->getType()->isIntegerTy(64))
        return StackAddr{a, llvm::APInt(64, 0), nullptr};
  auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(v);
  if (!bo || !bo->getType()->isIntegerTy(64))
    return std::nullopt;
  if (bo->getOpcode() == llvm::Instruction::Add) {
    for (unsigned i = 0; i < 2; ++i)
      if (auto s = stackAddr(bo->getOperand(i), depth + 1)) {
        llvm::Value *other = bo->getOperand(1 - i);
        if (auto *k = llvm::dyn_cast<llvm::ConstantInt>(other)) {
          s->off += k->getValue();
          return s;
        }
        if (s->var)
          return std::nullopt;
        s->var = other;
        return s;
      }
  }
  if (bo->getOpcode() == llvm::Instruction::Sub)
    if (auto *k = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1)))
      if (auto s = stackAddr(bo->getOperand(0), depth + 1)) {
        s->off -= k->getValue();
        return s;
      }
  return std::nullopt;
}
} // namespace

unsigned kraftwerk::service::fixStackProvenance(llvm::Module &m) {
  unsigned n = 0;
  for (llvm::Function &fn : m) {
    std::vector<llvm::IntToPtrInst *> casts;
    for (llvm::Instruction &i : llvm::instructions(fn))
      if (auto *c = llvm::dyn_cast<llvm::IntToPtrInst>(&i))
        casts.push_back(c);
    for (llvm::IntToPtrInst *c : casts) {
      auto s = stackAddr(c->getOperand(0));
      if (!s)
        continue;
      llvm::IRBuilder<> b(c);
      llvm::Value *off = b.getInt64(s->off.getZExtValue());
      if (s->var)
        off = s->off.isZero() ? s->var : b.CreateAdd(s->var, off);
      llvm::Value *p = b.CreateGEP(b.getInt8Ty(), s->alloca, off);
      c->replaceAllUsesWith(p);
      c->eraseFromParent();
      ++n;
    }
  }
  return n;
}
