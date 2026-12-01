//===- DexImport.cpp - DEX file to `dex` dialect --------------------------===//

#include "kraftwerk/Target/Dalvik/DexImport.h"
#include "kraftwerk/Dex/Instruction.h"
#include "kraftwerk/Dialect/Dex/DexOps.h"

#include "mlir/IR/Builders.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/FormatVariadic.h"

#include <map>
#include <set>

using namespace mlir;
using namespace kraftwerk::dex;

namespace {

Attribute encodedValueAttr(Builder &b, const DexFile &dex, const EncodedValue &v) {
  auto ref = [&](StringRef kind, std::string text) -> Attribute {
    return b.getDictionaryAttr({b.getNamedAttr("kind", b.getStringAttr(kind)),
                                b.getNamedAttr("value", b.getStringAttr(text))});
  };
  switch (v.kind) {
  case EncodedValue::Byte: return b.getIntegerAttr(b.getIntegerType(8), int8_t(v.bits));
  case EncodedValue::Short: return b.getIntegerAttr(b.getIntegerType(16), int16_t(v.bits));
  case EncodedValue::Char:
    return b.getIntegerAttr(b.getIntegerType(16, /*isSigned=*/false), uint16_t(v.bits));
  case EncodedValue::Int: return b.getI32IntegerAttr(int32_t(v.bits));
  case EncodedValue::Long: return b.getI64IntegerAttr(int64_t(v.bits));
  case EncodedValue::Float: {
    uint32_t bits = uint32_t(v.bits);
    float f;
    std::memcpy(&f, &bits, 4);
    return b.getF32FloatAttr(f);
  }
  case EncodedValue::Double: {
    double d;
    std::memcpy(&d, &v.bits, 8);
    return b.getF64FloatAttr(d);
  }
  case EncodedValue::String: return b.getStringAttr(mutf8ToUtf8(dex.string(uint32_t(v.bits))));
  case EncodedValue::Type: return ref("type", dex.type(uint32_t(v.bits)).str());
  case EncodedValue::Field: return ref("field", dex.fieldRef(uint32_t(v.bits)));
  case EncodedValue::Enum: return ref("enum", dex.fieldRef(uint32_t(v.bits)));
  case EncodedValue::Method: return ref("method", dex.methodRef(uint32_t(v.bits)));
  case EncodedValue::MethodType: return ref("method_type", dex.protoSignature(uint32_t(v.bits)));
  case EncodedValue::MethodHandle: return ref("method_handle", dex.methodHandleText(uint32_t(v.bits)));
  case EncodedValue::Array: {
    SmallVector<Attribute> elems;
    for (const EncodedValue &e : v.elements)
      elems.push_back(encodedValueAttr(b, dex, e));
    return b.getArrayAttr(elems);
  }
  case EncodedValue::Annotation: return ref("annotation", dex.type(v.typeIdx).str());
  case EncodedValue::Null: return b.getUnitAttr();
  case EncodedValue::Boolean: return b.getBoolAttr(v.bits != 0);
  }
  return b.getUnitAttr();
}

/// Builds the blocks and ops of one method body.
class BodyBuilder {
public:
  BodyBuilder(MethodOp method, const DexFile &dex, const CodeItem &code, StringAttr locName)
      : method(method), dex(dex), code(code), b(method.getContext()), locName(locName) {}

  LogicalResult run(std::string &error);

private:
  bool fail(std::string msg) {
    err = std::move(msg);
    return false;
  }
  bool decodeAll();
  bool collectLeaders();
  bool emit(const Instruction &insn);
  Block *blockAt(uint32_t pc) {
    auto it = blocks.find(pc);
    return it == blocks.end() ? nullptr : it->second;
  }
  /// Target of a branch at `insn` with offset `off`, or nullptr (error set).
  Block *target(const Instruction &insn, int64_t off) {
    int64_t t = int64_t(insn.pc) + off;
    Block *bl = t >= 0 && t < int64_t(code.insns.size()) ? blockAt(uint32_t(t)) : nullptr;
    if (!bl)
      fail(llvm::formatv("branch at {0:x4} to {1:x4} does not hit an instruction", insn.pc, t));
    return bl;
  }
  bool payloadAt(const Instruction &insn, uint16_t sig, const Instruction *&out) {
    int64_t p = int64_t(insn.pc) + int32_t(insn.b);
    auto it = index.find(p);
    if (p < 0 || it == index.end() || insns[it->second].payload != sig)
      return fail(llvm::formatv("payload of {0:x4} at {1:x4} is missing", insn.pc, p));
    out = &insns[it->second];
    return true;
  }
  uint32_t u(uint32_t pc) const { return code.insns[pc]; }
  uint32_t u32(uint32_t pc) const { return u(pc) | (u(pc + 1) << 16); }

  MethodOp method;
  const DexFile &dex;
  const CodeItem &code;
  OpBuilder b;
  StringAttr locName;
  std::string err;
  std::vector<Instruction> insns;
  std::map<int64_t, size_t> index; ///< pc -> position in insns
  std::set<uint32_t> leaders;
  std::map<uint32_t, Block *> blocks;
};

bool BodyBuilder::decodeAll() {
  for (uint32_t pc = 0; pc < code.insns.size();) {
    Instruction insn;
    if (!decodeInstruction(code.insns, pc, insn))
      return fail(llvm::formatv("cannot decode the instruction at {0:x4} (opcode {1:x2})", pc,
                                code.insns[pc] & 0xff));
    index[pc] = insns.size();
    insns.push_back(insn);
    pc += insn.width;
  }
  return true;
}

bool BodyBuilder::collectLeaders() {
  auto addTarget = [&](const Instruction &insn, int64_t off) {
    int64_t t = int64_t(insn.pc) + off;
    auto it = index.find(t);
    if (t < 0 || it == index.end() || insns[it->second].payload)
      return fail(llvm::formatv("branch at {0:x4} to {1:x4} does not hit an instruction",
                                insn.pc, t));
    leaders.insert(uint32_t(t));
    return true;
  };
  auto addPc = [&](uint32_t pc, const char *what) {
    if (pc == code.insns.size())
      return true;
    auto it = index.find(pc);
    if (it == index.end() || insns[it->second].payload)
      return fail(llvm::formatv("{0} {1:x4} is not an instruction", what, pc));
    leaders.insert(pc);
    return true;
  };
  bool needLeader = true;
  for (const Instruction &insn : insns) {
    if (insn.payload)
      continue;
    if (needLeader)
      leaders.insert(insn.pc);
    needLeader = false;
    uint16_t fl = insn.info->flags;
    if (fl & (Goto | If)) {
      if (!addTarget(insn, insn.branchOffset()))
        return false;
    } else if (fl & Switch) {
      const Instruction *p;
      if (!payloadAt(insn, insn.opcode == 0x2b ? kPackedSwitchSignature : kSparseSwitchSignature,
                     p))
        return false;
      uint32_t n = u(p->pc + 1);
      uint32_t base = p->pc + (insn.opcode == 0x2b ? 4 : 2 + 2 * n);
      for (uint32_t i = 0; i < n; ++i)
        if (!addTarget(insn, int32_t(u32(base + 2 * i))))
          return false;
    }
    if (fl & (Goto | If | Switch | Return) || insn.opcode == 0x27)
      needLeader = true;
  }
  for (const TryItem &t : code.tries) {
    if (!addPc(t.start, "try start") || !addPc(t.start + t.count, "try end"))
      return false;
    for (auto [type, addr] : t.handler.handlers)
      if (!addPc(addr, "handler"))
        return false;
    if (t.handler.catchAll && !addPc(*t.handler.catchAll, "handler"))
      return false;
  }
  return true;
}

bool BodyBuilder::emit(const Instruction &insn) {
  const OpcodeInfo &info = *insn.info;
  OperationState st(FileLineColLoc::get(locName, insn.pc, 1),
                    (Twine("dex.") + info.opName).str());
  auto reg = [&](StringRef name, uint32_t v) { st.addAttribute(name, b.getI32IntegerAttr(int32_t(v))); };
  auto i32 = [&](StringRef name, int64_t v) { st.addAttribute(name, b.getI32IntegerAttr(int32_t(v))); };

  if (insn.opcode == 0x26) { // fill-array-data
    const Instruction *p;
    if (!payloadAt(insn, kArrayDataSignature, p))
      return false;
    uint32_t width = u(p->pc + 1), count = u32(p->pc + 2);
    if (width != 1 && width != 2 && width != 4 && width != 8)
      return fail(llvm::formatv("array data at {0:x4} has element width {1}", p->pc, width));
    SmallVector<int64_t> data;
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&code.insns[p->pc + 4]);
    for (uint32_t i = 0; i < count; ++i) {
      uint64_t v = 0;
      for (uint32_t k = 0; k < width; ++k)
        v |= uint64_t(bytes[i * width + k]) << (8 * k);
      unsigned sh = 64 - 8 * width;
      data.push_back(int64_t(v << sh) >> sh);
    }
    reg("a", insn.a);
    i32("width", width);
    st.addAttribute("data", b.getDenseI64ArrayAttr(data));
  } else if (insn.opcode == 0x2b || insn.opcode == 0x2c) {
    const Instruction *p;
    bool packed = insn.opcode == 0x2b;
    if (!payloadAt(insn, packed ? kPackedSwitchSignature : kSparseSwitchSignature, p))
      return false;
    uint32_t n = u(p->pc + 1);
    Block *next = blockAt(insn.pc + insn.width);
    if (!next)
      return fail(llvm::formatv("switch at {0:x4} falls off the code", insn.pc));
    st.addSuccessors(next);
    reg("a", insn.a);
    if (packed) {
      i32("first_key", int32_t(u32(p->pc + 2)));
      for (uint32_t i = 0; i < n; ++i)
        st.addSuccessors(target(insn, int32_t(u32(p->pc + 4 + 2 * i))));
    } else {
      SmallVector<int32_t> keys;
      for (uint32_t i = 0; i < n; ++i) {
        keys.push_back(int32_t(u32(p->pc + 2 + 2 * i)));
        st.addSuccessors(target(insn, int32_t(u32(p->pc + 2 + 2 * n + 2 * i))));
      }
      st.addAttribute("keys", b.getDenseI32ArrayAttr(keys));
    }
  } else {
    switch (info.format) {
    case Format::F10x:
      break;
    case Format::F11x: case Format::F21c: case Format::F31c:
      reg("a", insn.a);
      break;
    case Format::F12x: case Format::F22x: case Format::F32x: case Format::F22c:
      reg("a", insn.a);
      reg("b", insn.b);
      break;
    case Format::F23x:
      reg("a", insn.a);
      reg("b", insn.b);
      reg("c", insn.c);
      break;
    case Format::F11n: case Format::F21s: case Format::F21h: case Format::F31i:
    case Format::F51l:
      reg("a", insn.a);
      st.addAttribute("lit", b.getI64IntegerAttr(insn.literal()));
      break;
    case Format::F22b: case Format::F22s:
      reg("a", insn.a);
      reg("b", insn.b);
      st.addAttribute("lit", b.getI64IntegerAttr(insn.literal()));
      break;
    case Format::F35c: case Format::F45cc: {
      SmallVector<int32_t> regs;
      for (uint32_t i = 0; i < insn.a; ++i)
        regs.push_back(int32_t(insn.args[i]));
      st.addAttribute("regs", b.getDenseI32ArrayAttr(regs));
      break;
    }
    case Format::F3rc: case Format::F4rcc:
      reg("first", insn.c);
      i32("count", insn.a);
      break;
    case Format::F10t: case Format::F20t: case Format::F30t:
      st.addSuccessors(target(insn, insn.branchOffset()));
      break;
    case Format::F21t:
      reg("a", insn.a);
      break;
    case Format::F22t:
      reg("a", insn.a);
      reg("b", insn.b);
      break;
    case Format::F31t:
      break;
    }
    if (info.flags & If) {
      Block *next = blockAt(insn.pc + insn.width);
      if (!next)
        return fail(llvm::formatv("branch at {0:x4} falls off the code", insn.pc));
      st.addSuccessors(target(insn, insn.branchOffset()));
      st.addSuccessors(next);
    }
    uint32_t idx = insn.index();
    auto checked = [&](uint32_t size, const char *what) {
      if (idx < size)
        return true;
      return fail(llvm::formatv("{0} index {1} out of range at {2:x4}", what, idx, insn.pc));
    };
    const Header &h = dex.header();
    switch (info.index) {
    case IndexKind::None:
      break;
    case IndexKind::String:
      if (!checked(h.stringIdsSize, "string"))
        return false;
      st.addAttribute("ref", b.getStringAttr(mutf8ToUtf8(dex.string(idx))));
      break;
    case IndexKind::Type:
      if (!checked(h.typeIdsSize, "type"))
        return false;
      st.addAttribute("ref", b.getStringAttr(dex.type(idx)));
      break;
    case IndexKind::Field:
      if (!checked(h.fieldIdsSize, "field"))
        return false;
      st.addAttribute("ref", b.getStringAttr(dex.fieldRef(idx)));
      break;
    case IndexKind::Method:
      if (!checked(h.methodIdsSize, "method"))
        return false;
      st.addAttribute("ref", b.getStringAttr(dex.methodRef(idx)));
      break;
    case IndexKind::Proto:
      if (!checked(h.protoIdsSize, "proto"))
        return false;
      st.addAttribute("ref", b.getStringAttr(dex.protoSignature(idx)));
      break;
    case IndexKind::MethodProto:
      if (!checked(h.methodIdsSize, "method"))
        return false;
      if (insn.h >= h.protoIdsSize)
        return fail(llvm::formatv("proto index {0} out of range at {1:x4}", insn.h, insn.pc));
      st.addAttribute("ref", b.getStringAttr(dex.methodRef(idx)));
      st.addAttribute("proto", b.getStringAttr(dex.protoSignature(insn.h)));
      break;
    case IndexKind::CallSite: {
      i32("index", idx);
      // The call site, resolved: bootstrap method, name, method type and
      // the extra bootstrap arguments.
      auto site = dex.callSite(idx);
      if (!site) {
        fail(llvm::toString(site.takeError()));
        return false;
      }
      const std::vector<EncodedValue> &cs = *site;
      st.addAttribute("bootstrap", b.getStringAttr(dex.methodHandleText(uint32_t(cs[0].bits))));
      st.addAttribute("site_name", b.getStringAttr(mutf8ToUtf8(dex.string(uint32_t(cs[1].bits)))));
      st.addAttribute("site_proto", b.getStringAttr(dex.protoSignature(uint32_t(cs[2].bits))));
      SmallVector<Attribute> extra;
      for (size_t k = 3; k < cs.size(); ++k)
        extra.push_back(encodedValueAttr(b, dex, cs[k]));
      st.addAttribute("site_args", b.getArrayAttr(extra));
      break;
    }
    case IndexKind::MethodHandle:
      if (!checked(dex.methodHandleCount(), "method handle"))
        return false;
      i32("index", idx);
      st.addAttribute("handle", b.getStringAttr(dex.methodHandleText(idx)));
      break;
    }
  }
  if (!err.empty())
    return false;
  b.create(st);
  return true;
}

LogicalResult BodyBuilder::run(std::string &error) {
  if (!decodeAll() || !collectLeaders()) {
    error = err;
    return failure();
  }
  Region &body = method.getBody();
  for (uint32_t pc : leaders)
    if (pc < code.insns.size())
      blocks[pc] = new Block(), body.push_back(blocks[pc]);
  Block *cur = nullptr;
  for (const Instruction &insn : insns) {
    if (insn.payload)
      continue;
    if (Block *bl = blockAt(insn.pc)) {
      if (cur && (cur->empty() || !cur->back().hasTrait<OpTrait::IsTerminator>())) {
        b.setInsertionPointToEnd(cur);
        NextOp::create(b, FileLineColLoc::get(locName, insn.pc, 1), bl);
      }
      cur = bl;
      b.setInsertionPointToEnd(cur);
    }
    if (!emit(insn)) {
      error = err;
      return failure();
    }
  }
  if (cur && (cur->empty() || !cur->back().hasTrait<OpTrait::IsTerminator>())) {
    // Alignment padding before trailing payloads: a dead block of nops.
    if (llvm::all_of(*cur, [](Operation &op) { return isa<NopOp>(op); }) && cur->hasNoPredecessors() &&
        cur != &body.front()) {
      cur->erase();
      return success();
    }
    error = "execution falls off the end of the code";
    return failure();
  }
  // A branch back to pc 0: MLIR's entry block may not have predecessors.
  if (!body.empty() && !body.front().hasNoPredecessors()) {
    Block *entry = new Block();
    Block *first = &body.front();
    body.push_front(entry);
    b.setInsertionPointToEnd(entry);
    NextOp::create(b, FileLineColLoc::get(locName, 0, 1), first);
  }
  return success();
}

} // namespace

LogicalResult kraftwerk::dex::importMethodBody(MethodOp method, const DexFile &dex,
                                               uint32_t methodIdx, uint32_t codeOff,
                                               std::string &error) {
  auto code = dex.codeItem(codeOff);
  if (!code) {
    error = llvm::toString(code.takeError());
    return failure();
  }
  Builder b(method.getContext());
  method->setAttr("registers", b.getI32IntegerAttr(code->registers));
  method->setAttr("ins", b.getI32IntegerAttr(code->ins));
  method->setAttr("outs", b.getI32IntegerAttr(code->outs));
  if (!code->tries.empty()) {
    SmallVector<Attribute> tries;
    for (const TryItem &t : code->tries) {
      SmallVector<Attribute> handlers;
      for (auto [type, addr] : t.handler.handlers)
        handlers.push_back(b.getArrayAttr(
            {b.getStringAttr(dex.type(type)), b.getI32IntegerAttr(int32_t(addr))}));
      SmallVector<NamedAttribute> d = {
          b.getNamedAttr("start", b.getI32IntegerAttr(int32_t(t.start))),
          b.getNamedAttr("end", b.getI32IntegerAttr(int32_t(t.start + t.count))),
          b.getNamedAttr("handlers", b.getArrayAttr(handlers))};
      if (t.handler.catchAll)
        d.push_back(b.getNamedAttr("catch_all", b.getI32IntegerAttr(int32_t(*t.handler.catchAll))));
      tries.push_back(b.getDictionaryAttr(d));
    }
    method->setAttr("tries", b.getArrayAttr(tries));
  }
  // Local variables from the debug info: [reg, start, end, name, descriptor]
  // (parameters start at 0). The lifter names SSA values after them.
  {
    SmallVector<Attribute> locals;
    dex.decodeLocals(*code, method.getAccess() & AccStatic, methodIdx, [&](const LocalEntry &e) {
      if (!e.name)
        return;
      locals.push_back(b.getArrayAttr({b.getI32IntegerAttr(e.reg), b.getI32IntegerAttr(int32_t(e.start)),
                                       b.getI32IntegerAttr(int32_t(e.end)), b.getStringAttr(mutf8ToUtf8(e.name)),
                                       b.getStringAttr(e.descriptor ? e.descriptor : "")}));
    });
    if (!locals.empty())
      method->setAttr("dex.locals", b.getArrayAttr(locals));
  }
  StringAttr locName = b.getStringAttr(dex.methodRef(methodIdx));
  BodyBuilder bb(method, dex, *code, locName);
  if (failed(bb.run(error))) {
    method.getBody().getBlocks().clear();
    return failure();
  }
  return success();
}

LogicalResult kraftwerk::dex::importDexFile(ModuleOp module, const DexFile &dex,
                                            const ImportOptions &opts) {
  MLIRContext *ctx = module.getContext();
  ctx->getOrLoadDialect<DexDialect>();
  OpBuilder b(ctx);
  b.setInsertionPointToEnd(module.getBody());
  for (const ClassDef &cd : dex.classDefs()) {
    StringRef desc = dex.type(cd.classIdx);
    if (opts.classFilter && !opts.classFilter(desc))
      continue;
    Location loc = FileLineColLoc::get(b.getStringAttr(desc), 0, 0);
    auto cls = ClassOp::create(b, loc, b.getStringAttr(desc), b.getI32IntegerAttr(int32_t(cd.access)),
                               cd.superclassIdx != kNoIndex ? b.getStringAttr(dex.type(cd.superclassIdx))
                                                            : StringAttr(),
                               ArrayAttr(),
                               cd.sourceFileIdx != kNoIndex
                                   ? b.getStringAttr(mutf8ToUtf8(dex.string(cd.sourceFileIdx)))
                                   : StringAttr());
    std::vector<uint32_t> ifaces = dex.interfaces(cd);
    if (!ifaces.empty()) {
      SmallVector<Attribute> names;
      for (uint32_t t : ifaces)
        names.push_back(b.getStringAttr(dex.type(t)));
      cls.setInterfacesAttr(b.getArrayAttr(names));
    }
    Block *body = new Block();
    cls.getBody().push_back(body);
    OpBuilder cb = OpBuilder::atBlockEnd(body);

    std::vector<EncodedValue> values;
    if (auto v = dex.staticValues(cd))
      values = std::move(*v);
    else
      llvm::consumeError(v.takeError());
    auto addFields = [&](const std::vector<EncodedField> &fs, bool isStatic) {
      for (size_t i = 0; i < fs.size(); ++i) {
        if (fs[i].fieldIdx >= dex.fieldIds().size())
          continue;
        const FieldId &f = dex.fieldIds()[fs[i].fieldIdx];
        Attribute value;
        if (isStatic && i < values.size())
          value = encodedValueAttr(cb, dex, values[i]);
        FieldOp::create(cb, loc, cb.getStringAttr(mutf8ToUtf8(dex.string(f.nameIdx))),
                        cb.getStringAttr(dex.type(f.typeIdx)),
                        cb.getI32IntegerAttr(int32_t(fs[i].access)),
                        isStatic ? cb.getUnitAttr() : UnitAttr(), value);
      }
    };
    addFields(cd.staticFields, true);
    addFields(cd.instanceFields, false);

    auto addMethods = [&](const std::vector<EncodedMethod> &ms, bool direct) {
      for (const EncodedMethod &m : ms) {
        if (m.methodIdx >= dex.methodIds().size())
          continue;
        const MethodId &id = dex.methodIds()[m.methodIdx];
        std::string name = mutf8ToUtf8(dex.string(id.nameIdx));
        std::string proto = dex.protoSignature(id.protoIdx);
        if (opts.methodFilter && !opts.methodFilter(name, proto))
          continue;
        auto mop = MethodOp::create(cb, FileLineColLoc::get(cb.getStringAttr(dex.methodRef(m.methodIdx)), 0, 0),
                                    cb.getStringAttr(name), cb.getStringAttr(proto),
                                    cb.getI32IntegerAttr(int32_t(m.access)),
                                    direct ? cb.getUnitAttr() : UnitAttr(), IntegerAttr(),
                                    IntegerAttr(), IntegerAttr(), ArrayAttr());
        if (!m.codeOff)
          continue;
        std::string error;
        if (failed(importMethodBody(mop, dex, m.methodIdx, m.codeOff, error)))
          mop->setAttr("dex.error", cb.getStringAttr(error));
      }
    };
    addMethods(cd.directMethods, true);
    addMethods(cd.virtualMethods, false);
  }
  return success();
}
