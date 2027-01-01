// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <sys/mman.h>
#include "../integration/graphics-kms/probe-ipc.h"

int main(void)
{
    int sockets[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(sockets[0]);
        for (unsigned i = 0; i < 20; ++i) {
            int fd = memfd_create("probe", MFD_CLOEXEC);
            assert(fd >= 0 && write(fd, &i, sizeof(i)) == sizeof(i));
            assert(!transfer_fd(sockets[1], &i, sizeof(i), fd));
            close(fd);
        }
        unsigned bad = 0;
        assert(send(sockets[1], &bad, sizeof(bad), 0) == sizeof(bad));
        int file = open("/dev/null", O_RDONLY);
        assert(file >= 0 && !transfer_fd(sockets[1], &bad, sizeof(bad), file));
        close(file);
        close(sockets[1]);
        _exit(0);
    }
    close(sockets[1]);
    assert(producer_exited(pid));
    for (unsigned i = 0; i < 20; ++i) {
        unsigned id = ~0u, got = ~0u;
        int fd = transfer_fd(sockets[0], &id, sizeof(id), -1);
        assert(fd >= 0 && id == i && fcntl(fd, F_GETFD) == FD_CLOEXEC);
        assert(pread(fd, &got, sizeof(got), 0) == sizeof(got) && got == i);
        close(fd);
    }
    unsigned id;
    assert(transfer_fd(sockets[0], &id, sizeof(id), -1) == -1);
    int next = dup(sockets[0]);
    assert(next >= 0);
    close(next);
    assert(transfer_fd(sockets[0], &id, 1, -1) == -1);
    int again = dup(sockets[0]);
    assert(again == next);
    close(again);
    assert(transfer_fd(sockets[0], &id, sizeof(id), -1) == -1);
    close(sockets[0]);
    pid = fork();
    assert(pid >= 0);
    if (!pid) _exit(42);
    assert(!producer_exited(pid));
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets));
    pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(sockets[0]);
        int file = memfd_create("frame", MFD_CLOEXEC);
        unsigned pitch = 4096;
        assert(file >= 0 && !transfer_fd(sockets[1], &pitch, sizeof(pitch), file));
        close(file);
        _exit(import_confirmed(sockets[1]) ? 0 : 1);
    }
    close(sockets[1]);
    unsigned pitch = 0;
    int frame = transfer_fd(sockets[0], &pitch, sizeof(pitch), -1);
    assert(frame >= 0 && pitch == 4096);
    close(frame);
    assert(waitpid(pid, NULL, WNOHANG) == 0);
    assert(confirm_import(sockets[0]));
    close(sockets[0]);
    assert(producer_exited(pid));
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets));
    assert(send(sockets[0], "IX", 2, 0) == 2 && !import_confirmed(sockets[1]));
    assert(send(sockets[0], "X", 1, 0) == 1 && !import_confirmed(sockets[1]));
    close(sockets[0]);
    assert(!import_confirmed(sockets[1]) && !confirm_import(sockets[1]));
    close(sockets[1]);
    return 0;
}
