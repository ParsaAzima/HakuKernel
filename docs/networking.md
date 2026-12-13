# Networking

[Back to the documentation index](README.md)

Haku has one IPv4 stack, compiled into both the x86-64 and i386 kernels from
`kernel/net/net.c`. It is deliberately freestanding: a fixed interface table,
a fixed packet pool and a fixed socket table, with no allocator and no timer
callback. A virtio-net driver (`kernel/net/virtio_net.c`, with per-port MMIO
and DMA hooks in `virtio32.c`/`virtio64.c`) hands complete Ethernet frames to
`net_receive()` and takes outbound frames from the stack's interface transmit
hook; the same IPv4/ARP/ICMP/UDP/TCP handlers serve both loopback and the
card.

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
- ARP request/reply with a four-entry neighbour cache, used only by a real
  interface: loopback has no link address and keeps a zero MAC.

The tables are bounded: `NET_MAX_IFACES` 4, `NET_MAX_SOCKETS` 16,
`NET_MAX_BACKLOG` 4, `NET_PKT_SIZE` 1536 and `NET_PKT_COUNT` 32. A full pool
drops packets instead of allocating; statistics are available through
`net_stat_packets()` and `net_stat_dropped()`.

## The virtio-net link

`virtio_net_init()` walks PCI bus 0 for vendor `0x1AF4` (device `0x1000` or
the modern `0x1041`), enables I/O, memory and bus-master access, and reads the
virtio 1.0 vendor capabilities for the common, notify and device
configuration regions. Only the modern layout is accepted, so a legacy
transitional device that offers no vendor capabilities is reported as absent.
The BARs are mapped uncached by the port hook (`paging_mmio_map` on i386,
`paging64_map_device_page` on x86-64); the common driver never touches a
BAR through the direct map, because write-back caching would hide both its
own available-ring writes and the device's used-ring writes.

Two split virtqueues are used, one ring page each: descriptors at offset 0,
the available ring at `0x200` and the used ring at `0x400`. RX posts eight
1536-byte buffers as `VIRTQ_DESC_F_WRITE` descriptors; TX owns one buffer and
waits for the used entry before returning, so `transmit` never reuses a frame
the device still holds. The driver polls the used ring (bounded by
`VQ_POLL_LIMIT`) instead of taking a device interrupt, so it runs from the
boot self-test on both ports without depending on PCI interrupt routing; an
IRQ path is future work. Descriptors and ring entries carry physical
addresses, obtained through the port's contiguous-page allocator.

The interface is registered as `eth0` with the static address QEMU's user-mode
network hands out: `10.0.2.15/24`, gateway `10.0.2.2`, MAC read from the
device configuration when `VIRTIO_NET_F_MAC` is offered. Configuration is
deliberately static for now; there is no DHCP or `/etc/network` reader.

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
on x86-64. The NIC self-test (`virtio_net_self_test()`) clears the loopback
echo flag, ARPs for the gateway, then sends an ICMP echo request and waits
for a reply, proving a real PCI DMA round trip; it produces `NET-VIRTIO-OK`
on i386 and `HAKU64-VIRTIO-OK` on x86-64, and a machine without a virtio
device reports `NET-VIRTIO-SKIP`/`HAKU64-VIRTIO-SKIP` instead of failing.
The headless build attaches `virtio-net-pci` and answers the guest's ARP and
ICMP frames from a host-side UDP endpoint (see
[building](building.md#networking)), so the marker does not depend on a
particular host's slirp behaviour. The user-library tests
(`user/tests/libtest.c` and `user/tests/init64.c`) exercise the syscall path
end to end — TCP bind/listen/connect/accept/send/recv and UDP
bind/sendto/recvfrom — and print `USER-NET-OK` and `HAKU64-USER-NET-OK`.
Both markers are required by `python build.py headless` on their respective
ports.

What is still missing: interface configuration (DHCP or `/etc/network`), an
`ifconfig`-style `ioctl` surface, a device interrupt path instead of polling,
ARP cache aging, larger TCP payloads with retransmission, and userland tools
such as `ping` and `wget` against a host service.
