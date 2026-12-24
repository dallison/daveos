// dlopen fixture for tls_demo. Constructing either object accesses this
// same module's TLS again; the loader must not restart initialization.
static thread_local int constructed;

struct Counter {
  int id;
  int* log;
  Counter() : id(++constructed), log(nullptr) {}
  ~Counter() {
    if (log != nullptr) {
      *log = *log * 10 + id;
    }
  }
};

static thread_local Counter outer;

extern "C" int plug_tls_touch(int* log) {
  static thread_local Counter inner;
  outer.log = log;
  inner.log = log;
  return 100 * constructed + 10 * outer.id + inner.id;
}
