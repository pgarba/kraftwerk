//===- SemanticsCore.td - Shared instruction semantics spec language -----===//
//
// The parts of the spec language every front end shares: SemOp classes,
// bind/set/lanes, and the value operations of common::SemCore. Each
// architecture's SemanticsBase.td adds its operands, statements and `Sem`
// class; kraftwerk-tblgen turns the records into calls on that
// architecture's SemBuilder (see utils/kraftwerk-tblgen/kraftwerk-tblgen.cpp
// for the grammar).
//
//===----------------------------------------------------------------------===//

// One SemBuilder method.
class SemOp<string fn, bit literalsAsLike = 0, bit isStmt = 0,
            string setter = ""> {
  string Fn = fn;
  bit LiteralsAsLike = literalsAsLike;
  bit IsStmt = isStmt;
  string Setter = setter;
}
class ArithOp<string fn> : SemOp<fn, 1>;
class StmtOp<string fn> : SemOp<fn, 0, 1>;

// Statements and forms handled by the emitter itself.
def bind : SemOp<"">;
def set : SemOp<"">;
def setif : SemOp<"">;   // (setif TARGET, COND, V): op and acc only
def lanes : SemOp<"">;   // (lanes LW, $x[, $y], A[, B], EXPR)

// Value operations; int literals take the type of the first value operand.
def add  : ArithOp<"add">;
def sub  : ArithOp<"sub">;
def mul  : ArithOp<"mul">;
def and  : ArithOp<"and_">;
def or   : ArithOp<"or_">;
def xor  : ArithOp<"xor_">;
def not  : ArithOp<"not_">;
def neg  : ArithOp<"neg">;
def shl  : ArithOp<"shl">;
def lshr : ArithOp<"lshr">;
def ashr : ArithOp<"ashr">;
def rol  : ArithOp<"rol">;
def ror  : ArithOp<"ror">;
def umulhi : ArithOp<"umulhi">;
def smulhi : ArithOp<"smulhi">;
def udiv : ArithOp<"udiv">;
def sdiv : ArithOp<"sdiv">;
def urem : ArithOp<"urem">;
def srem : ArithOp<"srem">;
def select : ArithOp<"select">;
def eq   : ArithOp<"eq">;
def ne   : ArithOp<"ne">;
def ult  : ArithOp<"ult">;
def slt  : ArithOp<"slt">;
def bswap : ArithOp<"bswap">;
def testbit : ArithOp<"bit">;       // (testbit V, I): i1
def bitmask : ArithOp<"bitmask">;   // (bitmask LIKE, I): 1 << I
def pdep : SemOp<"pdep">;           // (pdep SRC, MASK)
def pext : SemOp<"pext">;           // (pext SRC, MASK)
def concat : ArithOp<"concat">;     // (concat HI, LO)
def ugt  : ArithOp<"ugt">;
def sgt  : ArithOp<"sgt">;
def umin : ArithOp<"umin">;
def umax : ArithOp<"umax">;
def smin : ArithOp<"smin">;
def smax : ArithOp<"smax">;
def ctlz : SemOp<"ctlz">;           // width for 0
def cttz : SemOp<"cttz">;
def ctpop : SemOp<"ctpop">;
def ssat : SemOp<"ssat">;           // (ssat W, V): signed V to signed W bits
def usat : SemOp<"usat">;           // (usat W, V): signed V to unsigned W
def hadd : SemOp<"hadd">;           // (hadd LW, V): sum of lanes
def shuffle : SemOp<"shuffle">;     // (shuffle LW, SRC, IMM): see SemBuilder
def insertlane : SemOp<"insertLane">; // (insertlane LW, DST, V, IMM)
def blend : SemOp<"blend">;         // (blend LW, A, B, IMM)
def splat : SemOp<"splat">;         // (splat N, V): N copies of V
def blendv : SemOp<"blendv">;       // (blendv LW, A, B, MASK): top bits
def maskload : SemOp<"maskLoad">;   // (maskload LW, ADDR, MASK)
def fma : SemOp<"fma">;             // (fma A, B, C): A*B+C, one rounding
def fneg : SemOp<"fneg">;           // (fneg A): sign bit flipped
// Scalar IEEE ops on 32/64-bit patterns, default MXCSR.
def fadd : SemOp<"fadd">;
def fsub : SemOp<"fsub">;
def fmul : SemOp<"fmul">;
def fdiv : SemOp<"fdiv">;
def fsqrt : SemOp<"fsqrt">;
def fround : SemOp<"fround">;       // to integral, ties to even (MXCSR default)
def sitofp : SemOp<"sitofp">;       // (sitofp FW, V)
def fpconv : SemOp<"fpconv">;       // (fpconv FW, F); FW 16 = half
def crc32c : SemOp<"crc32c">;       // (crc32c CRC32, DATA)
def zext : SemOp<"zext">;           // (zext W, V)
def sext : SemOp<"sext">;           // (sext W, V)
def trunc : SemOp<"trunc">;         // (trunc W, V)
def slice : SemOp<"slice">;         // (slice V, OFF, W)
def load : SemOp<"load">;           // (load W, ADDR)
def widen : SemOp<"widen">;         // (widen V): zext to twice the width
def swiden : SemOp<"swiden">;       // (swiden V): sext to twice the width

// Statements.
def flags : StmtOp<"flags">;            // (flags FOP, args...)
def shiftflags : StmtOp<"shiftFlags">;  // (shiftflags FOP, A, COUNT)
def store : StmtOp<"store">;            // (store ADDR, V)
def jump : StmtOp<"jump">;              // (jump TARGET)
def branch : StmtOp<"branch">;          // (branch COND, TARGET)
def call : StmtOp<"call">;              // (call TARGET)
def ret : StmtOp<"ret">;                // (ret) | (ret EXTRA)
def trap : StmtOp<"trap">;
def maskstore : StmtOp<"maskStore">;    // (maskstore LW, ADDR, MASK, V)

// Constants, flags and the next instruction's address.
def flagof : SemOp<"flagOf">;                 // (flagof F, FOP, args...)
def nextpc : SemOp<"nextPc">;
def cst   : SemOp<"cst">;                     // (cst V, W)
def undef : SemOp<"undef">;                   // (undef W)

// Symbolic arguments: architecture registers (Reg::NAME), flags
// (FlagKind::NAME), flag operations (FlagOp::NAME), condition codes
// (CondCode::NAME).
class Reg<string n> { string Name = n; }
class FlagK<string n> { string Name = n; }
class FOp<string n> { string Name = n; }
class CC<string n> { string Name = n; }

// mach.flag operations (FlagSemantics.cpp).
def F_add : FOp<"add">;   def F_sub : FOp<"sub">;   def F_adc : FOp<"adc">;
def F_sbb : FOp<"sbb">;   def F_logic : FOp<"logic">; def F_inc : FOp<"inc">;
def F_dec : FOp<"dec">;   def F_neg : FOp<"neg">;   def F_shl : FOp<"shl">;
def F_shr : FOp<"shr">;   def F_sar : FOp<"sar">;   def F_rol : FOp<"rol">;
def F_ror : FOp<"ror">;   def F_umul : FOp<"umul">; def F_smul : FOp<"smul">;
