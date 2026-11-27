/* x86-64 socket wrappers. Unlike i386, Linux x86-64 gives each socket call
 * its own syscall number, so these are direct one-call shells. */
#include <haku/abi64.h>
#include <haku/socket.h>

int socket(int domain, int type, int protocol) {
    return (int)haku64_errno_check(
        haku64_syscall3(HAKU64_SYS_SOCKET, domain, type, protocol));
}

int bind(int fd, const struct sockaddr *addr, unsigned int length) {
    return (int)haku64_errno_check(
        haku64_syscall3(HAKU64_SYS_BIND, fd, (long long)addr, length));
}

int connect(int fd, const struct sockaddr *addr, unsigned int length) {
    return (int)haku64_errno_check(
        haku64_syscall3(HAKU64_SYS_CONNECT, fd, (long long)addr, length));
}

int listen(int fd, int backlog) {
    return (int)haku64_errno_check(
        haku64_syscall2(HAKU64_SYS_LISTEN, fd, backlog));
}

int accept(int fd, struct sockaddr *addr, unsigned int *length) {
    int result = (int)haku64_errno_check(
        haku64_syscall3(HAKU64_SYS_ACCEPT, fd, (long long)addr, 0));

    (void)length;
    return result;
}

/* send()/recv() are sendto()/recvfrom() with no address. Both use the same
 * syscall number, so pass an explicit NULL destination and zero length: the
 * kernel reads the address from the 5th syscall argument (R8) and the address
 * length from the 6th (R9), and a syscall4 would leave stale values there. */
int send(int fd, const void *buffer, unsigned int length, int flags) {
    return (int)haku64_errno_check(
        haku64_syscall6(HAKU64_SYS_SENDTO, fd, (long long)buffer, length,
                        flags, 0, 0));
}

int recv(int fd, void *buffer, unsigned int length, int flags) {
    return (int)haku64_errno_check(
        haku64_syscall6(HAKU64_SYS_RECVFROM, fd, (long long)buffer, length,
                        flags, 0, 0));
}

int sendto(int fd, const void *buffer, unsigned int length, int flags,
           const struct sockaddr *addr, unsigned int addrlen) {
    return (int)haku64_errno_check(
        haku64_syscall6(HAKU64_SYS_SENDTO, fd, (long long)buffer, length,
                        flags, (long long)addr, addrlen));
}

int recvfrom(int fd, void *buffer, unsigned int length, int flags,
             struct sockaddr *addr, unsigned int *addrlen) {
    return (int)haku64_errno_check(
        haku64_syscall6(HAKU64_SYS_RECVFROM, fd, (long long)buffer, length,
                        flags, (long long)addr, (long long)addrlen));
}

int shutdown(int fd, int how) {
    return (int)haku64_errno_check(
        haku64_syscall2(HAKU64_SYS_SHUTDOWN, fd, how));
}
