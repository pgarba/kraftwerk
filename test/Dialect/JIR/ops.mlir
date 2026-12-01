// RUN: kraftwerk-opt %s | kraftwerk-opt | FileCheck %s
// RUN: kraftwerk-opt %s -canonicalize | FileCheck %s --check-prefix=CANON

// CHECK-LABEL: @dispatch
// CHECK: jir.dispatch %{{.*}} : !jir.ref, ^bb1, ["Ljava/io/IOException;" ^bb2(%{{.*}} : i32), "" ^bb3]
func.func @dispatch(%o: !jir.ref, %x: i32) -> i32 {
  %r:2 = jir.invoke "virtual" "Ljava/lang/Object;->hashCode()I"(%o) {in_try} : (!jir.ref) -> (i32, !jir.ref)
  jir.dispatch %r#1 : !jir.ref, ^bb1, ["Ljava/io/IOException;" ^bb2(%x : i32), "" ^bb3]
^bb1:
  jir.return %r#0 : i32
^bb2(%e: !jir.ref, %y: i32):
  jir.return %y : i32
^bb3(%e2: !jir.ref):
  jir.throw %e2 : !jir.ref
}

// Java division: folded with MIN / -1 = MIN; by a constant other than 0
// and -1 it is plain arith.
// CANON-LABEL: @div
// CANON-DAG: arith.constant -2147483648 : i32
// CANON-DAG: arith.divsi %arg0, %c7_i32
// CANON-DAG: jir.div %arg0, %arg1
func.func @div(%a: i32, %b: i32) -> (i32, i32, i32) {
  %min = arith.constant -2147483648 : i32
  %m1 = arith.constant -1 : i32
  %c7 = arith.constant 7 : i32
  %0 = jir.div %min, %m1 : i32 -> i32
  %1 = jir.div %a, %c7 : i32 -> i32
  %2 = jir.div %a, %b : i32 -> i32
  return %0, %1, %2 : i32, i32, i32
}

// CANON-LABEL: @cmp_fold
// CANON-DAG: %[[M:.*]] = arith.constant -1 : i32
// CANON-DAG: %[[P:.*]] = arith.constant 1 : i32
// CANON: return %[[M]], %[[P]], %c2147483647_i32
func.func @cmp_fold() -> (i32, i32, i32) {
  %nan = arith.constant 0x7FC00000 : f32
  %one = arith.constant 1.0 : f32
  %big = arith.constant 1.0e20 : f32
  %0 = jir.cmp %nan, %one : f32
  %1 = jir.cmp %nan, %one {nan_greater} : f32
  %2 = jir.ftoi %big : f32 to i32
  return %0, %1, %2 : i32, i32, i32
}
