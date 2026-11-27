/* Haku socket ABI. The structures match Linux, so a statically linked
 * program sees the same layout it would on a real kernel. */
#ifndef HAKU_SOCKET_H
#define HAKU_SOCKET_H

#include <haku/types.h>

#define AF_INET       2
#define SOCK_STREAM   1
#define SOCK_DGRAM    2
#define SOCK_RAW      3
#define IPPROTO_ICMP  1
#define IPPROTO_TCP   6
#define IPPROTO_UDP   17

struct in_addr {
    unsigned int s_addr;            /* network byte order */
};

struct sockaddr_in {
    unsigned short sin_family;
    unsigned short sin_port;        /* network byte order */
    struct in_addr sin_addr;
    unsigned char sin_zero[8];
};

struct sockaddr {
    unsigned short sa_family;
    char sa_data[14];
};

int socket(int domain, int type, int protocol);
int bind(int fd, const struct sockaddr *addr, unsigned int length);
int connect(int fd, const struct sockaddr *addr, unsigned int length);
int listen(int fd, int backlog);
int accept(int fd, struct sockaddr *addr, unsigned int *length);
int send(int fd, const void *buffer, unsigned int length, int flags);
int recv(int fd, void *buffer, unsigned int length, int flags);
int sendto(int fd, const void *buffer, unsigned int length, int flags,
           const struct sockaddr *addr, unsigned int addrlen);
int recvfrom(int fd, void *buffer, unsigned int length, int flags,
             struct sockaddr *addr, unsigned int *addrlen);
int shutdown(int fd, int how);

#endif
