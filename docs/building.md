# Building and running Haku

[Back to documentation index](README.md)

Prerequisites, build targets, the data image lifecycle, CI, releases, and
manual test runs.

## Prerequisites (Windows 11)

| Tool | Version here | Notes |
|---|---|---|
| CMake | 3.20+ | configures the Ninja graph; `winget install -e --id Kitware.CMake` |
| Ninja | 1.11+ | `python -m pip install ninja` (it lands in the Python Scripts directory; add that directory to `PATH`), or `winget install Ninja-build.Ninja` |
| LLVM (clang-cl + lld-link) | 19+ | from `C:\Program Files\LLVM\bin`; no Visual Studio install is needed - CMake retargets the same `clang-cl` with `--target=i686-pc-windows-msvc` or `--target=x86_64-pc-windows-msvc` and links with `lld-link` |
| NASM | 3.02 | `winget install -e --id NASM.NASM` |
| QEMU | 11.x | both `qemu-system-i386.exe` and `qemu-system-x86_64.exe` |
| Python 3 | 3.14 | runs the disk/archive tools and the QEMU harness |

CMake looks for clang-cl, lld-link and NASM in their standard install
directories (and on `PATH`); `HAKU_CLANG_CL`, `HAKU_LLD_LINK` and `HAKU_NASM`
override the search for a custom tree. Every compile passes the
MSVC-compatible switches (`/c`, `/Zl`, `/GS-`, `/Os`, `/W3`, `/Fo`,
`--target`, ...), and every link uses `lld-link` with `/NODEFAULTLIB` and no
manifest, so the images stay freestanding.

## Build & run

CMake + Ninja build both ports; `build.py` drives them and owns the QEMU
checks:

```cmd
cmake -S . -B build -G Ninja
cmake --build build                          :: both ports
cmake --build build --target haku-x64        :: x86-64 image + userland
cmake --build build --target haku-i386       :: 32-bit image + userland
ctest --test-dir build --output-on-failure   :: boot and assert the gates
```

```cmd
python build.py                 :: build haku64.img only (x86-64)
python build.py run             :: build + boot haku64.img in a QEMU window
python build.py headless        :: build + boot headless, verify markers
python build.py x64             :: alias for the headless x86-64 check
python build.py headless --arch=i386    :: 32-bit headless run
python build.py run --arch=i386 --fresh :: 32-bit window, fresh data image
python build.py shell           :: busybox ash shell on haku64.img (interactive)
python build.py shell --check   :: scripted shell run, assert its markers
python build.py rootfs          :: 32-bit Linux-style rootfs (busybox + init)
python build.py rootfs --check  :: scripted rootfs boot, assert its markers
python build.py probe --init=X  :: boot an external ELF as /INIT.ELF
python build.py --memory=1024   :: guest RAM in MiB (default 512, 32-bit map cap 1000)
python build.py --smp=4         :: guest CPUs (x86-64 1..8, 32-bit 1..4; default 2)
python build.py --no-build      :: run the harness on the existing artifacts
python build.py inspect ...     :: examine a FAT12 image (list/check/extract)
```

One Ninja graph holds both architectures: every C compile runs clang-cl with
a per-object `--target`, NASM assembles the entry stubs and boot stages, and
lld-link produces the kernel PEs, user ELFs and packed modules. A C compile
writes a Clang depfile, so Ninja rebuilds every object that included a changed
header. Objects land under `build/obj`, per-port artifacts under `build/x64`
and `build/i386`, and the bootable `haku64.img` and `haku.img` stay at the
repository root.

| CMake target | Builds |
|---|---|
| `haku64` | `haku64.img`, `INIT.ELF`, `AP64.ELF`, `USER.ELF`, `X64MOD.HKM`, `ROMFS.HKM` |
| `haku32` | `haku.img`, `lib.elf`, `AP.ELF`, the test ELFs, `MODULE.HKM`, `HELLO.HKM`, `ROMFS.HKM`, `INIT` |
| `haku-x64` / `haku-i386` | per-arch aliases for the two ports |
| `abi-check` | compares the C ABI headers with their NASM mirrors |
| `haku` | both ports (the default target) |
| ctest `x64`, `x64-smp4`, `i386`, `i386-smp4` | boot the built images headless and assert their markers |

`build/artifacts.json`, written by CMake at configure time, maps each port to
its output paths, so the harness never re-derives the naming rules.
`--no-build` skips the CMake step and trusts those artifacts; ctest uses it
after a build.

The same targets have presets: `cmake --preset default`,
`cmake --build --preset x64` (or `i386`), and `ctest --preset x64` (or
`i386`). The `default` preset configures Ninja into `build/`.

x86-64 is the primary target. `shell` and `probe` build it unless `--arch=i386`
selects the original 32-bit image. `rootfs` is always 32-bit: its `/INIT` and
busybox tree live in `user/rootfs` and `user/lib`.

The kernel does not assume a memory size: it reads the E820 map, sizes the
supervisor direct map and the frame pool from it, and reports both in the
boot log (`MEM-OK: usable=…kB free=…kB direct-map=…MB`). `--memory=` only
changes how much RAM QEMU gives the guest; the kernel uses whatever it finds,
up to the 1000 MiB the 32-bit address space can map without PAE. The last
usable page-directory entries belong to the local APIC (`0xFEE00000`) and the
ACPI scratch window, so the 32-bit direct map stops there. The x86-64 build
maps RAM with 2 MiB pages and has no such ceiling.

`python build.py headless --arch=i386` verifies ATA detection on both legacy
channels
(`ATA-SCAN-OK devices=2`), the software-reset recovery path
(`ATA-RECOVERY-OK`), cross-channel sector reads (`ATA-MULTI-OK`),
FAT12 mounting and
multi-cluster file reads, subdirectory/path resolution (`USER-DIR-OK`),
ring-3 process entry, per-process kernel stacks,
syscall handling, `spawn`/`waitpid` and exit-status reporting, page-protection
faults (`USER-PROT-OK`), `execve` image replacement, process exit/reaping,
copy-on-write `fork` and `vfork` (`USER-COW-OK`, `USER-VFORK-OK`,
`VFORK-EXEC-RAN`), signal delivery and dispositions (`USER-SIGNAL-OK`),
`clone`-created threads that share the address space and descriptors and
report a distinct tid under the same pid (`USER-THREAD-OK`),
the pthread subset — create/join, a mutex, a condition variable, a detached
thread that frees its own pages, robust mutexes whose owner dies
(`EOWNERDEAD`, `pthread_mutex_consistent`, poisoning) and per-thread errno
(`USER-PTHREAD-OK`, `USER-DETACH-OK`, `USER-ROBUST-OK`,
`USER-ERRNO-THREAD-OK`),
the user C library (`USER-LIB-OK`), a packed ring-0 module that is loaded,
refused twice under the same name, and unloaded again
(`USER-MODULE-OK`, `MODULE-LOAD-OK name=HAKU-DEMO`,
`MODULE-UNLOAD-OK name=HAKU-DEMO`, and the module's own
`HAKU-MODULE-OK`/`HAKU-MODULE-EXIT` lines), a C module that links
`libhakumod`, registers a character device and checks the runtime it linked
(`HELLO-LIB-OK`, `USER-MODDEV-OK`, `HELLO-MODULE-OK`, including a
`delete_module` that reports `-EBUSY` while the device is open), a C module
that registers and mounts a read-only filesystem (`USER-ROMFS-OK`,
`ROMFS-MODULE-OK`), and timer IRQs through the serial log.

Both QEMU runs ask for two CPUs by default. The kernel parses the ACPI MADT,
enables its local APIC and starts the second processor through a real-mode
trampoline; the AP comes online, loads a private GDT/TSS and the shared IDT,
and then schedules tasks of its own, while the bootstrap processor keeps the
PIT as the wall clock. The headless check asserts
`SMP-OK cpus=2` and `SMP-AP-OK cpu=1` (32-bit) or `HAKU64-SMP-OK: cpus=2` and
`HAKU64-SMP-AP-OK cpu=1` (x86-64), so a machine that silently stayed
uniprocessor fails the run. It also runs a cross-CPU lock test — each CPU
increments a plain counter under the spinlock — and asserts
`SMP-LOCK-OK counter=100000 expected=100000` plus `SMP-AP-GDT-OK` (the
`HAKU64-` prefixed markers on x86-64), which catches a non-atomic lock or a TSS
that still belongs to the bootstrap processor. The per-CPU stage is asserted
the same way: `PERCPU-OK`/`SMP-PERCPU-OK`, then
`SMP-SCHED-OK: cpus=2 workers=1` and `SMP-TLB-OK: targets=1 flushes=1
timeouts=0` (the `HAKU64-` prefixed ones on x86-64), which can only appear if
the AP dispatched a task from the shared table and a shootdown reached it.

`--smp=N` (1–8 on x86-64, 1–4 on 32-bit) sizes the QEMU guest. The default run
is the one to keep green; `--smp=4` is a useful soak because three APs schedule
at once. It must still report `HAKU64-PERCPU-OK`,
`HAKU64-SMP-SCHED-OK: cpus=4 workers=3` (one pinned worker per AP, so three
CPUs had to dispatch from the shared task table) and
`HAKU64-SMP-TLB-OK: targets=3 flushes=3 timeouts=0`; the 32-bit run asserts
`SMP-SCHED-OK: cpus=4 workers=3` and `SMP-TLB-OK: targets=3 flushes=3`.
Four is the 32-bit ceiling because the boot test needs one task slot per AP
and the process table is fixed-size (eight entries); `build.py` rejects a
larger value instead of silently clamping it. With `--smp=1` there are no APs
to schedule, so the run prints `HAKU64-SMP-SCHED-SKIP: uniprocessor` (or
`SMP-SCHED-SKIP`), `…-TLB-SKIP: uniprocessor` and `…AP-SKIP: one CPU online`,
and the marker list drops the `SMP*` and AP-run entries.

`python build.py headless` builds and boots `haku64.img`, the default run. That
run starts a fresh FAT12 data disk (`build/haku64_fs.img`) seeded with
`HELLO.TXT`, `PATTERN.BIN`, `INITRD` (the cpio archive unpacked into the RAM
root), the `USER.ELF` program the test execs, `INIT.ELF`
(the C program built against `user/lib64`) and `X64MOD.HKM`, the packed
x86-64 module. The archive carries the files the RAM root serves plus
`etc/banner.txt` and the `tmp`, `dev` and `disk` directories, so `/` is the RAM
root and `/disk` is the FAT12 volume; `USER.ELF` deliberately stays only on the
volume, because it is the oversized image whose exec proves the streaming
loader. It ends with
`HAKU64-ELF-REJECT-OK` (six malformed ELF64 images refused with a reason),
`HAKU64-ELF-OK` (the embedded static executable mapped into a fresh address
space), `HAKU64-ELF-RUN-OK` (the program ran in ring 3, stored its BSS word
and exited with status 0), `HAKU64-ABI-OK` (the six-argument `INT 0x80` ABI
passed its success and error matrix, including `mmap`/`munmap`),
`HAKU64-DISK-OK` (the program created `/TMP`, wrote `NOTE.TXT` there and the
kernel read it back from the volume after `close`), `HAKU64-FORK-OK` (a forked
child and its parent observed the same `MAP_SHARED` page), `HAKU64-COW-OK` (a
private page forked read-only and each writer got its own copy),
`HAKU64-DUP-OK` (a duplicated descriptor shared one file offset, `dup2`
redirected it, and `nanosleep` advanced the monotonic clock),
`HAKU64-EXEC-OK` (a child `execve`d `/disk/USER.ELF` off the volume with two
arguments and one environment variable, the program checked the stack image
and printed `HAKU64-EXEC-PROG`/`HAKU64-EXEC-ARGS` plus `HAKU64-EXEC-LARGE`
from the 188 KiB image's last page, and it exited 42), `HAKU64-BUSYBOX-OK`
(a second child exec'd static musl busybox from `/disk/BUSYBOX` and ran its
`echo` applet, printing the marker from ring 3),
`HAKU64-THREAD-OK` (a `clone`d thread shared the address space and the
descriptor table, bumped a shared word, woke the parent through a futex, and
the parent's write through the thread's `dup2` target printed the marker
before `wait4` reaped the thread with status 7), and `HAKU64-PORT-OK` (the
ported table: `stat`/`fstat`/`statx`, `chdir`/`getcwd` with a relative open,
`openat`/`mkdirat`, `getdents64` on an empty and a seeded directory,
`ftruncate`/`truncate`/`renameat`/`unlinkat`, `uname`/`times`/`getrlimit`/
`clock_getres`, `prctl` names, two different `getrandom` words,
`brk`+`mprotect`, `poll`/`select`, `sched_yield` and `dup3`/`fcntl`). The boot
log also carries `HAKU64-DISK-OK`, `HAKU64-VFS-OK` (four boot mounts),
`HAKU64-SYMLINK-OK` (RAM-root links: relative and absolute targets, `lstat`
vs `stat`, `readlink`, open-through-link, and the `-ELOOP` hop bound),
`HAKU64-ANSI-OK` (SGR sequences drive the standard 16-colour palette; the
headless screendump must also contain the palette swatch pixels),
`HAKU64-INITRAMFS-OK` (the kernel reads `/disk/INITRD`, unpacks the cpio
archive into the RAM root, and reports the entry, file, link and byte counts
while `/disk` stays the FAT12 volume), `HAKU64-DEVFS-OK` (devfs at `/dev`
with the three built-ins) and `HAKU64-PROCFS-OK` (generated `meminfo`,
`uptime` and `self/cmdline`, none of them writable). It also loads `X64MOD.HKM` from the RAM
root: the module logs, reads ticks, uses the heap and registers `/dev/hello`
(`HAKU64-MODULE-OK`, `HAKU64-MODULE-LIB-OK`, `HAKU64-MODULE-LOAD-OK`,
`HAKU64-MODULE-DEV-OK`, `HAKU64-MODULE-UNLOAD-OK`), while a duplicate load, a
truncated file and a bad magic must be refused before
`HAKU64-MODULE-REJECT-OK`. `ROMFS.HKM` then provides a read-only filesystem at
`/rom` (fifth mount): stat, read, readdir and the `-EROFS` refusals are checked
from the kernel (`HAKU64-MODULE-FS-OK`), the same namespace is read by
`/INIT.ELF` at ring 3 (`HAKU64-USER-MODULE-OK`), and the module is unloaded only
after that program exits (`HAKU64-MODULE-FS-RELEASE-OK`). Finally
`HAKU64-LIBC-OK`: the kernel loads
`/INIT.ELF` from the RAM root, and that program — written in ordinary C against
`user/lib64` — prints, allocates, reads and writes files, forks a
copy-on-write child, maps memory and reads the clock before exiting 0.
`HAKU64-USER-INITRAMFS-OK` shows that same ring-3 program opening
`/etc/banner.txt`, a file that exists only in the archive and not on the seed
disk, so the userland path really reaches the RAM root, and
`HAKU64-USER-PROCFS-OK` shows it reading the generated files through ordinary
descriptors. The same program also runs the pthread subset —
`HAKU64-USER-PTHREAD-OK` (create/join, mutex, condition variable),
`HAKU64-USER-DETACH-OK` (a detached thread frees its own pages and its slot
disappears), `HAKU64-USER-ROBUST-OK` (`EOWNERDEAD`, `pthread_mutex_consistent`
and poisoning) and `HAKU64-USER-ERRNO-THREAD-OK` (per-thread `errno`) — on top
of the raw `clone`/clear-tid tests. `HAKU64-USER-SIGNAL-OK` covers signal
delivery from the same program: a handler runs with the right number and its
own signal blocked, the mask comes back afterwards, a blocked signal waits for
`SIG_UNBLOCK`, `SIG_IGN` drops one, `SA_ONSTACK` puts the frame on the
alternate stack, and a signal ends `nanosleep` with `EINTR` and the time left.
The display stack is checked too: `HAKU64-FB-OK` names the VBE mode the shared
renderer took over (`grid=128x48 font=terminus-8x16`), `HAKU64-TERMINAL-OK`
names the backend, and `HAKU64-KBD-OK` proves the PS/2 set-1 decoder. The run
types `a`, Backspace, `x` and Enter into the guest through the QEMU monitor
(port 5556; the 32-bit run keeps 5555) as soon as the ring-3 program prints
`HAKU64-KEY-READY`: `HAKU64-USER-TTY-LINE-OK` then shows a canonical line that
dropped the `a`, returned `x` only after Enter, and was delivered by a
`read()` that had parked with `-EAGAIN`; a second `sendkey ctrl-d` after
`HAKU64-KEY-EOF-READY` proves `HAKU64-USER-TTY-EOF-OK`, and `sendkey ctrl-c`
after `HAKU64-KEY-INTR-READY` proves `HAKU64-USER-TTY-INTR-OK`. The screen is
captured as `build/screen64.ppm` before QEMU is
killed, and the check fails unless those pixels hold a few hundred of the
renderer's foreground-grey pixels: a console that reported its mode but painted
no glyphs cannot pass on the serial log alone. `build/screen.ppm` is
the 32-bit capture, taken at the end of its run.
After QEMU exits, `tools/lsfat12.py --check` verifies the volume the guest
just wrote, and `--cat NOTE.TXT` re-reads the bytes the kernel wrote to
`/disk/NOTE.TXT`, so the disk write is proven from the host's view and not
just from the kernel's cache. The 32-bit `haku.img` is still built with
`--arch=i386`, and the original shell and capability-module image remain
available there for comparison.

## Networking

Both headless runs exercise the virtio-net driver against a deterministic
host endpoint instead of relying on QEMU's slirp. `build.py` starts a UDP
socket on `127.0.0.1:5560`, attaches `virtio-net-pci` with
`-netdev socket,udp=127.0.0.1:5560,localaddr=127.0.0.1:5561`, and answers the
guest's ARP request for `10.0.2.2`, its ICMP echo request, and its TCP
connection from a background thread. The exchange proves a real PCI DMA round
trip in both directions (`NET-VIRTIO-OK` / `HAKU64-VIRTIO-OK`) without
depending on the host's slirp build. The same thread runs a minimal TCP server
on port 8080: it drops the first SYN, completes the handshake on the
retransmitted one, acknowledges `HAKU-TCP-REQ` and sends `HAKU-TCP-REPLY`, then
answers the guest's `FIN`. The resulting `NET-TCP-OK` / `HAKU64-NET-TCP-OK`
line carries a `retransmits=` count, and the harness fails the run unless it
is at least 1, so the marker covers the replay path as well. QEMU's
socket backend sends the guest's frames as an EtherType followed by the
Layer-2 payload, so the responder parses the bytes after the first two and
replies in the same form; on the way back into the guest QEMU supplies the
Ethernet header again.

If the responder cannot bind because another run already owns the ports, the
build attaches no NIC at all and the required-marker list expects
`NET-VIRTIO-SKIP`/`HAKU64-VIRTIO-SKIP` instead, so a second concurrent run
does not fail on a link nobody answers. The windowed `run` targets attach no
NIC, so their logs normally show the skip line. Both initramfs archives also
carry `etc/network` (`eth0 10.0.2.15/24 gw 10.0.2.2`), which the kernel
applies before the link test and reports as
`NET-CONFIG-OK`/`HAKU64-NET-CONFIG-OK`; that marker becomes a `…-SKIP` line
together with the virtio one when no NIC is attached.

`python build.py shell` now boots the 64-bit image into `ash`. A static musl
busybox is seeded on the x64 FAT12 volume as `BUSYBOX`, together with a
one-line `INIT.CMD` holding PID 1's command line. The kernel reads that file
before its headless self-tests, loads busybox as a normal ring-3 task and
hands it the console (`HAKU64-INIT-OK`); there is no keyboard injection in
this mode. The 64-bit RAM root now supports symlinks, so the setup matches
the 32-bit image: the initramfs seeds `/bin/busybox -> /disk/BUSYBOX`, the
boot command runs `busybox --install -s /bin` (one relative link per applet,
resolved through `/bin/busybox` onto the FAT volume) and exports
`PATH=/bin:/disk`, so a bare `ls`, `cat`, `uname` or `sh` works exactly like
the multiplexer form. `shell --check` asserts `HAKU64-INIT-OK`, the prompt,
a PATH lookup, bare `uname` and `cat /HELLO.TXT`, `ls /`, `ps`, a
well-formed applet count (`ls /bin | wc -l` over 100, through `$(...)`), a
`sh -i` job-control marker and a forked pipeline, then prints
`X64 SHELL CHECK PASSED`. Without `--check` the same command opens the QEMU
window with the shell on the framebuffer and the PS/2 keyboard, and returns
when the window is closed; `--cmd=TEXT` replaces the boot command line, and
`HAKU_SHELL_TIMEOUT` (default 300 s) bounds the `--check` run.

busybox belongs to someone else, so it is cached under `build/` and never
committed: `tools/getbusybox64.py` fetches Alpine's static x86-64 build on
first use and `--busybox64=PATH` points the build at a local copy for offline
machines and CI. `--arch=i386` keeps the older 32-bit shell: there PID 1 is
`disk/busybox`, `INIT.CMD` is read by the kernel into its exec stack, and the
check asserts `SHELL-BOOT`, `SHELL-OK`, `UNAME:haku`, `APPS:<count ≥ 100>`,
`HakuKernel` and `SHELL-DONE` with `--install -s /bin` resolving a full PATH.

`python build.py probe --init=ELF --expect=MARKER` also defaults to x64: the
external ELF is seeded as `/INIT.ELF` and its markers are checked alongside
the boot markers, with `X64 PROBE CHECK PASSED` on success. `--arch=i386`
keeps the original ELF32 probe flow. Both probes require a clean exit.

`python build.py rootfs` remains a 32-bit target.

`python build.py rootfs` boots a small Linux-style root filesystem instead:
the data volume itself is the root. `build/haku_rootfs.img` is a 1.44 MB
FAT12 volume carrying

```
INIT            pid 1, built from user/rootfs/init.c against user/lib
BIN/BUSYBOX     the same static musl busybox, as the whole userland
ETC/MOTD        the banner /INIT prints
ETC/PROFILE     login-shell environment (PATH, HOME, TERM, PS1)
ETC/RC          one-line boot command, only with --check or --cmd
DEV, PROC, TMP  mount points for devfs, procfs and scratch space
README.TXT      the tree, described inside the image
```

The kernel recognises `disk/INIT` plus `disk/BIN` before it reads `INITRD`,
mounts that FAT12 volume as `/` — so `/etc/rc` and `/bin/busybox` are the
paths the programs were written against — keeps `/disk` on the same volume,
mounts `/dev` and `/proc`, and starts `/INIT` (`ROOTFS-MOUNT-OK`). `/INIT`
prints `/etc/motd`, then hands `/etc/rc` to `sh -c`; without a script it
starts `sh -l`, which reads `/etc/profile`. FAT12 has no symlinks, so the
image carries one busybox binary and applets are reached through the
multiplexer (`/bin/busybox ls`), not through `$PATH`.

`rootfs --check` writes a script into `/etc/rc` and asserts
`ROOTFS-MOUNT-OK`, `ROOTFS-INIT-OK`, the `/etc/motd` banner, `ROOTFS-SH-OK`,
`UNAME:haku`, a `/proc/version` read and `ROOTFS-DONE`. `--cmd=TEXT` replaces
the script, and `HAKU_ROOTFS_TIMEOUT` (default 300 s) bounds the headless
run. The build also writes `build/haku_rootfs.tar`: the same tree for a host,
with fixed owner and timestamps, so the image can be inspected without QEMU.
Like `shell`, this is a manual gate — busybox is fetched on first use, which
CI does not do.

### Data image lifecycle

`build/haku_fs.img` is the ATA data disk and is treated as user data: an
existing image is reused untouched, so files created in a previous QEMU
session survive the next build. It is (re)created from `kernel/arch/x86/user/user.asm`,
`kernel/arch/x86/user/exec_target.asm`, `kernel/arch/x86/user/child.asm`,
`kernel/arch/x86/user/vfork_target.asm`, the
user library in `user/lib/`, `user/tests/libtest.c`, and the packed modules
`build/MODULE.HKM`, `build/HELLO.HKM`, and `build/ROMFS.HKM` only when missing
or with `--fresh`. The demo module is assembled from `haku_demo.asm` as an
ELF32 object; `hello.c` and `romfs.c` are compiled with the kernel's switches
plus `/Gy` and linked with `libhakumod` (`build/modlib_module_lib.obj` and
`build/modlib_runtime.obj`) by `tools/mkhakumod.py`, which is also a small
COFF linker. The same files go into the initramfs and the FAT12 seed disk, so
the ring-3 test can read them by name either way. If any
test-program or module source is newer than a reused image,
the build warns that its test ELFs on disk may be stale. `headless` always
starts from a fresh image (its fault-injection tests mutate the disk) and,
after the serial-log check passes, re-verifies the post-run image on the
host side.

`build/haku64_fs.img` is the x86-64 data disk. It is rebuilt on every x64 run
because the self-test writes `/disk/NOTE.TXT` into it and no user data is
expected to survive; its seed files are `HELLO.TXT`, `PATTERN.BIN`, `INITRD`,
`USER.ELF`, `INIT.ELF`, `X64MOD.HKM`, `BUSYBOX` and `ROMFS.HKM` (the same
`kernel/module/demo/romfs.c` compiled for amd64). Everything but `USER.ELF`
and `BUSYBOX` also goes into the cpio archive so it is reachable from the RAM
root; both stay only on the volume because neither fits the 128 KiB cache and
RAM file limit. `BUSYBOX` is fetched by `tools/getbusybox64.py` on first use
and cached under `build/busybox64`; `--busybox64=PATH` points at a local copy
for offline runs. `USER.ELF` is the large-image test, `BUSYBOX` is the musl
probe.

`python build.py inspect` (default: `build/haku_fs.img`) lists the root
directory and FAT summary without touching the image; `--chains` also prints
cluster chains, `--cat NAME.EXT` / `--dump NAME.EXT OUT.BIN` extract a file,
and `--check` enforces the kernel's mount invariants (BPB sanity, mirrored
FATs, exact chains, no orphans) with a nonzero exit on any damage.

The images themselves come from `tools/mkfat12.py`. An entry is
`NAME.EXT=FILE`, and the name may be a path (`BIN/BUSYBOX=build/busybox`):
missing parent directories are created, `--dir=NAME` adds an empty one, and
`--empty` writes only the named entries. Directories are single-cluster (16
entries including `.` and `..`), which is all a boot volume needs — a full
directory or a duplicate name is an error rather than a silent truncation.
The assemblers and packers stay Python scripts on purpose: `cmd.exe` quoting
of spaced paths (e.g. `C:\Program Files\...`) is fragile, while `subprocess`
argument lists just work. CMake calls them as build steps, so their inputs
and outputs belong to the same Ninja graph as the C compiles.

### Continuous integration and releases

`.github/workflows/ci.yml` runs on every push to `main`, every pull request,
and manual dispatch. The `headless` job is a two-entry matrix (x86-64 and
i386) on `ubuntu-latest`; each entry installs NASM, Clang/LLD, QEMU, CMake
and Ninja from apt, configures the Ninja tree, builds its port with
`cmake --build build --target haku-x64` (or `haku-i386`), and runs the two
QEMU gates for that architecture through ctest: the default two-CPU boot and
the four-CPU boot (`x64`/`x64-smp4`, `i386`/`i386-smp4`). The tests are
`RUN_SERIAL`, so the QEMU runs share no ports or disk images, and
`--no-build` in each test keeps ctest from rebuilding behind the job's back.

The same gates run locally with:

```bash
cmake -S . -B build -G Ninja
cmake --build build --target haku-x64
ctest --test-dir build --output-on-failure
ctest --test-dir build -R "^i386"    # one architecture only
```

Ninja is a single-config generator, so `ctest` finds the tests directly. With
a multi-config generator such as Visual Studio's, pass `-C <config>` (for
example `ctest --test-dir build -C Debug`) or configure with `-G Ninja`.

Each matrix entry uploads its image, data disk, serial and framebuffer logs,
QEMU log, and the CTest log as artifacts even when a boot check fails. A
missing marker, an unexpected `*-FAIL` marker, or `KERNEL PANIC` fails the
job.

`python build.py probe --init=PATH --expect=MARKER` remains available for
manual work: it boots a caller-built ELF32 as `/init` and asserts the boot
path plus the named marker. It is not part of CI, so no external toolchain is
downloaded there.

`.github/workflows/release.yml` runs for `v*` tags. It repeats both headless
checks, deletes the mutated test images, rebuilds pristine `build/haku64_fs.img`
and `build/haku_fs.img`, and publishes `Haku-<tag>.zip` containing
`haku64.img`, `haku64_fs.img`, `haku.img`, `haku_fs.img`, `README.md`,
`LICENSE`, and `SHA256SUMS.txt`:

```bash
git tag v0.2.0
git push origin v0.2.0
```

Slow runners can tune the checks with `HAKU_BOOT_DELAY` (seconds before the
injected key, default 15), `HAKU_HEADLESS_TIMEOUT` (seconds to wait for the
32-bit guest shutdown, default 30) and `HAKU_X64_TIMEOUT` (seconds to wait for
`HAKU64-SELFTEST-OK`, default 60).

## Manual testing and image recovery

`python build.py run` boots `haku64.img` in a QEMU window with the same disks
as the automated x64 run; `python build.py run --arch=i386` boots the 32-bit
image. The whole 32-bit flow can be driven by hand: the injected key only
exists in `headless`, so press any key yourself at the read prompt.
`build/serial.log` and `build/serial64.log` are only written by the headless
runs; in a windowed run the same text appears on the VGA/framebuffer console.

A data image that a test corrupted can be thrown away safely: delete
`build/haku_fs.img` or run `python build.py --fresh` (add `headless` to also
run the tests), and the image is rebuilt from the test programs. Before
discarding one, `python build.py inspect --check` says whether it is really
damaged — it verifies the BPB, both FAT mirrors, every cluster chain, and
orphans, and exits nonzero on any inconsistency.
