/* i386 hooks for the shared virtio-net driver.
 *
 * The device BARs are mapped into the dedicated uncached MMIO window
 * (`PAGING_MMIO_WINDOW`), four pages per BAR so the common, device and notify
 * regions are all reachable. Queue pages come from the contiguous frame
 * allocator and are also reached through uncached MMIO slots: the device
 * reads and writes them directly, so a write-back alias could hide either
 * side's ring index.
 */
#include "paging.h"
#include "frame.h"
#include "virtio_net.h"

#define VIRTIO_BAR_SLOTS     6u   /* one four-page window per PCI BAR */
#define VIRTIO_DMA_SLOT_BASE 24u  /* 6 BARs * 4 pages */

void virtio_arch_pci_address(uint32_t address) {
    outl(0xCF8u, address);
}

void *virtio_arch_map_mmio(vu64 phys, uint32_t bytes, uint32_t slot) {
    uint32_t base, offset, page;

    /* QEMU's modern BAR holds common/ISR/device/notify at 4 KiB strides, so
     * every named region gets a four-page window. */
    if (!bytes || bytes > 4u * 0x1000u || (phys >> 32) ||
        slot >= VIRTIO_BAR_SLOTS)
        return 0;
    base = (uint32_t)phys & 0xFFFFF000u;
    offset = (uint32_t)phys & 0xFFFu;
    for (page = 0; page < 4u; page++)
        if (!paging_mmio_map(base + page * 0x1000u, slot * 4u + page))
            return 0;
    return (void *)(PAGING_MMIO_WINDOW + (slot * 4u) * 0x1000u + offset);
}

static uint32_t dma_slot;

void *virtio_arch_alloc_pages(uint32_t pages, vu64 *phys_out) {
    uint32_t count = pages ? pages : 1;
    void *phys = frame_alloc_pages(count);

    /* Slots 0..23 are the six BAR windows; the rest are DMA pages. */
    if (!phys || count > PAGING_MMIO_SLOTS - VIRTIO_DMA_SLOT_BASE ||
        dma_slot + count > PAGING_MMIO_SLOTS - VIRTIO_DMA_SLOT_BASE) return 0;
    for (uint32_t i = 0; i < count; i++)
        if (!paging_mmio_map((uint32_t)phys + i * 0x1000u,
                             VIRTIO_DMA_SLOT_BASE + dma_slot + i))
            return 0;
    dma_slot += count;
    *phys_out = (vu64)(uint32_t)phys;
    return (void *)(PAGING_MMIO_WINDOW +
                    (VIRTIO_DMA_SLOT_BASE + dma_slot - count) * 0x1000u);
}
