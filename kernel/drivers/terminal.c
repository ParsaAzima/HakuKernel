/* Haku terminal implementation. */
#include "terminal.h"
#include "display.h"
#include "scheduler.h"
#include "serial.h"
#include "sync.h"

/* Single-producer (IRQ1) / single-consumer (task) byte ring. */
static volatile uint8_t input_buf[TERMINAL_BUF_SIZE];
static volatile uint32_t input_head = 0;
static volatile uint32_t input_tail = 0;

/* Tasks park here while the ring is empty. The keyboard IRQ wakes them. */
static wait_queue_t input_waiters = WAIT_QUEUE_INIT;

/* --- output ----------------------------------------------------------- */

/* One chunk of console output. The UART runs at 38400 baud, so the lock
 * is held for about 70 ms at most; the timer IRQ waits that long. */
#define TERMINAL_WRITE_CHUNK 256u

/* --- control codes ----------------------------------------------------- */
/* The console is a plain text screen, so an escape sequence is a control
 * code and never glyphs. A CSI sequence (ESC '[' params final) is consumed
 * here. The one sequence that expects an answer is the cursor-position
 * report busybox's line editor sends before every prompt (ESC[6n): the
 * reply is queued on the input ring as if the terminal had typed it, which
 * keeps the prompt clean and gives the editor its cursor position. */
static uint8_t escape_state; /* 0 text, 1 ESC, 2 ESC[, 3 ESC[6, 4 params */

/* SGR colour state ('m'). Palette indices 0..15 in ANSI order; bold
 * brightens the foreground, reverse swaps the two. The state is applied to
 * the display backend as the sequence is consumed, so text after the
 * sequence is already coloured. Extended forms (38;5;n, 38;2;r;g;b) are not
 * recognised: their parameters fall through the branches below unused,
 * which degrades a 256-colour sequence to a no-op rather than garbage. */
static uint8_t sgr_fg = 7u;
static uint8_t sgr_bg = 0u;
static int sgr_bold;
static int sgr_reverse;
static uint32_t csi_param;
static int csi_seen; /* a digit has been read for the current parameter */
static int csi_any;  /* any parameter has been read in this sequence */

static void sgr_apply(void) {
    uint8_t fg = sgr_fg;
    uint8_t bg = sgr_bg;

    if (sgr_bold && fg < 8u) fg = (uint8_t)(fg + 8u);
    if (sgr_reverse) {
        uint8_t swap = fg;
        fg = bg;
        bg = swap;
    }
    display_set_colors(fg, bg);
}

static void sgr_parameter(uint32_t p) {
    if (p == 0u) {
        sgr_fg = 7u;
        sgr_bg = 0u;
        sgr_bold = 0;
        sgr_reverse = 0;
    } else if (p == 1u) {
        sgr_bold = 1;
    } else if (p == 7u) {
        sgr_reverse = 1;
    } else if (p == 22u) {
        sgr_bold = 0;
    } else if (p == 27u) {
        sgr_reverse = 0;
    } else if (p >= 30u && p <= 37u) {
        sgr_fg = (uint8_t)(p - 30u);
    } else if (p == 39u) {
        sgr_fg = 7u;
    } else if (p >= 40u && p <= 47u) {
        sgr_bg = (uint8_t)(p - 40u);
    } else if (p == 49u) {
        sgr_bg = 0u;
    } else if (p >= 90u && p <= 97u) {
        sgr_fg = (uint8_t)(p - 90u + 8u);
    } else if (p >= 100u && p <= 107u) {
        sgr_bg = (uint8_t)(p - 100u + 8u);
    }
    sgr_apply();
}

/* One ';'-separated parameter is complete. An empty field (`ESC[;m`,
 * `ESC[1;;31m`) is a 0, exactly as ECMA-48 reads it. */
static void sgr_parameter_done(void) {
    sgr_parameter(csi_seen ? csi_param : 0u);
    csi_param = 0;
    csi_seen = 0;
    csi_any = 1;
}

static void csi_reset(void) {
    csi_param = 0;
    csi_seen = 0;
    csi_any = 0;
}

static void emit_raw(char c) {
    display_putc(c);
    if (c == '\n') serial_putc_locked('\r'); /* serial is CRLF */
    serial_putc_locked(c);
}

static void queue_cursor_report(void) {
    uint32_t row = 1;
    uint32_t col = 1;
    char reply[24];
    char digits[10];
    int len = 0;
    int n;

    display_cursor(&row, &col);
    if (row > 9999u) row = 9999u;
    if (col > 9999u) col = 9999u;
    reply[len++] = '\x1b';
    reply[len++] = '[';
    n = 0;
    do {
        digits[n++] = (char)('0' + (row % 10u));
        row /= 10u;
    } while (row);
    while (n > 0) reply[len++] = digits[--n];
    reply[len++] = ';';
    n = 0;
    do {
        digits[n++] = (char)('0' + (col % 10u));
        col /= 10u;
    } while (col);
    while (n > 0) reply[len++] = digits[--n];
    reply[len++] = 'R';
    for (n = 0; n < len; n++) terminal_input_push(reply[n]);
}

/* A CSI sequence ends at a byte in 0x40..0x7E. */
static int is_csi_final(char c) {
    return (uint8_t)c >= 0x40u && (uint8_t)c <= 0x7Eu;
}

static void emit_console_byte(char c) {
    switch (escape_state) {
    case 0:
        if (c == '\x1b') {
            escape_state = 1;
            return;
        }
        emit_raw(c);
        return;
    case 1:
        if (c == '[') {
            escape_state = 2;
            csi_reset();
            return;
        }
        escape_state = 0;
        emit_raw('\x1b');
        emit_console_byte(c); /* not a CSI: keep the text */
        return;
    case 2:
        if (c == '6') {
            escape_state = 3;
            return;
        }
        if (c >= '0' && c <= '9') {
            csi_param = (uint32_t)(c - '0');
            csi_seen = 1;
            csi_any = 1;
            escape_state = 4;
            return;
        }
        if (c == ';') {
            csi_any = 1;
            escape_state = 4;
            return;
        }
        if (c == 'm') { /* ESC[m is a bare reset */
            sgr_parameter(0);
            escape_state = 0;
            return;
        }
        escape_state = is_csi_final(c) ? 0u : 4u;
        return;
    case 3:
        if (c == 'n') {
            escape_state = 0;
            queue_cursor_report();
            return;
        }
        /* Not the report: the '6' was the first digit of a parameter
         * (ESC[6... is never an SGR, but keep consuming it as one). */
        csi_param = 6u;
        csi_seen = 1;
        csi_any = 1;
        escape_state = 4;
        emit_console_byte(c);
        return;
    default:
        if (c >= '0' && c <= '9') {
            if (csi_param < 100000u)
                csi_param = csi_param * 10u + (uint32_t)(c - '0');
            csi_seen = 1;
            return;
        }
        if (c == ';') {
            sgr_parameter_done();
            return;
        }
        if (is_csi_final(c)) {
            if (c == 'm') {
                if (csi_any || csi_seen)
                    sgr_parameter_done();
                else
                    sgr_parameter(0);
            }
            csi_reset();
            escape_state = 0;
        }
        return;
    }
}

/* Write a group of bytes to the display and the serial under one hold of
 * the serial lock, so a kernel log line and a user write cannot land
 * inside each other: the test markers in the serial log stay contiguous
 * and the headless check sees them whole. */
static void terminal_emit(const char *data, uint32_t count) {
    irqflags_t flags = serial_output_begin();
    for (uint32_t i = 0; i < count; i++) {
        emit_console_byte(data[i]);
    }
    serial_output_end(flags);
}

void terminal_putc(char c) {
    terminal_emit(&c, 1);
}

void terminal_write(const char *s) {
    uint32_t count = 0;
    while (s[count]) count++;
    terminal_emit(s, count);
}

/* COM1 only, still under the serial lock so the line stays whole. The
 * heartbeat keeps using it after userland takes over the display. */
void terminal_write_serial(const char *s) {
    irqflags_t flags = serial_output_begin();
    for (; *s; s++) {
        if (*s == '\n') serial_putc_locked('\r');
        serial_putc_locked(*s);
    }
    serial_output_end(flags);
}

/* --- self-test --------------------------------------------------------- */

/* "ESC [ <row> ; <col> R" with at least one digit on both sides. */
static int cursor_report_ok(const char *reply, uint32_t len) {
    uint32_t i;
    int digits = 0;
    int separator = 0;

    if (len < 5u || reply[0] != '\x1b' || reply[1] != '[' ||
        reply[len - 1u] != 'R')
        return 0;
    for (i = 2u; i + 1u < len; i++) {
        char c = reply[i];
        if (c >= '0' && c <= '9') {
            digits = 1;
            continue;
        }
        if (c == ';' && digits && !separator) {
            separator = 1;
            digits = 0;
            continue;
        }
        return 0;
    }
    return digits && separator;
}

int terminal_self_test(void) {
    char reply[16];
    uint32_t used = 0;
    int c;

    while (terminal_input_poll() >= 0) {
        /* Start from an empty ring: this runs before the keyboard IRQ. */
    }
    terminal_write("\x1b[6n");
    while (used < sizeof(reply) - 1u && (c = terminal_input_poll()) >= 0)
        reply[used++] = (char)c;
    reply[used] = '\0';
    return cursor_report_ok(reply, used);
}

/* Colour self-test: drive real SGR sequences through the parser and check
 * the palette state each one leaves behind, then paint one swatch row (the
 * eight background colours) so a human at the console can see the palette.
 * Always leaves the console reset (fg 7 on bg 0). */
int terminal_ansi_self_test(void) {
    char swatch[] = "\x1b[40m    ";
    int ok = 1;
    int i;

    terminal_write("\x1b[1;32m"); /* bold green foreground */
    if (sgr_fg != 2u || !sgr_bold || sgr_bg != 0u) ok = 0;
    terminal_write("\x1b[44m"); /* blue background */
    if (sgr_bg != 4u) ok = 0;
    terminal_write("\x1b[39m"); /* default foreground, bold still on */
    if (sgr_fg != 7u) ok = 0;
    terminal_write("\x1b[0m"); /* full reset */
    if (sgr_fg != 7u || sgr_bg != 0u || sgr_bold || sgr_reverse) ok = 0;

    for (i = 0; i < 8; i++) {
        swatch[3] = (char)('0' + i);
        terminal_write(swatch);
    }
    terminal_write("\x1b[0m\n");
    return ok;
}

int32_t terminal_write_bytes(const void *buffer, uint32_t count,
                             uint32_t *out_count) {
    const uint8_t *bytes = (const uint8_t *)buffer;
    uint32_t offset = 0;
    /* The output is written in chunks so the interrupt-off window stays
     * short; a chunk never splits a marker line on its own. */
    while (offset < count) {
        uint32_t chunk = count - offset;
        if (chunk > TERMINAL_WRITE_CHUNK) chunk = TERMINAL_WRITE_CHUNK;
        terminal_emit((const char *)bytes + offset, chunk);
        offset += chunk;
    }
    *out_count = count;
    return 1;
}

/* --- input ------------------------------------------------------------ */

void terminal_input_push(char c) {
    uint32_t next = (input_head + 1u) & (TERMINAL_BUF_SIZE - 1u);

    if (next == input_tail) return; /* full, drop */
    input_buf[input_head] = (uint8_t)c;
    input_head = next;
    wait_queue_wake_all(&input_waiters);
}

int terminal_input_poll(void) {
    if (input_head == input_tail) return -1;
    uint8_t ch = input_buf[input_tail];
    input_tail = (input_tail + 1u) & (TERMINAL_BUF_SIZE - 1u);
    return (int)ch;
}

int terminal_input_available(void) {
    irqflags_t flags = irq_lock();
    int available = input_head != input_tail;
    irq_unlock(flags);
    return available;
}

char terminal_getchar(void) {
    for (;;) {
        irqflags_t flags = irq_lock();
        int c = terminal_input_poll();
        if (c >= 0) {
            wait_queue_cancel(&input_waiters);
            irq_unlock(flags);
            return (char)c;
        }
        /* No byte queued: leave the run queue instead of spinning. IRQs
         * are still masked here, so no key can arrive between the empty
         * poll and the sleep; sti's interrupt shadow then makes the
         * sti/hlt pair atomic, so either IRQ1 wakes us immediately or the
         * timer parks the task and runs another one. */
        wait_queue_sleep(&input_waiters);
        __asm {
            sti
            hlt
        }
    }
}

int32_t terminal_read(void *buffer, uint32_t count, uint32_t *out_count) {
    uint8_t *bytes = (uint8_t *)buffer;
    uint32_t copied = 0;
    while (copied < count) {
        char ch = terminal_getchar();
        bytes[copied++] = (uint8_t)ch;
        if (ch == '\n') break;
    }
    *out_count = copied;
    return 1;
}

/* --- init ------------------------------------------------------------- */

void terminal_init(void) {
    serial_init();
    display_init();
}
