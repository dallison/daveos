/* Shared library with initialized and zero-initialized __thread data.
 * Used by tls_demo to check that new threads see the DSO's TLS image. */
__thread int plug_tls_init = 42;
__thread int plug_tls_bss;

int plug_tls_get(void) { return plug_tls_init; }

void plug_tls_set_bss(int v) { plug_tls_bss = v; }

int plug_tls_get_bss(void) { return plug_tls_bss; }
