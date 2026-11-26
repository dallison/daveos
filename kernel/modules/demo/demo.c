/*
 * Loadable demo kernel module (ET_DYN .ko).
 * Uses daveos_kmod_log (C ABI) from the kernel export table.
 */
extern void daveos_kmod_log(const char* msg);

const char daveos_mod_name[] = "demo";

int daveos_mod_init(void) {
  daveos_kmod_log("demo: module loaded\n");
  return 0;
}

void daveos_mod_exit(void) { daveos_kmod_log("demo: module unloaded\n"); }
