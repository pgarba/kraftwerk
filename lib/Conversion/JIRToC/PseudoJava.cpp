//===- PseudoJava.cpp - structured pseudocode for `jir` -------------------===//
//
// Structuring on the jir CFG:
//
// - Loops: natural loops (back edges to a dominator) print as
//   `while (true) { ... }`; edges to the header print as `continue`, edges to
//   the loop's exit as `break`.
// - Conditionals: the branches print as `if/else` up to the immediate
//   post-dominator, where the code continues.
// - switch: cases up to the post-dominator; fall-through between cases
//   prints as a goto-free `// falls through` only when it is the next case.
// - try: a chain of throwing ops that dispatch to the same handlers prints
//   as one `try { } catch (T e) { }`.
// - Anything else (irreducible flow, a block reached twice) prints as
//   `goto Ln;` with a label.
//
// Expressions: constants and single-use values computed in the same block
// are inlined (side-effecting ones only if nothing with side effects runs in
// between); other values get variables named after their type.
//
//===----------------------------------------------------------------------===//

#include "kraftwerk/Conversion/JIRToC.h"
#include "kraftwerk/Dialect/JIR/JIROps.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/IR/Dominance.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/TypeSwitch.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/FormatVariadic.h"

#include <functional>
#include <map>
#include <set>

using namespace mlir;
using namespace kraftwerk::jir;

namespace {

/// Mark decrypted string literals (printPseudoJava's `markDecrypted`).
thread_local bool markDecrypted = false;

/// User names (project database) for the printer running on this thread:
/// class descriptors, methods "Lc;->m(..)R" and fields "Lc;->f:T".
thread_local const llvm::StringMap<std::string> *userNames = nullptr;

/// The user's name for a method or field symbol, else its own name.
std::string memberName(StringRef sym) {
  if (userNames) {
    auto it = userNames->find(sym);
    if (it != userNames->end())
      return it->second;
  }
  StringRef rest = sym.split("->").second;
  return rest.split('(').first.split(':').first.str();
}

/// "Ljava/lang/String;" -> "String", "La/b/C$D;" -> "C.D", "[I" -> "int[]".
std::string javaType(StringRef d) {
  if (d.empty())
    return "Object";
  unsigned dims = 0;
  while (d.starts_with("[")) {
    ++dims;
    d = d.drop_front();
  }
  std::string base;
  switch (d.empty() ? 'L' : d[0]) {
  case 'Z': base = "boolean"; break;
  case 'B': base = "byte"; break;
  case 'C': base = "char"; break;
  case 'S': base = "short"; break;
  case 'I': base = "int"; break;
  case 'J': base = "long"; break;
  case 'F': base = "float"; break;
  case 'D': base = "double"; break;
  case 'V': base = "void"; break;
  default: {
    StringRef n = d;
    if (auto it = userNames ? userNames->find(d) : llvm::StringMap<std::string>::const_iterator();
        userNames && it != userNames->end()) {
      base = it->second;
      break;
    }
    if (n.starts_with("L") && n.ends_with(";"))
      n = n.drop_front().drop_back();
    n = n.rsplit('/').second.empty() ? n : n.rsplit('/').second;
    base = n.str();
    for (char &c : base)
      if (c == '$')
        c = '.';
  }
  }
  for (unsigned i = 0; i < dims; ++i)
    base += "[]";
  return base;
}

std::string javaString(StringRef utf8) {
  std::string out = "\"";
  const llvm::UTF8 *p = reinterpret_cast<const llvm::UTF8 *>(utf8.begin());
  const llvm::UTF8 *end = reinterpret_cast<const llvm::UTF8 *>(utf8.end());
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
    case '\\': out += "\\\\"; continue;
    }
    if (cp >= 0x20 && cp < 0x7f) {
      out += char(cp);
    } else if (cp < 0x10000) {
      out += llvm::formatv("\\u{0:x-4}", unsigned(cp)).str();
    } else {
      cp -= 0x10000;
      out += llvm::formatv("\\u{0:x-4}\\u{1:x-4}", unsigned(0xd800 + (cp >> 10)), unsigned(0xdc00 + (cp & 0x3ff))).str();
    }
  }
  return out + "\"";
}

/// The shortest decimal that reads back as the same value.
std::string shortestDouble(double d, bool f32) {
  char buf[64];
  if (d == double(int64_t(d)) && std::fabs(d) < 1e15) {
    snprintf(buf, sizeof buf, "%.1f", d);
    return buf;
  }
  for (int prec = 1; prec <= 17; ++prec) {
    snprintf(buf, sizeof buf, "%.*g", prec, d);
    if (f32 ? float(strtod(buf, nullptr)) == float(d) : strtod(buf, nullptr) == d)
      break;
  }
  std::string s = buf;
  if (s.find_first_of(".eEn") == std::string::npos)
    s += ".0";
  return s;
}

bool hasSideEffects(Operation *op) {
  return mayThrow(op) && !isa<DivOp>(op);
}

class Printer {
public:
  Printer(func::FuncOp f, llvm::raw_ostream &os) : f(f), os(os), dom(f), pdom(f) {}
  void print();

private:
  struct Loop {
    Block *header, *exit;
    llvm::DenseSet<Block *> body;
  };

  // Names and expressions.
  std::string name(Value v);
  std::string expr(Value v, int prec = 100);
  std::string exprOf(Operation *op, int &prec);
  std::string indyText(InvokeOp o, int &prec);
  std::string shiftCount(Value cnt);
  std::string cond(Value v, bool negate);
  bool inlined(Value v);
  std::string typeName(Value v);
  std::string declare(Value v);

  // Statements.
  void line(const Twine &s) { out += std::string(indent * 4, ' ') + s.str() + "\n"; }
  void statements(Block *b);
  void copies(Block *dest, ValueRange args, unsigned skip = 0);
  void emit(Block *b, Block *follow);
  Block *emitOne(Block *b, Block *follow);
  bool loopJump(Block *to);
  bool endsFlow();
  void edge(Block *from, Block *to, ValueRange args, Block *follow);
  Block *followOf(Block *b);
  const Loop *loopOf(Block *header) {
    auto it = loops.find(header);
    return it == loops.end() ? nullptr : &it->second;
  }
  bool inLoop(Block *b) {
    for (const Loop *l : loopStack)
      if (!l->body.count(b))
        return false;
    return true;
  }

  func::FuncOp f;
  llvm::raw_ostream &os;
  DominanceInfo dom;
  PostDominanceInfo pdom;
  std::string out;
  unsigned indent = 1;
  llvm::DenseMap<Value, std::string> names;
  llvm::StringMap<unsigned> nameCount;
  llvm::DenseSet<Value> inlinedSet;
  llvm::DenseSet<Block *> emitted, needLabel;
  llvm::DenseMap<Block *, unsigned> blockIds;
  std::map<Block *, Loop> loops;
  std::vector<const Loop *> loopStack;
  llvm::DenseSet<Operation *> skipOps; ///< folded into another statement
  llvm::DenseMap<Value, std::string> special; ///< precomputed expressions
  unsigned tryDepth = 0;
  unsigned switchDepth = 0;
  std::vector<unsigned> loopSwitchDepth; ///< switchDepth when each loop opened
  std::vector<Value> hoisted; ///< declared at the top (defined inside a try)
  std::vector<Block *> orphans; ///< blocks reached only through labels
  llvm::DenseSet<Value> debugNamed, sharedVars;
  std::vector<std::pair<std::string, std::string>> sharedDecls; ///< type, name
  void assignDebugNames();
  bool edgeIsNoop(Block *dest, ValueRange args);
  void assign(const std::string &n, const std::string &e, bool isInt);
  llvm::StringSet<> pureDecls;
};

std::string Printer::typeName(Value v) {
  Type t = v.getType();
  if (isa<RefType>(t))
    return javaType(staticDescriptor(v));
  if (t.isInteger(1)) return "boolean";
  if (t.isInteger(32)) return "int";
  if (t.isInteger(64)) return "long";
  if (t.isF32()) return "float";
  if (t.isF64()) return "double";
  if (t.isInteger(8)) return "byte";
  if (t.isInteger(16)) return "short";
  return "var";
}

/// The source variable name of a value (debug info: a NameLoc on its
/// definition or block argument), or "".
static std::string debugName(Value v) {
  Location loc = isa<BlockArgument>(v) ? cast<BlockArgument>(v).getLoc() : v.getDefiningOp()->getLoc();
  std::function<std::string(Location)> find = [&](Location l) -> std::string {
    if (auto n = dyn_cast<NameLoc>(l))
      return n.getName().str();
    if (auto f = dyn_cast<FusedLoc>(l))
      for (Location c : f.getLocations())
        if (std::string r = find(c); !r.empty())
          return r;
    return "";
  };
  return find(loc);
}

/// Values named after source variables: a name used by several SSA values
/// (or by a block argument) is one Java variable, declared at the top and
/// assigned at each definition; values whose type differs from the
/// variable's get a suffixed name.
void Printer::assignDebugNames() {
  std::map<std::string, std::vector<Value>> groups;
  std::vector<std::string> order;
  auto isException = [](Value v) {
    auto a = dyn_cast<BlockArgument>(v);
    return a && a.getArgNumber() == 0 &&
           llvm::any_of(a.getOwner()->getPredecessors(), [](Block *p) { return isa<DispatchOp>(p->getTerminator()); });
  };
  auto visit = [&](Value v) {
    if (isa<RefType>(v.getType()) || v.getType().isIntOrFloat()) {
      std::string n = debugName(v);
      if (n.empty())
        return;
      if (isException(v)) { // a catch parameter: its own scope
        names[v] = n;
        debugNamed.insert(v);
        return;
      }
      if (!groups.count(n))
        order.push_back(n);
      groups[n].push_back(v);
    }
  };
  for (Block &b : f.getBody()) {
    for (BlockArgument a : b.getArguments())
      visit(a);
    for (Operation &op : b)
      if (op.getNumResults() >= 1)
        visit(op.getResult(0));
  }
  for (const std::string &n : order) {
    std::vector<Value> &vs = groups[n];
    std::map<std::string, std::vector<Value>> byType;
    std::vector<std::string> typeOrder;
    for (Value v : vs) {
      std::string t = typeName(v);
      if (!byType.count(t))
        typeOrder.push_back(t);
      byType[t].push_back(v);
    }
    for (size_t k = 0; k < typeOrder.size(); ++k) {
      std::string vn = k == 0 ? n : n + "_" + std::to_string(k);
      std::vector<Value> &tv = byType[typeOrder[k]];
      bool shared = tv.size() > 1 || llvm::any_of(tv, [](Value v) {
        auto a = dyn_cast<BlockArgument>(v);
        return a && !a.getOwner()->isEntryBlock();
      });
      for (Value v : tv) {
        names[v] = vn;
        debugNamed.insert(v);
        if (shared)
          sharedVars.insert(v);
      }
      nameCount[vn]++;
      if (shared && !llvm::any_of(tv, [](Value v) {
            auto a = dyn_cast<BlockArgument>(v);
            return a && a.getOwner()->isEntryBlock();
          }))
        sharedDecls.push_back({typeOrder[k], vn});
    }
  }
}

std::string Printer::name(Value v) {
  auto it = names.find(v);
  if (it != names.end())
    return it->second;
  std::string base;
  if (auto arg = dyn_cast<BlockArgument>(v); arg && arg.getOwner()->isEntryBlock()) {
    unsigned i = arg.getArgNumber();
    if (!f->hasAttr("jir.static")) {
      if (i == 0)
        return names[v] = "this";
      --i;
    }
    return names[v] = "p" + std::to_string(i);
  }
  std::string t = typeName(v);
  if (t == "String") base = "str";
  else if (t == "int") base = "i";
  else if (t == "long") base = "l";
  else if (t == "float") base = "f";
  else if (t == "double") base = "d";
  else if (t == "boolean") base = "z";
  else if (StringRef(t).ends_with("[]")) base = "arr";
  else if (isa<BlockArgument>(v) && cast<BlockArgument>(v).getArgNumber() == 0 &&
           llvm::any_of(cast<BlockArgument>(v).getOwner()->getPredecessors(),
                        [](Block *p) { return isa<DispatchOp>(p->getTerminator()); }))
    base = "e";
  else {
    base = t;
    if (!base.empty())
      base[0] = char(std::tolower(base[0]));
    size_t dot = base.rfind('.');
    if (dot != std::string::npos)
      base = base.substr(dot + 1), base[0] = char(std::tolower(base[0]));
    if (base == "object" || base.empty())
      base = "obj";
  }
  unsigned n = nameCount[base]++;
  return names[v] = base + std::to_string(n);
}

/// Values printed inline instead of through a variable.
bool Printer::inlined(Value v) {
  if (inlinedSet.count(v))
    return true;
  Operation *def = v.getDefiningOp();
  if (!def)
    return false;
  if (debugNamed.count(v) && !isa<arith::ConstantOp, NullOp, ConstStringOp>(def))
    return false; // a source variable stays a variable
  if (isa<arith::ConstantOp, NullOp, ConstStringOp>(def))
    return true;
  // Truncations only feeding extensions print as one cast.
  if (isa<arith::TruncIOp>(def) && llvm::all_of(v.getUsers(), [](Operation *u) { return isa<arith::ExtSIOp, arith::ExtUIOp>(u); }))
    return true;
  if (def->getNumResults() != 1 || !v.hasOneUse())
    return false;
  Operation *user = *v.getUsers().begin();
  if (user->getBlock() != def->getBlock())
    return false;
  if (!hasSideEffects(def))
    return !isa<DivOp>(def) || !def->hasAttr("in_try");
  // Side effects: nothing else with side effects in between.
  for (Operation *o = def->getNextNode(); o && o != user; o = o->getNextNode())
    if (hasSideEffects(o) || isa<DispatchOp>(o))
      return false;
  return true;
}

std::string Printer::expr(Value v, int prec) {
  if (!inlined(v))
    return name(v);
  auto sp = special.find(v);
  if (sp != special.end())
    return sp->second;
  int p = 0;
  std::string e = exprOf(v.getDefiningOp(), p);
  return p > prec ? "(" + e + ")" : e;
}

std::string Printer::cond(Value v, bool negate) {
  // Boolean-valued i32 compared with 0.
  if (auto c = v.getDefiningOp<arith::CmpIOp>()) {
    auto isZero = [](Value x) {
      auto k = x.getDefiningOp<arith::ConstantOp>();
      auto i = k ? dyn_cast<IntegerAttr>(k.getValue()) : IntegerAttr();
      return i && i.getValue().isZero();
    };
    // jir.cmp(a, b) <pred> 0 -> a <pred> b (exact for the NaN cases javac uses).
    if (auto jc = c.getLhs().getDefiningOp<CmpOp>(); jc && isZero(c.getRhs()) && inlined(c.getLhs())) {
      arith::CmpIPredicate p = c.getPredicate();
      if (negate)
        p = arith::invertPredicate(p);
      bool isFloat = isa<FloatType>(jc.getLhs().getType());
      bool g = jc.getNanGreater();
      std::string a = expr(jc.getLhs(), 6), b = expr(jc.getRhs(), 6);
      using P = arith::CmpIPredicate;
      auto mk = [&](const char *o) { return a + " " + o + " " + b; };
      switch (p) {
      case P::eq: return mk("==");
      case P::ne: return mk("!=");
      case P::slt: return !isFloat || g ? mk("<") : "!(" + mk(">=") + ")";
      case P::sle: return !isFloat || g ? mk("<=") : "!(" + mk(">") + ")";
      case P::sgt: return !isFloat || !g ? mk(">") : "!(" + mk("<=") + ")";
      case P::sge: return !isFloat || !g ? mk(">=") : "!(" + mk("<") + ")";
      default: break;
      }
    }
    if (isZero(c.getRhs()) && inlined(v)) {
      Operation *d = c.getLhs().getDefiningOp();
      bool boolish = d && (isa<InstanceOfOp>(d) || (isa<arith::ExtUIOp>(d) && cast<arith::ExtUIOp>(d).getIn().getType().isInteger(1)));
      if (auto inv = dyn_cast_or_null<InvokeOp>(d))
        boolish = boolish || (inv.getProto() ? *inv.getProto() : protoOfMethod(inv.getMethod())).ends_with(")Z");
      if (auto g = dyn_cast_or_null<GetFieldOp>(d))
        boolish = boolish || g.getField().ends_with(":Z");
      if (auto g = dyn_cast_or_null<GetStaticOp>(d))
        boolish = boolish || g.getField().ends_with(":Z");
      if (boolish && (c.getPredicate() == arith::CmpIPredicate::ne || c.getPredicate() == arith::CmpIPredicate::eq)) {
        bool positive = (c.getPredicate() == arith::CmpIPredicate::ne) != negate;
        std::string e = expr(c.getLhs(), 3);
        return positive ? e : "!" + (inlined(c.getLhs()) ? "(" + expr(c.getLhs(), 100) + ")" : e);
      }
    }
    if (negate && inlined(v)) {
      arith::CmpIPredicate p = arith::invertPredicate(c.getPredicate());
      static const char *ops[] = {"==", "!=", "<", "<=", ">", ">=", "<u", "<=u", ">u", ">=u"};
      return expr(c.getLhs(), 6) + " " + ops[unsigned(p)] + " " + expr(c.getRhs(), 6);
    }
  }
  if (auto x = v.getDefiningOp<arith::XOrIOp>(); x && v.getType().isInteger(1) && inlined(v)) {
    auto k = x.getRhs().getDefiningOp<arith::ConstantOp>();
    if (k && cast<IntegerAttr>(k.getValue()).getValue().isOne())
      return cond(x.getLhs(), !negate);
  }
  if (auto r = v.getDefiningOp<RefEqOp>(); r && negate && inlined(v))
    return expr(r.getLhs(), 6) + " != " + expr(r.getRhs(), 6);
  return negate ? "!" + expr(v, 2) : expr(v, 100);
}

std::string Printer::shiftCount(Value cnt) {
  if (auto k = cnt.getDefiningOp<arith::ConstantOp>())
    if (auto i = dyn_cast<IntegerAttr>(k.getValue()))
      return std::to_string(i.getInt());
  return expr(cnt, 4);
}

/// invoke-custom, readably: javac's string concatenation as `a + "x" + b`,
/// lambdas and method references as Owner::method (with what they
/// capture), anything else as an annotated invokedynamic.
std::string Printer::indyText(InvokeOp o, int &prec) {
  StringRef bsm = o->getAttrOfType<StringAttr>("jir.bootstrap") ? o->getAttrOfType<StringAttr>("jir.bootstrap").getValue() : "";
  ArrayAttr extra = o->getAttrOfType<ArrayAttr>("jir.site_args");
  auto argList = [&](unsigned from) {
    std::string s;
    for (unsigned i = from; i < o.getArgs().size(); ++i)
      s += (i > from ? ", " : "") + expr(o.getArgs()[i], 15);
    return s;
  };
  if (bsm.contains("StringConcatFactory;->makeConcatWithConstants") && extra && extra.size() >= 1 &&
      isa<StringAttr>(extra[0])) {
    // Recipe: \1 = the next argument, \2 = the next constant.
    StringRef recipe = cast<StringAttr>(extra[0]).getValue();
    std::vector<std::string> parts;
    std::string lit;
    unsigned argI = 0, constI = 1;
    auto flush = [&]() {
      if (!lit.empty())
        parts.push_back(javaString(lit));
      lit.clear();
    };
    for (char c : recipe) {
      if (c == '\1' && argI < o.getArgs().size()) {
        flush();
        parts.push_back(expr(o.getArgs()[argI++], 4));
      } else if (c == '\2' && extra.size() > constI) {
        flush();
        Attribute k = extra[constI++];
        parts.push_back(isa<StringAttr>(k) ? javaString(cast<StringAttr>(k).getValue()) : "?");
      } else {
        lit += c;
      }
    }
    flush();
    if (parts.empty())
      return "\"\"";
    // Keep it a string concatenation even if no literal comes first.
    if (parts.size() == 1 || (parts[0].front() != '"' && parts[1].front() != '"'))
      parts.insert(parts.begin(), "\"\"");
    prec = 4;
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i)
      out += (i ? " + " : "") + parts[i];
    return out;
  }
  if (bsm.contains("LambdaMetafactory;->") && extra && extra.size() >= 2 && isa<DictionaryAttr>(extra[1])) {
    // The implementation method handle: "invoke-static La/B;->m(...)R".
    StringRef impl = cast<StringAttr>(cast<DictionaryAttr>(extra[1]).get("value")).getValue();
    StringRef ref = impl.split(' ').second;
    auto [owner, rest] = ref.split("->");
    std::string target = (impl.starts_with("invoke-constructor") ? javaType(owner) + "::new"
                                                                 : javaType(owner) + "::" + rest.split('(').first.str());
    std::string iface = javaType(protoOfMethod("x->x" + (o.getProto() ? o.getProto()->str() : std::string("()V"))).rsplit(')').second);
    prec = 2; // a cast
    if (o.getArgs().empty())
      return "(" + iface + ") " + target;
    return "(" + iface + ") " + target + " /* captures " + argList(0) + " */";
  }
  std::string owner = bsm.split(' ').second.split("->").first.str();
  std::string bname = bsm.split("->").second.split('(').first.str();
  return "invokedynamic " + o.getMethod().str() + "(" + argList(0) + ") /* bootstrap " + javaType(owner) + "." + bname + " */";
}

std::string Printer::exprOf(Operation *op, int &prec) {
  auto bin = [&](const char *o, int p) {
    prec = p;
    return expr(op->getOperand(0), p) + " " + o + " " + expr(op->getOperand(1), p - 1);
  };
  auto args = [&](OperandRange r, unsigned from = 0) {
    std::string s;
    for (unsigned i = from; i < r.size(); ++i)
      s += (i > from ? ", " : "") + expr(r[i], 15);
    return s;
  };
  prec = 0;
  return llvm::TypeSwitch<Operation *, std::string>(op)
      .Case([&](arith::ConstantOp c) -> std::string {
        Attribute a = c.getValue();
        if (auto i = dyn_cast<IntegerAttr>(a)) {
          if (i.getType().isInteger(1)) return i.getValue().isZero() ? "false" : "true";
          int64_t x = i.getType().isInteger(64) ? i.getInt() : int32_t(i.getInt());
          if (x == INT64_MIN) return "Long.MIN_VALUE";
          if (x == INT32_MIN && !i.getType().isInteger(64)) return "Integer.MIN_VALUE";
          std::string s = (std::abs(x) > 4096 && (x & 0xff) == 0) || (x > 0xffff && llvm::isPowerOf2_64(uint64_t(x) + 1))
                              ? (x < 0 ? "-0x" + llvm::utohexstr(uint64_t(-x)) : "0x" + llvm::utohexstr(uint64_t(x)))
                              : std::to_string(x);
          if (x < 0) prec = 2;
          return s + (i.getType().isInteger(64) ? "L" : "");
        }
        if (auto fl = dyn_cast<FloatAttr>(a)) {
          double d = fl.getValueAsDouble();
          bool f32 = fl.getType().isF32();
          if (std::isnan(d)) return f32 ? "Float.NaN" : "Double.NaN";
          if (std::isinf(d)) return std::string(f32 ? "Float." : "Double.") + (d > 0 ? "POSITIVE_INFINITY" : "NEGATIVE_INFINITY");
          std::string s = shortestDouble(d, f32);
          if (d < 0) prec = 2;
          return s + (f32 ? "f" : "");
        }
        return "?";
      })
      .Case([&](arith::AddIOp o) -> std::string {
        if (auto k = o.getRhs().getDefiningOp<arith::ConstantOp>())
          if (auto i = dyn_cast<IntegerAttr>(k.getValue()); i && i.getValue().isNegative() && !i.getValue().isMinSignedValue()) {
            prec = 4;
            int64_t x = -(o.getType().isInteger(64) ? i.getInt() : int32_t(i.getInt()));
            return expr(o.getLhs(), 4) + " - " + std::to_string(x) + (o.getType().isInteger(64) ? "L" : "");
          }
        return bin("+", 4);
      })
      .Case([&](arith::SubIOp o) -> std::string {
        auto k = o.getLhs().getDefiningOp<arith::ConstantOp>();
        if (k && isa<IntegerAttr>(k.getValue()) && cast<IntegerAttr>(k.getValue()).getValue().isZero()) {
          prec = 2;
          return "-" + expr(o.getRhs(), 2);
        }
        return bin("-", 4);
      })
      .Case([&](arith::MulIOp) { return bin("*", 3); })
      .Case([&](arith::DivSIOp) { return bin("/", 3); })
      .Case([&](arith::RemSIOp) { return bin("%", 3); })
      .Case([&](arith::AndIOp) { return bin("&", 8); })
      .Case([&](arith::OrIOp) { return bin("|", 10); })
      .Case([&](arith::XOrIOp o) -> std::string {
        auto k = o.getRhs().getDefiningOp<arith::ConstantOp>();
        if (k && isa<IntegerAttr>(k.getValue())) {
          APInt c = cast<IntegerAttr>(k.getValue()).getValue();
          if (c.isAllOnes() && c.getBitWidth() > 1) { prec = 2; return "~" + expr(o.getLhs(), 2); }
          if (c.isOne() && c.getBitWidth() == 1) { prec = 2; return "!" + expr(o.getLhs(), 2); }
        }
        return bin("^", 9);
      })
      .Case([&](arith::ShLIOp o) -> std::string {
        prec = 5;
        Value cnt = o.getRhs();
        // Java masks shift counts: print `a << n` for `a << (n & 31)`.
        if (auto e = cnt.getDefiningOp<arith::ExtUIOp>()) cnt = e.getIn();
        if (auto m = cnt.getDefiningOp<arith::AndIOp>())
          if (auto k = m.getRhs().getDefiningOp<arith::ConstantOp>())
            if (cast<IntegerAttr>(k.getValue()).getInt() == int64_t(o.getType().getIntOrFloatBitWidth() - 1))
              cnt = m.getLhs();
        return expr(o.getLhs(), 5) + " << " + shiftCount(cnt);
      })
      .Case([&](arith::ShRSIOp o) -> std::string {
        prec = 5;
        Value cnt = o.getRhs();
        if (auto e = cnt.getDefiningOp<arith::ExtUIOp>()) cnt = e.getIn();
        if (auto m = cnt.getDefiningOp<arith::AndIOp>())
          if (auto k = m.getRhs().getDefiningOp<arith::ConstantOp>())
            if (cast<IntegerAttr>(k.getValue()).getInt() == int64_t(o.getType().getIntOrFloatBitWidth() - 1))
              cnt = m.getLhs();
        return expr(o.getLhs(), 5) + " >> " + shiftCount(cnt);
      })
      .Case([&](arith::ShRUIOp o) -> std::string {
        prec = 5;
        Value cnt = o.getRhs();
        if (auto e = cnt.getDefiningOp<arith::ExtUIOp>()) cnt = e.getIn();
        if (auto m = cnt.getDefiningOp<arith::AndIOp>())
          if (auto k = m.getRhs().getDefiningOp<arith::ConstantOp>())
            if (cast<IntegerAttr>(k.getValue()).getInt() == int64_t(o.getType().getIntOrFloatBitWidth() - 1))
              cnt = m.getLhs();
        return expr(o.getLhs(), 5) + " >>> " + shiftCount(cnt);
      })
      .Case([&](arith::AddFOp) { return bin("+", 4); })
      .Case([&](arith::SubFOp) { return bin("-", 4); })
      .Case([&](arith::MulFOp) { return bin("*", 3); })
      .Case([&](arith::DivFOp) { return bin("/", 3); })
      .Case([&](arith::RemFOp) { return bin("%", 3); })
      .Case([&](arith::NegFOp o) { prec = 2; return "-" + expr(o.getOperand(), 2); })
      .Case([&](arith::CmpIOp o) {
        static const char *ops[] = {"==", "!=", "<", "<=", ">", ">=", "<u", "<=u", ">u", ">=u"};
        prec = 6;
        return expr(o.getLhs(), 6) + " " + ops[unsigned(o.getPredicate())] + " " + expr(o.getRhs(), 5);
      })
      .Case([&](arith::SelectOp o) -> std::string {
        prec = 13;
        Value t = o.getTrueValue(), fv = o.getFalseValue();
        std::string c = cond(o.getCondition(), false);
        if (StringRef(c).starts_with("!")) {
          std::swap(t, fv);
          c = cond(o.getCondition(), true);
        }
        return c + " ? " + expr(t, 12) + " : " + expr(fv, 13);
      })
      .Case([&](arith::ExtSIOp o) -> std::string {
        Value in = o.getIn();
        if (auto t = in.getDefiningOp<arith::TruncIOp>()) {
          prec = 2;
          return std::string(in.getType().isInteger(8) ? "(byte) " : "(short) ") + expr(t.getIn(), 2);
        }
        if (o.getType().isInteger(64)) { prec = 2; return "(long) " + expr(in, 2); }
        return expr(in, 100);
      })
      .Case([&](arith::ExtUIOp o) -> std::string {
        Value in = o.getIn();
        if (in.getType().isInteger(1)) return expr(in, 100);
        if (auto t = in.getDefiningOp<arith::TruncIOp>(); t && in.getType().isInteger(16)) {
          prec = 2;
          return "(char) " + expr(t.getIn(), 2);
        }
        prec = 2;
        return "(" + typeName(o) + ") " + expr(in, 2);
      })
      .Case([&](arith::TruncIOp o) { prec = 2; return "(" + typeName(o) + ") " + expr(o.getIn(), 2); })
      .Case([&](arith::SIToFPOp o) { prec = 2; return "(" + typeName(o) + ") " + expr(o.getIn(), 2); })
      .Case([&](arith::ExtFOp o) { prec = 2; return "(double) " + expr(o.getIn(), 2); })
      .Case([&](arith::TruncFOp o) { prec = 2; return "(float) " + expr(o.getIn(), 2); })
      .Case([&](arith::BitcastOp o) -> std::string {
        Type t = o.getType();
        std::string in = expr(o.getIn(), 15);
        if (t.isF32()) return "Float.intBitsToFloat(" + in + ")";
        if (t.isF64()) return "Double.longBitsToDouble(" + in + ")";
        if (t.isInteger(32)) return "Float.floatToRawIntBits(" + in + ")";
        return "Double.doubleToRawLongBits(" + in + ")";
      })
      .Case([&](arith::MaxSIOp o) { return "Math.max(" + expr(o.getLhs(), 15) + ", " + expr(o.getRhs(), 15) + ")"; })
      .Case([&](arith::MinSIOp o) { return "Math.min(" + expr(o.getLhs(), 15) + ", " + expr(o.getRhs(), 15) + ")"; })
      .Case([&](FToIOp o) { prec = 2; return "(" + typeName(o) + ") " + expr(o.getValue(), 2); })
      .Case([&](CmpOp o) -> std::string {
        if (o.getLhs().getType().isInteger(64))
          return "Long.compare(" + expr(o.getLhs(), 15) + ", " + expr(o.getRhs(), 15) + ")";
        return std::string(o.getNanGreater() ? "cmpg(" : "cmpl(") + expr(o.getLhs(), 15) + ", " + expr(o.getRhs(), 15) + ")";
      })
      .Case([&](DivOp o) { return bin(o.getRem() ? "%" : "/", 3); })
      .Case([&](NullOp) { return std::string("null"); })
      .Case([&](RefEqOp o) { prec = 7; return expr(o.getLhs(), 6) + " == " + expr(o.getRhs(), 6); })
      .Case([&](ConstStringOp o) {
        std::string lit = javaString(o.getValue());
        if (markDecrypted)
          if (auto by = o->getAttrOfType<StringAttr>("jir.decrypted"))
            return std::string(1, kMarkBegin) + lit + kMarkMid +
                   by.getValue().str() + kMarkEnd;
        return lit;
      })
      .Case([&](ConstClassOp o) { return javaType(o.getType()) + ".class"; })
      .Case([&](NewOp o) { return "new " + javaType(o.getType()) + "()"; })
      .Case([&](NewArrayOp o) {
        std::string t = javaType(o.getType());
        size_t br = t.find("[]");
        return "new " + t.substr(0, br) + "[" + expr(o.getLength(), 15) + "]" + t.substr(br + 2);
      })
      .Case([&](FilledNewArrayOp o) { return "new " + javaType(o.getType()) + " {" + args(o.getElements()) + "}"; })
      .Case([&](ArrayLengthOp o) { return expr(o.getArray(), 1) + ".length"; })
      .Case([&](AloadOp o) { return expr(o.getArray(), 1) + "[" + expr(o.getIndex(), 15) + "]"; })
      .Case([&](GetFieldOp o) { return expr(o.getObject(), 1) + "." + memberName(o.getField()); })
      .Case([&](GetStaticOp o) { return javaType(o.getField().split("->").first) + "." + memberName(o.getField()); })
      .Case([&](InvokeOp o) -> std::string {
        StringRef owner = o.getMethod().split("->").first;
        StringRef kind = o.getKind();
        if (kind == "custom")
          return indyText(o, prec);
        std::string mname = memberName(o.getMethod());
        if (kind == "static")
          return javaType(owner) + "." + mname + "(" + args(o.getArgs()) + ")";
        std::string recv = kind == "super" ? "super" : expr(o.getArgs()[0], 1);
        return recv + "." + mname + "(" + args(o.getArgs(), 1) + ")";
      })
      .Case([&](CheckCastOp o) { prec = 2; return "(" + javaType(o.getType()) + ") " + expr(o.getObject(), 2); })
      .Case([&](InstanceOfOp o) { prec = 6; return expr(o.getObject(), 6) + " instanceof " + javaType(o.getType()); })
      .Case([&](ConstOpaqueOp o) -> std::string {
        StringRef v = isa<StringAttr>(o.getValue()) ? cast<StringAttr>(o.getValue()).getValue() : StringRef();
        if (o.getKind() == "method_type")
          return "MethodType(\"" + v.str() + "\")";
        return "MethodHandle(" + v.str() + ")";
      })
      .Default([&](Operation *o) { return "/* " + o->getName().getStringRef().str() + " */"; });
}

std::string Printer::declare(Value v) {
  if (sharedVars.count(v))
    return name(v); // declared at the top
  return typeName(v) + " " + name(v);
}

void Printer::statements(Block *b) {
  for (Operation &op : *b) {
    if (op.hasTrait<OpTrait::IsTerminator>() || skipOps.count(&op))
      continue;
    // new T + T.<init>(args) -> new T(args).
    if (auto inv = dyn_cast<InvokeOp>(op)) {
      if (inv.getKind() == "direct" && inv.getMethod().contains("-><init>(") && !inv.getArgs().empty()) {
        Value recv = inv.getArgs()[0];
        if (auto n = recv.getDefiningOp<NewOp>()) {
          std::string e;
          std::string args;
          for (unsigned i = 1; i < inv.getArgs().size(); ++i)
            args += (i > 1 ? ", " : "") + expr(inv.getArgs()[i], 15);
          e = "new " + javaType(n.getType()) + "(" + args + ")";
          bool used = llvm::any_of(recv.getUsers(), [&](Operation *u) { return u != inv; });
          if (used)
            line(declare(recv) + " = " + e + ";");
          else
            line(e + ";");
          continue;
        }
        if (isa<BlockArgument>(recv) && cast<BlockArgument>(recv).getOwner()->isEntryBlock() &&
            !f->hasAttr("jir.static") && cast<BlockArgument>(recv).getArgNumber() == 0) {
          bool self = inv.getMethod().split("->").first == f.getSymName().split("->").first;
          std::string args;
          for (unsigned i = 1; i < inv.getArgs().size(); ++i)
            args += (i > 1 ? ", " : "") + expr(inv.getArgs()[i], 15);
          line(std::string(self ? "this" : "super") + "(" + args + ");");
          continue;
        }
      }
    }
    if (auto n = dyn_cast<NewOp>(op)) {
      // Printed with its constructor call when that follows.
      bool hasInit = llvm::any_of(n->getResult(0).getUsers(), [](Operation *u) {
        auto inv = dyn_cast<InvokeOp>(u);
        return inv && inv.getKind() == "direct" && inv.getMethod().contains("-><init>(");
      });
      if (hasInit)
        continue;
    }
    // new-array + fill-array-data -> an array initializer.
    if (auto na = dyn_cast<NewArrayOp>(op)) {
      for (Operation *u : na->getResult(0).getUsers())
        if (auto fill = dyn_cast<FillArrayOp>(u); fill && fill->getBlock() == na->getBlock()) {
          std::string init = "new " + javaType(na.getType()) + " {";
          StringRef elem = na.getType().drop_front();
          unsigned i = 0;
          for (int64_t x : fill.getData()) {
            std::string s;
            if (elem == "F") { uint32_t bits = uint32_t(x); float fv; std::memcpy(&fv, &bits, 4); s = shortestDouble(fv, true) + "f"; }
            else if (elem == "D") { double dv; std::memcpy(&dv, &x, 8); s = shortestDouble(dv, false); }
            else if (elem == "Z") s = x ? "true" : "false";
            else if (elem == "C") s = x >= 32 && x < 127 && x != '\'' && x != '\\' ? "'" + std::string(1, char(x)) + "'" : llvm::formatv("'\\u{0:x-4}'", unsigned(x & 0xffff)).str();
            else s = std::to_string(x) + (elem == "J" ? "L" : "");
            init += (i++ ? ", " : "") + s;
          }
          init += "}";
          special[na->getResult(0)] = init;
          skipOps.insert(fill);
          break;
        }
      if (special.count(na->getResult(0)) && na->getResult(0).hasOneUse()) {
        continue;
      }
      if (special.count(na->getResult(0))) {
        line(declare(na->getResult(0)) + " = " + special[na->getResult(0)] + ";");
        names[na->getResult(0)];
        inlinedSet.erase(na->getResult(0));
        special.erase(na->getResult(0));
        continue;
      }
    }
    if (op.getNumResults() >= 1 && op.getResult(0).getType() != Type() && !isa<DispatchOp>(op)) {
      Value r = op.getResult(0);
      bool resultUsed = !r.use_empty();
      if (resultUsed && inlined(r) && !(isa<NewArrayOp>(op) && special.count(r)))
        continue;
      if (resultUsed && special.count(r))
        continue;
      int p;
      std::string e = exprOf(&op, p);
      if (!resultUsed) {
        if (hasSideEffects(&op) || isa<DivOp>(op))
          line(e + ";");
        continue;
      }
      bool usedElsewhere = llvm::any_of(r.getUsers(), [&](Operation *u) { return u->getBlock() != op.getBlock(); });
      if (tryDepth > 0 && usedElsewhere) {
        hoisted.push_back(r);
        line(name(r) + " = " + e + ";");
      } else {
        if (sharedVars.count(r))
          assign(name(r), e, r.getType().isInteger(32) || r.getType().isInteger(64));
        else
          line(declare(r) + " = " + e + ";");
      }
      if (!hasSideEffects(&op))
        pureDecls.insert(name(r));
      continue;
    }
    llvm::TypeSwitch<Operation *>(&op)
        .Case([&](AstoreOp o) { line(expr(o.getArray(), 1) + "[" + expr(o.getIndex(), 15) + "] = " + expr(o.getValue(), 14) + ";"); })
        .Case([&](PutFieldOp o) { line(expr(o.getObject(), 1) + "." + memberName(o.getField()) + " = " + expr(o.getValue(), 14) + ";"); })
        .Case([&](PutStaticOp o) {
          line(javaType(o.getField().split("->").first) + "." + memberName(o.getField()) + " = " + expr(o.getValue(), 14) + ";");
        })
        .Case([&](InvokeOp o) { int p; line(exprOf(o, p) + ";"); })
        .Case([&](MonitorOp o) { line(std::string(o.getEnter() ? "monitor_enter(" : "monitor_exit(") + expr(o.getObject(), 15) + ");"); })
        .Case([&](FillArrayOp o) {
          std::string d;
          unsigned i = 0;
          for (int64_t x : o.getData()) d += (i++ ? ", " : "") + std::to_string(x);
          line("fill(" + expr(o.getArray(), 15) + ", {" + d + "});");
        })
        .Default([&](Operation *o) { int p; line(exprOf(o, p) + ";"); });
  }
}

/// `n = e;` as `n++`, `n--` or `n += ...` where that reads better (ints).
void Printer::assign(const std::string &n, const std::string &e, bool isInt) {
  if (e == n) // a source variable assigned to itself
    return;
  if (isInt && (e == n + " + 1" || e == n + " + 1L"))
    return line(n + "++;");
  if (isInt && (e == n + " - 1" || e == n + " + -1" || e == n + " - 1L" || e == n + " + -1L"))
    return line(n + "--;");
  if (isInt && StringRef(e).starts_with(n + " + ")) {
    std::string r = e.substr(n.size() + 3);
    if (r.size() > 2 && r.front() == '(' && r.back() == ')') {
      int depth = 0;
      bool whole = true;
      for (size_t k = 0; k < r.size(); ++k) {
        depth += r[k] == '(' ? 1 : r[k] == ')' ? -1 : 0;
        if (depth == 0 && k + 1 < r.size())
          whole = false;
      }
      if (whole)
        r = r.substr(1, r.size() - 2);
    }
    return line(n + " += " + r + ";");
  }
  line(n + " = " + e + ";");
}

/// True if an edge assigns nothing visible: every argument receives itself
/// or the same source variable.
bool Printer::edgeIsNoop(Block *dest, ValueRange args) {
  for (unsigned i = 0; i < args.size(); ++i) {
    Value a = dest->getArgument(i);
    if (args[i] != a && !(sharedVars.count(a) && names.count(args[i]) && names[args[i]] == name(a)))
      return false;
  }
  return true;
}

/// Assignments of the block arguments of `dest` for an edge (parallel copy).
void Printer::copies(Block *dest, ValueRange args, unsigned skip) {
  llvm::SmallVector<std::pair<Value, Value>> moves; // (arg, value)
  for (unsigned i = 0; i < args.size(); ++i) {
    Value a = dest->getArgument(skip + i);
    if (args[i] != a)
      moves.push_back({a, args[i]});
  }
  // Sources that are assigned earlier in the same copy need a temporary.
  llvm::DenseSet<Value> assigned;
  std::vector<std::string> pre;
  for (auto &[a, v] : moves) {
    bool clobbered = false;
    for (auto &[a2, v2] : moves)
      if (a2 != a && v2 == a) clobbered = true;
    (void)clobbered;
  }
  for (size_t i = 0; i < moves.size(); ++i) {
    for (size_t j = 0; j < i; ++j)
      if (moves[i].second == moves[j].first) {
        std::string t = "tmp" + std::to_string(nameCount["tmp"]++);
        line(typeName(moves[j].first) + " " + t + " = " + name(moves[j].first) + ";");
        names[moves[j].first]; // keep
        // Replace the later use by the temporary.
        special[moves[i].second] = t;
      }
  }
  for (auto &[a, v] : moves) {
    std::string e = special.count(v) && !v.getDefiningOp() ? special[v] : expr(v, 14);
    assign(name(a), e, a.getType().isInteger(32) || a.getType().isInteger(64));
  }
  for (auto &[a, v] : moves)
    if (!v.getDefiningOp())
      special.erase(v);
}

Block *Printer::followOf(Block *b) {
  Block *ip = pdom.getNode(b) && pdom.getNode(b)->getIDom() ? pdom.getNode(b)->getIDom()->getBlock() : nullptr;
  if (ip && !inLoop(ip))
    return loopStack.empty() ? ip : loopStack.back()->exit;
  return ip;
}

void Printer::edge(Block *from, Block *to, ValueRange args, Block *follow) {
  copies(to, args);
  if (loopJump(to) || to == follow)
    return;
  emit(to, follow);
}

void Printer::emit(Block *b, Block *follow) {
  while (b && b != follow) {
    if (emitted.count(b)) {
      needLabel.insert(b);
      line("goto L" + std::to_string(blockIds[b]) + ";");
      return;
    }
    const Loop *l = loopOf(b);
    if (l && (loopStack.empty() || loopStack.back() != l)) {
      out += "@@LABEL:L" + std::to_string(blockIds[b]) + "@@";
      // `while (c)`: the header only tests, one side leaves the loop.
      auto br = dyn_cast<cf::CondBranchOp>(b->getTerminator());
      bool pureHeader = br && llvm::all_of(b->without_terminator(), [&](Operation &op) {
        return op.getNumResults() == 1 && inlined(op.getResult(0));
      });
      if (pureHeader && br.getFalseDest() == l->exit && br.getFalseDestOperands().empty() &&
          br.getTrueDest() != l->exit) {
        emitted.insert(b);
        line("while (" + cond(br.getCondition(), false) + ") {");
        ++indent;
        loopStack.push_back(l);
        loopSwitchDepth.push_back(switchDepth);
        edge(b, br.getTrueDest(), br.getTrueDestOperands(), nullptr);
      } else if (pureHeader && br.getTrueDest() == l->exit && br.getTrueDestOperands().empty() &&
                 br.getFalseDest() != l->exit) {
        emitted.insert(b);
        line("while (" + cond(br.getCondition(), true) + ") {");
        ++indent;
        loopStack.push_back(l);
        loopSwitchDepth.push_back(switchDepth);
        edge(b, br.getFalseDest(), br.getFalseDestOperands(), nullptr);
      } else {
        line("while (true) {");
        ++indent;
        loopStack.push_back(l);
        loopSwitchDepth.push_back(switchDepth);
        emit(emitOne(b, nullptr), nullptr);
      }
      loopStack.pop_back();
      loopSwitchDepth.pop_back();
      --indent;
      line("}");
      b = l->exit;
      continue;
    }
    b = emitOne(b, follow);
  }
}

/// Whether the last printed statement leaves the current block.
bool Printer::endsFlow() {
  size_t e = out.find_last_not_of(" \n");
  if (e == std::string::npos)
    return false;
  size_t b = out.rfind('\n', e);
  StringRef l = StringRef(out).slice(b == std::string::npos ? 0 : b + 1, e + 1);
  size_t m = l.rfind("@@");
  if (m != StringRef::npos)
    l = l.drop_front(m + 2);
  l = l.trim();
  return l.starts_with("return") || l.starts_with("throw ") || l == "break;" || l == "continue;" || l.starts_with("goto ");
}

/// Jumps to the innermost loop's header or exit; true if one was printed.
bool Printer::loopJump(Block *to) {
  if (loopStack.empty())
    return false;
  if (to == loopStack.back()->header) {
    line("continue;");
    return true;
  }
  if (to == loopStack.back()->exit) {
    // Inside a switch, a plain break would only leave the switch.
    if (switchDepth > loopSwitchDepth.back()) {
      needLabel.insert(loopStack.back()->header);
      line("break L" + std::to_string(blockIds[loopStack.back()->header]) + ";");
    } else {
      line("break;");
    }
    return true;
  }
  return false;
}

Block *Printer::emitOne(Block *b, Block *follow) {
  emitted.insert(b);
  out += "@@LABEL:L" + std::to_string(blockIds[b]) + "@@";
  Operation *t = b->getTerminator();

  // try chain: blocks ending in dispatches to the same handlers.
  if (auto d = dyn_cast<DispatchOp>(t)) {
    SmallVector<Block *> handlers(d.getHandlers().begin(), d.getHandlers().end());
    ArrayAttr types = d.getTypes();
    auto realThrow = [](DispatchOp x) {
      Operation *def = x.getException().getDefiningOp();
      return def && mayThrow(def) && def->hasAttr("in_try") && def->getResults().back() == x.getException();
    };
    Block *fol = followOf(b);
    DispatchOp last = d;
    if (!realThrow(d)) {
      // `throw` inside a try range.
      statements(b);
      std::string to;
      for (unsigned i = 0; i < handlers.size(); ++i) {
        needLabel.insert(handlers[i]);
        StringRef ty = cast<StringAttr>(types[i]).getValue();
        to += (i ? ", " : "") + (ty.empty() ? std::string("Throwable") : javaType(ty)) + " -> L" + std::to_string(blockIds[handlers[i]]);
        orphans.push_back(handlers[i]);
      }
      line("throw " + expr(d.getException(), 15) + ";  // caught: " + to);
      return nullptr;
    } else {
      line("try {");
      ++indent;
      ++tryDepth;
      Block *cur = b;
      while (true) {
        emitted.insert(cur);
        statements(cur);
        Block *n = last.getNormal();
        auto nd = dyn_cast<DispatchOp>(n->getTerminator());
        if (!nd || n->getSinglePredecessor() != cur || emitted.count(n) || nd.getTypes() != types ||
            !llvm::equal(nd.getHandlers(), handlers) || !realThrow(nd))
          break;
        copies(n, last.getNormalOperands());
        cur = n;
        last = nd;
      }
      --tryDepth;
      --indent;
    }
    // After a catch, Java continues behind the try statement, which is the
    // normal continuation only if the handler meets it there; otherwise the
    // handler jumps to where it meets the normal path.
    Block *n0 = last.getNormal();
    for (unsigned i = 0; i < handlers.size(); ++i) {
      StringRef ty = cast<StringAttr>(types[i]).getValue();
      Block *h = handlers[i];
      line("} catch (" + (ty.empty() ? std::string("Throwable") : javaType(ty)) + " " + name(h->getArgument(0)) + ") {");
      ++indent;
      copies(h, last.getHandlerOperands()[i], 1);
      Block *hf = pdom.findNearestCommonDominator(n0, h);
      if (!hf || (!loopStack.empty() && !inLoop(hf)))
        hf = fol;
      if (!loopJump(h) && h != hf)
        emit(h, hf);
      if (hf && hf != n0 && !endsFlow() && !loopJump(hf)) {
        needLabel.insert(hf);
        line("goto L" + std::to_string(blockIds[hf]) + ";");
      }
      --indent;
    }
    line("}");
    Block *n = last.getNormal();
    if (!realThrow(d))
      return fol;
    copies(n, last.getNormalOperands());
    if (loopJump(n))
      return nullptr;
    return n;
  }

  statements(b);
  if (auto r = dyn_cast<ReturnOp>(t)) {
    std::string v;
    if (r.getValue()) {
      auto k = r.getValue().getDefiningOp<arith::ConstantOp>();
      if (k && f.getSymName().ends_with(")Z"))
        v = cast<IntegerAttr>(k.getValue()).getValue().isZero() ? "false" : "true";
      else
        v = expr(r.getValue(), 15);
    }
    line(r.getValue() ? "return " + v + ";" : "return;");
    return nullptr;
  }
  if (auto th = dyn_cast<ThrowOp>(t)) {
    line("throw " + expr(th.getException(), 15) + ";");
    return nullptr;
  }
  if (auto br = dyn_cast<cf::BranchOp>(t)) {
    copies(br.getDest(), br.getDestOperands());
    if (loopJump(br.getDest()))
      return nullptr;
    return br.getDest();
  }
  if (auto br = dyn_cast<cf::CondBranchOp>(t)) {
    Block *tt = br.getTrueDest(), *ff = br.getFalseDest();
    // One side leaves or restarts the loop: `if (c) break;` and go on.
    auto isLoopJump = [&](Block *x) {
      return !loopStack.empty() && (x == loopStack.back()->header || x == loopStack.back()->exit);
    };
    if (isLoopJump(tt) && br.getTrueDestOperands().empty() && !isLoopJump(ff)) {
      line("if (" + cond(br.getCondition(), false) + ") " + (tt == loopStack.back()->exit ? "break;" : "continue;"));
      copies(ff, br.getFalseDestOperands());
      return ff;
    }
    if (isLoopJump(ff) && br.getFalseDestOperands().empty() && !isLoopJump(tt)) {
      line("if (" + cond(br.getCondition(), true) + ") " + (ff == loopStack.back()->exit ? "break;" : "continue;"));
      copies(tt, br.getTrueDestOperands());
      return tt;
    }
    Block *fol = followOf(b);
    if (follow && fol && fol != follow && !dom.dominates(b, fol))
      fol = follow;
    if (fol && isLoopJump(fol))
      fol = nullptr;
    bool tEmpty = tt == fol && edgeIsNoop(tt, br.getTrueDestOperands());
    bool fEmpty = ff == fol && edgeIsNoop(ff, br.getFalseDestOperands());
    if (tEmpty && !fEmpty) {
      line("if (" + cond(br.getCondition(), true) + ") {");
      ++indent;
      edge(b, ff, br.getFalseDestOperands(), fol);
      --indent;
      line("}");
    } else {
      line("if (" + cond(br.getCondition(), false) + ") {");
      ++indent;
      edge(b, tt, br.getTrueDestOperands(), fol);
      --indent;
      if (!fEmpty) {
        line("} else {");
        ++indent;
        edge(b, ff, br.getFalseDestOperands(), fol);
        --indent;
      }
      line("}");
    }
    if (fol && !loopStack.empty() && (fol == loopStack.back()->header || fol == loopStack.back()->exit))
      return nullptr;
    return fol;
  }
  if (auto sw = dyn_cast<cf::SwitchOp>(t)) {
    Block *fol = followOf(b);
    line("switch (" + expr(sw.getFlag(), 15) + ") {");
    ++switchDepth;
    auto cases = sw.getCaseValues();
    std::vector<std::pair<Block *, std::vector<std::string>>> groups;
    std::vector<unsigned> firstIdx;
    unsigned i = 0;
    if (cases)
      for (APInt c : cases->getValues<APInt>()) {
        Block *dst = sw.getCaseDestinations()[i];
        std::string lbl = std::to_string(int32_t(c.getZExtValue()));
        if (!groups.empty() && groups.back().first == dst && sw.getCaseOperands(i).empty())
          groups.back().second.push_back(lbl);
        else
          groups.push_back({dst, {lbl}}), firstIdx.push_back(i);
        ++i;
      }
    for (size_t g = 0; g < groups.size(); ++g) {
      for (auto &lbl : groups[g].second)
        line("case " + lbl + ":");
      ++indent;
      edge(b, groups[g].first, sw.getCaseOperands(firstIdx[g]), fol);
      if (!endsFlow())
        line("break;");
      --indent;
    }
    line("default:");
    ++indent;
    edge(b, sw.getDefaultDestination(), sw.getDefaultOperands(), fol);
    --indent;
    --switchDepth;
    line("}");
    if (fol && !loopStack.empty() && (fol == loopStack.back()->header || fol == loopStack.back()->exit))
      return nullptr;
    return fol;
  }
  line("/* unhandled terminator " + t->getName().getStringRef().str() + " */");
  return nullptr;
}

void Printer::print() {
  // Blocks in reverse postorder, loops from back edges.
  unsigned id = 0;
  for (Block &b : f.getBody())
    blockIds[&b] = id++;
  for (Block &b : f.getBody()) {
    for (Block *s : b.getSuccessors()) {
      if (!dom.dominates(s, &b))
        continue;
      Loop &l = loops[s];
      l.header = s;
      // Natural loop of the back edge b -> s.
      SmallVector<Block *> work = {&b};
      l.body.insert(s);
      while (!work.empty()) {
        Block *x = work.pop_back_val();
        if (!l.body.insert(x).second)
          continue;
        for (Block *p : x->getPredecessors())
          work.push_back(p);
      }
    }
  }
  for (auto &[h, l] : loops) {
    // Exit: the successor outside the loop that comes first in block order.
    Block *best = nullptr;
    for (Block *x : l.body)
      for (Block *s : x->getSuccessors())
        if (!l.body.count(s) && (!best || blockIds[s] < blockIds[best]))
          best = s;
    l.exit = best;
  }

  assignDebugNames();

  // Header: signature.
  StringRef sym = f.getSymName();
  auto [owner, rest] = sym.split("->");
  StringRef mname = rest.split('(').first;
  std::vector<std::string> ps;
  std::string ret;
  splitProto(protoOfMethod(sym), ps, ret);
  int32_t access = f->getAttrOfType<IntegerAttr>("jir.access") ? int32_t(f->getAttrOfType<IntegerAttr>("jir.access").getInt()) : 0;
  std::string mods;
  if (access & 0x1) mods += "public ";
  if (access & 0x2) mods += "private ";
  if (access & 0x4) mods += "protected ";
  if (access & 0x8) mods += "static ";
  if (access & 0x10) mods += "final ";
  if (access & 0x20 || access & 0x20000) mods += "synchronized ";
  std::string sig = mods;
  if (mname == "<init>")
    sig += javaType(owner);
  else if (mname == "<clinit>")
    sig = "static ";
  else
    sig += javaType(ret) + " " + memberName(sym);
  Block &entry = f.getBody().front();
  if (mname != "<clinit>") {
    sig += "(";
    unsigned first = f->hasAttr("jir.static") ? 0 : 1;
    for (unsigned i = first; i < entry.getNumArguments(); ++i)
      sig += (i > first ? ", " : "") + javaType(ps[i - first]) + " " + name(entry.getArgument(i));
    sig += ")";
  }
  if (!f->hasAttr("jir.static"))
    name(entry.getArgument(0));

  emit(&entry, nullptr);
  while (!orphans.empty()) {
    Block *o = orphans.back();
    orphans.pop_back();
    if (emitted.count(o))
      continue;
    needLabel.insert(o);
    loopStack.clear();
    loopSwitchDepth.clear();
    emit(o, nullptr);
  }

  // Declarations of the block-argument variables.
  std::string decls;
  for (Block &b : f.getBody()) {
    if (b.isEntryBlock())
      continue;
    for (BlockArgument a : b.getArguments()) {
      bool isExc = a.getArgNumber() == 0 && llvm::any_of(b.getPredecessors(), [](Block *p) { return isa<DispatchOp>(p->getTerminator()); });
      if (!isExc && !a.use_empty() && !sharedVars.count(a))
        decls += "    " + declare(a) + ";\n";
    }
  }
  for (auto &[t, n] : sharedDecls)
    decls += "    " + t + " " + n + ";\n";
  for (Value v : hoisted)
    if (!sharedVars.count(v))
      decls += "    " + declare(v) + ";\n";
  // Resolve label markers: keep labels that are jumped to.
  std::string text;
  std::set<unsigned> printedLabels;
  size_t pos = 0;
  while (true) {
    size_t m = out.find("@@LABEL:", pos);
    if (m == std::string::npos) {
      text += out.substr(pos);
      break;
    }
    text += out.substr(pos, m - pos);
    size_t e = out.find("@@", m + 8);
    std::string lbl = out.substr(m + 8, e - m - 8);
    pos = e + 2;
    unsigned bid = unsigned(std::stoul(lbl.substr(1)));
    if (llvm::any_of(needLabel, [&](Block *b) { return blockIds[b] == bid; }) && printedLabels.insert(bid).second)
      text += lbl + ":\n";
  }
  // Drop `continue;` that ends a loop body and `return;` that ends the method.
  std::vector<std::string> lines;
  {
    size_t p = 0;
    while (p < text.size()) {
      size_t e = text.find('\n', p);
      lines.push_back(text.substr(p, e - p));
      p = e + 1;
    }
  }
  auto indentOf = [](const std::string &l) { return l.find_first_not_of(' '); };
  {
    // Declarations of pure values whose variable is never read.
    std::string all = decls + text;
    auto countWord = [&](StringRef w) {
      unsigned n = 0;
      for (size_t p = all.find(w.str()); p != std::string::npos; p = all.find(w.str(), p + 1)) {
        bool l = p == 0 || !(isalnum(all[p - 1]) || all[p - 1] == '_');
        bool r = p + w.size() >= all.size() || !(isalnum(all[p + w.size()]) || all[p + w.size()] == '_');
        n += l && r;
      }
      return n;
    };
    std::vector<std::string> kept;
    for (const std::string &l : lines) {
      StringRef t = StringRef(l).trim();
      size_t eq = t.find(" = ");
      if (eq != StringRef::npos && t.ends_with(";")) {
        StringRef lhs = t.take_front(eq);
        StringRef var = lhs.rsplit(' ').second.empty() ? lhs : lhs.rsplit(' ').second;
        if (lhs.contains(' ') && pureDecls.contains(var) && countWord(var) == 1)
          continue;
      }
      kept.push_back(l);
    }
    lines = kept;
  }
  std::string cleaned;
  for (size_t i = 0; i < lines.size(); ++i) {
    StringRef l = StringRef(lines[i]).trim();
    if (l == "continue;" && i + 1 < lines.size() && StringRef(lines[i + 1]).trim() == "}" &&
        indentOf(lines[i + 1]) + 4 == indentOf(lines[i])) {
      // Only if that brace closes a loop (the matching opener is a while).
      size_t want = indentOf(lines[i + 1]);
      bool isLoop = false;
      for (size_t k = i; k-- > 0;)
        if (indentOf(lines[k]) == want) {
          isLoop = StringRef(lines[k]).trim().starts_with("while");
          break;
        }
      if (isLoop)
        continue;
    }
    if (l == "return;" && i + 1 == lines.size() && indentOf(lines[i]) == 4)
      continue;
    cleaned += lines[i] + "\n";
  }
  os << sig << " {\n" << decls << cleaned << "}\n";
}

} // namespace

void kraftwerk::jir::printPseudoJava(func::FuncOp f, llvm::raw_ostream &os,
                                     const llvm::StringMap<std::string> *names,
                                     bool mark) {
  const llvm::StringMap<std::string> *saved = userNames;
  bool savedMark = markDecrypted;
  userNames = names;
  markDecrypted = mark;
  Printer(f, os).print();
  userNames = saved;
  markDecrypted = savedMark;
}

std::vector<DecryptedMark>
kraftwerk::jir::extractDecryptedMarks(std::string &text) {
  std::vector<DecryptedMark> marks;
  std::string out;
  out.reserve(text.size());
  unsigned line = 1, col = 0;
  for (size_t i = 0; i < text.size();) {
    char c = text[i];
    if (c == kMarkBegin) {
      size_t mid = text.find(kMarkMid, i + 1);
      size_t end = mid == std::string::npos ? mid : text.find(kMarkEnd, mid + 1);
      if (end == std::string::npos) { // malformed: drop the marker
        ++i;
        continue;
      }
      DecryptedMark m;
      m.line = line;
      m.col = col;
      m.literal = text.substr(i + 1, mid - i - 1);
      m.len = unsigned(m.literal.size());
      m.method = text.substr(mid + 1, end - mid - 1);
      out += m.literal;
      col += m.len; // literals are on one line (escaped)
      marks.push_back(std::move(m));
      i = end + 1;
      continue;
    }
    out += c;
    if (c == '\n') {
      ++line;
      col = 0;
    } else {
      ++col;
    }
    ++i;
  }
  text = std::move(out);
  return marks;
}
