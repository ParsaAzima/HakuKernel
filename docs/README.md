# Haku documentation

[Back to the project README](../README.md)

Haku is a freestanding operating system. The primary target is x86-64: a NASM
bootloader, a C kernel built with LLVM's clang-cl and linked by lld-link,
ring-3 user tasks and a module loader. The original 32-bit x86 kernel
(`--arch=i386`) still carries the
static musl/busybox userland, the user C library and the shell. These pages
describe how both are built and how they work in detail.

## Topics

| Document | Covers |
|---|---|
| [Building and running](building.md) | Windows prerequisites, the CMake/Ninja targets, the `build.py` boot harness, the data image lifecycle, CI, releases, and manual test runs. |
| [Architecture](architecture.md) | Boot chain, memory map, the x86-64 port, the IDT, SMP bring-up and per-CPU scheduling, Haku modules, and the physical frame allocator. |
| [Processes and scheduling](processes.md) | `spawn`/`fork`/`vfork`/`execve`, copy-on-write address spaces, the 100 Hz scheduler, per-CPU scheduling on both ports, job control, and resource accounting. |
| [System calls and the POSIX subset](syscalls.md) | The i386 syscall ABI and the x86-64 numbers, the syscall table, memory-management calls, the implemented POSIX surface, and the self-tests that cover them. |
| [Userland](userland.md) | The freestanding user C library, busybox/musl on top of the ABI, the shell image, and the Linux-style rootfs. |
| [x86-64 C library](libc64.md) | `user/lib64`: the Microsoft x64 ABI decision, the `_start` stack image, the implemented call set, the `/INIT.ELF` self-test, and its deliberate limits. |
| [Terminal, display, and input](terminal.md) | Console backends, keyboard input, the kernel log display latch, and panic/crash reporting. |
| [Storage and filesystems](storage.md) | ATA PIO, FAT12, the VFS layer, the boot namespace, and why the filesystem is deliberately small. |
| [Networking](networking.md) | The shared IPv4 stack, ARP and the virtio-net PCI driver, `/etc/network` static addressing and `ifreq` queries, loopback framing and bounded tables, socket descriptors on both ports, the user ABI, and what is still absent (DHCP, an IRQ path, ping/wget). |
| [Kernel internals](kernel-internals.md) | Locking primitives, the sector cache, ELF32/ELF64 program loading, Haku module packing and loading on both architectures, and the `lld-link` + `tools/pe2bin.py` build strategy. |
| [Project layout](project-layout.md) | Where sources, build outputs, and generated artifacts live. |
| [Troubleshooting](troubleshooting.md) | The build and boot failures that come up most often, and what causes them. |

## Project pages

- [README](../README.md) — what Haku is and how to start it.
- [Roadmap](../ROADMAP.md) — open milestones, acceptance markers, and the release train.
- [Roadmap history](roadmap-history.md) — the detailed roadmap through v0.2.0, kept for its decisions and markers.
- [Contributing](../CONTRIBUTING.md) — development setup and pull request guidance.
- [Security policy](../SECURITY.md) — private vulnerability reporting guidance.
- [Support](../SUPPORT.md) — where to ask questions and report reproducible issues.
- [Code of Conduct](../CODE_OF_CONDUCT.md) — expectations for project spaces.
- [Agent instructions](../AGENTS.md) — repository-wide coding and validation rules.
