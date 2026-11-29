// x ^ k computed through carries (rcr/adc), the way an obfuscator hid it in
// a protected sample: (x ^ k) >> 1 + ((x + k + ((x ^ k) & 1)) >> 1 over 65
// bits) - (x & k) == x ^ k. For test/Service/carry-mba.test.

long carry_xor(long x) {
  long k = 0x1234567890abcL;
  long r;
  __asm__("mov %[x], %%rax\n\t"
          "mov %[x], %%rsi\n\t"
          "and %[k], %%rsi\n\t"
          "mov %[x], %%rdx\n\t"
          "xor %[k], %%rdx\n\t"
          "rcr $1, %%rdx\n\t"
          "adc %[k], %%rax\n\t"
          "rcr $1, %%rax\n\t"
          "add %%rdx, %%rax\n\t"
          "sub %%rsi, %%rax\n\t"
          : "=&a"(r)
          : [x] "r"(x), [k] "r"(k)
          : "rsi", "rdx", "cc");
  return r;
}
