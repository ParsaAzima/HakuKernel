/* Haku x86-64 bring-up: from long mode to a working memory subsystem and
 * an interrupt-driven clock.
 *
 * entry64.asm enters long mode, installs an identity map of the first 1 GiB
 * with 2 MiB pages, and calls kernel64_main. From here the 64-bit kernel
 * brings up, in order:
 *
 *   1. the E820 inventory stage2 left at 0x7000,
 *   2. a supervisor physmap of all RAM at K64_PHYS_MAP_BASE (2 MiB pages),
 *   3. a frame allocator over that map,
 *   4. a kernel heap,
 *   5. the GDT/TSS with its IST stacks,
 *   6. the IDT, the 8259 remap, and the 100 Hz PIT,
 *   7. per-process address spaces (two PML4s mapping one virtual address
 *      to different frames, switched by writing CR3),
 *   8. two kernel tasks proving the frame-pointer context switch, then a
 *      ring-3 task whose INT 0x80 calls prove the syscall gate,
 *   9. the ELF64 loader: malformed images refused, then an embedded static
 *      executable mapped into a fresh space and run in ring 3.
 *
 * Each step prints a marker the headless check asserts, so a regression
 * shows up as a missing line rather than a silent hang. The 32-bit kernel
 * is still the default image and this path has no userland yet; when the
 * sequence finishes the CPU halts with interrupts enabled.
 */
#include "haku64.h"
#include "haku/abi.h"
#include "haku_module.h"
#include "net.h"
#include "virtio_net.h"
#include "procfs64.h"
#include "vfs64.h"

typedef struct {
    u32 base_low;
    u32 base_high;
    u32 length_low;
    u32 length_high;
    u32 type;
    u32 attributes;
} e820_entry64_t;

static const volatile e820_entry64_t *e820_entries(void) {
    return (const volatile e820_entry64_t *)K64_E820_MAP;
}

/* Highest usable physical address, and how much RAM is usable in total. */
static u64 e820_top(void) {
    u64 top = 0;
    u32 count = K64_E820_COUNT;
    const volatile e820_entry64_t *entries = e820_entries();

    for (u32 i = 0; i < count && i < K64_E820_MAX; i++) {
        u64 base = ((u64)entries[i].base_high << 32) | entries[i].base_low;
        u64 length = ((u64)entries[i].length_high << 32) |
                     entries[i].length_low;
        if (entries[i].type != K64_E820_RAM) continue;
        if (!(entries[i].attributes & 1u) || length == 0) continue;
        if (base + length > top) top = base + length;
    }
    return top;
}

static u64 e820_usable_bytes(void) {
    u64 total = 0;
    u32 count = K64_E820_COUNT;
    const volatile e820_entry64_t *entries = e820_entries();

    for (u32 i = 0; i < count && i < K64_E820_MAX; i++) {
        u64 length = ((u64)entries[i].length_high << 32) |
                     entries[i].length_low;
        if (entries[i].type != K64_E820_RAM) continue;
        if (!(entries[i].attributes & 1u)) continue;
        total += length;
    }
    return total;
}

static void report_e820(void) {
    k64_puts("HAKU64-E820-OK: entries=");
    k64_dec(K64_E820_COUNT);
    k64_puts(" usable=");
    k64_dec(e820_usable_bytes() >> 20);
    k64_puts("MiB top=");
    k64_hex(e820_top());
    k64_puts("\r\n");
}

/* The physmap must agree with the identity map: reading the E820 count
 * through both must give the same value. */
static int test_physmap(void) {
    volatile u32 *identity = (volatile u32 *)0x6FFC;
    volatile u32 *mapped = (volatile u32 *)(K64_PHYS_MAP_BASE + 0x6FFC);

    if (*identity != *mapped) return 0;
    /* And a frame the allocator actually hands out must be writable
     * through the map, not just readable. */
    {
        u64 phys = frame64_alloc();
        volatile u64 *cell;
        if (!phys) return 0;
        cell = (volatile u64 *)phys_to_virt64(phys);
        *cell = 0x0123456789ABCDEFull;
        if (*cell != 0x0123456789ABCDEFull) return 0;
        frame64_free(phys);
    }
    return 1;
}

static int test_frames(void) {
    u64 before = frame64_free_count();
    u64 a = frame64_alloc();
    u64 b = frame64_alloc();
    volatile u64 *pa;
    volatile u64 *pb;

    if (!a || !b || a == b) return 0;
    pa = (volatile u64 *)phys_to_virt64(a);
    pb = (volatile u64 *)phys_to_virt64(b);
    *pa = 0x1111111111111111ull;
    *pb = 0x2222222222222222ull;
    if (*pa != 0x1111111111111111ull) return 0;
    if (*pb != 0x2222222222222222ull) return 0;
    frame64_free(a);
    frame64_free(b);
    if (frame64_free_count() != before) return 0;

    /* Reserved and misaligned addresses must never become allocatable. */
    frame64_free(0);
    frame64_free(K64_HEAP_START);
    frame64_free(K64_HEAP_START + 1);
    if (frame64_free_count() != before) return 0;

    /* The physmap has to reach the top of installed RAM: the highest free
     * frame is poked through the map. It is free, so nothing is corrupted. */
    {
        u64 top = frame64_highest_free();
        volatile u64 *cell;
        if (!top) return 0;
        cell = (volatile u64 *)phys_to_virt64(top);
        *cell = 0x4444444444444444ull;
        if (*cell != 0x4444444444444444ull) return 0;
    }
    return 1;
}

static int test_paging(void) {
    /* A private virtual address outside both the identity map and the
     * physmap slot: PML4 index 498. */
    const u64 virt = 0xFFFF900000000000ull;
    u64 phys = frame64_alloc();
    volatile u64 *cell;

    if (!phys) return 0;
    if (!paging64_map_page(virt, phys, 1)) {
        frame64_free(phys);
        return 0;
    }
    if (paging64_translate(virt) != phys) {
        paging64_unmap_page(virt);
        frame64_free(phys);
        return 0;
    }
    cell = (volatile u64 *)virt;
    *cell = 0xCAFEBABEDEADBEEFull;
    if (*cell != 0xCAFEBABEDEADBEEFull) {
        paging64_unmap_page(virt);
        frame64_free(phys);
        return 0;
    }
    paging64_unmap_page(virt);
    frame64_free(phys);
    return 1;
}

static int test_heap(void) {
    u64 before = heap64_free_bytes();
    char *a = (char *)kmalloc64(64);
    char *b;
    char *c;

    if (!a) return 0;
    memset(a, 'A', 64);
    if (a[0] != 'A' || a[63] != 'A') return 0;

    b = (char *)kmalloc64(4096);
    if (!b || b == a) return 0;
    memset(b, 'B', 4096);

    kfree64(a);
    c = (char *)kmalloc64(32);          /* must reuse the freed block */
    if (!c) return 0;
    kfree64(c);
    kfree64(b);
    if (heap64_free_bytes() != before) return 0;

    /* A request larger than the window must fail, not wrap. */
    if (kmalloc64(K64_HEAP_SIZE * 2) != 0) return 0;
    return 1;
}

/* The per-CPU block is what makes gs:[off] mean "this CPU", so the test has
 * to prove three separate things: the compiler's field offsets still match
 * the two the assembly hardcodes, GS.base really points at this CPU's block,
 * and the interrupt-owning spin lock restores the caller's flag state instead
 * of leaving interrupts on. It runs before anything uses the block. */
static int test_percpu(void) {
    k64_percpu_t *cpu = k64_cpu();
    u64 gs_base;
    u64 flags;
    spinlock64_t probe = SPINLOCK64_INIT;

    if (!percpu64_offsets_ok()) return 0;
    if (!cpu) return 0;
    if (cpu->self != (u64)cpu) return 0;
    if (cpu->index != 0 || k64_cpu_index() != 0) return 0;
    if (!cpu->online) return 0;
    /* Adjacent CPUs must not share a cache line. */
    if (((u64)cpu & 63ull) != 0) return 0;

    gs_base = read_msr64(K64_MSR_GS_BASE);
    if (gs_base != (u64)cpu) return 0;
    /* Ring 0 keeps the user half empty; the SWAPGS invariant depends on it. */
    if (read_msr64(K64_MSR_KERNEL_GS_BASE) != 0) return 0;

    /* Locking owns interrupts: the flags come back exactly as they were. */
    sti64();
    flags = spin64_lock(&probe);
    if ((flags & 0x200ull) == 0) return 0;      /* IF was on when taken */
    if (!probe.locked) return 0;
    spin64_unlock(&probe, flags);
    if (probe.locked) return 0;
    if ((read_rflags64() & 0x200ull) == 0) return 0;
    /* ...and taking it with IF already clear leaves IF clear. */
    cli64();
    flags = spin64_lock(&probe);
    spin64_unlock(&probe, flags);
    if (read_rflags64() & 0x200ull) return 0;
    sti64();

    k64_puts("HAKU64-PERCPU-OK: cpu=0 self=");
    k64_hex(cpu->self);
    k64_puts(" rsp0_off=");
    k64_dec((u64)((u8 *)&cpu->rsp0 - (u8 *)cpu));
    k64_puts(" user_rsp_off=");
    k64_dec((u64)((u8 *)&cpu->user_rsp - (u8 *)cpu));
    k64_puts("\r\n");
    return 1;
}

/* The table layout, as opposed to "an interrupt happened": every gate is a
 * DPL-0 interrupt gate except the system call vector, #DF and NMI get their
 * own IST stacks, the rest share the interrupted stack, each vector has its
 * own stub, and the unused vectors all fall through to the catch-all. */static int test_idt_table(void) {
    u32 v;

    for (v = 0; v < K64_IDT_ENTRIES; v++) {
        u8 expected = (v == K64_SYSCALL_VECTOR) ? K64_GATE_USER : K64_GATE_INT;
        if (idt64_gate_type(v) != expected) return 0;
    }
    if (idt64_gate_ist(8) != 1) return 0;     /* #DF -> IST1 */
    if (idt64_gate_ist(2) != 2) return 0;     /* NMI -> IST2 */
    if (idt64_gate_ist(14) != 0) return 0;    /* #PF -> interrupted stack */
    if (idt64_gate_ist(K64_SYSCALL_VECTOR) != 0) return 0;
    if (idt64_gate_ist(K64_IRQ_BASE) != 0) return 0;

    /* Distinct stubs where the vector is part of the pushed frame... */
    if (idt64_gate_handler(0) == idt64_gate_handler(1)) return 0;
    if (idt64_gate_handler(K64_IRQ_BASE) ==
        idt64_gate_handler(K64_IRQ_BASE + 1)) return 0;
    if (idt64_gate_handler(0) == idt64_gate_handler(K64_IRQ_BASE)) return 0;
    if (idt64_gate_handler(K64_SYSCALL_VECTOR) ==
        idt64_gate_handler(255)) return 0;
    /* ...and one shared catch-all above the IRQ range. */
    if (idt64_gate_handler(48) != idt64_gate_handler(255)) return 0;
    if (idt64_gate_handler(255) == idt64_gate_handler(31)) return 0;
    return 1;
}

/* An address in PML4 slot 416: canonical (bits 63..48 sign-extend bit 47)
 * and never populated. The neighbouring slots are taken — 256 is the
 * physmap, 384 the ACPI window and 448 the local-APIC window — so the probe
 * must stay clear of those three. */
#define K64_UNMAPPED_PROBE 0xFFFFD00000000000ull

static int test_exceptions(void) {
    /* INT3 is a trap, not a fault: the handler reports it and returns, and
     * the probe continues at the instruction after INT3. */
    int3_probe64();
    if (exc64_count(3) != 1) return 0;

    /* The divide probe has to work before it is made to fault, otherwise a
     * "recovered" #DE would not prove anything. */
    if (probe_div64(10, 2) != 5) return 0;

    /* A load from an unmapped kernel-half address. The handler resumes the
     * probe at an exported label, so this returns with a stale RAX. */
    probe_load64(K64_UNMAPPED_PROBE);
    if (exc64_count(14) != 1) return 0;
    if (exc64_last_cr2() != K64_UNMAPPED_PROBE) return 0;

    /* Divide by zero, recovered the same way. */
    probe_div64(1, 0);
    if (exc64_count(0) != 1) return 0;
    return 1;
}

static int test_timer(void) {
    u64 start = timer64_ticks();
    u64 spins = 0;

    /* Wait for five ticks: 50 ms at 100 Hz. Bounded, so a timer that never
     * fires fails the check instead of hanging the boot. */
    while (timer64_ticks() < start + 5) {
        if (++spins > 200000000ull) return 0;
        cpu_pause64();
    }

    /* HLT must wake on an interrupt. With IRQ0 running this returns within
     * 10 ms; with interrupts off or the PIC masked it would never return. */
    start = timer64_ticks();
    cpu_halt64();
    if (timer64_ticks() == start) return 0;
    return 1;
}

/* The RTC anchor must be a plausible calendar time and must advance with
 * the tick counter. Nothing here depends on the host's current year, so
 * the check stays stable on any machine QEMU emulates. */
static int test_rtc(void) {
    u64 epoch = rtc64_epoch();
    u64 hz = timer64_hz();
    u64 now = timer64_ticks();

    /* 2000-01-01 .. 2200-01-01 in Unix seconds. */
    if (epoch < 946684800ull || epoch > 7258118400ull) return 0;
    if (hz == 0) return 0;
    if (rtc64_realtime(now, hz) < epoch) return 0;
    if (rtc64_realtime(now + hz, hz) != rtc64_realtime(now, hz) + 1) return 0;
    return 1;
}

/* ------------------------------------------------------- user address space
 * Three pages in PML4 slot 1. The code page is read-execute, the other two
 * are writable; nothing in slot 0 or the physmap slot is touched. */
#define USER_CODE_ADDR  (K64_USER_BASE)
#define USER_DATA_ADDR  (K64_USER_BASE + 0x1000)
#define USER_STACK_PAGE (K64_USER_BASE + 0x2000)
#define USER_STACK_TOP  (K64_USER_BASE + 0x3000)

/* Two PML4s, one virtual address, two different frames. Switching CR3 must
 * make the same pointer read different memory, and the kernel physmap and
 * identity map must keep working under either space. */
static int test_spaces(void) {
    const u64 virt = K64_USER_BASE + 0x100000;   /* 1 MiB into slot 1 */
    u64 space_a = paging64_create_space();
    u64 space_b = paging64_create_space();
    u64 frame_a = frame64_alloc();
    u64 frame_b = frame64_alloc();
    u64 saved;
    volatile u64 *cell;
    u32 ok = 1;

    if (!space_a || !space_b || !frame_a || !frame_b) return 0;
    if (!paging64_map_space(space_a, virt, frame_a, 1, 1, 0)) return 0;
    if (!paging64_map_space(space_b, virt, frame_b, 1, 1, 0)) return 0;
    if (paging64_translate_space(space_a, virt) != frame_a) return 0;
    if (paging64_translate_space(space_b, virt) != frame_b) return 0;

    saved = read_cr3_64();
    cell = (volatile u64 *)virt;

    paging64_switch_space(space_a);
    *cell = 0xAAAAAAAAAAAAAAAAull;
    /* The same byte through the physmap, and the identity map that every
     * space inherits, must still resolve. */
    if (*(volatile u64 *)phys_to_virt64(frame_a) != 0xAAAAAAAAAAAAAAAAull)
        ok = 0;
    if (*(volatile u32 *)0x6FFC != K64_E820_COUNT) ok = 0;

    paging64_switch_space(space_b);
    if (paging64_translate_space(space_b, virt) != frame_b) ok = 0;
    *cell = 0xBBBBBBBBBBBBBBBBull;
    if (*(volatile u64 *)phys_to_virt64(frame_a) != 0xAAAAAAAAAAAAAAAAull)
        ok = 0;
    if (*(volatile u64 *)phys_to_virt64(frame_b) != 0xBBBBBBBBBBBBBBBBull)
        ok = 0;

    paging64_switch_space(space_a);
    if (*cell != 0xAAAAAAAAAAAAAAAAull) ok = 0;
    paging64_switch_space(space_b);
    if (*cell != 0xBBBBBBBBBBBBBBBBull) ok = 0;

    paging64_switch_space(saved);
    if (!ok) return 0;

    paging64_destroy_space(space_a);
    paging64_destroy_space(space_b);
    frame64_free(frame_a);
    frame64_free(frame_b);
    return 1;
}

/* Two kernel tasks that never yield: the only thing that can make both
 * counters advance is the timer interrupt switching between their stacks.
 * Each records the address of a local so the test can show the stacks are
 * genuinely different. */
static volatile u32 task_hits[2];
static volatile u64 task_stack_mark[2];

static void burn_task_a(void) {
    volatile u64 local = 0;
    task_stack_mark[0] = (u64)&local;
    for (;;) {
        task_hits[0]++;
        for (u32 spin = 0; spin < 200000; spin++) cpu_pause64();
    }
}

static void burn_task_b(void) {
    volatile u64 local = 0;
    task_stack_mark[1] = (u64)&local;
    for (;;) {
        task_hits[1]++;
        for (u32 spin = 0; spin < 200000; spin++) cpu_pause64();
    }
}

static int test_tasks(void) {
    int a, b;
    u64 deadline;

    sched64_init();
    a = task64_create_kernel(burn_task_a);
    b = task64_create_kernel(burn_task_b);
    if (a < 0 || b < 0) return 0;

    deadline = timer64_ticks() + 200;   /* 2 s at 100 Hz, bounded */
    while ((task_hits[0] < 3 || task_hits[1] < 3) &&
           timer64_ticks() < deadline)
        cpu_pause64();
    if (task_hits[0] < 3 || task_hits[1] < 3) return 0;

    /* Separate 16 KiB stacks: the two locals cannot share a page. */
    if (task_stack_mark[0] == 0 || task_stack_mark[1] == 0) return 0;
    if ((task_stack_mark[0] >> 12) == (task_stack_mark[1] >> 12)) return 0;
    if (sched64_switches() < 4) return 0;

    task64_kill(a);
    task64_kill(b);
    return 1;
}

/* --------------------------------------------------- per-CPU scheduling
 * One worker per application processor. Each increments the counter for the
 * CPU it is running on, which is only possible if the AP dispatched a task of
 * its own: nothing migrates a task, so a hit on CPU n proves CPU n ran a
 * task from the shared table. The worker then spins until the bootstrap
 * processor releases it; it never returns, because a kernel task that
 * returned would run off the end of its stack. */
static volatile u32 smp_hits[K64_SMP_MAX_CPUS];
static volatile u32 smp_stop;

static void smp_worker(void) {
    u32 me = k64_cpu_index();

    if (me < K64_SMP_MAX_CPUS) smp_hits[me]++;
    while (!smp_stop) {
        for (u32 spin = 0; spin < 100000; spin++) cpu_pause64();
    }
    for (;;) cpu_halt64();
}

/* Hand every AP its idle task and start it scheduling, then prove that two
 * CPUs ran two tasks at the same time: the workers are created after the
 * release, and each only ever runs on the AP it was pinned to. */
static int test_smp_sched(void) {
    u32 cpus = smp64_cpu_count();
    u64 deadline;
    int created = 0;

    if (cpus < 2) {
        k64_puts("HAKU64-SMP-SCHED-SKIP: uniprocessor\r\n");
        return 1;
    }

    smp_stop = 0;
    for (u32 i = 0; i < K64_SMP_MAX_CPUS; i++) smp_hits[i] = 0;

    /* The AP tick is derived from the PIT, so the measurement has to happen
     * while IRQ0 is the only tick source in the system. */
    timer64_lapic_calibrate();
    if (smp64_release_aps() != (int)cpus - 1) return 0;

    for (u32 i = 1; i < cpus; i++) {
        if (task64_create_kernel_on(i, smp_worker) < 0) return 0;
        created++;
    }

    deadline = timer64_ticks() + 300;   /* 3 s at 100 Hz, bounded */
    for (;;) {
        u32 seen = 0;

        for (u32 i = 1; i < cpus; i++)
            if (smp_hits[i]) seen++;
        if (seen == cpus - 1) break;
        if (timer64_ticks() >= deadline) return 0;
        cpu_pause64();
    }

    /* Per-CPU, not a shared counter: only the APs have workers. */
    for (u32 i = 0; i < K64_SMP_MAX_CPUS; i++) {
        if (i >= 1 && i < cpus) {
            if (!smp_hits[i]) return 0;
        } else if (smp_hits[i]) {
            return 0;
        }
    }
    /* The bootstrap processor kept switching between its own tasks too. */
    if (sched64_switches() < 4) return 0;

    k64_puts("HAKU64-SMP-SCHED-OK: cpus=");
    k64_dec(cpus);
    k64_puts(" workers=");
    k64_dec(created);
    k64_puts(" lapic_hz=");
    k64_dec(timer64_lapic_counts_per_sec());
    k64_puts("\r\n");

    /* Leave the workers running: killing a task another CPU is executing is
     * exactly the case the reschedule IPI exists for, and the boot tests do
     * not need that slot back. */
    smp_stop = 1;
    return 1;
}

/* No address space is ever mapped at this physical address: frames come from
 * RAM below the physmap limit, so a shootdown naming it must reach nobody. */
#define SMP64_BOGUS_SPACE 0x0000FFFF00000000ull

/* A full-space shootdown has to reach every other CPU that could have the
 * space cached, be acknowledged, and not be a silent no-op. The counters are
 * per CPU for the same reason the hits above are. */
static int test_smp_tlb(void) {
    u32 cpus = smp64_cpu_count();
    u32 targets;
    u32 timeouts;
    u64 before = 0;
    u64 after = 0;

    if (cpus < 2) {
        k64_puts("HAKU64-SMP-TLB-SKIP: uniprocessor\r\n");
        return 1;
    }
    for (u32 i = 0; i < cpus; i++) before += cpus64[i].flushes;
    timeouts = smp64_tlb_timeouts();

    /* A space no CPU runs costs one sequence number and no IPI. */
    if (smp64_tlb_shootdown(SMP64_BOGUS_SPACE) != 0) return 0;
    if (smp64_tlb_timeouts() != timeouts) return 0;

    targets = smp64_tlb_shootdown(0);          /* every other CPU */
    if (targets != cpus - 1) return 0;
    if (smp64_tlb_timeouts() != timeouts) return 0;

    for (u32 i = 0; i < cpus; i++) after += cpus64[i].flushes;
    if (after - before != (u64)targets) return 0;

    k64_puts("HAKU64-SMP-TLB-OK: targets=");
    k64_dec(targets);
    k64_puts(" flushes=");
    k64_dec(after - before);
    k64_puts(" timeouts=0\r\n");
    return 1;
}

/* Hand-assembled ring-3 program:
 *
 *   mov eax, SYS_WRITE ; mov edi, 1 ; mov rsi, USER_DATA_ADDR
 *   mov edx, 5         ; int 0x80
 *   mov eax, SYS_EXIT  ; xor edi, edi ; int 0x80
 *   jmp $
 *
 * Writing it out byte by byte keeps this test free of a second toolchain:
 * the point is ring-3 entry and the raw INT 0x80 path with three arguments.
 * The ELF64 test below covers the six-argument ABI and the wider syscall
 * table. */
static u32 build_user_program(u8 *code) {
    u32 n = 0;
    u32 i;

    code[n++] = 0xB8;                 /* mov eax, imm32 */
    code[n++] = (u8)K64_SYS_WRITE;
    code[n++] = 0; code[n++] = 0; code[n++] = 0;
    code[n++] = 0xBF;                 /* mov edi, imm32 */
    code[n++] = 1;
    code[n++] = 0; code[n++] = 0; code[n++] = 0;
    code[n++] = 0x48; code[n++] = 0xBE;   /* mov rsi, imm64 */
    for (i = 0; i < 8; i++) code[n++] = (u8)(USER_DATA_ADDR >> (8 * i));
    code[n++] = 0xBA;                 /* mov edx, imm32 */
    code[n++] = 5;
    code[n++] = 0; code[n++] = 0; code[n++] = 0;
    code[n++] = 0xCD; code[n++] = 0x80;   /* int 0x80 */

    code[n++] = 0xB8;                 /* mov eax, imm32 */
    code[n++] = (u8)K64_SYS_EXIT;
    code[n++] = 0; code[n++] = 0; code[n++] = 0;
    code[n++] = 0x31; code[n++] = 0xFF;   /* xor edi, edi */
    code[n++] = 0xCD; code[n++] = 0x80;   /* int 0x80 */
    code[n++] = 0xEB; code[n++] = 0xFE;   /* jmp $ */
    return n;
}

static int test_user(void) {
    u64 space = paging64_create_space();
    u64 code = frame64_alloc();
    u64 data = frame64_alloc();
    u64 stack = frame64_alloc();
    u8 program[64];
    u32 length;
    int id;
    u64 deadline;

    if (!space || !code || !data || !stack) return 0;
    if (!paging64_map_space(space, USER_CODE_ADDR, code, 0, 1, 1)) return 0;
    if (!paging64_map_space(space, USER_DATA_ADDR, data, 1, 1, 0)) return 0;
    if (!paging64_map_space(space, USER_STACK_PAGE, stack, 1, 1, 0)) return 0;

    length = build_user_program(program);
    memcpy(phys_to_virt64(code), program, length);
    memcpy(phys_to_virt64(data), "RING3", 5);

    id = task64_create_user(USER_CODE_ADDR, USER_STACK_TOP, space);
    if (id < 0) return 0;

    deadline = timer64_ticks() + 200;
    while (task64_state(id) != K64_TASK_DONE && timer64_ticks() < deadline)
        cpu_pause64();
    if (task64_state(id) != K64_TASK_DONE) return 0;
    if (task64_exit_status(id) != 0) return 0;
    if (sys64_count() < 2) return 0;

    /* The task is done and the scheduler is back on the boot context, so
     * its space and pages can be released; the kernel stack stays with the
     * dead task slot for now. */
    paging64_destroy_space(space);
    frame64_free(code);
    frame64_free(data);
    frame64_free(stack);
    return 1;
}

/* --------------------------------------------------------- NX user fetch
 * EFER.NXE is on, data and stack pages are mapped with the NX bit, and a
 * ring-3 fetch from one must fault. The fault handler now terminates the
 * task instead of halting, so the boot context resumes and can inspect why
 * the task stopped. */
#define NX_CODE_ADDR  (K64_USER_BASE + 0x4000)
#define NX_DATA_ADDR  (K64_USER_BASE + 0x5000)
#define NX_STACK_PAGE (K64_USER_BASE + 0x6000)
#define NX_STACK_TOP  (K64_USER_BASE + 0x7000)

static int test_nx(void) {
    u64 space = paging64_create_space();
    u64 code = frame64_alloc();
    u64 data = frame64_alloc();
    u64 stack = frame64_alloc();
    u8 program[16];
    u32 length = 0;
    u32 faults_before = exc64_count(14);
    int id;
    u64 deadline;

    if (!space || !code || !data || !stack) return 0;
    if (!paging64_map_space(space, NX_CODE_ADDR, code, 0, 1, 1)) return 0;
    if (!paging64_map_space(space, NX_DATA_ADDR, data, 1, 1, 0)) return 0;
    if (!paging64_map_space(space, NX_STACK_PAGE, stack, 1, 1, 0)) return 0;

    program[length++] = 0x48;                 /* mov rax, imm64 */
    program[length++] = 0xB8;
    for (u32 i = 0; i < 8; i++)
        program[length++] = (u8)(NX_DATA_ADDR >> (8 * i));
    program[length++] = 0xFF;                 /* jmp rax */
    program[length++] = 0xE0;
    program[length++] = 0xEB;                 /* jmp $ */
    program[length++] = 0xFE;
    memcpy(phys_to_virt64(code), program, length);

    id = task64_create_user(NX_CODE_ADDR, NX_STACK_TOP, space);
    if (id < 0) return 0;

    deadline = timer64_ticks() + 200;
    while (task64_state(id) != K64_TASK_DONE && timer64_ticks() < deadline)
        cpu_pause64();
    if (task64_state(id) != K64_TASK_DONE) return 0;
    if (task64_fault_vector(id) != 14) return 0;
    if ((task64_fault_address(id) & K64_PAGE_MASK) != NX_DATA_ADDR) return 0;
    if (exc64_count(14) <= faults_before) return 0;

    k64_puts("HAKU64-NX-OK: user fetch faulted vector=14 addr=");
    k64_hex(task64_fault_address(id));
    k64_puts("\r\n");

    paging64_destroy_space(space);
    frame64_free(code);
    frame64_free(data);
    frame64_free(stack);
    return 1;
}

/* --------------------------------------------------------- ELF64 user image
 * The embedded executable comes from kernel/arch/x86_64/user/ring3_elf64.asm
 * through tools/mkelf64.py. Every rejection case starts from a fresh copy of
 * the valid image and changes one field. */
static int expect_reject64(u8 *image, u64 size, const char *what) {
    loaded_elf64_t loaded;

    if (elf64_load(image, size, &loaded)) {
        k64_puts("HAKU64-ELF-REJECT-FAIL: accepted ");
        k64_puts(what);
        k64_puts("\r\n");
        elf64_unload(&loaded);
        return 0;
    }
    if (memcmp(elf64_last_error(), "no error", 8) == 0) {
        k64_puts("HAKU64-ELF-REJECT-FAIL: no reason for ");
        k64_puts(what);
        k64_puts("\r\n");
        return 0;
    }
    return 1;
}

static int test_elf64_reject(void) {
    u64 size = (u64)(user64_image_end - user64_image);
    u8 *copy = (u8 *)kmalloc64(size);
    elf64_header_t good_header;
    elf64_phdr_t good_phdrs[2];
    elf64_header_t *header;
    elf64_phdr_t *phdrs;
    int ok = 1;

    if (!copy) return 0;
    memcpy(copy, user64_image, size);
    header = (elf64_header_t *)copy;
    if (header->phnum < 2) {
        kfree64(copy);
        return 0;
    }
    memcpy(&good_header, header, sizeof(good_header));
    memcpy(good_phdrs, copy + header->phoff, sizeof(good_phdrs));
    phdrs = (elf64_phdr_t *)(copy + header->phoff);

    header->ident[4] = 1;                  /* ELFCLASS32 */
    if (!expect_reject64(copy, size, "a 32-bit class")) ok = 0;
    memcpy(header, &good_header, sizeof(good_header));

    header->machine = 3;                   /* EM_386 */
    if (!expect_reject64(copy, size, "the wrong machine")) ok = 0;
    memcpy(header, &good_header, sizeof(good_header));

    phdrs[0].flags = 7;                    /* R+W+X */
    if (!expect_reject64(copy, size, "a writable executable segment")) ok = 0;
    memcpy(phdrs, good_phdrs, sizeof(good_phdrs));

    header->entry = K64_USER_STACK_TOP;    /* inside no segment */
    if (!expect_reject64(copy, size, "an entry outside the code")) ok = 0;
    memcpy(header, &good_header, sizeof(good_header));

    phdrs[0].offset = size;                /* past the end of the file */
    if (!expect_reject64(copy, size, "a segment past end of file")) ok = 0;
    memcpy(phdrs, good_phdrs, sizeof(good_phdrs));

    if (!expect_reject64(copy, 32, "a truncated header")) ok = 0;

    kfree64(copy);
    return ok;
}

/* The namespace root is the RAM initramfs, and the FAT12 volume is mounted
 * at /disk. Both seed HELLO.TXT with the same 16-byte marker and PATTERN.BIN
 * with three pages of a byte pattern, so reading all four through one cache
 * proves the mount table, the path walk and a multi-page file at once; the
 * 37/11 pattern is the formula tools/mkfat12.py and tools/mkcpio.py seed. */
static u8 disk_pattern(u64 offset) {
    return (u8)((offset * 37u + 11u) & 0xFFu);
}

static int check_pattern(const char *path, int pages) {
    u8 pattern[32];
    int file = fs64_lookup(path);

    if (file < 0 || fs64_pages(file) != (u64)pages) return 0;
    if (fs64_read(file, 0x1000, pattern, sizeof(pattern)) !=
        sizeof(pattern))
        return 0;
    for (u32 i = 0; i < sizeof(pattern); i++)
        if (pattern[i] != disk_pattern(0x1000 + i)) return 0;
    fs64_release(file);
    return 1;
}

static int check_marker(const char *path) {
    static const char marker[16] = "HAKU64-FILE-OK\r\n";
    char hello[16];
    int file = fs64_lookup(path);

    if (file < 0 || fs64_size(file) != sizeof(hello)) return 0;
    if (fs64_read(file, 0, hello, sizeof(hello)) != sizeof(hello)) return 0;
    fs64_release(file);
    return memcmp(hello, marker, sizeof(hello)) == 0;
}

static int test_fs(void) {
    if (!check_marker("/HELLO.TXT")) return 0;
    if (!check_marker("/disk/HELLO.TXT")) return 0;
    if (fs64_lookup("/missing.txt") >= 0) return 0;
    if (!check_pattern("/PATTERN.BIN", 3)) return 0;
    if (!check_pattern("/disk/PATTERN.BIN", 3)) return 0;
    return 1;
}

/* The mount table: /disk is the FAT12 volume, / is the RAM initramfs, /proc
 * is procfs and /dev is devfs. fs64_init() built the table, and
 * initramfs64_init() filled the RAM root, so a path now names a backend
 * before it names a file. The test runs before the scheduler exists, so it
 * speaks to the descriptor table for task 0, exactly as the tests above do. */
static int test_vfs64(void) {
    static const char junk[] = "this is discarded";
    char buffer[8];
    char rel[VFS64_REL_MAX];
    char name[FS64_NAME_MAX];
    u64 size;
    u32 ino, mount, next = 0;
    int fd, error = 0, kind, entry_kind, result, slot, note;

    /* Four mounts, each winning exactly its own subtree: /dev must not claim
     * /device.txt, and a relative path names no mount at all. */
    if (vfs64_mount_count() != 4) return 0;
    if (memcmp(vfs64_mount_prefix(0), "/disk", 6) != 0 ||
        vfs64_mount_kind(0) != VFS64_MOUNT_FAT)
        return 0;
    if (memcmp(vfs64_mount_prefix(1), "/", 2) != 0 ||
        vfs64_mount_kind(1) != VFS64_MOUNT_RAM)
        return 0;
    if (memcmp(vfs64_mount_prefix(2), "/proc", 6) != 0 ||
        vfs64_mount_kind(2) != VFS64_MOUNT_PROC)
        return 0;
    if (memcmp(vfs64_mount_prefix(3), "/dev", 5) != 0 ||
        vfs64_mount_kind(3) != VFS64_MOUNT_DEV)
        return 0;
    if (vfs64_resolve("/dev/null", &mount, rel) != 0 ||
        mount != VFS64_MOUNT_DEV || memcmp(rel, "/null", 6) != 0)
        return 0;
    if (vfs64_resolve("/proc/meminfo", &mount, rel) != 0 ||
        mount != VFS64_MOUNT_PROC || memcmp(rel, "/meminfo", 9) != 0)
        return 0;
    if (vfs64_resolve("/disk/HELLO.TXT", &mount, rel) != 0 ||
        mount != VFS64_MOUNT_FAT || memcmp(rel, "/HELLO.TXT", 11) != 0)
        return 0;
    if (vfs64_resolve("/device.txt", &mount, rel) != 0 ||
        mount != VFS64_MOUNT_RAM || memcmp(rel, "/device.txt", 12) != 0)
        return 0;
    if (vfs64_resolve("dev/null", &mount, rel) == 0) return 0;

    /* /dev/null accepts writes and reads back end-of-file. */
    fd = fs64_open_fd(0, "/dev/null", K64_O_RDWR, &error);
    if (fd < 0) return 0;
    if (fs64_fd_dev_write(0, fd, junk, sizeof(junk) - 1) !=
        (int)(sizeof(junk) - 1)) {
        fs64_fd_close(0, fd);
        return 0;
    }
    if (fs64_fd_dev_read(0, fd, buffer, sizeof(buffer)) != 0) {
        fs64_fd_close(0, fd);
        return 0;
    }
    fs64_fd_close(0, fd);

    /* /dev/zero fills even a buffer that was not zero. */
    memset(buffer, 0xAA, sizeof(buffer));
    fd = fs64_open_fd(0, "/dev/zero", K64_O_RDONLY, &error);
    if (fd < 0) return 0;
    if (fs64_fd_dev_read(0, fd, buffer, sizeof(buffer)) !=
        (int)sizeof(buffer)) {
        fs64_fd_close(0, fd);
        return 0;
    }
    fs64_fd_close(0, fd);
    for (u32 i = 0; i < sizeof(buffer); i++)
        if (buffer[i] != 0) return 0;

    /* /dev/console is the implicit console, reached by name. */
    fd = fs64_open_fd(0, "/dev/console", K64_O_RDWR, &error);
    if (fd < 0) return 0;
    if (!fs64_fd_console(0, fd)) {
        fs64_fd_close(0, fd);
        return 0;
    }
    fs64_fd_close(0, fd);

    /* /dev is a directory; the devices are character files with inodes
     * above the FAT12 range. */
    if (fs64_stat_path("/dev", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_DIR || ino != VFS64_DEV_INO_BASE)
        return 0;
    if (fs64_stat_path("/dev/null", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_CHAR || ino != VFS64_DEV_INO_BASE + 1u)
        return 0;
    if (fs64_stat_path("/disk", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_DIR)
        return 0;

    /* Listing comes back in mount order and then ends. */
    result = fs64_dir_entries("/dev", 0, name, &ino, &entry_kind, &next);
    if (result != 1 || entry_kind != FS64_KIND_CHAR ||
        memcmp(name, "null", 5) != 0) return 0;
    result = fs64_dir_entries("/dev", next, name, &ino, &entry_kind, &next);
    if (result != 1 || entry_kind != FS64_KIND_CHAR ||
        memcmp(name, "zero", 5) != 0) return 0;
    result = fs64_dir_entries("/dev", next, name, &ino, &entry_kind, &next);
    if (result != 1 || entry_kind != FS64_KIND_CHAR ||
        memcmp(name, "console", 8) != 0) return 0;
    if (fs64_dir_entries("/dev", next, name, &ino, &entry_kind, &next) != 0)
        return 0;

    /* The devices are read-only as a namespace: a device is not a place to
     * create, remove, rename or truncate things. */
    if (fs64_unlink("/dev/null") != -HAKU_EACCES) return 0;
    if (fs64_create_dir("/dev/tmp") != -HAKU_EACCES) return 0;
    if (fs64_rename("/dev/null", "/NULL") != -HAKU_EACCES) return 0;
    if (fs64_rmdir("/dev") != -HAKU_EACCES) return 0;
    if (fs64_stat_path("/dev/missing", &size, &ino, &kind) != -HAKU_ENOENT)
        return 0;

    /* The RAM root is writable: create, write, read back through a fresh
     * lookup and unlink. A name that does not fit FAT12's 8.3 form proves
     * the root really is not the disk. */
    fd = fs64_open_fd(0, "/vfs-note.txt",
                      K64_O_CREAT | K64_O_TRUNC | K64_O_RDWR, &error);
    if (fd < 0) return 0;
    slot = fs64_fd_file(0, fd);
    if (slot < 0 ||
        fs64_write(slot, 0, junk, sizeof(junk) - 1) != sizeof(junk) - 1) {
        fs64_fd_close(0, fd);
        return 0;
    }
    fs64_fd_close(0, fd);

    note = fs64_lookup("/vfs-note.txt");
    if (note < 0 || fs64_size(note) != sizeof(junk) - 1) return 0;
    if (fs64_read(note, 0, buffer, 4) != 4 ||
        memcmp(buffer, junk, 4) != 0) return 0;
    fs64_release(note);

    /* Symlinks on the RAM root: lstat sees the link itself (S_IFLNK-sized
     * target), stat/open follow it, readlink returns the stored target, a
     * relative target resolves against the link's directory, and a target
     * on another mount (/disk) crosses the mount table. */
    if (fs64_symlink("vfs-note.txt", "/vfs-link") != 0) return 0;
    if (fs64_lstat_path("/vfs-link", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_LINK || size != 12)
        return 0;
    if (fs64_stat_path("/vfs-link", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_FILE || size != sizeof(junk) - 1)
        return 0;
    {
        char target[FS64_NAME_MAX];
        u32 length = 0;

        if (fs64_readlink("/vfs-link", target, sizeof(target), &length) != 0 ||
            length != 12 || memcmp(target, "vfs-note.txt", 12) != 0)
            return 0;
    }
    fd = fs64_open_fd(0, "/vfs-link", K64_O_RDONLY, &error);
    if (fd < 0) return 0;
    if (fs64_fd_file(0, fd) < 0 ||
        fs64_read(fs64_fd_file(0, fd), 0, buffer, 4) != 4 ||
        memcmp(buffer, junk, 4) != 0) {
        fs64_fd_close(0, fd);
        return 0;
    }
    fs64_fd_close(0, fd);

    if (fs64_symlink("/disk/HELLO.TXT", "/vfs-abs") != 0) return 0;
    if (fs64_stat_path("/vfs-abs", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_FILE || size != 16)
        return 0;
    /* A link that points at itself must be refused, not followed forever. */
    if (fs64_symlink("vfs-loop", "/vfs-loop") != 0) return 0;
    if (fs64_stat_path("/vfs-loop", &size, &ino, &kind) != -HAKU_ELOOP)
        return 0;
    if (fs64_unlink("/vfs-link") != 0 || fs64_unlink("/vfs-abs") != 0 ||
        fs64_unlink("/vfs-loop") != 0)
        return 0;
    if (fs64_unlink("/vfs-note.txt") != 0) return 0;
    if (fs64_lookup("/vfs-note.txt") >= 0) return 0;
    return 1;
}

/* Read a generated procfs file into `buffer` through a cache lookup. */
static int proc_read(const char *path, char *buffer, u32 capacity,
                     u32 *length) {
    u64 size;
    int file = fs64_lookup(path);

    if (file < 0) return 0;
    size = fs64_size(file);
    if (size == 0 || size > capacity ||
        fs64_read(file, 0, buffer, size) != size) {
        fs64_release(file);
        return 0;
    }
    fs64_release(file);
    if (length) *length = (u32)size;
    return 1;
}

/* /proc is generated at open time from kernel counters, and is read-only.
 * The test opens each documented entry, checks the shape of the content and
 * proves every mutation is refused rather than silently creating a file. */
static int test_procfs(void) {
    static const char cmdline[] = "/INIT.ELF\n";
    char buffer[PROCFS64_CONTENT_MAX];
    char name[FS64_NAME_MAX];
    u64 size;
    u32 ino, next = 0, length;
    int kind, entry_kind, result, fd, slot, error = 0;

    /* The mount point is a directory with an inode of its own, and each
     * file's inode identifies its entry number. */
    if (fs64_stat_path("/proc", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_DIR || ino != PROCFS64_INO_BASE + 1u)
        return 0;
    if (fs64_stat_path("/proc/meminfo", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_FILE || size == 0 ||
        ino != PROCFS64_INO_BASE + PROCFS64_MEMINFO + 1u)
        return 0;
    if (fs64_stat_path("/proc/self", &size, &ino, &kind) != 0 ||
        kind != FS64_KIND_DIR)
        return 0;
    if (fs64_stat_path("/proc/missing", &size, &ino, &kind) != -HAKU_ENOENT)
        return 0;

    /* meminfo names the counters the kernel keeps. */
    if (!proc_read("/proc/meminfo", buffer, sizeof(buffer), &length))
        return 0;
    if (memcmp(buffer, "MemTotal: ", 10) != 0) return 0;
    {
        u32 lines = 0;

        for (u32 i = 0; i < length; i++)
            if (buffer[i] == '\n') lines++;
        if (lines != 5) return 0;
    }

    /* uptime is "seconds.hundredths seconds.hundredths\n" with digits,
     * dots and spaces only. */
    if (!proc_read("/proc/uptime", buffer, sizeof(buffer), &length))
        return 0;
    {
        u32 dots = 0, newlines = 0;

        for (u32 i = 0; i < length; i++) {
            if (buffer[i] == '.') {
                dots++;
                continue;
            }
            if (buffer[i] == '\n') {
                newlines++;
                continue;
            }
            if (buffer[i] != ' ' && (buffer[i] < '0' || buffer[i] > '9'))
                return 0;
        }
        if (dots != 2 || newlines != 1) return 0;
    }

    if (!proc_read("/proc/self/cmdline", buffer, sizeof(buffer), &length))
        return 0;
    if (length != sizeof(cmdline) - 1u ||
        memcmp(buffer, cmdline, length) != 0)
        return 0;

    /* Listing /proc comes back in table order and then ends. */
    result = fs64_dir_entries("/proc", 0, name, &ino, &entry_kind, &next);
    if (result != 1 || entry_kind != FS64_KIND_FILE ||
        memcmp(name, "meminfo", 8) != 0) return 0;
    result = fs64_dir_entries("/proc", next, name, &ino, &entry_kind, &next);
    if (result != 1 || entry_kind != FS64_KIND_FILE ||
        memcmp(name, "uptime", 7) != 0) return 0;
    result = fs64_dir_entries("/proc", next, name, &ino, &entry_kind, &next);
    if (result != 1 || entry_kind != FS64_KIND_DIR ||
        memcmp(name, "self", 5) != 0) return 0;
    if (fs64_dir_entries("/proc", next, name, &ino, &entry_kind, &next) != 0)
        return 0;
    result = fs64_dir_entries("/proc/self", 0, name, &ino, &entry_kind, &next);
    if (result != 1 || entry_kind != FS64_KIND_FILE ||
        memcmp(name, "cmdline", 8) != 0) return 0;
    if (fs64_dir_entries("/proc/self", next, name, &ino, &entry_kind,
                         &next) != 0)
        return 0;

    /* A descriptor reads the generated page, and a directory descriptor
     * remembers that /proc is its path. */
    fd = fs64_open_fd(0, "/proc/meminfo", K64_O_RDONLY, &error);
    if (fd < 0) return 0;
    slot = fs64_fd_file(0, fd);
    if (slot < 0 || fs64_read(slot, 0, buffer, 10) != 10 ||
        memcmp(buffer, "MemTotal: ", 10) != 0) {
        fs64_fd_close(0, fd);
        return 0;
    }
    fs64_fd_close(0, fd);

    fd = fs64_open_fd(0, "/proc", K64_O_DIRECTORY, &error);
    if (fd < 0 || !fs64_fd_is_dir(0, fd)) {
        if (fd >= 0) fs64_fd_close(0, fd);
        return 0;
    }
    fs64_fd_close(0, fd);
    if (fs64_open_fd(0, "/proc", K64_O_RDONLY, &error) >= 0) return 0;
    if (error != -HAKU_EISDIR) return 0;

    /* Generated files are read-only: no open for writing, no truncate, no
     * create, remove or rename. */
    if (fs64_open_fd(0, "/proc/meminfo", K64_O_WRONLY, &error) >= 0)
        return 0;
    if (error != -HAKU_EACCES) return 0;
    if (fs64_unlink("/proc/meminfo") != -HAKU_EACCES) return 0;
    if (fs64_create_dir("/proc/tmp") != -HAKU_EACCES) return 0;
    if (fs64_rename("/proc/meminfo", "/proc/tmp") != -HAKU_EACCES) return 0;
    if (fs64_rmdir("/proc/self") != -HAKU_EACCES) return 0;
    return 1;
}

/* The kernel writes /disk/NOTE.TXT through a descriptor and closes it: a new
 * lookup then has to read the bytes back from the volume, not from the cache
 * slot that is still open. The host check reads the same file with
 * tools/lsfat12.py, so this is the on-disk write proof. */
static int test_disk_note(void) {
    static const char expected[16] = "HAKU64-DISK-OK\r\n";
    char note[16];
    int fd, file, slot, error = 0;

    fd = fs64_open_fd(0, "/disk/NOTE.TXT",
                      K64_O_CREAT | K64_O_TRUNC | K64_O_WRONLY, &error);
    if (fd < 0) return 0;
    slot = fs64_fd_file(0, fd);
    if (slot < 0) {
        fs64_fd_close(0, fd);
        return 0;
    }
    if (fs64_write(slot, 0, expected, sizeof(note)) != sizeof(note)) {
        fs64_fd_close(0, fd);
        return 0;
    }
    fs64_fd_close(0, fd);

    file = fs64_lookup("/disk/NOTE.TXT");
    if (file < 0 || fs64_size(file) != sizeof(note)) return 0;
    if (fs64_read(file, 0, note, sizeof(note)) != sizeof(note)) return 0;
    fs64_release(file);
    if (memcmp(note, expected, sizeof(note)) != 0) return 0;

    k64_puts("HAKU64-DISK-OK: /disk/NOTE.TXT read back after close\r\n");
    return 1;
}

/* Size of a path through the cache, releasing the lookup so the eight cache
 * slots are not pinned by the boot report. */
static u64 path_size64(const char *path) {
    int file = fs64_lookup(path);
    u64 size;

    if (file < 0) return 0;
    size = fs64_size(file);
    fs64_release(file);
    return size;
}

/* X64MOD.HKM is the packed x86-64 demo. Reading it from the volume and
 * loading it exercises the whole host-to-ring-0 path: CONTAINER header,
 * relocation of amd64 data and call sites, export lookup, then a call into
 * module code that logs, reads ticks and uses the heap. The duplicate-name,
 * bad-magic and truncated-size loads prove the loader rejects what it should
 * instead of trusting the file. */
static int test_module(void) {
    static const char device_text[] = "HAKU64-MODULE-DEV-OK\r\n";
    static const char junk[] = "discarded";
    u8 *image;
    u64 size, dev_size;
    u32 ino;
    int file, kind;
    int ok = 1;

    file = fs64_lookup("/X64MOD.HKM");
    if (file < 0) return 0;
    size = fs64_size(file);
    if (size < HAKU_MODULE_HEADER_SIZE || size > HAKU_MODULE_MAX_FILE)
        return 0;
    image = (u8 *)kmalloc64(size);
    if (!image) return 0;
    if (fs64_read(file, 0, image, size) != size) {
        kfree64(image);
        return 0;
    }

    if (module64_load(image, (u32)size) != 0 || module64_count() != 1)
        ok = 0;

    /* The module published /dev/hello through the capability call. It is a
     * real character device: reads return the module's marker, writes are
     * discarded, and an open descriptor pins the module image. */
    if (ok) {
        int fd, error = 0;

        if (fs64_stat_path("/dev/hello", &dev_size, &ino, &kind) != 0 ||
            kind != FS64_KIND_CHAR ||
            ino != VFS64_DEV_INO_BASE + VFS64_DEV_COUNT + 1u ||
            vfs64_dev_count() != VFS64_DEV_COUNT + 1u)
            ok = 0;
        fd = ok ? fs64_open_fd(0, "/dev/hello", K64_O_RDWR, &error) : -1;
        if (ok && fd < 0) ok = 0;
        if (ok) {
            char hello[sizeof(device_text)];

            if (fs64_fd_dev_read(0, fd, hello, sizeof(hello)) !=
                    (int)(sizeof(device_text) - 1u) ||
                memcmp(hello, device_text, sizeof(device_text) - 1u) != 0 ||
                fs64_fd_dev_write(0, fd, junk, sizeof(junk) - 1u) !=
                    (int)(sizeof(junk) - 1u))
                ok = 0;
        }
        /* A descriptor still on the device is what makes unload -EBUSY. */
        if (ok && module64_unload("HAKU-X64") != -HAKU_EBUSY) ok = 0;
        if (ok && module64_count() != 1) ok = 0;
        if (fd >= 0) fs64_fd_close(0, fd);
        /* CLOSE releases the open count; the node itself is still there. */
        if (ok && fs64_stat_path("/dev/hello", &dev_size, &ino, &kind) != 0)
            ok = 0;
    }

    if (ok && module64_load(image, (u32)size) != -HAKU_EEXIST)
        ok = 0;
    else if (ok && module64_load(image, HAKU_MODULE_HEADER_SIZE - 1u) !=
                      -HAKU_EINVAL)
        ok = 0;
    else if (ok) {
        image[0] ^= 0xFFu;
        if (module64_load(image, (u32)size) != -HAKU_EINVAL)
            ok = 0;
        image[0] ^= 0xFFu;
    }
    if (ok && module64_unload("HAKU-X64") != 0) ok = 0;
    if (ok && module64_count() != 0) ok = 0;
    /* Unload detached the device with the image, so nothing dangles. */
    if (ok && vfs64_dev_count() != VFS64_DEV_COUNT) ok = 0;
    if (ok && fs64_stat_path("/dev/hello", &dev_size, &ino, &kind) !=
                  -HAKU_ENOENT)
        ok = 0;
    if (ok && module64_unload("HAKU-X64") != -HAKU_ENOENT) ok = 0;

    kfree64(image);
    if (!ok) return 0;

    k64_puts("HAKU64-MODULE-REJECT-OK: duplicate, truncated and bad magic"
             " refused\r\n");
    k64_puts("HAKU64-MODULE-DEV-OK: /dev/hello read, write dumped,"
             " unload -EBUSY while open\r\n");
    return 1;
}

/* ROMFS.HKM is the same C source as the 32-bit /rom, repacked for amd64. The
 * test drives the whole capability chain from ring 0: the module registers a
 * vfs_ops table and mounts it at /rom while its init hook runs, the VFS routes
 * stat/open/read/opendir/readdir to module code, a read-only mount refuses
 * every mutation with -EROFS, and an open descriptor on the mount makes
 * delete_module answer -EBUSY. It stays mounted across test_libc64() so the
 * ring-3 program can read it too; test_module_fs_release() unloads it after
 * that program has exited. */
static int test_module_fs(void) {
    static const char readme_text[] =
        "Haku romfs: a read-only filesystem served by a loadable module.\n";
    static const char version_text[] = "romfs 1.0 (haku module)\n";
    u8 *image;
    u64 size;
    u32 ino;
    int file, kind, fd = -1, dirfd = -1, ok = 1;
    int error = 0;
    const char *stage = "lookup";

    if (vfs64_mount_count() != 4 || module64_count() != 0) return 0;
    file = fs64_lookup("/ROMFS.HKM");
    if (file < 0) return 0;
    size = fs64_size(file);
    if (size < HAKU_MODULE_HEADER_SIZE || size > HAKU_MODULE_MAX_FILE) {
        fs64_release(file);
        return 0;
    }
    image = (u8 *)kmalloc64(size);
    if (!image) {
        fs64_release(file);
        return 0;
    }
    if (fs64_read(file, 0, image, size) != size) {
        kfree64(image);
        fs64_release(file);
        return 0;
    }
    fs64_release(file);

    if (module64_load(image, (u32)size) != 0) ok = 0;
    kfree64(image);
    stage = "mount";
    if (ok && (module64_count() != 1 || vfs64_mount_count() != 5)) ok = 0;
    if (ok) {
        u32 mount = 0;

        for (; mount < vfs64_mount_count(); mount++)
            if (memcmp(vfs64_mount_prefix(mount), "/rom", 5) == 0) break;
        if (mount >= vfs64_mount_count() ||
            vfs64_mount_kind(mount) != VFS64_MOUNT_MODULE)
            ok = 0;
    }

    if (ok && (fs64_stat_path("/rom", &size, &ino, &kind) != 0 ||
               kind != FS64_KIND_DIR)) {
        stage = "stat-root";
        ok = 0;
    }
    if (ok && (fs64_stat_path("/rom/README", &size, &ino, &kind) != 0 ||
               kind != FS64_KIND_FILE || size == 0 ||
               size > sizeof(readme_text) - 1u)) {
        stage = "stat-readme";
        ok = 0;
    }

    if (ok) {
        fd = fs64_open_fd(0, "/rom/README", K64_O_RDONLY, &error);
        if (fd < 0) {
            stage = "open";
            ok = 0;
        }
    }
    if (ok) {
        char text[128];
        int got = fs64_fd_module_read(0, fd, text, sizeof(text) - 1u);

        if (got != (int)(sizeof(readme_text) - 1u) ||
            memcmp(text, readme_text, sizeof(readme_text) - 1u) != 0) {
            stage = "read";
            ok = 0;
        }
    }

    /* A read-only mount refuses to open for writing before module code runs,
     * and every path mutation answers -EROFS from the backend. */
    if (ok) {
        error = 0;
        if (fs64_open_fd(0, "/rom/README", K64_O_WRONLY, &error) >= 0 ||
            error != -HAKU_EROFS) {
            stage = "ro-open";
            ok = 0;
        }
    }
    if (ok && fs64_unlink("/rom/README") != -HAKU_EROFS) {
        stage = "ro-unlink";
        ok = 0;
    }
    if (ok && fs64_rename("/rom/README", "/rom/OTHER") != -HAKU_EROFS) {
        stage = "ro-rename";
        ok = 0;
    }
    if (ok && fs64_create_dir("/rom/sub") != -HAKU_EROFS) {
        stage = "ro-mkdir";
        ok = 0;
    }
    if (ok && fs64_rmdir("/rom/README") != -HAKU_EROFS) {
        stage = "ro-rmdir";
        ok = 0;
    }

    if (ok) {
        char name[FS64_NAME_MAX];
        u32 next = 0, entry_ino = 0;
        int entry_kind = 0, entry;

        dirfd = fs64_open_fd(0, "/rom", K64_O_RDONLY | K64_O_DIRECTORY,
                             &error);
        if (dirfd < 0) {
            stage = "list-open";
            ok = 0;
        }
        if (ok) {
            entry = fs64_fd_entry(0, dirfd, 0, name, &entry_ino, &entry_kind,
                                  &next);
            if (entry != 1 || memcmp(name, "README", 7) != 0 ||
                entry_kind != FS64_KIND_FILE) {
                stage = "list-readme";
                ok = 0;
            }
        }
        if (ok) {
            entry = fs64_fd_entry(0, dirfd, next, name, &entry_ino,
                                  &entry_kind, &next);
            if (entry != 1 || memcmp(name, "VERSION", 8) != 0) {
                stage = "list-version";
                ok = 0;
            }
        }
        if (ok &&
            fs64_fd_entry(0, dirfd, next, name, &entry_ino, &entry_kind,
                          &next) != 0) {
            stage = "list-end";
            ok = 0;
        }
    }

    /* VERSION is reachable by name as well, not only through readdir. */
    if (ok) {
        char text[32];
        int vfd = fs64_open_fd(0, "/rom/VERSION", K64_O_RDONLY, &error);
        int got = vfd < 0 ? -1
                          : fs64_fd_module_read(0, vfd, text, sizeof(text) - 1u);

        stage = "version";
        if (vfd < 0) {
            ok = 0;
        } else {
            if (got != (int)(sizeof(version_text) - 1u) ||
                memcmp(text, version_text, sizeof(version_text) - 1u) != 0)
                ok = 0;
            fs64_fd_close(0, vfd);
        }
    }

    /* Both descriptors are live, so the module that owns the callbacks and
     * the mount table cannot be unloaded yet. */
    if (ok) {
        stage = "busy";
        if (module64_unload("HAKU-ROMFS") != -HAKU_EBUSY) ok = 0;
    }
    if (ok && module64_count() != 1) {
        stage = "count";
        ok = 0;
    }

    if (dirfd >= 0) fs64_fd_close(0, dirfd);
    if (fd >= 0) fs64_fd_close(0, fd);
    if (!ok) {
        k64_puts("HAKU64-MODULE-FS-FAIL: stage=");
        k64_puts(stage);
        k64_puts("\r\n");
        return 0;
    }

    k64_puts("HAKU64-MODULE-FS-OK: /rom README/VERSION listed, mutations"
             " -EROFS, unload -EBUSY while open\r\n");
    return 1;
}

/* Called after the ring-3 program exits: unloading the module must detach
 * the mount before the image is freed, so /rom and its files disappear. */
static int test_module_fs_release(void) {
    u64 size;
    u32 ino;
    int kind;

    if (module64_count() != 1) return 0;
    if (module64_unload("HAKU-ROMFS") != 0) return 0;
    if (module64_count() != 0 || vfs64_mount_count() != 4) return 0;
    if (fs64_stat_path("/rom", &size, &ino, &kind) != -HAKU_ENOENT)
        return 0;
    if (fs64_stat_path("/rom/README", &size, &ino, &kind) != -HAKU_ENOENT)
        return 0;

    k64_puts("HAKU64-MODULE-FS-RELEASE-OK: unload removed /rom\r\n");
    return 1;
}

/* /AP64.ELF is the same user library linked into a tiny ring-3 probe. The
 * kernel places it on CPU 1 before /INIT.ELF runs, then waits here on the
 * bootstrap processor. Everything the probe prints and every syscall it
 * makes therefore goes through CPU 1's current task, TSS, FS base and APIC
 * timer; the marker below only closes the handshake once the task is gone. */
static int test_ap_user64(void) {
    static const char path[] = "/AP64.ELF";
    u64 size;
    u64 deadline;
    u8 *image;
    int file, id;
    loaded_elf64_t loaded;

    if (smp64_cpu_count() < 2 || !cpus64[1].online) {
        k64_puts("HAKU64-AP-SKIP: one CPU online\r\n");
        return 1;
    }

    file = fs64_lookup(path);
    if (file < 0) return 0;
    size = fs64_size(file);
    if (size == 0 || size > (u64)FS64_PAGE_MAX * K64_PAGE_SIZE) return 0;
    image = (u8 *)kmalloc64(size);
    if (!image) return 0;
    if (fs64_read(file, 0, image, size) != size) {
        kfree64(image);
        return 0;
    }
    if (!elf64_load(image, size, &loaded)) {
        k64_puts("HAKU64-AP-FAIL: ");
        k64_puts(elf64_last_error());
        k64_puts("\r\n");
        kfree64(image);
        return 0;
    }
    kfree64(image);
    if (sys64_build_init_stack(&loaded, path)) {
        elf64_unload(&loaded);
        return 0;
    }

    id = task64_create_user_on(1, loaded.entry, loaded.stack_top, loaded.space);
    if (id < 0) {
        elf64_unload(&loaded);
        return 0;
    }

    deadline = timer64_ticks() + 500;
    while (task64_state(id) != K64_TASK_DONE && timer64_ticks() < deadline)
        cpu_pause64();
    if (task64_state(id) != K64_TASK_DONE ||
        task64_exit_status(id) != 0) {
        k64_puts("HAKU64-AP-FAIL: task=");
        k64_dec(id);
        k64_puts(" state=");
        k64_dec(task64_state(id));
        k64_puts(" exit=");
        k64_dec(task64_exit_status(id));
        k64_puts("\r\n");
        elf64_unload(&loaded);
        return 0;
    }

    k64_puts("HAKU64-AP-RUN-OK: cpu=1 task=");
    k64_dec(id);
    k64_puts(" exit=0\r\n");
    elf64_unload(&loaded);
    return 1;
}

/* /INIT.ELF is the C program built against user/lib64. The kernel reads it
 * from the FAT12 volume, loads it through the ELF64 loader, builds the same
 * argc/argv/envp/auxv stack execve would and starts it at ring 3. Everything
 * the program prints after that comes from the user library: printf, malloc,
 * open/read/write, fork/wait4, mmap and clock_gettime. The marker
 * HAKU64-LIBC-OK is written by the program itself, not by this test. */
static int test_libc64(void) {
    static const char path[] = "/INIT.ELF";
    u64 size;
    u64 deadline;
    u8 *image;
    int file, id;
    loaded_elf64_t loaded;

    file = fs64_lookup(path);
    if (file < 0) return 0;
    size = fs64_size(file);
    /* This path goes through the page cache, so the cache's per-file bound
     * applies even though elf64_load() would accept a larger image. */
    if (size == 0 || size > (u64)FS64_PAGE_MAX * K64_PAGE_SIZE) return 0;
    image = (u8 *)kmalloc64(size);
    if (!image) return 0;
    if (fs64_read(file, 0, image, size) != size) {
        kfree64(image);
        return 0;
    }
    if (!elf64_load(image, size, &loaded)) {
        k64_puts("HAKU64-LIBC-FAIL: ");
        k64_puts(elf64_last_error());
        k64_puts("\r\n");
        kfree64(image);
        return 0;
    }
    kfree64(image);

    /* The kernel launch and execve must agree on the startup image, so this
     * uses the same argc/argv/envp/auxv builder. A program started this way
     * can find AT_PHDR and its PT_TLS just like an exec'd one. */
    if (sys64_build_init_stack(&loaded, path)) {
        k64_puts("HAKU64-LIBC-FAIL: could not build the start stack\r\n");
        elf64_unload(&loaded);
        return 0;
    }

    id = task64_create_user(loaded.entry, loaded.stack_top, loaded.space);
    if (id < 0) {
        elf64_unload(&loaded);
        return 0;
    }
    /* The first user task owns the screen from here: kernel markers keep
     * going to COM1 but no longer draw over the program. This is the 64-bit
     * counterpart of the 32-bit klog_mirror_display(0) handover. */
    console64_handover();

    /* The headless handshake types the erase/EOF/INTR lines, then seeds and
     * walks history and reviews scrollback -- about twenty monitor commands,
     * each with its own delay. 50 s leaves room for a slow CI runner while
     * still failing a program that never exits. */
    deadline = timer64_ticks() + 5000;
    while (task64_state(id) != K64_TASK_DONE && timer64_ticks() < deadline)
        cpu_pause64();
    if (task64_state(id) != K64_TASK_DONE) {
        k64_puts("HAKU64-LIBC-FAIL: /INIT.ELF did not finish\r\n");
        elf64_unload(&loaded);
        return 0;
    }
    if (task64_exit_status(id) != 0) {
        k64_puts("HAKU64-LIBC-FAIL: /INIT.ELF exit=");
        k64_dec(task64_exit_status(id));
        k64_puts("\r\n");
        elf64_unload(&loaded);
        return 0;
    }

    k64_puts("HAKU64-LIBC-RUN-OK: /INIT.ELF exit=0\r\n");
    elf64_unload(&loaded);
    return 1;
}

static int test_elf64(void) {
    loaded_elf64_t loaded;
    u64 size = (u64)(user64_image_end - user64_image);
    u64 before = sys64_count();
    u64 deadline;
    u64 phys;
    int id;

    if (!elf64_load(user64_image, size, &loaded)) {
        k64_puts("HAKU64-ELF-FAIL: ");
        k64_puts(elf64_last_error());
        k64_puts("\r\n");
        return 0;
    }
    if (loaded.entry == 0 || loaded.writable == 0 ||
        loaded.image_high <= loaded.image_low) {
        elf64_unload(&loaded);
        return 0;
    }

    /* The read-write segment's BSS tail must be zero before ring 3 runs. */
    phys = paging64_translate_space(loaded.space, loaded.writable);
    if (!phys || *(const volatile u32 *)phys_to_virt64(phys) != 0) {
        elf64_unload(&loaded);
        return 0;
    }

    k64_puts("HAKU64-ELF-OK: entry=");
    k64_hex(loaded.entry);
    k64_puts(" pages=");
    k64_dec(loaded.pages);
    k64_puts(" bss=");
    k64_hex(loaded.writable);
    k64_puts("\r\n");

    id = task64_create_user(loaded.entry, loaded.stack_top, loaded.space);
    if (id < 0) {
        elf64_unload(&loaded);
        return 0;
    }

    deadline = timer64_ticks() + 200;
    while (task64_state(id) != K64_TASK_DONE && timer64_ticks() < deadline)
        cpu_pause64();
    if (task64_state(id) != K64_TASK_DONE) return 0;
    if (task64_exit_status(id) != 0) {
        k64_puts("HAKU64-ELF-RUN-FAIL: exit=");
        k64_dec(task64_exit_status(id));
        k64_puts("\r\n");
        elf64_unload(&loaded);
        return 0;
    }

    /* The program makes more than a dozen calls: the success paths for
     * write, writev, getpid, clock_gettime, open/read/close/lseek, mmap,
     * munmap, mkdir, fork, wait4, clone and futex, plus the error matrix.
     * The bump pointer advanced by the two initial pages, the one-page
     * MAP_SHARED anonymous mapping, the three file mappings, the page the
     * fork test shares, the copy-on-write page and the two-page thread
     * stack (MAP_FIXED does not bump), which proves the mapping tests ran
     * even though munmap released the pages again. */
    if (sys64_count() < before + 10 ||
        task64_mmap_base(id) != K64_USER_MMAP_BASE + 10 * K64_PAGE_SIZE) {
        elf64_unload(&loaded);
        return 0;
    }

    /* The magic word is only in the image's BSS page if the program
     * actually reached the store, so it proves ring-3 execution rather
     * than a successful mapping. */
    phys = paging64_translate_space(loaded.space, loaded.writable);
    if (!phys || *(const volatile u32 *)phys_to_virt64(phys) != 0x48414B55u) {
        elf64_unload(&loaded);
        return 0;
    }

    k64_puts("HAKU64-ELF-RUN-OK: syscalls=");
    k64_dec(sys64_count() - before);
    k64_puts(" exit=0 bss=0x48414B55\r\n");

    /* The task is done and the scheduler is on the boot context again, so
     * its frames and address space can be released. Its kernel stack stays
     * with the dead task slot, like the ring-3 test above. */
    elf64_unload(&loaded);
    return 1;
}

/* A shell image carries /disk/INIT.CMD. Instead of running the headless
 * self-tests and halting, give PID 1 to static busybox with the command line
 * from that file, the same contract the 32-bit image uses. The shell is a
 * normal user task: it goes through the syscall layer, the FAT12 backend and
 * the console line discipline exactly like /INIT.ELF does. */
static void shell_boot64(void) {
    static const char cmd_path[] = "/disk/INIT.CMD";
    static const char image_path[] = "/disk/BUSYBOX";
    /* /bin holds the busybox applet links (--install -s /bin creates one per
     * applet, and /bin/busybox itself is seeded by the initramfs), so a bare
     * command name is found through PATH exactly like on the 32-bit shell. */
    static const char *envp[] = {"PATH=/bin:/disk", "HOME=/", "TERM=linux"};
    char line[512];
    const char *argv[8];
    u32 argc = 0;
    u32 at = 0;
    u8 *cmd = 0;
    u8 *image = 0;
    s64 cmd_size;
    s64 image_size;
    loaded_elf64_t loaded;
    int id;

    cmd_size = fs64_load_image(cmd_path, &cmd, sizeof(line) - 1u);
    if (cmd_size <= 0 || !cmd) k64_fail("shell boot command");
    memcpy(line, cmd, (u64)cmd_size);
    line[cmd_size] = 0;
    kfree64(cmd);

    /* One line, space separated, single or double quotes grouping a word that
     * contains spaces. No escapes: this is a boot command, not a shell. */
    while (at < (u64)cmd_size && argc < 8) {
        char quote = 0;
        char delimiter;
        u32 start;
        u32 out;

        while (line[at] == ' ' || line[at] == '\t' ||
               line[at] == '\r' || line[at] == '\n') at++;
        if (!line[at]) break;
        start = at;
        out = at;
        while (line[at]) {
            char c = line[at];

            if (quote) {
                if (c == quote) {
                    quote = 0;
                    at++;
                    continue;
                }
            } else if (c == '"' || c == '\'') {
                quote = c;
                at++;
                continue;
            } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                break;
            }
            line[out++] = c;
            at++;
        }
        /* Remember the separator before the terminator overwrites it, or
         * the outer loop sees end-of-string after the first word. */
        delimiter = line[at];
        line[out] = 0;
        argv[argc++] = line + start;
        if (delimiter) at++;
    }
    if (argc == 0) k64_fail("empty shell boot command");

    image_size = fs64_load_image(image_path, &image, K64_ELF64_MAX_BYTES);
    if (image_size <= 0 || !image) k64_fail("shell boot image");
    if (!elf64_load(image, (u64)image_size, &loaded)) {
        kfree64(image);
        k64_fail("shell boot ELF");
    }
    kfree64(image);
    if (sys64_build_command_stack(&loaded, argv, argc, envp, 3))
        k64_fail("shell boot stack");
    /* The headless path starts the scheduler inside test_tasks(); a shell
     * boot skips that self-test, so initialise it here instead. */
    sched64_init();
    id = task64_create_user(loaded.entry, loaded.stack_top, loaded.space);
    if (id < 0) k64_fail("shell boot task");
    k64_puts("HAKU64-INIT-OK: /disk/BUSYBOX is pid 1\r\n");
    console64_handover();
    for (;;) cpu_halt64();
}

static void k64_ipv4(u32 address) {
    k64_dec(address & 0xFFu);
    k64_puts(".");
    k64_dec((address >> 8) & 0xFFu);
    k64_puts(".");
    k64_dec((address >> 16) & 0xFFu);
    k64_puts(".");
    k64_dec((address >> 24) & 0xFFu);
}

/* Apply the RAM initramfs' /etc/network to the NIC the driver registered.
 * The file is optional: without one the driver's static address stays. */
static int apply_network_config64(void) {
    static char text[512];
    int error = 0;
    int fd, slot, applied;
    s64 got;

    fd = fs64_open_fd(0, "/etc/network", K64_O_RDONLY, &error);
    if (fd < 0) return 0;
    slot = fs64_fd_file(0, fd);
    if (slot < 0) {
        fs64_fd_close(0, fd);
        return 0;
    }
    got = (s64)fs64_read(slot, 0, text, sizeof(text));
    fs64_fd_close(0, fd);
    if (got <= 0) return 0;
    applied = net_configure_text(text, (u32)got);
    return applied > 0 ? applied : 0;
}

void kernel64_main(void) {
    u64 top;
    u64 highest;

    k64_puts("HAKU64-BOOT-OK: long mode, 64-bit C\r\n");
    report_e820();

    top = e820_top();
    if (top == 0) k64_fail("no usable RAM in the E820 map");
    if (top < K64_RESERVED_END) k64_fail("less than 32 MiB of RAM");

    bootmem64_init();
    if (!paging64_init(top)) k64_fail("no boot memory for the physmap");
    /* The per-CPU block only needs a CR3 (it records the active space), and
     * everything from the frame allocator onwards takes locks, so it is
     * installed before those. Its self-test waits for the IDT: it turns
     * interrupts on to check that a lock restores them. */
    percpu64_init_bsp(0);
    k64_puts("HAKU64-PAGING-OK: physmap=");
    k64_dec(paging64_phys_map_bytes() >> 20);
    k64_puts("MiB at ");
    k64_hex(K64_PHYS_MAP_BASE);
    k64_puts("\r\n");

    if (!frame64_init(top)) k64_fail("no boot memory for the frame bitmaps");
    highest = frame64_highest_free();
    k64_puts("HAKU64-FRAME-OK: limit=");
    k64_dec(frame64_limit() >> 20);
    k64_puts("MiB usable=");
    k64_dec(frame64_usable_count());
    k64_puts(" free=");
    k64_dec(frame64_free_count());
    k64_puts(" top=");
    k64_hex(highest);
    k64_puts("\r\n");

    if (!heap64_init()) k64_fail("heap window rejected");
    /* The screen only becomes usable now: mapping the VBE aperture needs the
     * page tables, and reserving it needs the frame allocator. Every byte
     * printed from here on is teed to COM1 and to the display. */
    console64_init();
    k64_puts("HAKU64-HEAP-OK: window=");
    k64_dec(K64_HEAP_SIZE >> 20);
    k64_puts("MiB free=");
    k64_dec(heap64_free_bytes());
    k64_puts("\r\n");

    if (!test_physmap()) k64_fail("physmap does not alias physical memory");
    if (!test_frames()) k64_fail("frame allocator self-test");
    if (!test_paging()) k64_fail("4 KiB mapping self-test");
    if (!test_heap()) k64_fail("heap self-test");

    if (!fs64_init()) k64_fail("FAT12 disk mount");
    if (!initramfs64_init()) k64_fail("initramfs unpack");
    if (!test_fs()) k64_fail("filesystem self-test");
    k64_puts("HAKU64-FS-OK: root hello=");
    k64_dec(path_size64("/HELLO.TXT"));
    k64_puts(" pattern=");
    k64_dec(path_size64("/PATTERN.BIN"));
    k64_puts(" disk hello=");
    k64_dec(path_size64("/disk/HELLO.TXT"));
    k64_puts("\r\n");

    if (!test_vfs64()) k64_fail("VFS namespace self-test");
    k64_puts("HAKU64-VFS-OK: mounts=");
    k64_dec(vfs64_mount_count());
    k64_puts(" root=");
    k64_puts(vfs64_mount_kind(1) == VFS64_MOUNT_RAM ? "ram" : "fat");
    k64_puts(" procfs=1 devfs devices=");
    k64_dec(VFS64_DEV_COUNT);
    k64_puts("\r\n");
    k64_puts("HAKU64-SYMLINK-OK: relative absolute eloop lstat readlink open\r\n");
    k64_puts("HAKU64-DEVFS-OK: null zero console\r\n");

    if (!test_procfs()) k64_fail("procfs self-test");
    k64_puts("HAKU64-PROCFS-OK: meminfo uptime self/cmdline read-only\r\n");

    gdt64_init();
    k64_puts("HAKU64-GDT-OK: tss=");
    k64_hex(gdt64_tss_base());
    k64_puts(" ist1=");
    k64_hex(gdt64_ist_top(1));
    k64_puts(" ist2=");
    k64_hex(gdt64_ist_top(2));
    k64_puts("\r\n");

    syscall64_init();

    idt64_init();
    if (!test_idt_table()) k64_fail("IDT layout self-test");
    pic64_remap(K64_IRQ_BASE, K64_IRQ_BASE + 8);
    pic64_mask_all();
    pic64_clear_mask(0);        /* timer first: it is the boot timebase */
    timer64_init(100);
    /* PS/2 keyboard: drains the controller, unmasks IRQ1 and proves the
     * set-1 decoder on synthesised scancodes. Interrupts are still off, so
     * the self-test's queue cannot race a real key. */
    kbd64_init();
    if (!kbd64_self_test()) k64_fail("PS/2 keyboard decode self-test");
    /* The console and keyboard are both live, but IRQ1 is still masked, so
     * the line-discipline test can inject keys without racing a real one. */
    if (!tty64_self_test()) k64_fail("wrapped-line redraw self-test");
    k64_puts("HAKU64-IDT-OK: gates=256 ist=df/nmi irq0=");
    k64_dec(K64_IRQ_BASE);
    k64_puts(" hz=");
    k64_dec(timer64_hz());
    k64_puts("\r\n");

    /* ACPI, the local APIC and the application processors. Interrupts are
     * still off here: the APs come online parked and the bootstrap
     * processor keeps the 8259 timer it just programmed. */
    smp64_init();
    sti64();

    /* A shell image is an interactive session: hand the console to busybox
     * before the headless self-tests and never come back. */
    if (path_size64("/disk/INIT.CMD") > 0) shell_boot64();

    if (!test_percpu()) k64_fail("per-CPU block self-test");
    if (!test_exceptions()) k64_fail("exception dispatch self-test");
    k64_puts("HAKU64-EXC-OK: int3, page fault and divide error resumed\r\n");

    if (!test_timer()) k64_fail("timer self-test");
    k64_puts("HAKU64-TIMER-OK: ticks=");
    k64_dec(timer64_ticks());
    k64_puts("\r\n");

    if (!rtc64_init()) k64_fail("CMOS real-time clock unreadable");
    if (!test_rtc()) k64_fail("real-time clock self-test");
    k64_puts("HAKU64-RTC-OK: epoch=");
    k64_dec(rtc64_epoch());
    k64_puts(" realtime=");
    k64_dec(rtc64_realtime(timer64_ticks(), timer64_hz()));
    k64_puts("\r\n");

    if (!test_spaces()) k64_fail("per-process page table self-test");
    k64_puts("HAKU64-VM-OK: virt=");
    k64_hex(K64_USER_BASE + 0x100000);
    k64_puts(" -> two frames across CR3 switches\r\n");

    if (!test_tasks()) k64_fail("64-bit context switch self-test");
    k64_puts("HAKU64-PROC-OK: hits=");
    k64_dec(task_hits[0]);
    k64_putc('/');
    k64_dec(task_hits[1]);
    k64_puts(" switches=");
    k64_dec(sched64_switches());
    k64_puts(" stacks=distinct\r\n");

    if (!test_smp_sched()) k64_fail("per-CPU scheduler self-test");
    if (!test_smp_tlb()) k64_fail("TLB shootdown self-test");

    if (!test_user()) k64_fail("ring-3 syscall self-test");
    k64_puts("HAKU64-USER-DONE: syscalls=");
    k64_dec(sys64_count());
    k64_puts(" state=done\r\n");

    if (!test_nx()) k64_fail("NX user-fetch self-test");

    if (!test_elf64_reject()) k64_fail("ELF64 loader accepted a malformed"
                                       " image");
    k64_puts("HAKU64-ELF-REJECT-OK: six malformed images refused\r\n");

    if (!test_elf64()) k64_fail("ELF64 loader self-test");
    if (!test_module_fs()) k64_fail("module filesystem self-test");
    if (!test_libc64()) k64_fail("x86-64 user library self-test");
    if (!test_ap_user64()) k64_fail("ring-3 task on an AP self-test");
    /* The shared IPv4 stack needs no NIC to prove itself: its loopback
     * interface carries ICMP echo, UDP and TCP entirely inside the kernel. */
    if (!net_self_test()) k64_fail("loopback network self-test");
    k64_puts("HAKU64-NET-OK: ICMP echo, UDP datagram and TCP stream on lo\r\n");
    /* A machine without a virtio NIC is valid: the driver reports absence
     * and the marker becomes a skip rather than a failure. */
    if (virtio_net_init()) {
        int link;
        u32 tx = 0, rx = 0;
        int configured, eth;

        /* Addressing comes from /etc/network when the initramfs carries it;
         * otherwise the driver's static address stands. */
        configured = apply_network_config64();
        eth = configured > 0 ? net_iface_by_name("eth0") : -1;
        if (eth > 0) {
            k64_puts("HAKU64-NET-CONFIG-OK: /etc/network eth0=");
            k64_ipv4(net_iface_ip(eth));
            k64_puts("/");
            k64_ipv4(net_iface_mask(eth));
            k64_puts(" gw=");
            k64_ipv4(net_iface_gateway(eth));
            k64_puts("\r\n");
        } else {
            k64_puts("HAKU64-NET-CONFIG-SKIP: no /etc/network entry for "
                     "eth0\r\n");
        }
        link = virtio_net_self_test();
        virtio_net_stats(&tx, &rx);
        if (link < 0) k64_fail("virtio-net link self-test");
        k64_puts("HAKU64-VIRTIO-OK: PCI virtio-net, ARP and ICMP echo, tx=");
        k64_dec(tx);
        k64_puts(" rx=");
        k64_dec(rx);
        k64_puts("\r\n");
        k64_puts("HAKU64-NET-TCP-OK: real link port=8080 retransmits=");
        k64_dec(net_tcp_retransmits());
        k64_puts("\r\n");
    } else {
        k64_puts("HAKU64-VIRTIO-SKIP: no virtio-net PCI device\r\n");
    }
    if (!test_module_fs_release())
        k64_fail("module filesystem unload self-test");
    if (!test_disk_note()) k64_fail("FAT12 disk write self-test");
    if (!test_module()) k64_fail("x86-64 module loader self-test");
    /* Last on purpose: the palette swatches it paints are what the headless
     * screendump checks for the 16 standard colours, and they must still be
     * on screen when the dump is taken after the key tests. */
    if (!console64_ansi_self_test())
        k64_fail("ANSI colour self-test");
    k64_puts("HAKU64-ANSI-OK: 16-colour SGR palette\r\n");

    k64_puts("HAKU64-SELFTEST-OK: physmap, frames, 4 KiB mapping, heap, "
             "FAT12 disk, exceptions, timer, RTC, spaces, tasks, ring 3, "
             "syscalls, fork/wait, NX, ELF64, modules\r\n");
    k64_puts("HAKU64-READY: interrupts online, 32-bit kernel still boots "
             "the system\r\n");
    for (;;) cpu_halt64();
}
