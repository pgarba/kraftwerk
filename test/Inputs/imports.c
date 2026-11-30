// Calls through an import address table (see make-pe-from-elf.py
// --imports): SetEvent, hypot, ResetEvent, CreateFileW, printf; one call
// goes through an import thunk. See
// test/Service/imports.test.

#define MS __attribute__((ms_abi))

void __stack_chk_fail(void) { __builtin_trap(); }

void *__kraftwerk_iat[7] = {0};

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

// A function exported under a C++ mangled name: its signature comes from
// the mangling (bool QFileInfo::exists() const: `this` only, returns bool),
// whatever registers the code touches.
MS __attribute__((noinline)) _Bool file_exists(void *self, long junk)
    __asm__("?exists@QFileInfo@@QEBA_NXZ");
MS _Bool file_exists(void *self, long junk) {
  return (*(unsigned char *)self & 1) != 0;
}

// Calls a function that returns a double in xmm0.
MS __attribute__((noinline)) double twice_distance(double x) {
  return distance(x, x) + 1.0;
}

// A struct on the stack passed to CreateProcessW (iat[5]): the C view
// names its fields after STARTUPINFOW.
struct startup_info {
  unsigned cb;
  void *reserved, *desktop, *title;
  unsigned x, y, xsize, ysize, xchars, ychars, fill, flags;
  unsigned short show_window, reserved2;
  void *reserved3, *std_input, *std_output, *std_error;
};
typedef MS int (*create_process_fn)(const unsigned short *, unsigned short *,
                                    void *, void *, int, unsigned, void *,
                                    const unsigned short *, void *, void *);
MS int spawn(unsigned short *cmd) {
  struct startup_info si;
  __builtin_memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  si.flags = 1;
  si.show_window = 5;
  char pi[24];
  return ((create_process_fn)__kraftwerk_iat[5])(0, cmd, 0, 0, 0, 0, 0, 0, &si, pi);
}

// Calls the mangled export: typed with its prototype, under its readable
// name.
MS int check(void *f) { return file_exists(f, 7) ? 3 : 4; }

// QFileInfo's vftable (slot 0: QFileInfo::exists) and a QFileInfo method
// calling slot 0 on `this`: a typed call through the slot.
void *qfileinfo_vftable[2] __asm__("??_7QFileInfo@@6B@") = {(void *)file_exists, 0};
typedef MS _Bool (*exists_fn)(void *, long);
MS __attribute__((noinline)) _Bool is_file(void *self, long junk)
    __asm__("?isFile@QFileInfo@@QEBA_NXZ");
MS _Bool is_file(void *self, long junk) {
  void **vt = *(void ***)self;
  return !((exists_fn)vt[0])(self, junk);
}

// Exported under a C name the headers declare (void GetStartupInfoW(
// LPSTARTUPINFOW)): stores through the parameter get field names.
MS void get_startup(struct startup_info *si) __asm__("GetStartupInfoW");
MS void get_startup(struct startup_info *si) {
  si->cb = sizeof *si;
  si->flags = 0x100;
  si->show_window = 1;
}

// A global struct passed to CreateProcessW: a named object with named
// fields.
struct startup_info g_startup;
MS int spawn_global(unsigned short *cmd) {
  g_startup.cb = sizeof g_startup;
  g_startup.flags = 1;
  char pi[24];
  return ((create_process_fn)__kraftwerk_iat[5])(0, cmd, 0, 0, 0, 0, 0, 0, &g_startup, pi);
}

// An import thunk without a symbol of its own (MinGW and non-dllimport
// calls go through one): `jmp [slot]` behind a local label.
__asm__(".text\n.p2align 4\n.Lset_event_thunk:\n"
        "  jmp *__kraftwerk_iat(%rip)\n");
MS int via_thunk(void *h) {
  int r;
  __asm__ volatile("sub $40, %%rsp\n  call .Lset_event_thunk\n  add $40, %%rsp"
                   : "=a"(r)
                   : "c"(h)
                   : "rdx", "r8", "r9", "r10", "r11", "memory");
  return r + 1;
}
