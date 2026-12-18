/* Haku VGA text display backend.
 *
 * A plain 80x25 text screen: no overlay, no reserved rows. Used from task and
 * interrupt context, so cursor state is protected with an IRQ-save lock.
 */
#include "vga_text.h"
#include "sync.h"

static volatile uint16_t *const VGA = (uint16_t *)0xB8000;
static uint8_t vga_row = 0;
static uint8_t vga_col = 0;
static uint8_t vga_color = 0x0F; /* bright white on black */
static spinlock_t vga_lock = SPINLOCK_INIT;

static void vga_scroll(void) {
    memmove((void *)VGA, (void *)(VGA + VGA_COLS),
            (VGA_ROWS - 1) * VGA_COLS * sizeof(uint16_t));
    uint16_t blank = (uint16_t)((vga_color << 8) | ' ');
    for (int x = 0; x < VGA_COLS; x++)
        VGA[(VGA_ROWS - 1) * VGA_COLS + x] = blank;
    vga_row = VGA_ROWS - 1;
}

static void vga_clear(uint8_t color) {
    uint16_t blank = (uint16_t)((color << 8) | ' ');
    irqflags_t flags = spin_lock_irqsave(&vga_lock);
    for (int i = 0; i < VGA_COLS * VGA_ROWS; i++)
        VGA[i] = blank;
    vga_row = 0;
    vga_col = 0;
    vga_color = color;
    spin_unlock_irqrestore(&vga_lock, flags);
}

static void vga_putc(char c) {
    irqflags_t flags = spin_lock_irqsave(&vga_lock);
    if (c == '\n') {
        vga_col = 0;
        if (++vga_row >= VGA_ROWS) vga_scroll();
        spin_unlock_irqrestore(&vga_lock, flags);
        return;
    }
    if (c == '\r') {
        vga_col = 0;
        spin_unlock_irqrestore(&vga_lock, flags);
        return;
    }
    if (c == '\b') {
        /* Move left only; the line editor overwrites with a space. */
        if (vga_col > 0) vga_col--;
        spin_unlock_irqrestore(&vga_lock, flags);
        return;
    }
    VGA[vga_row * VGA_COLS + vga_col] =
        (uint16_t)((vga_color << 8) | (uint8_t)c);
    if (++vga_col >= VGA_COLS) {
        vga_col = 0;
        if (++vga_row >= VGA_ROWS) vga_scroll();
    }
    spin_unlock_irqrestore(&vga_lock, flags);
}

/* ANSI palette order (black, red, green, yellow, blue, magenta, cyan,
 * white) differs from the VGA attribute order (black, blue, green, cyan,
 * red, magenta, brown, light grey): the red and blue bits swap places. The
 * background bright bit is dropped, because in text mode it is the blink
 * bit, not brightness. */
static uint8_t ansi_to_vga(uint8_t index) {
    return (uint8_t)(((index & 1u) << 2) | (index & 2u) |
                     ((index & 4u) >> 2) | (index & 8u));
}

static void vga_set_colors(uint8_t fg, uint8_t bg) {
    irqflags_t flags = spin_lock_irqsave(&vga_lock);
    vga_color = (uint8_t)(ansi_to_vga(fg & 15u) |
                          (ansi_to_vga(bg & 7u) << 4));
    spin_unlock_irqrestore(&vga_lock, flags);
}

/* 1-based text cursor, used to answer a terminal cursor-position report. */
static void vga_cursor(uint32_t *row, uint32_t *col) {
    irqflags_t flags = spin_lock_irqsave(&vga_lock);
    *row = (uint32_t)vga_row + 1u;
    *col = (uint32_t)vga_col + 1u;
    spin_unlock_irqrestore(&vga_lock, flags);
}

static void vga_cursor_up(uint32_t rows) {
    irqflags_t flags = spin_lock_irqsave(&vga_lock);
    if (rows > vga_row) rows = vga_row;
    vga_row = (uint8_t)(vga_row - (uint8_t)rows);
    spin_unlock_irqrestore(&vga_lock, flags);
}

static void vga_cursor_col(uint32_t col) {
    irqflags_t flags = spin_lock_irqsave(&vga_lock);
    if (col >= VGA_COLS) col = VGA_COLS - 1u;
    vga_col = (uint8_t)col;
    spin_unlock_irqrestore(&vga_lock, flags);
}

const display_ops_t vga_text_display = {
    "vga-text",
    vga_clear,
    vga_putc,
    vga_cursor,
    vga_cursor_up,
    vga_cursor_col,
    vga_set_colors,
};
