//===- JIROps.td - Java-level SSA ----------------------------*- tablegen -*-===//
//
// `jir` is the Java-level SSA form of Dalvik code (the counterpart of `mach`
// for native code).
//
// - A method is a `func.func` named "Lcls;->name(args)ret" with attributes
//   `jir.access` and `jir.static`; `this` is the first argument of instance
//   methods. Control flow is `cf`, integer and float arithmetic is `arith`
//   (Java's two's complement semantics map onto it exactly; shift counts are
//   masked explicitly). `jir` adds objects, calls, exceptions and the
//   operations whose Java semantics `arith` lacks (division, float-to-int,
//   NaN-aware compares).
// - Primitive types: i1 is never used for Java values; boolean, byte, char,
//   short and int are i32 in registers (as in Dalvik), long i64, float f32,
//   double f64. Reference values have type !jir.ref; their static class
//   follows from their definitions (jir::staticDescriptor).
// - Exceptions: outside a try range a throwing op leaves the method with
//   the exception (as in Java). Inside a try range the op has an extra
//   result, the thrown exception (null when none), and is followed by
//   `jir.dispatch`, which branches on it to the matching handler.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_DIALECT_JIR_JIROPS_TD
#define KRAFTWERK_DIALECT_JIR_JIROPS_TD

include "mlir/IR/OpBase.td"
include "mlir/IR/AttrTypeBase.td"
include "mlir/IR/BuiltinAttributes.td"
include "mlir/IR/CommonAttrConstraints.td"
include "mlir/Interfaces/SideEffectInterfaces.td"
include "mlir/Interfaces/ControlFlowInterfaces.td"

def JIR_Dialect : Dialect {
  let name = "jir";
  let summary = "Java-level SSA for Dalvik code";
  let cppNamespace = "::kraftwerk::jir";
  let useDefaultTypePrinterParser = 1;
  let hasConstantMaterializer = 1;
  let dependentDialects = ["::mlir::arith::ArithDialect"];
  let extraClassDeclaration = [{
    void registerTypes();
  }];
}

class JIR_Op<string mnemonic, list<Trait> traits = []>
    : Op<JIR_Dialect, mnemonic, traits>;

def JIR_RefType : TypeDef<JIR_Dialect, "Ref"> {
  let mnemonic = "ref";
  let summary = "object reference";
  let description = [{
    Unparameterized, so that values of different classes can meet in block
    arguments; the static type of a value (its descriptor) is derived from
    its definitions by `jir::staticDescriptor`.
  }];
}

def JIR_Ref : Type<CPred<"::llvm::isa<::kraftwerk::jir::RefType>($_self)">,
                   "Java reference", "::kraftwerk::jir::RefType">;
def JIR_Value : AnyTypeOf<[I32, I64, F32, F64, JIR_Ref]>;

/// Ops that may throw carry an optional `exc` result when they are inside
/// a try range (`AttrSizedResultSegments` is avoided: the exception is
/// always the last result and its presence is the `in_try` unit attribute).
class JIR_ThrowingOp<string mnemonic, list<Trait> traits = []>
    : JIR_Op<mnemonic, traits> {
  code throwingDecl = [{
    /// The exception result, if the op is inside a try range.
    ::mlir::Value getException() {
      return (*this)->hasAttr("in_try") ? (*this)->getResults().back() : ::mlir::Value();
    }
  }];
  let extraClassDeclaration = throwingDecl;
}

//===----------------------------------------------------------------------===//
// Constants and objects
//===----------------------------------------------------------------------===//

def JIR_NullOp : JIR_Op<"null", [Pure, ConstantLike]> {
  let summary = "the null reference";
  let results = (outs JIR_Ref:$result);
  let assemblyFormat = "attr-dict `:` type($result)";
  let hasFolder = 1;
}

def JIR_ConstStringOp : JIR_Op<"const_string", [Pure]> {
  let summary = "a string literal (interned)";
  let arguments = (ins StrAttr:$value);
  let results = (outs JIR_Ref:$result);
  let assemblyFormat = "$value attr-dict `:` type($result)";
}

def JIR_ConstClassOp : JIR_ThrowingOp<"const_class"> {
  let summary = "a class object (may throw on resolution)";
  let arguments = (ins StrAttr:$type, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$type attr-dict `:` type($results)";
}

def JIR_ConstOpaqueOp : JIR_ThrowingOp<"const_opaque"> {
  let summary = "const-method-handle / const-method-type";
  let arguments = (ins StrAttr:$kind, AnyAttr:$value, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$kind `(` $value `)` attr-dict `:` type($results)";
}

def JIR_NewOp : JIR_ThrowingOp<"new"> {
  let summary = "new-instance (uninitialized; the constructor is invoked separately)";
  let arguments = (ins StrAttr:$type, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$type attr-dict `:` type($results)";
}

def JIR_NewArrayOp : JIR_ThrowingOp<"new_array"> {
  let summary = "new-array (negative size throws)";
  let arguments = (ins StrAttr:$type, I32:$length, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$type `[` $length `]` attr-dict `:` type($results)";
}

def JIR_FilledNewArrayOp : JIR_ThrowingOp<"filled_new_array"> {
  let summary = "filled-new-array";
  let arguments = (ins StrAttr:$type, Variadic<JIR_Value>:$elements, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$type `(` $elements `)` attr-dict `:` functional-type($elements, $results)";
}

def JIR_FillArrayOp : JIR_ThrowingOp<"fill_array"> {
  let summary = "fill-array-data (elements as raw integers of `width` bytes)";
  let arguments = (ins JIR_Ref:$array, I32Attr:$width, DenseI64ArrayAttr:$data,
                       UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$array `,` $width `,` $data attr-dict `:` type($array) (`->` type($results)^)?";
}

def JIR_ArrayLengthOp : JIR_ThrowingOp<"array_length"> {
  let arguments = (ins JIR_Ref:$array, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$array attr-dict `:` type($array) `->` type($results)";
}

/// Element kinds of array and field accesses: int (also float), wide (long,
/// double), object, boolean, byte, char, short.
def JIR_AloadOp : JIR_ThrowingOp<"aload"> {
  let arguments = (ins JIR_Ref:$array, I32:$index, StrAttr:$kind, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$kind $array `[` $index `]` attr-dict `:` type($array) `->` type($results)";
}

def JIR_AstoreOp : JIR_ThrowingOp<"astore"> {
  let arguments = (ins JIR_Ref:$array, I32:$index, JIR_Value:$value, StrAttr:$kind,
                       UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$kind $array `[` $index `]` `,` $value attr-dict `:` type($array) `,` type($value) (`->` type($results)^)?";
}

def JIR_GetFieldOp : JIR_ThrowingOp<"get_field"> {
  let summary = "iget (field as `Lcls;->name:type`)";
  let arguments = (ins JIR_Ref:$object, StrAttr:$field, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$object `,` $field attr-dict `:` type($object) `->` type($results)";
}

def JIR_PutFieldOp : JIR_ThrowingOp<"put_field"> {
  let arguments = (ins JIR_Ref:$object, JIR_Value:$value, StrAttr:$field, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$object `,` $field `,` $value attr-dict `:` type($object) `,` type($value) (`->` type($results)^)?";
}

def JIR_GetStaticOp : JIR_ThrowingOp<"get_static"> {
  let summary = "sget (may run the class initializer)";
  let arguments = (ins StrAttr:$field, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$field attr-dict `:` type($results)";
}

def JIR_PutStaticOp : JIR_ThrowingOp<"put_static"> {
  let arguments = (ins JIR_Value:$value, StrAttr:$field, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$field `,` $value attr-dict `:` type($value) (`->` type($results)^)?";
}

def JIR_InvokeOp : JIR_ThrowingOp<"invoke"> {
  let summary = "a call";
  let description = [{
    `kind` is virtual, super, direct, static, interface, polymorphic or
    custom. `method` is `Lcls;->name(args)ret` (for custom: the call site
    index as text). Instance calls pass the receiver first. `proto` is the
    call-site proto of invoke-polymorphic.
  }];
  let arguments = (ins StrAttr:$kind, StrAttr:$method, Variadic<JIR_Value>:$args,
                       OptionalAttr<StrAttr>:$proto, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$kind $method `(` $args `)` attr-dict `:` functional-type($args, $results)";
}

def JIR_CheckCastOp : JIR_ThrowingOp<"check_cast"> {
  let summary = "check-cast: the same object, typed (throws ClassCastException)";
  let arguments = (ins JIR_Ref:$object, StrAttr:$type, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$object `,` $type attr-dict `:` type($object) `->` type($results)";
}

def JIR_InstanceOfOp : JIR_ThrowingOp<"instance_of"> {
  let summary = "instance-of: 1 or 0 (as i32)";
  let arguments = (ins JIR_Ref:$object, StrAttr:$type, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$object `,` $type attr-dict `:` type($object) `->` type($results)";
}

def JIR_MonitorOp : JIR_ThrowingOp<"monitor"> {
  let summary = "monitor-enter (enter) / monitor-exit";
  let arguments = (ins JIR_Ref:$object, UnitAttr:$enter, UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$object attr-dict `:` type($object) (`->` type($results)^)?";
}

//===----------------------------------------------------------------------===//
// Arithmetic with Java semantics
//===----------------------------------------------------------------------===//

def JIR_DivOp : JIR_ThrowingOp<"div", [AllTypesMatch<["lhs", "rhs"]>]> {
  let summary = "integer division or remainder (`rem`); throws on zero, MIN / -1 = MIN";
  let arguments = (ins AnyTypeOf<[I32, I64]>:$lhs, AnyTypeOf<[I32, I64]>:$rhs, UnitAttr:$rem,
                       UnitAttr:$in_try);
  let results = (outs Variadic<AnyType>:$results);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($lhs) `->` type($results)";
  let hasFolder = 1;
  let hasCanonicalizer = 1;
}

def JIR_FToIOp : JIR_Op<"ftoi", [Pure]> {
  let summary = "float/double to int/long, saturating, NaN to 0 (Java)";
  let arguments = (ins AnyTypeOf<[F32, F64]>:$value);
  let results = (outs AnyTypeOf<[I32, I64]>:$result);
  let assemblyFormat = "$value attr-dict `:` type($value) `to` type($result)";
  let hasFolder = 1;
}

def JIR_CmpOp : JIR_Op<"cmp", [Pure, AllTypesMatch<["lhs", "rhs"]>]> {
  let summary = "cmp-long, cmpl/cmpg-float/double: -1, 0 or 1 (NaN: -1 for l, 1 for g)";
  let arguments = (ins AnyTypeOf<[I64, F32, F64]>:$lhs, AnyTypeOf<[I64, F32, F64]>:$rhs,
                       UnitAttr:$nan_greater);
  let results = (outs I32:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($lhs)";
  let hasFolder = 1;
}

def JIR_RefEqOp : JIR_Op<"ref_eq", [Pure]> {
  let summary = "reference equality (if-eq/if-ne on objects, if-eqz on objects with null)";
  let arguments = (ins JIR_Ref:$lhs, JIR_Ref:$rhs);
  let results = (outs I1:$result);
  let assemblyFormat = "$lhs `,` $rhs attr-dict `:` type($lhs) `,` type($rhs)";
  let hasFolder = 1;
}

//===----------------------------------------------------------------------===//
// Terminators
//===----------------------------------------------------------------------===//

def JIR_ReturnOp : JIR_Op<"return", [Terminator, ReturnLike]> {
  let arguments = (ins Optional<JIR_Value>:$value);
  let assemblyFormat = "($value^ `:` type($value))? attr-dict";
}

def JIR_ThrowOp : JIR_Op<"throw", [Terminator]> {
  let summary = "throw (a null operand throws NullPointerException)";
  let arguments = (ins JIR_Ref:$exception);
  let assemblyFormat = "$exception attr-dict `:` type($exception)";
}

def JIR_DispatchOp : JIR_Op<"dispatch", [Terminator, AttrSizedOperandSegments,
                                         DeclareOpInterfaceMethods<BranchOpInterface>]> {
  let summary = "branch on an exception to the matching handler";
  let description = [{
    If `exception` is null, control continues at `normal`. Otherwise the
    first handler whose type (`types[i]`, "" for catch-all) the exception is
    an instance of receives control with the exception as its first block
    argument; with no match the method rethrows it (`rethrow`) .
  }];
  let arguments = (ins JIR_Ref:$exception, Variadic<AnyType>:$normalOperands,
                       VariadicOfVariadic<AnyType, "handler_sizes">:$handlerOperands,
                       StrArrayAttr:$types, DenseI32ArrayAttr:$handler_sizes);
  let successors = (successor AnySuccessor:$normal, VariadicSuccessor<AnySuccessor>:$handlers);
  let hasCustomAssemblyFormat = 1;
  let hasVerifier = 1;
  let hasCanonicalizer = 1;
}

#endif // KRAFTWERK_DIALECT_JIR_JIROPS_TD
