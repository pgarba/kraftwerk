//===- PruneState.cpp - Drop state a calling convention makes dead --------===//
//
// x86-prune-state applies a calling convention (SysV or Win64) to lifted
// functions:
//
// - return: only the return registers (SysV rax, rdx, xmm0, xmm1; Win64
//   rax, xmm0), the callee-saved registers, rsp, the fs/gs bases and memory
//   are live; every other state value is replaced by mach.undef, so the
//   computations that only fed it disappear.
// - call: the callee reads only its argument registers (plus rax on SysV,
//   the vector-register count of variadic calls) and the callee-saved
//   registers, which it returns unchanged. Other operands become
//   mach.undef, and the callee-saved results are replaced by the operands.
// - jump_indirect through a fixed address (a tail call, see
//   PromoteStack.cpp): like a call's operands, since the target returns to
//   this function's caller.
//
// The lifted function then implements only the convention's contract:
// kraftwerk-difftest --abi compares just those registers.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Target/X86/Passes.h"

#include "kraftwerk/Dialect/Mach/MachOps.h"
#include "kraftwerk/Target/Common/ArchState.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Matchers.h"
#include "mlir/Pass/Pass.h"
#include "llvm/ADT/BitVector.h"

using namespace mlir;
using namespace kraftwerk;
using namespace kraftwerk::x86;

namespace {

struct PruneStatePass
    : PassWrapper<PruneStatePass, OperationPass<func::FuncOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(PruneStatePass)

  PruneStatePass() = default;
  PruneStatePass(const PruneStatePass &other) : PassWrapper(other) {}
  explicit PruneStatePass(Convention c) {
    convention = common::conventionName(c).str();
  }

  StringRef getArgument() const override { return "x86-prune-state"; }
  StringRef getDescription() const override {
    return "Drop machine state that a calling convention makes dead";
  }
  void getDependentDialects(DialectRegistry &r) const override {
    r.insert<mach::MachDialect>();
  }

  Option<std::string> convention{
      *this, "convention", llvm::cl::desc("sysv, win64 or aapcs64"),
      llvm::cl::init("sysv")};

  void runOnOperation() override {
    func::FuncOp fn = getOperation();
    auto conv = common::parseConvention(convention);
    if (!conv || *conv == Convention::None) {
      fn.emitError("x86-prune-state needs convention=sysv, win64 or aapcs64");
      return signalPassFailure();
    }
    const common::ArchInfo *arch = common::archOf(fn);
    if (fn.isExternal() || !arch ||
        arch->arch != *common::conventionArch(*conv))
      return;
    ConventionInfo info = conventionInfo(*conv);
    const unsigned n = arch->numValues;
    llvm::BitVector liveAtReturn = info.calleeSaved;
    liveAtReturn |= info.returned;
    llvm::BitVector liveAtCall = info.calleeSaved;
    liveAtCall |= info.arguments;

    OpBuilder b(fn.getContext());
    auto undefize = [&](Operation *op, unsigned first,
                        const llvm::BitVector &live) {
      b.setInsertionPoint(op);
      for (unsigned i = 0; i < n; ++i) {
        if (live[i])
          continue;
        OpOperand &o = op->getOpOperand(first + i);
        if (o.get().getDefiningOp<mach::UndefOp>())
          continue;
        o.set(mach::UndefOp::create(b, op->getLoc(), o.get().getType()));
      }
    };

    fn.walk([&](Operation *op) {
      if (auto ret = dyn_cast<func::ReturnOp>(op)) {
        undefize(ret, 0, liveAtReturn);
      } else if (auto call = dyn_cast<mach::CallOp>(op)) {
        unsigned first = call.getArgs().getBeginOperandIndex();
        for (unsigned i = 0; i < n; ++i)
          if (info.calleeSaved[i] && i != arch->spIdx && i != arch->memIdx)
            call.getResult(i).replaceAllUsesWith(call.getArgs()[i]);
        undefize(call, first, liveAtCall);
      } else if (auto jmp = dyn_cast<mach::JumpIndirectOp>(op)) {
        Value t = jmp.getTarget();
        auto ld = t.getDefiningOp<mach::LoadOp>();
        bool tailCall = matchPattern(t, m_Constant()) ||
                        (ld && matchPattern(ld.getAddr(), m_Constant()));
        if (tailCall)
          undefize(jmp, jmp.getState().getBeginOperandIndex(), liveAtCall);
      }
    });
  }
};

} // namespace

std::unique_ptr<Pass> kraftwerk::x86::createPruneStatePass(Convention c) {
  return std::make_unique<PruneStatePass>(c);
}

void kraftwerk::x86::registerPruneStatePass() {
  PassRegistration<PruneStatePass>();
}
