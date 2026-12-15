/* Haku networking: a small, freestanding IPv4 stack shared by both ports.
 *
 * The stack is deliberately bounded: a fixed interface table, a fixed packet
 * pool and a fixed socket table. No allocator, no timer callback and no IRQ
 * work is needed for the loopback path, which is what the boot self-tests
 * use. A real device driver (virtio-net) hands received frames to
 * net_receive() from its polled RX path and takes outbound frames through the
 * interface's transmit hook; the same protocol code handles both. The driver
 * could also be called from an interrupt once one is wired up.
 *
 * Addresses are stored in network byte order, exactly as they appear on the
 * wire. The helpers net_htons/net_htonl do the byte swap on these little
 * endian ports.
 */
#ifndef HAKU_NET_H
#define HAKU_NET_H

#include "cpu.h"

#define NET_AF_INET       2u
#define NET_SOCK_STREAM   1u
#define NET_SOCK_DGRAM    2u
#define NET_SOCK_RAW      3u

#define NET_MAX_IFACES    4u
#define NET_MAX_SOCKETS   16u
#define NET_MAX_BACKLOG   4u
#define NET_PKT_SIZE      1536u
#define NET_PKT_COUNT     32u
#define NET_IFNAME_LEN    8u

/* Socket states. A listening socket stays in NET_LISTEN; accept() clones it
 * into a new socket that moves through the handshake to NET_ESTABLISHED. */
#define NET_CLOSED        0u
#define NET_BOUND         1u
#define NET_LISTEN        2u
#define NET_SYN_SENT      3u
#define NET_ESTABLISHED   4u
#define NET_CLOSE_WAIT    5u

#define NET_IPPROTO_ICMP  1u
#define NET_IPPROTO_TCP   6u
#define NET_IPPROTO_UDP   17u

#define NET_ERR           (-1)
#define NET_OK            0

/* Initialise the loopback interface and the packet/socket tables. Safe to
 * call more than once; the second call is a no-op. */
int net_init(void);

/* Byte order and checksum helpers, exported for device drivers and tests. */
uint16_t net_htons(uint16_t value);
uint32_t net_htonl(uint32_t value);
uint16_t net_checksum(const void *data, uint32_t length);

/* Interface registry. `ip`, `mask` and `gateway` are in network byte order. */
int net_iface_register(const char *name, const uint8_t mac[6], uint32_t ip,
                       uint32_t mask, uint32_t gateway, uint32_t mtu,
                       int (*transmit)(uint32_t iface, const uint8_t *frame,
                                       uint32_t length));
int net_iface_by_ip(uint32_t ip);
int net_iface_by_name(const char *name);
int net_iface_count(void);
const char *net_iface_name(int iface);
uint32_t net_iface_ip(int iface);
uint32_t net_iface_mask(int iface);
uint32_t net_iface_gateway(int iface);
uint32_t net_iface_mtu(int iface);
void net_iface_mac(int iface, uint8_t mac[6]);

/* Replace the static addressing of an interface a driver has already
 * registered. Addresses are in network byte order; a zero `mtu` keeps the
 * current one. Returns NET_OK, or NET_ERR for an unknown interface or a
 * nonsensical value. Cached neighbours are dropped. */
int net_iface_configure(int iface, uint32_t ip, uint32_t mask,
                        uint32_t gateway, uint32_t mtu);

/* ifreq queries for ioctl(SIOCGIF*). `ifreq` is Linux's 32-byte layout: a
 * NUL-padded 16-byte name followed by a union that starts with sockaddr.
 * The stack fills the whole buffer, so a caller copies all 32 bytes back. */
#define NET_IFREQ_FLAGS    1u
#define NET_IFREQ_ADDR     2u
#define NET_IFREQ_NETMASK  3u
#define NET_IFREQ_HWADDR   4u
#define NET_IFREQ_MTU      5u
int net_ifreq(int iface, uint32_t what, uint8_t *ifreq);

/* Apply an /etc/network-style description: one interface per line,
 * `name address/prefix [gw address] [mtu bytes]`. Unknown interfaces are
 * ignored. Returns the number of interfaces configured, or NET_ERR when the
 * text holds nothing applicable. */
int net_configure_text(const char *text, uint32_t length);

/* A device driver hands a complete Ethernet frame to the stack. The loopback
 * interface uses the same entry point from its transmit hook. */
int net_receive(int iface, const uint8_t *frame, uint32_t length);

/* Socket API. These are the kernel-side operations the syscall layer calls;
 * an fd table maps a descriptor to one of these ids. */
int net_socket(int domain, int type, int protocol);
int net_bind(int id, uint32_t ip, uint16_t port);
int net_listen(int id, uint32_t backlog);
int net_connect(int id, uint32_t ip, uint16_t port);
int net_accept(int id, uint32_t *ip, uint16_t *port);
int net_send(int id, const void *data, uint32_t length);
int net_sendto(int id, const void *data, uint32_t length, uint32_t ip,
               uint16_t port);
int net_recv(int id, void *data, uint32_t capacity);
int net_recvfrom(int id, void *data, uint32_t capacity, uint32_t *ip,
                 uint16_t *port);
int net_shutdown(int id);
int net_close(int id);
uint32_t net_socket_state(int id);
uint32_t net_socket_rx_pending(int id);
uint32_t net_stat_packets(void);
uint32_t net_stat_dropped(void);

/* A polled NIC driver calls net_tcp_service() on every poll. It replays the
 * one cached, unacknowledged TCP segment after a bounded wait, which is what
 * retransmits a SYN or a data segment over a real link. net_tcp_retransmits()
 * counts the replays, so a boot marker can prove the timer ran. */
void net_tcp_service(void);
uint32_t net_tcp_retransmits(void);

/* Link-layer helpers for a real NIC: issue an ARP request for an IPv4
 * neighbour, read a resolved MAC from the small ARP cache, and build an
 * ICMP echo request frame. */
void net_arp_request(int iface, uint32_t ip);
uint32_t net_build_icmp_echo(int iface, uint32_t destination, uint8_t *frame);
void net_clear_echo_reply(void);
int net_arp_resolved(int iface, uint32_t ip, uint8_t *mac);
uint32_t net_echo_reply_seen(void);

/* Boot self-test: ICMP echo, UDP datagram and a TCP connect/send/recv/close
 * over loopback. Returns 1 when every step worked. */
int net_self_test(void);

#endif
