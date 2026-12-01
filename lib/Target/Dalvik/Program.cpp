//===- Program.cpp - a loaded DEX/APK program -----------------------------===//

#include "kraftwerk/Target/Dalvik/Program.h"
#include "kraftwerk/Dialect/JIR/JIROps.h"
#include "kraftwerk/Target/Dalvik/DexImport.h"
#include "kraftwerk/Target/Dalvik/LiftJIR.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/IR/Verifier.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Transforms/Passes.h"
#ifdef KRAFTWERK_HAVE_SIMBA
#include "kraftwerk/MBA/MBA.h"
#endif

#include <atomic>
#include <thread>

using namespace mlir;
using namespace kraftwerk::dex;

llvm::Expected<std::unique_ptr<DexProgram>> DexProgram::open(llvm::StringRef path, MLIRContext &ctx,
                                                             llvm::StringRef androidJar) {
  ctx.loadDialect<DexDialect, jir::JIRDialect, arith::ArithDialect, cf::ControlFlowDialect,
                  func::FuncDialect>();
  auto files = loadDexFiles(path);
  if (!files)
    return files.takeError();
  std::unique_ptr<DexProgram> p(new DexProgram(ctx));
  p->filePath = path.str();
  p->dexFiles = std::move(*files);
  p->module = ModuleOp::create(UnknownLoc::get(&ctx));
  p->library = ModuleOp::create(UnknownLoc::get(&ctx));
  for (const LoadedDex &ld : p->dexFiles)
    if (failed(importDexFile(*p->module, *ld.file)))
      return llvm::createStringError(llvm::inconvertibleErrorCode(), "cannot import %s",
                                     ld.file->location().str().c_str());
  for (auto cls : p->module->getOps<ClassOp>()) {
    // Multidex: the first definition wins, as in ART's class loader.
    if (p->classes.count(cls.getName()))
      continue;
    p->classes[cls.getName()] = cls;
    for (auto m : cls.getBody().getOps<MethodOp>())
      p->methods[(cls.getName() + "->" + m.getName() + m.getProto()).str()] = m;
    for (auto f : cls.getBody().getOps<FieldOp>())
      if (f.getValue())
        p->staticInit[(cls.getName() + "->" + f.getName() + ":" + f.getType()).str()] = *f.getValue();
  }
  // Static fields written anywhere but in their own class's <clinit>.
  for (auto &[sym, m] : p->methods) {
    StringRef self = StringRef(sym).split("->").first;
    bool clinit = StringRef(sym).ends_with("-><clinit>()V");
    m.walk([&](Operation *op) {
      if (!op->getName().getStringRef().starts_with("dex.sput"))
        return;
      auto ref = op->getAttrOfType<StringAttr>("ref");
      if (ref && !(clinit && ref.getValue().split("->").first == self))
        p->mutableStatics.insert(ref.getValue());
    });
  }
  std::string jar = androidJar.empty() ? ClassPath::defaultAndroidJar() : androidJar.str();
  if (!jar.empty()) {
    auto cp = ClassPath::openJar(jar);
    if (cp)
      p->framework = std::move(*cp);
    else
      llvm::consumeError(cp.takeError());
  }
  DexProgram *self = p.get();
  p->prog.framework = p->framework.get();
  p->prog.isAppClass = [self](llvm::StringRef c) { return self->isAppClass(c); };
  p->prog.staticInitial = [self](llvm::StringRef f) -> Attribute { return self->staticInit.lookup(f); };
  p->prog.method = [self](llvm::StringRef sym) { return self->lifted(sym); };
  p->prog.staticMutable = [self](llvm::StringRef f) { return self->mutableStatics.contains(f); };
  return std::move(p);
}

func::FuncOp DexProgram::lifted(llvm::StringRef sym, std::string *error) {
  // Recursive: lifting is not reentrant here, but deobfuscation in one
  // thread may ask for a callee while that thread holds the lock.
  std::lock_guard<std::recursive_mutex> g(liftMu);
  auto it = liftCache.find(sym);
  if (it != liftCache.end()) {
    if (error && !it->second)
      *error = liftErrors.lookup(sym);
    return it->second;
  }
  func::FuncOp f;
  std::string err;
  MethodOp m = method(sym);
  if (!m)
    err = "no such method";
  else if (m.getBody().empty())
    err = m->hasAttr("dex.error") ? m->getAttrOfType<StringAttr>("dex.error").getValue().str() : "no code";
  else {
    auto r = liftMethod(m, *library, err);
    if (succeeded(r)) {
      if (succeeded(simplifyJIR(*r)) && succeeded(verify(*r)))
        f = *r;
      else {
        err = "simplification failed";
        r->erase();
      }
    }
  }
  liftCache[sym] = f;
  if (!f)
    liftErrors[sym] = err;
  if (error && !f)
    *error = err;
  return f;
}

LogicalResult DexProgram::liftInto(llvm::ArrayRef<std::string> syms, ModuleOp into, bool deobfuscate,
                                   std::string &error, DeobfuscateStats *stats) {
  bool ok = true;
  for (const std::string &sym : syms) {
    MethodOp m = method(sym);
    if (!m || m.getBody().empty())
      continue;
    std::string err;
    if (failed(liftMethod(m, into, err))) {
      if (error.empty())
        error = sym + ": " + err;
      ok = false;
    }
  }
  if (failed(verify(into)) || failed(simplifyJIR(into)) || failed(verify(into))) {
    error = "lift produced invalid IR";
    return failure();
  }
  if (deobfuscate) {
    DeobfuscateOptions opts;
    DeobfuscateStats local;
    if (failed(kraftwerk::dex::deobfuscate(into, prog, opts, stats ? *stats : local)) || failed(verify(into))) {
      error = "deobfuscation failed";
      return failure();
    }
  }
  return success(ok);
}

LogicalResult DexProgram::liftParallel(llvm::ArrayRef<std::string> syms, ModuleOp into, bool deobfuscate,
                                       std::vector<std::string> &failures, DeobfuscateStats *stats,
                                       unsigned threads) {
  if (!threads)
    threads = std::max(1u, std::thread::hardware_concurrency());
  threads = std::min<unsigned>(threads, std::max<size_t>(1, syms.size()));
  // Every dialect the workers' passes need, registered and loaded now:
  // MLIR may not change the context's registry while pass managers run on
  // other threads.
  {
    PassManager pm(&ctx);
    pm.addPass(createCanonicalizerPass());
    pm.addPass(createCSEPass());
#ifdef KRAFTWERK_HAVE_SIMBA
    pm.addNestedPass<func::FuncOp>(mba::createSimplifyMBAPass());
#endif
    DialectRegistry reg;
    pm.getDependentDialects(reg);
    ctx.appendDialectRegistry(reg);
    ctx.loadAllAvailableDialects();
  }
  std::vector<OwningOpRef<ModuleOp>> results(syms.size());
  std::vector<std::string> errors(syms.size());
  std::atomic<size_t> next{0};
  std::mutex statsMu;
  auto worker = [&]() {
    for (size_t i = next++; i < syms.size(); i = next++) {
      OwningOpRef<ModuleOp> m = ModuleOp::create(UnknownLoc::get(&ctx));
      DeobfuscateStats ds;
      std::string err;
      if (succeeded(liftInto({syms[i]}, *m, deobfuscate, err, &ds)))
        results[i] = std::move(m);
      else
        errors[i] = err.empty() ? "failed" : err;
      if (stats) {
        std::lock_guard<std::mutex> g(statsMu);
        stats->strings += ds.strings;
        stats->threaded += ds.threaded;
        stats->predicates += ds.predicates;
        stats->mbaSimplified += ds.mbaSimplified;
        stats->reflective += ds.reflective;
        stats->rounds = std::max(stats->rounds, ds.rounds);
      }
    }
  };
  std::vector<std::thread> pool;
  for (unsigned t = 1; t < threads; ++t)
    pool.emplace_back(worker);
  worker();
  for (std::thread &t : pool)
    t.join();
  for (size_t i = 0; i < syms.size(); ++i) {
    if (!results[i]) {
      failures.push_back(syms[i] + ": " + errors[i]);
      continue;
    }
    for (Operation &op : llvm::make_early_inc_range(results[i]->getBody()->getOperations()))
      op.moveBefore(into.getBody(), into.getBody()->end());
  }
  return success();
}
