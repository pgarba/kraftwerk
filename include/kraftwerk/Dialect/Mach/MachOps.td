//===- MachOps.td - Architecture-neutral machine semantics -*- tablegen -*-===//
//
// The `mach` dialect is Kraftwerk's architecture-neutral semantic layer.
//
// - Registers are SSA values (block arguments), never memory.
// - Sub-registers are views: `eax` is `mach.slice %rax[0] : i64 -> i32`.
// - Pure computation uses `arith`; `mach` adds only what `arith` lacks.
// - Memory is an explicit `!mach.mem` token chain; loads and stores are
//   functional (Pure) and ordered only by the token.
// - Flags are lazy: each flag is computed on demand from the operation kind
//   and its operands, so unused flags fold away.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_DIALECT_MACH_MACHOPS_TD
#define KRAFTWERK_DIALECT_MACH_MACHOPS_TD

include "mlir/IR/OpBase.td"
include "mlir/IR/AttrTypeBase.td"
include "mlir/IR/EnumAttr.td"
include "mlir/Interfaces/SideEffectInterfaces.td"
include "mlir/Interfaces/ControlFlowInterfaces.td"

//===----------------------------------------------------------------------===//
// Dialect
//===----------------------------------------------------------------------===//

def Mach_Dialect : Dialect {
  let name = "mach";
  let summary = "Architecture-neutral SSA machine semantics";
  let cppNamespace = "::kraftwerk::mach";
  let useDefaultTypePrinterParser = 1;
  let hasConstantMaterializer = 1;
  let hasCanonicalizer = 1;
  let dependentDialects = ["::mlir::arith::ArithDialect"];
  let extraClassDeclaration = [{
    void registerTypes();
  }];
}

class Mach_Op<string mnemonic, list<Trait> traits = []>
    : Op<Mach_Dialect, mnemonic, traits>;

//===----------------------------------------------------------------------===//
// Types
//===----------------------------------------------------------------------===//

def Mach_MemType : TypeDef<Mach_Dialect, "Mem"> {
  let mnemonic = "mem";
  let summary = "memory state token";
  let description = [{
    A value of this type names one state of all of memory. `mach.store`
    consumes a state and produces the next one; `mach.load` reads a state.
  }];
}

//===----------------------------------------------------------------------===//
// Enums
//===----------------------------------------------------------------------===//

def Mach_FlagKind : I32EnumAttr<"FlagKind", "status flag", [
    I32EnumAttrCase<"cf", 0>, I32EnumAttrCase<"pf", 1>,
    I32EnumAttrCase<"af", 2>, I32EnumAttrCase<"zf", 3>,
    I32EnumAttrCase<"sf", 4>, I32EnumAttrCase<"of", 5>]> {
  let cppNamespace = "::kraftwerk::mach";
}

def Mach_FlagOp : I32EnumAttr<"FlagOp", "flag-producing operation", [
    // Two operands (a, b): flags of a + b / a - b.
    I32EnumAttrCase<"add", 0>, I32EnumAttrCase<"sub", 1>,
    // Three operands (a, b, carry : i1): flags of a + b + c / a - b - c.
    I32EnumAttrCase<"adc", 2>, I32EnumAttrCase<"sbb", 3>,
    // One operand (the result r): flags of a bitwise op; CF = OF = 0.
    I32EnumAttrCase<"logic", 4>,
    // One operand (a): flags of a + 1 / a - 1 (CF is not defined here).
    I32EnumAttrCase<"inc", 5>, I32EnumAttrCase<"dec", 6>,
    // One operand (a): flags of 0 - a.
    I32EnumAttrCase<"neg", 7>,
    // Two operands (a, count), same type; result is the shift of a by count.
    // Exact for every count >= 1 (counts beyond the width shift everything
    // out); count == 0 leaves flags unchanged on x86, so the front end
    // selects the old flags. AF is undefined; OF is the count == 1 value
    // (the front end selects undef for other counts).
    I32EnumAttrCase<"shl", 8>, I32EnumAttrCase<"shr", 9>,
    I32EnumAttrCase<"sar", 10>,
    // Two operands (a, count): rotates. Only CF and OF are defined; OF is the
    // count == 1 value. The count is taken modulo the width.
    I32EnumAttrCase<"rol", 11>, I32EnumAttrCase<"ror", 12>,
    // Two operands (a, b): widening multiply. Only CF and OF are defined;
    // both are set when the product does not fit the operand width.
    I32EnumAttrCase<"umul", 13>, I32EnumAttrCase<"smul", 14>]> {
  let cppNamespace = "::kraftwerk::mach";
}

//===----------------------------------------------------------------------===//
// Bit views
//===----------------------------------------------------------------------===//

def Mach_SliceOp : Mach_Op<"slice", [Pure]> {
  let summary = "extract a contiguous bit range";
  let description = [{
    `%r = mach.slice %x[off] : iN -> iM` yields bits `[off, off + M)` of `%x`.
    This is the only sub-register read form.
  }];
  let arguments = (ins AnySignlessInteger:$input,
                       ConfinedAttr<I32Attr, [IntNonNegative]>:$offset);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat =
      "$input `[` $offset `]` attr-dict `:` type($input) `->` type($result)";
  let hasVerifier = 1;
  let hasFolder = 1;
}

def Mach_InsertOp : Mach_Op<"insert",
    [Pure, AllTypesMatch<["dest", "result"]>]> {
  let summary = "replace a contiguous bit range";
  let description = [{
    `%r = mach.insert %v into %x[off] : iM into iN` yields `%x` with bits
    `[off, off + M)` replaced by `%v`. This is the only sub-register write
    form; zero-extending writes (x86 32-bit GPR writes) use `arith.extui`.
  }];
  let arguments = (ins AnySignlessInteger:$value, AnySignlessInteger:$dest,
                       ConfinedAttr<I32Attr, [IntNonNegative]>:$offset);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$value `into` $dest `[` $offset `]` attr-dict `:` "
                       "type($value) `into` type($dest)";
  let hasVerifier = 1;
  let hasFolder = 1;
}

def Mach_ConcatOp : Mach_Op<"concat", [Pure]> {
  let summary = "concatenate bit fields, the first in the low bits";
  let description = [{
    `%r = mach.concat %a, %b : i32, i32 -> i64` puts `%a` in bits [0, 32) and
    `%b` in bits [32, 64). Lane-wise vector results are built this way, so
    `mach-vectorize` can recognise them.
  }];
  let arguments = (ins Variadic<AnySignlessInteger>:$parts);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat =
      "$parts attr-dict `:` type($parts) `->` type($result)";
  let hasVerifier = 1;
  let hasFolder = 1;
}

def Mach_BitcastOp : Mach_Op<"bitcast", [Pure]> {
  let summary = "reinterpret bits between an integer and a vector of lanes";
  let description = [{
    `%v = mach.bitcast %x : i128 to vector<4xi32>` views `%x` as lanes, lane
    0 in the low bits (x86 order), and back. Both types have the same total
    width.
  }];
  let arguments = (ins AnyType:$input);
  let results = (outs AnyType:$result);
  let assemblyFormat = "$input attr-dict `:` type($input) `to` type($result)";
  let hasVerifier = 1;
  let hasFolder = 1;
}

//===----------------------------------------------------------------------===//
// Undefined values
//===----------------------------------------------------------------------===//

def Mach_UndefOp : Mach_Op<"undef", [Pure]> {
  let summary = "architecturally undefined value (frozen)";
  let description = [{
    An arbitrary but fixed value, like LLVM `freeze poison`. Every use of one
    `mach.undef` sees the same value. It is never poison and never lets a
    simplifier assume anything about the value.
  }];
  let results = (outs AnyType:$result);
  let assemblyFormat = "attr-dict `:` type($result)";
}

//===----------------------------------------------------------------------===//
// Lazy flags
//===----------------------------------------------------------------------===//

def Mach_FlagOpOp : Mach_Op<"flag", [Pure]> {
  let summary = "one status flag of an operation";
  let description = [{
    `%zf = mach.flag zf, sub(%a, %b) : i64, i64` is the x86 ZF that
    `a - b` produces. Operand counts depend on the operation; see `FlagOp`.
    Flags an operation leaves undefined (AF of `logic`, CF of `inc`/`dec`)
    are rejected by the verifier: use `mach.undef` or the previous flag.
  }];
  let arguments = (ins Mach_FlagKind:$flag, Mach_FlagOp:$kind,
                       Variadic<AnySignlessInteger>:$args);
  let results = (outs I1:$result);
  let assemblyFormat =
      "$flag `,` $kind `(` $args `)` attr-dict `:` type($args)";
  let hasVerifier = 1;
  let hasFolder = 1;
  let hasCanonicalizer = 1;
}

//===----------------------------------------------------------------------===//
// Memory
//===----------------------------------------------------------------------===//

def Mach_LoadOp : Mach_Op<"load", [Pure]> {
  let summary = "read memory in a given state";
  let arguments = (ins Mach_MemType:$mem, I64:$addr);
  let results = (outs AnySignlessInteger:$result);
  let assemblyFormat = "$mem `[` $addr `]` attr-dict `:` type($result)";
  let hasVerifier = 1;
  let hasCanonicalizer = 1;
}

def Mach_StoreOp : Mach_Op<"store", [Pure]> {
  let summary = "write memory, producing the next state";
  let arguments = (ins AnySignlessInteger:$value, Mach_MemType:$mem,
                       I64:$addr);
  let results = (outs Mach_MemType:$result);
  let assemblyFormat =
      "$value `,` $mem `[` $addr `]` attr-dict `:` type($value)";
  let hasVerifier = 1;
}

//===----------------------------------------------------------------------===//
// Control transfer to unknown code
//===----------------------------------------------------------------------===//

def Mach_JumpIndirectOp : Mach_Op<"jump_indirect", [Terminator]> {
  let summary = "unresolved indirect jump";
  let description = [{
    Transfers control to the address `%target`, handing over the full machine
    state. CFG recovery replaces this op once targets are known.
  }];
  let arguments = (ins I64:$target, Variadic<AnyType>:$state);
  let assemblyFormat =
      "$target (`(` $state^ `:` type($state) `)`)? attr-dict";
}

def Mach_TrapOp : Mach_Op<"trap", [Terminator]> {
  let summary = "architectural trap (ud2, int3, hlt)";
  let assemblyFormat = "attr-dict";
}

def Mach_CallOp : Mach_Op<"call"> {
  let summary = "call machine code at an address";
  let description = [{
    Calls the code at `%target` with the machine state `args` and returns the
    state after the call. The callee may do anything to memory and registers
    it receives.
  }];
  let arguments = (ins I64:$target, Variadic<AnyType>:$args);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat =
      "$target `(` $args `)` attr-dict `:` functional-type($args, $results)";
}

def Mach_SyscallOp : Mach_Op<"syscall"> {
  let summary = "system call with a register ABI";
  let description = [{
    A system call: the kernel reads the call number and the argument
    registers, may read and write memory, and returns one register; every
    other register is preserved (the Linux/Android AArch64 `svc #0` ABI:
    number in x8, arguments x0-x5, result x0). Only the result and the new
    memory state are defined here, so lifted code keeps everything else.
    Lowers to `i64 __kraftwerk_syscall(i64 number, i64 args...)`, which the
    embedder provides.
  }];
  let arguments = (ins I64:$number, Variadic<I64>:$args, Mach_MemType:$mem);
  let results = (outs I64:$result, Mach_MemType:$memOut);
  let assemblyFormat =
      "$number `(` $args `)` `,` $mem attr-dict `:` type($args)";
}

//===----------------------------------------------------------------------===//
// Opaque machine queries
//===----------------------------------------------------------------------===//

def Mach_OpaqueOp : Mach_Op<"opaque"> {
  let summary = "value from the environment (cpuid, xgetbv, rdtsc)";
  let description = [{
    A value the lifted code cannot know statically, such as a cpuid leaf or
    the time-stamp counter. Not pure: two queries may differ and none is
    removed. Lowers to a call of the external function `__kraftwerk_<kind>`
    with the arguments, which the embedder provides.
  }];
  let arguments = (ins StrAttr:$kind, Variadic<AnyInteger>:$args);
  let results = (outs AnyInteger:$result);
  let assemblyFormat =
      "$kind `(` $args `)` attr-dict `:` functional-type($args, $result)";
}

#endif // KRAFTWERK_DIALECT_MACH_MACHOPS_TD
