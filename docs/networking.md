# Networking

[Back to the documentation index](README.md)

Haku has one IPv4 stack, compiled into both the x86-64 and i386 kernels from
`kernel/net/net.c`. It is deliberately freestanding: a fixed interface table,
a fixed packet pool and a fixed socket table, with no allocator, no timer
callback and no IRQ work on the loopback path. A future NIC driver will hand
complete Ethernet frames to `net_receive()` from its interrupt handler and
call `net_transmit()` from its TX path; the same IPv4/ICMP/UDP/TCP handlers
will serve both loopback and a real card.

## What the stack carries

The loopback interface `lo` is registered at `127.0.0.1/8` with an MTU of
1482 bytes. IP addresses are held in network byte order, as they appear on
the wire; port arguments are in host order at the socket API and are swapped
by `net_htons` when a TCP or UDP header is built. Every packet uses
real Ethernet and IPv4 framing, so a device driver does not need a second
protocol path. The stack implements:

- IPv4 with a header checksum, plus ICMP echo request/reply;
- UDP datagrams with source/destination ports;
- a synchronous TCP subset: `connect` against a listening socket creates a
  peer pair, and `send`/`recv` move in-order payload bytes; there is no
  retransmission timer, window management or `TIME_WAIT` state yet;
- ARP is not implemented — a real Ethernet NIC cannot be attached until it
  is.

The tables are bounded: `NET_MAX_IFACES` 4, `NET_MAX_SOCKETS` 16,
`NET_MAX_BACKLOG` 4, `NET_PKT_SIZE` 1536 and `NET_PKT_COUNT` 32. A full pool
drops packets instead of allocating; statistics are available through
`net_stat_packets()` and `net_stat_dropped()`.

## Sockets as descriptors

Sockets are ordinary descriptors in the existing fd tables. On x86-64
(`kernel/arch/x86_64/kernel/fs64.c`) a description holds a `FS64_SOCKET` slot
and a net socket id; on i386 (`kernel/fs/vfs/vfs.c`) an open file description
has a `VFS_OFD_SOCKET` kind and the same id. `read` and `write` dispatch to
`net_recv` and `net_send`, `close` releases the underlying socket, and `dup`,
`fork` inheritance and `poll` use the usual descriptor paths. `poll` reports
`POLLIN` when the socket has queued RX data and `POLLOUT` for a writable
socket. The socket-specific calls recover the net id with `fs64_socket_id` or
`vfs_socket_id` and reject a descriptor of any other kind with `-EBADF`.

The kernel-level API is declared in `kernel/net/net.h`: `net_socket`,
`net_bind`, `net_listen`, `net_connect`, `net_accept`, `net_send`, `net_sendto`,
`net_recv`, `net_recvfrom`, `net_shutdown` and `net_close`. IP addresses are
passed in network byte order exactly as in `sockaddr_in`; ports are converted
from the network-order field to host order at the syscall boundary.

## User ABI

`include/haku/socket.h` defines `AF_INET`, `SOCK_STREAM`, `SOCK_DGRAM`,
`IPPROTO_TCP`, `IPPROTO_UDP`, `IPPROTO_ICMP`, `sockaddr`, `sockaddr_in` and
`in_addr`, with the Linux layouts. The two user libraries provide the same
wrapper set:

- x86-64 (`user/lib64/socket64.c`) uses the individual Linux syscall numbers
  41 (`socket`), 42 (`connect`), 43 (`accept`), 44 (`sendto`), 45
  (`recvfrom`), 48 (`shutdown`), 49 (`bind`) and 50 (`listen`). `send` and
  `recv` are `sendto`/`recvfrom` with a NULL destination, passed explicitly
  so the 5th and 6th syscall arguments (R8 and R9) are not stale.
- i386 (`user/lib/socket.c`) uses Linux's multiplexed `socketcall(2)` number
  102 with the standard call codes in EBX and the argument array in ECX.

`send`/`recv` return the byte count on success; the net stack itself reports
success as `NET_OK`, so the syscall layer translates it. The syscall boundary
copies payloads through a 1408-byte kernel buffer (one loopback payload) and
validates every user pointer with `copy_from_user64`/`copy_to_user64` or their
i386 equivalents. Addresses are copied as a 16-byte `sockaddr_in` and the
port is byte-swapped once at the boundary. Unsupported families, types and
protocols fail with `-EINVAL`, and a bad descriptor with `-EBADF`.
`shutdown` closes both directions; `how` is accepted but not distinguished.

## Tests and limits

The boot self-test (`net_self_test()` in `kernel/net/net.c`) proves ICMP
echo, a UDP datagram and a TCP connect/send/recv/close on loopback with no
userland involved; it produces `NET-LOOPBACK-OK` on i386 and `HAKU64-NET-OK`
on x86-64. The user-library tests (`user/tests/libtest.c` and
`user/tests/init64.c`) exercise the syscall path end to end — TCP
bind/listen/connect/accept/send/recv and UDP bind/sendto/recvfrom — and print
`USER-NET-OK` and `HAKU64-USER-NET-OK`. Both markers are required by
`python build.py headless` on their respective ports.

What is still missing: ARP, a virtio-net PCI driver, interface configuration
(DHCP or `/etc/network`), an `ifconfig`-style `ioctl` surface, larger TCP
payloads with retransmission, and userland tools such as `ping` and `wget`
against a host service. Until a NIC driver exists, all traffic stays inside
the loopback interface.
