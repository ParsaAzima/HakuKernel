# Terminal, display, and input

[Back to documentation index](README.md)

The console backends, keyboard input, the kernel log display latch, and
panic and crash reporting.

`kernel/drivers/terminal.c` is the text-I/O layer (32-bit port). Output paths
(`klog`, the exception handlers, and the console device) call `terminal_putc` /
`terminal_write`, which render to the active display backend and mirror every
byte to COM1 with CRLF line endings. A group of bytes is written under one
hold of the serial port's IRQ-save lock, and the klog assembles a whole log
line before handing it over, so a kernel log line and a user write never land
inside each other: the markers the headless check looks for stay contiguous
in `build/serial.log`. The console device writes in 256-byte chunks so the
interrupt-off window stays short (the UART runs at 38400 baud, so a chunk
takes about 70 ms). Input is a 128-byte single-producer /
single-consumer ring owned by the terminal: `kbd.c` translates set-1 scancodes
and calls `terminal_input_push`, while `terminal_getchar`/`terminal_read` park
on the terminal's wait queue until IRQ1 wakes them. Neither the keyboard
driver nor the syscall layer knows about the other.

Display backends implement the shared `display_ops_t` table in
`kernel/drivers/display.h` (`name`, `clear`, `putc`, `cursor`). The
VGA text backend is selected at boot and stays the fallback; when the
bootloader hands over a usable VBE mode, the arch glue
(`kernel/drivers/framebuffer.c` on 32 bits, `kernel/arch/x86_64/kernel/fb64.c`
on 64) maps the aperture and calls `fbcon_init`, and the boot path switches the
active backend with `display_use(&fbcon_display)`. Both arches read the mode
from the same record (`kernel/drivers/fbhandover.h`, written by stage 2 at
physical `0x6FC0`) and run the same renderer, so the two screens are the same
pixels. Backend state is protected with IRQ-save spinlocks because output can
come from task and interrupt context.

`kernel/drivers/fbcon.c` owns the framebuffer console: a 256x72 shadow of the
character grid (so the cursor underline can be erased by repainting the cell
underneath it), glyph blitting through the font descriptor, and scrolling.
Before pixels are moved up, the departing row is copied into a 128-row ring;
`fbcon_scroll_view(±n)` repaints the whole grid from that ring plus the live
shadow, with offset 0 exactly reproducing the live screen. Any normal putc
returns to offset 0 first, so output can never be painted into a snapshot, and
clearing the screen stops a review without discarding history. The ring and
the character shadow are both static, bounded by `256 x 72` and
`128 x 256`, so the renderer never allocates from interrupt context. The
screen is plain text, all of it -- no status line, no reserved row and no
overlay -- so the grid is exactly the mode divided by the cell: 128x48 at
1024x768. The font is Terminus 8x16 bold, embedded as
generated C data (`kernel/drivers/font_terminus.c`, produced from
`ter-u16b.bdf` by `tools/mkfont.py`, SIL OFL 1.1, see
`LICENSES/Terminus-OFL.txt`). Bitmaps are 256 glyphs in code page 437 order, so
the byte the console prints indexes the glyph directly; the renderer is
generic over the cell size, and `fbcon_init` rejects a font whose width is not
a multiple of 8. Scrolling moves the whole screen up one row and blanks the
last one; the VGA text backend is the same 80x25 grid with nothing carved out
of it. A cell is bounds-checked once and then painted as one linear store run
per scanline, and the blanked row and the cursor underline use the same clamped
rectangle filler, so no pixel is drawn through a per-pixel bounds test and
multiply.

Console output is filtered for control codes on the 32-bit console: a CSI
sequence (`ESC '[' params final`) is consumed instead of drawn, so an escape
sequence never appears as text. The console answers the one query a program
waits for, the cursor-position report `ESC[6n` that busybox's line editor sends
before every prompt: `terminal_emit` reads the 1-based cursor from the active
backend (`display_cursor`) and pushes `ESC[<row>;<col>R` into the terminal
input ring, so the editor sees the reply the way it would see typed bytes. The
prompt then renders as `$ ` instead of `$ [6n`. Both backends also implement
`\b` (move the cursor left) and `\r` (return to column 1), which is what the
line editor uses to erase and repaint. SGR colour sequences (`ESC[...m`)
are executed: the parser tracks palette indices 0..15 (30-37/90-97
foreground, 40-47/100-107 background, 39/49 defaults, 0 reset, 1 bold
brightens the foreground, 7 reverse, 22/27 undo) and applies them through
the backend's optional `set_colors` op, so `ls`, `grep --color` and friends
print in colour. Other CSI sequences are ignored rather than executed:
there is no cursor addressing or scrolling region. The framebuffer backend
maps indices through the standard Linux VGA palette; the VGA text backend
maps them onto its attribute byte (red/blue bits swapped, bright
backgrounds dropped because that bit is blink in text mode).

## The 64-bit console

The x86-64 port uses the same split as the 32-bit terminal, with less in one
file: `console64.c` owns the output tee, `kbd64.c` decodes keys into a queue,
and `tty64.c` is the canonical line discipline on top of that queue.

`kernel/arch/x86_64/kernel/console64.c` owns the output tee. `k64_putc` writes
COM1 first and the display second, once `console64_init` has selected a
backend: a fault on the screen side must not cost the headless check its log.
Before that the boot path only writes serial, because the display is still
whatever firmware left behind. Program output (`console64_user_putc`) keeps
the serial side byte-exact but feeds the display through an escape filter
that consumes CSI/OSC sequences and applies SGR colours exactly like the
32-bit parser, so busybox colours reach the screen on this port too.
`console64_init` runs right after
`heap64_init` -- the framebuffer needs page tables and a frame allocator --
and reports `HAKU64-FB-OK` with the grid and font, or `HAKU64-FB-SKIP` when the
VBE handover is missing and VGA text stays active.

The aperture is mapped into its own PML4 slot (`K64_FB_VIRT`, uncached,
PCD+PWT, 4 MiB window, 4 KiB pages) and that slot is copied into every process
page table: `write()` paints from a system call, which runs on the caller's
`CR3`. The frames the aperture covers are reserved out of the frame allocator
first, because firmware may place the framebuffer inside RAM.

Kernel log lines are a boot channel on the screen here too.
`test_libc64` calls `console64_handover()` as soon as the first user task
exists: from then on `k64_putc` keeps writing COM1 but stops painting, so a
kernel marker cannot draw over a running program, while
`console64_user_putc` -- the console write path and the line discipline's echo
-- always paints. The latch is one-way, like the 32-bit
`klog_mirror_display(0)`, and `k64_fail` reclaims the screen so a stopped
kernel still shows its reason on the machine.

`kernel/arch/x86_64/kernel/kbd64.c` decodes set-1 scancodes from IRQ1 with the
same US-layout tables and shift/caps handling as `kernel/drivers/kbd.c`, and
pushes the character into a 128-byte ring. The ring drops the newest byte when
it is full (losing a keystroke beats overwriting one the reader has not seen),
and the `0xE0` prefix is now state: the following scancode becomes a
`K64_KEY_*` marker above `0x7F` for Up, Down, Left, Right, Page Up/Down, Home
and End, while extended Enter and keypad `/` stay ordinary text. Those markers
never reach a reader -- `tty64.c` consumes them (the 32-bit driver still
ignores the prefix). Ctrl is tracked like Shift, because the
terminal's special characters are otherwise unreachable: Ctrl+A..Z decode to
`0x01..0x1A`, which is how `^D` and `^C` are typed. IRQ1 is unmasked only after
a decode-only self-test proves the tables (`HAKU64-KBD-OK`), which keeps the
check independent of whether the headless run types anything.

`kernel/arch/x86_64/kernel/tty64.c` is the line discipline. A console `read()`
returns one line at a time instead of the bytes as they are typed: Enter
commits the line (including its newline), erase -- both the `0x08` a PC
Backspace sends and the reported `VERASE` `0x7F` -- removes the last character
and echoes the usual backspace-space-backspace, and `^D` ends the line, with an
empty line reported as a zero-length read (EOF) and a partial line delivered
without a newline. Each accepted byte is echoed as it is consumed. `^C`
discards the line and queues `SIGINT` for the console's foreground group
instead of becoming text; `^\` and `^Z` still do not act. One finished line is
buffered at a time, so type-ahead stays in the keyboard ring rather than
overwriting a line the reader has not taken, and the pump stops at that line:
its work is bounded by the 128-byte ring. `TCFLSH` with `TCIFLUSH`/`TCIOFLUSH`
drops the ring and the line being edited.

When no line is finished the task parks with `-EAGAIN` on
`K64_CONSOLE_WAIT_ADDR` instead of spinning, and IRQ1 wakes it. The park goes
through `sched64_park_until`, which re-runs the readiness test with the task
lock held -- a finished line, or a queued key the retry still has to consume,
so a keystroke that arrives between the check and the state change is never
lost. A caller sees `-EAGAIN` after a real switch away and retries, which is
what `user/tests/init64.c` does while it waits for the line the headless run
types. The test types `a`, Backspace, `x`, Enter and then `^D` after
`HAKU64-KEY-READY`, so `HAKU64-USER-TTY-LINE-OK` proves both erase and
line buffering, `HAKU64-USER-TTY-EOF-OK` proves the empty-line `^D`, and a
final `^C` with a handler installed proves `HAKU64-USER-TTY-INTR-OK`: the
read fails with `EINTR`, the line is discarded, and the handler runs.

The same line discipline owns the extended keys. Up/Down walk a 32-entry ring
of committed lines with the in-progress line staged so Down restores it;
Left/Right/Home/End move an insertion point that backspace deletes before and
ordinary typing inserts at; Page Up/Down move the framebuffer scrollback view
and report `HAKU64-SCROLL-UP`/`HAKU64-SCROLL-DOWN` on COM1. The headless run
prints a READY marker before each key batch, so `user/tests/init64.c` can
assert that Up recalled `re`, that Up-Up-Down walked back and forward, and
that Page keys were consumed while ordinary text still reached the reader
(`HAKU64-HIST-OK`, `HAKU64-HIST-RECALL-OK`, `HAKU64-HIST-CYCLE-OK`,
`HAKU64-SCROLL-OK`).

A line that wrapped over several rows is redrawn in full: `display_ops_t`
gained relative cursor moves (`cursor_up`, `cursor_col`), implemented by both
backends, and `tty64.c` captures the start cell on the first key of a line.
A refresh walks back by `floor((start_col + drawn_chars) / columns)` rows,
paints the line and its erase tail, then walks back again to place the cursor
at the insertion point. The row count is relative, so a scroll that moved
both the anchor and the cursor cancels out. A boot-time self-test types a
line longer than the 128-column grid, edits it in the middle and checks both
the cursor cell and the delivered text (`HAKU64-TTY-REDRAW-OK`).

## Logging, panic, and crash reports

`kernel/kernel/klog.c` provides five severities (`DEBUG`, `INFO`, `WARN`,
`ERROR`, `CRIT`) with an `INFO` default threshold. `klog_log` and
`klog_begin` add the tag and honour `klog_set_level`; the plain
`klog_write`/`klog_prefix` path stays unconditional for boot markers and
test output. `klog_self_test` proves that `DEBUG` is suppressed at the
default threshold and appears after lowering it (`KLOG-LEVELS-OK`).

The timer heartbeat is boot progress, not a service: `pit_tick` prints
`T+<n>s: timer heartbeat` once a second on the serial log and paints nothing on
the screen, because the console is plain scrolling text and an uptime overlay
would sit on top of the shell's own output. The heartbeat follows the same
console rule as every other kernel log (see below): the line goes to COM1 once
userland owns the console. The serial log keeps the timeline, which is what the
headless check asserts with its `T+1s`, `T+2s`, and `T+3s` markers. A console
that never started a user task does not write anything extra to the screen
either.

Kernel log lines are a boot-time channel on the screen. `usermode_run` calls
`klog_mirror_display(0)` right before `scheduler_start`, so from the first
user task onward every klog line (heartbeat, exec notes, ring-3 fault reports,
the kernel-side FS tests that run after userland exits) goes to COM1 only and
never draws over the shell. The serial log stays complete. `panic()` is the
one exception: it enables the mirror again before printing `KERNEL PANIC`,
because a dead kernel has to leave its reason on the screen. The mirror is a
one-way latch, so a shell that exits or a crash does not bring kernel output
back.

`kernel/kernel/panic.c` is the fatal path. It disables interrupts, prints
`KERNEL PANIC: <reason>`, and calls `crash_report` (`kernel/kernel/crash.c`),
which dumps `CR0`/`CR2`/`CR3`, the current pid, the exception frame
(`vector`, `err`, `eip`, `cs`, `eflags`), the general registers, segment
registers, and the interrupted stack. Ring-0 stacks are dumped directly;
ring-3 stacks are dumped only after `paging_user_range_valid` confirms they
are mapped, so a bad user stack cannot fault the reporter. The CPU is then
parked in `cli; hlt`. Boot self-test failures (`PAGING`, `HEAP`, `FRAME`,
`GDT`, `usermode`) and fatal kernel exceptions use the same handler.

Contained ring-3 faults use the same report but terminate only the faulting
process, and the first one logs `CRASH-REPORT-OK`. QEMU captures the report
in `build/serial.log`; `build.py` also passes `-d int,cpu_reset` and writes
`build/qemu.log`, and a headless run fails if `KERNEL PANIC` appears. To
exercise the panic path without changing code, boot with a QEMU monitor and
send `nmi` while the idle loop is running: the serial log then shows
`KERNEL PANIC: NMI` followed by the `PANIC:` register and stack dump.
