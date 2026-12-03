/* Tiny shared library for dlopen smoke tests (no libc dependency). */
int plug_add(int a, int b) { return a + b; }

int plug_answer(void) { return 42; }

static int* plug_mark;

void plug_set_mark(int* p) { plug_mark = p; }

__attribute__((destructor)) static void plug_fini(void) {
  if (plug_mark != 0) {
    *plug_mark = 0x174;
  }
}
