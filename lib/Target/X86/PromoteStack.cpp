//===- PromoteStack.cpp - Private stack slots to SSA values ---------------===//
//
// x86-promote-stack turns the private stack frame of a lifted function into
// SSA values, so locals, spills and push/pop pairs stop being memory.
//
// 1. Stack-pointer analysis: every i64 value is classified as "entry rsp +
//    constant" (SP), unrelated to rsp (NotSP), or derived from rsp in a way
//    the analysis does not follow (Top). Block arguments meet over their
//    incoming values, so frame pointers and rsp after push/pop are tracked
//    across blocks.
// 2. The frame below the entry rsp is private: nothing outside the function
//    can name it unless its address escapes. If rsp+c is stored to memory or
//    (with a calling convention) passed in an argument register, slots from
//    c up stay in memory: other code can reach that object, and reaching a
//    lower one through it would be out-of-bounds pointer arithmetic. The
//    pass gives up on the whole function if a Top value is stored, passed or
//    used as an address. Values computed from rsp that are only i1 (flags,
//    comparisons) do not count.
// 3. Accesses at known offsets are grouped into slots (offset, size). A slot
//    is promoted if it lies entirely below the entry rsp and overlaps no
//    other slot of a different shape. Promoted slots are carried like
//    registers: a block argument per slot and block, the value read at entry
//    loaded from the entry memory.
// 4. Stores to promoted slots stay in place only if code outside the
//    function body can read them before the slot is written again:
//    - call (with a convention): the callee reads its return address and
//      stack argument area (`stack-arg-bytes`). It may write the return
//      address slot and the Win64 home space, which are reloaded after the
//      call; other argument slots are assumed unchanged (compiled callers
//      never read their outgoing arguments back). Slots below the call's
//      rsp are overwritten by the callee's frame and become mach.undef. Without a convention,
//      functions with calls are left alone.
//    - return: slots not below the returned rsp (memory below the final
//      rsp is dead after a return);
//    - jump_indirect: all slots without a convention; with one, slots at or
//      above rsp, plus the SysV red zone unless the jump is a tail call
//      through a fixed address.
//    Every other store to a promoted slot is removed, so the pass never adds
//    memory operations apart from reloads after calls. A load of other
//    memory that repeats an earlier load across stores to promoted slots
//    reuses it (the stack protector's second canary load).
//
// With a convention, the rsp a call returns is also replaced by the call's
// rsp + 8 (the callee pops its return address and nothing else).
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Target/X86/Passes.h"

#include "kraftwerk/Dialect/Mach/MachOps.h"
#include "kraftwerk/Target/X86/MachineState.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Dominance.h"
#include "mlir/IR/Matchers.h"
#include "mlir/Interfaces/ControlFlowInterfaces.h"
#include "mlir/Pass/Pass.h"

#include <set>
#include "mlir/Transforms/Passes.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"

#include <algorithm>
#include <map>

using namespace mlir;
using namespace kraftwerk;
using namespace kraftwerk::x86;

std::optional<Convention> kraftwerk::x86::parseConvention(StringRef s) {
  if (s == "none")
    return Convention::None;
  if (s == "sysv")
    return Convention::SysV;
  if (s == "win64")
    return Convention::Win64;
  return std::nullopt;
}

namespace {

constexpr unsigned kRsp = unsigned(Reg::RSP);

/// Stack-pointer lattice: Bottom (not yet known) < NotSP, SP(off) < Top.
struct Lat {
  enum Kind { Bottom, NotSP, SP, Top } kind = Bottom;
  int64_t off = 0;
  static Lat sp(int64_t o) { return {SP, o}; }
  bool operator==(const Lat &o) const {
    return kind == o.kind && (kind != SP || off == o.off);
  }
};

Lat meet(Lat a, Lat b) {
  if (a.kind == Lat::Bottom)
    return b;
  if (b.kind == Lat::Bottom)
    return a;
  if (a == b)
    return a;
  return {Lat::Top};
}

/// A stack slot at [off, off + size) relative to the entry rsp.
struct Slot {
  int64_t off;
  unsigned size;
  bool promote = true;
  bool saveOnly = true;      // every store writes a callee-saved entry value
  bool nonSaveStore = false; // some store writes anything else
  Slot *parent = nullptr;    // the widest access of its region, if nested
  unsigned index = 0;        // among promoted slots
  int64_t end() const { return off + int64_t(size); }
};

/// Removes block arguments whose incoming values are all one value V or the
/// argument itself (a register a loop passes along unchanged), replacing
/// them by V. The canonicalizer does not handle the self-referencing case.
void removeTrivialBlockArgs(func::FuncOp fn) {
  DominanceInfo dom(fn);
  bool changed = true;
  while (changed) {
    changed = false;
    for (Block &block : fn.getBody()) {
      if (block.isEntryBlock() || block.hasNoPredecessors())
        continue;
      // Incoming operand lists, one per predecessor edge.
      SmallVector<std::pair<BranchOpInterface, unsigned>> edges;
      SmallVector<SmallVector<Value>> incoming;
      bool simple = true;
      for (auto pit = block.pred_begin(); pit != block.pred_end(); ++pit) {
        auto br = dyn_cast<BranchOpInterface>((*pit)->getTerminator());
        if (!br) {
          simple = false;
          break;
        }
        SuccessorOperands so = br.getSuccessorOperands(pit.getSuccessorIndex());
        if (so.getProducedOperandCount() != 0) {
          simple = false;
          break;
        }
        edges.push_back({br, pit.getSuccessorIndex()});
        incoming.emplace_back(so.getForwardedOperands().begin(),
                              so.getForwardedOperands().end());
      }
      if (!simple)
        continue;
      llvm::BitVector drop(block.getNumArguments());
      for (unsigned i = 0, e = block.getNumArguments(); i < e; ++i) {
        BlockArgument arg = block.getArgument(i);
        Value common;
        bool trivial = true;
        for (auto &in : incoming) {
          Value v = in[i];
          if (v == arg)
            continue;
          if (common && v != common) {
            trivial = false;
            break;
          }
          common = v;
        }
        if (!trivial || !common || !dom.dominates(common, &block.front()))
          continue;
        arg.replaceAllUsesWith(common);
        drop.set(i);
      }
      if (drop.none())
        continue;
      // Rebuild each edge's operands once (cond_br re-creates its segment
      // sizes attribute on every edit).
      // Re-read the operands: replacing an argument may have changed them.
      for (auto &edge : edges) {
        SuccessorOperands so = edge.first.getSuccessorOperands(edge.second);
        SmallVector<Value> keep;
        OperandRange cur = so.getForwardedOperands();
        for (unsigned i = 0; i < cur.size(); ++i)
          if (!drop[i])
            keep.push_back(cur[i]);
        so.getMutableForwardedOperands().assign(keep);
      }
      block.eraseArguments(drop);
      changed = true;
    }
  }
}

class Promoter {
public:
  Promoter(func::FuncOp fn, const PromoteStackOptions &opts)
      : fn(fn), opts(opts) {}

  /// Returns the number of promoted slots (0 if nothing was done).
  unsigned run() {
    if (fn.isExternal() || fn.getNumArguments() != kNumStateValues ||
        !isa<mach::MemType>(fn.getArgument(kMemIdx).getType()))
      return 0;
    unsigned n = runImpl();
    if (getenv("KRAFTWERK_PROMOTE_DEBUG"))
      llvm::errs() << "promote " << fn.getSymName() << ": "
                   << (n ? "promoted" : reason) << " (" << n << " slots)\n";
    if (opts.onResult)
      opts.onResult(fn.getSymName(), n ? "promoted" : reason, n);
    return n;
  }

private:
  const char *reason = "no promotable slot";
  const char *escaped = nullptr;
  int64_t escapeFloor = INT64_MAX;

  unsigned runImpl() {
    removeTrivialBlockArgs(fn);
    bool hasCall = false;
    fn.walk([&](mach::CallOp) { hasCall = true; });
    if (hasCall && opts.convention == Convention::None) {
      reason = "call without a convention";
      return 0;
    }
    if (opts.convention != Convention::None)
      balanceCalls();
    analyze();
    // Obfuscated code parks values, stack addresses included, in stack
    // slots (push/pop, xchg with [rsp]). Forward them exactly first: a
    // reloaded stack address is then a tracked stack address again.
    for (unsigned round = 0; round < 8 && forwardStackLoads(); ++round) {
      lat.clear();
      analyze();
    }
    if (getenv("KRAFTWERK_PROMOTE_DEBUG"))
      reportStackMerges();
    if (!collectSlots())
      return 0;
    promoted.clear();
    for (auto &[key, s] : slots)
      if (s.promote) {
        s.index = promoted.size();
        promoted.push_back(&s);
      }
    if (promoted.empty()) {
      if (escaped)
        reason = escaped;
      return 0;
    }
    rewrite();
    return promoted.size();
  }

  func::FuncOp fn;
  const PromoteStackOptions &opts;
  DenseMap<Value, Lat> lat;
  std::map<std::pair<int64_t, unsigned>, Slot> slots;
  SmallVector<Slot *> promoted;

  Value entryRsp() { return fn.getArgument(kRsp); }

  static Value memOperand(Operation *op) {
    for (Value v : op->getOperands())
      if (isa<mach::MemType>(v.getType()))
        return v;
    return {};
  }
  static unsigned memOperandIndex(Operation *op) {
    for (OpOperand &o : op->getOpOperands())
      if (isa<mach::MemType>(o.get().getType()))
        return o.getOperandNumber();
    llvm_unreachable("no memory operand");
  }

  /// Debugging: block arguments where stack addresses at different offsets
  /// meet (code entered at different stack depths).
  void reportStackMerges() {
    unsigned shown = 0;
    for (Block &block : fn.getBody()) {
      if (block.isEntryBlock())
        continue;
      for (BlockArgument arg : block.getArguments()) {
        if (get(arg).kind != Lat::Top)
          continue;
        std::set<int64_t> offs;
        bool allSP = true;
        for (auto pit = block.pred_begin(); pit != block.pred_end(); ++pit) {
          auto br = dyn_cast<BranchOpInterface>((*pit)->getTerminator());
          if (!br) { allSP = false; break; }
          SuccessorOperands so = br.getSuccessorOperands(pit.getSuccessorIndex());
          Value in = so[arg.getArgNumber()];
          Lat l = in ? get(in) : Lat{Lat::Top};
          if (l.kind == Lat::SP) offs.insert(l.off);
          else if (l.kind != Lat::Top) { allSP = false; break; }
        }
        if (!allSP || offs.size() < 2 || shown++ > 12)
          continue;
        std::string at;
        llvm::raw_string_ostream os(at);
        block.front().getLoc().print(os);
        llvm::errs() << "promote-merge arg" << arg.getArgNumber() << " at " << at
                     << ": offsets";
        for (int64_t o : offs) llvm::errs() << " " << o;
        llvm::errs() << "\n";
      }
    }
  }

  /// With a convention, a call returns with rsp = rsp at the call + 8.
  void balanceCalls() {
    fn.walk([&](mach::CallOp call) {
      Value res = call.getResult(kRsp);
      if (res.use_empty())
        return;
      OpBuilder b(call->getContext());
      b.setInsertionPointAfter(call);
      Value eight = arith::ConstantIntOp::create(b, call.getLoc(), 8, 64);
      Value sp = arith::AddIOp::create(b, call.getLoc(),
                                       call.getArgs()[kRsp], eight);
      res.replaceAllUsesWith(sp);
    });
  }

  Lat get(Value v) {
    auto it = lat.find(v);
    if (it != lat.end())
      return it->second;
    if (auto arg = dyn_cast<BlockArgument>(v))
      if (arg.getOwner()->isEntryBlock())
        return arg.getArgNumber() == kRsp ? Lat::sp(0) : Lat{Lat::NotSP};
    return {};
  }

  Lat transfer(Operation *op, Value result) {
    auto constOf = [](Value v) -> std::optional<int64_t> {
      APInt c;
      if (matchPattern(v, m_ConstantInt(&c)) && c.getBitWidth() <= 64)
        return c.getSExtValue();
      return std::nullopt;
    };
    bool isI1 = result.getType().isInteger(1);
    if (isa<arith::AddIOp, arith::SubIOp>(op)) {
      Lat a = get(op->getOperand(0)), b = get(op->getOperand(1));
      if (a.kind == Lat::Bottom || b.kind == Lat::Bottom)
        return {};
      bool sub = isa<arith::SubIOp>(op);
      if (a.kind == Lat::SP)
        if (auto k = constOf(op->getOperand(1)))
          return Lat::sp(sub ? a.off - *k : a.off + *k);
      if (!sub && b.kind == Lat::SP)
        if (auto k = constOf(op->getOperand(0)))
          return Lat::sp(b.off + *k);
    }
    // Loads read memory; a stored SP value makes the pass give up.
    if (isa<mach::LoadOp, mach::CallOp, mach::OpaqueOp>(op))
      return {Lat::NotSP};
    bool tainted = false, pending = false;
    for (Value o : op->getOperands()) {
      Lat l = get(o);
      tainted |= l.kind == Lat::SP || l.kind == Lat::Top;
      pending |= l.kind == Lat::Bottom;
    }
    if (tainted)
      return isI1 ? Lat{Lat::NotSP} : Lat{Lat::Top};
    if (pending)
      return {};
    return {Lat::NotSP};
  }

  void analyze() {
    bool changed = true;
    for (unsigned iter = 0; changed && iter < 1000; ++iter) {
      changed = false;
      auto update = [&](Value v, Lat l) {
        auto [it, inserted] = lat.try_emplace(v, l);
        if (!inserted && it->second == l)
          return;
        it->second = l;
        changed = true;
      };
      for (Block &block : fn.getBody()) {
        if (!block.isEntryBlock()) {
          SmallVector<OperandRange> incoming;
          bool unknown = false;
          for (auto pit = block.pred_begin(); pit != block.pred_end(); ++pit) {
            auto br = dyn_cast<BranchOpInterface>((*pit)->getTerminator());
            if (!br) {
              unknown = true;
              break;
            }
            SuccessorOperands so =
                br.getSuccessorOperands(pit.getSuccessorIndex());
            if (so.getProducedOperandCount() != 0) {
              unknown = true;
              break;
            }
            incoming.push_back(so.getForwardedOperands());
          }
          for (BlockArgument arg : block.getArguments()) {
            Lat l;
            if (unknown)
              l = {Lat::Top};
            else
              for (OperandRange &in : incoming)
                l = meet(l, get(in[arg.getArgNumber()]));
            update(arg, l);
          }
        }
        for (Operation &op : block)
          for (Value r : op.getResults())
            update(r, transfer(&op, r));
      }
    }
  }

  /// Replaces loads from stack slots by the value last stored there, along
  /// the memory token chain: past stores to disjoint stack slots, up to a
  /// store covering the loaded bytes. Anything else (a store through an
  /// unknown address, a call, a merge of memory states) stops the walk.
  bool forwardStackLoads() {
    std::vector<mach::LoadOp> loads;
    fn.walk([&](mach::LoadOp ld) { loads.push_back(ld); });
    bool changed = false;
    for (mach::LoadOp ld : loads) {
      Lat a = get(ld.getAddr());
      if (a.kind != Lat::SP)
        continue;
      unsigned lsize = ld.getType().getIntOrFloatBitWidth() / 8;
      Value tok = ld.getMem();
      for (unsigned steps = 0; steps < 4096; ++steps) {
        auto st = tok.getDefiningOp<mach::StoreOp>();
        if (!st)
          break;
        Lat sa = get(st.getAddr());
        if (sa.kind != Lat::SP)
          break;
        unsigned ssize = st.getValue().getType().getIntOrFloatBitWidth() / 8;
        int64_t lo = a.off, hi = a.off + lsize;
        int64_t slo = sa.off, shi = sa.off + ssize;
        if (hi <= slo || shi <= lo) { // disjoint
          tok = st.getMem();
          continue;
        }
        if (lo >= slo && hi <= shi) { // covered: value bytes [lo-slo, ...)
          OpBuilder b(ld);
          Value v = st.getValue();
          if (lo > slo) {
            Value sh = arith::ConstantIntOp::create(
                b, ld.getLoc(), v.getType(), 8 * (lo - slo));
            v = arith::ShRUIOp::create(b, ld.getLoc(), v, sh);
          }
          if (lsize < ssize)
            v = arith::TruncIOp::create(b, ld.getLoc(), ld.getType(), v);
          if (v.getType() == ld.getType()) {
            ld.getResult().replaceAllUsesWith(v);
            ld.erase();
            changed = true;
          }
        }
        break; // partial overlap: stop
      }
    }
    return changed;
  }

  /// Whether anything can read the bytes [lo, hi) (relative to the entry
  /// rsp) that `st` writes before they are overwritten: walks forward along
  /// the memory tokens. Loads of those bytes, calls and exits to unknown
  /// code observe them; a covering store ends a path; returns do not (slots
  /// below the entry rsp are dead then).
  bool storedValueObserved(mach::StoreOp st, int64_t lo, int64_t hi) {
    SmallVector<Value> work{st.getResult()};
    DenseSet<Value> seen;
    while (!work.empty()) {
      Value tok = work.pop_back_val();
      if (!seen.insert(tok).second)
        continue;
      if (seen.size() > 4096)
        return true;
      for (OpOperand &use : tok.getUses()) {
        Operation *u = use.getOwner();
        if (auto ld = dyn_cast<mach::LoadOp>(u)) {
          Lat l = get(ld.getAddr());
          if (l.kind != Lat::SP && l.kind != Lat::NotSP)
            return true;
          int64_t llo = l.off,
                  lhi = l.off + ld.getType().getIntOrFloatBitWidth() / 8;
          if (l.kind == Lat::SP && llo < hi && lo < lhi)
            return true;
          continue;
        }
        if (auto s2 = dyn_cast<mach::StoreOp>(u)) {
          Lat l = get(s2.getAddr());
          int64_t slo = l.off,
                  shi = l.off +
                        s2.getValue().getType().getIntOrFloatBitWidth() / 8;
          if (l.kind == Lat::SP && slo <= lo && hi <= shi)
            continue; // overwritten
          if (l.kind != Lat::SP && l.kind != Lat::NotSP)
            return true;
          work.push_back(s2.getResult());
          continue;
        }
        if (isa<func::ReturnOp>(u))
          continue;
        if (auto br = dyn_cast<BranchOpInterface>(u)) {
          for (unsigned i = 0; i < u->getNumSuccessors(); ++i) {
            SuccessorOperands so = br.getSuccessorOperands(i);
            OperandRange fwd = so.getForwardedOperands();
            if (fwd.empty())
              continue;
            unsigned n = use.getOperandNumber();
            if (n >= fwd.getBeginOperandIndex() &&
                n < fwd.getBeginOperandIndex() + fwd.size())
              work.push_back(u->getSuccessor(i)->getArgument(
                  so.getProducedOperandCount() + n -
                  fwd.getBeginOperandIndex()));
          }
          continue;
        }
        return true; // calls, exits, anything else
      }
    }
    return false;
  }

  /// Collects the slots and checks that the frame does not escape.
  bool collectSlots() {
    bool ok = true;
    auto fail = [&](const char *why) {
      if (ok)
        reason = why;
      ok = false;
    };
    auto argRegs = [&]() -> SmallVector<unsigned> {
      if (opts.convention == Convention::SysV)
        return {unsigned(Reg::RDI), unsigned(Reg::RSI), unsigned(Reg::RDX),
                unsigned(Reg::RCX), unsigned(Reg::R8),  unsigned(Reg::R9)};
      return {unsigned(Reg::RCX), unsigned(Reg::RDX), unsigned(Reg::R8),
              unsigned(Reg::R9)};
    }();
    // An escaped address rsp+c lets other code reach the object at c and
    // above (reaching a lower object through it would be out-of-bounds
    // pointer arithmetic), so slots from c up are left in memory.
    auto escape = [&](Lat l, const char *why) {
      if (l.kind == Lat::SP) {
        escapeFloor = std::min(escapeFloor, l.off);
        escaped = why;
      } else if (l.kind != Lat::NotSP) {
        fail(why);
      }
    };
    auto access = [&](Value addr, Type t) {
      Lat l = get(addr);
      if (l.kind == Lat::Top || l.kind == Lat::Bottom) {
        fail("access through an untracked stack address");
        return;
      }
      if (l.kind != Lat::SP)
        return;
      unsigned size = t.getIntOrFloatBitWidth() / 8;
      slots.try_emplace({l.off, size}, Slot{l.off, size});
    };
    fn.walk([&](Operation *op) {
      if (auto ld = dyn_cast<mach::LoadOp>(op)) {
        access(ld.getAddr(), ld.getType());
      } else if (auto st = dyn_cast<mach::StoreOp>(op)) {
        // A stack address parked in a stack slot that no remaining load
        // reads (forwarded above) does not escape.
        Lat dest = get(st.getAddr());
        if (dest.kind == Lat::SP && get(st.getValue()).kind == Lat::SP) {
          int64_t lo = dest.off,
                  hi = dest.off +
                       st.getValue().getType().getIntOrFloatBitWidth() / 8;
          if (!storedValueObserved(st, lo, hi)) {
            access(st.getAddr(), st.getValue().getType());
            return;
          }
        }
        static const bool debug = getenv("KRAFTWERK_PROMOTE_DEBUG") != nullptr;
        if (debug && get(st.getValue()).kind == Lat::SP) {
          std::string at;
          llvm::raw_string_ostream os(at);
          op->getLoc().print(os);
          llvm::errs() << "promote: stack address rsp" << get(st.getValue()).off
                       << " stored at " << at << "\n";
        }
        escape(get(st.getValue()), "stack address stored to memory");
        access(st.getAddr(), st.getValue().getType());
      } else if (auto call = dyn_cast<mach::CallOp>(op)) {
        if (get(call.getArgs()[kRsp]).kind != Lat::SP)
          fail("rsp unknown at a call");
        for (unsigned r : argRegs)
          escape(get(call.getArgs()[r]), "stack address passed to a call");
      }
    });
    if (!ok)
      return false;
    markSaveSlots();
    static const bool debug = getenv("KRAFTWERK_PROMOTE_DEBUG") != nullptr;
    // Overlapping accesses form regions. A region whose widest access
    // covers all the others (an 8-byte half of a 16-byte slot, a field of
    // a qword) is promoted as one value of that width: narrower loads
    // extract from it and narrower stores insert into it. Other overlaps
    // (two misaligned qwords) stay in memory.
    for (auto it = slots.begin(); it != slots.end();) {
      int64_t lo = it->second.off, hi = it->second.end();
      auto last = std::next(it);
      while (last != slots.end() && last->second.off < hi) {
        hi = std::max(hi, last->second.end());
        ++last;
      }
      if (std::next(it) != last) {
        Slot *container = nullptr;
        for (auto jt = it; jt != last; ++jt)
          if (jt->second.off == lo && jt->second.end() == hi)
            container = &jt->second;
        if (!container || container->size > 16) {
          if (debug)
            llvm::errs() << "promote-slot " << fn.getSymName() << " rsp" << lo
                         << "+" << (hi - lo)
                         << ": overlapping accesses without a widest one\n";
          for (auto jt = it; jt != last; ++jt)
            jt->second.promote = false;
        } else {
          for (auto jt = it; jt != last; ++jt) {
            Slot &m = jt->second;
            if (&m == container)
              continue;
            m.parent = container;
            m.promote = false; // reached through the container
            if (m.nonSaveStore)
              container->saveOnly = false;
          }
        }
      }
      it = last;
    }
    // Slots must lie below the entry rsp (or in the Win64 home space).
    for (auto &[key, a] : slots) {
      if (a.parent || !a.promote)
        continue;
      if ((a.end() > 0 && !homeSlot(a)) ||
          (a.end() > escapeFloor && !saveSlot(a))) {
        if (debug)
          llvm::errs() << "promote-slot " << fn.getSymName() << " rsp"
                       << a.off << "+" << a.size << ": "
                       << (a.end() > 0 ? "above the entry rsp"
                                       : "above an escaped address")
                       << "\n";
        a.promote = false;
      }
    }
    return true;
  }

  /// The promoted slot an access goes to: the access's own slot, or the
  /// widest access of its region (then `byteOff` is the offset into it).
  Slot *promotedSlot(Value addr, Type t, unsigned *byteOff = nullptr) {
    Lat l = get(addr);
    if (l.kind != Lat::SP)
      return nullptr;
    auto it = slots.find({l.off, t.getIntOrFloatBitWidth() / 8});
    if (it == slots.end())
      return nullptr;
    Slot *s = it->second.parent ? it->second.parent : &it->second;
    if (!s->promote)
      return nullptr;
    if (byteOff)
      *byteOff = unsigned(l.off - s->off);
    return s;
  }

  /// Bytes [off, off + width) of the slot value v.
  Value extract(OpBuilder &b, Location loc, Value v, unsigned off,
                Type t) {
    auto vt = cast<IntegerType>(v.getType());
    if (t == vt)
      return v;
    if (off)
      v = arith::ShRUIOp::create(
          b, loc, v,
          arith::ConstantOp::create(
              b, loc, IntegerAttr::get(vt, APInt(vt.getWidth(), off * 8))));
    return arith::TruncIOp::create(b, loc, t, v);
  }

  /// The slot value v with bytes [off, off + width(x)) replaced by x.
  Value insert(OpBuilder &b, Location loc, Value v, unsigned off, Value x) {
    auto vt = cast<IntegerType>(v.getType());
    unsigned w = cast<IntegerType>(x.getType()).getWidth();
    if (w == vt.getWidth())
      return x;
    Value wide = arith::ExtUIOp::create(b, loc, vt, x);
    if (off)
      wide = arith::ShLIOp::create(
          b, loc, wide,
          arith::ConstantOp::create(
              b, loc, IntegerAttr::get(vt, APInt(vt.getWidth(), off * 8))));
    APInt mask = ~(APInt::getLowBitsSet(vt.getWidth(), w) << (off * 8));
    Value kept = arith::AndIOp::create(
        b, loc, v, arith::ConstantOp::create(b, loc, IntegerAttr::get(vt, mask)));
    return arith::OrIOp::create(b, loc, kept, wide);
  }

  Value slotAddr(OpBuilder &b, Location loc, const Slot &s) {
    Value c = arith::ConstantIntOp::create(b, loc, s.off, 64);
    return arith::AddIOp::create(b, loc, entryRsp(), c);
  }
  Type slotType(const Slot &s) {
    return IntegerType::get(fn.getContext(), s.size * 8);
  }

  /// Callee-saved GPRs of the convention (none without one).
  bool calleeSaved(unsigned r) const {
    switch (Reg(r)) {
    case Reg::RBX: case Reg::RBP: case Reg::R12: case Reg::R13:
    case Reg::R14: case Reg::R15:
      return opts.convention != Convention::None;
    case Reg::RSI: case Reg::RDI:
      return opts.convention == Convention::Win64;
    default:
      return false;
    }
  }

  /// A register save slot (push rbx, mov [rsp+8], rsi, ...): 8 bytes, and
  /// every store to it writes the entry value of a callee-saved register.
  /// Compiled code keeps such saves outside every object, and a callee
  /// that wrote them through an escaped pointer would break the convention
  /// itself, so they are not reachable through escaped addresses.
  bool saveSlot(const Slot &s) const { return s.size == 8 && s.saveOnly; }

  void markSaveSlots() {
    DenseSet<std::pair<int64_t, unsigned>> stored;
    fn.walk([&](mach::StoreOp st) {
      Lat l = get(st.getAddr());
      if (l.kind != Lat::SP)
        return;
      unsigned size = st.getValue().getType().getIntOrFloatBitWidth() / 8;
      auto it = slots.find({l.off, size});
      if (it == slots.end())
        return;
      stored.insert({l.off, size});
      auto arg = dyn_cast<BlockArgument>(st.getValue());
      bool save = arg && arg.getOwner() == &fn.getBody().front() &&
                  arg.getArgNumber() < kNumGPRs &&
                  calleeSaved(arg.getArgNumber());
      if (!save) {
        it->second.saveOnly = false;
        it->second.nonSaveStore = true;
      }
    });
    for (auto &[key, slot] : slots)
      if (!stored.contains(key))
        slot.saveOnly = false; // only read: not a save
  }

  /// Win64: the 32 bytes above the return address are the callee's home
  /// space, scratch it owns (argument spills). They start out holding
  /// whatever the caller left there and are dead once the function returns.
  bool homeSlot(const Slot &s) const {
    return opts.convention == Convention::Win64 && s.off >= 8 &&
           s.end() <= 40;
  }

  int64_t argArea() const {
    return 8 + (opts.convention == Convention::Win64 ? 32 : 0) +
           int64_t(opts.stackArgBytes);
  }

  /// How an op that hands control to other code sees promoted slots.
  enum class Seen { No, Reads, ReadsWrites, Clobbers };
  Seen seenBy(Operation &op, const Slot &s) {
    if (auto call = dyn_cast<mach::CallOp>(op)) {
      // The callee reads its return address and stack arguments; it may
      // write the return address slot and the Win64 home space (compiled
      // callers never read their outgoing argument area after a call). Its
      // own frame overwrites everything below.
      int64_t sp = get(call.getArgs()[kRsp]).off;
      if (s.end() <= sp)
        return Seen::Clobbers;
      int64_t home = opts.convention == Convention::Win64 ? 32 : 0;
      if (s.off < sp + 8 + home)
        return Seen::ReadsWrites;
      // A register save slot is never an outgoing stack argument.
      return s.off < sp + argArea() && !saveSlot(s) ? Seen::Reads : Seen::No;
    }
    if (auto jmp = dyn_cast<mach::JumpIndirectOp>(op)) {
      // Without a convention the target may read anything. With one it is
      // a tail call or code of this function, which sees the live stack
      // (and on SysV the 128-byte red zone below it). A jump to a constant
      // address or through a pointer at a fixed address (PLT/GOT, import
      // thunks) is a tail call, so the red zone is dead; jump tables have
      // an index.
      Lat l = get(jmp.getState()[kRsp]);
      if (opts.convention == Convention::None || l.kind != Lat::SP)
        return Seen::Reads;
      Value t = jmp.getTarget();
      auto ld = t.getDefiningOp<mach::LoadOp>();
      bool tailCall = matchPattern(t, m_Constant()) ||
                      (ld && matchPattern(ld.getAddr(), m_Constant()));
      int64_t redZone =
          opts.convention == Convention::SysV && !tailCall ? 128 : 0;
      return s.end() > l.off - redZone ? Seen::Reads : Seen::No;
    }
    if (auto ret = dyn_cast<func::ReturnOp>(op)) {
      // Memory below the returned rsp is dead, and so is the home space
      // after a normal return (the caller does not read it back).
      Lat l = get(ret.getOperand(kRsp));
      if (l.kind == Lat::SP && l.off == 8 && homeSlot(s))
        return Seen::No;
      return l.kind != Lat::SP || s.end() > l.off ? Seen::Reads : Seen::No;
    }
    return Seen::No;
  }

  /// Backward dataflow: a store to a promoted slot is kept only if some op
  /// that hands control elsewhere can read it before the slot is stored
  /// again (or overwritten by a callee's frame).
  DenseSet<Operation *> neededStores() {
    unsigned n = promoted.size();
    DenseMap<Block *, llvm::BitVector> in;
    for (Block &b : fn.getBody())
      in[&b] = llvm::BitVector(n);
    DenseSet<Operation *> needed;
    bool changed = true;
    while (changed) {
      changed = false;
      for (Block &b : llvm::reverse(fn.getBody())) {
        llvm::BitVector live(n);
        for (Block *succ : b.getSuccessors())
          live |= in[succ];
        for (Operation &op : llvm::reverse(b)) {
          if (auto st = dyn_cast<mach::StoreOp>(op)) {
            if (Slot *s = promotedSlot(st.getAddr(), st.getValue().getType())) {
              if (live[s->index])
                needed.insert(&op);
              // Only a store of the whole slot ends its liveness.
              if (st.getValue().getType() == slotType(*s))
                live.reset(s->index);
            }
            continue;
          }
          if (!isa<mach::CallOp, mach::JumpIndirectOp, func::ReturnOp>(op))
            continue;
          for (Slot *s : promoted)
            switch (seenBy(op, *s)) {
            case Seen::No:
              break;
            case Seen::Clobbers:
              live.reset(s->index);
              break;
            case Seen::Reads:
            case Seen::ReadsWrites:
              live.set(s->index);
              break;
            }
        }
        if (live != in[&b]) {
          in[&b] = live;
          changed = true;
        }
      }
    }
    return needed;
  }

  /// The memory state `mem` is equal to, ignoring stores to promoted slots:
  /// follows such stores and block arguments whose incoming states all
  /// reduce to the same state.
  Value peelMem(Value mem, DenseMap<Value, Value> &memo) {
    auto it = memo.find(mem);
    if (it != memo.end())
      return it->second ? it->second : mem; // null: in progress (a cycle)
    memo[mem] = Value();
    Value result = mem;
    if (auto st = mem.getDefiningOp<mach::StoreOp>()) {
      if (promotedSlot(st.getAddr(), st.getValue().getType()))
        result = peelMem(st.getMem(), memo);
    } else if (auto arg = dyn_cast<BlockArgument>(mem)) {
      Block *block = arg.getOwner();
      Value common;
      bool ok = !block->isEntryBlock() && !block->hasNoPredecessors();
      for (auto pit = block->pred_begin(); ok && pit != block->pred_end();
           ++pit) {
        auto br = dyn_cast<BranchOpInterface>((*pit)->getTerminator());
        Value in = br ? br.getSuccessorOperands(pit.getSuccessorIndex())
                            [arg.getArgNumber()]
                      : Value();
        if (!in) {
          ok = false;
          break;
        }
        Value p = peelMem(in, memo);
        if (p == mem) // the block's own back edge
          continue;
        if (common && p != common)
          ok = false;
        common = p;
      }
      if (ok && common)
        result = common;
    }
    memo[mem] = result;
    return result;
  }

  /// A load not from a promoted slot cannot see stores to promoted slots
  /// (they are private and do not overlap other accesses). If an identical
  /// load reads a memory state that is equal up to such stores and
  /// dominates it, reuse that load.
  void forwardLoadsPastSlotStores() {
    DominanceInfo dom(fn);
    DenseMap<Value, Value> memo;
    SmallVector<mach::LoadOp> loads;
    fn.walk([&](mach::LoadOp ld) { loads.push_back(ld); });
    for (mach::LoadOp ld : loads) {
      if (promotedSlot(ld.getAddr(), ld.getType()))
        continue;
      Value mem = peelMem(ld.getMem(), memo);
      for (Operation *user : ld.getAddr().getUsers()) {
        auto other = dyn_cast<mach::LoadOp>(user);
        if (other && other != ld && other.getAddr() == ld.getAddr() &&
            other.getType() == ld.getType() &&
            dom.properlyDominates(other.getOperation(), ld) &&
            peelMem(other.getMem(), memo) == mem) {
          ld.getResult().replaceAllUsesWith(other.getResult());
          ld.erase();
          break;
        }
      }
    }
  }

  void rewrite() {
    forwardLoadsPastSlotStores();
    DenseSet<Operation *> keep = neededStores();
    // Block arguments for the slots in every non-entry block.
    for (Block &block : fn.getBody())
      if (!block.isEntryBlock())
        for (Slot *s : promoted)
          block.addArgument(slotType(*s), fn.getLoc());

    for (Block &block : fn.getBody()) {
      SmallVector<Value> cur(promoted.size());
      if (block.isEntryBlock()) {
        OpBuilder b = OpBuilder::atBlockBegin(&block);
        for (Slot *s : promoted)
          cur[s->index] = mach::LoadOp::create(
              b, fn.getLoc(), slotType(*s), fn.getArgument(kMemIdx),
              slotAddr(b, fn.getLoc(), *s));
      } else {
        unsigned base = block.getNumArguments() - promoted.size();
        for (Slot *s : promoted)
          cur[s->index] = block.getArgument(base + s->index);
      }

      for (Operation &op : llvm::make_early_inc_range(block)) {
        if (auto ld = dyn_cast<mach::LoadOp>(op)) {
          unsigned off = 0;
          if (Slot *s = promotedSlot(ld.getAddr(), ld.getType(), &off)) {
            OpBuilder b(ld);
            ld.getResult().replaceAllUsesWith(
                extract(b, ld.getLoc(), cur[s->index], off, ld.getType()));
            ld.erase();
          }
        } else if (auto st = dyn_cast<mach::StoreOp>(op)) {
          unsigned off = 0;
          if (Slot *s = promotedSlot(st.getAddr(), st.getValue().getType(),
                                     &off)) {
            OpBuilder b(st);
            cur[s->index] =
                insert(b, st.getLoc(), cur[s->index], off, st.getValue());
            if (!keep.contains(&op)) {
              st.getResult().replaceAllUsesWith(st.getMem());
              st.erase();
            }
          }
        } else if (auto call = dyn_cast<mach::CallOp>(op)) {
          OpBuilder b(fn.getContext());
          b.setInsertionPointAfter(call);
          Value mem = call.getResults().back();
          for (Slot *s : promoted)
            switch (seenBy(op, *s)) {
            case Seen::ReadsWrites:
              cur[s->index] = mach::LoadOp::create(
                  b, call.getLoc(), slotType(*s), mem,
                  slotAddr(b, call.getLoc(), *s));
              break;
            case Seen::Clobbers:
              cur[s->index] =
                  mach::UndefOp::create(b, call.getLoc(), slotType(*s));
              break;
            default:
              break;
            }
        } else if (auto br = dyn_cast<BranchOpInterface>(op)) {
          for (unsigned i = 0, e = op.getNumSuccessors(); i < e; ++i)
            br.getSuccessorOperands(i).append(cur);
        }
      }
    }
  }
};

struct PromoteStackPass
    : PassWrapper<PromoteStackPass, OperationPass<func::FuncOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(PromoteStackPass)

  PromoteStackPass() = default;
  PromoteStackPass(const PromoteStackPass &other)
      : PassWrapper(other), onResult(other.onResult) {}
  explicit PromoteStackPass(const PromoteStackOptions &o) {
    convention = o.convention == Convention::SysV    ? "sysv"
                 : o.convention == Convention::Win64 ? "win64"
                                                     : "none";
    stackArgBytes = o.stackArgBytes;
    onResult = o.onResult;
  }

  std::function<void(StringRef, StringRef, unsigned)> onResult;

  StringRef getArgument() const override { return "x86-promote-stack"; }
  StringRef getDescription() const override {
    return "Promote the private stack frame of lifted x86 functions to SSA";
  }
  void getDependentDialects(DialectRegistry &r) const override {
    r.insert<arith::ArithDialect, mach::MachDialect>();
  }

  Option<std::string> convention{
      *this, "convention",
      llvm::cl::desc("assumption about calls: none, sysv or win64"),
      llvm::cl::init("none")};
  Option<unsigned> stackArgBytes{
      *this, "stack-arg-bytes",
      llvm::cl::desc("stack argument bytes a callee may access"),
      llvm::cl::init(64)};

  void runOnOperation() override {
    auto conv = parseConvention(convention);
    if (!conv) {
      getOperation().emitError("unknown convention '") << convention << "'";
      return signalPassFailure();
    }
    PromoteStackOptions o{*conv, stackArgBytes, onResult};
    Promoter(getOperation(), o).run();
  }
};

} // namespace

std::unique_ptr<Pass>
kraftwerk::x86::createPromoteStackPass(const PromoteStackOptions &options) {
  return std::make_unique<PromoteStackPass>(options);
}

void kraftwerk::x86::addPromoteStackPipeline(OpPassManager &pm,
                                         const PromoteStackOptions &options) {
  for (int round = 0; round < 2; ++round) {
    pm.addPass(createCanonicalizerPass());
    pm.addPass(createCSEPass());
    pm.addNestedPass<func::FuncOp>(createPromoteStackPass(options));
  }
  pm.addPass(createCanonicalizerPass());
  pm.addPass(createCSEPass());
}

void kraftwerk::x86::addAbiPipeline(OpPassManager &pm,
                                const PromoteStackOptions &options) {
  pm.addPass(createCanonicalizerPass());
  pm.addPass(createCSEPass());
  pm.addNestedPass<func::FuncOp>(createPruneStatePass(options.convention));
  addPromoteStackPipeline(pm, options);
}

void kraftwerk::x86::registerX86Passes() {
  PassRegistration<PromoteStackPass>();
  registerPruneStatePass();
}
