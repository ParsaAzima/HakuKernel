/* Haku display backends: the shared text-output API.
 *
 * A backend owns one screen. The VGA text buffer is always available and is
 * selected first; the framebuffer driver registers itself as the active
 * backend once it has mapped a mode. The terminal talks only to this
 * interface, so adding another display does not touch input or syscalls.
 */
#ifndef HAKU_DISPLAY_H
#define HAKU_DISPLAY_H

#include "cpu.h"

typedef struct display_ops {
    const char *name;
    void (*clear)(uint8_t color);
    void (*putc)(char c);
    /* 1-based text cursor position, for the terminal's cursor report. */
    void (*cursor)(uint32_t *row, uint32_t *col);
    /* Relative cursor movement for a line editor that redraws a line which
     * wrapped over several rows. Both are no-ops on a backend that does not
     * track a cursor. */
    void (*cursor_up)(uint32_t rows);
    void (*cursor_col)(uint32_t col); /* 0-based column in the current row */
    /* Set the colours new characters are drawn with, as indices 0..15 into
     * the standard 16-colour palette (ANSI order: 0 black, 1 red, 2 green,
     * 3 yellow, 4 blue, 5 magenta, 6 cyan, 7 white, 8..15 the bright forms).
     * NULL on a backend with no colour control. Already-drawn cells keep
     * their colours, like every real terminal. */
    void (*set_colors)(uint8_t fg, uint8_t bg);
} display_ops_t;

/* Select the VGA text backend and clear the screen. */
void display_init(void);
/* Make a backend current (called after its probe succeeded). */
void display_use(const display_ops_t *ops);
const display_ops_t *display_active(void);
const char *display_name(void);

void display_putc(char c);
void display_clear(uint8_t color);
/* Text cursor as a 1-based (row, column) pair. Returns 0 when the active
 * backend does not track one. */
int display_cursor(uint32_t *row, uint32_t *col);
/* Relative cursor moves for a line editor redrawing wrapped text. */
void display_cursor_up(uint32_t rows);
void display_cursor_col(uint32_t col);
/* Colours for new output, as palette indices 0..15. A no-op when the active
 * backend has no colour control. */
void display_set_colors(uint8_t fg, uint8_t bg);

#endif
