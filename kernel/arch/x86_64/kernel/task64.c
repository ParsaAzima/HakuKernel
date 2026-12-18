/* Haku x86-64 tasks and the preemptive round-robin scheduler.
 *
 * The 64-bit interrupt stubs already finish by returning a regs64_t frame
 * to IRETQ (see isr64.asm and the comment in isr64_dispatch), so a context
 * switch is not a second mechanism: it is the dispatcher returning a frame
 * that lives on *another* task's kernel stack. The stub moves RSP to that
 * frame, pops the general registers and IRETQs, and the CPU is in the next
 * task.
 *
 * That choice makes ring-3 entry fall out of the same path. A user task is
 * a frame whose RIP is the user entry point, CS is 0x1B and SS is 0x23;
 * IRETQ performs the privilege change and loads RSP from the frame. When
 * the task traps back into the kernel, the CPU loads RSP0 from the TSS, so
 * every switch also repoints RSP0 at the incoming task's kernel stack.
 *
 * Task 0 is the boot context: it never runs in ring 3, and its saved frame
 * is whatever the timer interrupted. Every other task starts on a private
 * 16 KiB stack and a frame built on top of it. Tasks run until the timer
 * preempts them; nothing blocks yet, so the scheduler never has to pick a
 * task that cannot run.
 *
 * SSE2 is part of the x86-64 ABI, so the compiler may keep live state in
 * XMM registers. sched64_init enables the FPU (CR4.OSFXSR) and every switch
 * FXSAVEs the outgoing task and FXRSTORs the incoming one.
 */
#include "haku64.h"

typedef struct {
    u32 state;
    u32 id;
    int parent;     /* task index that may reap this task, -1 for none */
    u32 tgid;       /* task index of the thread-group leader (getpid) */
    u32 cpu;        /* CPU this task is pinned to; never changes */
    u64 space;      /* PML4 physical address this task runs under */
    u64 stack_base; /* kernel heap block the 16 KiB stack was carved from */
    u64 stack_top;  /* kernel stack, i.e. TSS.RSP0 while the task runs */
    regs64_t *frame;
    u64 exit_status; /* exit/exit_group argument, readable after DONE */
    u32 term_signal; /* non-zero when a signal (or a fault) ended the task */
    u32 stop_signal; /* non-zero while a stop signal parks the task */
    u32 stop_reported; /* a stop event a wait4(WUNTRACED) has not returned */
    u32 continued;   /* a resume a wait4(WCONTINUED) has not returned */
    u64 fault_vector; /* non-zero when the task stopped on a ring-3 fault */
    u64 fault_address;
    u64 mmap_next;   /* per-task bump pointer for anonymous mappings */
    u64 brk;         /* program break; 0 until the first brk() call */
    u64 futex_addr;  /* user address a K64_TASK_WAIT task is parked on */
    u64 clear_tid;   /* CLONE_CHILD_CLEARTID word, zeroed at exit */
    u32 pgrp;        /* process group id (user ids: index + 1) */
    u32 sid;         /* session id */
    k64_sigstate_t signals; /* dispositions, blocked mask, pending bits */
    u64 robust_head; /* user struct robust_list_head, walked at exit */
    u32 detached;    /* a thread with no joiner: its slot is reaped at exit */
    u64 fs_base;     /* user FS base, arch_prctl(ARCH_SET_FS) */
    u64 gs_base;     /* user GS base, arch_prctl(ARCH_SET_GS) */
    char cwd[K64_FS_PATH_MAX + 1]; /* working directory, canonical and absolute */
    char comm[16];   /* prctl(PR_SET_NAME) name, NUL-terminated */
} task64_t;

static task64_t tasks[K64_TASK_MAX];
static u32 enabled;

/* A fresh slot starts with every disposition default, nothing blocked or
 * pending and no alternate stack. Signal state is the one field a task can
 * inherit instead: fork and clone copy the creator's table and clear the
 * pending bits, so a signal raised for the parent before the fork is not
 * also delivered to the child. */
static void signals_reset(int id) {
    memset(&tasks[id].signals, 0, sizeof(tasks[id].signals));
}

static void signals_inherit(int child, int parent) {
    tasks[child].signals = tasks[parent].signals;
    tasks[child].signals.pending = 0;
    tasks[child].signals.alt_depth = 0;
}

/* A fresh slot is neither stopped nor carrying a stop/continue event for a
 * parent. A fork or clone must clear these too: the parent's event belongs to
 * the parent's parent, not to the new child. */
static void stop_state_reset(int id) {
    tasks[id].stop_signal = 0;
    tasks[id].stop_reported = 0;
    tasks[id].continued = 0;
}

/* execve keeps the blocked mask and the ignored dispositions, and resets a
 * caught signal to its default action, exactly like Linux: a handler address
 * from the old image would have no meaning in the new one. Pending signals
 * survive an exec, so they are deliberately left alone. */
static void signals_exec(int id) {
    k64_sigstate_t *state = &tasks[id].signals;

    for (u32 i = 0; i < K64_NSIG; i++) {
        if (state->actions[i].handler == K64_SIG_IGN) continue;
        state->actions[i].handler = K64_SIG_DFL;
        state->actions[i].flags = 0;
        state->actions[i].restorer = 0;
        state->actions[i].mask = 0;
    }
    state->alt_sp = 0;
    state->alt_size = 0;
    state->alt_flags = K64_SS_DISABLE;
    state->alt_depth = 0;
}

/* One lock for the task table. The slots, the mapping records and the
 * address-space reference counts are read by every CPU (a kill from the
 * bootstrap processor touches a task that an AP is running), so the state
 * transitions are serialised even though a switch itself needs no lock: once
 * switch_to() has updated the per-CPU `current` and the frame pointer, the
 * outgoing CPU is done with the table until it is interrupted again. */
static spinlock64_t sched_lock = SPINLOCK64_INIT;

/* The CPU this code runs on and the task slot it is running. The task table
 * is indexed by slot, so "current" is per CPU and no longer a single global:
 * two CPUs run two different tasks at the same time. */
static k64_percpu_t *this_cpu(void) {
    return k64_cpu();
}

static int cur_task(void) {
    k64_percpu_t *cpu = this_cpu();
    return cpu ? (int)cpu->current : 0;
}

/* Threads share one address space, so the PML4, the mapping records and the
 * anonymous bump pointer are owned by one task slot and every thread points
 * at it. `space_refs[owner]` counts the live users: the space and its frames
 * are released only when the last one is reaped, and the records move to a
 * surviving thread if the owner dies first. A task whose space_owner is
 * itself is an ordinary process. */
static int space_owner[K64_TASK_MAX];
static u32 space_refs[K64_TASK_MAX];

/* ------------------------------------------------------- mapping records
 * munmap frees the frames of a mapping it created, but a MAP_SHARED file
 * mapping aliases the file's own frames: freeing those would empty the file.
 * Each task keeps a small table of ranges and whether the frames are owned,
 * and munmap consults it page by page. A range that is not in the table is
 * treated as owned, which keeps anonymous mappings freed as before.
 *
 * `shared` is a separate flag because fork needs it: a shared range is
 * aliased into the child (the frames are the same memory), while every other
 * range is copied. It is also what tells task exit to leave a file cache
 * page alone when the mapping only borrowed it. */
/* 64 is the same bound the 32-bit port uses, and for the same reason: a
 * thread costs one record per mapping it owns (its TLS block, its TEB and its
 * stack), so a handful of threads would exhaust a smaller table long before
 * the task slots run out. The scan over it is a linear walk over a fixed
 * table of at most 64 entries, on the munmap path only. */
#define K64_TASK_MAPS 64u

typedef struct {
    u64 base;
    u64 pages;
    u32 owned;
    u32 shared;
    u32 used;
} map64_t;

static map64_t mappings[K64_TASK_MAX][K64_TASK_MAPS];

/* One FXSAVE area per task. The area is 512 bytes and must be 16-byte
 * aligned, which a __declspec(align(16)) array guarantees. */
static __declspec(align(16)) u8 fxsave_areas[K64_TASK_MAX][512];
static __declspec(align(16)) u8 fxsave_default[512];

static int valid_id(int id) {
    return id >= 0 && id < (int)K64_TASK_MAX;
}

/* The slot that owns the address space and mapping records a task uses.
 * Threads share one, so every space/mapping lookup goes through here. */
static int as_owner(int id) {
    if (!valid_id(id) || !valid_id(space_owner[id])) return id;
    return space_owner[id];
}

static int find_free(void) {
    for (int i = 1; i < (int)K64_TASK_MAX; i++)
        if (tasks[i].state == K64_TASK_UNUSED) return i;
    return -1;
}

/* PR_SET_NAME/PR_GET_NAME storage: at most 15 bytes plus the terminator,
 * like Linux's TASK_COMM_LEN. */
static void comm_set(int id, const char *name) {
    u32 i = 0;

    while (name && name[i] && i < sizeof(tasks[id].comm) - 1u) {
        tasks[id].comm[i] = name[i];
        i++;
    }
    tasks[id].comm[i] = 0;
}

/* The frame is placed so that the IRETQ path leaves RSP 8 mod 16 at the
 * entry point, the same alignment a CALL would produce: the compiler is
 * allowed to assume it. A frame is 176 bytes, so `top - 8 - 176` aligned
 * down and then offset by 8 lands entirely below the stack top. */
static regs64_t *frame_on_stack(u64 stack_top, u64 rip) {
    u64 base = ((stack_top - 8 - sizeof(regs64_t)) & ~15ull) + 8;
    regs64_t *frame = (regs64_t *)base;

    memset(frame, 0, sizeof(*frame));
    frame->rip = rip;
    frame->cs = K64_KERNEL_CS;
    frame->ss = K64_KERNEL_DS;
    /* In long mode a same-privilege IRETQ does not consume these two
     * slots, and the RSP it leaves is exactly frame + 15 registers + the
     * vector/error words; setting the field to the same value keeps the
     * frame sane either way. */
    frame->rsp = base + 160;
    frame->rflags = 0x202;          /* IF, plus the reserved bit 1 */
    return frame;
}

static void prepare_sse(int id) {
    memcpy(fxsave_areas[id], fxsave_default, sizeof(fxsave_default));
}

/* Reset the task table and start scheduling on the bootstrap processor.
 *
 * This wipes every slot, so it must run before smp64_release_aps() hands the
 * application processors their idle tasks. The boot order guarantees that:
 * the single-CPU scheduler self-test calls it, the SMP test releases the APs
 * afterwards. The per-CPU fields it owns are CPU 0's, not a global cursor. */
void sched64_init(void) {
    k64_percpu_t *cpu = this_cpu();
    u64 flags;

    flags = spin64_lock(&sched_lock);

    memset(tasks, 0, sizeof(tasks));
    memset(mappings, 0, sizeof(mappings));

    for (u32 i = 0; i < K64_TASK_MAX; i++) {
        space_owner[i] = (int)i;
        space_refs[i] = 0;
    }

    enable_sse64();
    fxsave64(fxsave_default);

    tasks[0].id = 0;
    tasks[0].state = K64_TASK_RUNNING;
    tasks[0].parent = -1;
    tasks[0].tgid = 0;
    tasks[0].cpu = 0;
    tasks[0].space = read_cr3_64() & K64_PAGE_MASK;
    tasks[0].stack_base = 0;
    tasks[0].stack_top = 0;        /* ring 0 only, so RSP0 is not used */
    tasks[0].frame = 0;
    tasks[0].exit_status = 0;
    tasks[0].term_signal = 0;
    stop_state_reset(0);
    tasks[0].fault_vector = 0;
    tasks[0].fault_address = 0;
    tasks[0].mmap_next = 0;
    tasks[0].futex_addr = 0;
    tasks[0].clear_tid = 0;
    tasks[0].pgrp = 0;
    tasks[0].sid = 0;
    tasks[0].robust_head = 0;
    tasks[0].fs_base = 0;
    tasks[0].gs_base = 0;
    tasks[0].brk = 0;
    tasks[0].cwd[0] = '/';
    tasks[0].cwd[1] = 0;
    comm_set(0, "kernel");
    signals_reset(0);
    space_refs[0] = 1;
    memcpy(fxsave_areas[0], fxsave_default, sizeof(fxsave_default));

    if (cpu) {
        cpu->current = 0;
        cpu->idle = 0;                 /* task 0 doubles as the BSP idle */
        cpu->cursor = 0;
        cpu->switches = 0;
        cpu->ticks = 0;
        cpu->active_space = tasks[0].space;
    }

    enabled = 1;
    spin64_unlock(&sched_lock, flags);
}

/* Create a kernel task on `cpu`. The whole record is filled before the state
 * becomes READY, so a scheduler tick that sees the slot ready also sees a
 * complete task; the lock covers that publication. */
int task64_create_kernel_on(u32 cpu_affinity, void (*entry)(void)) {
    int id;
    u8 *stack;
    u64 top;
    u64 flags;

    if (!enabled || cpu_affinity >= K64_SMP_MAX_CPUS) return -1;
    if (!cpus64[cpu_affinity].online) return -1;

    flags = spin64_lock(&sched_lock);
    id = find_free();
    if (id < 0) {
        spin64_unlock(&sched_lock, flags);
        return -1;
    }

    stack = (u8 *)kmalloc64(K64_TASK_STACK_SIZE);
    if (!stack) {
        spin64_unlock(&sched_lock, flags);
        return -1;
    }
    top = ((u64)stack + K64_TASK_STACK_SIZE) & ~15ull;

    tasks[id].id = (u32)id;
    tasks[id].parent = -1;
    tasks[id].tgid = (u32)id;
    tasks[id].cpu = cpu_affinity;
    tasks[id].space = read_cr3_64() & K64_PAGE_MASK;
    tasks[id].stack_base = (u64)stack;
    tasks[id].stack_top = top;
    tasks[id].frame = frame_on_stack(top, (u64)entry);
    tasks[id].exit_status = 0;
    tasks[id].term_signal = 0;
    stop_state_reset(id);
    tasks[id].fault_vector = 0;
    tasks[id].fault_address = 0;
    tasks[id].mmap_next = 0;
    tasks[id].futex_addr = 0;
    tasks[id].clear_tid = 0;
    tasks[id].pgrp = (u32)id + 1u;
    tasks[id].sid = (u32)id + 1u;
    tasks[id].robust_head = 0;
    tasks[id].fs_base = 0;
    tasks[id].gs_base = 0;
    tasks[id].brk = 0;
    tasks[id].cwd[0] = '/';
    tasks[id].cwd[1] = 0;
    comm_set(id, "kthread");
    signals_reset(id);
    space_owner[id] = id;
    space_refs[id] = 1;
    prepare_sse(id);
    tasks[id].state = K64_TASK_READY;
    spin64_unlock(&sched_lock, flags);

    /* A remote CPU has no reason to look at the table until it is told to. */
    if (cpu_affinity != k64_cpu_index()) smp64_resched_cpu(cpu_affinity);
    return id;
}

int task64_create_kernel(void (*entry)(void)) {
    return task64_create_kernel_on(k64_cpu_index(), entry);
}

int task64_create_user_on(u32 cpu, u64 entry, u64 user_stack_top, u64 space) {
    int id;
    u8 *stack;
    u64 top;
    regs64_t *frame;
    u64 flags;

    if (!enabled || !space || cpu >= K64_SMP_MAX_CPUS) return -1;
    if (!cpus64[cpu].online) return -1;

    flags = spin64_lock(&sched_lock);
    id = find_free();
    if (id < 0) {
        spin64_unlock(&sched_lock, flags);
        return -1;
    }

    stack = (u8 *)kmalloc64(K64_TASK_STACK_SIZE);
    if (!stack) {
        spin64_unlock(&sched_lock, flags);
        return -1;
    }
    top = ((u64)stack + K64_TASK_STACK_SIZE) & ~15ull;

    frame = frame_on_stack(top, entry);
    /* Same frame, but IRETQ now changes privilege: CS/SS carry RPL 3 and
     * RSP is the user stack, which is what makes the CPU switch stacks and
     * load RSP0 from the TSS on the way back in. */
    frame->cs = K64_USER_CS | 3u;
    frame->ss = K64_USER_DS | 3u;
    frame->rsp = user_stack_top;
    frame->rflags = 0x202;

    tasks[id].id = (u32)id;
    tasks[id].parent = -1;
    tasks[id].tgid = (u32)id;
    /* A user task never migrates. The ordinary creator pins it to the CPU
     * that built it; the explicit form lets the boot test place one on an
     * AP while the bootstrap processor keeps its own user task. The syscall
     * tables are indexed by slot and the frame/TLS state is per CPU, so an
     * explicit affinity exercises the whole ring-3 path on that AP. */
    tasks[id].cpu = cpu;
    tasks[id].space = space;
    tasks[id].stack_base = (u64)stack;
    tasks[id].stack_top = top;
    tasks[id].frame = frame;
    tasks[id].exit_status = 0;
    tasks[id].term_signal = 0;
    stop_state_reset(id);
    tasks[id].fault_vector = 0;
    tasks[id].fault_address = 0;
    tasks[id].mmap_next = K64_USER_MMAP_BASE;
    tasks[id].futex_addr = 0;
    tasks[id].clear_tid = 0;
    /* The first process is its own group and session leader, like Linux's
     * init: a shell started from it inherits that group. */
    tasks[id].pgrp = (u32)id + 1u;
    tasks[id].sid = (u32)id + 1u;
    tasks[id].robust_head = 0;
    tasks[id].fs_base = 0;
    tasks[id].gs_base = 0;
    tasks[id].brk = 0;
    tasks[id].cwd[0] = '/';
    tasks[id].cwd[1] = 0;
    comm_set(id, "user");
    signals_reset(id);
    space_owner[id] = id;
    space_refs[id] = 1;
    prepare_sse(id);
    tasks[id].state = K64_TASK_READY;
    spin64_unlock(&sched_lock, flags);
    /* An AP parked in its idle loop needs an IPI; waiting for its next timer
     * tick would only make the boot test slower. */
    if (cpu != k64_cpu_index()) smp64_resched_cpu(cpu);
    return id;
}

int task64_create_user(u64 entry, u64 user_stack_top, u64 space) {
    return task64_create_user_on(k64_cpu_index(), entry, user_stack_top, space);
}

/* Round-robin on one CPU. The cursor is per CPU, so two CPUs scanning the
 * shared table do not have to agree on where the last dispatch ended, and the
 * affinity check keeps a CPU from running a task pinned elsewhere. The scan
 * is bounded by K64_TASK_MAX (8) and runs with the table lock held. */
static int pick_ready(u32 cpu_index) {
    k64_percpu_t *cpu = &cpus64[cpu_index];
    int start = (int)cpu->cursor;

    if (start < 0 || start >= (int)K64_TASK_MAX) start = 0;
    for (u32 step = 1; step <= K64_TASK_MAX; step++) {
        int idx = (start + (int)step) % (int)K64_TASK_MAX;

        if (tasks[idx].state != K64_TASK_READY) continue;
        if (tasks[idx].cpu != cpu_index) continue;
        cpu->cursor = (u32)idx;
        return idx;
    }
    return -1;
}

/* The task this CPU should run when the current one cannot continue: another
 * ready task, or the CPU's idle task. -1 means "park". */
static int pick_or_idle(u32 cpu_index) {
    int next = pick_ready(cpu_index);

    if (next >= 0) return next;
    if (cpus64[cpu_index].idle == (u32)-1) return -1;
    return (int)cpus64[cpu_index].idle;
}

/* Release a detached thread that this CPU switched away from earlier. The
 * call runs on whichever task is current now, never on the one being freed,
 * so the kernel stack can go back to the heap. The slot is only freed by the
 * CPU that ran the thread (tasks are pinned and task64_reap() skips detached
 * threads), which is why no extra lock is needed around the pending word. */
static void finalize_task(int id);
static void reap_pending_detached(u32 cpu_index) {
    int id = (int)cpus64[cpu_index].reap_pending;

    if (id < 0) return;
    /* Clear the record before anything else: the id belongs to a task that
     * never runs again, so a stale value must not be able to name a slot
     * some later task has been given. */
    cpus64[cpu_index].reap_pending = (u32)-1;
    if (id == (int)cpus64[cpu_index].current) return;
    finalize_task(id);            /* frees descriptors, space and the stack */
}

static regs64_t *switch_to(int next, int save_current) {
    k64_percpu_t *cpu = this_cpu();
    int old = (int)cpu->current;

    if (save_current && old >= 0 && tasks[old].state == K64_TASK_RUNNING)
        fxsave64(fxsave_areas[old]);

    if (old >= 0 && tasks[old].state == K64_TASK_RUNNING)
        tasks[old].state = K64_TASK_READY;
    tasks[next].state = K64_TASK_RUNNING;
    cpu->current = (u32)next;
    cpu->switches++;

    /* The incoming area belongs to the kernel heap, which is identity
     * mapped in every space, so this is valid before the CR3 write too. */
    fxrstor64(fxsave_areas[next]);
    if (tasks[next].space) {
        write_cr3_64(tasks[next].space);
        cpu->active_space = tasks[next].space;
    }
    /* Two stacks matter: the TSS one is what a ring-3 trap switches to and
     * the per-CPU copy is what SYSCALL loads before it has a stack. Both must
     * describe the task this CPU is about to run. Task 0 has no kernel stack
     * of its own, so it keeps whatever the previous task left. */
    if (tasks[next].stack_top) {
        gdt64_set_rsp0_cpu(cpu->index, tasks[next].stack_top);
        cpu->rsp0 = tasks[next].stack_top;
    }
    /* The FS base is a plain MSR with no kernel meaning, so it can be loaded
     * directly. The user GS base lives in KERNEL_GS_BASE while the kernel
     * runs; the SWAPGS on the way back to ring 3 moves it into GS. A kernel
     * task has both set to 0, which leaves gs:[...] naming the per-CPU block
     * for as long as the task runs. */
    write_msr64(K64_MSR_FS_BASE, tasks[next].fs_base);
    write_msr64(K64_MSR_KERNEL_GS_BASE, tasks[next].gs_base);
    return tasks[next].frame;
}

/* The timer (or a reschedule IPI) interrupted this CPU. Save the frame and
 * hand back the one to resume, which may belong to another task. */
regs64_t *sched64_tick(regs64_t *frame) {
    k64_percpu_t *cpu = this_cpu();
    int me, next;
    regs64_t *result;
    u64 flags;

    if (!enabled || !cpu) return frame;
    me = (int)cpu->current;
    if (me < 0) return frame;          /* CPU is not scheduling yet */

    /* A detached thread that exited during the last quantum is finalized
     * here, on the CPU that ran it and on some other task's stack. Without
     * this the slot would linger until some task blocked or yielded, and
     * kill(tid, 0) would keep answering for a thread that is long gone. */
    reap_pending_detached(cpu->index);

    flags = spin64_lock(&sched_lock);
    cpu->ticks++;
    if (tasks[me].state == K64_TASK_RUNNING) tasks[me].frame = frame;

    next = pick_ready(cpu->index);
    if (next < 0) {
        spin64_unlock(&sched_lock, flags);
        return frame;                  /* nothing else to run: stay here */
    }
    result = switch_to(next, 1);
    /* Unlock on the outgoing stack: the frame returned above is popped by
     * the assembly after this function has already returned. */
    spin64_unlock(&sched_lock, flags);
    return result;
}

/* sched_yield(): give another READY task the CPU and resume at the caller's
 * syscall return. With no other runnable task the caller simply continues,
 * which is what POSIX allows. */
regs64_t *sched64_yield(regs64_t *frame) {
    k64_percpu_t *cpu = this_cpu();
    int me, next;
    regs64_t *result;
    u64 flags;

    if (!enabled || !cpu) return frame;
    me = (int)cpu->current;
    if (me < 0) return frame;

    reap_pending_detached(cpu->index);
    flags = spin64_lock(&sched_lock);
    if (tasks[me].state == K64_TASK_RUNNING) tasks[me].frame = frame;
    next = pick_ready(cpu->index);
    if (next < 0) {
        spin64_unlock(&sched_lock, flags);
        return frame;
    }
    result = switch_to(next, 1);
    spin64_unlock(&sched_lock, flags);
    return result;
}

/* Switch away from a task that can no longer run (exited, blocked, faulted or
 * signalled). The idle task is the floor: with nothing ready and no idle task
 * this CPU has nothing to return to, which is reported rather than silently
 * resuming a dead frame. Runs with the task lock, which it takes itself
 * because the callers release it after publishing their state change. */
static regs64_t *switch_away(const char *halt_message) {
    k64_percpu_t *cpu = this_cpu();
    int next, me;
    regs64_t *result;
    u64 flags;

    me = (int)cpu->current;
    /* An earlier detached thread can be released now: this CPU is on `me`'s
     * stack, not the one being freed. */
    reap_pending_detached(cpu->index);

    flags = spin64_lock(&sched_lock);
    next = pick_or_idle(cpu->index);
    if (next < 0 || next == (int)cpu->current) {
        spin64_unlock(&sched_lock, flags);
        k64_puts(halt_message);
        cli64();
        for (;;) cpu_halt64();
    }
    /* This thread is never resumed and nobody will wait for it, so its slot
     * is finalized by this CPU once control is on the incoming stack. */
    if (me >= 0 && tasks[me].detached &&
        tasks[me].state == K64_TASK_DONE)
        cpu->reap_pending = (u32)me;
    result = switch_to(next, 0);
    spin64_unlock(&sched_lock, flags);
    return result;
}

/* ---------------------------------------------- console foreground group
 *
 * The console's foreground process group lives here rather than in the ioctl
 * path because the exit path needs it too: a session leader that exits hangs
 * up the terminal's foreground group. Haku has one console, so one stored id
 * is the whole state. Zero means "not set yet", and then every group counts
 * as foreground, which is what a boot without a job-control shell needs.
 */
static u32 console_fg_pgrp;

/* The group a terminal read is allowed from. A group whose last member is
 * already DONE no longer counts, so a shell that exits does not leave a stale
 * answer behind. */
u32 sched64_console_fg(void) {
    u32 fg = console_fg_pgrp;

    return (fg && task64_pgrp_valid(fg)) ? fg : 0;
}

/* tcsetpgrp: the caller names a group with a live member. The two errors are
 * the ioctl contract's: EINVAL for zero and EPERM for a group that does not
 * exist. The check-then-store is not atomic across CPUs, which is harmless:
 * a group that dies in between is caught by the next query. */
int sched64_console_set_fg(u32 pgrp) {
    if (!pgrp) return -22;                /* EINVAL */
    if (!task64_pgrp_valid(pgrp)) return -1;  /* EPERM */
    console_fg_pgrp = pgrp;
    return 0;
}

/* A ring-3 task returns through a user CS; a kernel thread's frame carries
 * the kernel selector. Both get a session id at creation, so the frame is how
 * this port tells a user process from a kernel thread. */
static int user_frame(const regs64_t *frame) {
    return frame && (frame->cs & 3u) == 3u;
}

/* POSIX hangs up the terminal's foreground group when the session that owns
 * it ends. This port has one console and no controlling-terminal
 * association, so the rule is the simple one: a session leader that exits
 * raises SIGHUP for the foreground group, whatever session it led. Called
 * after sched_lock is dropped, because raising a signal takes it. */
static void console_hangup(int leader) {
    u32 fg;

    if (!leader) return;
    fg = sched64_console_fg();
    if (!fg) return;
    (void)sched64_signal_pgrp(fg, K64_SIGHUP);
}

/* ------------------------------------------------------------- task exit
 *
 * Three things have to happen atomically when a task stops: its state becomes
 * DONE, its exit status (or fatal signal) is recorded, and its
 * CLONE_CHILD_CLEARTID word â€” the one a joiner futex-waits on â€” is published
 * for clearing. The state change and the signal word are one transaction
 * under sched_lock; the user write itself is not, because breaking a
 * copy-on-write page allocates and the page allocator must not be called
 * with the scheduler lock held.
 */
typedef struct {
    int id;         /* slot whose word to clear; only used for validation */
    u64 space;      /* address space that holds the word */
    u64 address;    /* user address of the word, 0 when there is none */
    u64 robust;     /* user robust_list_head, 0 when none was registered */
} tid_word64_t;

/* Mark `id` finished with `signal` (0 for an exit) and `status`. Called with
 * sched_lock held. Returns the user words the task still owns, which are
 * published after the lock is dropped. */
static tid_word64_t finish_locked(int id, u32 signal, u64 status) {
    tid_word64_t word;

    word.id = id;
    word.space = tasks[as_owner(id)].space;
    word.address = tasks[id].clear_tid;
    word.robust = tasks[id].robust_head;
    tasks[id].clear_tid = 0;
    tasks[id].robust_head = 0;
    tasks[id].futex_addr = 0;
    tasks[id].term_signal = signal;
    if (!signal) tasks[id].exit_status = status;
    tasks[id].state = K64_TASK_DONE;
    return word;
}

/* Write one byte of a user word through the page tables: never dereferences
 * a user address, so a stale pointer cannot fault the kernel. */
static int store_user_byte(u64 space, u64 address, u8 value) {
    u64 phys;
    int writable, user;

    if (!space || !K64_USER_ADDRESS(address))
        return 0;
    if (!paging64_write_prepare(space, address)) return 0;
    if (!paging64_query_space(space, address, &phys, &writable, &user))
        return 0;
    if (!user || !writable) return 0;
    *(volatile u8 *)phys_to_virt64(phys) = value;
    return 1;
}

/* Copy `size` bytes out of a user address without dereferencing it. Each
 * page is validated once and copied in one run, so a four-word record costs
 * one page walk rather than four. Returns 1 when the whole range was
 * readable. */
static int copy_user_out(u64 space, u64 address, void *destination, u32 size) {
    u8 *out = (u8 *)destination;

    while (size) {
        u64 phys;
        int writable, user;
        u32 chunk;

        if (!space || !K64_USER_ADDRESS(address))
            return 0;
        if (!paging64_query_space(space, address, &phys, &writable, &user))
            return 0;
        if (!user) return 0;
        chunk = (u32)(K64_PAGE_SIZE - (address & (K64_PAGE_SIZE - 1ull)));
        if (chunk > size) chunk = size;
        memcpy(out, (const void *)phys_to_virt64(phys), chunk);
        out += chunk;
        address += chunk;
        size -= chunk;
    }
    return 1;
}

/* Write `size` bytes to a user address, one page walk per page. */
static int copy_user_in(u64 space, u64 address, const void *source,
                        u32 size) {
    const u8 *in = (const u8 *)source;

    while (size) {
        u64 phys;
        int writable, user;
        u32 chunk;

        if (!space || !K64_USER_ADDRESS(address))
            return 0;
        if (!paging64_write_prepare(space, address)) return 0;
        if (!paging64_query_space(space, address, &phys, &writable, &user))
            return 0;
        if (!user || !writable) return 0;
        chunk = (u32)(K64_PAGE_SIZE - (address & (K64_PAGE_SIZE - 1ull)));
        if (chunk > size) chunk = size;
        memcpy((void *)phys_to_virt64(phys), in, chunk);
        in += chunk;
        address += chunk;
        size -= chunk;
    }
    return 1;
}

/* Zero the clear-tid word and wake one waiter. The joiner reads the zero,
 * sees the task DONE in wait4, reaps it and releases the thread's stack and
 * TLS block, which is exactly the join contract. The word may lie on an
 * unaligned address, so it is written byte by byte (four page walks in the
 * worst case; this is a once-per-thread-exit path). */
static void clear_tid_word(const tid_word64_t *word) {
    u32 value = 0;

    if (!word->address) return;
    for (int i = 0; i < 4; i++) {
        if (!store_user_byte(word->space, word->address + (u64)i,
                             (u8)(value >> (8 * i))))
            break;
    }
    (void)sched64_futex_wake(word->id, word->address, 1);
}

/* Walk the exiting task's robust futex list and hand every mutex it still
 * owns to the next locker: the kernel writes FUTEX_OWNER_DIED into the futex
 * word (keeping the WAITERS bit the unlock path sets) and wakes one waiter,
 * which is how a robust mutex reports EOWNERDEAD instead of deadlocking on a
 * holder that no longer exists.
 *
 * The list is a user structure, so it is read page by page through the page
 * tables and bounded by K64_ROBUST_LIST_MAX: a cycle, a wild pointer or a
 * chain longer than the cap stops the walk instead of turning one exit into
 * unbounded kernel work. Linux anchors the circular list at the head's own
 * first field, so the walk ends when the next pointer names the head again.
 */
static void robust_release(const tid_word64_t *word) {
    u64 anchor = word->robust;
    u64 entry;
    s64 offset;
    u64 header[2];
    u32 tid = (u32)word->id + 1u;    /* the id a mutex records as owner */
    u32 budget = K64_ROBUST_LIST_MAX;

    if (!anchor) return;
    if (!copy_user_out(word->space, anchor, header, sizeof(header))) return;
    entry = header[0];
    offset = (s64)header[1];

    while (entry && entry != anchor && budget--) {
        u64 next;
        u64 futex;
        u32 value;
        u32 mark;

        if (!copy_user_out(word->space, entry, &next, sizeof(next))) break;
        /* The futex offset is a signed byte offset from the node, which is
         * what lets one list carry mutexes from several structures. */
        futex = entry + (u64)offset;
        if (!(futex & 3u) && copy_user_out(word->space, futex, &value, 4) &&
            (value & K64_FUTEX_TID_MASK) == tid) {
            mark = (value & K64_FUTEX_WAITERS) | K64_FUTEX_OWNER_DIED;
            if (copy_user_in(word->space, futex, &mark, 4))
                (void)sched64_futex_wake(word->id, futex, 1);
        }
        entry = next;
    }
}

/* Called from the system call handler for SYS_EXIT. The exit frame is not
 * saved because the task never resumes; a process that wants to continue
 * after a syscall just returns through the normal path. */
regs64_t *sched64_exit(regs64_t *frame) {
    k64_percpu_t *cpu = this_cpu();
    tid_word64_t word;
    int me, leader;
    u64 flags;

    if (!enabled || !cpu || (int)cpu->current < 0) return frame;
    me = (int)cpu->current;

    flags = spin64_lock(&sched_lock);
    /* exit() passes the status in RDI; the frame is not saved because the
     * task never resumes, but the value is what a parent would read back. */
    leader = user_frame(frame) && tasks[me].sid == (u32)me + 1u;
    word = finish_locked(me, 0, frame->rdi);
    spin64_unlock(&sched_lock, flags);

    /* Descriptors close when the process ends, not when it is reaped: a
     * parent reading a child's pipe to EOF (ash command substitution) waits
     * before wait4(), so deferring the close to reap deadlocks it. For a
     * CLONE_FILES thread this only drops its share; the last user closes. */
    fs64_task_cleanup(me);
    robust_release(&word);
    clear_tid_word(&word);
    console_hangup(leader);
    return switch_away("HAKU64-TASK-HALT: no runnable task after exit\r\n");
}

/* exit_group(): every task of the caller's thread group ends, not just the
 * caller. This is what a libc exit() must do now that haku64_thread_create()
 * can start a sibling: a thread that calls exit() has to take the rest of
 * the process with it. Peers are marked DONE under the scheduler lock and
 * never run again (the scan only picks READY/RUNNING tasks), and a peer on
 * another CPU is told to reschedule so it does not run until its next timer
 * tick. Nothing is freed here â€” the space is still shared and reaping stays
 * the single cleanup point â€” so a peer that is reaped later sees its normal
 * state. The caller then exits through the ordinary path with the same
 * status. */
static regs64_t *end_group(regs64_t *frame, u32 signal, u64 status,
                           const char *halt_message) {
    k64_percpu_t *cpu = this_cpu();
    tid_word64_t words[K64_TASK_MAX];
    tid_word64_t own;
    u32 tgid, cpus_mask = 0;
    int count = 0, me, leader = 0;
    u64 flags;

    if (!enabled || !cpu || (int)cpu->current < 0) return frame;
    me = (int)cpu->current;
    tgid = tasks[me].tgid;

    flags = spin64_lock(&sched_lock);
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (i == me || tasks[i].state == K64_TASK_UNUSED) continue;
        if (tasks[i].tgid != tgid) continue;
        /* An existing zombie keeps the status its own exit reported. */
        if (tasks[i].state == K64_TASK_DONE) continue;
        words[count] = finish_locked(i, signal, status);
        count++;
        if (tasks[i].sid == (u32)i + 1u) leader = 1;
        if (tasks[i].cpu != cpu->index && tasks[i].cpu < K64_SMP_MAX_CPUS)
            cpus_mask |= 1u << tasks[i].cpu;
    }
    own = finish_locked(me, signal, frame->rdi);
    if (tasks[me].sid == (u32)me + 1u) leader = 1;
    spin64_unlock(&sched_lock, flags);

    /* Every ended task drops its descriptor claim now, for the same reason
     * exit() does: a reader blocked on a pipe this process wrote must see
     * EOF before any wait4() can reap the zombie. With CLONE_FILES the
     * handover in fs64_task_cleanup runs once per finished thread and the
     * last one closes the shared table. */
    for (int i = 0; i < count; i++)
        fs64_task_cleanup(words[i].id);
    fs64_task_cleanup(me);

    /* The peers' words are cleared first: each belongs to a thread that is
     * already DONE, so a joiner may reap it while the caller finishes. The
     * caller still holds a reference to the shared space until its own reap,
     * so those writes cannot race with the space being released. */
    for (int i = 0; i < count; i++) {
        robust_release(&words[i]);
        clear_tid_word(&words[i]);
    }
    robust_release(&own);
    clear_tid_word(&own);

    /* A peer on another CPU only notices the state change when its own
     * scheduler next runs, so ask each affected CPU to reschedule now. */
    for (u32 c = 0; c < K64_SMP_MAX_CPUS; c++)
        if (cpus_mask & (1u << c)) smp64_resched_cpu(c);

    console_hangup(leader && user_frame(frame));
    return switch_away(halt_message);
}

regs64_t *sched64_exit_group(regs64_t *frame) {
    return end_group(frame, 0, frame->rdi,
                     "HAKU64-TASK-HALT: no runnable task after exit_group\r\n");
}

/* kill() of the caller's own thread group: the fatal signal takes every
 * thread of the process, exactly as exit_group does, and the caller reports
 * the signal instead of a status. */
regs64_t *sched64_signal_group(regs64_t *frame, u32 signal) {
    return end_group(frame, signal, 0,
                     "HAKU64-TASK-HALT: no runnable task after a signal\r\n");
}

/* A stop signal's default action. The task parks itself with the frame that
 * was about to return to ring 3, so a resume continues the interrupted
 * syscall instead of restarting it. Only SIGCONT, SIGKILL or exit_group moves
 * a stopped task. A SIGCONT or SIGKILL that is already queued makes the stop
 * pointless (nothing would wake the task), so the frame is returned and the
 * queued signal is delivered on the next entry.
 *
 * The stop is per task, not per thread group: this port gives every thread
 * its own signal state, so a stop signal parks the task that receives it and
 * its siblings keep running. A job-control shell signals the group leader,
 * which is the single-threaded case this milestone needs. */
regs64_t *sched64_stop(regs64_t *frame, u32 signal) {
    k64_percpu_t *cpu = this_cpu();
    u32 queued;
    int me;
    u64 flags;

    if (!enabled || !cpu || (int)cpu->current < 0) return frame;
    me = (int)cpu->current;

    fxsave64(fxsave_areas[me]);
    flags = spin64_lock(&sched_lock);
    queued = tasks[me].signals.pending & ~tasks[me].signals.blocked;
    if (queued & (K64_SIG_BIT(K64_SIGCONT) | K64_SIGKILL_BIT)) {
        spin64_unlock(&sched_lock, flags);
        return frame;
    }
    tasks[me].frame = frame;
    tasks[me].stop_signal = signal;
    tasks[me].stop_reported = 1;
    tasks[me].continued = 0;
    tasks[me].state = K64_TASK_STOP;
    spin64_unlock(&sched_lock, flags);
    return switch_away("HAKU64-TASK-HALT: no runnable task after a stop\r\n");
}

/* A ring-3 exception ends the whole process: the fault info is recorded on
 * the faulting task and then the group goes down together, because the
 * default action of SIGSEGV takes every thread (a sibling cannot keep running
 * in an address space its peer just faulted in). The reason is kept for the
 * boot test and a future parent. */
regs64_t *sched64_fault(regs64_t *frame, u32 vector, u64 address) {
    k64_percpu_t *cpu = this_cpu();
    int me;
    u64 flags;

    if (!enabled || !cpu || (int)cpu->current < 0) return frame;
    me = (int)cpu->current;

    flags = spin64_lock(&sched_lock);
    tasks[me].fault_vector = vector;
    tasks[me].fault_address = address;
    spin64_unlock(&sched_lock, flags);

    return end_group(frame, K64_SIGSEGV, 0,
                     "HAKU64-TASK-HALT: no runnable task after a user"
                     " fault\r\n");
}

/* Mark a task finished from outside (the boot self-test does this to the
 * CPU-burner tasks once they have proven they ran). The current task is
 * never killed this way, because it would then have no frame to return
 * from. */
void task64_kill(int id) {
    tid_word64_t word;
    u32 owner;
    u64 flags;

    if (!valid_id(id) || id == cur_task()) return;
    flags = spin64_lock(&sched_lock);
    word = finish_locked(id, 0, 0);
    owner = tasks[id].cpu;
    spin64_unlock(&sched_lock, flags);
    robust_release(&word);
    clear_tid_word(&word);
    /* If another CPU is running it, the state change alone will not make it
     * switch: nudge it. */
    smp64_resched_cpu(owner);
}

int task64_state(int id) {
    return valid_id(id) ? (int)tasks[id].state : (int)K64_TASK_UNUSED;
}

u64 task64_kernel_stack(int id) {
    return valid_id(id) ? tasks[id].stack_top : 0;
}

u64 sched64_space(int id) {
    return valid_id(id) ? tasks[as_owner(id)].space : 0;
}

int sched64_tgid(int id) {
    return valid_id(id) ? (int)tasks[id].tgid : -1;
}

/* ------------------------------------------------- process groups and sessions
 *
 * The x64 port keeps one process per thread group, and every thread of that
 * group shares one process group and one session. A group id is the id of the
 * process that leads it, which is how Linux numbers them and what a shell
 * prints; the same for a session. Moving a group therefore moves every thread
 * of the group, not just the caller: a sibling that read getpgrp() must not
 * see a different answer than the thread that called setpgid().
 */

u32 sched64_pgrp(int id) {
    return valid_id(id) ? tasks[id].pgrp : 0;
}

u32 sched64_sid(int id) {
    return valid_id(id) ? tasks[id].sid : 0;
}

/* A group exists while some live task belongs to it. */
int sched64_pgrp_exists(u32 pgid) {
    int found = 0;
    u64 flags;

    if (!pgid) return 0;
    flags = spin64_lock(&sched_lock);
    for (int i = 1; i < (int)K64_TASK_MAX; i++)
        if (tasks[i].state != K64_TASK_UNUSED && tasks[i].pgrp == pgid) {
            found = 1;
            break;
        }
    spin64_unlock(&sched_lock, flags);
    return found;
}

/* setpgid(2): move the thread group `id` belongs to into `pgid`. A group must
 * exist and must belong to the caller's session, except the process's own id,
 * which creates a new group. A session leader cannot change group (it would
 * leave its own session without a leader). Called with no lock: it takes the
 * table lock itself because it rewrites several tasks.
 */
int sched64_set_pgrp(int id, u32 pgid) {
    int tgid;
    u32 sid;
    int found = 0;
    u64 flags;

    if (!valid_id(id) || tasks[id].state == K64_TASK_UNUSED) return -3;
    tgid = (int)tasks[id].tgid;
    sid = tasks[id].sid;
    if (!valid_id(tgid)) return -3;

    flags = spin64_lock(&sched_lock);
    /* A session leader owns the group it leads; moving it would leave the
     * session without one, so Linux refuses with EPERM. The test is against
     * the leader's own id, not "group equals session": every process in a
     * fresh session starts in the leader's group, and a child must be able
     * to split off its own job group. */
    if ((u32)tgid + 1u == tasks[tgid].sid) {
        spin64_unlock(&sched_lock, flags);
        return -1;
    }
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (tasks[i].state == K64_TASK_UNUSED || tasks[i].pgrp != pgid)
            continue;
        if (tasks[i].sid != sid) {
            spin64_unlock(&sched_lock, flags);
            return -1;                   /* EPERM: another session */
        }
        found = 1;
    }
    /* Naming the caller's own id creates a group that has no member yet:
     * that is exactly what setpgid(0, 0) does, and it is how a shell gives a
     * job its own group. */
    if (!found && pgid == (u32)tgid + 1u) found = 1;
    if (!found) {
        spin64_unlock(&sched_lock, flags);
        return -3;                       /* ESRCH */
    }
    for (int i = 1; i < (int)K64_TASK_MAX; i++)
        if (tasks[i].state != K64_TASK_UNUSED && (int)tasks[i].tgid == tgid)
            tasks[i].pgrp = pgid;
    spin64_unlock(&sched_lock, flags);
    return 0;
}

/* setsid(2): the caller's process becomes a group and session leader. Fails
 * with EPERM when it already leads its group, exactly like Linux, because the
 * id a new session would take is the one it already has. */
int sched64_setsid(int id) {
    int tgid;
    u32 me;
    u64 flags;

    if (!valid_id(id) || tasks[id].state == K64_TASK_UNUSED) return -3;
    tgid = (int)tasks[id].tgid;
    if (!valid_id(tgid)) return -3;
    me = (u32)tgid + 1u;

    flags = spin64_lock(&sched_lock);
    if (tasks[tgid].pgrp == me) {
        spin64_unlock(&sched_lock, flags);
        return -1;                       /* EPERM: already a group leader */
    }
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (tasks[i].state == K64_TASK_UNUSED) continue;
        if ((int)tasks[i].tgid != tgid) continue;
        tasks[i].pgrp = me;
        tasks[i].sid = me;
    }
    spin64_unlock(&sched_lock, flags);
    return (int)me;
}

/* kill(-pgid): deliver `signal` to every task whose process group is `pgid`.
 * The caller is included in the scan; the dispatcher handles "this is me"
 * separately, so a task here is only ever a peer. Returns the number of
 * tasks signalled, or -ESRCH when the group has no task at all, which is what
 * makes `kill(-1, 0)` a probe rather than an error. */
int sched64_signal_pgrp(u32 pgid, u32 signal) {
    int ids[K64_TASK_MAX];
    int count = 0;
    u64 flags;

    if (!pgid) return -3;
    if (signal > K64_NSIG) return -22;

    flags = spin64_lock(&sched_lock);
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (tasks[i].state == K64_TASK_UNUSED || tasks[i].pgrp != pgid)
            continue;
        /* A zombie has already stopped: signal 0 still counts it as a group
         * member, a real signal has nowhere to go. */
        if (signal && tasks[i].state == K64_TASK_DONE) continue;
        ids[count++] = i;
    }
    spin64_unlock(&sched_lock, flags);

    /* task64_signal() takes the same lock, so delivery happens once the scan
     * is complete; it reschedules the target's CPU itself. */
    for (int i = 0; i < count; i++)
        if (signal) (void)task64_signal(ids[i], signal);
    return count ? count : -3;
}

/* set_robust_list(head, length): remember where this thread's robust futex
 * list starts. The list itself is user memory and is only touched when the
 * thread exits, so nothing is copied here beyond the address. */
int sched64_set_robust_list(int id, u64 head, u64 length) {
    u64 flags;

    if (!valid_id(id)) return -3;
    if (length != K64_ROBUST_LIST_SIZE) return -22;
    if (head && (head < K64_USER_BASE || head >= K64_USER_END || (head & 7u)))
        return -14;
    flags = spin64_lock(&sched_lock);
    tasks[id].robust_head = head;
    spin64_unlock(&sched_lock, flags);
    return 0;
}

int sched64_get_robust_list(int id, u64 *head, u64 *length) {
    if (!valid_id(id)) return -3;
    if (head) *head = tasks[id].robust_head;
    if (length) *length = K64_ROBUST_LIST_SIZE;
    return 0;
}

u64 task64_exit_status(int id) {
    return valid_id(id) ? tasks[id].exit_status : 0;
}

u64 task64_fault_vector(int id) {
    return valid_id(id) ? tasks[id].fault_vector : 0;
}

u64 task64_fault_address(int id) {
    return valid_id(id) ? tasks[id].fault_address : 0;
}

u64 task64_mmap_base(int id) {
    return valid_id(id) ? tasks[as_owner(id)].mmap_next : 0;
}

/* The program break lives with the address space, like the bump pointer:
 * a thread sees the break its process set. */
u64 task64_get_brk(int id) {
    return valid_id(id) ? tasks[as_owner(id)].brk : 0;
}

void task64_set_brk(int id, u64 value) {
    if (valid_id(id)) tasks[as_owner(id)].brk = value;
}

/* The FS/GS bases are per-thread even when the address space is shared: a
 * thread's thread pointer names its own TLS block, which is why CLONE_SETTLS
 * exists. They are deliberately not routed through as_owner(). */
u64 task64_fs_base(int id) {
    return valid_id(id) ? tasks[id].fs_base : 0;
}

u64 task64_gs_base(int id) {
    return valid_id(id) ? tasks[id].gs_base : 0;
}

void task64_set_fs_base(int id, u64 base) {
    if (valid_id(id)) tasks[id].fs_base = base;
}

void task64_set_gs_base(int id, u64 base) {
    if (valid_id(id)) tasks[id].gs_base = base;
}

/* Working-directory accessors. The path is stored canonical and absolute
 * ("/" at the volume root), so getcwd only has to copy it and a relative
 * path is the stored prefix plus the user's name. Threads resolve through
 * the space owner (CLONE_FS semantics): a chdir in one thread moves the
 * whole group, which is what a process with threads expects. */
int task64_get_cwd(int id, char *out, u64 size) {
    int owner;
    u64 length = 0;

    if (!valid_id(id)) return -3;                 /* ESRCH */
    owner = as_owner(id);
    while (tasks[owner].cwd[length]) length++;
    if (size < length + 1) return -34;            /* ERANGE */
    for (u64 i = 0; i <= length; i++) out[i] = tasks[owner].cwd[i];
    return 0;
}

int task64_set_cwd(int id, const char *path) {
    int owner;
    u64 length = 0;

    if (!valid_id(id) || !path || path[0] != '/') return -22;   /* EINVAL */
    while (path[length]) {
        if (length >= (u64)K64_FS_PATH_MAX) return -36;         /* ENAMETOOLONG */
        length++;
    }
    owner = as_owner(id);
    for (u64 i = 0; i <= length; i++) tasks[owner].cwd[i] = path[i];
    return 0;
}

int task64_set_name(int id, const char *name) {
    if (!valid_id(id) || !name) return -22;                     /* EINVAL */
    comm_set(id, name);
    return 0;
}

void task64_get_name(int id, char out[16]) {
    int i = 0;

    if (!valid_id(id)) {
        out[0] = 0;
        return;
    }
    while (i < 15 && tasks[id].comm[i]) {
        out[i] = tasks[id].comm[i];
        i++;
    }
    out[i] = 0;
}

/* Reserve `pages` at the task's bump pointer. The reservation is recorded
 * before the caller maps anything, so a failed mapping does not have to
 * rewind the pointer: the address range is simply never reused. Threads
 * share the pointer through the space owner, so two threads never reserve
 * the same range. */
u64 task64_mmap_reserve(int id, u64 pages) {
    u64 base, next;

    if (!valid_id(id) || pages == 0 || pages > K64_USER_MMAP_PAGES_MAX)
        return 0;
    id = as_owner(id);
    base = tasks[id].mmap_next;
    if (base < K64_USER_MMAP_BASE) base = K64_USER_MMAP_BASE;
    next = base + pages * K64_PAGE_SIZE;
    if (next < base || next > K64_USER_STACK_BOTTOM) return 0;
    tasks[id].mmap_next = next;
    return base;
}

int task64_map_record(int id, u64 base, u64 pages, int owned, int shared) {
    if (!valid_id(id) || pages == 0) return 0;
    id = as_owner(id);
    for (u32 i = 0; i < K64_TASK_MAPS; i++) {
        map64_t *map = &mappings[id][i];

        if (map->used) continue;
        map->base = base;
        map->pages = pages;
        map->owned = owned ? 1u : 0u;
        map->shared = shared ? 1u : 0u;
        map->used = 1;
        return 1;
    }
    return 0;
}

/* 1 when `address` falls in a range another space also maps. */
int task64_map_shared(int id, u64 address) {
    if (!valid_id(id)) return 0;
    id = as_owner(id);
    for (u32 i = 0; i < K64_TASK_MAPS; i++) {
        map64_t *map = &mappings[id][i];
        u64 end;

        if (!map->used) continue;
        end = map->base + map->pages * K64_PAGE_SIZE;
        if (address >= map->base && address < end) return map->shared != 0;
    }
    return 0;
}

/* 1 when munmap may free the frame behind `address`. */
int task64_map_owned(int id, u64 address) {
    if (!valid_id(id)) return 1;
    id = as_owner(id);
    for (u32 i = 0; i < K64_TASK_MAPS; i++) {
        map64_t *map = &mappings[id][i];
        u64 end;

        if (!map->used) continue;
        end = map->base + map->pages * K64_PAGE_SIZE;
        if (address >= map->base && address < end) return map->owned != 0;
    }
    return 1;
}

/* Forget the part of a record that munmap released. A range that is covered
 * exactly is dropped and a partial overlap trims the record; a hole in the
 * middle is left in place on purpose, because keeping a range costs nothing
 * while splitting it would need a second slot that may not exist, and a
 * stale record never frees a frame that munmap did not unmap. */
void task64_map_drop(int id, u64 base, u64 length) {
    u64 end = base + length;

    if (!valid_id(id) || length == 0 || end < base) return;
    id = as_owner(id);
    for (u32 i = 0; i < K64_TASK_MAPS; i++) {
        map64_t *map = &mappings[id][i];
        u64 map_end;

        if (!map->used) continue;
        map_end = map->base + map->pages * K64_PAGE_SIZE;
        if (map_end <= base || map->base >= end) continue;
        if (map->base >= base && map_end <= end) {
            map->used = 0;
        } else if (map->base < base) {
            map->pages = (base - map->base) / K64_PAGE_SIZE;
            if (map->pages == 0) map->used = 0;
        } else {
            map->base = end;
            map->pages = (map_end - end) / K64_PAGE_SIZE;
            if (map->pages == 0) map->used = 0;
        }
    }
}

/* ------------------------------------------------------------ fork / exit
 * A forked child gets its own address space: paging64_clone_space shares
 * every page except the ones a mapping record marks shared, which are the
 * same frames writable in both spaces. A private page is mapped read-only
 * and copy-on-write in both, so the copy is paid for by whichever side
 * writes first and a process that never writes costs nothing.
 *
 * A child costs a 16 KiB kernel stack and a copied register frame. The
 * frame is the parent's syscall frame with RAX set to zero, so the child
 * resumes exactly where the parent returned from fork() but with the
 * child's return value.
 *
 * Nothing is released at exit: a DONE task keeps its space, frames and
 * stack until someone reaps it, which is what lets wait4() read the status
 * and the boot test inspect a fault. Reaping is the single cleanup point.
 */
/* `fork` aliases a shared range into the child, so this callback reports
 * every mapping record marked shared. It is used for the clone and for the
 * teardown of a half-built child space: an aliased frame belongs to the
 * parent (or the file cache), never to the child. */
static int fork_shared(u64 virt, void *ctx) {
    return task64_map_shared((int)(u64)ctx, virt);
}

/* At task exit only borrowed frames survive: a shared range the task itself
 * allocated (owned) is freed here like any other frame, while a shared file
 * page or a parent's mapping must stay alive. */
static int exit_keep(u64 virt, void *ctx) {
    int id = (int)(u64)ctx;

    return task64_map_shared(id, virt) && !task64_map_owned(id, virt);
}

/* Drop this task's claim on the address space. The last user frees the
 * frames (borrowed shared pages survive) and the page tables. If the owner
 * dies while a thread still runs, the mapping records and the bump pointer
 * move to that thread, so a later munmap â€” or the final exit â€” still sees
 * them, and no frame is leaked or freed twice. */
static void space_detach(int id) {
    int owner = as_owner(id);

    if (owner != id) {
        if (space_refs[owner] > 0) space_refs[owner]--;
        return;
    }
    if (space_refs[id] > 1) {
        for (int i = 1; i < (int)K64_TASK_MAX; i++) {
            if (i == id || tasks[i].state == K64_TASK_UNUSED) continue;
            if (space_owner[i] != id) continue;
            memcpy(mappings[i], mappings[id], sizeof(mappings[id]));
            memset(mappings[id], 0, sizeof(mappings[id]));
            tasks[i].space = tasks[id].space;
            tasks[i].mmap_next = tasks[id].mmap_next;
            {
                u64 k = 0;
                while (tasks[id].cwd[k] && k < K64_FS_PATH_MAX) {
                    tasks[i].cwd[k] = tasks[id].cwd[k];
                    k++;
                }
                tasks[i].cwd[k] = 0;
            }
            space_owner[i] = i;
            for (int j = 1; j < (int)K64_TASK_MAX; j++)
                if (j != i && space_owner[j] == id) space_owner[j] = i;
            space_refs[i] = space_refs[id] - 1;
            space_refs[id] = 0;
            space_owner[id] = id;
            return;
        }
    }
    if (tasks[id].space && space_refs[id] > 0) {
        paging64_free_space_frames(tasks[id].space, exit_keep,
                                   (void *)(u64)id);
        paging64_destroy_space(tasks[id].space);
    }
    space_refs[id] = 0;
}

/* Release everything a reaped task owns: descriptors, the user frames it
 * did not share with another space, its page tables and kernel stack. */
static void finalize_task(int id) {
    u64 stack;

    if (!valid_id(id) || id == 0) return;
    fs64_task_cleanup(id);
    space_detach(id);
    stack = tasks[id].stack_base;
    if (stack) kfree64((void *)stack);
    memset(&mappings[id], 0, sizeof(mappings[id]));
    memset(&tasks[id], 0, sizeof(tasks[id]));
    space_owner[id] = id;
    space_refs[id] = 0;
    tasks[id].state = K64_TASK_UNUSED;
}

/* CLONE_CHILD_SETTID/CLONE_CHILD_CLEARTID: the tid word lives in the child's
 * address space and is written there before the child can run, because a
 * forked caller only sees a copy of the parent's pages. The caller has
 * already validated the address against the parent's mappings, which the
 * child either shares (CLONE_VM) or owns as a copy. */
static void publish_child_tid(int child, u64 flags, u64 child_tid) {
    u32 tid = (u32)(child + 1);

    if (!child_tid) return;
    if (flags & K64_CLONE_CHILD_SETTID) {
        for (int i = 0; i < 4; i++)
            (void)store_user_byte(tasks[as_owner(child)].space,
                                  child_tid + (u64)i,
                                  (u8)(tid >> (8 * i)));
    }
    if (flags & K64_CLONE_CHILD_CLEARTID)
        tasks[child].clear_tid = child_tid;
}

regs64_t *sched64_fork(regs64_t *frame, u64 flags, u64 child_tid) {
    int parent = cur_task();
    int child;
    u64 space;
    u8 *stack;
    u64 top;
    regs64_t *child_frame;

    if (!enabled || parent <= 0 || tasks[parent].state != K64_TASK_RUNNING ||
        !tasks[parent].space) {
        frame->rax = (u64)0 - 11;          /* EAGAIN */
        return frame;
    }

    /* Claim the slot before the slow part. DONE is never scheduled, so the
     * half-built record stays invisible to another CPU's scheduler until the
     * READY store at the end of this function. */
    {
        u64 claim = spin64_lock(&sched_lock);
        child = find_free();
        if (child >= 0) tasks[child].state = K64_TASK_DONE;
        spin64_unlock(&sched_lock, claim);
    }
    if (child < 0) {
        frame->rax = (u64)0 - 11;
        return frame;
    }

    space = paging64_clone_space(tasks[parent].space, fork_shared,
                                 (void *)(u64)parent);
    if (!space) {
        tasks[child].state = K64_TASK_UNUSED;
        frame->rax = (u64)0 - 12;          /* ENOMEM */
        return frame;
    }

    stack = (u8 *)kmalloc64(K64_TASK_STACK_SIZE);
    if (!stack) {
        paging64_free_space_frames(space, fork_shared, (void *)(u64)parent);
        paging64_destroy_space(space);
        tasks[child].state = K64_TASK_UNUSED;
        frame->rax = (u64)0 - 12;
        return frame;
    }
    top = ((u64)stack + K64_TASK_STACK_SIZE) & ~15ull;

    child_frame = frame_on_stack(top, frame->rip);
    *child_frame = *frame;
    child_frame->rax = 0;                  /* fork() returns 0 in the child */

    /* SSE state lives in the registers while the task runs: save the parent
     * now so the child starts with exactly the same state. */
    fxsave64(fxsave_areas[parent]);
    memcpy(fxsave_areas[child], fxsave_areas[parent], sizeof(fxsave_default));

    tasks[child].id = (u32)child;
    tasks[child].parent = parent;
    /* A forked child leads its own thread group, so getpid() has to report
     * the child and not the parent it was copied from. Only clone() with
     * CLONE_THREAD shares a group id. */
    tasks[child].tgid = (u32)child;
    /* Inherit the CPU: the child's address space is a copy and the syscall
     * layer's shared state is not locked, so the child must not run beside
     * its parent on another CPU. */
    tasks[child].cpu = tasks[parent].cpu;
    tasks[child].space = space;
    tasks[child].stack_base = (u64)stack;
    tasks[child].stack_top = top;
    tasks[child].frame = child_frame;
    tasks[child].exit_status = 0;
    tasks[child].term_signal = 0;
    stop_state_reset(child);
    tasks[child].fault_vector = 0;
    tasks[child].fault_address = 0;
    tasks[child].mmap_next = tasks[parent].mmap_next;
    tasks[child].futex_addr = 0;
    /* The tid word is the child's own, set by publish_child_tid() below when
     * the clone() asked for it; inheriting the parent's would clear a word in
     * a space the child only copied. */
    tasks[child].clear_tid = 0;
    /* A new process starts in its parent's group and session; the robust
     * list belongs to the old image and does not exist here. */
    tasks[child].pgrp = tasks[parent].pgrp;
    tasks[child].sid = tasks[parent].sid;
    tasks[child].robust_head = 0;
    tasks[child].fs_base = tasks[parent].fs_base;
    tasks[child].gs_base = tasks[parent].gs_base;
    tasks[child].brk = 0;
    tasks[child].cwd[0] = '/';
    tasks[child].cwd[1] = 0;
    {
        int owner = as_owner(parent);
        u64 i = 0;
        tasks[child].brk = tasks[owner].brk;
        while (tasks[owner].cwd[i] && i < K64_FS_PATH_MAX) {
            tasks[child].cwd[i] = tasks[owner].cwd[i];
            i++;
        }
        tasks[child].cwd[i] = 0;
        comm_set(child, tasks[owner].comm);
    }
    signals_inherit(child, parent);
    space_owner[child] = child;
    space_refs[child] = 1;

    /* Inherit the mapping table. A shared range becomes borrow-only in the
     * child, because the frames belong to the original mapping or to the
     * file cache; everything else was copied and is the child's to free. */
    for (u32 i = 0; i < K64_TASK_MAPS; i++) {
        mappings[child][i] = mappings[parent][i];
        if (mappings[child][i].used && mappings[child][i].shared)
            mappings[child][i].owned = 0;
    }

    fs64_fork_fds(parent, child);
    publish_child_tid(child, flags, child_tid);
    tasks[child].state = K64_TASK_READY;

    frame->rax = (u64)(child + 1);          /* pid is index + 1, like getpid */
    return frame;
}

/* clone() with CLONE_VM: a second task in the same address space. Nothing
 * is copied â€” not the page tables, not the mapping records, not the bump
 * pointer â€” so a store in either task is visible to the other, which is what
 * makes this a thread instead of a process. The child resumes at the same
 * RIP as the caller (right after the syscall) with RAX=0 and the caller's
 * requested stack. CLONE_SETTLS gives it its own FS base, which is what a
 * second thread needs to reach its own thread-local block. It is reapable by
 * the task that created it. */
regs64_t *sched64_clone(regs64_t *frame, u64 flags, u64 child_stack,
                        u64 tls, u64 child_tid) {
    int parent = cur_task();
    int child, owner;
    u8 *stack;
    u64 top;
    regs64_t *child_frame;

    if (!(flags & K64_CLONE_VM)) return sched64_fork(frame, flags, child_tid);

    if (!enabled || parent <= 0 || tasks[parent].state != K64_TASK_RUNNING ||
        !tasks[parent].space || !child_stack ||
        child_stack < K64_USER_BASE || child_stack >= K64_USER_END ||
        (child_stack & 15ull) ||
        ((flags & K64_CLONE_SETTLS) &&
         (tls < K64_USER_BASE || tls >= K64_USER_END)) ||
        (flags & ~(u64)K64_CLONE_SUPPORTED)) {
        frame->rax = (u64)0 - 22;          /* EINVAL */
        return frame;
    }
    if ((flags & K64_CLONE_THREAD) && !valid_id((int)tasks[parent].tgid)) {
        frame->rax = (u64)0 - 22;
        return frame;
    }

    {
        u64 claim = spin64_lock(&sched_lock);
        child = find_free();
        if (child >= 0) tasks[child].state = K64_TASK_DONE;
        spin64_unlock(&sched_lock, claim);
    }
    if (child < 0) {
        frame->rax = (u64)0 - 11;          /* EAGAIN */
        return frame;
    }

    stack = (u8 *)kmalloc64(K64_TASK_STACK_SIZE);
    if (!stack) {
        tasks[child].state = K64_TASK_UNUSED;
        frame->rax = (u64)0 - 12;          /* ENOMEM */
        return frame;
    }
    top = ((u64)stack + K64_TASK_STACK_SIZE) & ~15ull;

    child_frame = frame_on_stack(top, frame->rip);
    *child_frame = *frame;
    child_frame->rax = 0;                  /* clone() returns 0 in the child */
    child_frame->rsp = child_stack;

    /* The XMM state belongs to the new thread too: it starts where the
     * caller is right now. */
    fxsave64(fxsave_areas[parent]);
    memcpy(fxsave_areas[child], fxsave_areas[parent], sizeof(fxsave_default));

    owner = as_owner(parent);
    tasks[child].id = (u32)child;
    tasks[child].parent = parent;
    tasks[child].tgid = (flags & K64_CLONE_THREAD) ? tasks[parent].tgid
                                                   : (u32)child;
    tasks[child].cpu = tasks[parent].cpu;
    tasks[child].space = tasks[owner].space;
    tasks[child].stack_base = (u64)stack;
    tasks[child].stack_top = top;
    tasks[child].frame = child_frame;
    tasks[child].exit_status = 0;
    tasks[child].term_signal = 0;
    stop_state_reset(child);
    tasks[child].fault_vector = 0;
    tasks[child].fault_address = 0;
    tasks[child].futex_addr = 0;
    tasks[child].clear_tid = 0;
    /* Threads share their group's group and session ids. The robust list is
     * per thread: the new thread starts with none. */
    tasks[child].pgrp = tasks[parent].pgrp;
    tasks[child].sid = tasks[parent].sid;
    tasks[child].robust_head = 0;
    /* A thread is released by this CPU at its next switch only when it is
     * detached and therefore unjoinable; a plain cloned thread stays a
     * waitable child, exactly like the i386 port. */
    tasks[child].detached = (flags & K64_CLONE_DETACH) &&
                            (flags & K64_CLONE_THREAD);
    if (flags & K64_CLONE_SETTLS)
        tasks[child].fs_base = tls;
    else
        tasks[child].fs_base = tasks[parent].fs_base;
    tasks[child].gs_base = tasks[parent].gs_base;
    tasks[child].brk = 0;
    {
        int source = as_owner(parent);
        u64 i = 0;
        while (tasks[source].cwd[i] && i < K64_FS_PATH_MAX) {
            tasks[child].cwd[i] = tasks[source].cwd[i];
            i++;
        }
        tasks[child].cwd[i] = 0;
        comm_set(child, tasks[source].comm);
    }
    signals_inherit(child, parent);
    /* The space, its mapping records and the bump pointer stay with the
     * owner; the new thread is one more user until it is reaped. */
    space_owner[child] = owner;
    space_refs[owner]++;

    if (flags & K64_CLONE_FILES)
        fs64_share_fds(parent, child);
    else
        fs64_fork_fds(parent, child);

    publish_child_tid(child, flags, child_tid);
    tasks[child].state = K64_TASK_READY;
    frame->rax = (u64)(child + 1);
    return frame;
}

/* Park the caller on a futex word. The value check already happened in the
 * syscall, so this only has to record where the task sleeps, complete the
 * syscall (RAX=0) and switch away. The frame is saved *before* the state
 * changes, because the task is not RUNNING any more when switch_to looks at
 * it, yet a wake must resume it through that exact frame. */
static regs64_t *park_task(regs64_t *frame, u64 address, u64 result,
                           int (*ready)(void), int *parked) {
    k64_percpu_t *cpu = this_cpu();
    int id;
    u64 flags;

    if (parked) *parked = 0;
    if (!enabled || !cpu || !cpu->current) {
        frame->rax = (u64)0 - 22;          /* EINVAL */
        return frame;
    }
    id = (int)cpu->current;
    if (id <= 0) {
        frame->rax = (u64)0 - 22;          /* EINVAL */
        return frame;
    }

    fxsave64(fxsave_areas[id]);
    frame->rax = result;
    flags = spin64_lock(&sched_lock);
    /* A peer can end this task between the value check and here (exit_group,
     * execve from a thread, a group signal on another CPU). Parking would
     * resurrect a task that is already DONE, so it switches away instead and
     * never resumes this frame. */
    if (tasks[id].state == K64_TASK_DONE) {
        spin64_unlock(&sched_lock, flags);
        if (parked) *parked = 1;
        return switch_away("HAKU64-TASK-HALT: an ended task tried to park\r\n");
    }
    tasks[id].frame = frame;
    tasks[id].futex_addr = address;
    tasks[id].state = K64_TASK_WAIT;
    /* `ready` runs with the task lock held, which is what closes the
     * lost-wakeup window: whatever it tests is published under the same lock
     * the waker takes, so a wake either happens before this check (and is
     * seen) or after the WAIT state exists (and finds the task). */
    if (ready && ready()) {
        tasks[id].futex_addr = 0;
        tasks[id].state = K64_TASK_RUNNING;
        spin64_unlock(&sched_lock, flags);
        return frame;
    }
    spin64_unlock(&sched_lock, flags);
    if (parked) *parked = 1;

    return switch_away("HAKU64-TASK-HALT: every task is parked\r\n");
}

regs64_t *sched64_park(regs64_t *frame, u64 address, u64 result) {
    return park_task(frame, address, result, 0, 0);
}

regs64_t *sched64_park_until(regs64_t *frame, u64 address, u64 result,
                             int (*ready)(void), int *parked) {
    return park_task(frame, address, result, ready, parked);
}

/* Wake up to `count` tasks parked on `address`. The match is on the virtual
 * address alone, not on the address space: a futex on a MAP_SHARED page is
 * the same word in two processes, and a spurious wakeup is allowed by the
 * contract (the waiter re-checks the word) while a missed one deadlocks. */
int sched64_futex_wake(int id, u64 address, int count) {
    int woken = 0;
    u32 cpus_mask = 0;
    u64 flags;

    if (!valid_id(id) || count <= 0) return 0;

    flags = spin64_lock(&sched_lock);
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (tasks[i].state != K64_TASK_WAIT) continue;
        if (tasks[i].futex_addr != address) continue;
        tasks[i].futex_addr = 0;
        tasks[i].state = K64_TASK_READY;
        if (tasks[i].cpu < K64_SMP_MAX_CPUS)
            cpus_mask |= 1u << tasks[i].cpu;
        if (++woken >= count) break;
    }
    spin64_unlock(&sched_lock, flags);

    /* A waiter on another CPU only notices the state change when its own
     * scheduler next runs, so ask each affected CPU to reschedule now. */
    for (u32 c = 0; c < K64_SMP_MAX_CPUS; c++)
        if (cpus_mask & (1u << c)) smp64_resched_cpu(c);
    return woken;
}

/* execve from a thread: Linux ends the other threads of the group, and the
 * caller keeps the address space. The mapping ledger, the bump pointer and
 * the break live in the owner's slot, so they move to the caller first; the
 * image swap can then free the old space as if the caller had always owned
 * it. A live task outside the group sharing the space makes this impossible
 * (the caller would not be its last user), so the call is refused before
 * anything is ended and the peer state changes are the only ones made. */
static int exec_take_space(int id) {
    k64_percpu_t *cpu = this_cpu();
    int owner = as_owner(id);
    int old_parent = tasks[id].parent;
    u32 tgid = tasks[id].tgid;
    u32 cpus_mask = 0, refs = 1;
    tid_word64_t words[K64_TASK_MAX];
    int count = 0, cpu_index = cpu ? (int)cpu->index : 0;
    u64 flags;

    if (!enabled || !cpu) return 0;

    /* Pre-flight: a live user with a different group id belongs to another
     * process, so the caller cannot take the space over. */
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (i == id || tasks[i].state == K64_TASK_UNUSED) continue;
        if (space_owner[i] != owner) continue;
        if (tasks[i].state == K64_TASK_DONE) continue;
        if (tasks[i].tgid != tgid) return 0;
    }

    flags = spin64_lock(&sched_lock);
    /* The group leader is usually the caller's parent, and it is one of the
     * threads that ends here: the caller inherits the leader's parent, which
     * is what keeps a reaped exec'd thread from losing its status. */
    if (old_parent != id && valid_id(old_parent) &&
        tasks[old_parent].tgid == tgid) {
        int grand = tasks[old_parent].parent;
        tasks[id].parent = (grand == 0 || !valid_id(grand)) ? -1 : grand;
    }
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (i == id || tasks[i].state == K64_TASK_UNUSED) continue;
        if (tasks[i].tgid != tgid) continue;
        if (tasks[i].state == K64_TASK_DONE) continue;
        words[count] = finish_locked(i, 0, 0);
        count++;
        if (tasks[i].cpu != cpu_index && tasks[i].cpu < K64_SMP_MAX_CPUS)
            cpus_mask |= 1u << tasks[i].cpu;
    }
    /* The caller is now the owner. The reference count still includes every
     * thread that was just ended but not yet reaped, because each of them
     * drops its reference in finalize_task. */
    for (int i = 1; i < (int)K64_TASK_MAX; i++)
        if (i != id && tasks[i].state != K64_TASK_UNUSED &&
            space_owner[i] == owner)
            refs++;
    if (owner != id) {
        memcpy(mappings[id], mappings[owner], sizeof(mappings[id]));
        memset(mappings[owner], 0, sizeof(mappings[owner]));
        tasks[id].space = tasks[owner].space;
        tasks[id].mmap_next = tasks[owner].mmap_next;
        tasks[id].brk = tasks[owner].brk;
        {
            u64 k = 0;
            while (tasks[owner].cwd[k] && k < K64_FS_PATH_MAX) {
                tasks[id].cwd[k] = tasks[owner].cwd[k];
                k++;
            }
            tasks[id].cwd[k] = 0;
        }
        space_refs[owner] = 0;
        space_owner[owner] = owner;
    }
    space_owner[id] = id;
    space_refs[id] = refs;
    tasks[id].tgid = (u32)id;
    spin64_unlock(&sched_lock, flags);

    for (int i = 0; i < count; i++) {
        robust_release(&words[i]);
        clear_tid_word(&words[i]);
    }
    for (u32 c = 0; c < K64_SMP_MAX_CPUS; c++)
        if (cpus_mask & (1u << c)) smp64_resched_cpu(c);
    return 1;
}

/* execve's hand-off: the caller has just loaded a fresh image, so the old
 * space is unreachable from ring 3 and is released here (aliased shared
 * pages survive, exactly as they do at exit). The mapping table belongs to
 * the old image and is cleared; the new image starts with an empty anonymous
 * window. The caller is responsible for RIP/RSP and for switching CR3.
 * Called from a thread, the rest of the group first ends (Linux semantics);
 * a task that shares its space with a separate process is refused. */
int task64_exec(int id, u64 space) {
    if (!valid_id(id) || id == 0 || !space) return 0;
    if (as_owner(id) != id || space_refs[id] > 1) {
        if (!exec_take_space(id)) return 0;
    }
    if (tasks[id].space && tasks[id].space != space) {
        paging64_free_space_frames(tasks[id].space, exit_keep,
                                   (void *)(u64)id);
        paging64_destroy_space(tasks[id].space);
    }
    memset(&mappings[id], 0, sizeof(mappings[id]));
    tasks[id].space = space;
    tasks[id].mmap_next = K64_USER_MMAP_BASE;
    tasks[id].fault_vector = 0;
    tasks[id].fault_address = 0;
    /* The old image's tid word and futex address are gone with its pages: a
     * later exit must not clear a word the new program happens to have at
     * the same address. */
    tasks[id].clear_tid = 0;
    tasks[id].futex_addr = 0;
    /* The robust list belongs to the old image; the new one registers its
     * own. The process group and session survive exec, as in Linux. */
    tasks[id].robust_head = 0;
    /* A caught signal is reset to its default action, an ignored one stays
     * ignored, and the blocked mask carries over; the handler address and the
     * alternate stack belonged to the old image. */
    signals_exec(id);
    /* The old image's thread pointer dies with it. Clearing the fields and
     * the live MSRs means the new program sees FS/GS base 0 until it calls
     * arch_prctl, exactly like a freshly exec'd Linux process. */
    tasks[id].fs_base = 0;
    tasks[id].gs_base = 0;
    write_msr64(K64_MSR_FS_BASE, 0);
    write_msr64(K64_MSR_KERNEL_GS_BASE, 0);
    return 1;
}

/* Reap or report one child of `parent`. `pid` < 0 means any child, otherwise
 * it must match the child's pid. `options` is the subset of wait4's flags the
 * kernel honours: WUNTRACED asks for a stop event and WCONTINUED for a
 * continue event, neither of which reaps the child. An exited child always
 * wins, because its status is the one a parent must not lose.
 *
 * Returns the child's pid, -ECHILD when there is no such child, or -EAGAIN
 * when a matching child exists but has no event the caller asked for. */
int task64_reap(int parent, int pid, u32 options, u64 *status) {
    int match = -1, found = -1, reap = 0;
    u64 code = 0, flags;

    if (!valid_id(parent)) return -3;      /* ESRCH */

    flags = spin64_lock(&sched_lock);
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (tasks[i].state == K64_TASK_UNUSED) continue;
        if (tasks[i].parent != parent) continue;
        /* A detached thread frees its own slot on the CPU that ran it; it is
         * not waitable, exactly like a detached pthread. */
        if (tasks[i].detached) continue;
        /* `pid` is the user-visible id (index + 1), not the slot index. */
        if (pid >= 0 && (int)tasks[i].id + 1 != pid) continue;
        if (tasks[i].state == K64_TASK_DONE) {
            code = tasks[i].term_signal
                       ? (u64)tasks[i].term_signal
                       : (tasks[i].exit_status & 0xFFu) << 8;
            found = i;
            reap = 1;
            break;
        }
        /* A stop is one event: it is reported once and the child stays put,
         * so the next wait4 without WUNTRACED still blocks on its exit. */
        if (tasks[i].state == K64_TASK_STOP && tasks[i].stop_reported &&
            (options & K64_WUNTRACED)) {
            code = K64_WSTATUS_STOPPED(tasks[i].stop_signal);
            tasks[i].stop_reported = 0;
            found = i;
            break;
        }
        if (tasks[i].continued && (options & K64_WCONTINUED)) {
            code = 0xFFFFull;
            tasks[i].continued = 0;
            found = i;
            break;
        }
        match = i;
    }
    spin64_unlock(&sched_lock, flags);

    if (found < 0) return match < 0 ? -10 : -11;   /* ECHILD / EAGAIN */
    if (status) *status = code;
    if (reap) finalize_task(found);
    return found + 1;
}

/* Raise `signal` for one task. The kernel stores a pending bit; the action
 * runs in sys64_signal_deliver() just before the task returns to ring 3, so a
 * handler can end a syscall but never interrupt the middle of one. The target
 * may be the caller: raise() is itself a syscall, and delivery happens on the
 * way out of it. A parked task (futex or console read) is woken with EINTR so
 * the signal is not stuck behind a wait that may never end; a blocked signal
 * only sets the bit, and the wake happens when the mask opens.
 *
 * A stopped task needs the same treatment from the other side: SIGCONT (and
 * SIGKILL, which no mask hides) makes it runnable again and records the
 * resume for wait4(WCONTINUED). Every other signal stays pending until the
 * task is continued, which is what POSIX says a stopped process does. */
int task64_raise(int id, u32 signal) {
    u32 bit, owner;
    u64 flags;

    if (!valid_id(id) || tasks[id].state == K64_TASK_UNUSED) return -3;
    if (signal > K64_NSIG) return -22;
    if (signal == 0) return 0;

    bit = K64_SIG_BIT(signal);
    flags = spin64_lock(&sched_lock);
    if (tasks[id].state == K64_TASK_DONE) {
        spin64_unlock(&sched_lock, flags);
        return 0;
    }
    owner = tasks[id].cpu;
    tasks[id].signals.pending |= bit;
    if ((bit & ~tasks[id].signals.blocked) != 0) {
        if (tasks[id].state == K64_TASK_WAIT) {
            tasks[id].futex_addr = 0;
            tasks[id].state = K64_TASK_READY;
            if (tasks[id].frame) tasks[id].frame->rax = (u64)0 - K64_SIG_EINTR;
        } else if (tasks[id].state == K64_TASK_STOP &&
                   (signal == K64_SIGCONT || signal == K64_SIGKILL)) {
            /* A continue is one event: a second SIGCONT, or a continue of a
             * task that was never stopped, reports nothing. */
            if (signal == K64_SIGCONT) {
                tasks[id].stop_signal = 0;
                tasks[id].stop_reported = 0;
                tasks[id].continued = 1;
            }
            tasks[id].state = K64_TASK_READY;
        }
    }
    spin64_unlock(&sched_lock, flags);
    smp64_resched_cpu(owner);
    return 0;
}

/* The one-task form of kill: a tid names a thread, so the signal stays with
 * that task instead of going to its group. */
int task64_signal(int id, u32 signal) {
    return task64_raise(id, signal);
}

k64_sigstate_t *task64_signals(int id) {
    if (!valid_id(id) || tasks[id].state == K64_TASK_UNUSED) return 0;
    return &tasks[id].signals;
}

int task64_signal_pending(int id) {
    k64_sigstate_t *state;

    if (!valid_id(id) || tasks[id].state == K64_TASK_UNUSED) return 0;
    state = &tasks[id].signals;
    return (state->pending & ~state->blocked & K64_SIG_MASK_ALL) != 0;
}

/* kill(2) names a process, and a process is its thread group. A
 * process-directed signal goes to the group leader, or to the first live
 * thread when the leader is already gone; Linux makes the same choice among
 * the threads that do not block it. A group whose only members are zombies
 * accepts the signal and drops it. */
int task64_signal_group(int id, u32 signal) {
    int pick = -1;
    u32 tgid;
    u64 flags;

    if (!valid_id(id) || tasks[id].state == K64_TASK_UNUSED) return -3;
    if (signal > K64_NSIG) return -22;
    if (signal == 0) return 0;
    tgid = tasks[id].tgid;

    flags = spin64_lock(&sched_lock);
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (tasks[i].state == K64_TASK_UNUSED || tasks[i].tgid != tgid) continue;
        if (tasks[i].state == K64_TASK_DONE) continue;
        if ((u32)i == tgid) {
            pick = i;
            break;
        }
        if (pick < 0) pick = i;
    }
    spin64_unlock(&sched_lock, flags);
    return pick < 0 ? 0 : task64_raise(pick, signal);
}

int task64_parent(int id) {
    if (!valid_id(id) || tasks[id].parent < 0) return -1;
    return tasks[id].parent;
}

/* One bounded scan of the task table (K64_TASK_MAX entries, with the lock
 * held): a process group is alive while any non-zombie member exists. */
int task64_pgrp_valid(u32 pgrp) {
    u64 flags;
    int valid = 0;

    if (pgrp == 0) return 0;
    flags = spin64_lock(&sched_lock);
    for (int i = 1; i < (int)K64_TASK_MAX; i++) {
        if (tasks[i].state == K64_TASK_UNUSED ||
            tasks[i].state == K64_TASK_DONE)
            continue;
        if (tasks[i].pgrp != pgrp) continue;
        valid = 1;
        break;
    }
    spin64_unlock(&sched_lock, flags);
    return valid;
}

/* Total across CPUs: the self-test asserts that switching happened, and with
 * a per-CPU counter that question only has a machine-wide answer. */
u64 sched64_switches(void) {
    u64 total = 0;

    for (u32 i = 0; i < K64_SMP_MAX_CPUS; i++) total += cpus64[i].switches;
    return total;
}

int sched64_current(void) {
    return cur_task();
}

/* ------------------------------------------------------- application CPUs
 * An AP starts with no task: `current` is (u32)-1 until the bootstrap
 * processor has built its idle task and released it. The idle task is a
 * normal kernel task that never exits, so every later switch has somewhere to
 * land, and `isr64_resume64` is the one-time lie that "this CPU was
 * preempted right there". */

static void k64_idle_main(void) {
    /* The frame is built with IF set, so HLT sleeps until the local timer or
     * an IPI wakes the CPU; the interrupt stub returns here afterwards. */
    for (;;) cpu_halt64();
}

/* Runs on the bootstrap processor, before that AP is released. The stack is
 * allocated from the shared kernel heap while one CPU is still the only
 * allocator user, which is what makes the hand-off simple. */
int sched64_prepare_ap(u32 cpu_index) {
    int id;

    if (cpu_index == 0 || cpu_index >= K64_SMP_MAX_CPUS) return -1;
    if (cpus64[cpu_index].idle != (u32)-1) return (int)cpus64[cpu_index].idle;

    id = task64_create_kernel_on(cpu_index, k64_idle_main);
    if (id < 0) return -1;
    cpus64[cpu_index].idle = (u32)id;
    return id;
}

/* Runs on the AP. Never returns: the CPU is now a task context, so every
 * later entry into the kernel is an ordinary interrupt frame. */
void sched64_start_ap(u32 cpu_index) {
    k64_percpu_t *cpu = &cpus64[cpu_index];
    int idle;
    u64 flags;

    if (cpu_index == 0 || cpu_index >= K64_SMP_MAX_CPUS || !cpu->online) return;

    flags = spin64_lock(&sched_lock);
    idle = (int)cpu->idle;
    if (idle < 0) {
        spin64_unlock(&sched_lock, flags);
        return;
    }
    cpu->current = (u32)idle;
    cpu->cursor = (u32)idle;
    cpu->active_space = tasks[idle].space;
    tasks[idle].state = K64_TASK_RUNNING;
    if (tasks[idle].stack_top) {
        gdt64_set_rsp0_cpu(cpu_index, tasks[idle].stack_top);
        cpu->rsp0 = tasks[idle].stack_top;
    }
    /* Leave interrupts off across the unwind: a tick arriving between the
     * state above and the IRETQ would save a frame from the parking loop as
     * the idle task's context. The frame restores IF itself. */
    spin64_unlock(&sched_lock, 0);

    timer64_lapic_start_local();
    /* STAR/LSTAR/SFMASK are MSRs, hence per CPU: without this an AP has no
     * SYSCALL entry point and the first ring-3 call from a task pinned here
     * jumps to LSTAR=0 instead of sys64_dispatch. */
    syscall64_init();
    isr64_resume64(tasks[idle].frame);
}
