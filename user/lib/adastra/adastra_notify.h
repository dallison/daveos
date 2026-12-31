#pragma once

#define ADASTRA_NOTIFY_ENV "STAGEZERO_NOTIFY_FD"

#ifdef __cplusplus
extern "C" {
#endif

/* Borrow the inherited descriptor, or -1 when not started with notify. */
int adastra_notify_fd(void);

/* Call once during startup, before serving clients or forking workers.
 * Consumes the descriptor and environment variable. No-op outside StageZero. */
void adastra_notify_ready(void);

/* For a supervisor whose child owns the readiness handshake after fork. */
void adastra_notify_discard(void);

#ifdef __cplusplus
}
#endif
