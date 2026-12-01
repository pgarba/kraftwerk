//===- LiftJIR.cpp - `dex` dialect to `jir` -------------------------------===//
//
// Registers become SSA values. Two analyses on the dex blocks come first:
//
// - Register categories (forward): narrow (32-bit), zero (a 32-bit constant
//   0, which the verifier lets act as null or as an integer), wide (a 64-bit
//   pair; the high register is `wide-hi`), reference. Registers whose
//   category conflicts at a merge are dead there (the verifier guarantees it).
// - Liveness (backward): only registers live at a block entry become block
//   arguments, so conflicting dead registers never need a value.
//
// Values live in registers in a storage form: narrow as i32, wide as i64,
// references as !jir.ref. float and double values are bitcast on the way in
// and out (the casts fold away when a value is used as it was written).
// Exceptional edges leave each throwing op inside a try range with the
// register values before the op.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Target/Dalvik/LiftJIR.h"
#include "kraftwerk/Dex/DexFile.h"
#include "kraftwerk/Dex/Instruction.h"
#include "kraftwerk/Dialect/Dex/DexOps.h"
#include "kraftwerk/Dialect/JIR/JIROps.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Dominance.h"
#include "mlir/IR/Dominance.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Transforms/Passes.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/FormatVariadic.h"

using namespace mlir;
using namespace kraftwerk;
using namespace kraftwerk::dex;
using jir::RefType;

bool kraftwerk::dex::parseProto(StringRef proto, std::vector<std::string> &params,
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

Type kraftwerk::dex::jirTypeFor(MLIRContext *ctx, StringRef d) {
  if (d.empty())
    return RefType::get(ctx);
  switch (d[0]) {
  case 'V': return Type();
  case 'Z': case 'B': case 'S': case 'C': case 'I': return IntegerType::get(ctx, 32);
  case 'J': return IntegerType::get(ctx, 64);
  case 'F': return Float32Type::get(ctx);
  case 'D': return Float64Type::get(ctx);
  default: return RefType::get(ctx);
  }
}

namespace {

const OpcodeInfo *infoFor(Operation *op) {
  static const llvm::StringMap<const OpcodeInfo *> map = [] {
    llvm::StringMap<const OpcodeInfo *> m;
    for (unsigned i = 0; i < 256; ++i)
      if (getOpcodeInfo(uint8_t(i)).valid())
        m[getOpcodeInfo(uint8_t(i)).opName] = &getOpcodeInfo(uint8_t(i));
    return m;
  }();
  StringRef name = op->getName().getStringRef();
  if (!name.consume_front("dex."))
    return nullptr;
  auto it = map.find(name);
  return it == map.end() ? nullptr : it->second;
}

enum class Cat : uint8_t { Undef, Zero, Narrow, Wide, WideHi, Ref, Conflict, Any };

Cat join(Cat a, Cat b) {
  if (a == b || b == Cat::Undef) return a;
  if (a == Cat::Undef) return b;
  if ((a == Cat::Zero && (b == Cat::Narrow || b == Cat::Ref))) return b;
  if ((b == Cat::Zero && (a == Cat::Narrow || a == Cat::Ref))) return a;
  return Cat::Conflict;
}

Cat catOfDesc(StringRef d) {
  if (d.empty()) return Cat::Ref;
  switch (d[0]) {
  case 'J': case 'D': return Cat::Wide;
  case 'L': case '[': return Cat::Ref;
  default: return Cat::Narrow;
  }
}

/// Suffix kind of aget/aput/iget/iput/sget/sput: "", "wide", "object", ...
StringRef accessKind(StringRef name) {
  size_t dash = name.find('-');
  return dash == StringRef::npos ? StringRef("int") : name.drop_front(dash + 1);
}
Cat catOfKind(StringRef k) {
  return k == "wide" ? Cat::Wide : k == "object" ? Cat::Ref : Cat::Narrow;
}

int64_t attrInt(Operation *op, StringRef n) { return op->getAttrOfType<IntegerAttr>(n).getInt(); }
uint32_t regAttr(Operation *op, StringRef n) { return uint32_t(attrInt(op, n)); }
StringRef strAttr(Operation *op, StringRef n) {
  auto a = op->getAttrOfType<StringAttr>(n);
  return a ? a.getValue() : StringRef();
}

/// Argument registers of an invoke / filled-new-array.
std::vector<uint32_t> argRegs(Operation *op) {
  std::vector<uint32_t> regs;
  if (auto r = op->getAttrOfType<DenseI32ArrayAttr>("regs"))
    for (int32_t x : r.asArrayRef())
      regs.push_back(uint32_t(x));
  else
    for (int64_t i = 0, n = attrInt(op, "count"); i < n; ++i)
      regs.push_back(uint32_t(attrInt(op, "first") + i));
  return regs;
}

/// Method descriptor "Lc;->name(args)ret" -> proto "(args)ret".
StringRef protoOf(StringRef method) {
  size_t p = method.find('(');
  return p == StringRef::npos ? StringRef() : method.drop_front(p);
}

struct Access {
  uint32_t reg;
  Cat cat;
};

/// Register reads and writes of one dex instruction. `move` writes the
/// category of its source (resolved by the caller through `copyFrom`).
struct Effects {
  std::vector<Access> reads, writes;
  int copyFrom = -1; ///< move: writes[0] gets the category of this register
  std::string error;
};

Effects effectsOf(Operation *op, const OpcodeInfo &info) {
  Effects e;
  StringRef n = info.name;
  auto rd = [&](StringRef a, Cat c) { e.reads.push_back({regAttr(op, a), c}); };
  auto wr = [&](StringRef a, Cat c) { e.writes.push_back({regAttr(op, a), c}); };
  auto typed = [&](StringRef t) {
    if (t.ends_with("int") || t.ends_with("float")) return Cat::Narrow;
    if (t.ends_with("long") || t.ends_with("double")) return Cat::Wide;
    return Cat::Narrow;
  };
  if (n.starts_with("move-result")) {
    wr("a", n == "move-result" ? Cat::Narrow : n == "move-result-wide" ? Cat::Wide : Cat::Ref);
  } else if (n == "move-exception") {
    wr("a", Cat::Ref);
  } else if (n.starts_with("move")) {
    Cat c = n.starts_with("move-wide") ? Cat::Wide : n.starts_with("move-object") ? Cat::Ref : Cat::Narrow;
    rd("b", c == Cat::Ref ? Cat::Ref : c);
    wr("a", c);
    if (c != Cat::Wide)
      e.copyFrom = int(regAttr(op, "b"));
  } else if (n == "return-void" || n == "nop") {
  } else if (n.starts_with("return")) {
    rd("a", n == "return" ? Cat::Narrow : n == "return-wide" ? Cat::Wide : Cat::Ref);
  } else if (n.starts_with("const-wide")) {
    wr("a", Cat::Wide);
  } else if (n.starts_with("const-string") || n == "const-class" || n == "const-method-handle" ||
             n == "const-method-type") {
    wr("a", Cat::Ref);
  } else if (n.starts_with("const")) {
    wr("a", attrInt(op, "lit") == 0 ? Cat::Zero : Cat::Narrow);
  } else if (n.starts_with("monitor") || n == "throw" || n == "fill-array-data") {
    rd("a", Cat::Ref);
  } else if (n == "check-cast") {
    rd("a", Cat::Ref);
    wr("a", Cat::Ref);
  } else if (n == "instance-of" || n == "array-length") {
    rd("b", Cat::Ref);
    wr("a", Cat::Narrow);
  } else if (n == "new-instance") {
    wr("a", Cat::Ref);
  } else if (n == "new-array") {
    rd("b", Cat::Narrow);
    wr("a", Cat::Ref);
  } else if (n.starts_with("filled-new-array")) {
    StringRef t = strAttr(op, "ref");
    Cat c = t.size() > 1 && (t[1] == 'L' || t[1] == '[') ? Cat::Ref : Cat::Narrow;
    for (uint32_t r : argRegs(op))
      e.reads.push_back({r, c});
  } else if (info.flags & (Goto)) {
  } else if (info.flags & Switch) {
    rd("a", Cat::Narrow);
  } else if (info.flags & If) {
    rd("a", Cat::Any);
    if (op->hasAttr("b"))
      rd("b", Cat::Any);
  } else if (n.starts_with("cmp")) {
    Cat c = n == "cmp-long" || n.ends_with("double") ? Cat::Wide : Cat::Narrow;
    rd("b", c);
    rd("c", c);
    wr("a", Cat::Narrow);
  } else if (n.starts_with("aget")) {
    rd("b", Cat::Ref);
    rd("c", Cat::Narrow);
    wr("a", catOfKind(accessKind(n)));
  } else if (n.starts_with("aput")) {
    rd("a", catOfKind(accessKind(n)));
    rd("b", Cat::Ref);
    rd("c", Cat::Narrow);
  } else if (n.starts_with("iget")) {
    rd("b", Cat::Ref);
    wr("a", catOfKind(accessKind(n)));
  } else if (n.starts_with("iput")) {
    rd("a", catOfKind(accessKind(n)));
    rd("b", Cat::Ref);
  } else if (n.starts_with("sget")) {
    wr("a", catOfKind(accessKind(n)));
  } else if (n.starts_with("sput")) {
    rd("a", catOfKind(accessKind(n)));
  } else if (info.flags & Invoke) {
    std::vector<uint32_t> regs = argRegs(op);
    std::vector<std::string> params;
    std::string ret;
    // invoke-custom: the call site's method type, no receiver.
    bool custom = info.index == IndexKind::CallSite;
    StringRef proto = custom ? strAttr(op, "site_proto")
                      : info.index == IndexKind::MethodProto ? strAttr(op, "proto")
                                                             : protoOf(strAttr(op, "ref"));
    if (!parseProto(proto, params, ret)) {
      e.error = "bad proto";
      return e;
    }
    size_t k = 0;
    if (!n.starts_with("invoke-static") && !custom) {
      if (regs.empty()) {
        e.error = "invoke without receiver";
        return e;
      }
      e.reads.push_back({regs[k++], Cat::Ref});
    }
    for (const std::string &p : params) {
      if (k >= regs.size()) {
        e.error = "invoke has too few argument registers";
        return e;
      }
      Cat c = catOfDesc(p);
      e.reads.push_back({regs[k], c});
      k += c == Cat::Wide ? 2 : 1;
    }
    if (k != regs.size())
      e.error = "invoke argument registers do not match the proto";
  } else if (n.contains("-to-")) {
    StringRef from = n.split("-to-").first, to = n.split("-to-").second;
    rd("b", typed(from));
    wr("a", typed(to));
  } else if (n.starts_with("neg-") || n.starts_with("not-")) {
    rd("b", typed(n));
    wr("a", typed(n));
  } else if (n.ends_with("/2addr")) {
    StringRef base = n.drop_back(6);
    bool shift = base.starts_with("sh") || base.starts_with("ushr");
    rd("a", typed(base));
    rd("b", shift ? Cat::Narrow : typed(base));
    wr("a", typed(base));
  } else if (n.contains("/lit") || n == "rsub-int") {
    rd("b", Cat::Narrow);
    wr("a", Cat::Narrow);
  } else if (info.format == Format::F23x) {
    bool shift = n.starts_with("sh") || n.starts_with("ushr");
    rd("b", typed(n));
    rd("c", shift ? Cat::Narrow : typed(n));
    wr("a", typed(n));
  } else {
    e.error = ("unhandled instruction " + n).str();
  }
  return e;
}

void applyWrite(std::vector<Cat> &s, Access w) {
  auto set = [&](uint32_t r, Cat c) {
    if (r >= s.size()) return;
    if (r > 0 && s[r - 1] == Cat::Wide) s[r - 1] = Cat::Undef;
    if (s[r] == Cat::Wide && r + 1 < s.size()) s[r + 1] = Cat::Undef;
    s[r] = c;
  };
  set(w.reg, w.cat);
  if (w.cat == Cat::Wide && w.reg + 1 < s.size())
    s[w.reg + 1] = Cat::WideHi;
}

struct TryRange {
  int64_t start, end;
  std::vector<std::pair<std::string, int64_t>> handlers; ///< "" = catch-all
};

class Lifter {
public:
  Lifter(MethodOp m, ModuleOp into) : method(m), into(into), ctx(m.getContext()), b(ctx) {}
  FailureOr<func::FuncOp> run(std::string &error);

private:
  struct BlockInfo {
    Block *jir = nullptr;
    std::vector<Cat> in;          ///< categories at entry
    std::vector<uint32_t> liveIn; ///< sorted
    llvm::DenseMap<uint32_t, unsigned> argIndex;
    bool handler = false;
  };

  bool fail(const Twine &msg) {
    if (err.empty())
      err = msg.str();
    return false;
  }
  const TryRange *tryAt(int64_t pc) const {
    for (const TryRange &t : tries)
      if (pc >= t.start && pc < t.end)
        return &t;
    return nullptr;
  }
  Block *dexBlockAt(int64_t pc) {
    auto it = blockByPc.find(pc);
    return it == blockByPc.end() ? nullptr : it->second;
  }
  bool analyze();
  bool liftBlock(Block *db);
  bool liftOp(Operation *op, const OpcodeInfo &info, Block *db);

  // Register access during lifting.
  Type storageOf(Cat c) {
    if (c == Cat::Wide) return b.getI64Type();
    if (c == Cat::Ref) return RefType::get(ctx);
    return b.getI32Type();
  }
  Value convert(Value v, Type t, Location loc);
  Value rd(uint32_t r, Type t, Location loc);
  void wr(uint32_t r, Value v, Location loc);
  SmallVector<Value> edgeArgs(Block *target, Location loc, bool exceptional = false);
  struct LocalVar {
    uint32_t reg;
    int64_t start, end;
    std::string name;
  };
  std::vector<LocalVar> locals;
  int64_t curPc = -1;     ///< pc of the instruction being lifted
  int64_t curNextPc = -1; ///< pc of the instruction after it
  int64_t codeEnd = -1;   ///< insns size (end of the last instruction)
  StringRef localName(uint32_t r, int64_t pc, bool def) const;

  MethodOp method;
  ModuleOp into;
  MLIRContext *ctx;
  OpBuilder b;
  std::string err;
  unsigned nregs = 0;
  std::vector<TryRange> tries;
  std::map<int64_t, Block *> blockByPc;
  llvm::DenseMap<Block *, BlockInfo> info;
  std::vector<Value> cur;
  Value pendingResult; ///< result of the last invoke / filled-new-array
  llvm::DenseMap<Block *, Value> endResult;
  Value pendingException;
  func::FuncOp func;
  Type retType;
};

Value Lifter::convert(Value v, Type t, Location loc) {
  Type from = v.getType();
  if (from == t)
    return v;
  if (isa<RefType>(t)) {
    if (isa<RefType>(from))
      return v; // descriptors are refined later; a ref is a ref
    // A zero constant used as an object.
    return jir::NullOp::create(b, loc, t);
  }
  if (isa<RefType>(from)) {
    // null stored where the analysis saw a zero constant.
    if (v.getDefiningOp<jir::NullOp>() && isa<IntegerType>(t))
      return arith::ConstantOp::create(b, loc, t, b.getZeroAttr(t));
    fail("an object is used as a primitive value");
    return arith::ConstantOp::create(b, loc, t, b.getZeroAttr(t));
  }
  if (from.getIntOrFloatBitWidth() == t.getIntOrFloatBitWidth())
    return arith::BitcastOp::create(b, loc, t, v);
  fail("register width mismatch");
  return arith::ConstantOp::create(b, loc, t, b.getZeroAttr(t));
}

Value Lifter::rd(uint32_t r, Type t, Location loc) {
  if (r >= nregs || !cur[r]) {
    fail(llvm::formatv("register v{0} is read before it is written", r));
    return isa<RefType>(t) ? Value(jir::NullOp::create(b, loc, t))
                           : Value(arith::ConstantOp::create(b, loc, t, b.getZeroAttr(t)));
  }
  return convert(cur[r], t, loc);
}

StringRef Lifter::localName(uint32_t r, int64_t pc, bool def) const {
  // A local that starts right after the defining instruction (javac and d8
  // put DBG_START_LOCAL at the next pc), else one that is live at pc.
  if (def && curNextPc >= 0)
    for (const LocalVar &l : locals)
      if (l.reg == r && l.start == curNextPc)
        return l.name;
  for (const LocalVar &l : locals)
    if (l.reg == r && l.start <= pc && pc < l.end)
      return l.name;
  return "";
}

/// Names a value after a source variable (a NameLoc around its location).
static void nameValue(Value v, StringRef name) {
  if (name.empty() || name == "this")
    return;
  MLIRContext *ctx = v.getContext();
  if (auto arg = dyn_cast<BlockArgument>(v)) {
    if (!isa<NameLoc>(arg.getLoc()))
      arg.setLoc(NameLoc::get(StringAttr::get(ctx, name), arg.getLoc()));
    return;
  }
  Operation *op = v.getDefiningOp();
  if (op && op->getNumResults() >= 1 && op->getResult(0) == v && !isa<NameLoc>(op->getLoc()) &&
      !op->hasTrait<OpTrait::ConstantLike>())
    op->setLoc(NameLoc::get(StringAttr::get(ctx, name), op->getLoc()));
}

void Lifter::wr(uint32_t r, Value v, Location loc) {
  if (r >= nregs) {
    fail(llvm::formatv("register v{0} out of range", r));
    return;
  }
  if (!locals.empty() && curPc >= 0)
    nameValue(v, localName(r, curPc, /*def=*/true));
  Type t = v.getType();
  if (isa<FloatType>(t))
    v = arith::BitcastOp::create(b, loc, t.isF32() ? b.getI32Type() : b.getI64Type(), v);
  if (r > 0 && cur[r - 1] && cur[r - 1].getType().isInteger(64))
    cur[r - 1] = Value();
  if (cur[r] && cur[r].getType().isInteger(64) && r + 1 < nregs)
    cur[r + 1] = Value();
  cur[r] = v;
  if (v.getType().isInteger(64) && r + 1 < nregs)
    cur[r + 1] = Value();
}

SmallVector<Value> Lifter::edgeArgs(Block *target, Location loc, bool exceptional) {
  BlockInfo &bi = info[target];
  SmallVector<Value> args;
  // A handler block entered normally (handlers may point at join code)
  // receives a null exception.
  if (bi.handler && !exceptional)
    args.push_back(jir::NullOp::create(b, loc, RefType::get(ctx)));
  for (uint32_t r : bi.liveIn)
    args.push_back(rd(r, storageOf(bi.in[r]), loc));
  return args;
}

bool Lifter::analyze() {
  // Categories: forward to a fixpoint.
  std::vector<Block *> order;
  for (Block &db : method.getBody())
    order.push_back(&db);
  for (Block *db : order) {
    blockByPc[getDexPc(&db->front())] = db;
    info[db].in.assign(nregs, Cat::Undef);
  }
  for (const TryRange &t : tries)
    for (auto &[type, pc] : t.handlers) {
      Block *h = dexBlockAt(pc);
      if (!h)
        return fail(llvm::formatv("handler {0:x4} is not a block", pc));
      info[h].handler = true;
    }
  // Entry state: parameters.
  {
    std::vector<Cat> &s = info[order.front()].in;
    uint32_t r = nregs - uint32_t(method.getIns().value_or(0));
    std::vector<std::string> params;
    std::string ret;
    parseProto(method.getProto(), params, ret);
    if (!(method.getAccess() & AccStatic) && r < nregs)
      s[r++] = Cat::Ref;
    for (const std::string &p : params) {
      Cat c = catOfDesc(p);
      if (r < nregs)
        applyWrite(s, {r, c});
      r += c == Cat::Wide ? 2 : 1;
    }
  }
  bool changed = true;
  auto merge = [&](Block *to, const std::vector<Cat> &s) {
    std::vector<Cat> &in = info[to].in;
    for (unsigned r = 0; r < nregs; ++r) {
      Cat j = join(in[r], s[r]);
      if (j != in[r])
        in[r] = j, changed = true;
    }
  };
  unsigned rounds = 0;
  while (changed) {
    changed = false;
    if (++rounds > 1000)
      return fail("category analysis does not converge");
    for (Block *db : order) {
      std::vector<Cat> s = info[db].in;
      for (Operation &op : *db) {
        const OpcodeInfo *oi = infoFor(&op);
        if (oi) {
          if ((oi->flags & Throw))
            if (const TryRange *t = tryAt(getDexPc(&op)))
              for (auto &[type, pc] : t->handlers)
                merge(dexBlockAt(pc), s);
          Effects e = effectsOf(&op, *oi);
          if (!e.error.empty())
            return fail(e.error);
          for (Access w : e.writes) {
            if (e.copyFrom >= 0 && e.copyFrom < int(nregs) && s[e.copyFrom] == Cat::Zero)
              w.cat = Cat::Zero;
            applyWrite(s, w);
          }
        }
      }
      for (Block *succ : db->getSuccessors())
        merge(succ, s);
    }
  }

  // Liveness: backward to a fixpoint (exceptional edges included).
  llvm::DenseMap<Block *, std::vector<bool>> liveIn;
  for (Block *db : order)
    liveIn[db].assign(nregs, false);
  changed = true;
  while (changed) {
    changed = false;
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
      Block *db = *it;
      std::vector<bool> live(nregs, false);
      for (Block *succ : db->getSuccessors())
        for (unsigned r = 0; r < nregs; ++r)
          if (liveIn[succ][r]) live[r] = true;
      for (auto opIt = db->rbegin(); opIt != db->rend(); ++opIt) {
        const OpcodeInfo *oi = infoFor(&*opIt);
        if (!oi)
          continue;
        Effects e = effectsOf(&*opIt, *oi);
        for (Access w : e.writes) {
          if (w.reg < nregs) live[w.reg] = false;
          if (w.cat == Cat::Wide && w.reg + 1 < nregs) live[w.reg + 1] = false;
        }
        for (Access rd : e.reads)
          if (rd.reg < nregs) live[rd.reg] = true;
        // State before a throwing op flows into the handlers.
        if (oi->flags & Throw)
          if (const TryRange *t = tryAt(getDexPc(&*opIt)))
            for (auto &[type, pc] : t->handlers)
              for (unsigned r = 0; r < nregs; ++r)
                if (liveIn[dexBlockAt(pc)][r]) live[r] = true;
      }
      if (live != liveIn[db])
        liveIn[db] = live, changed = true;
    }
  }
  for (Block *db : order) {
    BlockInfo &bi = info[db];
    for (unsigned r = 0; r < nregs; ++r) {
      if (!liveIn[db][r])
        continue;
      Cat c = bi.in[r];
      if (c == Cat::Undef || c == Cat::WideHi)
        continue; // never written on any path (or the high half of a pair)
      if (c == Cat::Conflict)
        return fail(llvm::formatv("register v{0} has conflicting types at {1:x4}", r,
                                  getDexPc(&db->front())));
      bi.liveIn.push_back(r);
    }
  }
  return true;
}

bool Lifter::liftBlock(Block *db) {
  BlockInfo &bi = info[db];
  b.setInsertionPointToEnd(bi.jir);
  if (db != &method.getBody().front()) {
    cur.assign(nregs, Value());
    unsigned base = bi.handler ? 1 : 0;
    for (size_t i = 0; i < bi.liveIn.size(); ++i)
      cur[bi.liveIn[i]] = bi.jir->getArgument(base + unsigned(i));
    pendingException = bi.handler ? bi.jir->getArgument(0) : Value();
  }
  // An invoke at the end of a block (a try range ends after it) hands its
  // result to the move-result that starts the only successor.
  pendingResult = Value();
  if (Block *pred = db->getSinglePredecessor())
    pendingResult = endResult.lookup(pred);
  for (Operation &op : *db) {
    // The pc after this instruction: the next op's, or the next block's.
    curNextPc = -1;
    if (Operation *n = op.getNextNode(); n && !isa<NextOp>(n))
      curNextPc = getDexPc(n);
    else if (Block *nb = db->getNextNode(); nb && !nb->empty())
      curNextPc = getDexPc(&nb->front());
    else
      curNextPc = int64_t(method.getRegisters().value_or(0)) < 0 ? -1 : codeEnd;
    if (auto next = dyn_cast<NextOp>(op)) {
      Location loc = op.getLoc();
      if (pendingResult)
        endResult[db] = pendingResult;
      cf::BranchOp::create(b, loc, info[next.getDest()].jir, edgeArgs(next.getDest(), loc));
      continue;
    }
    const OpcodeInfo *oi = infoFor(&op);
    if (!oi)
      return fail("unknown op " + op.getName().getStringRef());
    if (!liftOp(&op, *oi, db) || !err.empty()) {
      err += llvm::formatv(" (at {0:x4}: {1})", getDexPc(&op), oi->name).str();
      return false;
    }
  }
  return err.empty();
}

bool Lifter::liftOp(Operation *op, const OpcodeInfo &oi, Block *db) {
  Location loc = op->getLoc();
  StringRef n = oi.name;
  Type i32 = b.getI32Type(), i64 = b.getI64Type(), f32 = b.getF32Type(), f64 = b.getF64Type();
  auto objT = [&](StringRef = "") { return RefType::get(ctx); };
  auto reg = [&](StringRef a) { return regAttr(op, a); };
  int64_t pc = getDexPc(op);
  curPc = pc;
  const TryRange *inTry = (oi.flags & Throw) ? tryAt(pc) : nullptr;

  // Creates a jir op that may throw; inside a try range it gets the
  // exception result and the block is split by a jir.dispatch.
  auto throwing = [&](OperationState &st, Type result) -> Operation * {
    if (result)
      st.addTypes(result);
    if (inTry) {
      st.addTypes(objT("Ljava/lang/Throwable;"));
      st.addAttribute("in_try", b.getUnitAttr());
    }
    Operation *created = b.create(st);
    if (!inTry)
      return created;
    Value exc = created->getResults().back();
    Block *cont = new Block();
    cont->insertAfter(b.getInsertionBlock());
    SmallVector<Block *> handlers;
    SmallVector<Attribute> types;
    SmallVector<SmallVector<Value>> hops;
    for (auto &[type, hpc] : inTry->handlers) {
      Block *h = dexBlockAt(hpc);
      handlers.push_back(info[h].jir);
      types.push_back(b.getStringAttr(type));
      hops.push_back(edgeArgs(h, loc, /*exceptional=*/true));
    }
    SmallVector<ValueRange> hranges(hops.begin(), hops.end());
    jir::DispatchOp::create(b, loc, exc, ValueRange(), hranges, b.getArrayAttr(types),
                            cont, handlers);
    b.setInsertionPointToEnd(cont);
    return created;
  };
  auto simple = [&](StringRef name, Type result, ValueRange operands,
                    ArrayRef<NamedAttribute> attrs = {}) -> Operation * {
    OperationState st(loc, name);
    st.addOperands(operands);
    st.addAttributes(attrs);
    return throwing(st, result);
  };
  auto named = [&](StringRef k, Attribute v) { return b.getNamedAttr(k, v); };
  auto str = [&](StringRef s) { return b.getStringAttr(s); };
  auto cst = [&](Type t, int64_t v) -> Value { return arith::ConstantOp::create(b, loc, t, b.getIntegerAttr(t, v)); };
  auto typeOf = [&](StringRef kind, StringRef desc) -> Type {
    if (kind == "wide") return desc == "D" ? f64 : i64;
    if (kind == "object") return objT(desc);
    if (desc == "F") return f32;
    return i32;
  };

  if (n.starts_with("move-result")) {
    if (!pendingResult)
      return fail(llvm::formatv("{0} at {1:x4} without a result", n, pc));
    wr(reg("a"), pendingResult, loc);
    pendingResult = Value();
    return true;
  }
  pendingResult = Value();
  if (n == "nop")
    return true;
  if (n == "move-exception") {
    if (!pendingException)
      return fail(llvm::formatv("move-exception at {0:x4} outside a handler", pc));
    wr(reg("a"), pendingException, loc);
    return true;
  }
  if (n.starts_with("move")) {
    uint32_t src = reg("b");
    if (src >= nregs || !cur[src])
      return fail(llvm::formatv("register v{0} is read before it is written", src));
    // Copies the stored value (a zero constant stays a zero constant).
    wr(reg("a"), cur[src], loc);
    return true;
  }
  if (n == "return-void") {
    jir::ReturnOp::create(b, loc, Value());
    return true;
  }
  if (n.starts_with("return")) {
    jir::ReturnOp::create(b, loc, rd(reg("a"), retType, loc));
    return true;
  }
  if (n.starts_with("const-wide")) {
    wr(reg("a"), cst(i64, attrInt(op, "lit")), loc);
    return true;
  }
  if (n.starts_with("const-string")) {
    wr(reg("a"), jir::ConstStringOp::create(b, loc, objT("Ljava/lang/String;"), str(strAttr(op, "ref"))), loc);
    return true;
  }
  if (n == "const-class") {
    wr(reg("a"), simple("jir.const_class", objT("Ljava/lang/Class;"), {}, {named("type", op->getAttr("ref"))})->getResult(0), loc);
    return true;
  }
  if (n == "const-method-handle" || n == "const-method-type") {
    bool h = n == "const-method-handle";
    Attribute v = h ? op->getAttr("handle") : op->getAttr("ref");
    wr(reg("a"), simple("jir.const_opaque", objT(h ? "Ljava/lang/invoke/MethodHandle;" : "Ljava/lang/invoke/MethodType;"), {},
                        {named("kind", str(h ? "method_handle" : "method_type")), named("value", v)})->getResult(0), loc);
    return true;
  }
  if (n.starts_with("const")) {
    wr(reg("a"), cst(i32, int32_t(attrInt(op, "lit"))), loc);
    return true;
  }
  if (n.starts_with("monitor")) {
    simple("jir.monitor", Type(), {rd(reg("a"), objT(), loc)},
           n == "monitor-enter" ? ArrayRef<NamedAttribute>{named("enter", b.getUnitAttr())} : ArrayRef<NamedAttribute>{});
    return true;
  }
  if (n == "check-cast") {
    StringRef t = strAttr(op, "ref");
    wr(reg("a"), simple("jir.check_cast", objT(t), {rd(reg("a"), objT(), loc)}, {named("type", str(t))})->getResult(0), loc);
    return true;
  }
  if (n == "instance-of") {
    wr(reg("a"), simple("jir.instance_of", i32, {rd(reg("b"), objT(), loc)}, {named("type", op->getAttr("ref"))})->getResult(0), loc);
    return true;
  }
  if (n == "array-length") {
    wr(reg("a"), simple("jir.array_length", i32, {rd(reg("b"), objT(), loc)})->getResult(0), loc);
    return true;
  }
  if (n == "new-instance") {
    StringRef t = strAttr(op, "ref");
    wr(reg("a"), simple("jir.new", objT(t), {}, {named("type", str(t))})->getResult(0), loc);
    return true;
  }
  if (n == "new-array") {
    StringRef t = strAttr(op, "ref");
    Value len = rd(reg("b"), i32, loc);
    wr(reg("a"), simple("jir.new_array", objT(t), {len}, {named("type", str(t))})->getResult(0), loc);
    return true;
  }
  if (n.starts_with("filled-new-array")) {
    StringRef t = strAttr(op, "ref");
    Type et = typeOf(t.size() > 1 && (t[1] == 'L' || t[1] == '[') ? "object" : "int", t.drop_front());
    SmallVector<Value> elems;
    for (uint32_t r : argRegs(op))
      elems.push_back(rd(r, et, loc));
    pendingResult = simple("jir.filled_new_array", objT(t), elems, {named("type", str(t))})->getResult(0);
    return true;
  }
  if (n == "fill-array-data") {
    simple("jir.fill_array", Type(), {rd(reg("a"), objT(), loc)},
           {named("width", op->getAttr("width")), named("data", op->getAttr("data"))});
    return true;
  }
  if (n == "throw") {
    Value e = rd(reg("a"), objT(), loc);
    if (const TryRange *t = tryAt(pc)) {
      // A throw inside a try range goes to the handlers like any exception.
      auto dispatchTo = [&](Value exc) {
        SmallVector<Block *> handlers;
        SmallVector<Attribute> types;
        SmallVector<SmallVector<Value>> hops;
        for (auto &[type, hpc] : t->handlers) {
          Block *h = dexBlockAt(hpc);
          handlers.push_back(info[h].jir);
          types.push_back(b.getStringAttr(type));
          hops.push_back(edgeArgs(h, loc, /*exceptional=*/true));
        }
        // The normal successor is unreachable: `exc` is never null here.
        Block *dead = new Block();
        func.getBody().push_back(dead);
        SmallVector<ValueRange> hranges(hops.begin(), hops.end());
        jir::DispatchOp::create(b, loc, exc, ValueRange(), hranges, b.getArrayAttr(types), dead, handlers);
        OpBuilder::InsertionGuard g(b);
        b.setInsertionPointToEnd(dead);
        jir::ThrowOp::create(b, loc, jir::NullOp::create(b, loc, objT("Ljava/lang/Throwable;")));
      };
      // `throw null` throws a NullPointerException, which the handlers see
      // too (the branch folds away when the operand is known non-null).
      Value isNull = jir::RefEqOp::create(b, loc, b.getI1Type(), e, jir::NullOp::create(b, loc, objT()));
      Block *thr = new Block(), *npe = new Block();
      thr->insertAfter(b.getInsertionBlock());
      npe->insertAfter(thr);
      cf::CondBranchOp::create(b, loc, isNull, npe, ValueRange(), thr, ValueRange());
      b.setInsertionPointToEnd(thr);
      dispatchTo(e);
      b.setInsertionPointToEnd(npe);
      Value n = simple("jir.new", objT(), {}, {named("type", str("Ljava/lang/NullPointerException;"))})->getResult(0);
      simple("jir.invoke", Type(), {n},
             {named("kind", str("direct")), named("method", str("Ljava/lang/NullPointerException;-><init>()V"))});
      dispatchTo(n);
      return true;
    }
    jir::ThrowOp::create(b, loc, e);
    return true;
  }
  if (oi.flags & Goto) {
    Block *t = op->getSuccessor(0);
    cf::BranchOp::create(b, loc, info[t].jir, edgeArgs(t, loc));
    return true;
  }
  if (oi.flags & Switch) {
    Value v = rd(reg("a"), i32, loc);
    Block *def = op->getSuccessor(0);
    SmallVector<int32_t> keys;
    if (auto k = op->getAttrOfType<DenseI32ArrayAttr>("keys"))
      keys.assign(k.asArrayRef().begin(), k.asArrayRef().end());
    else
      for (unsigned i = 1; i < op->getNumSuccessors(); ++i)
        keys.push_back(int32_t(attrInt(op, "first_key") + (i - 1)));
    SmallVector<Block *> dests;
    SmallVector<SmallVector<Value>> ops;
    for (unsigned i = 1; i < op->getNumSuccessors(); ++i) {
      dests.push_back(info[op->getSuccessor(i)].jir);
      ops.push_back(edgeArgs(op->getSuccessor(i), loc));
    }
    SmallVector<ValueRange> ranges(ops.begin(), ops.end());
    cf::SwitchOp::create(b, loc, v, info[def].jir, edgeArgs(def, loc), b.getDenseI32ArrayAttr(keys), dests, ranges);
    return true;
  }
  if (oi.flags & If) {
    StringRef cond = n.drop_front(3); // eq, nez, ...
    bool z = cond.ends_with("z");
    if (z) cond = cond.drop_back();
    uint32_t ra = reg("a");
    if (ra >= nregs || !cur[ra])
      return fail(llvm::formatv("register v{0} is read before it is written", ra));
    Value a = cur[ra];
    Value c;
    bool isRef = isa<RefType>(a.getType());
    Value bv;
    if (!z) {
      uint32_t rb = reg("b");
      if (rb >= nregs || !cur[rb])
        return fail(llvm::formatv("register v{0} is read before it is written", rb));
      bv = cur[rb];
      isRef = isRef || isa<RefType>(bv.getType());
    }
    if (isRef) {
      if (cond != "eq" && cond != "ne")
        return fail("ordered compare on objects");
      Value l = convert(a, objT(), loc);
      Value r = z ? Value(jir::NullOp::create(b, loc, objT())) : convert(bv, objT(), loc);
      c = jir::RefEqOp::create(b, loc, b.getI1Type(), l, r);
      if (cond == "ne")
        c = arith::XOrIOp::create(b, loc, c, arith::ConstantOp::create(b, loc, b.getI1Type(), b.getBoolAttr(true)));
    } else {
      Value l = convert(a, i32, loc);
      Value r = z ? cst(i32, 0) : convert(bv, i32, loc);
      arith::CmpIPredicate p = llvm::StringSwitch<arith::CmpIPredicate>(cond)
                                   .Case("eq", arith::CmpIPredicate::eq).Case("ne", arith::CmpIPredicate::ne)
                                   .Case("lt", arith::CmpIPredicate::slt).Case("ge", arith::CmpIPredicate::sge)
                                   .Case("gt", arith::CmpIPredicate::sgt).Default(arith::CmpIPredicate::sle);
      c = arith::CmpIOp::create(b, loc, p, l, r);
    }
    Block *t = op->getSuccessor(0), *f = op->getSuccessor(1);
    cf::CondBranchOp::create(b, loc, c, info[t].jir, edgeArgs(t, loc), info[f].jir, edgeArgs(f, loc));
    return true;
  }
  if (n.starts_with("cmp")) {
    Type t = n == "cmp-long" ? i64 : n.ends_with("double") ? f64 : f32;
    Value l = rd(reg("b"), t, loc), r = rd(reg("c"), t, loc);
    auto c = jir::CmpOp::create(b, loc, i32, l, r);
    if (n.starts_with("cmpg"))
      c.setNanGreater(true);
    wr(reg("a"), c, loc);
    return true;
  }
  if (n.starts_with("aget") || n.starts_with("aput")) {
    StringRef kind = accessKind(n);
    Value arr = rd(reg("b"), objT(), loc);
    std::string ad = jir::staticDescriptor(arr);
    StringRef ed = StringRef(ad).starts_with("[") ? StringRef(ad).drop_front() : StringRef();
    Type et = typeOf(kind, ed);
    Value idx = rd(reg("c"), i32, loc);
    if (n.starts_with("aget")) {
      wr(reg("a"), simple("jir.aload", et, {arr, idx}, {named("kind", str(kind))})->getResult(0), loc);
    } else {
      Value v = rd(reg("a"), et, loc);
      simple("jir.astore", Type(), {arr, idx, v}, {named("kind", str(kind))});
    }
    return true;
  }
  if (n.starts_with("iget") || n.starts_with("iput") || n.starts_with("sget") || n.starts_with("sput")) {
    StringRef kind = accessKind(n);
    StringRef field = strAttr(op, "ref");
    StringRef fdesc = field.rsplit(':').second;
    Type ft = jirTypeFor(ctx, fdesc);
    bool inst = n[0] == 'i';
    bool get = n[1] == 'g';
    SmallVector<Value> operands;
    if (inst)
      operands.push_back(rd(reg("b"), objT(), loc));
    if (!get)
      operands.push_back(rd(reg("a"), ft, loc));
    (void)kind;
    Operation *o = simple(inst ? (get ? "jir.get_field" : "jir.put_field") : (get ? "jir.get_static" : "jir.put_static"),
                          get ? ft : Type(), operands, {named("field", str(field))});
    if (get)
      wr(reg("a"), o->getResult(0), loc);
    return true;
  }
  if (oi.flags & Invoke) {
    bool custom = oi.index == IndexKind::CallSite;
    // invoke-custom: `method` is the call site's name, `proto` its method
    // type; the bootstrap method and its extra arguments come along.
    StringRef m = custom ? strAttr(op, "site_name") : strAttr(op, "ref");
    StringRef kind = n.drop_front(7).split('/').first; // virtual, super, ...
    std::vector<std::string> params;
    std::string ret;
    StringRef proto = custom ? strAttr(op, "site_proto")
                      : oi.index == IndexKind::MethodProto ? strAttr(op, "proto")
                                                           : protoOf(m);
    if (!parseProto(proto, params, ret))
      return fail("bad proto " + proto);
    std::vector<uint32_t> regs = argRegs(op);
    SmallVector<Value> args;
    size_t k = 0;
    if (kind != "static" && !custom)
      args.push_back(rd(regs[k++], objT(m.split("->").first), loc));
    for (const std::string &p : params) {
      if (k >= regs.size())
        return fail("invoke has too few argument registers");
      args.push_back(rd(regs[k], jirTypeFor(ctx, p), loc));
      k += catOfDesc(p) == Cat::Wide ? 2 : 1;
    }
    SmallVector<NamedAttribute> attrs = {named("kind", str(kind)), named("method", str(m))};
    if (oi.index == IndexKind::MethodProto)
      attrs.push_back(named("proto", op->getAttr("proto")));
    if (custom) {
      attrs.push_back(named("proto", op->getAttr("site_proto")));
      attrs.push_back(named("jir.bootstrap", op->getAttr("bootstrap")));
      attrs.push_back(named("jir.site_args", op->getAttr("site_args")));
    }
    Operation *call = simple("jir.invoke", jirTypeFor(ctx, ret), args, attrs);
    if (!ret.empty() && ret != "V")
      pendingResult = call->getResult(0);
    return true;
  }
  if (n.contains("-to-")) {
    auto [from, to] = n.split("-to-");
    auto ty = [&](StringRef s) { return s == "int" ? i32 : s == "long" ? i64 : s == "float" ? f32 : f64; };
    if (to == "byte" || to == "char" || to == "short") {
      Value v = rd(reg("b"), i32, loc);
      Type nt = b.getIntegerType(to == "byte" ? 8 : 16);
      Value t = arith::TruncIOp::create(b, loc, nt, v);
      Value r = to == "char" ? Value(arith::ExtUIOp::create(b, loc, i32, t)) : Value(arith::ExtSIOp::create(b, loc, i32, t));
      wr(reg("a"), r, loc);
      return true;
    }
    Type ft = ty(from), tt = ty(to);
    Value v = rd(reg("b"), ft, loc), r;
    if (isa<IntegerType>(ft) && isa<IntegerType>(tt))
      r = ft.getIntOrFloatBitWidth() < tt.getIntOrFloatBitWidth() ? Value(arith::ExtSIOp::create(b, loc, tt, v))
                                                                  : Value(arith::TruncIOp::create(b, loc, tt, v));
    else if (isa<IntegerType>(ft))
      r = arith::SIToFPOp::create(b, loc, tt, v);
    else if (isa<IntegerType>(tt))
      r = jir::FToIOp::create(b, loc, tt, v);
    else
      r = ft.isF32() ? Value(arith::ExtFOp::create(b, loc, tt, v)) : Value(arith::TruncFOp::create(b, loc, tt, v));
    wr(reg("a"), r, loc);
    return true;
  }

  // Arithmetic: binop (23x), /2addr, /lit8, /lit16, rsub-int, neg-, not-.
  StringRef base = n;
  bool lit = false, twoAddr = false;
  if (base.ends_with("/2addr")) base = base.drop_back(6), twoAddr = true;
  else if (base.contains("/lit")) base = base.split('/').first, lit = true;
  else if (base == "rsub-int") lit = true;
  auto [opn, tname] = base.split('-');
  Type t = tname == "int" ? i32 : tname == "long" ? i64 : tname == "float" ? f32 : f64;
  if (opn == "neg" || opn == "not") {
    Value v = rd(reg("b"), t, loc), r;
    if (isa<FloatType>(t)) r = arith::NegFOp::create(b, loc, v);
    else if (opn == "neg") r = arith::SubIOp::create(b, loc, cst(t, 0), v);
    else r = arith::XOrIOp::create(b, loc, v, cst(t, -1));
    wr(reg("a"), r, loc);
    return true;
  }
  Value lhs, rhs;
  bool shift = opn == "shl" || opn == "shr" || opn == "ushr";
  if (lit) {
    lhs = rd(reg("b"), i32, loc);
    rhs = cst(i32, attrInt(op, "lit"));
    if (opn == "rsub") std::swap(lhs, rhs), opn = "sub";
  } else if (twoAddr) {
    lhs = rd(reg("a"), t, loc);
    rhs = rd(reg("b"), shift ? i32 : t, loc);
  } else {
    lhs = rd(reg("b"), t, loc);
    rhs = rd(reg("c"), shift ? i32 : t, loc);
  }
  Value r;
  if (shift) {
    unsigned w = t.getIntOrFloatBitWidth();
    Value cnt = arith::AndIOp::create(b, loc, rhs, cst(i32, w - 1));
    if (w == 64) cnt = arith::ExtUIOp::create(b, loc, i64, cnt);
    if (opn == "shl") r = arith::ShLIOp::create(b, loc, lhs, cnt);
    else if (opn == "shr") r = arith::ShRSIOp::create(b, loc, lhs, cnt);
    else r = arith::ShRUIOp::create(b, loc, lhs, cnt);
  } else if (isa<FloatType>(t)) {
    if (opn == "add") r = arith::AddFOp::create(b, loc, lhs, rhs);
    else if (opn == "sub") r = arith::SubFOp::create(b, loc, lhs, rhs);
    else if (opn == "mul") r = arith::MulFOp::create(b, loc, lhs, rhs);
    else if (opn == "div") r = arith::DivFOp::create(b, loc, lhs, rhs);
    else if (opn == "rem") r = arith::RemFOp::create(b, loc, lhs, rhs);
  } else {
    if (opn == "add") r = arith::AddIOp::create(b, loc, lhs, rhs);
    else if (opn == "sub") r = arith::SubIOp::create(b, loc, lhs, rhs);
    else if (opn == "mul") r = arith::MulIOp::create(b, loc, lhs, rhs);
    else if (opn == "and") r = arith::AndIOp::create(b, loc, lhs, rhs);
    else if (opn == "or") r = arith::OrIOp::create(b, loc, lhs, rhs);
    else if (opn == "xor") r = arith::XOrIOp::create(b, loc, lhs, rhs);
    else if (opn == "div" || opn == "rem") {
      SmallVector<NamedAttribute> attrs;
      if (opn == "rem") attrs.push_back(named("rem", b.getUnitAttr()));
      r = simple("jir.div", t, {lhs, rhs}, attrs)->getResult(0);
    }
  }
  if (!r)
    return fail("unhandled instruction " + n);
  wr(reg("a"), r, loc);
  return true;
}

FailureOr<func::FuncOp> Lifter::run(std::string &error) {
  if (method.getBody().empty()) {
    error = "method has no code";
    return failure();
  }
  nregs = uint32_t(method.getRegisters().value_or(0));
  if (auto ls = method->getAttrOfType<ArrayAttr>("dex.locals")) {
    // The end of the code: the largest local end (locals end at insns size).
    for (Attribute a : ls)
      codeEnd = std::max<int64_t>(codeEnd, cast<IntegerAttr>(cast<ArrayAttr>(a)[2]).getInt());
  }
  if (auto ls = method->getAttrOfType<ArrayAttr>("dex.locals"))
    for (Attribute a : ls) {
      auto e = cast<ArrayAttr>(a);
      locals.push_back({uint32_t(cast<IntegerAttr>(e[0]).getInt()), cast<IntegerAttr>(e[1]).getInt(),
                        cast<IntegerAttr>(e[2]).getInt(), cast<StringAttr>(e[3]).getValue().str()});
    }
  if (auto ts = method.getTries())
    for (Attribute a : *ts) {
      auto d = cast<DictionaryAttr>(a);
      TryRange t{cast<IntegerAttr>(d.get("start")).getInt(), cast<IntegerAttr>(d.get("end")).getInt(), {}};
      for (Attribute h : cast<ArrayAttr>(d.get("handlers"))) {
        auto p = cast<ArrayAttr>(h);
        t.handlers.push_back({cast<StringAttr>(p[0]).getValue().str(), cast<IntegerAttr>(p[1]).getInt()});
      }
      if (auto ca = d.get("catch_all"))
        t.handlers.push_back({"", cast<IntegerAttr>(ca).getInt()});
      tries.push_back(std::move(t));
    }
  if (!analyze()) {
    error = err;
    return failure();
  }

  auto cls = method->getParentOfType<ClassOp>();
  bool isStatic = method.getAccess() & AccStatic;
  std::vector<std::string> params;
  std::string ret;
  if (!parseProto(method.getProto(), params, ret)) {
    error = "bad proto";
    return failure();
  }
  SmallVector<Type> argTypes;
  if (!isStatic)
    argTypes.push_back(RefType::get(ctx));
  for (const std::string &p : params)
    argTypes.push_back(jirTypeFor(ctx, p));
  retType = jirTypeFor(ctx, ret);
  SmallVector<Type> results;
  if (retType)
    results.push_back(retType);
  b.setInsertionPointToEnd(into.getBody());
  std::string name = (cls.getName() + "->" + method.getName() + method.getProto()).str();
  func = func::FuncOp::create(b, method.getLoc(), name, b.getFunctionType(argTypes, results));
  func->setAttr("jir.access", b.getI32IntegerAttr(int32_t(method.getAccess())));
  if (isStatic)
    func->setAttr("jir.static", b.getUnitAttr());

  // Blocks: the dex entry is the function entry; others take the live
  // registers (handlers the exception first).
  for (Block &db : method.getBody()) {
    BlockInfo &bi = info[&db];
    if (&db == &method.getBody().front()) {
      bi.jir = func.addEntryBlock();
      continue;
    }
    bi.jir = new Block();
    func.getBody().push_back(bi.jir);
    if (bi.handler)
      bi.jir->addArgument(RefType::get(ctx), db.front().getLoc());
    int64_t startPc = getDexPc(&db.front());
    for (uint32_t r : bi.liveIn) {
      BlockArgument a = bi.jir->addArgument(storageOf(bi.in[r]), db.front().getLoc());
      nameValue(a, localName(r, startPc, /*def=*/false));
    }
  }
  // Entry registers from the parameters.
  cur.assign(nregs, Value());
  {
    Block *entry = &func.getBody().front();
    b.setInsertionPointToStart(entry);
    uint32_t r = nregs - uint32_t(method.getIns().value_or(0));
    unsigned ai = 0;
    if (!isStatic && r < nregs)
      cur[r++] = entry->getArgument(ai++);
    for (const std::string &p : params) {
      Value v = entry->getArgument(ai++);
      nameValue(v, localName(r, 0, /*def=*/false));
      if (r < nregs)
        wr(r, v, method.getLoc());
      r += catOfDesc(p) == Cat::Wide ? 2 : 1;
    }
  }
  for (Block &db : method.getBody())
    if (!liftBlock(&db))
      break;
  if (!err.empty()) {
    error = err;
    if (getenv("KRAFTWERK_JIR_DEBUG"))
      func->print(llvm::errs(), OpPrintingFlags().printGenericOpForm().assumeVerified());
    func.erase();
    return failure();
  }
  return func;
}

} // namespace

FailureOr<func::FuncOp> kraftwerk::dex::liftMethod(MethodOp method, ModuleOp into, std::string &error) {
  method.getContext()->loadDialect<jir::JIRDialect, arith::ArithDialect, cf::ControlFlowDialect,
                                   func::FuncDialect>();
  Lifter l(method, into);
  return l.run(error);
}

static LogicalResult simplifyOnce(Operation *root);

SmallVector<SmallVector<Value>> kraftwerk::dex::successorOperandLists(Operation *term) {
  SmallVector<SmallVector<Value>> out;
  auto br = cast<BranchOpInterface>(term);
  for (unsigned i = 0; i < term->getNumSuccessors(); ++i) {
    SuccessorOperands so = br.getSuccessorOperands(i);
    OperandRange fwd = so.getForwardedOperands();
    out.push_back(SmallVector<Value>(fwd.begin(), fwd.end()));
  }
  return out;
}

Operation *kraftwerk::dex::rebuildBranch(Operation *term, ArrayRef<Block *> dests,
                                         ArrayRef<SmallVector<Value>> ops) {
  OpBuilder b(term);
  Location loc = term->getLoc();
  Operation *n = nullptr;
  if (isa<cf::BranchOp>(term)) {
    n = cf::BranchOp::create(b, loc, dests[0], ops[0]);
  } else if (auto c = dyn_cast<cf::CondBranchOp>(term)) {
    n = cf::CondBranchOp::create(b, loc, c.getCondition(), dests[0], ops[0], dests[1], ops[1]);
  } else if (auto sw = dyn_cast<cf::SwitchOp>(term)) {
    SmallVector<int32_t> vals;
    if (auto cv = sw.getCaseValues())
      for (APInt v : cv->getValues<APInt>())
        vals.push_back(int32_t(v.getZExtValue()));
    SmallVector<ValueRange> caseOps(ops.begin() + 1, ops.end());
    n = cf::SwitchOp::create(b, loc, sw.getFlag(), dests[0], ops[0], b.getDenseI32ArrayAttr(vals),
                             dests.drop_front(), caseOps);
  } else if (auto d = dyn_cast<jir::DispatchOp>(term)) {
    SmallVector<ValueRange> hops(ops.begin() + 1, ops.end());
    n = jir::DispatchOp::create(b, loc, d.getException(), ops[0], hops, d.getTypes(), dests[0], dests.drop_front());
  } else {
    return term;
  }
  term->erase();
  return n;
}

namespace {
/// Block arguments that only ever receive bitcasts of floats (registers
/// hold floats as integer bits) become float arguments.
bool retypeFloatArgs(func::FuncOp f) {
  bool any = false;
  for (Block &blk : f.getBody()) {
    if (blk.isEntryBlock())
      continue;
    for (BlockArgument arg : blk.getArguments()) {
      Type it = arg.getType();
      if (!it.isInteger(32) && !it.isInteger(64))
        continue;
      Type ft;
      bool ok = true, sawCast = false;
      SmallVector<std::pair<BranchOpInterface, unsigned>> edges;
      for (auto pi = blk.pred_begin(); pi != blk.pred_end() && ok; ++pi) {
        auto br = dyn_cast<BranchOpInterface>((*pi)->getTerminator());
        if (!br) { ok = false; break; }
        SuccessorOperands so = br.getSuccessorOperands(pi.getSuccessorIndex());
        if (arg.getArgNumber() < so.getProducedOperandCount() || arg.getArgNumber() >= so.size()) { ok = false; break; }
        Value in = so[arg.getArgNumber()];
        if (in == arg)
          continue;
        if (auto bc = in.getDefiningOp<arith::BitcastOp>()) {
          if (ft && ft != bc.getIn().getType()) ok = false;
          ft = bc.getIn().getType();
          sawCast = true;
        } else if (auto c = in.getDefiningOp<arith::ConstantOp>()) {
          (void)c;
        } else if (auto ba = dyn_cast<BlockArgument>(in); ba && isa<FloatType>(ba.getType())) {
          ok = false; // handled in a later round once retyped
        } else {
          ok = false;
        }
      }
      if (!ok || !sawCast || !ft)
        continue;
      // Every use must be a bitcast to the float type (or a forwarding edge).
      bool usesOk = llvm::all_of(arg.getUses(), [&](OpOperand &u) {
        if (auto bc = dyn_cast<arith::BitcastOp>(u.getOwner()))
          return bc.getType() == ft;
        return isa<BranchOpInterface>(u.getOwner());
      });
      if (!usesOk)
        continue;
      // Rewrite incoming values.
      for (auto pi = blk.pred_begin(); pi != blk.pred_end(); ++pi) {
        auto br = cast<BranchOpInterface>((*pi)->getTerminator());
        SuccessorOperands so = br.getSuccessorOperands(pi.getSuccessorIndex());
        Value in = so[arg.getArgNumber()];
        if (in == arg)
          continue;
        OpBuilder b(br);
        Value nv = in.getDefiningOp<arith::BitcastOp>() ? in.getDefiningOp<arith::BitcastOp>().getIn()
                                                        : Value(arith::BitcastOp::create(b, br.getLoc(), ft, in));
        so.getMutableForwardedOperands()[arg.getArgNumber() - so.getProducedOperandCount()].set(nv);
      }
      // Branch uses (forwarding to other blocks) need the integer form.
      arg.setType(ft);
      OpBuilder b(&blk, blk.begin());
      Value asInt = arith::BitcastOp::create(b, arg.getLoc(), it, arg);
      // Forwarding the argument to itself (a loop back edge) keeps the float.
      auto selfForward = [&](OpOperand &u) {
        auto br = dyn_cast<BranchOpInterface>(u.getOwner());
        if (!br)
          return false;
        for (unsigned s = 0; s < u.getOwner()->getNumSuccessors(); ++s) {
          if (u.getOwner()->getSuccessor(s) != &blk)
            continue;
          SuccessorOperands so = br.getSuccessorOperands(s);
          OperandRange fwd = so.getForwardedOperands();
          unsigned idx = arg.getArgNumber() - so.getProducedOperandCount();
          if (idx < fwd.size() && fwd.getBeginOperandIndex() + idx == u.getOperandNumber())
            return true;
        }
        return false;
      };
      arg.replaceUsesWithIf(asInt, [&](OpOperand &u) { return u.getOwner() != asInt.getDefiningOp() && !selfForward(u); });
      any = true;
    }
  }
  return any;
}
/// A block argument that receives one value (besides itself) is that value.
bool removeRedundantArgs(func::FuncOp f) {
  bool any = false;
  for (Block &blk : f.getBody()) {
    if (blk.isEntryBlock())
      continue;
    for (int i = int(blk.getNumArguments()) - 1; i >= 0; --i) {
      BlockArgument arg = blk.getArgument(unsigned(i));
      Value common;
      bool ok = true;
      SmallVector<std::pair<BranchOpInterface, unsigned>> edges;
      for (auto pi = blk.pred_begin(); pi != blk.pred_end() && ok; ++pi) {
        auto br = dyn_cast<BranchOpInterface>((*pi)->getTerminator());
        if (!br) { ok = false; break; }
        SuccessorOperands so = br.getSuccessorOperands(pi.getSuccessorIndex());
        if (unsigned(i) < so.getProducedOperandCount() || unsigned(i) >= so.size()) { ok = false; break; }
        Value in = so[unsigned(i)];
        edges.push_back({br, pi.getSuccessorIndex()});
        if (in == arg)
          continue;
        if (common && common != in) ok = false;
        common = in;
      }
      if (!ok || !common || edges.empty())
        continue;
      // The value must dominate the block: it does if it is defined outside
      // the cycle; be conservative and require a block argument of a
      // dominating block, a function argument or a constant-like op.
      if (Operation *def = common.getDefiningOp()) {
        if (!def->hasTrait<OpTrait::ConstantLike>()) {
          DominanceInfo dom(f);
          if (!dom.properlyDominates(def->getBlock(), &blk))
            continue;
        }
      } else {
        DominanceInfo dom(f);
        if (!dom.dominates(cast<BlockArgument>(common).getOwner(), &blk))
          continue;
      }
      arg.replaceAllUsesWith(common);
      // Drop the operand on every edge into the block (per terminator).
      llvm::SetVector<Operation *> terms;
      for (auto &[br, s] : edges)
        terms.insert(br.getOperation());
      for (Operation *term : terms) {
        auto lists = successorOperandLists(term);
        SmallVector<Block *> dests(term->getSuccessors().begin(), term->getSuccessors().end());
        auto brI = cast<BranchOpInterface>(term);
        for (unsigned s = 0; s < dests.size(); ++s)
          if (dests[s] == &blk) {
            unsigned produced = brI.getSuccessorOperands(s).getProducedOperandCount();
            lists[s].erase(lists[s].begin() + (unsigned(i) - produced));
          }
        rebuildBranch(term, dests, lists);
      }
      blk.eraseArgument(unsigned(i));
      any = true;
    }
  }
  return any;
}

/// A block entered by exactly one edge uses the incoming values directly.
bool forwardSinglePredArgs(func::FuncOp f) {
  bool any = false;
  for (Block &blk : f.getBody()) {
    if (blk.isEntryBlock() || blk.getNumArguments() == 0)
      continue;
    auto pi = blk.pred_begin();
    if (pi == blk.pred_end() || std::next(pi) != blk.pred_end())
      continue;
    auto br = dyn_cast<BranchOpInterface>((*pi)->getTerminator());
    if (!br)
      continue;
    unsigned si = pi.getSuccessorIndex();
    SuccessorOperands so = br.getSuccessorOperands(si);
    unsigned produced = so.getProducedOperandCount();
    if (so.size() != blk.getNumArguments())
      continue;
    Operation *term = br.getOperation();
    auto lists = successorOperandLists(term);
    SmallVector<Block *> dests(term->getSuccessors().begin(), term->getSuccessors().end());
    bool changedHere = false;
    for (int i = int(blk.getNumArguments()) - 1; i >= int(produced); --i) {
      Value in = lists[si][unsigned(i) - produced];
      if (in == blk.getArgument(unsigned(i)))
        continue;
      blk.getArgument(unsigned(i)).replaceAllUsesWith(in);
      lists[si].erase(lists[si].begin() + (i - int(produced)));
      blk.eraseArgument(unsigned(i));
      changedHere = true;
    }
    if (changedHere) {
      rebuildBranch(term, dests, lists);
      any = true;
    }
  }
  return any;
}
} // namespace

LogicalResult kraftwerk::dex::simplifyJIR(Operation *root) {
  for (int round = 0; round < 4; ++round) {
    bool changed = false;
    root->walk([&](func::FuncOp f) {
      changed |= forwardSinglePredArgs(f);
      changed |= removeRedundantArgs(f);
      changed |= retypeFloatArgs(f);
    });
    if (failed(simplifyOnce(root)))
      return failure();
    if (!changed)
      break;
  }
  return success();
}

static LogicalResult simplifyOnce(Operation *root) {
  PassManager pm(root->getContext(), root->getName().getStringRef());
  pm.addPass(createCanonicalizerPass());
  pm.addPass(createCSEPass());
  pm.addPass(createCanonicalizerPass());
  return pm.run(root);
}
