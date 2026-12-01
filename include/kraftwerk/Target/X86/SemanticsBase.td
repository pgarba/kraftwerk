//===- SemanticsBase.td - x86 instruction semantics spec language --------===//
//
// x86 operands, machine state and statements on top of the shared core
// (kraftwerk-tblgen -gen-x86-semantics drives kraftwerk::x86::SemBuilder).
//
//===----------------------------------------------------------------------===//

include "kraftwerk/Target/Common/SemanticsCore.td"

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
def cond  : SemOp<"cond">;                    // (cond CC)
def bytes : SemOp<"bytes">;                   // (bytes N): op width in bytes
def wbits : SemOp<"wbits">;                   // (wbits N): op width, op-typed

// x86-specific values.
def fcmpmask : SemOp<"fcmpMask">;   // (fcmpmask IMM, A, B)
def fmin : SemOp<"fmin">;           // x86 minss: b unless a < b
def fmax : SemOp<"fmax">;
def froundimm : SemOp<"froundImm">; // (froundimm IMM, F): roundss modes
def fptosi : SemOp<"fptosi">;       // (fptosi W, F): truncating, indefinite
def fptohalf : SemOp<"fpToHalf">;   // (fptohalf IMM, F): vcvtps2ph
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
def resize : SemOp<"resize">;       // (resize N, V): zext/trunc to op N width
def zextto : SemOp<"zextto">;       // (zextto N, V)
def sextto : SemOp<"sextto">;       // (sextto N, V)
def pop  : SemOp<"pop">;            // (pop N): pop at width of op N

// x86-specific statements.
def push : StmtOp<"push">;              // (push V)
def fcmpflags : StmtOp<"fcmpFlags">;    // (fcmpflags A, B): ucomiss flags
def zeroupper : StmtOp<"zeroUpper">;    // vzeroupper
def zeroall : StmtOp<"zeroAll">;        // vzeroall

// Symbolic arguments.

def RAX : Reg<"RAX">; def RCX : Reg<"RCX">; def RDX : Reg<"RDX">;
def RBX : Reg<"RBX">; def RSP : Reg<"RSP">; def RBP : Reg<"RBP">;
def RSI : Reg<"RSI">; def RDI : Reg<"RDI">;

def CF : FlagK<"cf">; def PF : FlagK<"pf">; def AF : FlagK<"af">;
def ZF : FlagK<"zf">; def SF : FlagK<"sf">; def OF : FlagK<"of">;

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
