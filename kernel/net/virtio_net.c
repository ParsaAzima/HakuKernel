/* Virtio 1.0 networking over PCI.
 *
 * One device is supported: the first virtio-net function on PCI bus 0. The
 * driver speaks only the modern (virtio 1.0) PCI capability layout and uses
 * split virtqueues with a fixed, small ring size. It is deliberately
 * synchronous: the boot self-test kicks the queues and polls the used ring,
 * so no interrupt routing or IO-APIC setup is needed to prove the device.
 *
 * Queue memory is one page each: descriptors at 0, the available ring at
 * 0x200 and the used ring at 0x400. RX owns eight 4 KiB buffers; TX reuses
 * one. All addresses handed to the device are physical.
 */
#include "virtio_net.h"
#include "net.h"

#define PCI_DATA_PORT       0xCFCu

#define PCI_CMD_REG         0x04u
#define PCI_BAR0_REG        0x10u
#define PCI_CAPS_PTR_REG    0x34u

#define VIRTIO_CFG_BAR_BYTES 0x4000u

#define PCI_VENDOR_ID       0x1AF4u
#define PCI_DEV_VIRTIO_NET  0x1000u
#define PCI_DEV_VIRTIO_1_0  0x1041u

#define VIRTIO_CAP_VENDOR   0x09u
#define VIRTIO_CFG_COMMON   1u
#define VIRTIO_CFG_NOTIFY   2u
#define VIRTIO_CFG_ISR      3u
#define VIRTIO_CFG_DEVICE   4u
#define VIRTIO_CFG_PCI_CFG  5u

/* Common configuration offsets (virtio_pci_common_cfg). */
#define VC_FEATURE_SELECT   0u
#define VC_FEATURE          4u
#define VC_DRIVER_SELECT     8u
#define VC_DRIVER_FEATURE   12u
#define VC_STATUS           20u
#define VC_QUEUE_SELECT     22u
#define VC_QUEUE_SIZE       24u
#define VC_QUEUE_ENABLE     28u
#define VC_QUEUE_NOTIFY_OFF 30u
#define VC_QUEUE_DESC_LO    32u
#define VC_QUEUE_AVAIL_LO   40u
#define VC_QUEUE_USED_LO    48u

#define VIRTIO_STATUS_ACK   1u
#define VIRTIO_STATUS_DRIVER 2u
#define VIRTIO_STATUS_FEATURES_OK 8u
#define VIRTIO_STATUS_DRIVER_OK 4u
#define VIRTIO_STATUS_FAILED 128u

#define VIRTIO_NET_F_MAC    (1u << 5)
#define VIRTIO_F_VERSION_1  (1u << 0)   /* in feature word 1 */

#define VQ_DESC_BYTES       16u
#define VQ_RING_BYTES       4096u
#define VQ_AVAIL_OFFSET     0x200u
#define VQ_USED_OFFSET      0x400u
#define VQ_DESC_F_WRITE     2u
#define VQ_RX_BUFFERS       8u
#define VQ_FRAME_BYTES      1536u
#define VQ_POLL_LIMIT       4000000u


typedef struct {
    void *bar_virt[6];
    uint8_t common_bar, device_bar, notify_bar;
    uint32_t common_off, device_off, notify_off_base;
    int notify_present, common_present, device_present;
    volatile uint8_t *common;
    volatile uint8_t *device_cfg;
    volatile uint8_t *notify;
    uint32_t notify_multiplier;
    uint16_t notify_off[2];
    uint16_t queue_size;
    uint8_t mac[6];
    uint32_t iface;

    void *rx_ring;
    vu64 rx_ring_phys;
    void *tx_ring;
    vu64 tx_ring_phys;
    void *rx_data[VQ_RX_BUFFERS];
    vu64 rx_phys[VQ_RX_BUFFERS];
    void *tx_data;
    vu64 tx_phys;

    uint16_t rx_seen;
    uint16_t rx_posted;
    uint16_t tx_seen;
    uint16_t tx_posted;
    uint32_t stat_tx;
    uint32_t stat_rx;
    int active;
} virtio_net_t;

static virtio_net_t vn;

/* ------------------------------------------------------------ PCI config */

static uint32_t pci_config_read(uint32_t bus, uint32_t slot, uint32_t func,
                                uint32_t reg) {
    uint32_t aligned = reg & ~3u;
    uint32_t address = 0x80000000u | (bus << 16) | (slot << 11) |
                       (func << 8) | aligned;
    uint32_t value = 0;

    virtio_arch_pci_address(address);
    for (uint32_t delay = 0; delay < 64; delay++) {
        io_wait();
        cpu_pause();
    }
    for (uint32_t i = 0; i < 4; i++)
        value |= (uint32_t)inb(PCI_DATA_PORT + i) << (i * 8u);
    return value >> ((reg & 3u) * 8u);
}

static void pci_config_write(uint32_t bus, uint32_t slot, uint32_t func,
                             uint32_t reg, uint32_t value) {
    uint32_t address = 0x80000000u | (bus << 16) | (slot << 11) |
                       (func << 8) | (reg & 0xFCu);

    virtio_arch_pci_address(address);
    for (uint32_t delay = 0; delay < 64; delay++) {
        io_wait();
        cpu_pause();
    }
    for (uint32_t i = 0; i < 4; i++)
        outb(PCI_DATA_PORT + (reg & 3u) + i, (uint8_t)(value >> (i * 8u)));
}

/* ------------------------------------------------------ common cfg access */

static uint8_t common_read8(uint32_t offset) {
    return vn.common[offset];
}

static void common_write8(uint32_t offset, uint8_t value) {
    vn.common[offset] = value;
}

/* MMIO registers want accesses of their native width; byte-by-byte loops
 * are not guaranteed to latch a 32-bit register. */
static uint16_t common_read16(uint32_t offset) {
    return *(volatile uint16_t *)(vn.common + offset);
}

static void common_write16(uint32_t offset, uint16_t value) {
    *(volatile uint16_t *)(vn.common + offset) = value;
}

static uint32_t common_read32(uint32_t offset) {
    return *(volatile uint32_t *)(vn.common + offset);
}

static void common_write32(uint32_t offset, uint32_t value) {
    *(volatile uint32_t *)(vn.common + offset) = value;
}

static void common_write64(uint32_t offset, vu64 value) {
    common_write32(offset, (uint32_t)value);
    common_write32(offset + 4u, (uint32_t)(value >> 32));
}

static void put16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value) {
    for (uint32_t i = 0; i < 4; i++) p[i] = (uint8_t)(value >> (i * 8u));
}

static void put64_entry(uint8_t *p, vu64 value) {
    put32(p, (uint32_t)value);
    put32(p + 4, (uint32_t)(value >> 32));
}

/* ------------------------------------------------------------- capability */

static int read_capability(uint32_t slot, uint32_t cap, uint8_t *type,
                           uint8_t *bar, uint32_t *offset, uint32_t *length,
                           uint32_t *multiplier) {
    uint32_t first = pci_config_read(0, slot, 0, cap);

    if ((first & 0xFFu) != VIRTIO_CAP_VENDOR) return 0;
    *type = (uint8_t)(first >> 24);          /* cfg_type at cap+3 */
    *bar = (uint8_t)pci_config_read(0, slot, 0, cap + 4u);
    *offset = pci_config_read(0, slot, 0, cap + 8u);
    *length = pci_config_read(0, slot, 0, cap + 12u);
    *multiplier = *type == VIRTIO_CFG_NOTIFY
                      ? pci_config_read(0, slot, 0, cap + 16u) : 0u;
    return 1;
}

/* --------------------------------------------------------------- virtq IO */

static void kick(uint16_t queue) {
    volatile uint16_t *doorbell;

    if (queue >= 2u) return;
    /* Virtio 1.0: cap.offset + queue_notify_off * notify_off_multiplier,
     * with the queue index as the value written. 16-bit access is enough
     * (and is what QEMU's notify region expects). */
    doorbell = (volatile uint16_t *)(vn.notify +
                                     vn.notify_off[queue] *
                                     vn.notify_multiplier);
    *doorbell = queue;
}

static volatile uint16_t *avail_idx(void *ring) {
    return (volatile uint16_t *)((uint8_t *)ring + VQ_AVAIL_OFFSET + 2u);
}

static uint16_t *avail_slot(void *ring, uint32_t index) {
    return (uint16_t *)((uint8_t *)ring + VQ_AVAIL_OFFSET + 4u +
                        index * 2u);
}

static volatile uint16_t *used_idx(void *ring) {
    return (volatile uint16_t *)((uint8_t *)ring + VQ_USED_OFFSET + 2u);
}

static volatile uint16_t *used_id(void *ring, uint32_t index) {
    return (volatile uint16_t *)((uint8_t *)ring + VQ_USED_OFFSET + 4u +
                                 index * 8u);
}

static volatile uint32_t *used_len(void *ring, uint32_t index) {
    return (volatile uint32_t *)((uint8_t *)ring + VQ_USED_OFFSET + 8u +
                                 index * 8u);
}

/* ------------------------------------------------------------ initialising */

static int find_device(void) {
    uint32_t slot;

    for (slot = 0; slot < 32; slot++) {
        uint32_t ids = pci_config_read(0, slot, 0, 0);
        uint32_t vendor = ids & 0xFFFFu;
        uint32_t device = ids >> 16;
        if (vendor != PCI_VENDOR_ID) continue;
        if (device != PCI_DEV_VIRTIO_NET && device != PCI_DEV_VIRTIO_1_0)
            continue;
        return (int)slot;
    }
    return -1;
}

static int setup_queue(uint16_t index, vu64 desc, vu64 avail, vu64 used,
                       uint16_t *size_out) {
    uint16_t size;

    common_write16(VC_QUEUE_SELECT, index);
    size = common_read16(VC_QUEUE_SIZE);
    /* The driver's ring layout is fixed at eight descriptors, so a device
     * that offers fewer cannot be driven by this code. Never round up: that
     * would hand the device a ring larger than it announced. */
    if (size < VQ_RX_BUFFERS) return 0;
    size = VQ_RX_BUFFERS;
    vn.notify_off[index] = common_read16(VC_QUEUE_NOTIFY_OFF);
    common_write64(VC_QUEUE_DESC_LO, desc);
    common_write64(VC_QUEUE_AVAIL_LO, avail);
    common_write64(VC_QUEUE_USED_LO, used);
    common_write16(VC_QUEUE_ENABLE, 1u);
    *size_out = size;
    return 1;
}

static void init_rx_descriptors(void) {
    uint8_t *desc = (uint8_t *)vn.rx_ring;

    for (uint32_t i = 0; i < VQ_RX_BUFFERS; i++) {
        uint8_t *entry = desc + i * VQ_DESC_BYTES;
        put64_entry(entry, vn.rx_phys[i]);
        put32(entry + 8, VQ_FRAME_BYTES);
        put16(entry + 12, VQ_DESC_F_WRITE);
        put16(entry + 14, 0);
        *avail_slot(vn.rx_ring, i) = (uint16_t)i;
    }
    vn.rx_posted = VQ_RX_BUFFERS;
    *avail_idx(vn.rx_ring) = vn.rx_posted;
    kick(0);
}

/* Decode a 32- or 64-bit memory BAR. I/O BARs are not used by virtio. */
static vu64 bar_base(uint32_t slot, uint32_t index, uint32_t *width) {
    uint32_t reg = PCI_BAR0_REG + index * 4u;
    uint32_t low = pci_config_read(0, slot, 0, reg);

    *width = 1;
    if (low & 1u) return 0;
    if ((low & 6u) == 4u) {
        vu64 high = pci_config_read(0, slot, 0, reg + 4u);
        *width = 2;
        return (vu64)(low & 0xFFFFFFF0u) | (high << 32);
    }
    return (vu64)(low & 0xFFFFFFF0u);
}

int virtio_net_init(void) {
    int slot = find_device();
    uint32_t command, cap;
    uint8_t cap_type = 0, cap_bar = 0;
    uint32_t cap_offset = 0, cap_length = 0, multiplier = 0;
    vu64 device_features, driver_features;

    if (slot < 0) return 0;
    if (vn.active) return 1;

    /* Enable I/O, memory and bus master so the PCI BARs respond. */
    command = pci_config_read(0, (uint32_t)slot, 0, PCI_CMD_REG);
    pci_config_write(0, (uint32_t)slot, 0, PCI_CMD_REG, command | 0x7u);

    cap = pci_config_read(0, (uint32_t)slot, 0, PCI_CAPS_PTR_REG) & 0xFFu;
    for (uint32_t seen = 0; cap >= 0x40u && seen < 16u; seen++) {
        uint8_t next = (uint8_t)(pci_config_read(0, (uint32_t)slot, 0,
                                                  cap & ~3u) >> 8);
        read_capability((uint32_t)slot, cap, &cap_type, &cap_bar,
                        &cap_offset, &cap_length, &multiplier);
        if (cap_bar < 6u && cap_length &&
            cap_offset + cap_length <= VIRTIO_CFG_BAR_BYTES) {
            if (cap_type == VIRTIO_CFG_COMMON) {
                vn.common_bar = cap_bar;
                vn.common_off = cap_offset;
                vn.common_present = 1;
            } else if (cap_type == VIRTIO_CFG_DEVICE) {
                vn.device_bar = cap_bar;
                vn.device_off = cap_offset;
                vn.device_present = 1;
            } else if (cap_type == VIRTIO_CFG_NOTIFY) {
                /* The notify capability names the doorbell BAR and the
                 * multiplier for queue_notify_off. Use both verbatim. */
                vn.notify_bar = cap_bar;
                vn.notify_off_base = cap_offset;
                vn.notify_multiplier = multiplier;
                vn.notify_present = 1;
            }
        }
        if (!next) break;
        /* The list is a linked chain, not sorted by offset: QEMU's first
         * capability can be MSI-X at a higher offset than the vendor area. */
        cap = next;
    }
    if (!vn.common_present || !vn.device_present || !vn.notify_present) {
        return 0;
    }

    for (uint32_t index = 0; index < 6; index++) {
        vu64 phys;
        uint32_t width;

        if (index != vn.common_bar && index != vn.device_bar &&
            index != vn.notify_bar)
            continue;
        phys = bar_base((uint32_t)slot, index, &width);
        if (!phys) {
            return 0;
        }
        vn.bar_virt[index] = virtio_arch_map_mmio(phys, VIRTIO_CFG_BAR_BYTES, index);
        if (!vn.bar_virt[index]) {
            return 0;
        }
    }
    vn.common = (volatile uint8_t *)vn.bar_virt[vn.common_bar] + vn.common_off;
    vn.device_cfg = (volatile uint8_t *)vn.bar_virt[vn.device_bar] +
                    vn.device_off;
    vn.notify = (volatile uint8_t *)vn.bar_virt[vn.notify_bar] +
                vn.notify_off_base;
    if (!vn.common || !vn.device_cfg || !vn.notify) {
        return 0;
    }

    common_write8(VC_STATUS, 0);
    common_write8(VC_STATUS, VIRTIO_STATUS_ACK);
    common_write8(VC_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

    common_write32(VC_FEATURE_SELECT, 0);
    device_features = (vu64)common_read32(VC_FEATURE);
    common_write32(VC_FEATURE_SELECT, 1);
    device_features |= (vu64)common_read32(VC_FEATURE) << 32;
    if (!(device_features & ((vu64)VIRTIO_F_VERSION_1 << 32))) {
        return 0;
    }
    driver_features = 0;
    if (device_features & (vu64)VIRTIO_NET_F_MAC) {
        driver_features |= (vu64)VIRTIO_NET_F_MAC;
        for (uint32_t i = 0; i < 6; i++) vn.mac[i] = vn.device_cfg[i];
    }
    /* No offload feature is negotiated: no MRG_RXBUF, checksum or TSO
     * offload, so an RX buffer holds the Ethernet frame at its start rather
     * than behind a virtio_net_hdr. A later driver that enables one of those
     * must skip the header before calling net_receive. */
    common_write32(VC_DRIVER_SELECT, 0);
    common_write32(VC_DRIVER_FEATURE, (uint32_t)driver_features);
    common_write32(VC_DRIVER_SELECT, 1);
    common_write32(VC_DRIVER_FEATURE, 1u);   /* feature word 1: VERSION_1 */
    common_write8(VC_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                             VIRTIO_STATUS_FEATURES_OK);
    if (!(common_read8(VC_STATUS) & VIRTIO_STATUS_FEATURES_OK)) {
        return 0;
    }

    vn.rx_ring = virtio_arch_alloc_pages(1, &vn.rx_ring_phys);
    vn.tx_ring = virtio_arch_alloc_pages(1, &vn.tx_ring_phys);
    vn.tx_data = virtio_arch_alloc_pages(1, &vn.tx_phys);
    if (!vn.rx_ring || !vn.tx_ring || !vn.tx_data) {
        return 0;
    }
    /* The frame allocator hands out pages with whatever the previous owner
     * left in them, so the used indices and the unused avail slots must be
     * cleared here. A stale used index would otherwise look like completed
     * receive entries and feed garbage to net_receive(). */
    memset(vn.rx_ring, 0, VQ_RING_BYTES);
    memset(vn.tx_ring, 0, VQ_RING_BYTES);
    for (uint32_t i = 0; i < VQ_RX_BUFFERS; i++) {
        vn.rx_data[i] = virtio_arch_alloc_pages(1, &vn.rx_phys[i]);
        if (!vn.rx_data[i]) return 0;
    }

    if (!setup_queue(0, vn.rx_ring_phys,
                     vn.rx_ring_phys + VQ_AVAIL_OFFSET,
                     vn.rx_ring_phys + VQ_USED_OFFSET, &vn.queue_size)) {
        return 0;
    }
    if (!setup_queue(1, vn.tx_ring_phys,
                     vn.tx_ring_phys + VQ_AVAIL_OFFSET,
                     vn.tx_ring_phys + VQ_USED_OFFSET, &vn.queue_size)) {
        return 0;
    }
    common_write8(VC_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                             VIRTIO_STATUS_FEATURES_OK |
                             VIRTIO_STATUS_DRIVER_OK);
    /* The device only accepts kicks once DRIVER_OK is set, so post the RX
     * buffers after that transition rather than before it. */
    init_rx_descriptors();

    /* QEMU's user-mode network hands the guest 10.0.2.15/24 with 10.0.2.2
     * as its router. The address is static until configuration lands. */
    vn.iface = net_iface_register("eth0", vn.mac, 0x0F02000Au,
                                  0x00FFFFFFu, 0x0202000Au, VQ_FRAME_BYTES,
                                  virtio_net_transmit);
    if (vn.iface < 0) {
        return 0;
    }
    vn.active = 1;
    return 1;
}

uint32_t virtio_net_poll(void) {
    volatile uint16_t *used;
    uint16_t head;
    uint32_t count = 0;

    if (!vn.active) return 0;
    /* Replay a segment the peer has not acknowledged. The TCP client and the
     * link self-test both drive the connection through this poll loop, so
     * the retransmission timer is measured in polls rather than wall time. */
    net_tcp_service();
    used = used_idx(vn.rx_ring);
    head = *used;
    while (vn.rx_seen != head && count < VQ_RX_BUFFERS) {
        uint16_t id = *used_id(vn.rx_ring, vn.rx_seen % VQ_RX_BUFFERS);
        uint32_t length = *used_len(vn.rx_ring, vn.rx_seen % VQ_RX_BUFFERS);
        uint8_t *desc;

        vn.rx_seen++;
        if (id >= VQ_RX_BUFFERS) continue;
        desc = (uint8_t *)vn.rx_ring + id * VQ_DESC_BYTES;
        if (length && length <= VQ_FRAME_BYTES) {
            (void)net_receive((int)vn.iface, vn.rx_data[id], length);
            vn.stat_rx++;
            count++;
        }
        put64_entry(desc, vn.rx_phys[id]);
        put32(desc + 8, VQ_FRAME_BYTES);
        put16(desc + 12, VQ_DESC_F_WRITE);
        *avail_slot(vn.rx_ring, vn.rx_posted % VQ_RX_BUFFERS) = id;
        vn.rx_posted++;
        *avail_idx(vn.rx_ring) = vn.rx_posted;
        kick(0);
    }
    return count;
}

int virtio_net_transmit(uint32_t iface, const uint8_t *frame, uint32_t length) {
    uint8_t *desc;
    volatile uint16_t *used;
    uint32_t spins = 0;

    (void)iface;
    if (!vn.active || !frame || !length || length > VQ_FRAME_BYTES)
        return NET_ERR;
    desc = (uint8_t *)vn.tx_ring;
    memcpy(vn.tx_data, frame, length);
    put64_entry(desc, vn.tx_phys);
    put32(desc + 8, length);
    put16(desc + 12, 0);
    put16(desc + 14, 0);
    *avail_slot(vn.tx_ring, vn.tx_posted % VQ_RX_BUFFERS) = 0;
    vn.tx_posted++;
    *avail_idx(vn.tx_ring) = vn.tx_posted;
    kick(1);

    used = used_idx(vn.tx_ring);
    while (*used == vn.tx_seen && spins++ < VQ_POLL_LIMIT) cpu_pause();
    if (*used == vn.tx_seen) {
        return NET_ERR;
    }
    vn.tx_seen = *used;
    vn.stat_tx++;
    return NET_OK;
}

void virtio_net_stats(uint32_t *tx, uint32_t *rx) {
    if (tx) *tx = vn.stat_tx;
    if (rx) *rx = vn.stat_rx;
}

/* ------------------------------------------------------------- self-test */

/* The host endpoint of the headless harness answers this request on port 8080
 * and drops the first SYN on purpose, so the TCP marker also proves the
 * retransmission timer ran. */
#define TCP_TEST_ADDRESS  0x0202000Au          /* 10.0.2.2, wire byte order */
#define TCP_TEST_PORT     8080u
static const char tcp_test_request[] = "HAKU-TCP-REQ";
static const char tcp_test_reply[] = "HAKU-TCP-REPLY";

static int tcp_link_test(void) {
    uint8_t reply[64];
    uint32_t spins;
    uint32_t state;
    int id, length;

    id = net_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
    if (id < 0) return 0;
    if (net_connect(id, TCP_TEST_ADDRESS, TCP_TEST_PORT) != NET_OK) {
        net_close(id);
        return 0;
    }
    for (spins = 0; spins < VQ_POLL_LIMIT; spins++) {
        (void)virtio_net_poll();
        state = net_socket_state(id);
        if (state == NET_ESTABLISHED) break;
        if (state == NET_CLOSED) {
            net_close(id);
            return 0;
        }
        cpu_pause();
    }
    if (net_socket_state(id) != NET_ESTABLISHED) {
        net_close(id);
        return 0;
    }
    if (net_send(id, tcp_test_request, sizeof(tcp_test_request) - 1u)
            != NET_OK) {
        net_close(id);
        return 0;
    }
    length = 0;
    for (spins = 0; spins < VQ_POLL_LIMIT; spins++) {
        (void)virtio_net_poll();
        length = net_recv(id, reply, sizeof(reply));
        if (length > 0) break;
        if (length < 0 || net_socket_state(id) == NET_CLOSED) break;
        cpu_pause();
    }
    net_close(id);
    return length == (int)(sizeof(tcp_test_reply) - 1u) &&
           memcmp(reply, tcp_test_reply, (size_t)length) == 0;
}

int virtio_net_self_test(void) {
    uint32_t spins;
    uint8_t frame[14u + 20u + 8u + 8u];
    uint32_t length;

    if (!vn.active) return 0;
    /* The loopback test earlier in boot sets this flag; a real NIC reply must
     * be observed independently. */
    net_clear_echo_reply();
    net_arp_request((int)vn.iface, 0x0202000Au);
    for (spins = 0; spins < VQ_POLL_LIMIT; spins++) {
        (void)virtio_net_poll();
        if (net_arp_resolved((int)vn.iface, 0x0202000Au, 0)) break;
        cpu_pause();
    }
    if (!net_arp_resolved((int)vn.iface, 0x0202000Au, 0)) return -1;

    length = net_build_icmp_echo((int)vn.iface, 0x0202000Au, frame);
    if (!length ||
        virtio_net_transmit(vn.iface, frame, length) != NET_OK)
        return -1;
    for (spins = 0; spins < VQ_POLL_LIMIT; spins++) {
        (void)virtio_net_poll();
        if (net_echo_reply_seen()) break;
        cpu_pause();
    }
    if (!net_echo_reply_seen()) return -1;
    return tcp_link_test() ? 1 : -1;
}
