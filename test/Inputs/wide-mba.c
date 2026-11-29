// MBAs beyond the fitted shapes, for test/Service/wide-mba.test (inline
// assembly, so the compiler cannot simplify them first).

// x + y + z, linear with three inputs:
// ((x ^ y) + 2*(x & y)) + ((z ^ y) + 2*(z & y)) - y
long mba3(long x, long y, long z) {
  long r;
  __asm__("mov %[x], %%rax\n\t"
          "xor %[y], %%rax\n\t"
          "mov %[x], %%rcx\n\t"
          "and %[y], %%rcx\n\t"
          "lea (%%rax,%%rcx,2), %%rax\n\t"
          "mov %[z], %%rcx\n\t"
          "xor %[y], %%rcx\n\t"
          "mov %[z], %%rdx\n\t"
          "and %[y], %%rdx\n\t"
          "lea (%%rcx,%%rdx,2), %%rcx\n\t"
          "add %%rcx, %%rax\n\t"
          "sub %[y], %%rax\n\t"
          : "=&a"(r)
          : [x] "r"(x), [y] "r"(y), [z] "r"(z)
          : "rcx", "rdx", "cc");
  return r;
}

// x * y, nonlinear: (x & y) * (x | y) + (x & ~y) * (~x & y)
long mba_mul(long x, long y) {
  long r;
  __asm__("mov %[x], %%rax\n\t"
          "and %[y], %%rax\n\t"
          "mov %[x], %%rcx\n\t"
          "or %[y], %%rcx\n\t"
          "imul %%rcx, %%rax\n\t"
          "mov %[y], %%rcx\n\t"
          "not %%rcx\n\t"
          "and %[x], %%rcx\n\t"
          "mov %[x], %%rdx\n\t"
          "not %%rdx\n\t"
          "and %[y], %%rdx\n\t"
          "imul %%rdx, %%rcx\n\t"
          "add %%rcx, %%rax\n\t"
          : "=&a"(r)
          : [x] "r"(x), [y] "r"(y)
          : "rcx", "rdx", "cc");
  return r;
}

// Four 32-bit lanes of x + y as (x ^ y) + 2*(x & y), written to p.
void mba_lanes(int *p, const int *q) {
  __asm__ volatile("movdqu (%0), %%xmm0\n\t"
                   "movdqu (%1), %%xmm1\n\t"
                   "movdqa %%xmm0, %%xmm2\n\t"
                   "pxor %%xmm1, %%xmm2\n\t"
                   "pand %%xmm1, %%xmm0\n\t"
                   "pslld $1, %%xmm0\n\t"
                   "paddd %%xmm2, %%xmm0\n\t"
                   "movdqu %%xmm0, (%0)\n\t"
                   :
                   : "r"(p), "r"(q)
                   : "xmm0", "xmm1", "xmm2", "memory");
}
