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

// The tail of the maximum sample's check: t = ~x * 1234, then
// t + K + (t & K) + ((t >> 1) ^ (K >> 1)) - ((t + K) >> 1 over 65 bits)
// with K = 47282, where t + K is computed a second time as x * -1234 +
// 46048 (and its carry from t + K): == x * -1234 + 46048. The two
// multiplications keep a bit-vector proof from finishing; over y = -1234 x
// it is immediate.
long carry_affine(long x) {
  long r;
  __asm__("imul $-1234, %[x], %%rax\n\t"
          "add $46048, %%rax\n\t"
          "mov %[x], %%rcx\n\t"
          "not %%rcx\n\t"
          "imul $1234, %%rcx, %%rcx\n\t"
          "mov %%rcx, %%rdx\n\t"
          "add $47282, %%rdx\n\t"
          "rcr $1, %%rax\n\t"
          "mov %%rcx, %%rsi\n\t"
          "and $47282, %%rsi\n\t"
          "mov %%rcx, %%rdi\n\t"
          "shr $1, %%rdi\n\t"
          "xor $23641, %%rdi\n\t"
          "add $47282, %%rcx\n\t"
          "add %%rsi, %%rcx\n\t"
          "add %%rdi, %%rcx\n\t"
          "sub %%rax, %%rcx\n\t"
          "mov %%rcx, %%rax\n\t"
          : "=&a"(r)
          : [x] "r"(x)
          : "rcx", "rdx", "rsi", "rdi", "cc");
  return r;
}
