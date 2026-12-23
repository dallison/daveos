#include <ffi.h>
#include <stdio.h>
#include <stdint.h>

static int add3(int a, int b, int c) {
  return a + b + c;
}

static void closure_add3(ffi_cif* cif, void* ret, void** args, void* userdata) {
  (void)cif;
  (void)userdata;
  int a = *(int*)args[0];
  int b = *(int*)args[1];
  int c = *(int*)args[2];
  *(ffi_arg*)ret = (ffi_arg)(a + b + c);
}

int main(void) {
  ffi_cif cif;
  ffi_type* args[3] = {&ffi_type_sint, &ffi_type_sint, &ffi_type_sint};
  if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, 3, &ffi_type_sint, args) != FFI_OK) {
    fprintf(stderr, "ffi_prep_cif failed\n");
    return 1;
  }

  int a = 7;
  int b = 11;
  int c = 13;
  void* values[3] = {&a, &b, &c};
  ffi_arg result = 0;
  ffi_call(&cif, FFI_FN(add3), &result, values);
  if ((int)result != 31) {
    fprintf(stderr, "ffi_call got %d\n", (int)result);
    return 1;
  }

  void* code = NULL;
  ffi_closure* closure = ffi_closure_alloc(sizeof(ffi_closure), &code);
  if (closure == NULL || code == NULL) {
    fprintf(stderr, "ffi_closure_alloc failed\n");
    return 1;
  }
  if (ffi_prep_closure_loc(closure, &cif, closure_add3, NULL, code) != FFI_OK) {
    fprintf(stderr, "ffi_prep_closure_loc failed\n");
    return 1;
  }
  result = 0;
  ffi_call(&cif, FFI_FN(code), &result, values);
  ffi_closure_free(closure);
  if ((int)result != 31) {
    fprintf(stderr, "closure got %d\n", (int)result);
    return 1;
  }

  printf("libffi ok\n");
  return 0;
}
