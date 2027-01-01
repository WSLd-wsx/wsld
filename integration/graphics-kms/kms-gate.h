// SPDX-License-Identifier: MIT
#ifndef WSX_KMS_GATE_H
#define WSX_KMS_GATE_H

/* Return a pending sync file from a submission on this session's Venus GPU.
 * The caller owns the fd and must release the gate on every exit path. */
struct kms_gate;
struct kms_gate *kms_gate_open(int card, const char *render, int *sync_fd);
int kms_gate_release(struct kms_gate *gate);

#endif
