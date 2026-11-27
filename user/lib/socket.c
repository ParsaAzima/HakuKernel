/* 32-bit socket wrappers. Linux i386 multiplexes the calls through
 * sys_socketcall(102); the kernel decodes the argument array. */
#include <haku/errno.h>
#include <haku/socket.h>
#include <haku/syscall.h>

#define SCALL_SOCKET   1
#define SCALL_BIND     2
#define SCALL_CONNECT  3
#define SCALL_LISTEN   4
#define SCALL_ACCEPT   5
#define SCALL_SEND     9
#define SCALL_RECV     10
#define SCALL_SENDTO   11
#define SCALL_RECVFROM 12
#define SCALL_SHUTDOWN 13

int socket(int domain, int type, int protocol) {
    int args[6] = {0};   /* the kernel decodes a fixed six-word array */

    args[0] = domain;
    args[1] = type;
    args[2] = protocol;
    return haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_SOCKET, (int)args));
}

int bind(int fd, const struct sockaddr *addr, unsigned int length) {
    int args[6] = {0};   /* the kernel decodes a fixed six-word array */

    (void)length;
    args[0] = fd;
    args[1] = (int)addr;
    args[2] = 0;
    return haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_BIND, (int)args));
}

int connect(int fd, const struct sockaddr *addr, unsigned int length) {
    int args[6] = {0};   /* the kernel decodes a fixed six-word array */

    (void)length;
    args[0] = fd;
    args[1] = (int)addr;
    args[2] = 0;
    return haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_CONNECT, (int)args));
}

int listen(int fd, int backlog) {
    int args[6] = {0};   /* the kernel decodes a fixed six-word array */

    args[0] = fd;
    args[1] = backlog;
    return haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_LISTEN, (int)args));
}

int accept(int fd, struct sockaddr *addr, unsigned int *length) {
    int args[6] = {0};   /* the kernel decodes a fixed six-word array */
    int result;

    args[0] = fd;
    args[1] = (int)addr;
    args[2] = 0;
    result = haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_ACCEPT, (int)args));
    if (result >= 0 && length) *length = sizeof(struct sockaddr_in);
    return result;
}

int send(int fd, const void *buffer, unsigned int length, int flags) {
    int args[6] = {0};   /* the kernel decodes a fixed six-word array */

    (void)flags;
    args[0] = fd;
    args[1] = (int)buffer;
    args[2] = (int)length;
    return haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_SEND, (int)args));
}

int recv(int fd, void *buffer, unsigned int length, int flags) {
    int args[6] = {0};   /* the kernel decodes a fixed six-word array */

    (void)flags;
    args[0] = fd;
    args[1] = (int)buffer;
    args[2] = (int)length;
    return haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_RECV, (int)args));
}

int sendto(int fd, const void *buffer, unsigned int length, int flags,
           const struct sockaddr *addr, unsigned int addrlen) {
    int args[6];

    (void)flags;
    (void)addrlen;
    args[0] = fd;
    args[1] = (int)buffer;
    args[2] = (int)length;
    args[3] = 0;                    /* flags */
    args[4] = (int)addr;            /* Linux i386 puts the address here */
    args[5] = 0;
    return haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_SENDTO, (int)args));
}

int recvfrom(int fd, void *buffer, unsigned int length, int flags,
             struct sockaddr *addr, unsigned int *addrlen) {
    int args[6];
    int result;

    (void)flags;
    args[0] = fd;
    args[1] = (int)buffer;
    args[2] = (int)length;
    args[3] = 0;                    /* flags */
    args[4] = (int)addr;            /* Linux i386 puts the address here */
    args[5] = 0;
    result = haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_RECVFROM, (int)args));
    if (result >= 0 && addrlen) *addrlen = sizeof(struct sockaddr_in);
    return result;
}

int shutdown(int fd, int how) {
    int args[6] = {0};   /* the kernel decodes a fixed six-word array */

    (void)how;
    args[0] = fd;
    args[1] = 0;
    return haku_errno_check(
        haku_syscall2(HAKU_SYS_SOCKETCALL, SCALL_SHUTDOWN, (int)args));
}
