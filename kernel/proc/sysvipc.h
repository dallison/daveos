#pragma once

#include <stddef.h>
#include <stdint.h>

class Process;

/* Linux-shaped limits published under /proc/sys/kernel and /proc/sysvipc. */
inline constexpr int kSysvShmmni = 64;
inline constexpr int kSysvMsgmni = 32;
inline constexpr int kSysvSemmni = 32;
inline constexpr int kSysvSemmsl = 250;
inline constexpr int kSysvSemopm = 32;
inline constexpr int kSysvSemvmx = 32767;
inline constexpr size_t kSysvShmmax = 16u * 1024u * 1024u;
inline constexpr size_t kSysvMsgmax = 8192;
inline constexpr size_t kSysvMsgmnb = 16384;

[[nodiscard]] int64_t sysv_shmget(int key, uint64_t size, int shmflg);
[[nodiscard]] int64_t sysv_shmat(int shmid, uintptr_t shmaddr, int shmflg);
[[nodiscard]] int64_t sysv_shmdt(uintptr_t shmaddr);
[[nodiscard]] int64_t sysv_shmctl(int shmid, int cmd, uintptr_t buf);

[[nodiscard]] int64_t sysv_msgget(int key, int msgflg);
[[nodiscard]] int64_t sysv_msgsnd(int msqid, uintptr_t msgp, uint64_t msgsz,
                                  int msgflg);
[[nodiscard]] int64_t sysv_msgrcv(int msqid, uintptr_t msgp, uint64_t msgsz,
                                  int64_t msgtyp, int msgflg);
[[nodiscard]] int64_t sysv_msgctl(int msqid, int cmd, uintptr_t buf);

[[nodiscard]] int64_t sysv_semget(int key, int nsems, int semflg);
[[nodiscard]] int64_t sysv_semop(int semid, uintptr_t sops, uint64_t nsops);
[[nodiscard]] int64_t sysv_semtimedop(int semid, uintptr_t sops, uint64_t nsops,
                                      uintptr_t timeout);
[[nodiscard]] int64_t sysv_semctl(int semid, int semnum, int cmd,
                                  uintptr_t arg);

void sysvipc_on_fork(Process* parent, Process* child);
void sysvipc_on_exit(Process* p);
void sysvipc_note_unmap(Process* p, uintptr_t start, uintptr_t end);

[[nodiscard]] size_t sysvipc_format_shm(char* buf, size_t buflen);
[[nodiscard]] size_t sysvipc_format_msg(char* buf, size_t buflen);
[[nodiscard]] size_t sysvipc_format_sem(char* buf, size_t buflen);
