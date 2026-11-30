//===- Lifter.cpp - x86-64 function lifter ---------------------------------===//
//
// Two phases:
//  1. Discovery: recursive descent from the entry over direct branches,
//     collecting instructions and block leaders.
//  2. Emission: one MLIR block per leader, every block taking the full
//     machine state as arguments; instructions are lifted through the
//     generated semantics. Redundant block arguments are left for
//     canonicalization to remove.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Target/X86/Lifter.h"
#include "kraftwerk/Target/X86/MachineState.h"
#include "kraftwerk/Target/X86/SemBuilder.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Matchers.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/FormatVariadic.h"

#include <map>
#include <set>

using namespace mlir;
using namespace kraftwerk;
using namespace kraftwerk::x86;

namespace {



struct Insn {
  uint64_t addr = 0;
  ZydisDecodedInstruction insn;
  ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
  std::string text;

  uint64_t next() const { return addr + insn.length; }
  bool isTerminator() const {
    switch (insn.meta.category) {
    case ZYDIS_CATEGORY_COND_BR:
    case ZYDIS_CATEGORY_UNCOND_BR:
    case ZYDIS_CATEGORY_RET:
      return true;
    default:
      return insn.mnemonic == ZYDIS_MNEMONIC_UD2 ||
             insn.mnemonic == ZYDIS_MNEMONIC_HLT ||
             insn.mnemonic == ZYDIS_MNEMONIC_INT3 || isFastFail();
    }
  }
  /// `int 0x29` (Windows __fastfail): terminates the process. Other `int`
  /// vectors are system calls and have no semantics.
  bool isFastFail() const {
    return insn.mnemonic == ZYDIS_MNEMONIC_INT && ops[0].imm.value.u == 0x29;
  }
  /// rep/repe/repne string instruction: lifted as a loop over rcx.
  bool isRepString() const {
    return insn.meta.category == ZYDIS_CATEGORY_STRINGOP &&
           (insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
                               ZYDIS_ATTRIB_HAS_REPNE));
  }
  /// Direct call target, if any.
  std::optional<uint64_t> callTarget() const {
    if (insn.meta.category != ZYDIS_CATEGORY_CALL)
      return std::nullopt;
    const ZydisDecodedOperand &o = ops[0];
    if (o.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !o.imm.is_relative)
      return std::nullopt;
    return next() + o.imm.value.u;
  }
  /// Direct branch target, if any.
  std::optional<uint64_t> directTarget() const {
    if (insn.meta.category != ZYDIS_CATEGORY_COND_BR &&
        insn.meta.category != ZYDIS_CATEGORY_UNCOND_BR)
      return std::nullopt;
    const ZydisDecodedOperand &o = ops[0];
    if (o.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !o.imm.is_relative)
      return std::nullopt;
    return next() + o.imm.value.u;
  }
};

/// EVEX (AVX-512) instructions are lifted only in the form the machine
/// state can hold: no opmask (k1-k7), no embedded broadcast or rounding,
/// and only xmm0-15/ymm0-15 operands (no zmm, no xmm16-31).
bool unsupportedEvex(const Insn &in) {
  if (in.insn.encoding != ZYDIS_INSTRUCTION_ENCODING_EVEX)
    return false;
  if (in.insn.avx.mask.reg != ZYDIS_REGISTER_NONE &&
      in.insn.avx.mask.reg != ZYDIS_REGISTER_K0)
    return true;
  if (in.insn.avx.broadcast.mode != ZYDIS_BROADCAST_MODE_INVALID ||
      in.insn.avx.rounding.mode != ZYDIS_ROUNDING_MODE_INVALID)
    return true;
  for (unsigned i = 0; i < in.insn.operand_count; ++i) {
    if (in.ops[i].type != ZYDIS_OPERAND_TYPE_REGISTER)
      continue;
    ZydisRegister r = in.ops[i].reg.value;
    if ((r >= ZYDIS_REGISTER_XMM16 && r <= ZYDIS_REGISTER_XMM31) ||
        (r >= ZYDIS_REGISTER_YMM16 && r <= ZYDIS_REGISTER_YMM31) ||
        (r >= ZYDIS_REGISTER_ZMM0 && r <= ZYDIS_REGISTER_ZMM31) ||
        (r >= ZYDIS_REGISTER_K1 && r <= ZYDIS_REGISTER_K7))
      return true;
  }
  return false;
}

class FunctionLifter {
public:
  FunctionLifter(ModuleOp module, const BinaryImage &image,
                 const LiftOptions &opts)
      : module(module), image(image), opts(opts), b(module.getContext()) {
    ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64,
                     ZYDIS_STACK_WIDTH_64);
    ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
  }

  FailureOr<func::FuncOp> lift(uint64_t entry, StringRef name);

private:
  LogicalResult discover(uint64_t entry);
  /// False if no `ret` is reachable from `entry` (following direct
  /// branches, and calls that return). Indirect jumps count as returning.
  bool returns(uint64_t entry, unsigned depth = 0);
  enum class Decoded { Ok, Unmapped, Undecodable };
  Decoded decodeAt(uint64_t addr);
  /// Block for an address that is not lifted: a trap (undecodable bytes) or
  /// a jump_indirect to the address (unmapped, or the untaken side of a
  /// branch proven constant).
  void emitStub(uint64_t addr, Block *block);
  void addLeader(uint64_t addr, SmallVectorImpl<uint64_t> &work) {
    if (leaders.insert(addr).second)
      work.push_back(addr);
  }
  LogicalResult emitBlock(uint64_t leader, Block *block);
  LogicalResult emitRepString(const Insn &in, Block *header,
                              MachineState &state, SemBuilder &sb);
  Block *blockFor(uint64_t addr) {
    auto it = blocks.find(addr);
    return it == blocks.end() ? nullptr : it->second;
  }
  /// Instruction address as a location, printed as loc("0x401000").
  Location locFor(uint64_t addr) {
    return NameLoc::get(
        b.getStringAttr(llvm::formatv("{0:x}", addr).str()));
  }
  InFlightDiagnostic error(uint64_t addr, const Twine &msg) {
    return emitError(locFor(addr)) << llvm::formatv("{0:x}: ", addr).str()
                                   << msg;
  }

  ModuleOp module;
  const BinaryImage &image;
  const LiftOptions &opts;
  OpBuilder b;
  ZydisDecoder decoder;
  ZydisFormatter formatter;
  std::map<uint64_t, Insn> insns;
  std::set<uint64_t> leaders;
  std::map<uint64_t, Block *> blocks;
  std::map<uint64_t, bool> returnsCache;
  std::set<uint64_t> noReturnCalls; // call instructions that end a block
  std::set<uint64_t> trapStubs;     // undecodable addresses
  std::set<uint64_t> skipped;       // not decoded (stub unless decoded later)
};

FunctionLifter::Decoded FunctionLifter::decodeAt(uint64_t addr) {
  ArrayRef<uint8_t> bytes = image.bytesAt(addr);
  if (bytes.empty() || !image.isExecutable(addr))
    return Decoded::Unmapped;
  Insn in;
  in.addr = addr;
  if (ZYAN_FAILED(ZydisDecoderDecodeFull(&decoder, bytes.data(), bytes.size(),
                                         &in.insn, in.ops)))
    return Decoded::Undecodable;
  char buf[256];
  ZydisFormatterFormatInstruction(&formatter, &in.insn, in.ops,
                                  in.insn.operand_count_visible, buf,
                                  sizeof(buf), addr, nullptr);
  in.text = buf;
  // EVEX without masking: drop the k0 operand, so the operands line up
  // with the VEX form the semantics are written for.
  if (in.insn.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX)
    for (unsigned i = 0; i < in.insn.operand_count; ++i)
      if (in.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
          in.ops[i].reg.value == ZYDIS_REGISTER_K0) {
        for (unsigned j = i; j + 1 < in.insn.operand_count; ++j)
          in.ops[j] = in.ops[j + 1];
        --in.insn.operand_count;
        if (i < in.insn.operand_count_visible)
          --in.insn.operand_count_visible;
        break;
      }
  insns.emplace(addr, std::move(in));
  return Decoded::Ok;
}

bool FunctionLifter::returns(uint64_t entry, unsigned depth) {
  if (auto it = returnsCache.find(entry); it != returnsCache.end())
    return it->second;
  if (depth > 8)
    return true;
  returnsCache[entry] = true; // recursion: assume it returns
  ZydisDecoder dec;
  ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
  std::set<uint64_t> seen;
  SmallVector<uint64_t> work{entry};
  bool result = false;
  while (!work.empty() && !result) {
    uint64_t addr = work.pop_back_val();
    while (seen.insert(addr).second && seen.size() < 20000) {
      ArrayRef<uint8_t> bytes = image.bytesAt(addr);
      if (bytes.empty() || !image.isExecutable(addr))
        break;
      Insn in;
      in.addr = addr;
      if (ZYAN_FAILED(ZydisDecoderDecodeFull(&dec, bytes.data(), bytes.size(),
                                             &in.insn, in.ops)))
        break;
      if (in.insn.meta.category == ZYDIS_CATEGORY_RET) {
        result = true;
        break;
      }
      if (auto c = in.callTarget(); c && !returns(*c, depth + 1))
        break;
      if (auto t = in.directTarget())
        work.push_back(*t);
      if (in.isTerminator()) {
        if (in.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR &&
            !in.directTarget())
          result = true; // indirect jump: may be a tail call
        if (in.insn.meta.category == ZYDIS_CATEGORY_COND_BR)
          work.push_back(in.next());
        break;
      }
      addr = in.next();
    }
  }
  returnsCache[entry] = result;
  return result;
}

LogicalResult FunctionLifter::discover(uint64_t entry) {
  SmallVector<uint64_t> work{entry};
  leaders.insert(entry);
  while (!work.empty()) {
    uint64_t addr = work.pop_back_val();
    while (true) {
      if (insns.count(addr) || trapStubs.count(addr))
        break;
      if (insns.size() >= opts.maxInstructions)
        return error(addr, "instruction limit reached");
      Decoded d = decodeAt(addr);
      if (d != Decoded::Ok) {
        if (!opts.stubUntranslatable)
          return error(addr, d == Decoded::Unmapped
                                 ? "address is not in an executable section"
                                 : "undecodable instruction");
        if (d == Decoded::Undecodable)
          trapStubs.insert(addr);
        else
          skipped.insert(addr);
        leaders.insert(addr);
        break;
      }
      const Insn &in = insns.at(addr);
      // A rep loop is its own block: it branches back to itself.
      if (in.isRepString()) {
        leaders.insert(addr);
        leaders.insert(in.next());
      }
      bool isJcc = in.insn.meta.category == ZYDIS_CATEGORY_COND_BR;
      bool indirectJmp = in.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR &&
                         !in.directTarget();
      if (opts.info && isJcc)
        opts.info->condBranches.insert(addr);
      if (opts.info && indirectJmp)
        opts.info->indirectJumps.insert(addr);
      auto taken = isJcc ? opts.branchTaken.find(addr) : opts.branchTaken.end();
      if (taken != opts.branchTaken.end() && in.directTarget()) {
        // Proven constant: follow the taken side only.
        uint64_t other = taken->second == *in.directTarget()
                             ? in.next()
                             : *in.directTarget();
        addLeader(taken->second, work);
        // A proven branch (opaque predicate) has no other side at all; a
        // folded one keeps a stub there in case the decision is revoked.
        if (!opts.branchProven.count(addr) || opts.keepProvenStubs) {
          leaders.insert(other);
          skipped.insert(other);
          if (opts.info)
            opts.info->untaken[addr] = other;
        }
        break;
      }
      if (auto t = in.directTarget())
        addLeader(*t, work);
      if (indirectJmp)
        if (auto it = opts.indirectTargets.find(addr);
            it != opts.indirectTargets.end())
          for (uint64_t t : it->second)
            addLeader(t, work);
      if (in.isTerminator()) {
        if (isJcc)
          addLeader(in.next(), work);
        break;
      }
      if (auto c = in.callTarget(); c && !returns(*c)) {
        noReturnCalls.insert(addr);
        break;
      }
      addr = in.next();
    }
  }
  return success();
}

void FunctionLifter::emitStub(uint64_t addr, Block *block) {
  b.setInsertionPointToEnd(block);
  Location loc = locFor(addr);
  if (trapStubs.count(addr)) {
    mach::TrapOp::create(b, loc);
    return;
  }
  Value target = arith::ConstantOp::create(b, loc, b.getI64Type(),
                                           b.getI64IntegerAttr(int64_t(addr)));
  mach::JumpIndirectOp::create(b, loc, target, block->getArguments());
}

FailureOr<func::FuncOp> FunctionLifter::lift(uint64_t entry, StringRef name) {
  if (failed(discover(entry)))
    return failure();

  MLIRContext *ctx = module.getContext();
  auto stateTypes = MachineState::types(ctx);
  b.setInsertionPointToEnd(module.getBody());
  auto fn = func::FuncOp::create(b, locFor(entry), name,
                                 b.getFunctionType(stateTypes, stateTypes));
  fn->setAttr("kraftwerk.entry", b.getI64IntegerAttr(int64_t(entry)));
  Block *entryBlock = fn.addEntryBlock();

  SmallVector<Location> argLocs(stateTypes.size(), fn.getLoc());
  for (uint64_t l : leaders) {
    Block *blk = new Block();
    blk->addArguments(stateTypes, argLocs);
    fn.getBody().push_back(blk);
    blocks[l] = blk;
  }
  b.setInsertionPointToEnd(entryBlock);
  cf::BranchOp::create(b, fn.getLoc(), blocks.at(entry),
                       entryBlock->getArguments());

  for (auto &[leader, blk] : blocks) {
    if (opts.info)
      opts.info->blockAddrs[blk] = leader;
    if (!insns.count(leader)) {
      if (opts.info)
        opts.info->stubs.insert(leader);
      emitStub(leader, blk);
      continue;
    }
    if (failed(emitBlock(leader, blk)))
      return failure();
  }
  return fn;
}

LogicalResult FunctionLifter::emitBlock(uint64_t leader, Block *block) {
  b.setInsertionPointToEnd(block);
  MachineState state = MachineState::fromRange(block->getArguments());
  SemBuilder sb(b, state);

  uint64_t addr = leader;
  while (true) {
    const Insn &in = insns.at(addr);
    Location loc = locFor(addr);
    if (in.insn.meta.category == ZYDIS_CATEGORY_STRINGOP) {
      if (in.insn.address_width != 64)
        return error(addr, "string instruction with 32-bit addresses: '" +
                               in.text + "'");
      for (unsigned i = 0; i < in.insn.operand_count; ++i)
        if (in.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            (in.ops[i].mem.segment == ZYDIS_REGISTER_FS ||
             in.ops[i].mem.segment == ZYDIS_REGISTER_GS))
          return error(addr, "string instruction with a segment override: '" +
                                 in.text + "'");
    }
    if (in.isRepString())
      return emitRepString(in, block, state, sb);
    sb.begin(addr, in.insn, in.ops, loc);
    bool sysInt = in.insn.mnemonic == ZYDIS_MNEMONIC_INT && !in.isFastFail();
    if (sysInt || unsupportedEvex(in) || !liftInstruction(sb, in.insn.mnemonic)) {
      if (opts.stubUntranslatable && !opts.onUnsupported) {
        // Continue at this instruction, outside what is lifted.
        Value c = arith::ConstantOp::create(
            b, loc, b.getI64Type(), b.getI64IntegerAttr(int64_t(addr)));
        mach::JumpIndirectOp::create(b, loc, c, state.flatten());
        return success();
      }
      if (!opts.onUnsupported)
        return error(addr, "no semantics for '" + in.text + "'");
      opts.onUnsupported(addr, ZydisMnemonicGetString(in.insn.mnemonic),
                         in.text, "no semantics");
      sb.begin(addr, in.insn, in.ops, loc);
    }
    if (failed(sb.finish())) {
      if (!opts.onUnsupported)
        return error(addr, "cannot lift '" + in.text + "': " + sb.error());
      opts.onUnsupported(addr, ZydisMnemonicGetString(in.insn.mnemonic),
                         in.text, sb.error());
      sb.begin(addr, in.insn, in.ops, loc);
      (void)sb.finish();
    }

    const Terminator &t = sb.terminator();
    auto args = state.flatten();
    auto constTarget = [&](Value v) -> std::optional<uint64_t> {
      APInt c;
      if (matchPattern(v, m_ConstantInt(&c)))
        return c.getZExtValue();
      return std::nullopt;
    };
    switch (t.kind) {
    case Terminator::None:
      break;
    case Terminator::Jump: {
      auto target = constTarget(t.target);
      if (Block *dst = target ? blockFor(*target) : nullptr) {
        cf::BranchOp::create(b, loc, dst, args);
        return success();
      }
      auto known = opts.indirectTargets.find(addr);
      if (known == opts.indirectTargets.end() || known->second.empty()) {
        mach::JumpIndirectOp::create(b, loc, t.target, args);
        return success();
      }
      // switch over the known targets; anything else stays unresolved.
      Block *other = new Block();
      block->getParent()->getBlocks().insertAfter(Region::iterator(block),
                                                  other);
      SmallVector<APInt> cases;
      SmallVector<Block *> dests;
      SmallVector<ValueRange> operands;
      for (uint64_t c : known->second) {
        Block *dst = blockFor(c);
        if (!dst || llvm::is_contained(dests, dst))
          continue;
        cases.push_back(APInt(64, c));
        dests.push_back(dst);
        operands.push_back(args);
      }
      cf::SwitchOp::create(b, loc, t.target, other, ValueRange{}, cases, dests,
                           operands);
      b.setInsertionPointToEnd(other);
      mach::JumpIndirectOp::create(b, loc, t.target, args);
      return success();
    }
    case Terminator::Branch: {
      if (opts.branchProven.count(addr) && !opts.keepProvenStubs) {
        auto taken = opts.branchTaken.find(addr);
        Block *dst = taken != opts.branchTaken.end() ? blockFor(taken->second)
                                                      : nullptr;
        if (!dst)
          return error(addr, "proven branch target not discovered");
        cf::BranchOp::create(b, loc, dst, args);
        return success();
      }
      auto target = constTarget(t.target);
      Block *dst = target ? blockFor(*target) : nullptr;
      Block *fall = blockFor(in.next());
      if (!dst || !fall)
        return error(addr, "conditional branch target not discovered");
      cf::CondBranchOp::create(b, loc, t.cond, dst, args, fall, args);
      return success();
    }
    case Terminator::Return:
      func::ReturnOp::create(b, loc, args);
      return success();
    case Terminator::Trap:
      mach::TrapOp::create(b, loc);
      return success();
    }

    // A call that never returns, or (survey mode only) a terminator
    // without semantics.
    if (in.isTerminator() || noReturnCalls.count(addr)) {
      mach::TrapOp::create(b, loc);
      return success();
    }
    addr = in.next();
    if (leaders.count(addr)) {
      cf::BranchOp::create(b, loc, blocks.at(addr), args);
      return success();
    }
    if (!insns.count(addr))
      return error(addr, "fell off the end of discovered code");
  }
}

/// rep string loop. `block` (the instruction's own block) is the header:
///   header: rcx == 0 ? next : body
///   body:   one iteration; rcx -= 1; then
///           rep:   -> header
///           repe:  rcx == 0 || !ZF ? next : header
///           repne: rcx == 0 ||  ZF ? next : header
LogicalResult FunctionLifter::emitRepString(const Insn &in, Block *header,
                                            MachineState &state,
                                            SemBuilder &sb) {
  Location loc = locFor(in.addr);
  Block *next = blockFor(in.next());
  if (!next)
    return error(in.addr, "rep instruction without a following block");
  auto i64 = b.getI64Type();
  auto rcxIdx = unsigned(Reg::RCX);
  Value zero = arith::ConstantOp::create(b, loc, i64, b.getI64IntegerAttr(0));
  Value done = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::eq,
                                     state.gpr[rcxIdx], zero);
  Block *body = new Block();
  auto types = MachineState::types(b.getContext());
  body->addArguments(types, SmallVector<Location>(types.size(), loc));
  header->getParent()->getBlocks().insertAfter(Region::iterator(header),
                                               body);
  auto args = state.flatten();
  cf::CondBranchOp::create(b, loc, done, next, args, body, args);

  b.setInsertionPointToEnd(body);
  state = MachineState::fromRange(body->getArguments());
  sb.begin(in.addr, in.insn, in.ops, loc);
  if (!liftInstruction(sb, in.insn.mnemonic))
    return error(in.addr, "no semantics for '" + in.text + "'");
  if (failed(sb.finish()))
    return error(in.addr, "cannot lift '" + in.text + "': " + sb.error());
  Value one = arith::ConstantOp::create(b, loc, i64, b.getI64IntegerAttr(1));
  Value rcx = arith::SubIOp::create(b, loc, state.gpr[rcxIdx], one);
  state.gpr[rcxIdx] = rcx;
  args = state.flatten();
  bool repe = in.insn.attributes & ZYDIS_ATTRIB_HAS_REPE;
  bool repne = in.insn.attributes & ZYDIS_ATTRIB_HAS_REPNE;
  if (!repe && !repne) {
    cf::BranchOp::create(b, loc, header, args);
    return success();
  }
  Value exit = arith::CmpIOp::create(b, loc, arith::CmpIPredicate::eq, rcx,
                                     zero);
  Value zf = state.flags[unsigned(mach::FlagKind::zf)];
  Value t = arith::ConstantOp::create(b, loc, b.getI1Type(),
                                      b.getBoolAttr(true));
  Value stop = repe ? Value(arith::XOrIOp::create(b, loc, zf, t)) : zf;
  exit = arith::OrIOp::create(b, loc, exit, stop);
  cf::CondBranchOp::create(b, loc, exit, next, args, header, args);
  return success();
}

/// Emits `@name.state(%p: !llvm.ptr)`: load state, call, store state.
void emitStateWrapper(ModuleOp module, func::FuncOp fn) {
  MLIRContext *ctx = module.getContext();
  OpBuilder b(ctx);
  b.setInsertionPointAfter(fn);
  Location loc = fn.getLoc();
  auto ptrTy = LLVM::LLVMPointerType::get(ctx);
  auto wrapper = func::FuncOp::create(
      b, loc, (fn.getName() + ".state").str(), b.getFunctionType({ptrTy}, {}));
  Block *blk = wrapper.addEntryBlock();
  b.setInsertionPointToStart(blk);
  Value base = blk->getArgument(0);
  auto at = [&](unsigned off) -> Value {
    return LLVM::GEPOp::create(b, loc, ptrTy, b.getI8Type(), base,
                               ArrayRef<LLVM::GEPArg>{int32_t(off)});
  };
  SmallVector<Value> args;
  for (unsigned i = 0; i < kNumGPRs; ++i)
    args.push_back(
        LLVM::LoadOp::create(b, loc, b.getI64Type(), at(StateLayout::gpr(i))));
  for (unsigned i = 0; i < kNumFlags; ++i) {
    Value byte =
        LLVM::LoadOp::create(b, loc, b.getI8Type(), at(StateLayout::flag(i)));
    args.push_back(arith::TruncIOp::create(b, loc, b.getI1Type(), byte));
  }
  for (unsigned i = 0; i < kNumXMMs; ++i)
    args.push_back(LLVM::LoadOp::create(b, loc, b.getIntegerType(128),
                                        at(StateLayout::xmm(i)), 1));
  for (unsigned i = 0; i < kNumSegs; ++i)
    args.push_back(
        LLVM::LoadOp::create(b, loc, b.getI64Type(), at(StateLayout::seg(i))));
  for (unsigned i = 0; i < kNumYMMHs; ++i)
    args.push_back(LLVM::LoadOp::create(b, loc, b.getIntegerType(128),
                                        at(StateLayout::ymmh(i)), 1));
  args.push_back(mach::UndefOp::create(b, loc, mach::MemType::get(ctx)));
  auto call = func::CallOp::create(b, loc, fn, args);
  unsigned r = 0;
  for (unsigned i = 0; i < kNumGPRs; ++i)
    LLVM::StoreOp::create(b, loc, call.getResult(r++), at(StateLayout::gpr(i)));
  for (unsigned i = 0; i < kNumFlags; ++i) {
    Value byte = arith::ExtUIOp::create(b, loc, b.getI8Type(),
                                        call.getResult(r++));
    LLVM::StoreOp::create(b, loc, byte, at(StateLayout::flag(i)));
  }
  for (unsigned i = 0; i < kNumXMMs; ++i)
    LLVM::StoreOp::create(b, loc, call.getResult(r++), at(StateLayout::xmm(i)),
                          1);
  for (unsigned i = 0; i < kNumSegs; ++i)
    LLVM::StoreOp::create(b, loc, call.getResult(r++), at(StateLayout::seg(i)));
  for (unsigned i = 0; i < kNumYMMHs; ++i)
    LLVM::StoreOp::create(b, loc, call.getResult(r++),
                          at(StateLayout::ymmh(i)), 1);
  func::ReturnOp::create(b, loc);
}

} // namespace

FailureOr<func::FuncOp> kraftwerk::x86::liftFunction(ModuleOp module,
                                                 const BinaryImage &image,
                                                 uint64_t entry,
                                                 StringRef name,
                                                 const LiftOptions &options) {
  FunctionLifter lifter(module, image, options);
  auto fn = lifter.lift(entry, name);
  if (failed(fn))
    return failure();
  // Calls and jumps through an import slot carry the import's name.
  fn->walk([&](Operation *op) {
    Value target;
    if (auto c = dyn_cast<mach::CallOp>(op))
      target = c.getTarget();
    else if (auto j = dyn_cast<mach::JumpIndirectOp>(op))
      target = j.getTarget();
    else
      return;
    auto ld = target.getDefiningOp<mach::LoadOp>();
    if (!ld)
      return;
    // Slot addresses are still sums of constants before canonicalization.
    std::function<std::optional<uint64_t>(Value)> fold =
        [&](Value v) -> std::optional<uint64_t> {
      APInt c;
      if (matchPattern(v, m_ConstantInt(&c)))
        return c.getZExtValue();
      if (auto add = v.getDefiningOp<arith::AddIOp>()) {
        auto a = fold(add.getLhs()), b2 = fold(add.getRhs());
        if (a && b2)
          return *a + *b2;
      }
      return std::nullopt;
    };
    auto slot = fold(ld.getAddr());
    if (!slot)
      return;
    if (auto imp = image.importAt(*slot))
      op->setAttr("kraftwerk.import", StringAttr::get(op->getContext(), *imp));
  });
  if (options.emitStateWrapper)
    emitStateWrapper(module, *fn);
  return fn;
}
