//===- Smali.cpp - smali printer for the `dex` dialect --------------------===//
//
// Prints `dex.class` ops in baksmali's syntax. Labels are named after their
// first use and the dex pc (`:cond_1a`, `:goto_3`, `:catch_22`); payloads are
// printed after the code as in baksmali output.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Dex/Instruction.h"
#include "kraftwerk/Dialect/Dex/DexOps.h"
#include "kraftwerk/Target/Dalvik/DexImport.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/Format.h"

#include <map>

using namespace mlir;
using namespace kraftwerk::dex;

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

std::string accessKeywords(uint32_t flags, bool method, bool field) {
  struct F { uint32_t bit; const char *cls, *meth, *fld; };
  static const F table[] = {
      {0x1, "public", "public", "public"},
      {0x2, "private", "private", "private"},
      {0x4, "protected", "protected", "protected"},
      {0x8, "static", "static", "static"},
      {0x10, "final", "final", "final"},
      {0x20, nullptr, "synchronized", nullptr},
      {0x40, nullptr, "bridge", "volatile"},
      {0x80, nullptr, "varargs", "transient"},
      {0x100, nullptr, "native", nullptr},
      {0x200, "interface", nullptr, nullptr},
      {0x400, "abstract", "abstract", nullptr},
      {0x800, nullptr, "strictfp", nullptr},
      {0x1000, "synthetic", "synthetic", "synthetic"},
      {0x2000, "annotation", nullptr, nullptr},
      {0x4000, "enum", nullptr, "enum"},
      {0x10000, nullptr, "constructor", nullptr},
      {0x20000, nullptr, "declared-synchronized", nullptr},
  };
  std::string out;
  for (const F &f : table) {
    const char *k = method ? f.meth : field ? f.fld : f.cls;
    if ((flags & f.bit) && k) {
      out += k;
      out += ' ';
    }
  }
  return out;
}

} // namespace

/// smali string literal: \uXXXX for everything outside printable ASCII.
static std::string smaliString(StringRef utf8) {
  std::string out = "\"";
  const llvm::UTF8 *p = reinterpret_cast<const llvm::UTF8 *>(utf8.begin());
  const llvm::UTF8 *end = reinterpret_cast<const llvm::UTF8 *>(utf8.end());
  auto unit = [&](uint32_t u) {
    char buf[8];
    snprintf(buf, sizeof buf, "\\u%04x", u);
    out += buf;
  };
  while (p < end) {
    llvm::UTF32 cp;
    const llvm::UTF8 *start = p;
    if (llvm::convertUTF8Sequence(&p, end, &cp, llvm::lenientConversion) != llvm::conversionOK) {
      cp = *start;
      p = start + 1;
    }
    switch (cp) {
    case '\n': out += "\\n"; continue;
    case '\r': out += "\\r"; continue;
    case '\t': out += "\\t"; continue;
    case '"': out += "\\\""; continue;
    case '\'': out += "\\'"; continue;
    case '\\': out += "\\\\"; continue;
    }
    if (cp >= 0x20 && cp < 0x7f)
      out += char(cp);
    else if (cp >= 0x10000) {
      cp -= 0x10000;
      unit(0xd800 + (cp >> 10));
      unit(0xdc00 + (cp & 0x3ff));
    } else
      unit(cp);
  }
  return out + "\"";
}

static std::string hexLit(int64_t v, bool wide) {
  char buf[32];
  if (v < 0)
    snprintf(buf, sizeof buf, "-0x%llx", (unsigned long long)(-(__int128)v));
  else
    snprintf(buf, sizeof buf, "0x%llx", (unsigned long long)v);
  return std::string(buf) + (wide ? "L" : "");
}

static std::string valueText(Attribute a) {
  if (auto i = dyn_cast<IntegerAttr>(a)) {
    if (i.getType().isUnsignedInteger(16)) { // char
      uint64_t c = i.getValue().getZExtValue();
      char buf[16];
      if (c >= 0x20 && c < 0x7f && c != '\'' && c != '\\')
        snprintf(buf, sizeof buf, "'%c'", char(c));
      else
        snprintf(buf, sizeof buf, "'\\u%04x'", unsigned(c));
      return buf;
    }
    return hexLit(i.getValue().getSExtValue(), i.getType().isInteger(64)) +
           (i.getType().isInteger(8) ? "t" : i.getType().isInteger(16) ? "s" : "");
  }
  if (auto f = dyn_cast<FloatAttr>(a)) {
    std::string s;
    llvm::raw_string_ostream os(s);
    os << f.getValueAsDouble() << (f.getType().isF32() ? "f" : "");
    return s;
  }
  if (auto s = dyn_cast<StringAttr>(a))
    return smaliString(s.getValue());
  if (auto b = dyn_cast<BoolAttr>(a))
    return b.getValue() ? "true" : "false";
  if (isa<UnitAttr>(a))
    return "null";
  if (auto d = dyn_cast<DictionaryAttr>(a)) {
    StringRef kind = cast<StringAttr>(d.get("kind")).getValue();
    StringRef v = cast<StringAttr>(d.get("value")).getValue();
    return (kind == "enum" ? ".enum " : "") + v.str();
  }
  if (auto arr = dyn_cast<ArrayAttr>(a)) {
    std::string s = "{";
    for (Attribute e : arr)
      s += (s.size() > 1 ? ", " : " ") + valueText(e);
    return s + " }";
  }
  return "?";
}

void kraftwerk::dex::printSmali(ClassOp cls, llvm::raw_ostream &os) {
  os << ".class " << accessKeywords(cls.getAccess(), false, false) << cls.getName() << "\n";
  if (auto s = cls.getSuper())
    os << ".super " << *s << "\n";
  if (auto s = cls.getSourceFile())
    os << ".source " << smaliString(*s) << "\n";
  if (auto ifs = cls.getInterfaces()) {
    os << "\n# interfaces\n";
    for (Attribute i : *ifs)
      os << ".implements " << cast<StringAttr>(i).getValue() << "\n";
  }
  bool sawStatic = false, sawInstance = false;
  for (auto f : cls.getBody().getOps<FieldOp>()) {
    if (f.getIsStatic() && !sawStatic)
      os << "\n\n# static fields\n", sawStatic = true;
    if (!f.getIsStatic() && !sawInstance)
      os << "\n\n# instance fields\n", sawInstance = true;
    os << ".field " << accessKeywords(f.getAccess(), false, true) << f.getName() << ":" << f.getType();
    if (auto v = f.getValue())
      os << " = " << valueText(*v);
    os << "\n";
  }
  bool sawDirect = false, sawVirtual = false;
  for (auto m : cls.getBody().getOps<MethodOp>()) {
    if (m.getIsDirect() && !sawDirect)
      os << "\n\n# direct methods\n", sawDirect = true;
    if (!m.getIsDirect() && !sawVirtual)
      os << "\n\n# virtual methods\n", sawVirtual = true;
    os << ".method " << accessKeywords(m.getAccess(), true, false) << m.getName() << m.getProto()
       << "\n";
    if (auto e = m->getAttrOfType<StringAttr>("dex.error"))
      os << "    # error: " << e.getValue() << "\n";
    if (auto r = m.getRegisters())
      os << "    .registers " << *r << "\n";

    // Label names.
    llvm::DenseMap<Block *, std::string> labels;
    auto name = [&](Block *b, StringRef prefix) {
      if (b->empty() || labels.count(b))
        return;
      int64_t pc = getDexPc(&b->front());
      labels[b] = (prefix + "_" + llvm::Twine::utohexstr(uint64_t(pc))).str();
    };
    std::map<int64_t, Block *> byPc;
    for (Block &b : m.getBody())
      if (!b.empty())
        byPc[getDexPc(&b.front())] = &b;
    struct TryRange { int64_t start, end; std::vector<std::pair<std::string, int64_t>> h; };
    std::vector<TryRange> tries;
    if (auto ts = m.getTries())
      for (Attribute t : *ts) {
        auto d = cast<DictionaryAttr>(t);
        TryRange tr{cast<IntegerAttr>(d.get("start")).getInt(), cast<IntegerAttr>(d.get("end")).getInt(), {}};
        for (Attribute h : cast<ArrayAttr>(d.get("handlers"))) {
          auto pair = cast<ArrayAttr>(h);
          int64_t pc = cast<IntegerAttr>(pair[1]).getInt();
          tr.h.push_back({cast<StringAttr>(pair[0]).getValue().str(), pc});
          if (byPc.count(pc))
            name(byPc[pc], "catch");
        }
        if (auto ca = d.get("catch_all")) {
          int64_t pc = cast<IntegerAttr>(ca).getInt();
          tr.h.push_back({"", pc});
          if (byPc.count(pc))
            name(byPc[pc], "catchall");
        }
        tries.push_back(std::move(tr));
      }
    std::vector<Block *> order;
    for (Block &b : m.getBody())
      order.push_back(&b);
    for (size_t i = 0; i < order.size(); ++i) {
      Operation *t = order[i]->getTerminator();
      const OpcodeInfo *info = infoFor(t);
      Block *next = i + 1 < order.size() ? order[i + 1] : nullptr;
      if (isa<NextOp>(t)) {
        if (t->getSuccessor(0) != next)
          name(t->getSuccessor(0), "goto");
      } else if (info && (info->flags & Goto)) {
        name(t->getSuccessor(0), "goto");
      } else if (info && (info->flags & If)) {
        name(t->getSuccessor(0), "cond");
        if (t->getSuccessor(1) != next)
          name(t->getSuccessor(1), "goto");
      } else if (info && (info->flags & Switch)) {
        for (unsigned s = 1; s < t->getNumSuccessors(); ++s)
          name(t->getSuccessor(s), info->opcode == 0x2b ? "pswitch" : "sswitch");
        if (t->getSuccessor(0) != next)
          name(t->getSuccessor(0), "goto");
      }
    }
    auto label = [&](Block *b) { return ":" + labels.lookup(b); };

    std::vector<std::string> payloads;
    int64_t endPc = -1;
    for (size_t i = 0; i < order.size(); ++i) {
      Block *b = order[i];
      Block *next = i + 1 < order.size() ? order[i + 1] : nullptr;
      for (Operation &op : *b) {
        int64_t pc = getDexPc(&op);
        if (&op == &b->front()) {
          for (size_t k = 0; k < tries.size(); ++k)
            if (tries[k].end == pc)
              os << "    :try_end_" << k << "\n";
          os << "\n";
          if (labels.count(b))
            os << "    " << label(b) << "\n";
          for (size_t k = 0; k < tries.size(); ++k)
            if (tries[k].start == pc)
              os << "    :try_start_" << k << "\n";
        }
        if (auto n = dyn_cast<NextOp>(op)) {
          if (n.getDest() != next)
            os << "    goto " << label(n.getDest()) << "\n";
          continue;
        }
        const OpcodeInfo *info = infoFor(&op);
        if (!info) {
          os << "    # unknown op " << op.getName() << "\n";
          continue;
        }
        endPc = pc;
        std::vector<std::string> parts;
        auto regAttr = [&](StringRef n) -> std::optional<int64_t> {
          if (auto a = op.getAttrOfType<IntegerAttr>(n))
            return a.getInt();
          return std::nullopt;
        };
        for (StringRef n : {"a", "b", "c"})
          if (auto r = regAttr(n))
            parts.push_back("v" + std::to_string(*r));
        if (auto regs = op.getAttrOfType<DenseI32ArrayAttr>("regs")) {
          std::string s = "{";
          for (int32_t r : regs.asArrayRef())
            s += (s.size() > 1 ? ", v" : "v") + std::to_string(r);
          parts.push_back(s + "}");
        }
        if (auto first = regAttr("first")) {
          int64_t n = *regAttr("count");
          parts.push_back(n ? "{v" + std::to_string(*first) + " .. v" + std::to_string(*first + n - 1) + "}"
                            : "{}");
        }
        if (auto lit = op.getAttrOfType<IntegerAttr>("lit")) {
          bool wide = StringRef(info->name).starts_with("const-wide");
          parts.push_back(hexLit(lit.getInt(), wide));
        }
        if (auto ref = op.getAttrOfType<StringAttr>("ref"))
          parts.push_back(info->index == IndexKind::String ? smaliString(ref.getValue()) : ref.getValue().str());
        if (auto proto = op.getAttrOfType<StringAttr>("proto"))
          parts.push_back(proto.getValue().str());
        if (auto idx = op.getAttrOfType<IntegerAttr>("index"))
          parts.push_back((info->index == IndexKind::CallSite ? "call_site_" : "method_handle_") +
                          std::to_string(idx.getInt()));
        if (info->flags & (Goto | If))
          parts.push_back(label(op.getSuccessor(0)));
        std::string pname;
        if (info->flags & Switch) {
          pname = (info->opcode == 0x2b ? ":pswitch_data_" : ":sswitch_data_") +
                  llvm::Twine::utohexstr(pc).str();
          parts.push_back(pname);
          std::string p = "\n    " + pname.substr(0) + "\n";
          if (info->opcode == 0x2b) {
            p += "    .packed-switch " + hexLit(op.getAttrOfType<IntegerAttr>("first_key").getInt(), false) + "\n";
            for (unsigned s = 1; s < op.getNumSuccessors(); ++s)
              p += "        " + label(op.getSuccessor(s)) + "\n";
            p += "    .end packed-switch\n";
          } else {
            p += "    .sparse-switch\n";
            auto keys = op.getAttrOfType<DenseI32ArrayAttr>("keys").asArrayRef();
            for (unsigned s = 1; s < op.getNumSuccessors(); ++s)
              p += "        " + hexLit(keys[s - 1], false) + " -> " + label(op.getSuccessor(s)) + "\n";
            p += "    .end sparse-switch\n";
          }
          payloads.push_back(p);
        }
        if (info->opcode == 0x26) {
          pname = ":array_" + llvm::Twine::utohexstr(pc).str();
          parts.push_back(pname);
          int64_t w = op.getAttrOfType<IntegerAttr>("width").getInt();
          std::string p = "\n    " + pname + "\n    .array-data " + std::to_string(w) + "\n";
          const char *suffix = w == 1 ? "t" : w == 2 ? "s" : w == 8 ? "L" : "";
          for (int64_t v : op.getAttrOfType<DenseI64ArrayAttr>("data").asArrayRef())
            p += "        " + hexLit(v, false) + suffix + "\n";
          p += "    .end array-data\n";
          payloads.push_back(p);
        }
        os << "    " << info->name;
        for (size_t k = 0; k < parts.size(); ++k)
          os << (k ? ", " : " ") << parts[k];
        os << "\n";
        if ((info->flags & (If | Switch)) && op.getSuccessor(info->flags & If ? 1 : 0) != next)
          os << "    goto " << label(op.getSuccessor(info->flags & If ? 1 : 0)) << "\n";
      }
    }
    for (size_t k = 0; k < tries.size(); ++k)
      if (tries[k].end > endPc)
        os << "    :try_end_" << k << "\n";
    for (size_t k = 0; k < tries.size(); ++k)
      for (auto &[type, pc] : tries[k].h) {
        std::string range = "{:try_start_" + std::to_string(k) + " .. :try_end_" + std::to_string(k) + "}";
        Block *hb = byPc.count(pc) ? byPc[pc] : nullptr;
        std::string target = hb ? label(hb) : "<bad handler>";
        if (type.empty())
          os << "    .catchall " << range << " " << target << "\n";
        else
          os << "    .catch " << type << " " << range << " " << target << "\n";
      }
    for (const std::string &p : payloads)
      os << p;
    os << ".end method\n";
  }
}
