/* Tiny shared library for dlopen smoke tests (no libc dependency). */
int plug_add(int a, int b) { return a + b; }

int plug_answer(void) { return 42; }
