//===- SemanticsBase.td - Instruction semantics spec language ------------===//
//
// A semantic is a list of statements over SemOps; kraftwerk-tblgen
// (-gen-x86-semantics) turns each into calls on kraftwerk::x86::SemBuilder.
// See utils/kraftwerk-tblgen/kraftwerk-tblgen.cpp for the grammar.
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

// Operands and machine state. Reads see the state at instruction start.
// An XMM register operand always reads all 128 bits; narrower writes go to
// its low bits and keep the rest (VEX: and zero bits 128..255). A YMM
// operand reads and writes 256 bits.
def op    : SemOp<"op", 0, 0, "setOp">;       // (op N)
def addr  : SemOp<"addr">;                    // (addr N): effective address
def gpr   : SemOp<"gpr", 0, 0, "setGpr">;     // (gpr R): full 64 bits
def reg   : SemOp<"reg", 0, 0, "setReg">;     // (reg R, W)
def acc   : SemOp<"acc", 0, 0, "setAcc">;     // (acc R): R at width of op 0
def flag  : SemOp<"flag", 0, 0, "setFlag">;   // (flag F)
def seg   : SemOp<"seg", 0, 0, "setSeg">;     // (seg 0) fs base, (seg 1) gs
def xmm   : SemOp<"xmm", 0, 0, "setXmm">;     // (xmm N): implicit xmm N
def flagof : SemOp<"flagOf">;                 // (flagof F, FOP, args...)
def cond  : SemOp<"cond">;                    // (cond CC)
def nextpc : SemOp<"nextPc">;
def bytes : SemOp<"bytes">;                   // (bytes N): op width in bytes
def wbits : SemOp<"wbits">;                   // (wbits N): op width, op-typed
def cst   : SemOp<"cst">;                     // (cst V, W)
def undef : SemOp<"undef">;                   // (undef W)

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
def fcmpmask : SemOp<"fcmpMask">;   // (fcmpmask IMM, A, B)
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
def fmin : SemOp<"fmin">;           // x86 minss: b unless a < b
def fmax : SemOp<"fmax">;
def fsqrt : SemOp<"fsqrt">;
def fround : SemOp<"fround">;       // to integral, ties to even (MXCSR default)
def froundimm : SemOp<"froundImm">; // (froundimm IMM, F): roundss modes
def sitofp : SemOp<"sitofp">;       // (sitofp FW, V)
def fptosi : SemOp<"fptosi">;       // (fptosi W, F): truncating, indefinite
def fpconv : SemOp<"fpconv">;       // (fpconv FW, F); FW 16 = half
def fptohalf : SemOp<"fpToHalf">;   // (fptohalf IMM, F): vcvtps2ph
def crc32c : SemOp<"crc32c">;       // (crc32c CRC32, DATA)
// (intrin "KIND", W, ARGS...): a W-bit result of an x86 operation that LLVM
// has an intrinsic for (AES-NI, SSE4.2 string compares); a mach.opaque
// "x86.KIND" that MachToLLVM lowers to the intrinsic.
def intrin : SemOp<"intrin">;
def cpuid : SemOp<"cpuid">;         // (cpuid EAX, ECX): i128 eax|ebx|ecx|edx
def xgetbv : SemOp<"xgetbv">;       // (xgetbv ECX): i64 edx:eax
def rdtsc : SemOp<"rdtsc">;         // (rdtsc): i64 edx:eax
def rdrand : SemOp<"rdrand">;       // (rdrand N): CF:value at op N width
def rdseed : SemOp<"rdseed">;
def shcount : SemOp<"shcount">;     // (shcount C): x86-masked shift count
def zext : SemOp<"zext">;           // (zext W, V)
def sext : SemOp<"sext">;           // (sext W, V)
def trunc : SemOp<"trunc">;         // (trunc W, V)
def slice : SemOp<"slice">;         // (slice V, OFF, W)
def resize : SemOp<"resize">;       // (resize N, V): zext/trunc to op N width
def zextto : SemOp<"zextto">;       // (zextto N, V)
def sextto : SemOp<"sextto">;       // (sextto N, V)
def load : SemOp<"load">;           // (load W, ADDR)
def pop  : SemOp<"pop">;            // (pop N): pop at width of op N
def widen : SemOp<"widen">;         // (widen V): zext to twice the width
def swiden : SemOp<"swiden">;       // (swiden V): sext to twice the width

// Statements.
def flags : StmtOp<"flags">;            // (flags FOP, args...)
def shiftflags : StmtOp<"shiftFlags">;  // (shiftflags FOP, A, COUNT)
def store : StmtOp<"store">;            // (store ADDR, V)
def push : StmtOp<"push">;              // (push V)
def jump : StmtOp<"jump">;              // (jump TARGET)
def branch : StmtOp<"branch">;          // (branch COND, TARGET)
def call : StmtOp<"call">;              // (call TARGET)
def ret : StmtOp<"ret">;                // (ret) | (ret EXTRA)
def trap : StmtOp<"trap">;
def fcmpflags : StmtOp<"fcmpFlags">;    // (fcmpflags A, B): ucomiss flags
def maskstore : StmtOp<"maskStore">;    // (maskstore LW, ADDR, MASK, V)
def zeroupper : StmtOp<"zeroUpper">;    // vzeroupper
def zeroall : StmtOp<"zeroAll">;        // vzeroall

// Symbolic arguments.
class Reg<string n> { string Name = n; }
class FlagK<string n> { string Name = n; }
class FOp<string n> { string Name = n; }
class CC<string n> { string Name = n; }

def RAX : Reg<"RAX">; def RCX : Reg<"RCX">; def RDX : Reg<"RDX">;
def RBX : Reg<"RBX">; def RSP : Reg<"RSP">; def RBP : Reg<"RBP">;
def RSI : Reg<"RSI">; def RDI : Reg<"RDI">;

def CF : FlagK<"cf">; def PF : FlagK<"pf">; def AF : FlagK<"af">;
def ZF : FlagK<"zf">; def SF : FlagK<"sf">; def OF : FlagK<"of">;

def F_add : FOp<"add">;   def F_sub : FOp<"sub">;   def F_adc : FOp<"adc">;
def F_sbb : FOp<"sbb">;   def F_logic : FOp<"logic">; def F_inc : FOp<"inc">;
def F_dec : FOp<"dec">;   def F_neg : FOp<"neg">;   def F_shl : FOp<"shl">;
def F_shr : FOp<"shr">;   def F_sar : FOp<"sar">;   def F_rol : FOp<"rol">;
def F_ror : FOp<"ror">;   def F_umul : FOp<"umul">; def F_smul : FOp<"smul">;

def CC_O : CC<"O">;   def CC_NO : CC<"NO">;   def CC_B : CC<"B">;
def CC_NB : CC<"NB">; def CC_Z : CC<"Z">;     def CC_NZ : CC<"NZ">;
def CC_BE : CC<"BE">; def CC_NBE : CC<"NBE">; def CC_S : CC<"S">;
def CC_NS : CC<"NS">; def CC_P : CC<"P">;     def CC_NP : CC<"NP">;
def CC_L : CC<"L">;   def CC_NL : CC<"NL">;   def CC_LE : CC<"LE">;
def CC_NLE : CC<"NLE">;

// One semantic. Candidates for a mnemonic are tried in definition order.
class Sem<list<string> mnemonics, list<dag> body> {
  list<string> Mnemonics = mnemonics;
  list<dag> Body = body;
  string Operands = ""; // SemBuilder::matches pattern, "" = any
  int Width = 0;        // instruction operand width filter, 0 = any
}
