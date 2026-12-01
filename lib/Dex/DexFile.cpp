//===- DexFile.cpp - DEX file reader --------------------------------------===//

#include "kraftwerk/Dex/DexFile.h"

#include "llvm/Support/FormatVariadic.h"

#include <cstring>

using namespace kraftwerk::dex;
using llvm::Error;
using llvm::Expected;

namespace {

Error fail(const llvm::Twine &msg) {
  return llvm::createStringError(llvm::inconvertibleErrorCode(), msg);
}

/// Bounds-checked little-endian reads over the file.
struct Reader {
  llvm::ArrayRef<uint8_t> d;
  bool ok = true;

  bool has(size_t pos, size_t n) const { return pos <= d.size() && n <= d.size() - pos; }
  uint8_t u8(size_t pos) {
    if (!has(pos, 1)) return ok = false, 0;
    return d[pos];
  }
  uint16_t u16(size_t pos) {
    if (!has(pos, 2)) return ok = false, 0;
    return uint16_t(d[pos] | (d[pos + 1] << 8));
  }
  uint32_t u32(size_t pos) {
    if (!has(pos, 4)) return ok = false, 0;
    return uint32_t(d[pos]) | (uint32_t(d[pos + 1]) << 8) | (uint32_t(d[pos + 2]) << 16) |
           (uint32_t(d[pos + 3]) << 24);
  }
  uint32_t uleb(size_t &pos) {
    uint32_t v = 0;
    for (unsigned i = 0; i < 5; ++i) {
      if (!has(pos, 1)) return ok = false, 0;
      uint8_t b = d[pos++];
      v |= uint32_t(b & 0x7f) << (7 * i);
      if (!(b & 0x80)) return v;
    }
    return v; // ART accepts 5-byte encodings and ignores excess bits
  }
  int32_t sleb(size_t &pos) {
    uint32_t v = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    for (unsigned i = 0; i < 5; ++i) {
      if (!has(pos, 1)) return ok = false, 0;
      b = d[pos++];
      v |= uint32_t(b & 0x7f) << shift;
      shift += 7;
      if (!(b & 0x80)) break;
    }
    if (shift < 32 && (b & 0x40))
      v |= ~0u << shift;
    return int32_t(v);
  }
  /// uleb128p1: the value minus one (kNoIndex for 0).
  uint32_t ulebp1(size_t &pos) { return uleb(pos) - 1; }
};

} // namespace

bool DexFile::hasDexMagic(llvm::ArrayRef<uint8_t> d) {
  return d.size() >= 8 && std::memcmp(d.data(), "dex\n", 4) == 0 && d[7] == 0;
}

Expected<std::unique_ptr<DexFile>> DexFile::create(std::vector<uint8_t> data,
                                                    std::string location) {
  std::unique_ptr<DexFile> f(new DexFile());
  f->data = std::move(data);
  f->loc = std::move(location);
  if (Error e = f->parse())
    return std::move(e);
  return std::move(f);
}

Error DexFile::parse() {
  if (!hasDexMagic(data) || data.size() < 0x70)
    return fail(loc + ": not a DEX file");
  Reader r{data};
  std::memcpy(hdr.version, data.data() + 4, 3);
  hdr.fileSize = r.u32(0x20);
  hdr.headerSize = r.u32(0x24);
  hdr.endianTag = r.u32(0x28);
  if (hdr.endianTag != 0x12345678)
    return fail(loc + ": unsupported endianness");
  hdr.mapOff = r.u32(0x34);
  hdr.stringIdsSize = r.u32(0x38);
  hdr.stringIdsOff = r.u32(0x3c);
  hdr.typeIdsSize = r.u32(0x40);
  hdr.typeIdsOff = r.u32(0x44);
  hdr.protoIdsSize = r.u32(0x48);
  hdr.protoIdsOff = r.u32(0x4c);
  hdr.fieldIdsSize = r.u32(0x50);
  hdr.fieldIdsOff = r.u32(0x54);
  hdr.methodIdsSize = r.u32(0x58);
  hdr.methodIdsOff = r.u32(0x5c);
  hdr.classDefsSize = r.u32(0x60);
  hdr.classDefsOff = r.u32(0x64);
  hdr.dataSize = r.u32(0x68);
  hdr.dataOff = r.u32(0x6c);

  auto table = [&](uint32_t off, uint32_t count, size_t itemSize, const char *what) -> Error {
    if (count && !r.has(off, size_t(count) * itemSize))
      return fail(llvm::formatv("{0}: {1} table out of bounds", loc, what));
    return Error::success();
  };
  if (Error e = table(hdr.stringIdsOff, hdr.stringIdsSize, 4, "string_ids")) return e;
  if (Error e = table(hdr.typeIdsOff, hdr.typeIdsSize, 4, "type_ids")) return e;
  if (Error e = table(hdr.protoIdsOff, hdr.protoIdsSize, 12, "proto_ids")) return e;
  if (Error e = table(hdr.fieldIdsOff, hdr.fieldIdsSize, 8, "field_ids")) return e;
  if (Error e = table(hdr.methodIdsOff, hdr.methodIdsSize, 8, "method_ids")) return e;
  if (Error e = table(hdr.classDefsOff, hdr.classDefsSize, 32, "class_defs")) return e;

  stringOffs.resize(hdr.stringIdsSize);
  for (uint32_t i = 0; i < hdr.stringIdsSize; ++i)
    stringOffs[i] = r.u32(hdr.stringIdsOff + 4 * size_t(i));
  typeIds.resize(hdr.typeIdsSize);
  for (uint32_t i = 0; i < hdr.typeIdsSize; ++i)
    typeIds[i] = r.u32(hdr.typeIdsOff + 4 * size_t(i));
  protos.resize(hdr.protoIdsSize);
  for (uint32_t i = 0; i < hdr.protoIdsSize; ++i) {
    size_t p = hdr.protoIdsOff + 12 * size_t(i);
    protos[i] = {r.u32(p), r.u32(p + 4), r.u32(p + 8)};
  }
  fields.resize(hdr.fieldIdsSize);
  for (uint32_t i = 0; i < hdr.fieldIdsSize; ++i) {
    size_t p = hdr.fieldIdsOff + 8 * size_t(i);
    fields[i] = {r.u16(p), r.u16(p + 2), r.u32(p + 4)};
  }
  methods.resize(hdr.methodIdsSize);
  for (uint32_t i = 0; i < hdr.methodIdsSize; ++i) {
    size_t p = hdr.methodIdsOff + 8 * size_t(i);
    methods[i] = {r.u16(p), r.u16(p + 2), r.u32(p + 4)};
  }

  // The map list locates the sections the header does not (call sites,
  // method handles). A missing or broken map only loses those.
  if (hdr.mapOff && r.has(hdr.mapOff, 4)) {
    uint32_t n = r.u32(hdr.mapOff);
    for (uint32_t i = 0; i < n && r.has(hdr.mapOff + 4 + 12 * size_t(i), 12); ++i) {
      size_t p = hdr.mapOff + 4 + 12 * size_t(i);
      uint16_t type = r.u16(p);
      uint32_t size = r.u32(p + 4), off = r.u32(p + 8);
      if (type == 0x0007 && r.has(off, size_t(size) * 4))
        callSiteIdsSize = size, callSiteIdsOff = off;
      else if (type == 0x0008 && r.has(off, size_t(size) * 8))
        methodHandlesSize = size, methodHandlesOff = off;
    }
  }

  classes.resize(hdr.classDefsSize);
  for (uint32_t i = 0; i < hdr.classDefsSize; ++i) {
    size_t p = hdr.classDefsOff + 32 * size_t(i);
    ClassDef &cd = classes[i];
    cd.classIdx = r.u32(p);
    cd.access = r.u32(p + 4);
    cd.superclassIdx = r.u32(p + 8);
    cd.interfacesOff = r.u32(p + 12);
    cd.sourceFileIdx = r.u32(p + 16);
    cd.annotationsOff = r.u32(p + 20);
    cd.classDataOff = r.u32(p + 24);
    cd.staticValuesOff = r.u32(p + 28);
    if (Error e = parseClassData(cd))
      return e;
  }
  if (!r.ok)
    return fail(loc + ": truncated header");
  return Error::success();
}

Error DexFile::parseClassData(ClassDef &cd) {
  if (!cd.classDataOff)
    return Error::success();
  Reader r{data};
  size_t pos = cd.classDataOff;
  uint32_t nStatic = r.uleb(pos), nInstance = r.uleb(pos), nDirect = r.uleb(pos),
           nVirtual = r.uleb(pos);
  // Each entry takes at least 2 (fields) or 3 (methods) bytes.
  if (!r.ok || uint64_t(nStatic + uint64_t(nInstance)) * 2 +
                       uint64_t(nDirect + uint64_t(nVirtual)) * 3 > data.size())
    return fail(llvm::formatv("{0}: class_data at {1:x} out of bounds", loc, cd.classDataOff));
  auto readFields = [&](uint32_t n, std::vector<EncodedField> &out) {
    uint32_t idx = 0;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      idx += r.uleb(pos);
      uint32_t access = r.uleb(pos);
      out.push_back({idx, access});
    }
  };
  auto readMethods = [&](uint32_t n, std::vector<EncodedMethod> &out) {
    uint32_t idx = 0;
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      idx += r.uleb(pos);
      uint32_t access = r.uleb(pos);
      uint32_t code = r.uleb(pos);
      out.push_back({idx, access, code});
    }
  };
  readFields(nStatic, cd.staticFields);
  readFields(nInstance, cd.instanceFields);
  readMethods(nDirect, cd.directMethods);
  readMethods(nVirtual, cd.virtualMethods);
  if (!r.ok)
    return fail(llvm::formatv("{0}: truncated class_data at {1:x}", loc, cd.classDataOff));
  return Error::success();
}

const char *DexFile::stringData(uint32_t idx) const {
  if (idx >= stringOffs.size())
    return nullptr;
  Reader r{data};
  size_t pos = stringOffs[idx];
  r.uleb(pos); // utf16 length
  if (!r.ok || pos >= data.size())
    return nullptr;
  // Must be NUL-terminated inside the file.
  if (!std::memchr(data.data() + pos, 0, data.size() - pos))
    return nullptr;
  return reinterpret_cast<const char *>(data.data() + pos);
}

const char *DexFile::typeDescriptor(uint32_t typeIdx) const {
  if (typeIdx >= typeIds.size())
    return nullptr;
  return stringData(typeIds[typeIdx]);
}

std::vector<uint32_t> DexFile::protoParameters(uint32_t protoIdx) const {
  std::vector<uint32_t> out;
  if (protoIdx >= protos.size() || !protos[protoIdx].parametersOff)
    return out;
  Reader r{data};
  size_t p = protos[protoIdx].parametersOff;
  uint32_t n = r.u32(p);
  if (!r.ok || !r.has(p + 4, size_t(n) * 2))
    return out;
  for (uint32_t i = 0; i < n; ++i)
    out.push_back(r.u16(p + 4 + 2 * size_t(i)));
  return out;
}

std::string DexFile::protoSignature(uint32_t protoIdx) const {
  if (protoIdx >= protos.size())
    return "<invalid-proto>";
  std::string s = "(";
  for (uint32_t t : protoParameters(protoIdx))
    s += type(t).str();
  s += ")";
  s += type(protos[protoIdx].returnTypeIdx).str();
  return s;
}

std::string DexFile::methodRef(uint32_t idx) const {
  if (idx >= methods.size())
    return "<invalid-method>";
  const MethodId &m = methods[idx];
  return (type(m.classIdx) + "->" + string(m.nameIdx)).str() + protoSignature(m.protoIdx);
}

std::string DexFile::fieldRef(uint32_t idx) const {
  if (idx >= fields.size())
    return "<invalid-field>";
  const FieldId &f = fields[idx];
  return (type(f.classIdx) + "->" + string(f.nameIdx) + ":" + type(f.typeIdx)).str();
}

std::optional<DexFile::MethodHandleItem> DexFile::methodHandle(uint32_t idx) const {
  if (idx >= methodHandlesSize)
    return std::nullopt;
  Reader r{data};
  size_t p = methodHandlesOff + 8 * size_t(idx);
  MethodHandleItem m{r.u16(p), r.u16(p + 4)};
  if (!r.ok)
    return std::nullopt;
  return m;
}

std::string DexFile::methodHandleText(uint32_t idx) const {
  static const char *const kinds[] = {"static-put", "static-get", "instance-put", "instance-get",
                                      "invoke-static", "invoke-instance", "invoke-constructor",
                                      "invoke-direct", "invoke-interface"};
  auto m = methodHandle(idx);
  if (!m)
    return "<invalid-method-handle>";
  bool field = m->kind <= 3;
  std::string kind = m->kind < 9 ? kinds[m->kind] : "kind" + std::to_string(m->kind);
  return kind + " " + (field ? fieldRef(m->ref) : methodRef(m->ref));
}

uint32_t DexFile::callSiteOffset(uint32_t idx) const {
  if (idx >= callSiteIdsSize)
    return 0;
  Reader r{data};
  return r.u32(callSiteIdsOff + 4 * size_t(idx));
}

Expected<std::vector<EncodedValue>> DexFile::callSite(uint32_t idx) const {
  if (idx >= callSiteIdsSize)
    return fail(llvm::formatv("{0}: call site {1} out of range", loc, idx));
  Reader r{data};
  size_t pos = r.u32(callSiteIdsOff + 4 * size_t(idx));
  uint32_t n = r.uleb(pos);
  if (!r.ok || n > data.size())
    return fail(llvm::formatv("{0}: bad call site {1}", loc, idx));
  std::vector<EncodedValue> out(n);
  for (uint32_t i = 0; i < n; ++i)
    if (!readValue(pos, out[i], 0))
      return fail(llvm::formatv("{0}: bad call site {1}", loc, idx));
  if (n < 3 || out[0].kind != EncodedValue::MethodHandle || out[1].kind != EncodedValue::String ||
      out[2].kind != EncodedValue::MethodType)
    return fail(llvm::formatv("{0}: call site {1} is not [handle, name, type, ...]", loc, idx));
  return out;
}

std::vector<uint32_t> DexFile::interfaces(const ClassDef &cd) const {
  std::vector<uint32_t> out;
  if (!cd.interfacesOff)
    return out;
  Reader r{data};
  uint32_t n = r.u32(cd.interfacesOff);
  if (!r.ok || !r.has(cd.interfacesOff + 4, size_t(n) * 2))
    return out;
  for (uint32_t i = 0; i < n; ++i)
    out.push_back(r.u16(cd.interfacesOff + 4 + 2 * size_t(i)));
  return out;
}

Expected<CodeItem> DexFile::codeItem(uint32_t off) const {
  Reader r{data};
  CodeItem c;
  c.offset = off;
  c.registers = r.u16(off);
  c.ins = r.u16(off + 2);
  c.outs = r.u16(off + 4);
  uint16_t triesSize = r.u16(off + 6);
  c.debugInfoOff = r.u32(off + 8);
  uint32_t insnsSize = r.u32(off + 12);
  size_t insnsOff = size_t(off) + 16;
  if (!r.ok || !r.has(insnsOff, size_t(insnsSize) * 2))
    return fail(llvm::formatv("{0}: code item at {1:x} out of bounds", loc, off));
  c.insns.resize(insnsSize);
  std::memcpy(c.insns.data(), data.data() + insnsOff, size_t(insnsSize) * 2);
  if (!triesSize)
    return std::move(c);

  size_t triesOff = insnsOff + size_t(insnsSize) * 2;
  if (insnsSize & 1)
    triesOff += 2; // padding
  size_t handlersOff = triesOff + size_t(triesSize) * 8;
  if (!r.has(triesOff, size_t(triesSize) * 8))
    return fail(llvm::formatv("{0}: tries of code item at {1:x} out of bounds", loc, off));
  for (uint16_t i = 0; i < triesSize; ++i) {
    size_t p = triesOff + 8 * size_t(i);
    TryItem t{r.u32(p), r.u16(p + 4), r.u16(p + 6), {}};
    size_t hp = handlersOff + t.handlerOff;
    int32_t size = r.sleb(hp);
    uint32_t n = uint32_t(size < 0 ? -int64_t(size) : size);
    if (n > data.size())
      return fail(llvm::formatv("{0}: bad catch handler in code item at {1:x}", loc, off));
    for (uint32_t k = 0; k < n && r.ok; ++k) {
      uint32_t type = r.uleb(hp);
      uint32_t addr = r.uleb(hp);
      t.handler.handlers.push_back({type, addr});
    }
    if (size <= 0)
      t.handler.catchAll = r.uleb(hp);
    if (!r.ok)
      return fail(llvm::formatv("{0}: truncated catch handler in code item at {1:x}", loc, off));
    c.tries.push_back(std::move(t));
  }
  return std::move(c);
}

bool DexFile::readValue(size_t &pos, EncodedValue &out, unsigned depth) const {
  Reader r{data};
  if (depth > 32)
    return false;
  uint8_t h = r.u8(pos++);
  if (!r.ok)
    return false;
  unsigned arg = h >> 5;
  out = EncodedValue();
  out.kind = EncodedValue::Kind(h & 0x1f);
  auto raw = [&](unsigned n) -> uint64_t {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i)
      v |= uint64_t(r.u8(pos++)) << (8 * i);
    return v;
  };
  auto signExt = [](uint64_t v, unsigned bytes) -> uint64_t {
    unsigned sh = 64 - 8 * bytes;
    return uint64_t(int64_t(v << sh) >> sh);
  };
  switch (uint8_t(out.kind)) {
  case EncodedValue::Byte: case EncodedValue::Short: case EncodedValue::Int:
  case EncodedValue::Long:
    out.bits = signExt(raw(arg + 1), arg + 1);
    break;
  case EncodedValue::Char:
    out.bits = raw(arg + 1);
    break;
  case EncodedValue::Float:
    if (arg > 3) return false;
    out.bits = raw(arg + 1) << ((3 - arg) * 8);
    break;
  case EncodedValue::Double:
    out.bits = raw(arg + 1) << ((7 - arg) * 8);
    break;
  case EncodedValue::MethodType: case EncodedValue::MethodHandle:
  case EncodedValue::String: case EncodedValue::Type: case EncodedValue::Field:
  case EncodedValue::Method: case EncodedValue::Enum:
    if (arg > 3) return false;
    out.bits = raw(arg + 1);
    break;
  case EncodedValue::Array: {
    uint32_t n = r.uleb(pos);
    if (!r.ok || n > data.size()) return false;
    out.elements.resize(n);
    for (uint32_t i = 0; i < n; ++i)
      if (!readValue(pos, out.elements[i], depth + 1)) return false;
    break;
  }
  case EncodedValue::Annotation: {
    out.typeIdx = r.uleb(pos);
    uint32_t n = r.uleb(pos);
    if (!r.ok || n > data.size()) return false;
    out.elements.resize(n);
    out.names.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
      out.names[i] = r.uleb(pos);
      if (!readValue(pos, out.elements[i], depth + 1)) return false;
    }
    break;
  }
  case EncodedValue::Null:
    break;
  case EncodedValue::Boolean:
    out.bits = arg & 1;
    break;
  default:
    return false;
  }
  return r.ok;
}

Expected<std::vector<EncodedValue>> DexFile::staticValues(const ClassDef &cd) const {
  std::vector<EncodedValue> out;
  if (!cd.staticValuesOff)
    return out;
  Reader r{data};
  size_t pos = cd.staticValuesOff;
  uint32_t n = r.uleb(pos);
  if (!r.ok || n > data.size())
    return fail(llvm::formatv("{0}: bad static values at {1:x}", loc, cd.staticValuesOff));
  out.resize(n);
  for (uint32_t i = 0; i < n; ++i)
    if (!readValue(pos, out[i], 0))
      return fail(llvm::formatv("{0}: bad static values at {1:x}", loc, cd.staticValuesOff));
  return out;
}

namespace {
enum : uint8_t {
  DBG_END_SEQUENCE = 0x00, DBG_ADVANCE_PC, DBG_ADVANCE_LINE, DBG_START_LOCAL,
  DBG_START_LOCAL_EXTENDED, DBG_END_LOCAL, DBG_RESTART_LOCAL, DBG_SET_PROLOGUE_END,
  DBG_SET_EPILOGUE_BEGIN, DBG_SET_FILE, DBG_FIRST_SPECIAL = 0x0a,
};
constexpr int DBG_LINE_BASE = -4, DBG_LINE_RANGE = 15;
} // namespace

bool DexFile::decodePositions(const CodeItem &code,
                              const std::function<void(const PositionEntry &)> &cb) const {
  if (!code.debugInfoOff)
    return false;
  Reader r{data};
  size_t pos = code.debugInfoOff;
  uint32_t line = r.uleb(pos);
  uint32_t nParams = r.uleb(pos);
  for (uint32_t i = 0; i < nParams && r.ok; ++i)
    r.uleb(pos);
  uint32_t address = 0;
  while (r.ok) {
    uint8_t op = r.u8(pos++);
    if (!r.ok)
      return false;
    switch (op) {
    case DBG_END_SEQUENCE:
      return true;
    case DBG_ADVANCE_PC:
      address += r.uleb(pos);
      break;
    case DBG_ADVANCE_LINE:
      line += r.sleb(pos);
      break;
    case DBG_START_LOCAL:
      r.uleb(pos), r.uleb(pos), r.uleb(pos);
      break;
    case DBG_START_LOCAL_EXTENDED:
      r.uleb(pos), r.uleb(pos), r.uleb(pos), r.uleb(pos);
      break;
    case DBG_END_LOCAL: case DBG_RESTART_LOCAL:
      r.uleb(pos);
      break;
    case DBG_SET_PROLOGUE_END: case DBG_SET_EPILOGUE_BEGIN:
      break;
    case DBG_SET_FILE:
      r.uleb(pos);
      break;
    default: {
      int adjusted = op - DBG_FIRST_SPECIAL;
      address += adjusted / DBG_LINE_RANGE;
      line += DBG_LINE_BASE + adjusted % DBG_LINE_RANGE;
      // R8 shares one pc-based debug stream between methods; ART stops at
      // the end of this method's code.
      if (address >= code.insns.size())
        return true;
      cb({address, line});
      break;
    }
    }
  }
  return false;
}

bool DexFile::decodeLocals(const CodeItem &code, bool isStatic, uint32_t methodIdx,
                           const std::function<void(const LocalEntry &)> &cb) const {
  if (!code.debugInfoOff || methodIdx >= methods.size())
    return false;
  struct Local {
    LocalEntry e;
    bool live = false;
  };
  std::vector<Local> regs(code.registers);
  Reader r{data};
  size_t pos = code.debugInfoOff;
  r.uleb(pos); // line_start
  uint32_t argReg = code.registers >= code.ins ? code.registers - code.ins : 0;
  if (!isStatic && argReg < code.registers) {
    Local &l = regs[argReg];
    l.e = {0, 0, uint16_t(argReg), "this", typeDescriptor(methods[methodIdx].classIdx), nullptr};
    l.live = true;
    ++argReg;
  }
  std::vector<uint32_t> params = protoParameters(methods[methodIdx].protoIdx);
  uint32_t nNames = r.uleb(pos);
  size_t pi = 0;
  for (uint32_t i = 0; i < nNames && r.ok; ++i) {
    uint32_t nameIdx = r.ulebp1(pos);
    if (argReg >= code.registers || pi >= params.size())
      return false;
    const char *desc = typeDescriptor(params[pi++]);
    Local &l = regs[argReg];
    l.e = {0, 0, uint16_t(argReg), stringData(nameIdx), desc, nullptr};
    l.live = true;
    argReg += (desc && (desc[0] == 'D' || desc[0] == 'J')) ? 2 : 1;
  }
  if (pi != params.size())
    return false;

  uint32_t address = 0;
  auto emit = [&](Local &l, uint32_t end) {
    l.e.end = end;
    cb(l.e);
  };
  while (r.ok) {
    uint8_t op = r.u8(pos++);
    if (!r.ok)
      return false;
    switch (op) {
    case DBG_END_SEQUENCE:
      for (Local &l : regs)
        if (l.live)
          emit(l, uint32_t(code.insns.size()));
      return true;
    case DBG_ADVANCE_PC:
      address += r.uleb(pos);
      break;
    case DBG_ADVANCE_LINE:
      r.sleb(pos);
      break;
    case DBG_START_LOCAL: case DBG_START_LOCAL_EXTENDED: {
      uint32_t reg = r.uleb(pos);
      uint32_t nameIdx = r.ulebp1(pos);
      uint32_t typeIdx = r.ulebp1(pos);
      uint32_t sigIdx = op == DBG_START_LOCAL_EXTENDED ? r.ulebp1(pos) : kNoIndex;
      if (reg >= code.registers)
        return false;
      Local &l = regs[reg];
      if (l.live && l.e.start != address) // ART drops a range replaced where it starts
        emit(l, address);
      l.e = {address, 0, uint16_t(reg), stringData(nameIdx), typeDescriptor(typeIdx),
             stringData(sigIdx)};
      l.live = true;
      break;
    }
    case DBG_END_LOCAL: {
      uint32_t reg = r.uleb(pos);
      if (reg >= code.registers)
        return false;
      if (regs[reg].live) {
        emit(regs[reg], address);
        regs[reg].live = false;
      }
      break;
    }
    case DBG_RESTART_LOCAL: {
      uint32_t reg = r.uleb(pos);
      if (reg >= code.registers)
        return false;
      if (!regs[reg].live) {
        regs[reg].e.start = address;
        regs[reg].live = true;
      }
      break;
    }
    case DBG_SET_PROLOGUE_END: case DBG_SET_EPILOGUE_BEGIN:
      break;
    case DBG_SET_FILE:
      r.uleb(pos);
      break;
    default:
      address += (op - DBG_FIRST_SPECIAL) / DBG_LINE_RANGE;
      break;
    }
  }
  return false;
}

std::string kraftwerk::dex::mutf8ToUtf8(llvm::StringRef s) {
  std::string out;
  out.reserve(s.size());
  auto put = [&](uint32_t cp) {
    if (cp < 0x80) {
      out += char(cp);
    } else if (cp < 0x800) {
      out += char(0xc0 | (cp >> 6));
      out += char(0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
      out += char(0xe0 | (cp >> 12));
      out += char(0x80 | ((cp >> 6) & 0x3f));
      out += char(0x80 | (cp & 0x3f));
    } else {
      out += char(0xf0 | (cp >> 18));
      out += char(0x80 | ((cp >> 12) & 0x3f));
      out += char(0x80 | ((cp >> 6) & 0x3f));
      out += char(0x80 | (cp & 0x3f));
    }
  };
  // Decode to UTF-16 units first, then pair surrogates.
  std::vector<uint16_t> units;
  for (size_t i = 0; i < s.size();) {
    uint8_t b = s[i];
    if (b < 0x80) {
      units.push_back(b);
      i += 1;
    } else if ((b & 0xe0) == 0xc0 && i + 1 < s.size()) {
      units.push_back(uint16_t(((b & 0x1f) << 6) | (s[i + 1] & 0x3f)));
      i += 2;
    } else if ((b & 0xf0) == 0xe0 && i + 2 < s.size()) {
      units.push_back(uint16_t(((b & 0x0f) << 12) | ((s[i + 1] & 0x3f) << 6) | (s[i + 2] & 0x3f)));
      i += 3;
    } else {
      units.push_back(0xfffd);
      i += 1;
    }
  }
  for (size_t i = 0; i < units.size(); ++i) {
    uint16_t u = units[i];
    if (u >= 0xd800 && u < 0xdc00 && i + 1 < units.size() && units[i + 1] >= 0xdc00 &&
        units[i + 1] < 0xe000) {
      put(0x10000 + ((uint32_t(u) - 0xd800) << 10) + (units[i + 1] - 0xdc00));
      ++i;
    } else {
      put(u);
    }
  }
  return out;
}

std::u16string kraftwerk::dex::wtf8ToUtf16(llvm::StringRef s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {
    uint8_t b = s[i];
    auto cont = [&](size_t k) { return i + k < s.size() && (uint8_t(s[i + k]) & 0xc0) == 0x80; };
    if (b < 0x80) {
      out += char16_t(b);
      i += 1;
    } else if ((b & 0xe0) == 0xc0 && cont(1)) {
      out += char16_t(((b & 0x1f) << 6) | (s[i + 1] & 0x3f));
      i += 2;
    } else if ((b & 0xf0) == 0xe0 && cont(1) && cont(2)) {
      out += char16_t(((b & 0x0f) << 12) | ((s[i + 1] & 0x3f) << 6) | (s[i + 2] & 0x3f));
      i += 3;
    } else if ((b & 0xf8) == 0xf0 && cont(1) && cont(2) && cont(3)) {
      uint32_t cp = ((b & 0x07) << 18) | ((s[i + 1] & 0x3f) << 12) | ((s[i + 2] & 0x3f) << 6) | (s[i + 3] & 0x3f);
      cp -= 0x10000;
      out += char16_t(0xd800 + (cp >> 10));
      out += char16_t(0xdc00 + (cp & 0x3ff));
      i += 4;
    } else {
      out += char16_t(0xfffd);
      i += 1;
    }
  }
  return out;
}

std::string kraftwerk::dex::utf16ToWtf8(const std::u16string &s) {
  std::string out;
  auto put = [&](uint32_t cp) {
    if (cp < 0x80) {
      out += char(cp);
    } else if (cp < 0x800) {
      out += char(0xc0 | (cp >> 6));
      out += char(0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
      out += char(0xe0 | (cp >> 12));
      out += char(0x80 | ((cp >> 6) & 0x3f));
      out += char(0x80 | (cp & 0x3f));
    } else {
      out += char(0xf0 | (cp >> 18));
      out += char(0x80 | ((cp >> 12) & 0x3f));
      out += char(0x80 | ((cp >> 6) & 0x3f));
      out += char(0x80 | (cp & 0x3f));
    }
  };
  for (size_t i = 0; i < s.size(); ++i) {
    char16_t u = s[i];
    if (u >= 0xd800 && u < 0xdc00 && i + 1 < s.size() && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000) {
      put(0x10000 + ((uint32_t(u) - 0xd800) << 10) + (s[i + 1] - 0xdc00));
      ++i;
    } else {
      put(u);
    }
  }
  return out;
}
