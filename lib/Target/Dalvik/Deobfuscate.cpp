//===- Deobfuscate.cpp - deobfuscation passes on `jir` --------------------===//

#include "kraftwerk/Target/Dalvik/Deobfuscate.h"
#include "kraftwerk/Dex/ClassPath.h"
#include "kraftwerk/Dex/DexFile.h"
#include "kraftwerk/Dialect/JIR/JIROps.h"
#include "kraftwerk/Target/Dalvik/LiftJIR.h"
#ifdef KRAFTWERK_HAVE_SIMBA
#include "kraftwerk/MBA/MBA.h"
#endif

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/IR/Dominance.h"
#include "mlir/IR/Matchers.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Pass/PassManager.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/TypeSwitch.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/MD5.h"
#include "llvm/Support/SHA1.h"
#include "llvm/Support/SHA256.h"
#include "AES.h"

#include <cmath>
#include <memory>

using namespace mlir;
using namespace kraftwerk;
using namespace kraftwerk::dex;
using namespace kraftwerk::jir;

namespace {

//===----------------------------------------------------------------------===//
// Interpreter
//===----------------------------------------------------------------------===//

struct Obj;
struct IVal {
  enum Kind : uint8_t { None, Int, Float, Ref } kind = None;
  unsigned bits = 32;
  int64_t i = 0;
  double d = 0;
  std::shared_ptr<Obj> ref; ///< null = Java null

  static IVal integer(int64_t v, unsigned bits) {
    IVal x;
    x.kind = Int;
    x.bits = bits;
    unsigned sh = 64 - bits;
    x.i = bits == 1 ? (v & 1) : bits >= 64 ? v : int64_t(uint64_t(v) << sh) >> sh;
    return x;
  }
  static IVal fp(double v, unsigned bits) {
    IVal x;
    x.kind = Float;
    x.bits = bits;
    x.d = bits == 32 ? double(float(v)) : v;
    return x;
  }
  static IVal object(std::shared_ptr<Obj> o) {
    IVal x;
    x.kind = Ref;
    x.ref = std::move(o);
    return x;
  }
};

struct Obj {
  enum Kind { String, Array, Builder, Class, Opaque } kind;
  std::u16string s;          ///< String, Builder
  std::string desc;          ///< Array: element descriptor; Class: descriptor;
                             ///< Opaque: the modelled class
  std::vector<IVal> elems;   ///< Array
  // Opaque (models of library objects: keys, ciphers, digests, ...).
  std::string text;          ///< algorithm / transformation / charset
  std::vector<uint8_t> bytes, bytes2; ///< key / buffered input, IV
  int mode = 0;              ///< Cipher: 1 encrypt, 2 decrypt
};

std::string toUtf8Lossy(const std::u16string &s);

std::shared_ptr<Obj> makeOpaque(StringRef cls, std::string text = "") {
  auto o = std::make_shared<Obj>();
  o->kind = Obj::Opaque;
  o->desc = cls.str();
  o->text = std::move(text);
  return o;
}

std::shared_ptr<Obj> makeByteArray(const std::vector<uint8_t> &b) {
  auto o = std::make_shared<Obj>();
  o->kind = Obj::Array;
  o->desc = "B";
  for (uint8_t c : b)
    o->elems.push_back(IVal::integer(int8_t(c), 32));
  return o;
}

/// Java's UTF-8 decoding (malformed input becomes U+FFFD).
std::u16string decodeUtf8(const std::vector<uint8_t> &b) {
  std::u16string out;
  for (size_t i = 0; i < b.size();) {
    uint8_t c = b[i];
    auto cont = [&](size_t k) { return i + k < b.size() && (b[i + k] & 0xc0) == 0x80; };
    uint32_t cp;
    if (c < 0x80) { cp = c; i += 1; }
    else if ((c & 0xe0) == 0xc0 && c >= 0xc2 && cont(1)) { cp = ((c & 0x1fu) << 6) | (b[i + 1] & 0x3f); i += 2; }
    else if ((c & 0xf0) == 0xe0 && cont(1) && cont(2)) {
      cp = ((c & 0x0fu) << 12) | ((b[i + 1] & 0x3fu) << 6) | (b[i + 2] & 0x3f); i += 3;
      if (cp < 0x800 || (cp >= 0xd800 && cp < 0xe000)) cp = 0xfffd;
    } else if ((c & 0xf8) == 0xf0 && c <= 0xf4 && cont(1) && cont(2) && cont(3)) {
      cp = ((c & 0x07u) << 18) | ((b[i + 1] & 0x3fu) << 12) | ((b[i + 2] & 0x3fu) << 6) | (b[i + 3] & 0x3f); i += 4;
      if (cp < 0x10000 || cp > 0x10ffff) cp = 0xfffd;
    } else { cp = 0xfffd; i += 1; }
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out += char16_t(0xd800 + (cp >> 10));
      out += char16_t(0xdc00 + (cp & 0x3ff));
    } else {
      out += char16_t(cp);
    }
  }
  return out;
}

/// Decodes with the named charset (UTF-8, ISO-8859-1, US-ASCII; others fail).
std::optional<std::u16string> decodeCharset(StringRef cs, const std::vector<uint8_t> &b) {
  std::string n = cs.upper();
  if (n == "UTF-8" || n == "UTF8")
    return decodeUtf8(b);
  if (n == "ISO-8859-1" || n == "LATIN1" || n == "ISO8859_1") {
    std::u16string out;
    for (uint8_t c : b) out += char16_t(c);
    return out;
  }
  if (n == "US-ASCII" || n == "ASCII") {
    std::u16string out;
    for (uint8_t c : b) out += c < 0x80 ? char16_t(c) : char16_t(0xfffd);
    return out;
  }
  return std::nullopt;
}

std::optional<std::vector<uint8_t>> encodeCharset(StringRef cs, const std::u16string &s) {
  std::string n = cs.upper();
  if (n == "UTF-8" || n == "UTF8") {
    std::string u = toUtf8Lossy(s);
    return std::vector<uint8_t>(u.begin(), u.end());
  }
  if (n == "ISO-8859-1" || n == "LATIN1" || n == "US-ASCII" || n == "ASCII") {
    std::vector<uint8_t> out;
    bool latin = n[0] == 'I' || n[0] == 'L';
    for (char16_t c : s) out.push_back(c < (latin ? 0x100 : 0x80) ? uint8_t(c) : uint8_t('?'));
    return out;
  }
  return std::nullopt;
}

/// Base64 with padding optional. `strict` (java.util's basic and URL
/// decoders): only the one alphabet (`url`) and '=', anything else throws;
/// otherwise (android.util, MIME) both alphabets and whitespace is skipped.
std::optional<std::vector<uint8_t>> base64Decode(StringRef in, bool strict = false, bool url = false) {
  if (strict)
    for (char c : in) {
      bool ok = llvm::isAlnum(c) || c == '=' || (url ? (c == '-' || c == '_') : (c == '+' || c == '/'));
      if (!ok)
        return std::nullopt;
    }
  std::vector<uint8_t> out;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : in) {
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+' || c == '-') v = 62;
    else if (c == '/' || c == '_') v = 63;
    else if (c == '=' || c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
    else return std::nullopt;
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(uint8_t(acc >> bits));
    }
  }
  return out;
}

std::string base64Encode(const std::vector<uint8_t> &b, bool urlSafe, bool pad) {
  const char *tab = urlSafe ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                            : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  for (; i + 3 <= b.size(); i += 3) {
    uint32_t v = (uint32_t(b[i]) << 16) | (uint32_t(b[i + 1]) << 8) | b[i + 2];
    for (int k = 18; k >= 0; k -= 6) out += tab[(v >> k) & 63];
  }
  if (size_t rest = b.size() - i) {
    uint32_t v = uint32_t(b[i]) << 16 | (rest == 2 ? uint32_t(b[i + 1]) << 8 : 0);
    out += tab[(v >> 18) & 63];
    out += tab[(v >> 12) & 63];
    if (rest == 2) out += tab[(v >> 6) & 63];
    if (pad) out.append(3 - rest, '=');
  }
  return out;
}

std::shared_ptr<Obj> makeString(std::u16string s) {
  auto o = std::make_shared<Obj>();
  o->kind = Obj::String;
  o->s = std::move(s);
  return o;
}

// Java strings may hold unpaired surrogates: convert losslessly (WTF-8).
std::u16string toU16(StringRef utf8) { return wtf8ToUtf16(utf8); }
std::string toUtf8(const std::u16string &s) { return utf16ToWtf8(s); }
/// String.getBytes(UTF-8): unpaired surrogates become '?'.
std::string toUtf8Lossy(const std::u16string &s) {
  std::u16string fixed = s;
  for (size_t i = 0; i < fixed.size(); ++i) {
    char16_t c = fixed[i];
    bool hi = c >= 0xd800 && c < 0xdc00, lo = c >= 0xdc00 && c < 0xe000;
    if (hi && i + 1 < fixed.size() && fixed[i + 1] >= 0xdc00 && fixed[i + 1] < 0xe000) { ++i; continue; }
    if (hi || lo) fixed[i] = u'?';
  }
  return utf16ToWtf8(fixed);
}

IVal zeroOf(StringRef desc) {
  switch (desc.empty() ? 'L' : desc[0]) {
  case 'J': return IVal::integer(0, 64);
  case 'F': return IVal::fp(0, 32);
  case 'D': return IVal::fp(0, 64);
  case 'L': case '[': return IVal::object(nullptr);
  default: return IVal::integer(0, 32);
  }
}

/// Narrows an int stored into an element of type `desc`.
IVal narrow(IVal v, StringRef desc) {
  if (v.kind != IVal::Int)
    return v;
  switch (desc.empty() ? 'I' : desc[0]) {
  case 'Z': return IVal::integer(v.i & 1, 32);
  case 'B': return IVal::integer(int8_t(v.i), 32);
  case 'C': return IVal::integer(uint16_t(v.i), 32);
  case 'S': return IVal::integer(int16_t(v.i), 32);
  default: return v;
  }
}

class Interpreter {
public:
  Interpreter(ProgramModel &prog, unsigned budget) : prog(prog), budget(budget) {}
  std::optional<IVal> call(func::FuncOp f, ArrayRef<IVal> args, unsigned depth = 0);
  std::optional<IVal> evalOp(Operation *op, llvm::DenseMap<Value, IVal> &env);
  llvm::StringMap<IVal> statics;

private:
  std::optional<IVal> library(StringRef m, ArrayRef<IVal> args, bool &handled);
  std::optional<IVal> getStatic(StringRef field, unsigned depth);
  ProgramModel &prog;
  unsigned budget;
  unsigned steps = 0;
  llvm::StringSet<> initialized;
};

std::optional<IVal> Interpreter::getStatic(StringRef field, unsigned depth) {
  // Written outside <clinit> (a lazily filled cache, state): unknown here.
  if (prog.staticMutable && prog.staticMutable(field))
    return std::nullopt;
  auto it = statics.find(field);
  if (it != statics.end())
    return it->second;
  StringRef owner = field.split("->").first;
  if (prog.isAppClass && prog.isAppClass(owner) && initialized.insert(owner).second && prog.method) {
    // Run the class initializer once.
    if (func::FuncOp clinit = prog.method((owner + "-><clinit>()V").str()))
      if (!call(clinit, {}, depth + 1))
        return std::nullopt;
    it = statics.find(field);
    if (it != statics.end())
      return it->second;
  }
  if (prog.staticInitial)
    if (Attribute a = prog.staticInitial(field)) {
      IVal v;
      if (auto i = dyn_cast<IntegerAttr>(a))
        v = IVal::integer(i.getValue().getSExtValue(), i.getType().isInteger(64) ? 64 : 32);
      else if (auto f = dyn_cast<FloatAttr>(a))
        v = IVal::fp(f.getValueAsDouble(), f.getType().isF32() ? 32 : 64);
      else if (auto s = dyn_cast<StringAttr>(a))
        v = IVal::object(makeString(toU16(s.getValue())));
      else if (auto b = dyn_cast<BoolAttr>(a))
        v = IVal::integer(b.getValue(), 32);
      else if (isa<UnitAttr>(a))
        v = IVal::object(nullptr);
      else
        return std::nullopt;
      statics[field] = v;
      return v;
    }
  StringRef desc = field.rsplit(':').second;
  if (prog.isAppClass && prog.isAppClass(owner))
    return zeroOf(desc);
  if (owner == "Ljava/nio/charset/StandardCharsets;") {
    StringRef n = field.split("->").second.split(':').first;
    std::string cs = n == "UTF_8" ? "UTF-8" : n == "ISO_8859_1" ? "ISO-8859-1" : n == "US_ASCII" ? "US-ASCII" : "";
    if (!cs.empty())
      return IVal::object(makeOpaque("Ljava/nio/charset/Charset;", cs));
  }
  return std::nullopt;
}

std::optional<IVal> Interpreter::library(StringRef m, ArrayRef<IVal> a, bool &handled) {
  handled = true;
  auto str = [&](unsigned i) -> Obj * {
    return i < a.size() && a[i].kind == IVal::Ref && a[i].ref && a[i].ref->kind == Obj::String ? a[i].ref.get() : nullptr;
  };
  auto bld = [&](unsigned i) -> Obj * {
    return i < a.size() && a[i].kind == IVal::Ref && a[i].ref && a[i].ref->kind == Obj::Builder ? a[i].ref.get() : nullptr;
  };
  auto arr = [&](unsigned i) -> Obj * {
    return i < a.size() && a[i].kind == IVal::Ref && a[i].ref && a[i].ref->kind == Obj::Array ? a[i].ref.get() : nullptr;
  };
  auto I = [&](unsigned i) { return i < a.size() ? a[i].i : 0; };
  auto retStr = [&](std::u16string s) { return IVal::object(makeString(std::move(s))); };
  auto charsOf = [&](Obj *o) {
    std::u16string s;
    for (const IVal &e : o->elems) s += char16_t(e.i);
    return s;
  };
  // Strings.
  if (m == "Ljava/lang/String;-><init>([C)V" && str(0) && arr(1)) { str(0)->s = charsOf(arr(1)); return IVal(); }
  if (m == "Ljava/lang/String;-><init>([CII)V" && str(0) && arr(1)) {
    std::u16string all = charsOf(arr(1));
    if (I(2) < 0 || I(3) < 0 || size_t(I(2) + I(3)) > all.size()) return std::nullopt;
    str(0)->s = all.substr(size_t(I(2)), size_t(I(3)));
    return IVal();
  }
  if ((m == "Ljava/lang/String;-><init>([B)V" || m == "Ljava/lang/String;-><init>([BLjava/lang/String;)V") && str(0) && arr(1)) {
    std::vector<uint8_t> bytes;
    for (const IVal &e : arr(1)->elems) bytes.push_back(uint8_t(e.i));
    if (m == "Ljava/lang/String;-><init>([BLjava/lang/String;)V") {
      if (!str(2)) return std::nullopt;
      auto d = decodeCharset(toUtf8(str(2)->s), bytes);
      if (!d) return std::nullopt;
      str(0)->s = *d;
    } else {
      str(0)->s = decodeUtf8(bytes); // Android's default charset
    }
    return IVal();
  }
  if (m == "Ljava/lang/String;->length()I" && str(0)) return IVal::integer(int64_t(str(0)->s.size()), 32);
  if (m == "Ljava/lang/String;->charAt(I)C" && str(0)) {
    if (I(1) < 0 || size_t(I(1)) >= str(0)->s.size()) return std::nullopt;
    return IVal::integer(str(0)->s[size_t(I(1))], 32);
  }
  if (m == "Ljava/lang/String;->toCharArray()[C" && str(0)) {
    auto o = std::make_shared<Obj>();
    o->kind = Obj::Array;
    o->desc = "C";
    for (char16_t c : str(0)->s) o->elems.push_back(IVal::integer(c, 32));
    return IVal::object(o);
  }
  if (m == "Ljava/lang/String;->getBytes()[B" && str(0)) {
    std::string u = toUtf8(str(0)->s);
    auto o = std::make_shared<Obj>();
    o->kind = Obj::Array;
    o->desc = "B";
    for (char c : u) o->elems.push_back(IVal::integer(int8_t(c), 32));
    return IVal::object(o);
  }
  if ((m == "Ljava/lang/String;->intern()Ljava/lang/String;" || m == "Ljava/lang/String;->toString()Ljava/lang/String;") && str(0)) return a[0];
  if (m == "Ljava/lang/String;->concat(Ljava/lang/String;)Ljava/lang/String;" && str(0) && str(1)) return retStr(str(0)->s + str(1)->s);
  if (m == "Ljava/lang/String;->substring(I)Ljava/lang/String;" && str(0)) {
    if (I(1) < 0 || size_t(I(1)) > str(0)->s.size()) return std::nullopt;
    return retStr(str(0)->s.substr(size_t(I(1))));
  }
  if (m == "Ljava/lang/String;->substring(II)Ljava/lang/String;" && str(0)) {
    if (I(1) < 0 || I(2) < I(1) || size_t(I(2)) > str(0)->s.size()) return std::nullopt;
    return retStr(str(0)->s.substr(size_t(I(1)), size_t(I(2) - I(1))));
  }
  if (m == "Ljava/lang/String;->valueOf([C)Ljava/lang/String;" && arr(0)) return retStr(charsOf(arr(0)));
  if (m == "Ljava/lang/String;->valueOf(C)Ljava/lang/String;") return retStr(std::u16string(1, char16_t(I(0))));
  if (m == "Ljava/lang/String;->valueOf(I)Ljava/lang/String;") return retStr(toU16(std::to_string(int32_t(I(0)))));
  if (m == "Ljava/lang/String;->hashCode()I" && str(0)) {
    int32_t h = 0;
    for (char16_t c : str(0)->s) h = int32_t(uint32_t(h) * 31u + c);
    return IVal::integer(h, 32);
  }
  if (m == "Ljava/lang/String;->equals(Ljava/lang/Object;)Z" && str(0))
    return IVal::integer(str(1) && str(1)->s == str(0)->s, 32);
  // StringBuilder.
  if ((m == "Ljava/lang/StringBuilder;-><init>()V" || m == "Ljava/lang/StringBuilder;-><init>(I)V") && bld(0)) return IVal();
  if (m == "Ljava/lang/StringBuilder;-><init>(Ljava/lang/String;)V" && bld(0) && str(1)) { bld(0)->s = str(1)->s; return IVal(); }
  if (m == "Ljava/lang/StringBuilder;->append(C)Ljava/lang/StringBuilder;" && bld(0)) { bld(0)->s += char16_t(I(1)); return a[0]; }
  if (m == "Ljava/lang/StringBuilder;->append(I)Ljava/lang/StringBuilder;" && bld(0)) { bld(0)->s += toU16(std::to_string(int32_t(I(1)))); return a[0]; }
  if (m == "Ljava/lang/StringBuilder;->append(Ljava/lang/String;)Ljava/lang/StringBuilder;" && bld(0)) {
    if (a[1].kind == IVal::Ref && !a[1].ref) bld(0)->s += u"null";
    else if (str(1)) bld(0)->s += str(1)->s;
    else return std::nullopt;
    return a[0];
  }
  if (m == "Ljava/lang/StringBuilder;->toString()Ljava/lang/String;" && bld(0)) return retStr(bld(0)->s);
  if (m == "Ljava/lang/StringBuilder;->length()I" && bld(0)) return IVal::integer(int64_t(bld(0)->s.size()), 32);
  if (m == "Ljava/lang/StringBuilder;->reverse()Ljava/lang/StringBuilder;" && bld(0)) {
    std::reverse(bld(0)->s.begin(), bld(0)->s.end());
    return a[0];
  }
  if (m == "Ljava/lang/StringBuilder;->charAt(I)C" && bld(0)) {
    if (I(1) < 0 || size_t(I(1)) >= bld(0)->s.size()) return std::nullopt;
    return IVal::integer(bld(0)->s[size_t(I(1))], 32);
  }
  if (m == "Ljava/lang/Object;-><init>()V") return IVal();
  // --- Library models used by string decryptors ------------------------
  auto bytesOf = [&](unsigned i) -> std::optional<std::vector<uint8_t>> {
    Obj *a = arr(i);
    if (!a) return std::nullopt;
    std::vector<uint8_t> b;
    for (const IVal &e : a->elems) b.push_back(uint8_t(e.i));
    return b;
  };
  auto opq = [&](unsigned i, StringRef cls) -> Obj * {
    return i < a.size() && a[i].kind == IVal::Ref && a[i].ref && a[i].ref->kind == Obj::Opaque &&
                   a[i].ref->desc == cls ? a[i].ref.get() : nullptr;
  };
  auto retBytes = [&](const std::vector<uint8_t> &b) { return IVal::object(makeByteArray(b)); };
  auto charsetName = [&](unsigned i) -> std::optional<std::string> {
    if (Obj *s = str(i)) return toUtf8(s->s);
    if (Obj *c = opq(i, "Ljava/nio/charset/Charset;")) return c->text;
    return std::nullopt;
  };
  // Strings with charsets.
  if ((m == "Ljava/lang/String;-><init>([BLjava/lang/String;)V" ||
       m == "Ljava/lang/String;-><init>([BLjava/nio/charset/Charset;)V") && str(0)) {
    auto b = bytesOf(1);
    auto cs = charsetName(2);
    if (!b || !cs) return std::nullopt;
    auto d = decodeCharset(*cs, *b);
    if (!d) return std::nullopt;
    str(0)->s = *d;
    return IVal();
  }
  if ((m == "Ljava/lang/String;->getBytes(Ljava/lang/String;)[B" ||
       m == "Ljava/lang/String;->getBytes(Ljava/nio/charset/Charset;)[B") && str(0)) {
    auto cs = charsetName(1);
    if (!cs) return std::nullopt;
    auto e = encodeCharset(*cs, str(0)->s);
    if (!e) return std::nullopt;
    return retBytes(*e);
  }
  if (m == "Ljava/nio/charset/Charset;->forName(Ljava/lang/String;)Ljava/nio/charset/Charset;" && str(0))
    return IVal::object(makeOpaque("Ljava/nio/charset/Charset;", toUtf8(str(0)->s)));
  // Base64 (android.util and java.util).
  if ((m == "Landroid/util/Base64;->decode(Ljava/lang/String;I)[B" && str(0)) ||
      (m == "Landroid/util/Base64;->decode([BI)[B" && arr(0))) {
    std::string in = str(0) ? toUtf8(str(0)->s) : [&] { auto b = bytesOf(0); return std::string(b->begin(), b->end()); }();
    auto d = base64Decode(in);
    if (!d) return std::nullopt;
    return retBytes(*d);
  }
  if ((m == "Landroid/util/Base64;->encodeToString([BI)Ljava/lang/String;" ||
       m == "Landroid/util/Base64;->encode([BI)[B") && arr(0)) {
    int64_t flags = I(1);
    std::string e = base64Encode(*bytesOf(0), flags & 8, !(flags & 1));
    if (!(flags & 2) && !e.empty()) { // DEFAULT wraps at 76 columns and ends with a newline
      std::string w;
      for (size_t i = 0; i < e.size(); i += 76) w += e.substr(i, 76) + ((flags & 4) ? "\r\n" : "\n");
      e = w;
    }
    if (m.ends_with("String;")) return retStr(toU16(e));
    return retBytes(std::vector<uint8_t>(e.begin(), e.end()));
  }
  if (m == "Ljava/util/Base64;->getDecoder()Ljava/util/Base64$Decoder;")
    return IVal::object(makeOpaque("Ljava/util/Base64$Decoder;", "basic"));
  if (m == "Ljava/util/Base64;->getUrlDecoder()Ljava/util/Base64$Decoder;")
    return IVal::object(makeOpaque("Ljava/util/Base64$Decoder;", "url"));
  if (m == "Ljava/util/Base64;->getMimeDecoder()Ljava/util/Base64$Decoder;")
    return IVal::object(makeOpaque("Ljava/util/Base64$Decoder;", "mime"));
  if (m == "Ljava/util/Base64;->getEncoder()Ljava/util/Base64$Encoder;" ||
      m == "Ljava/util/Base64;->getUrlEncoder()Ljava/util/Base64$Encoder;")
    return IVal::object(makeOpaque("Ljava/util/Base64$Encoder;", m.contains("Url") ? "url" : ""));
  if (Obj *dec = opq(0, "Ljava/util/Base64$Decoder;");
      dec && (m == "Ljava/util/Base64$Decoder;->decode(Ljava/lang/String;)[B" || m == "Ljava/util/Base64$Decoder;->decode([B)[B")) {
    std::string in = str(1) ? toUtf8(str(1)->s) : [&] { auto b = bytesOf(1); return b ? std::string(b->begin(), b->end()) : std::string("!"); }();
    auto d = base64Decode(in, dec->text != "mime", dec->text == "url");
    if (!d) return std::nullopt;
    return retBytes(*d);
  }
  if (Obj *enc = opq(0, "Ljava/util/Base64$Encoder;");
      enc && (m == "Ljava/util/Base64$Encoder;->encodeToString([B)Ljava/lang/String;" || m == "Ljava/util/Base64$Encoder;->encode([B)[B")) {
    auto b = bytesOf(1);
    if (!b) return std::nullopt;
    std::string e = base64Encode(*b, enc->text == "url", true);
    if (m.ends_with("String;")) return retStr(toU16(e));
    return retBytes(std::vector<uint8_t>(e.begin(), e.end()));
  }
  // javax.crypto: AES (ECB/CBC, PKCS5Padding or NoPadding).
  if (Obj *k = opq(0, "Ljavax/crypto/spec/SecretKeySpec;"); k && m == "Ljavax/crypto/spec/SecretKeySpec;-><init>([BLjava/lang/String;)V") {
    auto b = bytesOf(1);
    if (!b || !str(2)) return std::nullopt;
    k->bytes = *b;
    k->text = toUtf8(str(2)->s);
    return IVal();
  }
  if (Obj *iv = opq(0, "Ljavax/crypto/spec/IvParameterSpec;"); iv && m == "Ljavax/crypto/spec/IvParameterSpec;-><init>([B)V") {
    auto b = bytesOf(1);
    if (!b) return std::nullopt;
    iv->bytes = *b;
    return IVal();
  }
  if (m == "Ljavax/crypto/Cipher;->getInstance(Ljava/lang/String;)Ljavax/crypto/Cipher;" && str(0))
    return IVal::object(makeOpaque("Ljavax/crypto/Cipher;", toUtf8(str(0)->s)));
  if (Obj *c = opq(0, "Ljavax/crypto/Cipher;")) {
    if (m == "Ljavax/crypto/Cipher;->init(ILjava/security/Key;)V" ||
        m == "Ljavax/crypto/Cipher;->init(ILjava/security/Key;Ljava/security/spec/AlgorithmParameterSpec;)V") {
      Obj *k = opq(2, "Ljavax/crypto/spec/SecretKeySpec;");
      if (!k || (I(1) != 1 && I(1) != 2)) return std::nullopt;
      c->mode = int(I(1));
      c->bytes = k->bytes;
      c->bytes2.clear();
      if (a.size() > 3) {
        Obj *iv = opq(3, "Ljavax/crypto/spec/IvParameterSpec;");
        if (!iv) return std::nullopt;
        c->bytes2 = iv->bytes;
      }
      return IVal();
    }
    if (m == "Ljavax/crypto/Cipher;->doFinal([B)[B") {
      auto in = bytesOf(1);
      if (!in || !c->mode) return std::nullopt;
      // "AES", "AES/ECB/PKCS5Padding", "AES/CBC/NoPadding", ...
      SmallVector<StringRef> parts;
      StringRef(c->text).split(parts, '/');
      if (parts.empty() || !parts[0].equals_insensitive("AES")) return std::nullopt;
      StringRef modeS = parts.size() > 1 ? parts[1] : "ECB", padS = parts.size() > 2 ? parts[2] : "PKCS5Padding";
      aes::Mode mode;
      if (modeS.equals_insensitive("ECB")) mode = aes::Mode::ECB;
      else if (modeS.equals_insensitive("CBC")) mode = aes::Mode::CBC;
      else return std::nullopt;
      bool pad = padS.equals_insensitive("PKCS5Padding") || padS.equals_insensitive("PKCS7Padding");
      if (!pad && !padS.equals_insensitive("NoPadding")) return std::nullopt;
      auto out = aes::crypt(c->mode == 1, mode, pad, c->bytes, c->bytes2, *in);
      if (!out) return std::nullopt;
      return retBytes(*out);
    }
  }
  // java.security.MessageDigest: MD5, SHA-1, SHA-256.
  if (m == "Ljava/security/MessageDigest;->getInstance(Ljava/lang/String;)Ljava/security/MessageDigest;" && str(0)) {
    std::string alg = StringRef(toUtf8(str(0)->s)).upper();
    if (alg != "MD5" && alg != "SHA-1" && alg != "SHA1" && alg != "SHA-256" && alg != "SHA256") return std::nullopt;
    return IVal::object(makeOpaque("Ljava/security/MessageDigest;", alg));
  }
  if (Obj *md = opq(0, "Ljava/security/MessageDigest;")) {
    auto finish = [&]() {
      std::vector<uint8_t> out;
      ArrayRef<uint8_t> data(md->bytes);
      if (md->text == "MD5") {
        llvm::MD5 h; h.update(data); llvm::MD5::MD5Result r; h.final(r);
        out.assign(r.begin(), r.end());
      } else if (md->text == "SHA-256" || md->text == "SHA256") {
        auto r = llvm::SHA256::hash(data); out.assign(r.begin(), r.end());
      } else {
        auto r = llvm::SHA1::hash(data); out.assign(r.begin(), r.end());
      }
      md->bytes.clear();
      return out;
    };
    if (m == "Ljava/security/MessageDigest;->update([B)V") {
      auto b = bytesOf(1);
      if (!b) return std::nullopt;
      md->bytes.insert(md->bytes.end(), b->begin(), b->end());
      return IVal();
    }
    if (m == "Ljava/security/MessageDigest;->digest()[B") return retBytes(finish());
    if (m == "Ljava/security/MessageDigest;->digest([B)[B") {
      auto b = bytesOf(1);
      if (!b) return std::nullopt;
      md->bytes.insert(md->bytes.end(), b->begin(), b->end());
      return retBytes(finish());
    }
  }
  // Small helpers decryptors use.
  if (m == "Ljava/lang/Integer;->parseInt(Ljava/lang/String;)I" || m == "Ljava/lang/Integer;->parseInt(Ljava/lang/String;I)I") {
    if (!str(0)) return std::nullopt;
    long long v;
    std::string t = toUtf8(str(0)->s);
    unsigned radix = a.size() > 1 ? unsigned(I(1)) : 10;
    if (t.empty() || StringRef(t).getAsInteger(radix, v) || v < INT32_MIN || v > INT32_MAX) return std::nullopt;
    return IVal::integer(v, 32);
  }
  if (m == "Ljava/lang/Integer;->toString(I)Ljava/lang/String;") return retStr(toU16(std::to_string(int32_t(I(0)))));
  if (m == "Ljava/lang/String;->replace(CC)Ljava/lang/String;" && str(0)) {
    std::u16string t = str(0)->s;
    for (char16_t &ch : t) if (ch == char16_t(I(1))) ch = char16_t(I(2));
    return retStr(t);
  }
  if (m == "Ljava/lang/String;->isEmpty()Z" && str(0)) return IVal::integer(str(0)->s.empty(), 32);
  if (m == "Ljava/lang/StringBuilder;->insert(IC)Ljava/lang/StringBuilder;" && bld(0)) {
    if (I(1) < 0 || size_t(I(1)) > bld(0)->s.size()) return std::nullopt;
    bld(0)->s.insert(size_t(I(1)), 1, char16_t(I(2)));
    return a[0];
  }
  if (m == "Ljava/lang/StringBuilder;->setCharAt(IC)V" && bld(0)) {
    if (I(1) < 0 || size_t(I(1)) >= bld(0)->s.size()) return std::nullopt;
    bld(0)->s[size_t(I(1))] = char16_t(I(2));
    return IVal();
  }
  if (m == "Ljava/lang/Math;->abs(I)I") return IVal::integer(I(0) < 0 ? -I(0) : I(0), 32);
  handled = false;
  return std::nullopt;
}

std::optional<IVal> Interpreter::evalOp(Operation *op, llvm::DenseMap<Value, IVal> &env) {
  auto in = [&](unsigned i) -> std::optional<IVal> {
    auto it = env.find(op->getOperand(i));
    if (it == env.end())
      return std::nullopt;
    return it->second;
  };
  auto bitsOf = [](Type t) -> unsigned { return t.isIntOrFloat() ? t.getIntOrFloatBitWidth() : 32; };
  unsigned w = op->getNumResults() ? bitsOf(op->getResult(0).getType()) : 32;
  auto intBin = [&](auto fn) -> std::optional<IVal> {
    auto a = in(0), b = in(1);
    if (!a || !b || a->kind != IVal::Int || b->kind != IVal::Int) return std::nullopt;
    return IVal::integer(fn(uint64_t(a->i), uint64_t(b->i), a->i, b->i), w);
  };
  auto fBin = [&](auto fn) -> std::optional<IVal> {
    auto a = in(0), b = in(1);
    if (!a || !b || a->kind != IVal::Float || b->kind != IVal::Float) return std::nullopt;
    return IVal::fp(fn(a->d, b->d), w);
  };
  auto mask = [&](uint64_t v) { return w >= 64 ? v : v & ((1ull << w) - 1); };
  return llvm::TypeSwitch<Operation *, std::optional<IVal>>(op)
      .Case([&](arith::ConstantOp c) -> std::optional<IVal> {
        if (auto i = dyn_cast<IntegerAttr>(c.getValue())) return IVal::integer(i.getValue().getSExtValue(), w);
        if (auto f = dyn_cast<FloatAttr>(c.getValue())) return IVal::fp(f.getValueAsDouble(), w);
        return std::nullopt;
      })
      .Case([&](arith::AddIOp) { return intBin([](uint64_t a, uint64_t b, int64_t, int64_t) { return int64_t(a + b); }); })
      .Case([&](arith::SubIOp) { return intBin([](uint64_t a, uint64_t b, int64_t, int64_t) { return int64_t(a - b); }); })
      .Case([&](arith::MulIOp) { return intBin([](uint64_t a, uint64_t b, int64_t, int64_t) { return int64_t(a * b); }); })
      .Case([&](arith::AndIOp) { return intBin([](uint64_t a, uint64_t b, int64_t, int64_t) { return int64_t(a & b); }); })
      .Case([&](arith::OrIOp) { return intBin([](uint64_t a, uint64_t b, int64_t, int64_t) { return int64_t(a | b); }); })
      .Case([&](arith::XOrIOp) { return intBin([](uint64_t a, uint64_t b, int64_t, int64_t) { return int64_t(a ^ b); }); })
      .Case([&](arith::ShLIOp) { return intBin([&](uint64_t a, uint64_t b, int64_t, int64_t) { return b >= w ? int64_t(0) : int64_t(a << b); }); })
      .Case([&](arith::ShRSIOp) { return intBin([&](uint64_t, uint64_t b, int64_t a, int64_t) { return a >> std::min<uint64_t>(b, 63); }); })
      .Case([&](arith::ShRUIOp) { return intBin([&](uint64_t a, uint64_t b, int64_t, int64_t) { return b >= w ? int64_t(0) : int64_t(mask(a) >> b); }); })
      .Case([&](arith::DivSIOp) -> std::optional<IVal> {
        auto a = in(0), b = in(1);
        if (!a || !b || b->i == 0 || (b->i == -1)) return std::nullopt;
        return IVal::integer(a->i / b->i, w);
      })
      .Case([&](arith::RemSIOp) -> std::optional<IVal> {
        auto a = in(0), b = in(1);
        if (!a || !b || b->i == 0 || (b->i == -1)) return std::nullopt;
        return IVal::integer(a->i % b->i, w);
      })
      .Case([&](arith::CmpIOp c) -> std::optional<IVal> {
        auto a = in(0), b = in(1);
        if (!a || !b || a->kind != IVal::Int || b->kind != IVal::Int) return std::nullopt;
        unsigned bw = bitsOf(c.getLhs().getType());
        uint64_t m = bw >= 64 ? ~0ull : (1ull << bw) - 1;
        uint64_t ua = uint64_t(a->i) & m, ub = uint64_t(b->i) & m;
        bool r = false;
        switch (c.getPredicate()) {
        case arith::CmpIPredicate::eq: r = a->i == b->i; break;
        case arith::CmpIPredicate::ne: r = a->i != b->i; break;
        case arith::CmpIPredicate::slt: r = a->i < b->i; break;
        case arith::CmpIPredicate::sle: r = a->i <= b->i; break;
        case arith::CmpIPredicate::sgt: r = a->i > b->i; break;
        case arith::CmpIPredicate::sge: r = a->i >= b->i; break;
        case arith::CmpIPredicate::ult: r = ua < ub; break;
        case arith::CmpIPredicate::ule: r = ua <= ub; break;
        case arith::CmpIPredicate::ugt: r = ua > ub; break;
        case arith::CmpIPredicate::uge: r = ua >= ub; break;
        }
        return IVal::integer(r, 1);
      })
      .Case([&](arith::SelectOp) -> std::optional<IVal> {
        auto c = in(0);
        if (!c) return std::nullopt;
        return c->i ? in(1) : in(2);
      })
      .Case([&](arith::ExtSIOp) -> std::optional<IVal> { auto a = in(0); if (!a) return std::nullopt; return IVal::integer(a->i, w); })
      .Case([&](arith::ExtUIOp o) -> std::optional<IVal> {
        auto a = in(0);
        if (!a) return std::nullopt;
        unsigned iw = bitsOf(o.getIn().getType());
        return IVal::integer(int64_t(uint64_t(a->i) & (iw >= 64 ? ~0ull : (1ull << iw) - 1)), w);
      })
      .Case([&](arith::TruncIOp) -> std::optional<IVal> { auto a = in(0); if (!a) return std::nullopt; return IVal::integer(a->i, w); })
      .Case([&](arith::SIToFPOp) -> std::optional<IVal> { auto a = in(0); if (!a) return std::nullopt; return IVal::fp(double(a->i), w); })
      .Case([&](arith::ExtFOp) -> std::optional<IVal> { auto a = in(0); if (!a) return std::nullopt; return IVal::fp(a->d, w); })
      .Case([&](arith::TruncFOp) -> std::optional<IVal> { auto a = in(0); if (!a) return std::nullopt; return IVal::fp(a->d, w); })
      .Case([&](arith::AddFOp) { return fBin([](double a, double b) { return a + b; }); })
      .Case([&](arith::SubFOp) { return fBin([](double a, double b) { return a - b; }); })
      .Case([&](arith::MulFOp) { return fBin([](double a, double b) { return a * b; }); })
      .Case([&](arith::DivFOp) { return fBin([](double a, double b) { return a / b; }); })
      .Case([&](arith::RemFOp) { return fBin([](double a, double b) { return std::fmod(a, b); }); })
      .Case([&](arith::NegFOp) -> std::optional<IVal> { auto a = in(0); if (!a) return std::nullopt; return IVal::fp(-a->d, w); })
      .Case([&](arith::BitcastOp o) -> std::optional<IVal> {
        auto a = in(0);
        if (!a) return std::nullopt;
        if (a->kind == IVal::Int) {
          if (w == 32) { uint32_t b = uint32_t(a->i); float f; memcpy(&f, &b, 4); return IVal::fp(f, 32); }
          double d; memcpy(&d, &a->i, 8); return IVal::fp(d, 64);
        }
        if (w == 32) { float f = float(a->d); uint32_t b; memcpy(&b, &f, 4); return IVal::integer(int32_t(b), 32); }
        int64_t b; memcpy(&b, &a->d, 8); return IVal::integer(b, 64);
      })
      .Case([&](FToIOp) -> std::optional<IVal> { auto a = in(0); if (!a) return std::nullopt; return IVal::integer(javaFToI(a->d, w), w); })
      .Case([&](CmpOp c) -> std::optional<IVal> {
        auto a = in(0), b = in(1);
        if (!a || !b) return std::nullopt;
        if (a->kind == IVal::Int) return IVal::integer(a->i < b->i ? -1 : a->i > b->i ? 1 : 0, 32);
        int v = a->d < b->d ? -1 : a->d > b->d ? 1 : a->d == b->d ? 0 : c.getNanGreater() ? 1 : -1;
        return IVal::integer(v, 32);
      })
      .Case([&](NullOp) { return IVal::object(nullptr); })
      .Case([&](RefEqOp) -> std::optional<IVal> {
        auto a = in(0), b = in(1);
        if (!a || !b) return std::nullopt;
        return IVal::integer(a->ref == b->ref, 1);
      })
      .Case([&](ConstStringOp c) { return IVal::object(makeString(toU16(c.getValue()))); })
      .Default([](Operation *) { return std::nullopt; });
}

std::optional<IVal> Interpreter::call(func::FuncOp f, ArrayRef<IVal> args, unsigned depth) {
  if (depth > 16 || f.getBody().empty())
    return std::nullopt;
  llvm::DenseMap<Value, IVal> env;
  Block *b = &f.getBody().front();
  if (b->getNumArguments() != args.size())
    return std::nullopt;
  for (unsigned i = 0; i < args.size(); ++i)
    env[b->getArgument(i)] = args[i];
  auto get = [&](Value v) -> std::optional<IVal> {
    auto it = env.find(v);
    if (it == env.end()) return std::nullopt;
    return it->second;
  };
  auto jump = [&](Block *to, ValueRange ops) -> bool {
    SmallVector<IVal> vals;
    for (Value o : ops) {
      auto v = get(o);
      if (!v) return false;
      vals.push_back(*v);
    }
    for (unsigned i = 0; i < vals.size(); ++i)
      env[to->getArgument(i)] = vals[i];
    b = to;
    return true;
  };
  auto arrayOf = [&](Value v) -> Obj * {
    auto x = get(v);
    return x && x->kind == IVal::Ref && x->ref && x->ref->kind == Obj::Array ? x->ref.get() : nullptr;
  };
  while (true) {
    Block *next = nullptr;
    for (Operation &op : *b) {
      if (++steps > budget)
        return std::nullopt;
      // Throwing ops: no exception is ever produced (failure instead).
      auto setExcNull = [&]() {
        if (op.hasAttr("in_try")) env[op.getResults().back()] = IVal::object(nullptr);
      };
      if (auto r = dyn_cast<ReturnOp>(op)) {
        if (!r.getValue()) return IVal();
        return get(r.getValue());
      }
      if (isa<ThrowOp>(op))
        return std::nullopt;
      if (auto br = dyn_cast<cf::BranchOp>(op)) {
        if (!jump(br.getDest(), br.getDestOperands())) return std::nullopt;
        next = b;
        break;
      }
      if (auto br = dyn_cast<cf::CondBranchOp>(op)) {
        auto c = get(br.getCondition());
        if (!c) return std::nullopt;
        if (!(c->i ? jump(br.getTrueDest(), br.getTrueDestOperands()) : jump(br.getFalseDest(), br.getFalseDestOperands())))
          return std::nullopt;
        next = b;
        break;
      }
      if (auto sw = dyn_cast<cf::SwitchOp>(op)) {
        auto v = get(sw.getFlag());
        if (!v) return std::nullopt;
        bool done = false;
        if (auto cases = sw.getCaseValues()) {
          unsigned i = 0;
          for (APInt c : cases->getValues<APInt>()) {
            if (int32_t(c.getZExtValue()) == int32_t(v->i)) {
              if (!jump(sw.getCaseDestinations()[i], sw.getCaseOperands(i))) return std::nullopt;
              done = true;
              break;
            }
            ++i;
          }
        }
        if (!done && !jump(sw.getDefaultDestination(), sw.getDefaultOperands()))
          return std::nullopt;
        next = b;
        break;
      }
      if (auto d = dyn_cast<DispatchOp>(op)) {
        auto e = get(d.getException());
        if (!e || e->ref) return std::nullopt;
        if (!jump(d.getNormal(), d.getNormalOperands())) return std::nullopt;
        next = b;
        break;
      }
      if (auto v = evalOp(&op, env)) {
        env[op.getResult(0)] = *v;
        continue;
      }
      // Objects and calls.
      bool ok = llvm::TypeSwitch<Operation *, bool>(&op)
          .Case([&](DivOp o) {
            auto a = get(o.getLhs()), c = get(o.getRhs());
            if (!a || !c || c->i == 0) return false;
            unsigned w = o.getLhs().getType().getIntOrFloatBitWidth();
            int64_t minv = w == 32 ? INT32_MIN : INT64_MIN;
            int64_t r = c->i == -1 ? (o.getRem() ? 0 : (a->i == minv ? minv : -a->i)) : (o.getRem() ? a->i % c->i : a->i / c->i);
            env[o->getResult(0)] = IVal::integer(r, w);
            setExcNull();
            return true;
          })
          .Case([&](NewArrayOp o) {
            auto n = get(o.getLength());
            if (!n || n->i < 0 || n->i > 1000000) return false;
            auto a = std::make_shared<Obj>();
            a->kind = Obj::Array;
            a->desc = o.getType().drop_front().str();
            a->elems.assign(size_t(n->i), zeroOf(a->desc));
            env[o->getResult(0)] = IVal::object(a);
            setExcNull();
            return true;
          })
          .Case([&](FilledNewArrayOp o) {
            auto a = std::make_shared<Obj>();
            a->kind = Obj::Array;
            a->desc = o.getType().drop_front().str();
            for (Value e : o.getElements()) {
              auto v = get(e);
              if (!v) return false;
              a->elems.push_back(narrow(*v, a->desc));
            }
            env[o->getResult(0)] = IVal::object(a);
            setExcNull();
            return true;
          })
          .Case([&](FillArrayOp o) {
            Obj *a = arrayOf(o.getArray());
            if (!a || a->elems.size() < o.getData().size()) return false;
            for (size_t i = 0; i < o.getData().size(); ++i) {
              int64_t x = o.getData()[i];
              StringRef d = a->desc;
              if (d == "F") { uint32_t bits = uint32_t(x); float fv; memcpy(&fv, &bits, 4); a->elems[i] = IVal::fp(fv, 32); }
              else if (d == "D") { double dv; memcpy(&dv, &x, 8); a->elems[i] = IVal::fp(dv, 64); }
              else a->elems[i] = narrow(IVal::integer(x, d == "J" ? 64 : 32), d);
            }
            setExcNull();
            return true;
          })
          .Case([&](ArrayLengthOp o) {
            Obj *a = arrayOf(o.getArray());
            if (!a) return false;
            env[o->getResult(0)] = IVal::integer(int64_t(a->elems.size()), 32);
            setExcNull();
            return true;
          })
          .Case([&](AloadOp o) {
            Obj *a = arrayOf(o.getArray());
            auto i = get(o.getIndex());
            if (!a || !i || i->i < 0 || size_t(i->i) >= a->elems.size()) return false;
            IVal v = a->elems[size_t(i->i)];
            Type t = o->getResult(0).getType();
            if (t.isF32() && v.kind == IVal::Int) { uint32_t bits = uint32_t(v.i); float fv; memcpy(&fv, &bits, 4); v = IVal::fp(fv, 32); }
            if (t.isInteger(32) && v.kind == IVal::Float) { float fv = float(v.d); uint32_t bits; memcpy(&bits, &fv, 4); v = IVal::integer(int32_t(bits), 32); }
            env[o->getResult(0)] = v;
            setExcNull();
            return true;
          })
          .Case([&](AstoreOp o) {
            Obj *a = arrayOf(o.getArray());
            auto i = get(o.getIndex());
            auto v = get(o.getValue());
            if (!a || !i || !v || i->i < 0 || size_t(i->i) >= a->elems.size()) return false;
            a->elems[size_t(i->i)] = narrow(*v, a->desc);
            setExcNull();
            return true;
          })
          .Case([&](NewOp o) {
            auto x = std::make_shared<Obj>();
            if (o.getType() == "Ljava/lang/String;") x->kind = Obj::String;
            else if (o.getType() == "Ljava/lang/StringBuilder;") x->kind = Obj::Builder;
            else if (o.getType() == "Ljavax/crypto/spec/SecretKeySpec;" ||
                     o.getType() == "Ljavax/crypto/spec/IvParameterSpec;")
              x = makeOpaque(o.getType());
            else return false;
            env[o->getResult(0)] = IVal::object(x);
            setExcNull();
            return true;
          })
          .Case([&](GetStaticOp o) {
            auto v = getStatic(o.getField(), depth);
            if (!v) return false;
            env[o->getResult(0)] = *v;
            setExcNull();
            return true;
          })
          .Case([&](PutStaticOp o) {
            auto v = get(o.getValue());
            StringRef owner = o.getField().split("->").first;
            if (!v || !prog.isAppClass || !prog.isAppClass(owner)) return false;
            statics[o.getField()] = *v;
            setExcNull();
            return true;
          })
          .Case([&](ConstClassOp o) {
            auto x = std::make_shared<Obj>();
            x->kind = Obj::Class;
            x->desc = o.getType().str();
            env[o->getResult(0)] = IVal::object(x);
            setExcNull();
            return true;
          })
          .Case([&](CheckCastOp o) {
            auto v = get(o.getObject());
            if (!v) return false;
            if (v->ref) {
              StringRef t = o.getType();
              bool okc = (v->ref->kind == Obj::String && (t == "Ljava/lang/String;" || t == "Ljava/lang/Object;" || t == "Ljava/lang/CharSequence;")) ||
                         (v->ref->kind == Obj::Array && (t == "[" + v->ref->desc || t == "Ljava/lang/Object;"));
              if (!okc) return false;
            }
            env[o->getResult(0)] = *v;
            setExcNull();
            return true;
          })
          .Case([&](InvokeOp o) {
            SmallVector<IVal> args;
            for (Value a : o.getArgs()) {
              auto v = get(a);
              if (!v) return false;
              args.push_back(*v);
            }
            if (o.getKind() != "static" && (args.empty() || !args[0].ref))
              return false; // null receiver throws
            bool handled;
            std::optional<IVal> r = library(o.getMethod(), args, handled);
            if (!handled) {
              if (o.getKind() != "static" && o.getKind() != "direct")
                return false;
              func::FuncOp callee = prog.method ? prog.method(o.getMethod()) : func::FuncOp();
              if (!callee) return false;
              r = call(callee, args, depth + 1);
            }
            if (!r) return false;
            if (o->getNumResults() > (o.getInTry() ? 1u : 0u))
              env[o->getResult(0)] = *r;
            setExcNull();
            return true;
          })
          .Default([](Operation *) { return false; });
      if (!ok)
        return std::nullopt;
    }
    if (!next)
      return std::nullopt;
  }
}

//===----------------------------------------------------------------------===//
// String decryption
//===----------------------------------------------------------------------===//

/// The value of a call argument if it is built from constants in the
/// caller: literals, and arrays filled with constants before the call.
std::optional<IVal> argValue(Value v, Operation *call, SmallVectorImpl<Operation *> &builders, unsigned depth = 0) {
  if (depth > 4)
    return std::nullopt;
  Operation *def = v.getDefiningOp();
  if (!def)
    return std::nullopt;
  llvm::DenseMap<Value, IVal> env;
  if (isa<arith::ConstantOp, NullOp, ConstStringOp>(def)) {
    ProgramModel none;
    Interpreter tmp(none, 10);
    return tmp.evalOp(def, env);
  }
  if (auto na = dyn_cast<NewArrayOp>(def)) {
    if (na->getBlock() != call->getBlock())
      return std::nullopt;
    APInt n;
    if (!matchPattern(na.getLength(), m_ConstantInt(&n)) || n.getSExtValue() < 0 || n.getSExtValue() > 65536)
      return std::nullopt;
    auto a = std::make_shared<Obj>();
    a->kind = Obj::Array;
    a->desc = na.getType().drop_front().str();
    a->elems.assign(size_t(n.getSExtValue()), zeroOf(a->desc));
    // Every other use must be a fill or a store with constants before the call.
    for (OpOperand &u : na->getResult(0).getUses()) {
      Operation *user = u.getOwner();
      if (user == call)
        continue;
      if (user->getBlock() != call->getBlock() || !user->isBeforeInBlock(call))
        return std::nullopt;
      if (auto fill = dyn_cast<FillArrayOp>(user)) {
        if (fill.getData().size() > a->elems.size()) return std::nullopt;
        for (size_t i = 0; i < fill.getData().size(); ++i) {
          int64_t x = fill.getData()[i];
          a->elems[i] = narrow(IVal::integer(x, a->desc == "J" ? 64 : 32), a->desc);
        }
        builders.push_back(user);
        continue;
      }
      if (auto st = dyn_cast<AstoreOp>(user); st && st.getArray() == na->getResult(0)) {
        APInt idx, val;
        if (!matchPattern(st.getIndex(), m_ConstantInt(&idx)) || !matchPattern(st.getValue(), m_ConstantInt(&val)))
          return std::nullopt;
        if (idx.getSExtValue() < 0 || uint64_t(idx.getSExtValue()) >= a->elems.size()) return std::nullopt;
        a->elems[size_t(idx.getSExtValue())] = narrow(IVal::integer(val.getSExtValue(), 32), a->desc);
        builders.push_back(user);
        continue;
      }
      return std::nullopt;
    }
    builders.push_back(na);
    return IVal::object(a);
  }
  return std::nullopt;
}

/// Erases ops whose results are unused, and array builders left behind.
void eraseIfDead(ArrayRef<Operation *> ops) {
  for (Operation *op : llvm::reverse(ops)) {
    if (isa<FilledNewArrayOp>(op) && op->use_empty() && !op->hasAttr("in_try")) {
      op->erase();
      continue;
    }
    if (auto na = dyn_cast<NewArrayOp>(op)) {
      bool onlyBuilders = llvm::all_of(na->getResult(0).getUsers(), [](Operation *u) { return isa<FillArrayOp, AstoreOp>(u); });
      if (!onlyBuilders)
        continue;
      for (Operation *u : llvm::make_early_inc_range(na->getResult(0).getUsers()))
        if (llvm::all_of(u->getResults(), [](Value r) { return r.use_empty(); }))
          u->erase();
      if (na->use_empty() && llvm::all_of(na->getResults(), [](Value r) { return r.use_empty(); }))
        na->erase();
    }
  }
}

/// Replaces an op's value result with `v` and its exception result (if any)
/// with null, then erases it.
void replaceThrowing(Operation *op, Value v) {
  OpBuilder b(op);
  if (op->hasAttr("in_try"))
    op->getResults().back().replaceAllUsesWith(NullOp::create(b, op->getLoc(), RefType::get(op->getContext())));
  unsigned values = op->getNumResults() - (op->hasAttr("in_try") ? 1 : 0);
  if (v && values)
    op->getResult(0).replaceAllUsesWith(v);
  op->erase();
}

unsigned decryptStrings(func::FuncOp f, ProgramModel &prog, unsigned budget) {
  unsigned n = 0;
  SmallVector<InvokeOp> calls;
  f.walk([&](InvokeOp c) {
    if (c.getKind() == "static" && protoOfMethod(c.getMethod()).ends_with(")Ljava/lang/String;"))
      calls.push_back(c);
  });
  for (InvokeOp c : calls) {
    func::FuncOp callee = prog.method ? prog.method(c.getMethod()) : func::FuncOp();
    if (!callee || callee == f)
      continue;
    SmallVector<IVal> args;
    SmallVector<Operation *> builders;
    bool ok = true;
    for (Value a : c.getArgs()) {
      auto v = argValue(a, c, builders);
      if (!v) { ok = false; break; }
      args.push_back(*v);
    }
    if (!ok)
      continue;
    Interpreter interp(prog, budget);
    auto r = interp.call(callee, args);
    if (!r || r->kind != IVal::Ref || !r->ref || r->ref->kind != Obj::String)
      continue;
    OpBuilder b(c);
    Value s = ConstStringOp::create(b, c.getLoc(), RefType::get(f.getContext()), b.getStringAttr(toUtf8(r->ref->s)));
    s.getDefiningOp()->setAttr("jir.decrypted", b.getStringAttr(c.getMethod()));
    replaceThrowing(c, s);
    eraseIfDead(builders);
    ++n;
  }
  return n;
}

//===----------------------------------------------------------------------===//
// Jump threading
//===----------------------------------------------------------------------===//

/// Every value used outside its block reaches its uses through block
/// arguments (maximal SSA): edges can then be redirected freely.
bool explicitBlockArgs(func::FuncOp f) {
  SmallVector<Value> values;
  for (Block &b : f.getBody()) {
    for (BlockArgument a : b.getArguments())
      values.push_back(a);
    for (Operation &op : b)
      for (Value r : op.getResults())
        values.push_back(r);
  }
  for (Value v : values) {
    Block *def = isa<BlockArgument>(v) ? cast<BlockArgument>(v).getOwner() : v.getDefiningOp()->getBlock();
    // The entry block dominates everything; constants can be used anywhere.
    if (def->isEntryBlock() || (v.getDefiningOp() && v.getDefiningOp()->hasTrait<OpTrait::ConstantLike>()))
      continue;
    SmallVector<OpOperand *> outside;
    for (OpOperand &u : v.getUses())
      if (u.getOwner()->getBlock() != def)
        outside.push_back(&u);
    if (outside.empty())
      continue;
    llvm::SetVector<Block *> liveIn;
    SmallVector<Block *> work;
    for (OpOperand *u : outside)
      work.push_back(u->getOwner()->getBlock());
    bool valid = true;
    while (!work.empty() && valid) {
      Block *x = work.pop_back_val();
      if (x == def || liveIn.contains(x))
        continue;
      if (x->isEntryBlock()) {
        valid = false; // not dominated
        break;
      }
      liveIn.insert(x);
      for (Block *p : x->getPredecessors()) {
        if (!isa<BranchOpInterface>(p->getTerminator()))
          valid = false;
        work.push_back(p);
      }
    }
    if (!valid)
      continue; // this value keeps its direct uses

    llvm::DenseMap<Block *, Value> arg;
    for (Block *x : liveIn)
      arg[x] = x->addArgument(v.getType(), v.getLoc());
    // Uses first: rebuilding terminators below invalidates their operands.
    for (OpOperand *u : outside)
      u->set(arg[u->getOwner()->getBlock()]);
    llvm::SetVector<Operation *> terms;
    for (Block *x : liveIn)
      for (Block *p : x->getPredecessors())
        terms.insert(p->getTerminator());
    for (Operation *term : terms) {
      Block *p = term->getBlock();
      Value in = p == def ? v : arg.lookup(p);
      assert(in && "predecessor of a live-in block is neither def nor live-in");
      auto lists = successorOperandLists(term);
      SmallVector<Block *> dests(term->getSuccessors().begin(), term->getSuccessors().end());
      for (unsigned s = 0; s < dests.size(); ++s)
        if (liveIn.contains(dests[s]))
          lists[s].push_back(in);
      rebuildBranch(term, dests, lists);
    }
  }
  return true;
}

/// Whether some block branches on a value computed from its arguments and
/// receives a constant for one of them (a dispatcher candidate).
bool hasDispatcher(func::FuncOp f) {
  for (Block &b : f.getBody()) {
    if (b.isEntryBlock() || b.getNumArguments() == 0 || !isa<cf::SwitchOp, cf::CondBranchOp>(b.getTerminator()))
      continue;
    for (auto pi = b.pred_begin(); pi != b.pred_end(); ++pi) {
      auto br = dyn_cast<BranchOpInterface>((*pi)->getTerminator());
      if (!br)
        continue;
      SuccessorOperands so = br.getSuccessorOperands(pi.getSuccessorIndex());
      for (unsigned i = so.getProducedOperandCount(); i < so.size(); ++i)
        if (matchPattern(so[i], m_Constant()))
          return true;
    }
  }
  return false;
}

unsigned threadJumps(func::FuncOp f) {
  unsigned n = 0;
  if (!hasDispatcher(f))
    return 0;
  if (!explicitBlockArgs(f))
    return 0;
  if (getenv("KRAFTWERK_DEOBF_DEBUG")) {
    llvm::errs() << "after explicit block args:\n";
    f->print(llvm::errs(), OpPrintingFlags().printGenericOpForm());
    (void)verify(f);
  }
  for (Block &blk : f.getBody()) {
    if (blk.isEntryBlock() || blk.getNumArguments() == 0)
      continue;
    Operation *term = blk.getTerminator();
    if (!isa<cf::SwitchOp, cf::CondBranchOp>(term))
      continue;
    // Only pure computation before the branch, used inside the block.
    bool pure = llvm::all_of(blk.without_terminator(), [&](Operation &op) {
      if (!isPure(&op) || op.getNumRegions())
        return false;
      return llvm::all_of(op.getUsers(), [&](Operation *u) { return u->getBlock() == &blk; });
    });
    // Arguments used outside the block would lose their definition on the
    // threaded path.
    bool argsLocal = llvm::all_of(blk.getArguments(), [&](BlockArgument a) {
      return llvm::all_of(a.getUsers(), [&](Operation *u) { return u->getBlock() == &blk; });
    });
    if (!pure || !argsLocal)
      continue;
    // A dispatcher: the arguments the branch depends on are constant on
    // every incoming edge (a state variable). A loop counter is not, and
    // threading it would only peel iterations.
    {
      llvm::SmallPtrSet<Value, 8> deps;
      SmallVector<Value> work(term->getOperands().take_front(1).begin(), term->getOperands().take_front(1).end());
      while (!work.empty()) {
        Value v = work.pop_back_val();
        if (!deps.insert(v).second)
          continue;
        if (Operation *d = v.getDefiningOp(); d && d->getBlock() == &blk)
          for (Value o : d->getOperands())
            work.push_back(o);
      }
      bool stateLike = true, anyArg = false;
      for (BlockArgument a : blk.getArguments()) {
        if (!deps.count(a))
          continue;
        anyArg = true;
        for (auto pi = blk.pred_begin(); pi != blk.pred_end() && stateLike; ++pi) {
          auto br = dyn_cast<BranchOpInterface>((*pi)->getTerminator());
          if (!br) { stateLike = false; break; }
          SuccessorOperands so = br.getSuccessorOperands(pi.getSuccessorIndex());
          // Produced operands (jir.dispatch's exception) are no constants.
          if (a.getArgNumber() >= so.size() || a.getArgNumber() < so.getProducedOperandCount()) {
            stateLike = false;
            break;
          }
          Value in = so[a.getArgNumber()];
          if (in != a && !matchPattern(in, m_Constant()))
            stateLike = false;
        }
      }
      if (!anyArg || !stateLike)
        continue;
    }
    // Edges are re-collected after each rewrite (rebuilding replaces the
    // predecessor's terminator); edges that cannot be threaded are skipped.
    llvm::DenseSet<std::pair<Operation *, unsigned>> tried;
    while (true) {
    Operation *pt = nullptr;
    unsigned si = 0;
    for (auto pi = blk.pred_begin(); pi != blk.pred_end(); ++pi)
      if (!tried.count({(*pi)->getTerminator(), pi.getSuccessorIndex()})) {
        pt = (*pi)->getTerminator();
        si = pi.getSuccessorIndex();
        break;
      }
    if (!pt)
      break;
    tried.insert({pt, si});
    term = blk.getTerminator(); // may have been rebuilt (self loops)
    {
      auto br = dyn_cast<BranchOpInterface>(pt);
      if (!br || pt->getSuccessor(si) != &blk)
        continue;
      SuccessorOperands so = br.getSuccessorOperands(si);
      if (so.getProducedOperandCount() || so.size() != blk.getNumArguments())
        continue;
      llvm::DenseMap<Value, IVal> env;
      ProgramModel none;
      Interpreter ev(none, 1000);
      for (unsigned i = 0; i < blk.getNumArguments(); ++i) {
        Value in = so[i];
        if (Operation *d = in.getDefiningOp(); d && isa<arith::ConstantOp>(d))
          if (auto v = ev.evalOp(d, env))
            env[blk.getArgument(i)] = *v;
      }
      for (Operation &op : blk.without_terminator()) {
        bool known = llvm::all_of(op.getOperands(), [&](Value o) {
          if (env.count(o)) return true;
          if (auto d = o.getDefiningOp<arith::ConstantOp>())
            if (auto v = ev.evalOp(d, env)) { env[o] = *v; return true; }
          return false;
        });
        if (known)
          if (auto v = ev.evalOp(&op, env))
            env[op.getResult(0)] = *v;
      }
      auto valueOf = [&](Value v) -> std::optional<IVal> {
        if (env.count(v)) return env[v];
        if (auto d = v.getDefiningOp<arith::ConstantOp>()) return ev.evalOp(d, env);
        return std::nullopt;
      };
      Block *target = nullptr;
      OperandRange targetOps = term->getOperands().take_front(0);
      if (auto cb = dyn_cast<cf::CondBranchOp>(term)) {
        auto c = valueOf(cb.getCondition());
        if (!c) continue;
        target = c->i ? cb.getTrueDest() : cb.getFalseDest();
        targetOps = c->i ? cb.getTrueDestOperands() : cb.getFalseDestOperands();
      } else {
        auto sw = cast<cf::SwitchOp>(term);
        auto v = valueOf(sw.getFlag());
        if (!v) continue;
        target = sw.getDefaultDestination();
        targetOps = sw.getDefaultOperands();
        if (auto cases = sw.getCaseValues()) {
          unsigned i = 0;
          for (APInt c : cases->getValues<APInt>()) {
            if (int32_t(c.getZExtValue()) == int32_t(v->i)) {
              target = sw.getCaseDestinations()[i];
              targetOps = sw.getCaseOperands(i);
              break;
            }
            ++i;
          }
        }
      }
      if (target == &blk)
        continue;
      // New operands in terms of the predecessor.
      SmallVector<Value> newOps;
      bool ok = true;
      OpBuilder b(pt);
      for (Value o : targetOps) {
        if (auto a = dyn_cast<BlockArgument>(o); a && a.getOwner() == &blk) {
          newOps.push_back(so[a.getArgNumber()]);
        } else if (o.getDefiningOp() && o.getDefiningOp()->getBlock() == &blk) {
          auto v = valueOf(o);
          if (!v || v->kind == IVal::Ref) { ok = false; break; }
          Type t = o.getType();
          Attribute at = v->kind == IVal::Int ? Attribute(b.getIntegerAttr(t, v->i)) : Attribute(b.getFloatAttr(t, v->d));
          newOps.push_back(arith::ConstantOp::create(b, pt->getLoc(), t, cast<TypedAttr>(at)));
        } else {
          // Defined outside the block: it dominates the block, hence every
          // predecessor of it.
          newOps.push_back(o);
        }
      }
      if (!ok)
        continue;
      auto lists = successorOperandLists(pt);
      SmallVector<Block *> dests(pt->getSuccessors().begin(), pt->getSuccessors().end());
      dests[si] = target;
      lists[si] = newOps;
      rebuildBranch(pt, dests, lists);
      ++n;
      tried.clear(); // terminators were replaced; old keys may be reused
      if (n > 10000)
        return n;
    }
    }
  }
  return n;
}

//===----------------------------------------------------------------------===//
// Opaque predicates and MBA
//===----------------------------------------------------------------------===//

unsigned provePredicates(func::FuncOp f) {
  unsigned n = 0;
#ifdef KRAFTWERK_HAVE_SIMBA
  SmallVector<cf::CondBranchOp> brs;
  f.walk([&](cf::CondBranchOp b) { brs.push_back(b); });
  for (cf::CondBranchOp br : brs) {
    Value c = br.getCondition();
    if (matchPattern(c, m_Constant()))
      continue;
    if (auto v = mba::proveConstantCondition(c)) {
      OpBuilder b(br);
      br.getConditionMutable().assign(arith::ConstantOp::create(b, br.getLoc(), b.getI1Type(), b.getBoolAttr(*v)));
      ++n;
    }
  }
#endif
  return n;
}

//===----------------------------------------------------------------------===//
// Reflection
//===----------------------------------------------------------------------===//

/// A class named by a constant: Class.forName("a.b.C") or C.class.
std::optional<std::string> constClass(Value v) {
  if (auto c = v.getDefiningOp<ConstClassOp>())
    return c.getType().str();
  if (auto inv = v.getDefiningOp<InvokeOp>())
    if (inv.getMethod() == "Ljava/lang/Class;->forName(Ljava/lang/String;)Ljava/lang/Class;")
      if (auto s = inv.getArgs()[0].getDefiningOp<ConstStringOp>()) {
        std::string n = s.getValue().str();
        if (n.empty() || n[0] == '[')
          return std::nullopt;
        for (char &ch : n)
          if (ch == '.') ch = '/';
        return "L" + n + ";";
      }
  if (auto g = v.getDefiningOp<GetStaticOp>()) {
    static const llvm::StringMap<std::string> prims = {
        {"Ljava/lang/Integer;->TYPE:Ljava/lang/Class;", "I"}, {"Ljava/lang/Long;->TYPE:Ljava/lang/Class;", "J"},
        {"Ljava/lang/Boolean;->TYPE:Ljava/lang/Class;", "Z"}, {"Ljava/lang/Byte;->TYPE:Ljava/lang/Class;", "B"},
        {"Ljava/lang/Character;->TYPE:Ljava/lang/Class;", "C"}, {"Ljava/lang/Short;->TYPE:Ljava/lang/Class;", "S"},
        {"Ljava/lang/Float;->TYPE:Ljava/lang/Class;", "F"}, {"Ljava/lang/Double;->TYPE:Ljava/lang/Class;", "D"}};
    auto it = prims.find(g.getField());
    if (it != prims.end())
      return it->second;
  }
  return std::nullopt;
}

/// Elements of an array built in the same block before `use`: new-array of
/// constant length plus one store per index, or filled-new-array.
std::optional<SmallVector<Value>> arrayElements(Value arr, Operation *use, SmallVectorImpl<Operation *> &builders) {
  if (auto fna = arr.getDefiningOp<FilledNewArrayOp>()) {
    builders.push_back(fna);
    return SmallVector<Value>(fna.getElements().begin(), fna.getElements().end());
  }
  auto na = arr.getDefiningOp<NewArrayOp>();
  if (!na || na->getBlock() != use->getBlock())
    return std::nullopt;
  APInt n;
  if (!matchPattern(na.getLength(), m_ConstantInt(&n)) || n.getSExtValue() > 64)
    return std::nullopt;
  SmallVector<Value> elems(size_t(n.getSExtValue()));
  for (Operation *u : na->getResult(0).getUsers()) {
    if (u == use)
      continue;
    auto st = dyn_cast<AstoreOp>(u);
    APInt idx;
    if (!st || st.getArray() != arr || !st->isBeforeInBlock(use) || !matchPattern(st.getIndex(), m_ConstantInt(&idx)) ||
        idx.getSExtValue() < 0 || idx.getSExtValue() >= n.getSExtValue() || elems[size_t(idx.getSExtValue())])
      return std::nullopt;
    elems[size_t(idx.getSExtValue())] = st.getValue();
    builders.push_back(st);
  }
  for (Value e : elems)
    if (!e)
      return std::nullopt;
  builders.push_back(na);
  return elems;
}

const char *boxClass(char p) {
  switch (p) {
  case 'Z': return "Ljava/lang/Boolean;";
  case 'B': return "Ljava/lang/Byte;";
  case 'C': return "Ljava/lang/Character;";
  case 'S': return "Ljava/lang/Short;";
  case 'I': return "Ljava/lang/Integer;";
  case 'J': return "Ljava/lang/Long;";
  case 'F': return "Ljava/lang/Float;";
  case 'D': return "Ljava/lang/Double;";
  }
  return nullptr;
}

unsigned resolveReflection(func::FuncOp f, ProgramModel &prog) {
  unsigned n = 0;
  MLIRContext *ctx = f.getContext();
  SmallVector<InvokeOp> invokes;
  f.walk([&](InvokeOp i) {
    if (!i.getInTry() && (i.getMethod() == "Ljava/lang/reflect/Method;->invoke(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;" ||
                          i.getMethod() == "Ljava/lang/reflect/Constructor;->newInstance([Ljava/lang/Object;)Ljava/lang/Object;"))
      invokes.push_back(i);
  });
  auto resolveMethod = [&](StringRef cls, StringRef name, const std::vector<std::string> &params) -> std::optional<std::string> {
    std::string want = "(";
    for (auto &p : params) want += p;
    want += ")";
    // App code first: the method must exist in the lifted program.
    if (prog.isAppClass && prog.isAppClass(cls) && prog.method) {
      for (const char *ret : {"V", "Z", "I", "J", "Ljava/lang/String;", "Ljava/lang/Object;"}) {
        std::string m = (cls + "->" + name + want + ret).str();
        if (prog.method(m))
          return m;
      }
      return std::nullopt;
    }
    if (prog.framework && cls.starts_with("L"))
      return prog.framework->resolve(cls.drop_front().drop_back(), name, params);
    return std::nullopt;
  };
  for (InvokeOp inv : invokes) {
    bool isCtor = inv.getMethod().contains("Constructor;->newInstance");
    Value lookup = inv.getArgs()[0];
    auto lk = lookup.getDefiningOp<InvokeOp>();
    if (!lk || lk.getInTry())
      continue;
    SmallVector<Operation *> builders;
    std::optional<std::string> cls = constClass(lk.getArgs()[0]);
    if (!cls)
      continue;
    std::string name;
    Value typesArr;
    if (isCtor) {
      if (lk.getMethod() != "Ljava/lang/Class;->getConstructor([Ljava/lang/Class;)Ljava/lang/reflect/Constructor;" &&
          lk.getMethod() != "Ljava/lang/Class;->getDeclaredConstructor([Ljava/lang/Class;)Ljava/lang/reflect/Constructor;")
        continue;
      name = "<init>";
      typesArr = lk.getArgs()[1];
    } else {
      if (lk.getMethod() != "Ljava/lang/Class;->getMethod(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;" &&
          lk.getMethod() != "Ljava/lang/Class;->getDeclaredMethod(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;")
        continue;
      auto s = lk.getArgs()[1].getDefiningOp<ConstStringOp>();
      if (!s)
        continue;
      name = s.getValue().str();
      typesArr = lk.getArgs()[2];
    }
    SmallVector<Operation *> lookupBuilders;
    auto types = arrayElements(typesArr, lk, lookupBuilders);
    if (!types)
      continue;
    std::vector<std::string> params;
    bool ok = true;
    for (Value t : *types) {
      auto d = constClass(t);
      if (!d) { ok = false; break; }
      params.push_back(*d);
    }
    if (!ok)
      continue;
    auto target = resolveMethod(*cls, name, params);
    if (!target)
      continue;
    Value argsArr = isCtor ? inv.getArgs()[1] : inv.getArgs()[2];
    auto args = arrayElements(argsArr, inv, builders);
    if (!args || args->size() != params.size())
      continue;
    std::vector<std::string> ps;
    std::string ret;
    splitProto(protoOfMethod(*target), ps, ret);
    OpBuilder b(inv);
    Location loc = inv.getLoc();
    Type ref = RefType::get(ctx);
    // Arguments: unbox primitives.
    SmallVector<Value> callArgs;
    Value receiver;
    if (isCtor) {
      receiver = NewOp::create(b, loc, TypeRange{ref}, b.getStringAttr(*cls), UnitAttr())->getResult(0);
      callArgs.push_back(receiver);
    } else {
      callArgs.push_back(inv.getArgs()[1]);
    }
    for (size_t i = 0; i < ps.size(); ++i) {
      Value a = (*args)[i];
      if (const char *box = boxClass(ps[i][0])) {
        if (auto vo = a.getDefiningOp<InvokeOp>(); vo && vo.getMethod().contains("->valueOf(") && vo.getMethod().starts_with(box)) {
          a = vo.getArgs()[0];
        } else {
          std::string un = std::string(box) + "->" + (ps[i] == "I" ? "intValue" : ps[i] == "J" ? "longValue" : ps[i] == "Z" ? "booleanValue" :
                           ps[i] == "B" ? "byteValue" : ps[i] == "C" ? "charValue" : ps[i] == "S" ? "shortValue" :
                           ps[i] == "F" ? "floatValue" : "doubleValue") + "()" + ps[i];
          a = InvokeOp::create(b, loc, TypeRange{jirTypeFor(ctx, ps[i])}, b.getStringAttr("virtual"), b.getStringAttr(un), ValueRange{a}, StringAttr(), UnitAttr())->getResult(0);
        }
      }
      callArgs.push_back(a);
    }
    // Static methods: the receiver argument of Method.invoke is ignored.
    bool isStatic = false;
    if (!isCtor && prog.framework) {
      StringRef owner = StringRef(*target).split("->").first;
      if (const ClassPath::Class *c = prog.framework->find(owner.drop_front().drop_back()))
        for (auto &m : c->methods)
          if (m.name == name && StringRef(*target).ends_with(m.descriptor))
            isStatic = m.access & 0x8;
    }
    if (isStatic)
      callArgs.erase(callArgs.begin());
    Type rt = jirTypeFor(ctx, ret);
    SmallVector<Type> rts;
    if (rt)
      rts.push_back(rt);
    StringRef kind = isCtor ? "direct" : isStatic ? "static" : "virtual";
    Operation *call = InvokeOp::create(b, loc, rts, b.getStringAttr(kind), b.getStringAttr(*target), callArgs, StringAttr(), UnitAttr());
    call->setAttr("jir.from_reflection", b.getUnitAttr());
    Value result;
    if (isCtor)
      result = receiver;
    else if (!rt)
      result = NullOp::create(b, loc, ref);
    else if (const char *box = boxClass(ret[0]))
      result = InvokeOp::create(b, loc, TypeRange{ref}, b.getStringAttr("static"),
                                b.getStringAttr(std::string(box) + "->valueOf(" + ret + ")" + box), ValueRange{call->getResult(0)},
                                StringAttr(), UnitAttr())->getResult(0);
    else
      result = call->getResult(0);
    inv->getResult(0).replaceAllUsesWith(result);
    inv->erase();
    eraseIfDead(builders);
    // The lookup chain is dead now (reflective lookups have no other effect
    // we keep; Class.forName's class initialization happens at the call).
    if (lk->use_empty()) {
      Value clsV = lk.getArgs()[0];
      lk->erase();
      eraseIfDead(lookupBuilders);
      if (auto fn = clsV.getDefiningOp<InvokeOp>(); fn && fn->use_empty())
        fn->erase();
    }
    ++n;
  }
  // Class.forName("C") used only as a class constant elsewhere -> C.class.
  return n;
}

//===----------------------------------------------------------------------===//
// Linear-combination normalizer (MBA idioms)
//===----------------------------------------------------------------------===//

/// An integer expression as constant + sum(coef * value). Exact in two's
/// complement: ~y = -y - 1, y << k = y * 2^k, and the identities
/// (a ^ b) + 2 (a & b) = a + b and (a | b) + (a & b) = a + b.
struct LinComb {
  APInt constant;
  SmallVector<std::pair<Value, APInt>> terms;
  unsigned ops = 0; ///< arith ops absorbed
};

void addTerm(LinComb &lc, Value v, const APInt &c) {
  for (auto &[t, k] : lc.terms)
    if (t == v) {
      k += c;
      return;
    }
  lc.terms.push_back({v, c});
}

void collect(Value v, const APInt &sign, LinComb &lc, unsigned depth, Operation *root) {
  APInt k;
  if (matchPattern(v, m_ConstantInt(&k))) {
    lc.constant += sign * k;
    return;
  }
  Operation *d = v.getDefiningOp();
  // Shared subexpressions stay terms (they are computed anyway).
  bool inner = d && (d == root || v.hasOneUse()) && depth < 32;
  if (inner) {
    if (auto a = dyn_cast<arith::AddIOp>(d)) {
      ++lc.ops;
      collect(a.getLhs(), sign, lc, depth + 1, root);
      collect(a.getRhs(), sign, lc, depth + 1, root);
      return;
    }
    if (auto sbt = dyn_cast<arith::SubIOp>(d)) {
      ++lc.ops;
      collect(sbt.getLhs(), sign, lc, depth + 1, root);
      collect(sbt.getRhs(), -sign, lc, depth + 1, root);
      return;
    }
    if (auto m = dyn_cast<arith::MulIOp>(d)) {
      for (unsigned i = 0; i < 2; ++i)
        if (matchPattern(m->getOperand(1 - i), m_ConstantInt(&k))) {
          ++lc.ops;
          collect(m->getOperand(i), sign * k, lc, depth + 1, root);
          return;
        }
    }
    if (auto sh = dyn_cast<arith::ShLIOp>(d); sh && matchPattern(sh.getRhs(), m_ConstantInt(&k)) &&
                                               k.ult(sign.getBitWidth())) {
      ++lc.ops;
      collect(sh.getLhs(), sign.shl(k.getZExtValue()), lc, depth + 1, root);
      return;
    }
    if (auto x = dyn_cast<arith::XOrIOp>(d))
      for (unsigned i = 0; i < 2; ++i)
        if (matchPattern(x->getOperand(1 - i), m_ConstantInt(&k)) && k.isAllOnes()) {
          ++lc.ops;
          lc.constant -= sign;
          collect(x->getOperand(i), -sign, lc, depth + 1, root);
          return;
        }
  }
  addTerm(lc, v, sign);
}

/// Applies the boolean identities on the terms; true if any applied.
bool foldBooleanPairs(LinComb &lc) {
  bool any = false;
  auto ops = [](Value v, auto opTag) -> std::optional<std::pair<Value, Value>> {
    if (auto o = v.getDefiningOp<decltype(opTag)>())
      return std::make_pair(o.getLhs(), o.getRhs());
    return std::nullopt;
  };
  auto same = [](std::pair<Value, Value> p, std::pair<Value, Value> q) {
    return (p.first == q.first && p.second == q.second) || (p.first == q.second && p.second == q.first);
  };
  for (size_t i = 0; i < lc.terms.size(); ++i) {
    auto andOps = ops(lc.terms[i].first, arith::AndIOp());
    if (!andOps || lc.terms[i].second.isZero())
      continue;
    for (size_t j = 0; j < lc.terms.size(); ++j) {
      if (i == j || lc.terms[j].second.isZero())
        continue;
      APInt cj = lc.terms[j].second, ci = lc.terms[i].second;
      auto x = ops(lc.terms[j].first, arith::XOrIOp());
      auto o = ops(lc.terms[j].first, arith::OrIOp());
      if (x && same(*x, *andOps) && ci == cj * 2) {
        lc.terms[i].second = APInt(ci.getBitWidth(), 0);
        lc.terms[j].second = APInt(ci.getBitWidth(), 0);
        addTerm(lc, andOps->first, cj);
        addTerm(lc, andOps->second, cj);
        any = true;
        break;
      }
      if (o && same(*o, *andOps) && ci == cj) {
        lc.terms[i].second = APInt(ci.getBitWidth(), 0);
        lc.terms[j].second = APInt(ci.getBitWidth(), 0);
        addTerm(lc, andOps->first, cj);
        addTerm(lc, andOps->second, cj);
        any = true;
        break;
      }
    }
  }
  return any;
}

unsigned normalizeLinear(func::FuncOp f) {
  unsigned n = 0;
  SmallVector<Operation *> roots;
  f.walk([&](Operation *op) {
    if (!isa<arith::AddIOp, arith::SubIOp>(op) || !isa<IntegerType>(op->getResult(0).getType()))
      return;
    // Roots: not absorbed into a single-use parent sum.
    if (op->getResult(0).hasOneUse() && isa<arith::AddIOp, arith::SubIOp, arith::MulIOp, arith::ShLIOp>(*op->getUsers().begin()))
      return;
    roots.push_back(op);
  });
  for (Operation *root : roots) {
    unsigned w = root->getResult(0).getType().getIntOrFloatBitWidth();
    LinComb lc{APInt(w, 0), {}, 0};
    collect(root->getResult(0), APInt(w, 1), lc, 0, root);
    bool folded = false;
    while (foldBooleanPairs(lc))
      folded = true;
    // Rebuild only when it is smaller: terms + nonzero constant.
    unsigned live = 0, negs = 0, positive = 0;
    for (auto &[v, k] : lc.terms)
      if (!k.isZero()) {
        ++live;
        if (!k.isNegative()) ++positive;
        if (!k.isOne() && !k.isAllOnes()) ++negs;
      }
    unsigned after = (live ? live - 1 : 0) + negs + (!lc.constant.isZero() ? 1 : 0) + (live && !positive ? 1 : 0);
    if (!folded && after >= lc.ops)
      continue;
    OpBuilder b(root);
    Location loc = root->getLoc();
    Type t = root->getResult(0).getType();
    Value acc;
    // Positive terms first, then subtract the negative ones.
    for (int pass = 0; pass < 2; ++pass)
      for (auto &[v, k] : lc.terms) {
        if (k.isZero() || (pass == 0) != !k.isNegative())
          continue;
        APInt mag = k.isNegative() ? -k : k;
        Value term = v;
        if (!mag.isOne())
          term = arith::MulIOp::create(b, loc, v, arith::ConstantOp::create(b, loc, t, b.getIntegerAttr(t, mag)));
        if (!acc)
          acc = k.isNegative() ? Value(arith::SubIOp::create(b, loc, arith::ConstantOp::create(b, loc, t, b.getIntegerAttr(t, 0)), term)) : term;
        else
          acc = k.isNegative() ? Value(arith::SubIOp::create(b, loc, acc, term)) : Value(arith::AddIOp::create(b, loc, acc, term));
      }
    if (!lc.constant.isZero() || !acc) {
      Value c = arith::ConstantOp::create(b, loc, t, b.getIntegerAttr(t, lc.constant));
      acc = acc ? Value(arith::AddIOp::create(b, loc, acc, c)) : c;
    }
    root->getResult(0).replaceAllUsesWith(acc);
    ++n;
  }
  return n;
}

/// Allocations and class constants nobody uses (left by the rewrites).
unsigned eraseDeadAllocations(func::FuncOp f) {
  unsigned n = 0;
  bool changed = true;
  while (changed) {
    changed = false;
    SmallVector<Operation *> dead;
    f.walk([&](Operation *op) {
      if (op->hasAttr("in_try") || !llvm::all_of(op->getResults(), [](Value r) { return r.use_empty(); }))
        return;
      APInt len;
      if (isa<ConstClassOp, FilledNewArrayOp>(op) ||
          (isa<NewArrayOp>(op) && matchPattern(cast<NewArrayOp>(op).getLength(), m_ConstantInt(&len)) && !len.isNegative()))
        dead.push_back(op);
      // Stores into an array that is otherwise unused.
      if (auto na = dyn_cast<NewArrayOp>(op); na && false) (void)na;
    });
    f.walk([&](NewArrayOp na) {
      APInt len;
      if (na.getInTry() || !matchPattern(na.getLength(), m_ConstantInt(&len)) || len.isNegative())
        return;
      if (!na->getResult(0).use_empty() &&
          llvm::all_of(na->getResult(0).getUsers(), [&](Operation *u) {
            auto st = dyn_cast<AstoreOp>(u);
            return (st && st.getArray() == na->getResult(0) && !st.getInTry()) || (isa<FillArrayOp>(u) && !u->hasAttr("in_try"));
          })) {
        for (Operation *u : llvm::make_early_inc_range(na->getResult(0).getUsers()))
          u->erase();
        dead.push_back(na);
      }
    });
    for (Operation *op : dead) {
      op->erase();
      ++n;
      changed = true;
    }
  }
  return n;
}

} // namespace

LogicalResult kraftwerk::dex::deobfuscate(ModuleOp module, ProgramModel &prog, const DeobfuscateOptions &opts,
                                          DeobfuscateStats &stats) {
  SmallVector<func::FuncOp> funcs(module.getOps<func::FuncOp>());
  for (unsigned round = 0; round < opts.maxRounds; ++round) {
    unsigned changed = 0;
    if (failed(simplifyJIR(module)))
      return failure();
    for (func::FuncOp f : funcs) {
      if (opts.strings) {
        unsigned k = decryptStrings(f, prog, opts.stepBudget);
        stats.strings += k;
        changed += k;
      }
      if (opts.reflection) {
        unsigned k = resolveReflection(f, prog);
        stats.reflective += k;
        changed += k;
      }
      if (opts.threading) {
        unsigned k = threadJumps(f);
        stats.threaded += k;
        changed += k;
      }
      if (opts.predicates) {
        unsigned k = provePredicates(f);
        stats.predicates += k;
        changed += k;
      }
      changed += eraseDeadAllocations(f);
      if (opts.mba) {
        unsigned k = normalizeLinear(f);
        stats.mbaSimplified += k;
        changed += k;
      }
    }
#ifdef KRAFTWERK_HAVE_SIMBA
    if (opts.mba) {
      mba::SimplifyStats ms;
      mba::SimplifyOptions mo;
      mo.minNodes = 3;
      // Functions in parallel: SiMBA is thread-safe (per-thread Z3 state).
      PassManager pm(module.getContext());
      pm.addNestedPass<func::FuncOp>(mba::createSimplifyMBAPass(mo, &ms));
      if (failed(pm.run(module)))
        return failure();
      stats.mbaSimplified += ms.simplified;
      changed += ms.simplified;
    }
#endif
    stats.rounds = round + 1;
    if (!changed)
      break;
  }
  return simplifyJIR(module);
}
