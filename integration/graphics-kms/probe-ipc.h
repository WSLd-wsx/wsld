// SPDX-License-Identifier: MIT
#ifndef WSX_PROBE_IPC_H
#define WSX_PROBE_IPC_H

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* One private SOCK_SEQPACKET record per file. The sender never waits for
 * space because the receiver waits for process exit before draining it. */
static int transfer_fd(int sock, void *data, size_t length, int fd)
{
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct iovec iov = {.iov_base = data, .iov_len = length};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    if (fd >= 0) {
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(fd));
        memcpy(CMSG_DATA(c), &fd, sizeof(fd));
        return sendmsg(sock, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)length ? 0 : -1;
    }
    ssize_t size = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
    if (size < 0) return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (size != (ssize_t)length || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
        !c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
        c->cmsg_len != CMSG_LEN(sizeof(fd)) || CMSG_NXTHDR(&msg, c)) {
        /* A short or truncated record may still install descriptors. */
        for (; c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
            for (size_t i = 0; CMSG_LEN(i + sizeof(fd)) <= c->cmsg_len; i += sizeof(fd)) {
                memcpy(&fd, CMSG_DATA(c) + i, sizeof(fd));
                close(fd);
            }
        }
        return -1;
    }
    memcpy(&fd, CMSG_DATA(c), sizeof(fd));
    return fd;
}

/* The direct scanout producer must keep its image alive through ADDFB2.
 * A closed peer or malformed acknowledgement is a failed import. */
static inline int confirm_import(int sock)
{
    return send(sock, "I", 1, MSG_NOSIGNAL) == 1;
}

static inline int import_confirmed(int sock)
{
    char ack[2];
    return recv(sock, ack, sizeof(ack), 0) == 1 && ack[0] == 'I';
}

static int producer_exited(pid_t pid)
{
    int status;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) && !WEXITSTATUS(status);
}
#endif
