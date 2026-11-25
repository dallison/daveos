#ifndef DAVEOS_SYSCALLS_H_
#define DAVEOS_SYSCALLS_H_

/*
 * DaveOS-local syscall numbers (not part of the DaveCC guest ABI).
 * User code passes these in x16 with svc #0.
 */
#define DAVEOS_SYS_FORK 200
#define DAVEOS_SYS_WAITPID 201

#endif /* DAVEOS_SYSCALLS_H_ */
