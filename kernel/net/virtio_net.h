/* Virtio 1.0 networking over PCI: shared driver declarations.
 *
 * The driver polls the used ring rather than taking a device IRQ, so the same
 * code runs from the boot self-test on both ports without depending on how a
 * particular QEMU machine routes PCI interrupts. Architecture hooks map the
 * device's MMIO BAR into a kernel window and hand the driver physically
 * contiguous pages for the descriptor rings and packet buffers.
 */
#ifndef HAKU_VIRTIO_NET_H
#define HAKU_VIRTIO_NET_H

#include "cpu.h"

typedef unsigned long long vu64;   /* 64-bit feature bits and guest addresses */

/* Map `bytes` of MMIO at physical `phys` into an uncached kernel window.
 * Returns a kernel pointer to page offset (phys & 4095), or 0 on failure. */
/* Write the 32-bit PCI configuration address register (0xCF8). Byte and word
 * writes are not sufficient on every chipset; the shared driver uses this
 * hook so each port can issue one full 32-bit out. */
void virtio_arch_pci_address(uint32_t address);

void *virtio_arch_map_mmio(vu64 phys, uint32_t bytes, uint32_t slot);

/* Allocate `pages` physically contiguous 4 KiB pages. `phys_out` receives the
 * physical base; the return value is a kernel pointer to it. The contents are
 * unspecified: the caller initialises anything the device may read. */
void *virtio_arch_alloc_pages(uint32_t pages, vu64 *phys_out);

/* Discover and initialise the first virtio-net PCI device. Returns 1 when a
 * device was configured and registered with the net stack, 0 when none is
 * present (a legitimate configuration, e.g. a machine with no NIC). */
int virtio_net_init(void);

/* Drain completions: hand received frames to net_receive and recycle their
 * buffers. Returns the number of frames received. */
uint32_t virtio_net_poll(void);

/* Send one complete Ethernet frame on an interface. The signature matches
 * the net stack's transmit callback. Returns NET_OK or NET_ERR. */
int virtio_net_transmit(uint32_t iface, const uint8_t *frame, uint32_t length);

/* Boot self-test: ARP for the gateway and exchange an ICMP echo through the
 * NIC. Returns 1 on success, 0 when no device is present, -1 on failure. */
int virtio_net_self_test(void);

/* Frames sent and received through the device, for diagnostics. */
void virtio_net_stats(uint32_t *tx, uint32_t *rx);

#endif
