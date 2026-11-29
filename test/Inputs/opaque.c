// Opaque predicates (always-false conditions guarding junk), for
// test/Service/opaque.test: x*(x+1) is always even, x*x is never 7*y*y - 1.

long opaque_even(long x, long y) {
  long r;
  __asm__("mov %[x], %%rax\n\t"
          "lea 1(%[x]), %%rcx\n\t"
          "imul %%rcx, %%rax\n\t"
          "test $1, %%al\n\t"
          "jnz 1f\n\t"
          "lea (%[x],%[y]), %%rax\n\t"
          "jmp 2f\n\t"
          "1: mov $0xdead, %%eax\n\t"
          "2:\n\t"
          : "=&a"(r)
          : [x] "r"(x), [y] "r"(y)
          : "rcx", "cc");
  return r;
}

long opaque_square(long x, long y) {
  // x*x == 7*y*y - 1 never holds: mod 8, squares are 0, 1 or 4, while
  // 7*y*y - 1 is 7, 6 or 3.
  long r;
  __asm__("mov %[x], %%rax\n\t"
          "imul %%rax, %%rax\n\t"
          "mov %[y], %%rcx\n\t"
          "imul %%rcx, %%rcx\n\t"
          "imul $7, %%rcx, %%rcx\n\t"
          "dec %%rcx\n\t"
          "cmp %%rcx, %%rax\n\t"
          "je 1f\n\t"
          "mov %[y], %%rax\n\t"
          "sub %[x], %%rax\n\t"
          "jmp 2f\n\t"
          "1: mov $0xbeef, %%eax\n\t"
          "2:\n\t"
          : "=&a"(r)
          : [x] "r"(x), [y] "r"(y)
          : "rcx", "cc");
  return r;
}
