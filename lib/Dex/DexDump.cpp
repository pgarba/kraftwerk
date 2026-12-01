//===- DexDump.cpp - dexdump-compatible listing ---------------------------===//
//
// Mirrors art/dexdump/dexdump.cc for the plain-text `-d` output. Formatting
// goes through snprintf so that %g and friends match byte for byte.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Dex/DexDump.h"
#include "kraftwerk/Dex/Instruction.h"

#include <cinttypes>
#include <cstdarg>
#include <cstring>

using namespace kraftwerk::dex;

namespace {

std::string fmt(const char *f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char *f, ...) {
  va_list ap, ap2;
  va_start(ap, f);
  va_copy(ap2, ap);
  int n = vsnprintf(nullptr, 0, f, ap);
  va_end(ap);
  std::string s(size_t(n > 0 ? n : 0), '\0');
  vsnprintf(s.data(), s.size() + 1, f, ap2);
  va_end(ap2);
  return s;
}

const char *orNull(const char *s) { return s ? s : "(null)"; }

enum AccessFor { ForClass, ForMethod, ForField };

std::string accessString(uint32_t flags, AccessFor what) {
  static const char *const kStrings[3][18] = {
      {"PUBLIC", "PRIVATE", "PROTECTED", "STATIC", "FINAL", "?", "?", "?", "?",
       "INTERFACE", "ABSTRACT", "?", "SYNTHETIC", "ANNOTATION", "ENUM", "?", "VERIFIED",
       "OPTIMIZED"},
      {"PUBLIC", "PRIVATE", "PROTECTED", "STATIC", "FINAL", "SYNCHRONIZED", "BRIDGE",
       "VARARGS", "NATIVE", "?", "ABSTRACT", "STRICT", "SYNTHETIC", "?", "?", "MIRANDA",
       "CONSTRUCTOR", "DECLARED_SYNCHRONIZED"},
      {"PUBLIC", "PRIVATE", "PROTECTED", "STATIC", "FINAL", "?", "VOLATILE", "TRANSIENT",
       "?", "?", "?", "?", "SYNTHETIC", "?", "ENUM", "?", "?", "?"},
  };
  std::string out;
  for (unsigned i = 0; i < 18; ++i)
    if (flags & (1u << i)) {
      if (!out.empty())
        out += ' ';
      out += kStrings[what][i];
    }
  return out;
}

/// "Ljava/lang/String;" -> "java.lang.String", "[I" -> "int[]".
std::string descriptorToDot(const char *str) {
  static const char *const kPrim[] = {"boolean", "byte", "char", "short", "int",
                                      "long", "float", "double", "void"};
  std::string s = str ? str : "";
  size_t depth = 0;
  while (s.size() - depth > 1 && s[depth] == '[')
    ++depth;
  std::string body = s.substr(depth);
  if (body.size() == 1) {
    const char *p = "UNKNOWN";
    switch (body[0]) {
    case 'Z': p = kPrim[0]; break;
    case 'B': p = kPrim[1]; break;
    case 'C': p = kPrim[2]; break;
    case 'S': p = kPrim[3]; break;
    case 'I': p = kPrim[4]; break;
    case 'J': p = kPrim[5]; break;
    case 'F': p = kPrim[6]; break;
    case 'D': p = kPrim[7]; break;
    case 'V': p = kPrim[8]; break;
    }
    body = p;
  } else if (body.size() >= 2 && body.front() == 'L' && body.back() == ';') {
    body = body.substr(1, body.size() - 2);
  }
  for (char &c : body)
    if (c == '/')
      c = '.';
  for (size_t i = 0; i < depth; ++i)
    body += "[]";
  return body;
}

bool needsEscape(llvm::StringRef s) {
  for (unsigned char c : s)
    if (c < 0x20 || c == 0x7f || c == '"' || c == '\\')
      return true;
  return false;
}

std::string quoted(const char *s) {
  if (!s)
    return "\"(null)\"";
  llvm::StringRef str(s);
  return "\"" + (needsEscape(str) ? dexdumpEscape(str) : str.str()) + "\"";
}

class Dumper {
public:
  Dumper(llvm::raw_ostream &os, const DexFile &dex) : os(os), dex(dex) {}

  void dumpClass(uint32_t idx);
  void dumpMethodHandle(uint32_t idx);
  void dumpCallSite(uint32_t idx);

private:
  void dumpField(const EncodedField &f, uint32_t i, const EncodedValue *value);
  void dumpMethod(const EncodedMethod &m, uint32_t i);
  void dumpCode(const EncodedMethod &m, const CodeItem &code);
  void dumpBytecodes(uint32_t methodIdx, const CodeItem &code);
  void dumpInstruction(const CodeItem &code, const Instruction &insn);
  std::string indexString(const Instruction &insn);
  std::string encodedValue(const EncodedValue &v);

  std::string methodText(uint32_t idx) {
    const MethodId &m = dex.methodIds()[idx];
    return fmt("%s.%s:%s", orNull(dex.typeDescriptor(m.classIdx)), orNull(dex.stringData(m.nameIdx)),
               dex.protoSignature(m.protoIdx).c_str());
  }
  std::string fieldText(uint32_t idx) {
    const FieldId &f = dex.fieldIds()[idx];
    return fmt("%s.%s:%s", orNull(dex.typeDescriptor(f.classIdx)), orNull(dex.stringData(f.nameIdx)),
               orNull(dex.typeDescriptor(f.typeIdx)));
  }

  llvm::raw_ostream &os;
  const DexFile &dex;
};

std::string Dumper::encodedValue(const EncodedValue &v) {
  switch (v.kind) {
  case EncodedValue::Byte: return fmt("%" PRId8, int8_t(v.bits));
  case EncodedValue::Short: return fmt("%" PRId16, int16_t(v.bits));
  case EncodedValue::Char: return fmt("%" PRIu16, uint16_t(v.bits));
  case EncodedValue::Int: return fmt("%" PRId32, int32_t(v.bits));
  case EncodedValue::Long: return fmt("%" PRId64, int64_t(v.bits));
  case EncodedValue::Float: {
    uint32_t b = uint32_t(v.bits);
    float f;
    std::memcpy(&f, &b, 4);
    return fmt("%g", f);
  }
  case EncodedValue::Double: {
    double d;
    std::memcpy(&d, &v.bits, 8);
    return fmt("%g", d);
  }
  case EncodedValue::String:
    return quoted(dex.stringData(uint32_t(v.bits)));
  case EncodedValue::Type:
    return orNull(dex.typeDescriptor(uint32_t(v.bits)));
  case EncodedValue::Field: case EncodedValue::Enum:
    if (v.bits < dex.fieldIds().size())
      return fieldText(uint32_t(v.bits));
    return "<field?>";
  case EncodedValue::Method:
    if (v.bits < dex.methodIds().size())
      return methodText(uint32_t(v.bits));
    return "<method?>";
  case EncodedValue::MethodType:
    return dex.protoSignature(uint32_t(v.bits));
  case EncodedValue::MethodHandle:
    return fmt("method_handle@%u", uint32_t(v.bits));
  case EncodedValue::Array: {
    std::string s = "{";
    for (const EncodedValue &e : v.elements)
      s += " " + encodedValue(e);
    return s + " }";
  }
  case EncodedValue::Annotation: {
    std::string s = orNull(dex.typeDescriptor(v.typeIdx));
    for (size_t i = 0; i < v.elements.size(); ++i)
      s += fmt(" %s=", orNull(dex.stringData(v.names[i]))) + encodedValue(v.elements[i]);
    return s;
  }
  case EncodedValue::Null: return "null";
  case EncodedValue::Boolean: return v.bits ? "true" : "false";
  }
  return "";
}

void Dumper::dumpClass(uint32_t idx) {
  const ClassDef &cd = dex.classDefs()[idx];
  const char *desc = orNull(dex.typeDescriptor(cd.classIdx));
  os << fmt("Class #%d            -\n", idx);
  os << fmt("  Class descriptor  : '%s'\n", desc);
  os << fmt("  Access flags      : 0x%04x (%s)\n", cd.access,
            accessString(cd.access, ForClass).c_str());
  if (const char *super = dex.typeDescriptor(cd.superclassIdx))
    os << fmt("  Superclass        : '%s'\n", super);
  os << "  Interfaces        -\n";
  std::vector<uint32_t> ifaces = dex.interfaces(cd);
  for (size_t i = 0; i < ifaces.size(); ++i)
    os << fmt("    #%d              : '%s'\n", int(i), orNull(dex.typeDescriptor(ifaces[i])));

  std::vector<EncodedValue> values;
  if (auto v = dex.staticValues(cd))
    values = std::move(*v);
  else
    llvm::consumeError(v.takeError());
  os << "  Static fields     -\n";
  for (size_t i = 0; i < cd.staticFields.size(); ++i)
    dumpField(cd.staticFields[i], uint32_t(i), i < values.size() ? &values[i] : nullptr);
  os << "  Instance fields   -\n";
  for (size_t i = 0; i < cd.instanceFields.size(); ++i)
    dumpField(cd.instanceFields[i], uint32_t(i), nullptr);
  os << "  Direct methods    -\n";
  for (size_t i = 0; i < cd.directMethods.size(); ++i)
    dumpMethod(cd.directMethods[i], uint32_t(i));
  os << "  Virtual methods   -\n";
  for (size_t i = 0; i < cd.virtualMethods.size(); ++i)
    dumpMethod(cd.virtualMethods[i], uint32_t(i));

  const char *file = dex.stringData(cd.sourceFileIdx);
  os << fmt("  source_file_idx   : %d (%s)\n\n", int32_t(cd.sourceFileIdx),
            cd.sourceFileIdx == kNoIndex ? "unknown" : orNull(file));
}

void Dumper::dumpMethodHandle(uint32_t idx) {
  auto mh = dex.methodHandle(idx);
  std::string type = "??", cls = "??", member = "??", memberType = "??";
  if (mh) {
    static const char *const kTypes[] = {"put-static", "get-static", "put-instance", "get-instance",
                                         "invoke-static", "invoke-instance", "invoke-constructor",
                                         "invoke-direct", "invoke-interface"};
    if (mh->kind < 9) {
      type = kTypes[mh->kind];
      bool invoke = mh->kind >= 4;
      bool instance = mh->kind == 2 || mh->kind == 3 || mh->kind == 5 || mh->kind == 7 || mh->kind == 8;
      if (invoke && mh->ref < dex.methodIds().size()) {
        const MethodId &m = dex.methodIds()[mh->ref];
        cls = orNull(dex.typeDescriptor(m.classIdx));
        member = orNull(dex.stringData(m.nameIdx));
        memberType = dex.protoSignature(m.protoIdx);
      } else if (!invoke && mh->ref < dex.fieldIds().size()) {
        const FieldId &f = dex.fieldIds()[mh->ref];
        cls = orNull(dex.typeDescriptor(f.classIdx));
        member = orNull(dex.stringData(f.nameIdx));
        memberType = orNull(dex.typeDescriptor(f.typeIdx));
      }
      if (instance)
        memberType = "(" + cls + (memberType.empty() ? "" : memberType.substr(1));
    }
  }
  os << fmt("Method handle #%u:\n", idx);
  os << fmt("  type        : %s\n", type.c_str());
  os << fmt("  target      : %s %s\n", cls.c_str(), member.c_str());
  os << fmt("  target_type : %s\n", memberType.c_str());
}

void Dumper::dumpCallSite(uint32_t idx) {
  os << fmt("Call site #%u: // offset %u\n", idx, dex.callSiteOffset(idx));
  auto cs = dex.callSite(idx);
  if (!cs) {
    llvm::consumeError(cs.takeError());
    return;
  }
  for (size_t i = 0; i < cs->size(); ++i) {
    const EncodedValue &v = (*cs)[i];
    std::string type, value;
    switch (v.kind) {
    case EncodedValue::Byte: type = "byte"; value = fmt("%" PRId8, int8_t(v.bits)); break;
    case EncodedValue::Short: type = "short"; value = fmt("%" PRId16, int16_t(v.bits)); break;
    case EncodedValue::Char: type = "char"; value = fmt("%" PRIu16, uint16_t(v.bits)); break;
    case EncodedValue::Int: type = "int"; value = fmt("%" PRId32, int32_t(v.bits)); break;
    case EncodedValue::Long: type = "long"; value = fmt("%" PRId64, int64_t(v.bits)); break;
    case EncodedValue::Float: {
      uint32_t b32 = uint32_t(v.bits);
      float f;
      std::memcpy(&f, &b32, 4);
      type = "float";
      value = fmt("%g", f);
      break;
    }
    case EncodedValue::Double: {
      double d;
      std::memcpy(&d, &v.bits, 8);
      type = "double";
      value = fmt("%g", d);
      break;
    }
    case EncodedValue::MethodType: type = "MethodType"; value = dex.protoSignature(uint32_t(v.bits)); break;
    case EncodedValue::MethodHandle: type = "MethodHandle"; value = std::to_string(v.bits); break;
    case EncodedValue::String: type = "String"; value = orNull(dex.stringData(uint32_t(v.bits))); break;
    case EncodedValue::Type: type = "Class"; value = orNull(dex.typeDescriptor(uint32_t(v.bits))); break;
    case EncodedValue::Null: type = "Null"; value = "null"; break;
    case EncodedValue::Boolean: type = "boolean"; value = v.bits ? "true" : "false"; break;
    default: type = "Unknown"; value = "?"; break;
    }
    os << fmt("  link_argument[%zu] : %s (%s)\n", i, value.c_str(), type.c_str());
  }
}

void Dumper::dumpField(const EncodedField &f, uint32_t i, const EncodedValue *value) {
  if (f.fieldIdx >= dex.fieldIds().size())
    return;
  const FieldId &id = dex.fieldIds()[f.fieldIdx];
  os << fmt("    #%d              : (in %s)\n", i, orNull(dex.typeDescriptor(id.classIdx)));
  os << fmt("      name          : '%s'\n", orNull(dex.stringData(id.nameIdx)));
  os << fmt("      type          : '%s'\n", orNull(dex.typeDescriptor(id.typeIdx)));
  os << fmt("      access        : 0x%04x (%s)\n", f.access,
            accessString(f.access, ForField).c_str());
  if (value)
    os << "      value         : " << encodedValue(*value) << "\n";
}

void Dumper::dumpMethod(const EncodedMethod &m, uint32_t i) {
  if (m.methodIdx >= dex.methodIds().size())
    return;
  const MethodId &id = dex.methodIds()[m.methodIdx];
  os << fmt("    #%d              : (in %s)\n", i, orNull(dex.typeDescriptor(id.classIdx)));
  os << fmt("      name          : '%s'\n", orNull(dex.stringData(id.nameIdx)));
  os << fmt("      type          : '%s'\n", dex.protoSignature(id.protoIdx).c_str());
  os << fmt("      access        : 0x%04x (%s)\n", m.access,
            accessString(m.access, ForMethod).c_str());
  if (!m.codeOff) {
    os << "      code          : (none)\n";
  } else {
    os << "      code          -\n";
    auto code = dex.codeItem(m.codeOff);
    if (code)
      dumpCode(m, *code);
    else
      os << "      (bad code item: " << llvm::toString(code.takeError()) << ")\n";
  }
  os << "\n";
}

void Dumper::dumpCode(const EncodedMethod &m, const CodeItem &code) {
  os << fmt("      registers     : %d\n", code.registers);
  os << fmt("      ins           : %d\n", code.ins);
  os << fmt("      outs          : %d\n", code.outs);
  os << fmt("      insns size    : %d 16-bit code units\n", int(code.insns.size()));
  dumpBytecodes(m.methodIdx, code);

  if (code.tries.empty()) {
    os << "      catches       : (none)\n";
  } else {
    os << fmt("      catches       : %d\n", int(code.tries.size()));
    for (const TryItem &t : code.tries) {
      os << fmt("        0x%04x - 0x%04x\n", t.start, t.start + t.count);
      for (auto [type, addr] : t.handler.handlers)
        os << fmt("          %s -> 0x%04x\n", orNull(dex.typeDescriptor(type)), addr);
      if (t.handler.catchAll)
        os << fmt("          %s -> 0x%04x\n", "<any>", *t.handler.catchAll);
    }
  }
  os << "      positions     :\n";
  dex.decodePositions(code, [&](const PositionEntry &e) {
    os << fmt("        0x%04x line=%d\n", e.address, int32_t(e.line));
  });
  os << "      locals        :\n";
  dex.decodeLocals(code, m.access & AccStatic, m.methodIdx, [&](const LocalEntry &e) {
    os << fmt("        0x%04x - 0x%04x reg=%d %s %s", e.start, e.end, e.reg, orNull(e.name),
              orNull(e.descriptor));
    if (e.signature)
      os << " " << e.signature;
    os << "\n";
  });
}

void Dumper::dumpBytecodes(uint32_t methodIdx, const CodeItem &code) {
  const MethodId &id = dex.methodIds()[methodIdx];
  os << fmt("%06x:                                        |[%06x] %s.%s:%s\n", code.offset,
            code.offset, descriptorToDot(dex.typeDescriptor(id.classIdx)).c_str(),
            orNull(dex.stringData(id.nameIdx)), dex.protoSignature(id.protoIdx).c_str());
  for (uint32_t pc = 0; pc < code.insns.size();) {
    Instruction insn;
    if (!decodeInstruction(code.insns, pc, insn)) {
      // dexdump stops at an instruction it cannot size; an unused opcode
      // decodes with width 1 there. Mirror that for unused opcodes.
      if (getOpcodeInfo(code.insns[pc] & 0xff).valid())
        break;
      insn = Instruction();
      insn.pc = pc;
      insn.width = 1;
      insn.opcode = code.insns[pc] & 0xff;
      insn.info = &getOpcodeInfo(insn.opcode);
    }
    dumpInstruction(code, insn);
    pc += insn.width;
  }
}

std::string Dumper::indexString(const Instruction &insn) {
  uint32_t index = insn.index();
  unsigned width = insn.info->format == Format::F31c ? 8 : 4;
  switch (insn.info->index) {
  case IndexKind::None:
    return "<no-index>";
  case IndexKind::Type:
    if (index < dex.header().typeIdsSize)
      return fmt("%s // type@%0*x", orNull(dex.typeDescriptor(index)), width, index);
    return fmt("<type?> // type@%0*x", width, index);
  case IndexKind::String:
    if (index < dex.header().stringIdsSize)
      return fmt("%s // string@%0*x", quoted(dex.stringData(index)).c_str(), width, index);
    return fmt("<string?> // string@%0*x", width, index);
  case IndexKind::Method:
    if (index < dex.header().methodIdsSize)
      return fmt("%s // method@%0*x", methodText(index).c_str(), width, index);
    return fmt("<method?> // method@%0*x", width, index);
  case IndexKind::Field:
    if (index < dex.header().fieldIdsSize)
      return fmt("%s // field@%0*x", fieldText(index).c_str(), width, index);
    return fmt("<field?> // field@%0*x", width, index);
  case IndexKind::MethodProto: {
    std::string method = "<method?>", proto = "<proto?>";
    if (index < dex.header().methodIdsSize)
      method = methodText(index);
    if (insn.h < dex.header().protoIdsSize)
      proto = dex.protoSignature(insn.h);
    return fmt("%s, %s // method@%0*x, proto@%0*x", method.c_str(), proto.c_str(), width, index,
               width, insn.h);
  }
  case IndexKind::CallSite:
    return fmt("call_site@%0*x", width, index);
  case IndexKind::MethodHandle:
    return fmt("method_handle@%0*x", width, index);
  case IndexKind::Proto:
    if (index < dex.header().protoIdsSize)
      return fmt("%s // proto@%0*x", dex.protoSignature(index).c_str(), width, index);
    return fmt("<?> // proto@%0*x", width, index);
  }
  return "";
}

void Dumper::dumpInstruction(const CodeItem &code, const Instruction &insn) {
  uint32_t pc = insn.pc;
  std::string line = fmt("%06x:", code.offset + 0x10 + pc * 2);
  for (uint32_t i = 0; i < 8; ++i) {
    if (i < insn.width) {
      if (i == 7) {
        line += " ... ";
      } else {
        uint16_t u = code.insns[pc + i];
        line += fmt(" %02x%02x", u & 0xff, u >> 8);
      }
    } else {
      line += "     ";
    }
  }
  if (insn.opcode == 0) {
    if (insn.payload == kPackedSwitchSignature)
      line += fmt("|%04x: packed-switch-data (%d units)", pc, insn.width);
    else if (insn.payload == kSparseSwitchSignature)
      line += fmt("|%04x: sparse-switch-data (%d units)", pc, insn.width);
    else if (insn.payload == kArrayDataSignature)
      line += fmt("|%04x: array-data (%d units)", pc, insn.width);
    else
      line += fmt("|%04x: nop // spacer", pc);
    os << line << "\n";
    return;
  }
  if (!insn.info->valid()) {
    os << line << fmt("|%04x: (unused) ???", pc) << "\n";
    return;
  }
  line += fmt("|%04x: %s", pc, insn.info->name);
  std::string idx;
  if (insn.info->index != IndexKind::None)
    idx = indexString(insn);

  auto target = [&](int32_t off) {
    return fmt("%04x // %c%04x", uint32_t(int32_t(pc) + off), off < 0 ? '-' : '+',
               off < 0 ? uint32_t(-int64_t(off)) : uint32_t(off));
  };
  switch (insn.info->format) {
  case Format::F10x:
    break;
  case Format::F12x: case Format::F22x: case Format::F32x:
    line += fmt(" v%d, v%d", insn.a, insn.b);
    break;
  case Format::F11n:
    line += fmt(" v%d, #int %d // #%x", insn.a, int32_t(insn.b), uint8_t(insn.b));
    break;
  case Format::F11x:
    line += fmt(" v%d", insn.a);
    break;
  case Format::F10t: case Format::F20t:
    line += " " + target(int32_t(insn.a));
    break;
  case Format::F21t:
    line += fmt(" v%d, ", insn.a) + target(int32_t(insn.b));
    break;
  case Format::F21s:
    line += fmt(" v%d, #int %d // #%x", insn.a, int32_t(insn.b), uint16_t(insn.b));
    break;
  case Format::F21h:
    if (insn.opcode == 0x15)
      line += fmt(" v%d, #int %d // #%x", insn.a, int32_t(insn.b << 16), uint16_t(insn.b));
    else
      line += fmt(" v%d, #long %" PRId64 " // #%x", insn.a, int64_t(uint64_t(insn.b) << 48),
                  uint16_t(insn.b));
    break;
  case Format::F21c: case Format::F31c:
    line += fmt(" v%d, %s", insn.a, idx.c_str());
    break;
  case Format::F23x:
    line += fmt(" v%d, v%d, v%d", insn.a, insn.b, insn.c);
    break;
  case Format::F22b:
    line += fmt(" v%d, v%d, #int %d // #%02x", insn.a, insn.b, int32_t(insn.c), uint8_t(insn.c));
    break;
  case Format::F22t:
    line += fmt(" v%d, v%d, ", insn.a, insn.b) + target(int32_t(insn.c));
    break;
  case Format::F22s:
    line += fmt(" v%d, v%d, #int %d // #%04x", insn.a, insn.b, int32_t(insn.c), uint16_t(insn.c));
    break;
  case Format::F22c:
    line += fmt(" v%d, v%d, %s", insn.a, insn.b, idx.c_str());
    break;
  case Format::F30t:
    line += fmt(" #%08x", insn.a);
    break;
  case Format::F31i: {
    float f;
    std::memcpy(&f, &insn.b, 4);
    line += fmt(" v%d, #float %g // #%08x", insn.a, f, insn.b);
    break;
  }
  case Format::F31t:
    line += fmt(" v%d, %08x // +%08x", insn.a, pc + insn.b, insn.b);
    break;
  case Format::F35c: case Format::F45cc:
    line += " {";
    for (uint32_t i = 0; i < insn.a; ++i)
      line += fmt(i ? ", v%d" : "v%d", insn.args[i]);
    line += "}, " + idx;
    break;
  case Format::F3rc: case Format::F4rcc:
    line += " {";
    for (uint32_t i = 0; i < insn.a; ++i)
      line += fmt(i ? ", v%d" : "v%d", insn.c + i);
    line += "}, " + idx;
    break;
  case Format::F51l: {
    double d;
    std::memcpy(&d, &insn.wide, 8);
    line += fmt(" v%d, #double %g // #%016" PRIx64, insn.a, d, insn.wide);
    break;
  }
  }
  os << line << "\n";
}

} // namespace

std::string kraftwerk::dex::dexdumpEscape(llvm::StringRef s) {
  std::string out;
  for (unsigned char c : s) {
    switch (c) {
    case '\\': out += "\\\\"; break;
    case '"': out += "\\\""; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    case '\b': out += "\\b"; break;
    case '\f': out += "\\f"; break;
    default:
      if (c < 0x20 || c == 0x7f) {
        // dexdump appends the octal digits as integers: \001 -> \484849.
        out += '\\';
        for (char d : fmt("%03o", c))
          out += std::to_string(int(d));
      } else {
        out += char(c);
      }
    }
  }
  return out;
}

void kraftwerk::dex::dumpDexFile(llvm::raw_ostream &os, const DexFile &dex,
                                 llvm::StringRef fileName, size_t i, size_t n) {
  os << "Opened '" << fileName;
  if (n > 1)
    os << ":" << (i == 0 ? std::string("classes.dex") : fmt("classes%zu.dex", i + 1));
  os << "', DEX version '" << dex.header().version << "'\n";
  Dumper d(os, dex);
  for (uint32_t c = 0; c < dex.classDefs().size(); ++c)
    d.dumpClass(c);
  for (uint32_t i = 0; i < dex.methodHandleCount(); ++i)
    d.dumpMethodHandle(i);
  for (uint32_t i = 0; i < dex.callSiteCount(); ++i)
    d.dumpCallSite(i);
}
