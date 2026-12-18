/* Haku x86-64 console: one byte to the screen and one to COM1.
 *
 * Before this runs, k64_putc only writes the serial port: the display is
 * still whatever firmware left behind, and the boot path must not scribble on
 * it until it knows which backend is usable. console64_init() selects one --
 * the VBE framebuffer when stage 2 handed one over, the VGA text buffer
 * otherwise -- and from then on every printed byte is teed.
 *
 * The headless check reads COM1, so the tee must never drop the serial side:
 * that is the invariant this file exists to keep in one place.
 */
#include "haku64.h"
#include "display.h"
#include "fbcon.h"
#include "vga_text.h"

static int console_up;
/* The screen belongs to userland from console64_handover() onward. Kernel
 * markers then go to COM1 only, which keeps a log line from drawing over a
 * running program; the headless check reads COM1, so nothing is lost. The
 * latch is one-way by design and console64_reclaim() is the fatal-path
 * exception (k64_fail), because a stopped kernel has to say why on screen. */
static int screen_owned;

/* --- ANSI escape filter for program output -------------------------------
 * The serial side of console64_user_putc stays byte-exact (the headless log
 * keeps the escape codes programs emit); the display side runs this parser,
 * which consumes escape sequences instead of painting them as glyphs and
 * applies SGR colour sequences ('m') to the backend. It mirrors the i386
 * parser in terminal.c, including the palette state: indices 0..15 in ANSI
 * order, bold brightens the foreground, reverse swaps fg/bg, and reset
 * (0, or a bare ESC[m) returns to fg 7 on bg 0. Extended 256/RGB forms are
 * not recognised; their parameters fall through unused. Other CSI finals
 * (cursor movement etc.) are consumed but not yet acted on. */
enum { ESC_TEXT = 0, ESC_GOT = 1, ESC_CSI = 2, ESC_OSC = 3, ESC_OSC_GOT = 4,
       ESC_ONE = 5 };

static u8 esc_state;
static u8 sgr_fg = 7u;
static u8 sgr_bg = 0u;
static int sgr_bold;
static int sgr_reverse;
static u32 csi_param;
static int csi_seen;
static int csi_any;

static void sgr_apply(void) {
    u8 fg = sgr_fg;
    u8 bg = sgr_bg;

    if (sgr_bold && fg < 8u) fg = (u8)(fg + 8u);
    if (sgr_reverse) {
        u8 swap = fg;
        fg = bg;
        bg = swap;
    }
    display_set_colors(fg, bg);
}

static void sgr_parameter(u32 p) {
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
        sgr_fg = (u8)(p - 30u);
    } else if (p == 39u) {
        sgr_fg = 7u;
    } else if (p >= 40u && p <= 47u) {
        sgr_bg = (u8)(p - 40u);
    } else if (p == 49u) {
        sgr_bg = 0u;
    } else if (p >= 90u && p <= 97u) {
        sgr_fg = (u8)(p - 90u + 8u);
    } else if (p >= 100u && p <= 107u) {
        sgr_bg = (u8)(p - 100u + 8u);
    }
    sgr_apply();
}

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

/* Feed one program byte to the display side only. Text reaches the backend;
 * escape sequences are consumed here. */
static void console_feed(char c) {
    u8 byte = (u8)c;

    switch (esc_state) {
    case ESC_TEXT:
        if (byte == 0x1bu) {
            esc_state = ESC_GOT;
            return;
        }
        display_putc(c);
        return;
    case ESC_GOT:
        if (byte == '[') {
            esc_state = ESC_CSI;
            csi_reset();
        } else if (byte == ']') {
            esc_state = ESC_OSC;
        } else if (byte == '(' || byte == ')' || byte == '#' ||
                   byte == '%') {
            esc_state = ESC_ONE; /* charset/designator: one more byte */
        } else if (byte == 0x1bu) {
            esc_state = ESC_GOT;
        } else {
            esc_state = ESC_TEXT; /* a two-byte escape: consumed */
        }
        return;
    case ESC_ONE:
        esc_state = ESC_TEXT;
        return;
    case ESC_OSC:
        if (byte == 0x07u) esc_state = ESC_TEXT;
        else if (byte == 0x1bu) esc_state = ESC_OSC_GOT;
        return;
    case ESC_OSC_GOT:
        esc_state = ESC_TEXT;
        return;
    default: /* ESC_CSI */
        if (byte >= '0' && byte <= '9') {
            if (csi_param < 100000u)
                csi_param = csi_param * 10u + (u32)(byte - '0');
            csi_seen = 1;
            csi_any = 1;
        } else if (byte == ';') {
            sgr_parameter_done();
        } else if (byte >= 0x40u && byte <= 0x7eu) {
            if (byte == 'm') {
                if (csi_any || csi_seen)
                    sgr_parameter_done();
                else
                    sgr_parameter(0); /* ESC[m */
            }
            csi_reset();
            esc_state = ESC_TEXT;
        }
        /* Parameter bytes like '?', ':', '<' and intermediate bytes are
         * simply consumed. */
        return;
    }
}

/* Boot check for the escape filter: drive real SGR sequences through the
 * user-output path and verify the palette state, then paint two swatch rows
 * (the eight normal and eight bright background colours) so the headless
 * screendump can prove the palette reached the pixels. Leaves the console
 * reset. Runs late in the boot tests so the swatches are still on screen
 * when the screendump is taken. Returns 1 on success. */
int console64_ansi_self_test(void) {
    char seq[16];
    int ok = 1;
    int i;

    /* Feed through the real user path: serial gets the bytes, the parser
     * gets the colours. */
    const char *first = "\x1b[1;32m\x1b[44m";
    for (const char *p = first; *p; p++) console64_user_putc(*p);
    if (sgr_fg != 2u || !sgr_bold || sgr_bg != 4u) ok = 0;
    const char *second = "\x1b[39m";
    for (const char *p = second; *p; p++) console64_user_putc(*p);
    if (sgr_fg != 7u) ok = 0;
    const char *third = "\x1b[0m";
    for (const char *p = third; *p; p++) console64_user_putc(*p);
    if (sgr_fg != 7u || sgr_bg != 0u || sgr_bold || sgr_reverse) ok = 0;

    for (i = 0; i < 16; i++) {
        /* ESC[40m..ESC[47m, then ESC[100m..ESC[107m, each followed by four
         * spaces: an 8x16 block of background colour per palette entry. */
        int at = 0;

        seq[at++] = '\x1b';
        seq[at++] = '[';
        if (i < 8) {
            seq[at++] = '4';
        } else {
            seq[at++] = '1';
            seq[at++] = '0';
        }
        seq[at++] = (char)('0' + (i & 7));
        seq[at++] = 'm';
        seq[at++] = ' ';
        seq[at++] = ' ';
        seq[at++] = ' ';
        seq[at++] = ' ';
        seq[at] = '\0';
        for (int k = 0; seq[k]; k++) console64_user_putc(seq[k]);
        if (i == 7) console64_user_putc('\n');
    }
    const char *reset = "\x1b[0m\n";
    for (const char *p = reset; *p; p++) console64_user_putc(*p);
    return ok;
}

/* Print the selected backend and its geometry, the way the 32-bit port does,
 * so the serial log names what the screen is showing. */
static void report_backend(int framebuffer) {
    if (framebuffer) {
        k64_puts("HAKU64-FB-OK: vbe linear framebuffer ");
        k64_dec(fbcon_width());
        k64_puts("x");
        k64_dec(fbcon_height());
        k64_puts(" grid=");
        k64_dec(fbcon_columns());
        k64_puts("x");
        k64_dec(fbcon_rows());
        k64_puts(" font=");
        k64_puts(fbcon_font_name());
        k64_puts("\r\n");
    } else {
        k64_puts("HAKU64-FB-SKIP: no usable linear framebuffer,"
                 " VGA text retained\r\n");
    }
    k64_puts("HAKU64-TERMINAL-OK: console=");
    k64_puts(display_name());
    k64_puts(" ");
    k64_dec(console64_columns());
    k64_puts("x");
    k64_dec(console64_rows());
    k64_puts(" serial=com1\r\n");
}

void console64_init(void) {
    int framebuffer;

    if (console_up) return;
    display_init();
    framebuffer = fb64_init();
    if (framebuffer) display_use(&fbcon_display);
    console_up = 1;
    report_backend(framebuffer);
}

/* The one output path. Serial first, because a fault in the display path must
 * not cost the headless check its log: every marker the build asserts is on
 * COM1 before the screen sees the byte. */
void k64_putc(char c) {
    serial_putc64(c);
    if (console_up && !screen_owned) display_putc(c);
}

/* Program output: the latch does not apply, because the bytes a user program
 * writes are the reason the screen is owned. Serial stays byte-exact; the
 * display side goes through the escape filter above, so SGR sequences
 * colour the screen instead of printing as glyphs. */
void console64_user_putc(char c) {
    serial_putc64(c);
    if (console_up) console_feed(c);
}

/* Cursor state for the line editor. Like user output, these ignore the
 * screen-ownership latch: they belong to the program's own edit row. */
void console64_user_cursor(u32 *row, u32 *col) {
    if (console_up && display_cursor(row, col)) return;
    *row = 1;
    *col = 1;
}

void console64_user_cursor_up(u32 rows) {
    if (console_up) display_cursor_up(rows);
}

void console64_user_cursor_col(u32 col) {
    if (console_up) display_cursor_col(col);
}

/* Called as soon as the first user task exists, matching the 32-bit port's
 * klog_mirror_display(0) handover. */
void console64_handover(void) {
    screen_owned = 1;
}

void console64_reclaim(void) {
    screen_owned = 0;
}

void k64_puts(const char *text) {
    if (!text) return;
    if (!console_up) {
        /* Boot path: the display has no backend yet, so take the assembly
         * loop rather than one call per character. */
        serial_write64(text);
        return;
    }
    while (*text) k64_putc(*text++);
}

int console64_ready(void) {
    return console_up;
}

u32 console64_columns(void) {
    return fbcon_active() ? fbcon_columns() : (u32)VGA_COLS;
}

u32 console64_rows(void) {
    return fbcon_active() ? fbcon_rows() : (u32)VGA_ROWS;
}

const char *console64_name(void) {
    return display_name();
}
