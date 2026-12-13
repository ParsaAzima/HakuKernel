/* x86-64 hooks for the shared virtio-net driver.
 *
 * The device's PCI BAR is mapped into a dedicated upper-half window with the
 * same uncached (PCD+PWT) attributes the local APIC and framebuffer use.
 * Queue pages come from the frame allocator and are reached through the
 * physmap, so the descriptor addresses written to the device are physical.
 */
#include "haku64.h"
#include "virtio_net.h"

#define VIRTIO64_VIRT     0xFFFFD00000000000ull
/* Six 4-page BAR windows occupy 0x0..0x18000; DMA pages start well past
 * them so the uncached remaps cannot replace an MMIO page-table entry. */
#define VIRTIO64_DMA_VIRT 0xFFFFD00000020000ull

void cpu_pause(void) {
    cpu_pause64();
}

void virtio_arch_pci_address(uint32_t address) {
    outl64(0xCF8u, address);
}


void *virtio_arch_map_mmio(vu64 phys, uint32_t bytes, uint32_t slot) {
    vu64 offset = phys & (K64_PAGE_SIZE - 1ull);
    vu64 base = phys & ~((vu64)K64_PAGE_SIZE - 1ull);
    vu64 window;
    vu64 done;

    /* QEMU's modern BAR holds common/ISR/device/notify at 4 KiB strides, so
     * a four-page window is needed to reach the notification register. */
    if (!bytes || bytes > 4u * K64_PAGE_SIZE || slot >= 6u) return 0;
    window = VIRTIO64_VIRT + (vu64)slot * 0x4000u;
    for (done = 0; done < bytes; done += K64_PAGE_SIZE)
        if (!paging64_map_device_page(window + done, base + done))
            return 0;
    return (void *)(window + offset);
}

static uint32_t dma_slot;

void *virtio_arch_alloc_pages(uint32_t pages, vu64 *phys_out) {
    vu64 first = 0;
    vu64 prior[8];
    uint32_t count = pages ? pages : 1;
    uint32_t attempt, i;
    vu64 window;

    if (count > 8 || dma_slot + count > 16) return 0;
    for (attempt = 0; attempt < 64; attempt++) {
        first = frame64_alloc();
        if (!first) return 0;
        prior[0] = first;
        for (i = 1; i < count; i++) {
            prior[i] = frame64_alloc();
            if (!prior[i] || prior[i] != prior[i - 1] + K64_PAGE_SIZE) {
                for (uint32_t j = 0; j <= i; j++)
                    if (prior[j]) frame64_free(prior[j]);
                first = 0;
                break;
            }
        }
        if (first) break;
    }
    if (!first) return 0;
    /* Descriptors, rings and packet buffers are shared with the device, so
     * they must be uncached: the physmap's write-back pages could otherwise
     * hide both our avail-ring writes and the device's used-ring writes. */
    window = VIRTIO64_DMA_VIRT + (vu64)dma_slot * K64_PAGE_SIZE;
    for (i = 0; i < count; i++)
        if (!paging64_map_device_page(window + i * K64_PAGE_SIZE,
                                      first + i * K64_PAGE_SIZE))
            return 0;
    dma_slot += count;
    *phys_out = first;
    return (void *)window;
}
