// RUN: kraftwerk-opt %s | kraftwerk-opt | FileCheck %s

// CHECK: dex.class "La/B;"
// CHECK: dex.invoke_virtual_range {v0 to v2}, "La/B;->f(II)V"
// CHECK: dex.packed_switch v1, 3[^bb1, ^bb2], ^bb3
// CHECK: dex.const_wide v0, -81985529216486896
dex.class "La/B;" attributes {access = 1 : i32, super = "Ljava/lang/Object;"} {
  dex.field "x" : "I" {access = 2 : i32}
  dex.method "m" "(I)I" attributes {access = 1 : i32, registers = 4 : i32, ins = 2 : i32, outs = 3 : i32} {
    dex.invoke_virtual_range {v0 to v2}, "La/B;->f(II)V"
    dex.packed_switch v1, 3[^bb1, ^bb2], ^bb3
  ^bb1:
    dex.const_wide v0, -81985529216486896
    dex.next ^bb3
  ^bb2:
    dex.iget v0, v2, "La/B;->x:I"
    dex.return v0
  ^bb3:
    dex.return v1
  }
}
