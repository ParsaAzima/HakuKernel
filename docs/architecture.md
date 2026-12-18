# Architecture

[Back to documentation index](README.md)

Boot chain, memory map, the x86-64 port, the IDT, and the
physical frame allocator.

## How it works

```
BIOS (0x7C00)
  └─ kernel/arch/x86/boot/{stage1,stage2}.asm (16-bit): load kernel at 0x10000
      → A20 (Linux-style: test after BIOS/KBC/fast methods) → GDT → CR0.PE=1
         └─ far jump to KERNEL_ENTRY (= PE entry point from link.exe)
               └─ kernel/arch/x86/kernel/entry.asm (_entry stub) → call kernel_main
                     └─ kernel/kernel/kernel_main.c: paging/IDT → GDT+TSS → scheduler
                          └─ timer-preempted ring-3 processes → int 0x80
```

Memory map:

| Address | Use |
|---|---|
| `0x6FC0` | VBE handover record from stage2 (`fb_handover_t`, magic `'HFB1'`) read by both arches |
| `0x7C00` | boot sector (512 B) |
| `0x10000–0x88000` | kernel load window (up to 480 KiB, linked `/BASE:0x10000 /ALIGN:16`) |
| `0x7000–0x7240` | E820 map from stage2 (INT 15h, count at `0x6FFC`) |
| `0x9000–0xC000` | page directory + initial tables (8 MiB supervisor identity map) |
| `0x1000–0x4000` | x86-64 boot: PML4, PDPT and PD (1 GiB identity map, 2 MiB pages) |
| `0x400000–0x500000` | direct-map page tables (one per 4 MiB of mapped RAM) |
| `0xC0000000–0xC0400000` | supervisor framebuffer window (one page-directory entry) |
| `0xC0400000–0xFFFFFFFF` | supervisor direct map of physical `0–1000 MiB`, sized from E820 at boot (the last two PDEs are the local-APIC page and the ACPI window) |
| `0x100000–0x400000` | kernel heap (kmalloc/kfree, 16 B aligned) |
| `0x90000` | bootstrap kernel stack top (grows down) |
| low E820 frames (often 4–8 MiB) | per-process 8 KiB kernel stacks, accessed through the direct map |
| `0x40000000` | user program code/data virtual base (per-process mapping) |
| `0x50000000–0x54000000` | user `brk` heap region (lazily mapped) |
| `0x60000000–0x70000000` | anonymous `mmap` region (lazily mapped) |
| `0xBFFFE000–0xC0000000` | user stack (two pages initially, grows downward on fault up to 1 MiB) |
| `0xB8000` | VGA text buffer |
| `0xFFFF800000000000` | x86-64 physmap of all RAM (PML4 slot 256, 2 MiB pages) |
| `0xFFFFF80000000000` | x86-64 framebuffer window (PML4 slot 496, 4 MiB, uncached) |

### x86-64: boot path, memory and interrupts (primary)

x86-64 is the primary architecture: `python build.py`, `run` and `headless`
produce and boot `haku64.img` from the same stage1/stage2 floppy, with a
64-bit kernel entry. The original 32-bit image is still built with
`--arch=i386`, and it remains the one that carries busybox, the shell and the
signals/pipes/job-control subset; each architecture has its own user C library
(`user/lib` on 32 bits, `user/lib64` on x86-64, see
[the x86-64 C library](libc64.md)). Stage 2 leaves the CPU in 32-bit protected
mode;
`kernel/arch/x86_64/boot/entry64.asm` takes over from there, enables PAE and
`EFER.LME`, installs a PML4/PDPT/PD identity map of the first 1 GiB with 2 MiB
pages, and far-jumps to a 64-bit code segment.

From `kernel64_main` the 64-bit kernel brings up, in order:

| Step | What it builds | Marker |
|---|---|---|
| E820 | physical inventory from the map stage2 left at `0x7000` | `HAKU64-E820-OK` |
| paging | supervisor physmap of all RAM at `0xFFFF800000000000`, 2 MiB pages | `HAKU64-PAGING-OK` |
| frames | E820-backed frame allocator, bitmaps sized from the detected limit | `HAKU64-FRAME-OK` |
| heap | 8 MiB free-list `kmalloc64`/`kfree64` window | `HAKU64-HEAP-OK` |
| console | VBE aperture mapped into `K64_FB_VIRT` (uncached, 4 MiB window), the shared renderer starts with Terminus 8x16, `COM1` keeps every byte | `HAKU64-FB-OK`, `HAKU64-TERMINAL-OK` |
| GDT/TSS | kernel and user segments, a 64-bit TSS, IST1/IST2 stacks | `HAKU64-GDT-OK` |
| IDT/PIC | 256 gates, 8259 remapped to `0x20`/`0x28`, IRQ0 unmasked | `HAKU64-IDT-OK` |
| exceptions | `INT3`, `#PF` and `#DE` provoked and resumed | `HAKU64-EXC-OK` |
| timer | 100 Hz PIT, plus a bounded wait and an `HLT` wake-up | `HAKU64-TIMER-OK` |
| keyboard | PC/8042 in set-1 mode: IRQ1 feeds `kbd64.c`, and `tty64.c` turns the queue into canonical echoed lines (Enter, erase, `^D` EOF, `^C` to `SIGINT`); `0xE0` arrows recall history and Page Up/Down review the 128-row framebuffer scrollback | `HAKU64-KBD-OK`, `HAKU64-USER-TTY-LINE-OK`, `HAKU64-USER-TTY-EOF-OK`, `HAKU64-USER-TTY-INTR-OK`, `HAKU64-HIST-OK`, `HAKU64-HIST-CYCLE-OK`, `HAKU64-SCROLL-OK` |
| RTC | CMOS wall clock sampled at boot, Unix epoch for `CLOCK_REALTIME` | `HAKU64-RTC-OK` |
| files | FAT12 on an ATA disk at `/disk` plus a RAM initramfs root, behind an eight-slot page cache; `open`, `read`, `write`, `lseek`, `close`, `mkdir`, plus `stat`/`statx`, `getdents64`, `rename`, `unlink`, `truncate`, `chdir`/`getcwd`, `fsync` | `HAKU64-FS-OK`, `HAKU64-FILE-OK`, `HAKU64-DISK-OK` |
| namespace | a six-entry mount table with longest-prefix resolution; FAT12 at `/disk`, `ramfs64` at `/`, `procfs64` at `/proc` with generated `meminfo`/`uptime`/`self/cmdline`, devfs at `/dev` with `null`, `zero`, `console` and module-registered devices, and module filesystems such as `/rom`, filled at boot from the `INITRD` cpio archive | `HAKU64-VFS-OK`, `HAKU64-PROCFS-OK`, `HAKU64-DEVFS-OK`, `HAKU64-INITRAMFS-OK`, `HAKU64-USER-DEV-OK`, `HAKU64-USER-PROCFS-OK`, `HAKU64-USER-INITRAMFS-OK` |
| spaces | two PML4s map one address to different frames; CR3 switches them | `HAKU64-VM-OK` |
| tasks | two 16 KiB kernel stacks preempted by IRQ0 | `HAKU64-PROC-OK` |
| fork | a child gets a copied address space, two observers of one `MAP_SHARED` page | `HAKU64-FORK-OK` |
| threads | `clone(CLONE_VM)` shares one space and, with `CLONE_FILES`, one descriptor table; a futex hands the flag over | `HAKU64-THREAD-OK` |
| ring 3 | an `IRETQ` frame with `CS=0x23`/`SS=0x1B` enters user mode | `HAKU64-USER-OK` |
| syscall | `SYSCALL`/`SYSRET` plus the DPL-3 `INT 0x80` fallback: the ported i386 table on the x86-64 ABI — I/O and metadata, paths and directories, `mmap`/`brk`/`mprotect`, pipes, process, time, limits, `poll`/`select`, and signal dispositions with a handler frame | `HAKU64-SYSCALL-OK`, `HAKU64-SYSCALL64-OK`, `HAKU64-ABI-OK`, `HAKU64-PORT-OK`, `HAKU64-USER-PIPE-OK`, `HAKU64-USER-PIPE-SIGPIPE-OK`, `HAKU64-USER-SIGNAL-OK`, `HAKU64-USER-STOP-OK`, `HAKU64-USER-TTY-OK`, `HAKU64-USER-TTY-SIGNAL-OK`, `HAKU64-USER-TTY-LINE-OK`, `HAKU64-USER-TTY-EOF-OK`, `HAKU64-USER-TTY-INTR-OK` |
| NX | a ring-3 fetch from a mapped non-executable page faults and ends the task | `HAKU64-NX-OK` |
| ELF64 | malformed images refused, then an embedded static executable runs | `HAKU64-ELF-REJECT-OK`, `HAKU64-ELF-OK`, `HAKU64-ELF-RUN-OK` |
| modules | `X64MOD.HKM` and `ROMFS.HKM` are read from the disk, relocated and run; duplicate, truncated and bad-magic images refused; the second registers a read-only filesystem mounted at `/rom` and cannot unload while it has open files | `HAKU64-MODULE-LOAD-OK`, `HAKU64-MODULE-UNLOAD-OK`, `HAKU64-MODULE-REJECT-OK`, `HAKU64-MODULE-FS-OK`, `HAKU64-MODULE-FS-RELEASE-OK`, `HAKU64-USER-MODULE-OK` |
| self-test | physmap alias, alloc/free, a 4 KiB mapping, heap coalescing | `HAKU64-SELFTEST-OK` |

The physmap is why the 64-bit build has no equivalent of the 32-bit
1000 MiB ceiling: one page directory covers a GiB with 2 MiB pages, so
mapping 5 GiB costs five directories and no page tables. A 4 GiB guest
reports `physmap=5120MiB` and a 5120 MiB frame limit; the 32-bit image on
the same machine stops at 1000 MiB.

Interrupts follow the 32-bit model with 64-bit frames: `isr64.asm` has one
stub per vector, pushes a zero in the error-code slot for the vectors the CPU
does not supply one for, and hands a `regs64_t` to `isr64_dispatch`. Two
things are new in long mode. Gates are 16 bytes and carry an IST index, so
`#DF` runs on IST1 and NMI on IST2 — a double fault is usually the *result*
of a bad kernel stack, and without a switch it could not be reported. And the
TSS exists purely to describe `RSP0` and those stacks, since long mode has no
hardware task switching.

The x86-64 port keeps every privileged instruction out of C: `CLI`/`STI`/
`LIDT`/`LGDT`/`LTR`, port I/O, `CR2`/`CR3`, `PAUSE`, `FXSAVE`/`FXRSTOR` and
the CR4/CR0 bits that enable SSE all live in `isr64.asm` as small callable
functions. That predates the LLVM switch — clang-cl in MSVC mode accepts some
inline assembly, but one NASM file is easier to audit than a dialect split —
and it keeps the C side ABI-clean under both compilers. The same file
holds three exception probes (`int3_probe64`, `probe_load64`, `probe_div64`).
Recovering from a fault means skipping the faulting instruction, so instead of
decoding it each probe exports a label for the instruction *after* the one
that faults and the handler sets `RIP` to it — no hardcoded instruction
lengths, and the test fails if the handler's frame is wrong.

`gdt64_load` replaces the boot GDT with `LGDT` and reloads only the data
segments. CS is deliberately not reloaded: the new table keeps the boot code
descriptor byte-identical at selector `0x08`, so the cached descriptor stays
valid. Index 1 must therefore remain the kernel code descriptor, and indices 3
and 4 hold the user *data* then user *code* descriptors — the order `SYSRET`
derives from `STAR[63:48]` (`SS = base + 8`, `CS = base + 16`).

Processes reuse that frame rather than adding a second switch mechanism.
`kernel/arch/x86_64/kernel/task64.c` saves the `regs64_t` pointer and, when
the round-robin scan picks another task, returns a frame that lives on the
incoming task's kernel stack; the stub moves `RSP` to it, pops and `IRETQ`s.
New tasks start from a frame assembled on top of a private 16 KiB kernel
stack, placed so the entry point sees the same stack alignment a `CALL`
would produce. IRQ0 drives the switch, so nothing has to yield. Because the
x86-64 ABI puts SSE2 in the baseline, `sched64_init` sets `CR4.OSFXSR` and
`CR4.OSXMMEXCPT` and every switch `FXSAVE`s the outgoing task and `FXRSTOR`s
the incoming one; unlike the 32-bit build, this path cannot pretend the
vector registers are unused.

An address space is a PML4 that copies the two kernel slots — the 1 GiB
identity map and the physmap — and owns PML4 slot 1, starting at
`0x0000008000000000` in the lower canonical half. `paging64_create_space`
takes the root from the frame allocator, and `paging64_map_space` allocates
the three intermediate levels under a caller-supplied root, so the kernel's
own tables are never edited by a user mapping. `paging64_switch_space` writes
`CR3`; the self-test maps one virtual address to two frames, writes through
both and checks the physmap and identity map still resolve. `RSP0` is
repointed at the incoming task's kernel stack on every switch, because that
is what the CPU loads when a ring-3 trap enters the kernel.

`entry64.asm` also sets `EFER.NXE`, and every leaf `paging64_map_space`
installs carries the matching bit: executable segments clear bit 63 while
data, BSS, stack and non-`PROT_EXEC` mappings set it, so code pages cannot be
written and writable pages cannot be fetched. A ring-3 `#PF` used to halt the
machine; `idt64.c` now ends the task instead: `sched64_fault` records the
vector and `CR2` and switches to the next runnable task, while a kernel fault
stays fatal. Signals are queued software events, so a hardware fault is not
turned into one; only `kill`, `raise` and `SIGPIPE` deliver. The NX self-test
jumps into a writable page and asserts vector 14 with `CR2` at that page.
Frame extraction in the paging code uses `K64_PHYS_MASK` rather than
`K64_PAGE_MASK`, so the NX bit can never leak into a physical address.

Ring-3 entry is an ordinary `IRETQ` from a frame whose `CS` is `0x23` and
whose `SS` is `0x1B`; the same instruction that returns from an interrupt
performs the privilege change. System calls use `SYSCALL`: `syscall64_init`
programs `STAR` (kernel segments from `0x08`, `SYSRET` base `0x10`), `LSTAR`
and `FMASK`, and sets `EFER.SCE`. `syscall64_entry` saves the user `RSP`,
switches to the task's kernel stack (the `TSS.RSP0` mirror
`gdt64_rsp0_value`), builds the same `regs64_t` frame the interrupt stubs
build, and calls `sys64_dispatch`; `sys64_signal_deliver` then runs on the
frame the dispatcher returns, so queued signals are acted on once per return
to ring 3. An ordinary return uses `SYSRET` when the dispatcher hands back a
ring-3 frame and the shared `IRETQ` tail for a kernel frame; a signal-handler
or `rt_sigreturn` frame is marked and also takes the `IRETQ` tail, because
`SYSRET` takes the return RIP from `RCX` and would destroy the handler's first
argument. `INT 0x80` at vector `0x80` remains as a DPL-3 fallback, and the test
program exercises both entry points.

`sys64_dispatch` implements the x86-64 Linux convention — number in `RAX`,
arguments in `RDI`/`RSI`/`RDX`/`R10`/`R8`/`R9`, result in `RAX` or a negative
errno — with the Linux x86-64 numbers for the ported table; an unimplemented
number returns `-ENOSYS`. The I/O core is `read`, `write`, `writev`, `open`,
`openat`, `close`, `lseek`, `pread64`, `pwrite64`, `dup`, `dup2`, `dup3`,
`fcntl`, `ioctl`, `fsync`/`fdatasync`/`sync` and the descriptor-free
metadata calls: `stat`/`lstat`/`fstat`/`newfstatat`/`statx`,
`access`/`faccessat`, `chmod`/`chown` (accepted), `utimensat`, `truncate`,
`ftruncate`, `unlink`/`unlinkat`, `rmdir`, `rename`/`renameat`/`renameat2`,
`mkdir`, `mkdirat`, `getdents64` and the `chdir`/`fchdir`/`getcwd` trio.
Memory is `mmap`, `munmap`, `mprotect` (leaf `W`/`NX` bits),
`madvise` and `brk`; the program break lives in its own window
(`K64_USER_BRK_BASE` up to the anonymous base, 4096 pages), so it never
grows into an `mmap` region, and a shrinking `brk` unmaps and frees.
Process and time calls are `fork`, `clone`, `execve`, `wait4`, `exit`/
`exit_group`, `kill`, `tgkill`, `futex`, `nanosleep`, `sched_yield`,
`getpid`/`getppid`/`gettid`, the uid/gid identity pair, `getpgrp`/`getpgid`/
`getsid`/`setsid`, `clock_gettime`/`clock_getres`, `time`/`gettimeofday`/
`times`/`getrusage`, `getrlimit`/`setrlimit`/`prlimit64`, `umask`,
`prctl`, `getrandom`, `uname`, `set_tid_address`,
`poll`/`select`/`pselect6`/`ppoll`. Every
user pointer is resolved through the current space with
`paging64_query_space` before it is dereferenced, and the copies move through
the physmap: a ring-0 page fault halts the kernel, so the CPU cannot be
relied on to reject a bad address.

Paths follow `open`'s rule: `copy_user_path64` copies one NUL-terminated
name into a `K64_PATH_MAX` buffer (one read per page, so a short string at
the end of a page is safe), `path64_normalize` collapses `.`, `..` and
repeated separators into a canonical absolute path, and `resolve64_path`
joins a relative name onto `AT_FDCWD` (the task's `cwd`),
a directory descriptor or an explicit `cwd`, so `chdir` and `openat` see
one consistent view. The task's `cwd` is canonical and absolute, inherited
by `fork` and shared by a thread group through its owner. `fs64.c` keeps
the same page cache for both file backends and answers metadata from the FAT12
directory entry or the RAM node;
`O_DIRECTORY` descriptors use `FS64_DIR` with a parallel path table and the
descriptor position as the `getdents64` cursor.

`mmap` accepts anonymous ranges (`fd` must be `-1`) and file-backed ones.
`MAP_FIXED` places a mapping at a page-aligned address inside the anonymous
window and refuses an occupied range instead of replacing it; without it the
per-task bump region from `K64_USER_MMAP_BASE` supplies the address.
`MAP_SHARED` on a file maps the file's own frames, so a store through the
mapping is visible to `read`; `MAP_PRIVATE` copies the pages at map time, so
a later file update does not change the mapping. Mapping past the end of a file
is `-EINVAL` rather than the `SIGBUS` a Linux process would take, and a
page-aligned `offset` selects where in the file the mapping starts. A
writable shared file mapping needs a descriptor opened for writing and is
`-EACCES` otherwise. Because `munmap` may not free a frame the file still
owns, each task carries a small table of mapping ranges recording whether
their frames are owned and whether another space aliases them; a task's
table is consulted page by page, and `fork` copies it.

Files come from two backends behind one page cache. The FAT12 volume is
attached as the primary-master ATA disk: the 64-bit image compiles the 32-bit
`kernel/drivers/ata.c` and `kernel/fs/fat12/fat12.c` unchanged and supplies
the seams they expect (`kernel/arch/x86_64/compat`): port I/O, the `klog_*`
surface over `k64_*`, and a single-CPU spin mutex. `fs64.c` is the page cache
in front of both: each path gets a slot holding up to 32 frames (128 KiB) and
eight paths are cached at once, which is what lets `mmap` alias a file's
frames and keeps every descriptor of one path looking at the same bytes.
`execve` is the one reader that skips the cache: an image is streamed into one
heap buffer and mapped once, never read again, so an executable is not limited
to a cache slot. On
FAT12 the cached frames are copies, written back when the last descriptor on
a path closes or the owning task exits, so the cache is write-back, not
write-through: a crash can lose the last pages. On the RAM backend
(`ramfs64.c`) the cached frames *are* the node's pages, so `read`, `write` and
`mmap` are coherent by construction and closing only publishes the new length.
`open` accepts `O_RDONLY`, `O_WRONLY`, `O_RDWR` plus `O_CREAT`, `O_EXCL`,
`O_TRUNC` and `O_APPEND`; `mkdir` creates one directory, and paths may contain
`.` and `..` because both backends resolve them. The limits are explicit:
FAT12 stores 8.3 names, the RAM root stores 48-byte components, both cap a
cached file at 32 pages (an `execve` image is streamed, not cached), and a
writable `MAP_SHARED` mapping requires a
writable descriptor that stays open, because only descriptors pin a cache
slot.

The namespace is not the volume. `vfs64.c` holds a six-entry mount table:
`/disk` is the FAT12 backend, `/` is the RAM root, `/proc` is procfs, `/dev`
is devfs, and the last two slots are for module filesystems. Resolution
matches the longest prefix case-insensitively on a
component boundary, so `/DEV/NULL` and `/dev/null` name the same file, while
`/device.txt` belongs to the RAM root because `/dev` does not own it. Every
descriptor records the backend it was opened through, which is how `read`,
`write`, `lseek`, `fstat` and `getdents64` reach a device without touching the
page cache. `/dev` is a directory and `null`, `zero` and `console` are
character files with inodes from `0xDE000000`, well clear of FAT12's sequence
numbers and the RAM root's `0x52410000`. A write to `null` is discarded and a
read is end-of-file; `zero` fills the buffer with zeroes; `console` opens as
an alias of the implicit console descriptors, so its read, write and ioctl
behaviour is exactly the one fd 0..2 already had. Four more slots in that table
hold device names a loaded module registered, with a per-device open count that
makes `delete_module` report `-EBUSY` until the last descriptor closes. The
device namespace is read-only: create, unlink, rename and rmdir below `/dev`
fail with `-EACCES`, and truncating a device is `-EINVAL`.

A module filesystem reuses the same dispatch. `haku_module_mount` adds an entry
with kind `VFS64_MOUNT_MODULE`, the `vfs64_fs_ops_t` the module registered, a
read-only flag and the owning module slot. The VFS converts the path below the
mount point to the 32-bit convention — `"."` at the root, bare names below it —
before calling the backend, so `romfs.c` is one source file for both ports.
Each mount counts live descriptions: `open`/`opendir` increment it, `close`
decrements it once per description (a `dup` or `fork` shares the description and
adds nothing), and `delete_module` answers `-EBUSY` while it is non-zero. A
read-only mount refuses `O_WRONLY`/`O_RDWR`/`O_CREAT`/`O_TRUNC`/`O_APPEND` with
`-EROFS` before any module code runs. Module files have no page cache: the
backend handle owns the position, `read`/`write`/`lseek` go straight through,
and `pread`/`pwrite` save the offset, seek, transfer and restore it.
`mmap` of one answers `-ENODEV`, and `execve` refuses it because path lookup for
an executable deliberately skips module mounts.

`/proc` is generated, not stored. `procfs64.c` answers `meminfo`, `uptime`,
`self` and `self/cmdline`; the content is produced when the cache slot for that
path is created and held in the one page the cache keeps for it, so descriptors
on the same open path share one snapshot. `stat` reports a length and an inode
from `0x50520000` without generating the file, and every mutation answers
`-EACCES`.

At boot, `initramfs64.c` reads `/disk/INITRD`, parses the cpio "newc" archive
and creates each entry through the ordinary descriptor path, so the archive
obeys the same name and space rules as a user program. It understands regular
files, directories and symlinks (a link entry's payload is its target), and
the RAM root serves `symlink`/`readlink` with an eight-hop resolver that
follows absolute targets across mount points. An image without the archive
falls back to mounting FAT12 at `/`.
`python build.py headless` builds `build/haku64_fs.img` with
`tools/mkfat12.py --empty` on every run, seeds `INITRD` plus the disk's own
`HELLO.TXT`, `PATTERN.BIN`, `USER.ELF`, `INIT.ELF` and `X64MOD.HKM`, attaches
it to QEMU and checks the resulting image with `tools/lsfat12.py --check` and
`--cat NOTE.TXT`, so the disk write is proven from the host's view of the
volume and not only from the kernel's cache.

`fork` clones the address space page by page: `paging64_clone_space` walks
the parent's user leaves and aliases the frames a mapping record marks shared.
Every private page becomes a read-only copy-on-write mapping in both spaces:
the leaf carries `PAGE_COW` (bit 9) and, when the mapping was writable,
`PAGE_COW_RW` (bit 10), and a per-frame reference count records how many
spaces map it. The first write in either space takes a private copy (or, when
the count has already dropped to one, simply restores the write bit); the
kernel's direct-map copy path breaks the sharing before it writes, and
`mprotect` keeps a COW page write-protected while remembering the logical
permission. Reference counts live one byte per frame in 4 KiB chunks claimed
from the frame allocator on first use, so a machine that never forks pays only
the 32 KiB chunk-pointer array. The child gets a copy of
the parent's syscall frame on its own 16 KiB kernel stack with `RAX=0`, a copy of
the descriptor table and the mapping table, with shared ranges marked
borrow-only. A descriptor is only an index into a 64-entry description table
holding the cache slot, the access mode and the file offset, so `fork` and
`dup` leave both processes pointing at one description: they share the offset
and, through the cache, the bytes. `dup2` moves a description onto a chosen
descriptor — including 0..2, which is how stdout is redirected onto a file —
and `dup` always answers 3 or above because 0..2 are the console. Closing a
console descriptor that was never duplicated is a no-op; there is no
`O_CLOEXEC` and no `dup3`. `wait4` blocks until a child is `DONE`, writes
`(status & 0xFF) << 8` or the terminating signal, and reaps it; a task's
space, frames and kernel stack are released only at that point, which is also
what lets the boot test inspect a task after it stopped. `WUNTRACED` and
`WCONTINUED` ask for the other two state changes a shell cares about and
report them without reaping: a stop as `(signal << 8) | 0x7F` and a resume as
`0xFFFF`, each once. A task carries one
disposition per signal, a blocked mask and the pending bits, and those live in
the task slot, so two threads of one process do not share them the way Linux's
`CLONE_SIGHAND` would. A signal is queued and acted on at the last moment
before the task returns to ring 3, so it can end a syscall but never the middle
of one; a fatal default action ends the whole thread group, and `wait4` reports
the signal number. A caught signal gets a frame on the user stack with the
interrupted register set underneath it, and `rt_sigreturn` restores that set.
The frame carries a restorer, which is mandatory: the user stack is `NX`, so
the kernel cannot plant the trampoline the 32-bit port writes. Handler
arguments follow the Microsoft x64 C ABI the toolchain compiles for (`RCX` =
signal), not Linux's System V order, and a handler frame returns through
`IRETQ` because `SYSRET` would overwrite `RCX` and `R11`. `kill` names a
process, and a process is its thread group, so a process-directed signal goes
to the group leader (or the first live thread when it is gone); `tgkill` is the
only call that can name a single thread, and it refuses a tgid/tid pair that
does not belong together. `SIGCHLD` is accepted and ignored but never raised by
the kernel. A ring-3 fault is still fatal: it ends the whole group, because a
sibling must not keep running in a space its peer just faulted in, and there is
no hardware-fault signal model.

A stop signal's default action is the fourth task state, `K64_TASK_STOP`.
`SIGSTOP`, `SIGTSTP`, `SIGTTIN` and `SIGTTOU` park the task with the frame
that was about to return to ring 3, so a resume continues the interrupted
syscall's return rather than restarting it; `SIGCONT` and `SIGKILL` are the
only signals that take it out of that state (`SIGCONT` through
`task64_raise`, `SIGKILL` so it can die), and every other signal stays
pending until then. The round-robin scan only picks `READY`, so a stopped task
costs nothing while it waits. Both events are recorded on the task for
`wait4`: a stop sets `stop_reported` and a continue sets `continued`, and each
is cleared when a waiting parent reads it; a continue that follows an
unreported stop supersedes it, which is the one place this port is simpler
than Linux's queue of `SIGCHLD` reasons. Like the dispositions, the stop is
per task, not per thread group: this port has no shared signal state, so a
multi-threaded process parked by `SIGSTOP` stops the thread that received it
and its siblings keep running.

The terminal supplies two of those signals itself. Its foreground process
group is one stored id, kept beside the process-group table rather than in the
ioctl path because two unrelated callers need it: `TIOCSPGRP` writes it (and
refuses a group with no live member, so a dead shell cannot leave a stale
answer), and a console read compares the caller's group with it. A read from
any other group queues `SIGTTIN` for that group and returns `-EINTR`, so the
default action parks the reader until `SIGCONT`; a group that blocked or
ignored `SIGTTIN` cannot be stopped, and then the read itself fails with
`-EIO` while the task keeps running. A zero foreground group means "not set"
and makes every group foreground, which is what a boot without a
job-control shell needs. Writes are never stopped: the reported `termios`
does not set `TOSTOP`, so `SIGTTOU` has no trigger on this port. The second
caller is `sched64_exit`/`end_group`: when the task that ends is a ring-3
session leader, they raise `SIGHUP` for the foreground group after the exit
transaction and its user-word writes are done, because raising a signal takes
the scheduler lock. The frame's `CS` tells a user process from a kernel
thread, since both carry a session id. There is one console and no
controlling-terminal association, so every session leader's exit hangs the
console up, not only the session that owns it — the honest simplification
this port can support.

`execve` streams the whole file into a heap buffer (`fs64_load_image`, so the
page cache's 32-page bound does not apply), runs `elf64_load`, and
`task64_exec` releases the caller's old space — aliased
shared frames survive, as they do at exit — clears the mapping table and
resets the anonymous window before switching CR3. `argv` and `envp` are
captured first, while the old space is still current: each string is copied
out in page-sized chunks (one page-table walk per page) into an 8-entry,
128-byte-per-string, 768-byte-total kernel buffer, and a longer vector is
`-E2BIG` rather than truncated. Once the new space exists, its stack gets
`argc`, `argv[]`, `NULL`, `envp[]`, `NULL` and the Linux auxiliary vector
(`AT_PHDR`/`AT_PHENT`/`AT_PHNUM`, `AT_PAGESZ`, `AT_BASE`, `AT_FLAGS`,
`AT_ENTRY`, the identity words, `AT_SECURE`, `AT_RANDOM`, `AT_EXECFN`,
`AT_HWCAP`, `AT_NULL`), and the task is resumed at the new entry with that
stack and zeroed registers. The kernel's own `/INIT.ELF` launch calls the same
builder (`sys64_build_init_stack`) instead of hand-writing a smaller stack, so
the first ring-3 program sees the same vector `execve` would give it.
Descriptors survive execve because there is no `O_CLOEXEC`. A failed call
returns `-ENOENT`, `-ENOEXEC`, `-EIO`, `-E2BIG`, `-EFAULT` or `-ENOMEM` and
leaves the caller running unchanged. Execve from a thread is allowed and
follows Linux: every other task of the group is marked `DONE` first, the
caller takes the mapping records, bump pointer, break and `cwd` over from the
space owner, becomes the group id, and is reparented to the old leader's
parent so the reaper is still the process that created the group. Only a
live task outside the group sharing the space makes this impossible; that
case is refused before anything changes and the caller keeps running. The old
image's tid word and futex address are cleared too, so a later exit cannot
write into a word the new program happens to have at the same address.

Threads are tasks that share one address space. `task64.c` gives each slot a
`space_owner`, so exactly one slot owns the PML4, the mapping records and the
anonymous bump pointer while `space_refs[owner]` counts the live users. A
thread's `sched64_space` is the owner's, `mmap` reserves from the owner's bump
pointer (so two threads never get the same range), and `munmap` edits the
owner's records. The space is released once, when the last user is reaped; if
the owner dies while a thread still runs, the records and the bump pointer
move to that thread so a later `munmap` or the final exit still sees them.

Per-thread state that is not part of the address space lives in the task slot:
each task carries a user `fs_base` and `gs_base`. `arch_prctl` (158) reads and
writes them, `switch_to` reloads `IA32_FS_BASE` and `IA32_KERNEL_GS_BASE` from
the incoming task, `fork` and `clone` copy the parent's values, and `execve`
clears both so a new image starts with no thread pointer. These are
deliberately *not* routed through `space_owner`: two threads share a space but
each has its own thread-local block.

`clone` requires `CLONE_VM` and a 16-byte aligned child stack inside the user
half; without `CLONE_VM` it falls back to `sched64_fork`, so a caller that
asks for a process still gets one. `CLONE_FS`, `CLONE_FILES`, `CLONE_SIGHAND`,
`CLONE_THREAD`, `CLONE_SYSVSEM`, `CLONE_PARENT_SETTID`, `CLONE_CHILD_SETTID`,
`CLONE_CHILD_CLEARTID`, `CLONE_SETTLS` and the Haku-only `CLONE_DETACH` are
accepted and everything else is
`-EINVAL` rather than ignored, so a caller never believes it got a feature the
kernel does not implement. `CLONE_SETTLS` makes the fifth argument the child's
FS base (the SysV thread pointer) after checking it is inside the user half;
GS is left alone, because a Windows-style TEB is a library choice and
`user/lib64` installs it with `arch_prctl(ARCH_SET_GS)` in the child's entry
trampoline. The child resumes right after the `SYSCALL` with `RAX=0`
and the requested stack, keeps the creator as its parent (so `wait4(tid)`
reaps it), and with `CLONE_THREAD` keeps the creator's `tgid`: `getpid`
returns the thread group's id while `gettid` returns the task's own, and
`getppid` answers with the group leader's parent. `CLONE_FILES` makes the
descriptor table shared: `fs64.c` marks one slot as the table's owner with a
user count, every descriptor call resolves through it, and only the last user
closes the descriptions. Without `CLONE_FILES` the child gets a private copy
of the table, with the same descriptions and therefore the same offsets.

`CLONE_DETACH` (0x40000000) is valid only together with `CLONE_THREAD`. The
task then has no joiner: when it exits, the CPU that ran it finalizes the slot
in `reap_pending_detached` — called at the top of the tick, of `sched64_yield`
and of `switch_away`, before the scheduler lock — so no waitable zombie is
left behind. A detached task is skipped by `wait4` and by the parent's
reaping scan, and `kill(tid, 0)` reports `ESRCH` once the slot is `UNUSED`.

The two child-tid flags use the fourth argument and are what make a join
possible. `CLONE_CHILD_SETTID` writes the child's tid into that word in the
child's own space before the child can run; a `fork`-style clone gets a copy
of the parent's pages, which is why the write happens after the space exists
and not in the caller's. `CLONE_CHILD_CLEARTID` remembers the address, and
the exit path zeroes it and wakes one futex waiter after the status is
published. Both are honoured with or without `CLONE_VM`, matching the i386
port. A detached thread still sets and clears the word if the caller asked
for it, so a library that wants the wake and not the waitable task can have
both.

Robust futexes use `set_robust_list` (273) and `get_robust_list` (274): the
head must be 8-byte aligned inside the user half and the length is the
24-byte `struct robust_list_head`. The exit path walks the list before the
address space goes away, bounded by 64 nodes, and for every futex word whose
owner is the dying task writes `(word & FUTEX_WAITERS) | FUTEX_OWNER_DIED`
and wakes one waiter. A cycle or a wild pointer costs at most the budget —
each node is read with the same validated user-copy helper as a syscall.

`futex` implements `FUTEX_WAIT` and `FUTEX_WAKE`, with `FUTEX_PRIVATE_FLAG`
accepted because there is one address space per check, and the op is the low
seven bits. `WAIT` reads the word through the page-table validator and
compares it with the expected value: a mismatch is `-EAGAIN`, not a sleep
that misses the wake. A match moves the task to `K64_TASK_WAIT` with its
syscall frame saved and `RAX=0`, so a wake resumes it as if the call had
returned; the round-robin scan skips `WAIT`. The lost-wakeup window between
that read and the park is closed by rechecking the word under the scheduler
lock (`sched64_park_until` with a `futex_word_changed` hook): the waker
writes the word before it takes the same lock, so either the recheck sees the
new value and the task never sleeps, or the wake finds it parked. A task
already marked `DONE` by a peer does not park at all; it switches away
instead, so `exit_group`, an exec from a thread or a group signal cannot
resurrect it. `WAKE` makes at most `count` waiters on the same address
runnable again and answers how many it woke. There is no timeout and no
priority inheritance, and a wait that leaves nothing runnable prints
`HAKU64-TASK-HALT: every task is parked` and halts instead of spinning.
`exit` (60) ends only the calling task, which is what a thread wants;
`exit_group` (231) marks every other task with the same `tgid` `DONE` under
the scheduler lock — nudging a peer on another CPU to reschedule — and then
exits the caller through the ordinary path, so reaping stays the single
cleanup point.

`clock_gettime` reports `CLOCK_MONOTONIC` as time since boot and
`CLOCK_REALTIME` as the CMOS RTC epoch sampled once at boot plus the ticks
elapsed since that sample; when the RTC cannot be read it falls back to
monotonic time. `nanosleep` rounds the request up to whole timer ticks and
then waits with interrupts enabled, the same way `wait4` does, so other
READY tasks run during the sleep; there is no sleep queue, the waiter stays
the current task and is simply resumed. A pending signal that is not blocked
ends the sleep with `-EINTR` and writes the time still left, so a caller can
restart the call. `poll` and `select` answer from the
descriptor table instead of wait queues: the console is always readable and
writable, a file is readable while its position is below the size, and a
positive timeout is spent in tick slices; a `poll` on a pipe waits for the peer
to move data (or for the timeout), while an infinite `select` with nothing
ready returns 0 rather than blocking. `wait4`, `nanosleep` and `poll` also
return `-EINTR` for a pending signal. Symlinks live on the RAM root only:
`fs64_resolve_links` expands a final link (eight hops, absolute targets may
cross onto the FAT volume) for `open`, `stat` and `execve`, while `lstat`,
`statx(AT_SYMLINK_NOFOLLOW)` and `readlink` describe the link itself.

The 64-bit path now has an ELF64 loader, a FAT12 data disk at `/disk`, a RAM
initramfs root at `/`, procfs at `/proc`, a `/dev` with `null`, `zero`,
`console` and module-registered devices, a module filesystem at `/rom`, the
syscall table, a module loader with device and filesystem registration, and a
user C library (`user/lib64`) with `/INIT.ELF` as the first real ring-3
program. Its console now has a canonical line discipline and the kernel-log
latch, and it runs a static x86-64 musl busybox as the interactive shell
(`python build.py shell`), with the full applet layout through RAM-root
symlinks and a standard 16-colour SGR console on both ports.
[The roadmap](../ROADMAP.md) lists the remaining stages. The 64-bit sources
are excluded from the 32-bit link line, so both targets build from one tree.

`kernel/arch/x86_64/elf/elf64.c` follows the 32-bit loader's rules — validate
the whole image before mapping, accept only static `ET_EXEC`, require
readable `PT_LOAD` segments that are not both writable and executable, refuse
segments whose offset is not congruent with their address, and name the first
reason a file was rejected. It maps each segment into a fresh
`paging64_create_space` space, zero-filling the pages the file does not cover,
then allocates a four-page stack ending one page below the top of PML4 slot
1; the gap between the stack and the image is unmapped, so a runaway stack
faults instead of overwriting code. Images must load above
`0x0000008000010000`, which keeps the first 64 KiB of the slot unmapped. The
loader accepts at most 384 pages (1.5 MiB) per image including the four-page
stack, which is enough for a static musl binary; its frame list lives on the
kernel stack (3 KiB), so the freestanding link also supplies `__chkstk`.
Alpine's static busybox is a non-PIE `ET_EXEC` linked at 0x400000 and has no
relocation records, so moving it would break its absolute immediates. Each
new space therefore owns a private copy of the kernel's slot-0 page tables and
the loader accepts a second, 4-8 MiB legacy image window: a 2 MiB identity
leaf there is split into 4 KiB user pages, with `U/S=1` at every level while
the kernel's own leaves stay supervisor-only. There is no `AT_PHDR` because nothing walks it — only the `execve` hand-off
builds an auxiliary vector, with `AT_PAGESZ`, `AT_ENTRY` and `AT_NULL` — and
the loader records the page-aligned start of the first writable segment so the
self-test can read it back.

The test executable is `kernel/arch/x86_64/user/ring3_elf64.asm`: a flat
`[BITS 64]` program that writes `ELF64` through `SYSCALL`, proves the
`SYSRET` return by reaching a second write (`HAKU64-SYSCALL64-OK`), exercises
the six-argument syscall ABI (`writev`, `getpid`, `CLOCK_MONOTONIC` and
`CLOCK_REALTIME`, anonymous `mmap`/`munmap`, `MAP_FIXED` placement,
`MAP_SHARED|MAP_ANONYMOUS`, and the `EBADF`/`EFAULT`/`ENOSYS`/`EINVAL` error
paths over `INT 0x80`), reads `/HELLO.TXT` and prints the bytes it read
(`HAKU64-FILE-OK`), maps that file privately and checks a store does not
reach the file, maps it shared and checks the store does, maps
`/PATTERN.BIN` at a page offset and compares it with a `read` of the same
range, creates `/TMP`, writes `/TMP/NOTE.TXT`, reads it back before and after
`close` (`HAKU64-DISK-OK`), resolves `/TMP/../HELLO.TXT` and `/./HELLO.TXT`,
then maps a shared anonymous page, forks, and requires the child to see the
parent's word and the parent to see the child's store after `wait4`
(`HAKU64-FORK-OK`). It then reads `/HELLO.TXT` through one descriptor and its
`dup` to prove both share an offset, `dup2`s the descriptor onto 9 and reads
past a `close`, and writes `HAKU64-DUP-OK` through a `dup` of the console
(`HAKU64-DUP-OK`); `nanosleep` must move `CLOCK_MONOTONIC` forward by at
least the 10 ms requested, and a nanosecond field of 1e9 is `-EINVAL`. It then
forks again and the child first `execve`s a missing path, which must return
`-ENOENT` with the child still running, and then `/disk/USER.ELF` with
`argv = {"/disk/USER.ELF", "alpha", "beta"}` and `envp = {"A=1"}`. The exec'd
program, `kernel/arch/x86_64/user/exec_elf64.asm`, walks that stack image
([rsp] argc, then argv, NULL, envp, NULL, auxv), prints
`HAKU64-EXEC-PROG` and `HAKU64-EXEC-ARGS`, and exits 42; the parent requires
status 42 and then prints `HAKU64-EXEC-OK`. The image carries 188 KiB of
filler and a marker after it, so the program also prints `HAKU64-EXEC-LARGE`
from its last page: the file is larger than a page-cache slot, which proves
the streaming loader read and mapped all of it. `USER.ELF` is seeded on the
FAT12 volume by `build.py` and is not part of the kernel image or the
initramfs, so the four markers
prove the program came off the disk, that `execve` replaced the child's
address space, and that the argument vector landed where a startup stub reads
it. The test forks once more and execs `/disk/BUSYBOX` with
`argv = {"busybox", "echo", "HAKU64-BUSYBOX-OK"}`. `argv[0]` is lowercase
even though FAT12 uppercases the file name, because busybox dispatches
applets from the basename of `argv[0]`. The marker is printed by the real
musl runtime from ring 3, which proves the startup syscall sweep, the legacy
image window and the 1 MiB FAT12 read all work together. The `shell` image
takes the same executable but starts it from the kernel instead: a one-line
`/disk/INIT.CMD` is tokenised into `sh -c "…"`, `fs64_load_image()` streams
busybox into the heap, `elf64_load()` maps it at `0x400000`, and
`sys64_build_command_stack()` gives it the same argv/envp/auxv image
`execve()` would build. Its 20-page stack covers the 64 KiB probe musl's
`ash` makes at start-up. `HAKU64-INIT-OK` marks the handover, and from there
the shell is an ordinary ring-3 task on the console. The library test next
maps a two-page thread stack, `clone`s a thread with
`CLONE_VM|CLONE_FILES|CLONE_SIGHAND|CLONE_THREAD`, sleeps in
`futex(FUTEX_WAIT)` on a word in the shared BSS, and requires the thread to
have bumped that word with `lock inc`, stored its `gettid` and `getpid`
(equal to the parent's), and `dup2`d the console onto 9 in the shared
descriptor table — the parent proves the last one by writing through 9 and
printing `HAKU64-THREAD-OK` — before `wait4(tid)` reaps it with status 7.
Then it walks the rest of the ported table, forty-seven steps numbered 71-117:
`stat`/`fstat`/`statx` against `/HELLO.TXT` (size and `S_IFREG`),
`chdir("/TMP")` with `getcwd` reporting the canonical path and a relative
`NOTE.TXT` open, `openat(AT_FDCWD, ...)`, `mkdirat`/`O_DIRECTORY`/
`getdents64` on an empty directory followed by `unlinkat(AT_REMOVEDIR)`,
create/write/`ftruncate`/`truncate`/`renameat`/`stat`-gone/`unlinkat` on a
relative name, `getdents64` on the non-empty `/TMP` (a 32-byte record typed
`DT_REG`), `chdir("/")`, `uname`, `gettimeofday`, `times`, `getrlimit` and
`clock_getres`, `prctl(PR_SET_NAME)`/`PR_GET_NAME`, two differing
`getrandom` words, `brk(0)` then a two-page grow with a store, `mprotect`,
and a shrink back, `poll(POLLOUT)` on the console, `select` on fd 0, a
`sched_yield`, and `dup3(1, 10)` plus `fcntl(F_GETFD)`/`F_GETFL`, printing
`HAKU64-PORT-OK`. It then prints `HAKU64-ABI-OK`, stores a magic word in
its BSS page and exits with status 0; every failure exits with the number of
the step that failed, which is what `HAKU64-ELF-RUN-FAIL: exit=` reports.
`tools/mkelf64.py` wraps the flat binary in an
`ET_EXEC`/`EM_X86_64` image with an RX `PT_LOAD` at `0x0000008000400000` and a
zero-filesz RW segment one page above it; `user64_image.asm` embeds the result
in `.rdata`, which `tools/pe2bin.py` copies into the kernel image. The boot
test first feeds `elf64_load` six malformed copies (wrong class, wrong
machine, W+X, bad entry, offset past the file, truncated header) and requires
a reason for each, then loads the valid image, checks that the BSS page is
zero, and runs it as a user task. The magic word (`0x48414B55`) can only be
there if ring 3 reached the store, and the boot test also requires exit
status 0 and the mmap bump pointer to have advanced, so `HAKU64-ELF-RUN-OK`
proves execution rather than a successful mapping.

Physical layout on the 64-bit path: `0–2 MiB` firmware, boot stages, kernel
image and the boot page tables; `2–16 MiB` boot allocations (page tables,
frame bitmaps); `16–24 MiB` kernel heap. A machine needs at least 32 MiB.

### Interrupts (IDT)

`kernel/arch/x86/kernel/isr.asm` builds a uniform stack frame for all 256
vectors (dummy error code where the CPU pushes none), saves all data segments,
and calls into C. `kernel/arch/x86/kernel/idt.c`
installs 32 exception gates (0–31), 16 IRQ gates (32–47, used once the
8259 is remapped) and a catch-all for 48–255 that reports instead of
triple-faulting. The syscall gate at vector 128 is DPL 3; all other gates
remain ring-0-only. All are interrupt gates, so handlers run with IF clear.
The boot proves the exception path with an `INT3` self-test.

### SMP: ACPI, the local APIC and application processors

SMP bring-up is staged, and stages A through D are implemented on both
kernels: they discover the machine's processors, enable the local APIC, start
every application processor, give it its own descriptor table, TSS and the
shared IDT, and then let it schedule tasks of its own. Stages A and B are the
bring-up itself, stage C is the shared state a second CPU needs (atomic
spinlocks and per-CPU descriptor tables), and stage D gives every CPU a
private scheduler state block, its own tick and its own idle task, so two
CPUs run two tasks at the same time. Section "Per-CPU scheduling" below
describes stage D and how the two ports reach the same state.

Three pieces are shared by both builds:

- `kernel/drivers/acpi.c` finds the RSDP (extended BIOS data area, then the
  `0xE0000–0xFFFFF` firmware window), follows the RSDT or XSDT, and parses the
  MADT's local-APIC (type 0), x2APIC (type 9) and MMIO-override (type 5)
  entries. AML and the ACPI interpreter are not implemented, and neither is
  anything else the kernel does not need at boot. All walks are bounded by the
  tables' own lengths and small hard caps.
- `kernel/drivers/apic.c` drives the xAPIC register page: it enables the unit
  through `SVR`, sets `TPR` to zero, masks every LVT input except LINT0, and
  sends INIT/SIPI IPIs. LINT0 is programmed for ExtINT, which is what keeps
  the 8259 PIC usable after the APIC is enabled — with the unit on, the PIC's
  output reaches the CPU through LINT0, and leaving that input masked would
  silently lose every hardware interrupt.
- A per-architecture hook maps ACPI tables and the APIC page, because each
  build reaches physical memory differently.

The 32-bit build (`kernel/arch/x86/kernel/smp.c`) copies
`ap_trampoline.asm` to physical `0x8000` (dead stage-2 space, inside the
identity map and the vector the SIPI names), passes the kernel page directory,
a direct-mapped stack, the CPU index and the C entry point in a four-word
parameter block at `0x8F00`, then performs INIT-SIPI-SIPI. The trampoline
takes the AP from real mode to protected mode, loads CR3, enables paging and
calls `smp_ap_entry`. The local APIC is identity mapped at `0xFEE00000`
(page-directory entry 1019) and that entry is copied into every process
directory, so an interrupt or IPI never depends on which CR3 is loaded.
ACPI tables are read through a two-page scratch window at `0xFF000000`.

The x86-64 build (`kernel/arch/x86_64/kernel/smp64.c`) uses
`ap_trampoline64.asm`, which walks an AP through protected mode with PAE,
sets `EFER.LME|NXE`, enables paging and far-jumps into a 64-bit code segment.
It reuses the BSP's PML4, so no page tables are built on the AP. The APIC page
lives in its own uncached PML4 slot (`K64_LAPIC_VIRT`, PCD+PWT) and is copied
into every per-process PML4; ACPI tables are read through a separate window in
slot 384, and the VBE framebuffer at `K64_FB_VIRT` (slot 496, 4 MiB, uncached,
also copied into every PML4 because a `write()` paints on the caller's CR3).
The three windows are why the 64-bit identity-mapped probe used by the
exception self-test lives in slot 416.

`python build.py headless --arch=i386` and `python build.py headless` both boot
with two CPUs by default (both take `--smp=N`) and assert
`SMP-OK cpus=2`/`SMP-AP-OK cpu=1` and `HAKU64-SMP-OK: cpus=2`/
`HAKU64-SMP-AP-OK cpu=1` respectively.

#### Stage C: state a second CPU can share

Three things had to change before an AP could do anything beyond parking.

- **Atomic spinlocks.** `spin_lock` and `spin_lock_irqsave` now acquire with
  `xchg`, which is implicitly locked with a memory operand, so two CPUs
  entering together cannot both see a free lock. `spin_unlock` is a plain
  store: x86 does not move earlier stores past a later one, so the critical
  section is visible before the lock is released. The poll before each retry
  is an ordinary volatile read plus a `pause` hint; a stale value costs a
  spin, never the lock. The x86-64 build uses the same exchange through
  `cpu_atomic_exchange64`, which also backs its disk mutex. `cli` is still
  what protects the interrupt-save variant, but it is no longer what makes
  the acquisition atomic — on one CPU that was enough, on two it was not.
- **Per-CPU GDT/TSS.** A TSS is a single object, so each CPU needs its own, and
  the 32-bit build cannot put one behind the same table without a private
  copy. `gdt_init_ap(cpu, stack_top)` fills, loads and `LTR`s a private table
  with flat ring-0/ring-3 descriptors and the same selector values, then
  `tss.rsp0` (`esp0` on 32-bit) points at that CPU's kernel stack. Both
  tables describe identical segments, so the cached CS/SS stay valid and
  `gdt_load` does not reload them. The x86-64 build allocates the table, TSS
  and two IST stacks with the frame allocator *on the BSP*, before the AP is
  released, and the AP only executes `LGDT`/`LTR`, reached through the shared
  physmap. The allocator itself became cross-CPU safe in stage D; building
  the table early keeps the AP's first instructions to "load what already
  exists" and avoids the question of which CPU owns a half-built TSS.
- **AP IDT.** An AP starts with `IDTR` zero, so its first exception would be a
  triple fault. Both builds load the shared table on the AP right after the
  new descriptor table.

The headless runs then prove both halves. Each CPU increments a plain
(non-atomic) counter 50 000 times under the spinlock, so the expected total is
`50000 * cpu_count`; a missing lock loses updates and the sum comes out short.
The reported TSS stack is checked against the frame the BSP allocated for that
CPU. Markers: `SMP-LOCK-OK counter=100000 expected=100000` and
`SMP-AP-GDT-OK cpu=1 esp0=…` on 32-bit; `HAKU64-SMP-LOCK-OK` and
`HAKU64-SMP-AP-GDT-OK … rsp0=…` on x86-64. The AP sets `online` before its
loop, so the BSP runs its share while the AP is still working and the two
loops overlap.

What is *not* shared, even in stage C: the scheduler's current-task pointer,
its run-state bitmap and its tick counters were one set of globals, the timer
ran on the BSP, and nothing dispatched a task to an AP. Those are stage D.

#### Stage D: per-CPU scheduling

Stage D is what turns "an AP that runs C code" into "a CPU that runs tasks".
Both ports implement it: the state is the same shape, and how a CPU reaches it
is what differs.

- **The per-CPU block.** Each CPU owns one 128-byte block: a self pointer, the
  ring-0 stack pointer, the index and APIC id, the current task, an online
  flag, tick and switch counters, the address space this CPU has in CR3, and
  the shootdown sequence numbers. Blocks are cache-line aligned so `ticks` on
  one CPU never invalidates a neighbour's line. On x86-64
  (`kernel/arch/x86_64/kernel/percpu64.c`) `IA32_GS_BASE` points at it, so
  `k64_cpu()` is one instruction (`mov rax, [gs:0]`); the two offsets the
  assembly hardcodes (`rsp0` at 8, `user_rsp` at 16) are checked against the
  compiler's layout at boot. On 32-bit (`kernel/arch/x86/kernel/percpu.c`) the
  block is reached through GDT entry 7 (`CPU_GS`, selector `0x38`), so
  `percpu_self()` is `mov eax, gs:[0]` (`65 A1 00 00 00 00`) and FS keeps
  carrying the user thread pointer for `set_thread_area`. The 32-bit linker
  runs at `/ALIGN:16`, which rejects a 64-byte alignment in `.data`, so the
  blocks are declared 16-byte aligned and rounded up to a cache line when the
  first one is installed.
- **Keeping GS on the block.** On x86-64 the invariant is: in ring 0
  `GS.base` is the block and `IA32_KERNEL_GS_BASE` holds the task's user GS
  base (zero for a kernel task); in ring 3 it is the other way round, so
  `gs:[...]` names the per-CPU block in the kernel and the task's TEB in user
  space. The interrupt stub swaps iff the interrupted CS says
  ring 3, the resume path swaps iff the frame it is about to `IRETQ` says ring
  3, and the syscall entry swaps unconditionally because it is only ever
  entered from ring 3. `gdt64_load` deliberately does not reload FS or GS.
  32-bit has no SWAPGS: a segment's base is a GDT entry, so the per-CPU base
  is installed once by `gdt_init`/`gdt_init_ap` and never changes while the
  CPU is in ring 0. `gdt_load` does reload `GS=0x38` after the flat selectors,
  because `mov gs, ax` would reset the base to zero. `SAVE_SEGMENTS` reloads
  `0x38` only for a frame whose saved CS has ring-3 privilege, so an
  interrupt that arrived in ring 0 keeps the base, and a kernel task's
  synthetic frame stores `CPU_GS` rather than `KERNEL_DS` so resuming it does
  not clear the base either. Ring 3 loads `GS=USER_DS` (base 0), so a
  userland `gs:[off]` would fault instead of reaching kernel state.
- **Interrupt-owning spin locks.** `spin64_lock`/`spin_lock_irqsave` save the
  flags word, disable interrupts and then claim the word with a locked
  exchange; the unlock releases it and restores the caller's flags. Combined
  take-then-mask is the point: a lock taken with IF on and a tick arriving
  between the test and the store would let the interrupted critical section
  re-enter itself on the same CPU. The frame allocator, the heap, the TLB
  round and the disk mutex all use this lock, so a lock is never held across
  a blocking wait. The 32-bit scheduler adds one more, `sched_lock`, for the
  transitions that two CPUs really share — reserving a slot, releasing a
  reaped slot, publishing a kernel task — while the hot path (pick the next
  task, flip RUNNABLE/BLOCKED) stays on the per-CPU side, protected by that
  CPU's interrupt flag alone, because a task only ever runs on its own CPU.
- **Pinned tasks.** A task records the CPU it may run on at creation and is
  never migrated, which is why the per-CPU run state is a scan of the task
  table filtered by that field rather than a shared run queue. Nothing has to
  be consistent across CPUs to pick the next task: each CPU walks its own
  subset, and `current`, the round-robin cursor and the switch counter live in
  the block.
- **Every CPU gets an idle task.** The BSP keeps the original boot-context
  idle; each AP is handed one that halts in a loop, so a CPU with no ready
  task always has a valid frame to switch to and never needs a "nothing to
  run" special case. APs come up parked with interrupts off and spin on a
  release flag; on x86-64 the BSP builds the idle task *after* `sched64_init`,
  then sets the flag, and the AP adopts the task and `IRETQ`s into it. On
  32-bit the idle context is a per-CPU record (`idle_tasks[cpu]`, laid out like
  any other task) that `scheduler_prepare_ap` builds before the release; the
  AP's `scheduler_start_ap` sets its own `current` to the idle index, points
  the TSS at that stack, starts its LAPIC timer and `iret`s into the loop.
  The 32-bit process table is a fixed-size array (eight slots), so the boot
  test's kernel workers do not stay resident: `scheduler_kernel_exit` marks
  the slot `TASK_REAP_PENDING`, the AP's next tick switches it to idle, and the
  BSP's `scheduler_join_kernel` frees the slot once no CPU is standing on it.
  The boot AP probe is the one exception: it keeps its exit status for the
  bootstrap processor to read, then the handshake frees the whole slot before
  PID 1 starts waiting for children.
- **A timer per CPU.** IRQ0 on the BSP stays the wall clock, but an AP does
  not receive it, so each CPU programs its own local APIC timer. The divisor
  is calibrated once on the BSP against the PIT (mask the LAPIC timer, wait
  100 ms of PIT ticks, divide), with a fixed fallback if the measurement looks
  impossible. The APs' tick therefore has the same period as the BSP's without
  a second clock source. On 32-bit the BSP's scheduler tick is still IRQ0 from
  the 8259, and only the APs use the LAPIC.
- **Cross-CPU wake-ups and TLB coherence.** Two new IDT vectors carry the
  work on both ports: `0x40` is the per-CPU timer, `0x41` asks a CPU to
  reschedule (a kill, a signal or a futex wake that made a task runnable
  elsewhere) and `0x42` is a TLB shootdown. A page-table edit only
  invalidates the editing CPU, so `paging64_map_space`, `protect_space`,
  `unmap_space` and the copy-on-write break call
  `smp64_tlb_shootdown(space)` on x86-64, and the 32-bit `paging_map`/
  `paging_protect`/`paging_unmap` paths call `smp_tlb_shootdown` through
  `paging_space_changed`. The shootdown arms the target CPUs' slots before
  sending any IPI, waits a bounded number of spins for the acknowledgements,
  and counts timeouts rather than ignoring them. Because neither port uses
  PCIDs, a CPU only holds stale entries for a space it has had loaded, so the
  shootdown targets only CPUs whose `active_space` matches and a space nobody
  else runs costs no IPI at all.
- **Releasing an address space** (`paging64_destroy_space`) still does not
  shoot down: it runs after the last task using that space has been reaped, so
  no CR3 names it, and a shootdown could not help because the frames about to
  be freed are the page tables a stale entry would point at.
- **Housekeeping stays on one CPU.** On 32-bit, reaping a slot, re-scanning
  wait queues and the post-user FS check (`fs_error_self_test`) run from CPU
  0's tick and idle loop: the console writer has no lock of its own and only
  the BSP edits user page tables, so doing that work in one place keeps the
  diagnostics and the address-space teardown single-threaded. Sleepers are
  the exception — a task pinned to an AP can park in `nanosleep`, so every
  CPU's timer calls `wake_expired_sleepers()` for its own deadline scan.

Both builds are checked with the same three shapes. `python build.py headless`
boots two CPUs by default and asserts `HAKU64-PERCPU-OK`,
`HAKU64-SMP-SCHED-OK: cpus=2 workers=1` and
`HAKU64-SMP-TLB-OK: targets=1 flushes=1 timeouts=0`;
`python build.py headless --arch=i386` asserts the same three moments as
`PERCPU-OK`, `SMP-PERCPU-OK`, `SMP-SCHED-OK: cpus=2 workers=1` and
`SMP-TLB-OK: targets=1 flushes=1 timeouts=0`. `--smp=4` moves the markers to
`cpus=4 workers=3 targets=3` on both (the 32-bit table is why its ceiling is
four CPUs), and `--smp=1` skips the two scheduling tests with an explicit
`…-SKIP: uniprocessor` plus `…AP-SKIP` from the user probe. The scheduling
test pins one worker per AP and waits for every worker's counter, which can
only advance if that AP dispatched from the shared task table; the AP probe
adds `HAKU64-AP-RUN-OK: cpu=1` and `AP-RUN-OK: cpu=1` with its TLS, signal,
sleep and exit markers.

Stage D also covers ring 3: one libc-linked probe is placed on CPU 1 before
PID 1 starts, so every syscall it makes goes through that AP's current task,
TSS, FS base and APIC timer. On x86-64 the AP gets its own private copy of the
kernel's slot-0 page tables, which is what lets a non-PIE `ET_EXEC` such as
musl busybox keep its absolute addresses; the same path loads `AP64.ELF`. On
32-bit the probe is a separate ELF with its own user page directory — the
kernel activates the pinned task's CR3 and FS base on every switch, on either
CPU — and the AP's syscall entry, signal frame and sleeper wake-up all work
without the BSP.

What it does *not* do: there is no load balancing or migration (affinity is
fixed at creation), no PCID/ASID tagging, and a task preempted on one CPU and
resumed on another is not a supported pattern. The fork/exec concurrency tests
still drive the bootstrap processor; the AP probe is a single pinned task that
exits before PID 1 begins.

### Haku modules

A Haku module is loadable ring-0 code in a flat, self-describing container, not
an ELF or COFF object. The kernel has no object-file writer and does not learn
one: the host tool `tools/mkhakumod.py` reads the relocatable objects a
compiler emits, lays the allocatable sections out back to back, records the BSS
size and the entry/exit offsets, and reduces the relocations to records the
loader can apply. The `.hkm` layout (a 72-byte header followed by the image,
the relocation records and a string table) is documented in
`kernel/module/haku_module.h`; the kernel never reads an object header. The
header's version field names the architecture — 1 is i386, 2 is x86-64 — so an
image packed for one kernel is refused by the other instead of being relocated
with the wrong arithmetic.

The host tool accepts two object formats and two architectures. A NASM
`-f elf32` object is packed on its own and keeps the ELF addend convention. A
COFF object may be given together with others, and the tool links them:
`IMAGE_REL_I386_DIR32`/`REL32` (or the amd64 `ADDR64`, `ADDR32`, `REL32` and
`DIR64`) become container relocations, a symbol defined in the image resolves
to its section offset, an undefined one becomes a kernel import with one C
decoration underscore removed on i386, two `COMDAT SELECT_ANY` definitions fold
into the first, and sections the entry and exit hooks cannot reach are dropped.
For amd64 the tool also drops `.pdata`/`.xdata` (the kernel does no SEH
unwinding). The reachability pass is what keeps a C module small: it links one
library object and ships only the helpers it actually calls.

Four relocation types exist, each storing one 32-bit word. On i386, `R_386_32`
computes `S + A` and `R_386_PC32` computes `S + A - P`; on x86-64, `R_64_ABS`
and `R_64_PC32` do the same arithmetic on 64-bit addresses and store the low
half. The latter is safe because every address the kernel can hand a module —
the image from the heap, the kernel text and the exports — is below 4 GiB, and
an amd64 pointer is packed as its low half with a zero upper half. `P` is the
runtime address of the relocated word. The symbol is either an offset into the
string table — resolved against the kernel's export table — or
`HAKU_MODULE_SYM_BASE` (`0xFFFFFFFE`), which means "S is the module load base"
and carries the section-relative target in the addend. A module links only
against the kernel's export table; the lookup is a linear scan over eleven
entries, so loading is `O(relocations × exports)` with both bounded by
constants. The exports are six utilities (`haku_module_log`,
`haku_module_log_dec`, `haku_module_log_hex`, `haku_module_ticks`,
`haku_module_alloc`, `haku_module_free`), three capability calls
(`haku_module_register_device`, `haku_module_register_fs`,
`haku_module_mount`), and two struct fillers (`haku_module_fill_stat`,
`haku_module_fill_dirent`) that keep the kernel's `vfs_stat_t` and
`vfs_dirent_t` layouts out of module code. Imported names have their own
48-byte bound (`HAKU_MODULE_SYMBOL_MAX`), because an export such as
`haku_module_register_device` is longer than a 24-byte module name.

The loader (`kernel/module/module.c`) validates every field against the file
size and the fixed limits (64 KiB image, 64 KiB BSS, 256 relocations, 4 KiB of
import names), allocates and zeroes `image + bss`, copies the image, applies
the relocations, and only then publishes the name. A four-slot table tracks
each module as `FREE`, `LOADING`, `LIVE`, or `UNLOADING`, and the transitions
run under `spin_lock_irqsave`, so a second load or unload of the same name
reports `-EBUSY` instead of racing the hooks. `init_module` runs the module's
`int haku_module_init(void)` after the slot is reserved, propagates a negative
return from the hook, and otherwise maps a non-zero return to `-EINVAL`.

The x86-64 loader (`kernel/arch/x86_64/kernel/module64.c`) applies the same
container rules with the version 2 check and the two 64-bit relocation forms.
It exports the same eleven symbols so one library serves both kernels.
Logging, ticks and the heap exist as on the 32-bit side;
`haku_module_register_device` publishes a character device in the 64-bit devfs
table and records the loading slot as its owner, so unload reports `-EBUSY`
while any descriptor still has it open and detaches the node before the image
is freed. `haku_module_register_fs` records a `vfs64_fs_ops_t` in a two-slot
backend table, `haku_module_mount` adds a `VFS64_MOUNT_MODULE` entry to the
mount table, and the two struct fillers translate the module's mode and type
values into the kernel's `vfs64_stat_t`/`vfs64_dirent_t` layouts. The lifecycle
is the same four-slot table, with the transitions under an atomic lock, and
`init_module`/`delete_module` copy the user buffer page by page through
`copy_from_user64` before the loader sees it.

#### Writing a module in C

`include/haku/module.h` is the whole public interface. It declares the eleven
services above, the typed device callbacks, and `haku_module_fs_ops_t`, which
mirrors `vfs_fs_ops_t` field for field; `module.c` refuses to build if the two
structures ever differ in size, and the headless C-filesystem test exercises
their field order. A module defines

```c
int haku_module_init(void);   /* required; 0 accepts the load */
void haku_module_exit(void);  /* optional; teardown after detach */
```

and nothing else is special: the packer finds the entry and exit by name.

A C module links `libhakumod`, which is `kernel/module/lib/module_lib.c` plus
`kernel/module/lib/runtime.asm`. The C half supplies `memset`, `memcpy`,
`memmove`, `strlen`, `strcmp` and the compiler's 64-bit helpers (`__allmul`,
`__aulldiv`, `__aullrem`, `__alldiv`, `__allrem`); the assembly half supplies
the `__chkstk`/`___chkstk_ms` stack probes and the `__allshl`/`__aullshr`/
`__allshr` shift helpers, whose calling convention (count in `cl`, value in
`edx:eax`) C cannot express. On i386 the 64-bit helpers are `__stdcall` and
carry an `__asm__` label so the symbol stays at the compiler's undecorated
name: the implicit call leaves its four argument words for the callee to pop,
and a cdecl definition would return with the stack sixteen bytes off. An asm
label on the *declaration* is what keeps `__aulldiv` from becoming
`_aulldiv@16`. None of the library is linked eagerly — the packer's
reachability pass drops every section the module does not call.

There is no libc and no floating-point library. On i386 the kernel does not
save x87 or SSE state across a task switch and never sets `CR4.OSFXSR`, so a
32-bit module must not touch either; the build passes
`-mno-sse -mno-sse2 -mno-mmx` to keep the compiler from doing it silently. On
x86-64, SSE2 is part of the ABI, so `sched64_init` enables the FPU and every
switch `FXSAVE`s/`FXRSTOR`s the task; compiler-emitted SSE2 is therefore safe,
but a module still has no math library and must not assume x87. Module code
runs in ring 0 on the calling task's kernel stack, which is two 4 KiB pages on
i386 and 16 KiB on x86-64, so frames stay small and a module never blocks,
sleeps, or spins waiting for another task. A module that needs a large buffer
takes it from `haku_module_alloc`, not from the stack.

CMake compiles the 32-bit modules with clang-cl's i686 triple:

```
clang-cl --target=i686-pc-windows-msvc /nologo /c /GS- /Zl /Os /Gy /W3
         -mno-sse -mno-sse2 -mno-mmx /Iinclude
```

and the x86-64 demo with the x64 triple and its own runtime:

```
clang-cl --target=x86_64-pc-windows-msvc /nologo /c /GS- /Zl /Os /Gy /W3
         /Iinclude /Ikernel\module /Ikernel\arch\x86_64\compat
nasm -f win64 kernel\module\lib\runtime64.asm -o build\x64_modruntime.obj
```

Each one is packed with the library objects:

```
python tools/mkhakumod.py build/mod_hello.obj build/modlib_module_lib.obj \
       build/modlib_runtime.obj build/HELLO.HKM --name HAKU-HELLO
python tools/mkhakumod.py build/x64_demo.obj build/x64_modlib.obj \
       build/x64_modruntime.obj build/X64MOD.HKM --name HAKU-X64
```

`/Gy` (one COMDAT per function) is required for the dead-code pass to be
useful; `/GS-` removes the security cookie, which would need a CRT; `/Zl`
keeps the default library out.

#### Capabilities owned by a module

A module is more than code: it can expose kernel functionality. There are two
capability kinds, and the module slot owns them. Both kernels implement both.
The two kinds are:

- a character device, registered in devfs and reached as `/dev/<name>`;
- a filesystem backend (`vfs_fs_ops_t`, which `haku_module_fs_ops_t` mirrors
  in the public header), mounted once at a non-root prefix.

Registration is only valid while that slot's init hook is running. The 32-bit
loader sets a single `module_api_owner` token around the hook, and the 64-bit
loader sets `module64_active`; the registration calls answer `-EPERM` from any
other context — including the module's own exit hook, which runs with no
token. Each slot may own at most one device and one filesystem, and may mount
that filesystem once. The root prefix is refused: a module adds a namespace
instead of replacing the boot one.

Unloading is ordered so freed module code is never reachable. `delete_module`
first detaches the mount, then unregisters the filesystem, then removes the
device. Each step checks its own liveness:

- `vfs_unmount` refuses the root, reports `-ENOENT` when no backend is mounted
  at the prefix, and reports `-EBUSY` while any open file description carries
  that mount's index. The slot keeps its index but is skipped by path
  resolution and reused by the next `vfs_mount`, so descriptors that were
  already open never observe a shifted index.
- `vfs_unregister_fs` reports `-EBUSY` while a mount still points at the
  `vfs_fs_ops_t` and only then compacts the backend table (`VFS_MAX_FS` is 8,
  up from 4, so a module filesystem fits).
- `devfs_unregister_device` reports `-EBUSY` while a descriptor is open on the
  device. The devfs table has six built-in slots plus four module slots, and
  each slot carries an `opens` refcount; a module name is copied into kernel
  storage because the module image is freed at unload. The 64-bit equivalent
  (`vfs64_dev_register`) has three built-in devices and four module slots; the
  same open count makes `module64_unload` return `-EBUSY`, and a successful
  unload detaches every device owned by that slot before the image is freed.
- `vfs64_fs_remove_owner` detaches every mount that backend owns. A mount
  entry carries `owner` (the module slot) and `opens` (live descriptions, not
  descriptors: `dup` and `fork` share one), so `vfs64_fs_owner_busy` makes
  `delete_module` answer `-EBUSY` until the last descriptor on `/rom` closes.

If any of those checks fails, `delete_module` restores `MODULE_LIVE` and
returns the error, leaving the module fully usable; closing the last descriptor
makes the next unload succeed. A failing init hook gets the same teardown, and
if a concurrent open pins the fresh resource the module stays `LIVE` and
`init_module` reports `-EBUSY` rather than freeing an image that is still in
use.

The CMake graph packs three modules for the 32-bit image and installs them in
both the initramfs and the FAT12 seed disk:

- `MODULE.HKM` from the NASM object `haku_demo.asm` keeps the ELF32 host path
  alive and proves relocation and logging
  (`HAKU-MODULE-OK`/`HAKU-MODULE-EXIT`);
- `HELLO.HKM` from `hello.c` is a C device module: it registers `/dev/hello`, a
  read-only character device that returns `hello from a haku module\n`
  (`HELLO-MODULE-OK`), and before that it checks the runtime it is linked with
  — the string routines and the 64-bit multiply, divide and remainder helpers,
  against volatile operands the optimizer cannot fold — so a broken helper
  fails the load instead of corrupting a read later (`HELLO-LIB-OK`);
- `ROMFS.HKM` from `romfs.c` is a C filesystem backend that registers a
  read-only filesystem and mounts it at `/rom` with `README` and `VERSION`
  (`ROMFS-MODULE-OK`).

The x86-64 build packs two, `X64MOD.HKM` from `x64demo.c` and `ROMFS.HKM` from
the same `romfs.c` compiled with the amd64 triple. Both are seeded in the cpio
archive and on the x64 data disk rather than installed in an image, so the boot
test exercises the whole on-disk path: read the file, validate the version 2
container, relocate `R_64_ABS`/`R_64_PC32` (including a pointer table that
becomes `DIR64` relocations), resolve imports, run the init hook, then unload
and free the image. The demo's init calls
`haku_module_register_device("hello", ...)`, so the test reads
`HAKU64-MODULE-DEV-OK` from `/dev/hello`, confirms `module64_unload` is
`-EBUSY` while that descriptor is open, closes it, and then unloads. The same
run covers the library's strings, a heap round trip, the tick counter and a
pointer table (`HAKU64-MODULE-OK`, `HAKU64-MODULE-LIB-OK`,
`HAKU64-MODULE-LOAD-OK`, `HAKU64-MODULE-UNLOAD-OK`); a duplicate load, a
truncated file and a corrupted magic must all be refused before
`HAKU64-MODULE-REJECT-OK` is printed.

`ROMFS.HKM` is loaded next and stays mounted across the ring-3 program, which
proves the capability chain end to end: the module registers a read-only
`vfs64_fs_ops_t` and mounts it at `/rom` during init, the boot test stats,
opens, reads and lists `README`/`VERSION` through the module, checks that a
read-only mount refuses `O_WRONLY` and every path mutation with `-EROFS`, and
observes `-EBUSY` from `delete_module` while the mount has open descriptions
(`HAKU64-MODULE-FS-OK`). The ring-3 `INIT.ELF` repeats the namespace checks
through the syscall layer (`HAKU64-USER-MODULE-OK`), and only after it exits
does the kernel unload the module and confirm that `/rom` and its files are
gone (`HAKU64-MODULE-FS-RELEASE-OK`).

The user-library test drives each of the three 32-bit modules: it opens the
device and the files, checks that `delete_module` reports `-EBUSY` while a
descriptor is open, closes it, unloads, and reloads to prove the slots are
reusable (`USER-MODDEV-OK`, `USER-ROMFS-OK`).

Modules are trusted kernel code. The validation is a container check: it stops
a truncated or corrupt file from making the loader read out of bounds, but it
cannot sandbox code written maliciously, because the module runs in ring 0 with
the kernel's privileges. Both kernels allocate images from a heap that is
already executable — the 64-bit heap lives in the boot identity map and the
32-bit heap in its direct map — so executability is not what gates the feature.

### Physical frame allocator

`kernel/arch/x86/mm/frame.c` now builds its usable-frame bitmap from the 64-bit base and
length fields in the E820 entries. Only complete 4 KiB pages wholly inside
type-1 usable ranges are admitted; invalid entries and overlapping reserved
ranges are excluded. The allocator explicitly reserves low boot/firmware
memory, the kernel's 480 KiB load window, page tables, the boot stack, the
direct-map tables, the ISA hole, and the 1–4 MiB heap. The pool is sized from
the memory map instead of a fixed limit: `paging_init` reads the highest
usable E820 address, rounds it up to a 4 MiB boundary, and maps exactly that
much, so a 512 MiB guest gets a 512 MiB pool and a 2 GiB guest gets the
1000 MiB the 32-bit address space can address once the local-APIC page and
the ACPI scratch window are reserved. `frame_usable_count()` reports
the E820-usable pages inside that window, and every tracked frame is
allocatable: a permanent supervisor direct map at `0xC0400000` addresses
physical `0–1000 MiB`, and its PDEs are copied into each user page directory.
The bitmaps, the direct-map page tables, and the per-frame reference counters
are all sized at boot (heap allocations and low RAM), so the kernel image does
not carry a worst-case array. The self-test chain-allocates past the old
8 MiB identity boundary, writes/reads a high frame through `PHYS_TO_VIRT`,
and probes the last usable frame, which fails if the map stops short of the
installed RAM. Freeing validates alignment, usability, and allocation state
so reserved pages cannot accidentally be released.
