// Expressions in disguise for the always-on readability pass of the C view
// (no MBA option). See test/Service/pseudoc.test.

// (i + 1) & (0xfe - i) is 0 in 8 bits: c ^ that is c.
__attribute__((noinline)) unsigned opaque_zero(unsigned char c, unsigned long i) {
  unsigned char z = (unsigned char)((i + 1) & (0xfe - i));
  return (unsigned char)(c ^ z) * 3u;
}

// c sign-extended, then shifted left by one and rotated with itself:
// zero exactly when c is. (Bytes come from memory: an argument register
// would bring 32 input bits.)
__attribute__((noinline)) int is_zero_in_disguise(const unsigned char *p, int a, int b) {
  unsigned char c = *p;
  unsigned t = (unsigned)((int)(c << 24) >> 23);
  unsigned x = (t & 0x7fffff00u) | c;
  unsigned r = (x << 1) | (t >> 31);
  return r == 0 ? a : b;
}

// A sign extension split into a zero extension and the high bits.
__attribute__((noinline)) long split_sext(const unsigned char *p) {
  unsigned char c = *p;
  long hi = (signed char)c < 0 ? -256L : 0L;
  return (long)c + hi - 48;
}
