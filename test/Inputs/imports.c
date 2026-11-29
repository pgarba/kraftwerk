// Calls through an import address table (see make-pe-from-elf.py
// --imports): SetEvent, hypot, ResetEvent, CreateFileW, printf. See
// test/Service/imports.test.

#define MS __attribute__((ms_abi))

void *__kraftwerk_iat[6] = {0};

typedef MS int (*handle_fn)(void *);
typedef MS double (*hypot_fn)(double, double);
typedef MS void *(*create_fn)(const unsigned short *, unsigned, unsigned,
                              void *, unsigned, unsigned, void *);
typedef MS int (*printf_fn)(const char *, ...);

// Two calls, the second's result returned.
MS int signal_twice(void *a, void *b) {
  ((handle_fn)__kraftwerk_iat[0])(a);
  return ((handle_fn)__kraftwerk_iat[0])(b) + 1;
}

// double arguments in xmm0/xmm1, the result in xmm0.
MS double distance(double x, double y) {
  return ((hypot_fn)__kraftwerk_iat[1])(x, y) * 2.0;
}

// A tail call: jmp through the slot.
MS int reset(void *h) { return ((handle_fn)__kraftwerk_iat[2])(h); }

// Seven arguments: three on the stack.
MS void *open_file(const unsigned short *name) {
  return ((create_fn)__kraftwerk_iat[3])(name, 0x80000000u, 1, 0, 3, 0x80, 0);
}

// Variadic.
MS int say(int v) { return ((printf_fn)__kraftwerk_iat[4])("%d\n", v); }
