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
- TCP: `connect` against a listening socket creates a loopback peer pair
  synchronously; `connect` against any other address sends a real SYN and the
  driver's poll loop finishes the handshake. `send`/`recv` move in-order
  payload bytes, one segment is kept in flight and replayed by
  `net_tcp_service()` when the peer does not acknowledge it, and `close`
  emits `FIN|ACK`. There is no receive window scaling, no out-of-order
  reassembly, no `TIME_WAIT` state and no TCP options yet;
- ARP request/reply with a four-entry neighbour cache, used only by a real
  interface: loopback has no link address and keeps a zero MAC.

TCP segments carry a checksum over the IPv4 pseudo-header and the segment, and
an inbound segment whose checksum does not verify is dropped. The loopback
handshake stays synchronous because both endpoints live in one socket table;
a wire connection is the state machine that the driver polls drive: it moves
from `NET_SYN_SENT` to `NET_ESTABLISHED` on a matching `SYN|ACK`, then to
`NET_CLOSE_WAIT` after the peer's `FIN`, and to `NET_CLOSED` on `RST`. Only
one segment is kept outstanding (`tcp_tx_frame`), which keeps the
retransmission logic to a single cached frame and bounds memory use. Because
the stack has no timer callback, the retry interval is `NET_TCP_RETRY_POLLS`
driver polls (1024) and `NET_TCP_RETRIES` replays (4) before the socket fails;
`net_tcp_retransmits()` counts the replays. A retransmitted frame re-reads the
next-hop MAC from the ARP cache, so a SYN sent before the ARP reply arrived
still reaches the peer.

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
device configuration when `VIRTIO_NET_F_MAC` is offered. That address is what
a machine without a configuration file uses; both headless images also carry
`etc/network`, and the boot path applies it before the link self-test runs.

## Static configuration and `ifreq`

`net_configure_text()` parses a small `/etc/network` subset, one interface per
line:

```
# comment
eth0 10.0.2.15/24 gw 10.0.2.2 mtu 1500
```

The line names an interface and its IPv4 address with a prefix length (a
missing `/prefix` means `/24`); `gw` and `mtu` are optional and, like any
keyword, may follow in either order. The parser is byte-wise over the caller's
buffer: no allocation, no extra copy and
every loop bounded by the buffer end. A line naming an interface that is not
registered is ignored, which is the Unix behaviour when a configuration
mentions an absent NIC. Applying a line goes through `net_iface_configure()`,
which replaces the address, mask, gateway and MTU and drops the ARP cache,
because neighbours learned on the old subnet no longer apply. i386 reads the
file with `usermode_apply_network_config()` after the boot namespace is
mounted; x86-64 reads it from the RAM initramfs in `apply_network_config64()`.
Success reports `NET-CONFIG-OK` / `HAKU64-NET-CONFIG-OK`, and a missing file
reports `NET-CONFIG-SKIP` / `HAKU64-NET-CONFIG-SKIP` while the driver's
defaults stay in use.

`ioctl` on a socket descriptor answers the `ifreq` queries an `ifconfig`-style
tool makes, with the Linux request numbers and the 32-byte `struct ifreq`
layout (a 16-byte name followed by a `sockaddr`/`short`/`int` union):

| Request | Answer |
| --- | --- |
| `SIOCGIFADDR` (`0x8915`) | `sockaddr_in` with the interface address |
| `SIOCGIFNETMASK` (`0x891B`) | `sockaddr_in` with the netmask |
| `SIOCGIFFLAGS` (`0x8913`) | `IFF_UP`, `IFF_BROADCAST`, `IFF_RUNNING` |
| `SIOCGIFHWADDR` (`0x8927`) | ARPHRD_ETHER and the six-byte MAC |
| `SIOCGIFMTU` (`0x8921`) | the interface MTU |

A descriptor that is not a socket fails with `ENOTTY`, an unknown interface
name with `ENODEV`, and a bad user pointer with `EFAULT`. The record is copied
in once for the name and out once for the answer.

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
device reports `NET-VIRTIO-SKIP`/`HAKU64-VIRTIO-SKIP` instead of failing. It
then opens a stream socket to `10.0.2.2:8080`, sends `HAKU-TCP-REQ` and waits
for `HAKU-TCP-REPLY`, which exercises the real handshake, checksums, payload
delivery and close over the link: `NET-TCP-OK` / `HAKU64-NET-TCP-OK`, with a
`retransmits=N` field from `net_tcp_retransmits()`. The boot path applies
`etc/network` first and prints `NET-CONFIG-OK` /
`HAKU64-NET-CONFIG-OK`, so the link test also proves the configured address
is the one on the wire.
The headless build attaches `virtio-net-pci` and answers the guest's ARP,
ICMP and TCP frames from a host-side UDP endpoint (see
[building](building.md#networking)), so the marker does not depend on a
particular host's slirp behaviour. The endpoint drops the guest's first SYN on
purpose and answers the retransmission, and `build.py` fails the run unless
`retransmits=` is at least 1, so the marker proves the replay path and not only
a handshake that happened to arrive. The user-library tests
(`user/tests/libtest.c` and `user/tests/init64.c`) exercise the syscall path
end to end — TCP bind/listen/connect/accept/send/recv and UDP
bind/sendto/recvfrom, plus the `lo` `ifreq` queries and the `ENODEV` answer for
a missing name — and print `USER-NET-OK` and `HAKU64-USER-NET-OK`.
Both markers are required by `python build.py headless` on their respective
ports.

What is still missing: a DHCP client, a device interrupt path instead of
polling, ARP cache aging, TCP listeners on a wire interface (an inbound SYN
matches no socket and is dropped), a real retransmission timeout instead of a
poll count, windowed/out-of-order receive, a retransmitted `FIN`, and userland
tools such as `ping` and `wget` against a host service.
