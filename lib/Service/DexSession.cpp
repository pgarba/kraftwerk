//===- DexSession.cpp - a loaded DEX/APK for Kraftwerk Studio -------------===//

#include "kraftwerk/Service/DexSession.h"
#include "kraftwerk/Conversion/JIRToC.h"
#include "kraftwerk/Dex/DexFile.h"
#include "kraftwerk/Target/Dalvik/DexImport.h"
#include "kraftwerk/Target/Dalvik/Program.h"

#include "mlir/IR/MLIRContext.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"

#include <cstring>

using namespace kraftwerk;
using namespace kraftwerk::dex;

bool DexSession::looksLikeDex(const std::string &path) {
  auto buf = llvm::MemoryBuffer::getFile(path, false, false);
  if (!buf)
    return false;
  llvm::ArrayRef<uint8_t> d(reinterpret_cast<const uint8_t *>((*buf)->getBufferStart()), (*buf)->getBufferSize());
  if (DexFile::hasDexMagic(d))
    return true;
  if (!ZipArchive::hasZipMagic(d))
    return false;
  auto z = ZipArchive::open(std::vector<uint8_t>(d.begin(), d.end()));
  if (!z) {
    llvm::consumeError(z.takeError());
    return false;
  }
  return z->find("classes.dex") != nullptr;
}

llvm::Expected<std::unique_ptr<DexSession>> DexSession::open(const std::string &path) {
  std::unique_ptr<DexSession> s(new DexSession());
  s->filePath = path;
  s->ctx = std::make_unique<mlir::MLIRContext>();
  s->ctx->disableMultithreading();
  auto p = DexProgram::open(path, *s->ctx);
  if (!p)
    return p.takeError();
  s->prog = std::move(*p);
  for (auto cls : s->prog->dexModule().getOps<ClassOp>()) {
    ClassInfo ci;
    ci.descriptor = cls.getName().str();
    ci.access = cls.getAccess();
    if (auto sup = cls.getSuper())
      ci.super = sup->str();
    if (auto src = cls.getSourceFile())
      ci.source = src->str();
    for (auto f : cls.getBody().getOps<FieldOp>())
      ci.fields.push_back({f.getName().str(), f.getType().str()});
    for (auto m : cls.getBody().getOps<MethodOp>())
      ci.methods.push_back({m.getName().str(), m.getProto().str(), m.getAccess(), !m.getBody().empty()});
    s->classList.push_back(std::move(ci));
  }
  return std::move(s);
}

DexSession::~DexSession() = default;

std::string DexSession::format() const {
  return prog->files().size() == 1 && prog->files()[0].entryName.empty() ? "DEX" : "APK";
}

unsigned DexSession::dexFiles() const { return unsigned(prog->files().size()); }

unsigned DexSession::methodCount() const {
  unsigned n = 0;
  for (const ClassInfo &c : classList)
    n += unsigned(c.methods.size());
  return n;
}

DexSession::View DexSession::view(const std::string &sym, const std::string &kind, bool deobfuscate) {
  std::lock_guard<std::mutex> g(mu);
  std::string key = sym + "\n" + kind + (deobfuscate ? "\nD" : "");
  auto it = cache.find(key);
  if (it != cache.end())
    return it->second;
  View v;
  MethodOp m = prog->method(sym);
  if (!m) {
    v.error = "no such method: " + sym;
    return v;
  }
  llvm::raw_string_ostream os(v.text);
  if (kind == "dex") {
    m->print(os);
  } else if (kind == "smali") {
    // The method's part of its class's smali.
    std::string all;
    llvm::raw_string_ostream as(all);
    printSmali(m->getParentOfType<ClassOp>(), as);
    std::string head = ".method ";
    size_t pos = 0;
    std::string want = (m.getName() + m.getProto()).str();
    while ((pos = all.find(head, pos)) != std::string::npos) {
      size_t eol = all.find('\n', pos);
      llvm::StringRef line = llvm::StringRef(all).slice(pos, eol);
      if (line.ends_with(" " + want) || line == ".method " + want) {
        size_t end = all.find(".end method", pos);
        os << all.substr(pos, end == std::string::npos ? std::string::npos : end + 11 - pos) << "\n";
        break;
      }
      pos = eol;
    }
  } else if (kind == "java" || kind == "jir" || kind == "jni") {
    if (m.getBody().empty()) {
      v.error = m->hasAttr("dex.error") ? m->getAttrOfType<mlir::StringAttr>("dex.error").getValue().str()
                                        : "the method has no code (abstract or native)";
    } else {
      mlir::OwningOpRef<mlir::ModuleOp> out = mlir::ModuleOp::create(mlir::UnknownLoc::get(ctx.get()));
      std::string err;
      DeobfuscateStats ds;
      if (!prog->lifted(sym, &err)) {
        v.error = err;
      } else if (failed(prog->liftInto({sym}, *out, deobfuscate, err, &ds))) {
        v.error = err;
      } else {
        if (deobfuscate)
          v.stats = std::to_string(ds.strings) + " strings decrypted, " + std::to_string(ds.threaded) +
                    " jumps threaded, " + std::to_string(ds.predicates) + " opaque predicates, " +
                    std::to_string(ds.mbaSimplified) + " MBA simplifications, " + std::to_string(ds.reflective) +
                    " reflective calls resolved";
        if (kind == "jir") {
          out->print(os);
        } else if (kind == "jni") {
          std::string e2;
          if (failed(jir::printJNIC(*out, os, e2)))
            v.error = e2;
        } else {
          for (auto f : out->getOps<mlir::func::FuncOp>())
            jir::printPseudoJava(f, os);
        }
      }
    }
  } else {
    v.error = "unknown view " + kind;
  }
  os.flush();
  cache[key] = v;
  return v;
}

void DexSession::buildIndex() {
  if (indexed)
    return;
  indexed = true;
  for (auto cls : prog->dexModule().getOps<ClassOp>())
    for (auto m : cls.getBody().getOps<MethodOp>()) {
      std::string owner = (cls.getName() + "->" + m.getName() + m.getProto()).str();
      m.walk([&](mlir::Operation *op) {
        auto ref = op->getAttrOfType<mlir::StringAttr>("ref");
        if (!ref)
          return;
        llvm::StringRef name = op->getName().getStringRef();
        int64_t pc = getDexPc(op);
        std::string kind = name.contains("invoke") ? "invoke"
                           : name.contains("const_string") ? "string"
                           : ref.getValue().contains("->") ? "field"
                                                           : "type";
        Ref r{owner, pc, kind, ref.getValue().str()};
        if (kind == "string")
          stringList.push_back(r);
        else
          refIndex.insert({ref.getValue().str(), r});
      });
    }
}

std::vector<DexSession::Ref> DexSession::xrefs(const std::string &ref) {
  std::lock_guard<std::mutex> g(mu);
  buildIndex();
  std::vector<Ref> out;
  auto [b, e] = refIndex.equal_range(ref);
  for (auto it = b; it != e; ++it)
    out.push_back(it->second);
  return out;
}

std::vector<std::string> DexSession::callees(const std::string &sym) {
  std::lock_guard<std::mutex> g(mu);
  std::vector<std::string> out;
  MethodOp m = prog->method(sym);
  if (!m)
    return out;
  m.walk([&](mlir::Operation *op) {
    if (op->getName().getStringRef().contains("invoke"))
      if (auto ref = op->getAttrOfType<mlir::StringAttr>("ref"))
        if (std::find(out.begin(), out.end(), ref.getValue().str()) == out.end())
          out.push_back(ref.getValue().str());
  });
  return out;
}

std::vector<DexSession::Ref> DexSession::strings() {
  std::lock_guard<std::mutex> g(mu);
  buildIndex();
  return stringList;
}
