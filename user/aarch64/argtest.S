//
// Exit with argc from the exec stack ( ldr x0,[sp] ). Used to verify argv.
// EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  ldr x0, [sp]
  movz x16, #12
  svc #0
1:
  wfe
  b 1b
