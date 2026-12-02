//
// EL0 fork+exec demo: child execs VFS path "/bin/bye"; parent waitpids for exit 42.
// FORK=200, WAITPID=201, EXEC=203; WRITE=4, EXIT=12.
//

  .text
  .global _start
  .type _start, @function
_start:
  movz x0, #17                 // SIGCHLD (clone as fork)
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  mov x4, xzr
  movz x8, #220               // DAVEOS_SYS_FORK
  svc #0
  cbz x0, child

  // Parent: wait for child; expect exit status 42 (bye).
  sub sp, sp, #16
  mov x1, sp
  add x1, x1, #8               // &status
  movz x2, #0                  // options
  mov x3, xzr                  // rusage (wait4)
  movz x8, #260               // DAVEOS_SYS_WAITPID
  svc #0
  cmp x0, #0
  b.lt fail
  ldr w2, [sp, #8]
  movz w3, #0x2a00             // exit(42): wait status is 42 << 8
  cmp w2, w3
  b.ne fail

  adr x1, ok_msg
  movz x2, #13                 // strlen("fork exec ok\n")
  movz x0, #1
  movz x8, #64
  svc #0

  movz x0, #0
  movz x8, #94
  svc #0

fail:
  movz x0, #1
  movz x8, #94
  svc #0
1:
  wfe
  b 1b

child:
  adr x0, bye_path
  mov x1, xzr                  // argv = null
  mov x2, xzr                  // envp = null
  movz x8, #221               // DAVEOS_SYS_EXEC
  svc #0
  // exec only returns on failure
  movz x0, #2
  movz x8, #94
  svc #0
2:
  wfe
  b 2b

  .align 3
bye_path:
  .asciz "/bin/bye"
ok_msg:
  .ascii "fork exec ok\n"
