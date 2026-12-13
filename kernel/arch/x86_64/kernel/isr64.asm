; Haku x86-64 interrupt entry stubs and the handful of instructions MSVC
; cannot express (MSVC x64 has no inline assembly at all).
;
; The 32-bit kernel's isr.asm pushes a frame of 32-bit registers. Here the
; CPU pushes five 8-byte words on a ring-0 interrupt (SS, RSP, RFLAGS, CS,
; RIP) instead of five 4-byte ones, so the saved frame is a regs64_t and the
; C dispatcher reads 64-bit fields. Everything else follows the same model:
; a uniform stub per vector, an error-code slot that is zero-filled for the
; vectors the CPU does not supply one for, and a single common path that
; saves the general registers, calls C, and returns with IRETQ.
;
; Stack frame the C side sees (lowest address first, i.e. in push order
; reversed):
;
;   r15 r14 r13 r12 r11 r10 r9 r8 rbp rdi rsi rdx rcx rbx rax
;   vector error rip cs rflags rsp ss
;
; `vector` and `error` are the two words the stub pushes; rip..ss are the
; CPU's own frame. When the interrupt arrives in ring 0 the CPU does not
; push SS/RSP, so those two slots hold whatever was on the stack — the C
; dispatcher only reports them for a ring-3 frame.

[BITS 64]

global isr64_load_idt
global gdt64_load
global tss64_load
global sti64
global cli64
global apic_msr_enable64
global cpu_atomic_exchange64
global read_cr2_64
global read_cr3_64
global write_cr3_64
global enable_sse64
global fxsave64
global fxrstor64
global cpu_pause64
global outb64
global inb64
global inw64
global outw64
global outl64
global inw_string64

global int3_probe64
global probe_load64
global probe_load64_fault
global probe_load64_resume
global probe_div64
global probe_div64_fault
global probe_div64_resume

global k64_cpu
global read_msr64
global write_msr64
global read_rflags64
global write_rflags64
global isr64_resume64
global isr64_percpu_offsets

extern isr64_dispatch
extern sys64_dispatch
extern sys64_signal_deliver

; User selectors the SYSCALL stub writes into the frame it builds. They
; must match K64_USER_CS/K64_USER_DS in haku64.h, including RPL 3.
%define USER_CS 0x23
%define USER_SS 0x1B

; Must match K64_VEC_SIGRET in haku64.h: a frame carrying this value is a
; signal frame or an rt_sigreturn frame and goes back through IRETQ.
%define VEC_SIGRET 0x1FF

; Offsets inside k64_percpu_t that this file reads through GS. haku64.h
; documents the layout and percpu64_offsets_ok() cross-checks these two
; constants at boot, because a reordering there would silently switch a
; system call onto the wrong stack.
%define CPU_RSP0      8
%define CPU_USER_RSP  16

section .text

; ------------------------------------------------------------------ stubs
; Vectors that push an error code: #DF(8) #TS(10) #NP(11) #SS(12) #GP(13)
; #PF(14) #AC(17) #CP(21) #VC(29) #SX(30). Every other vector gets a zero
; pushed so the frame layout never changes.

%macro ISR_NOERR 1
global isr64_%1
isr64_%1:
    push qword 0                 ; no error code: keep the frame uniform
    push qword %1
    jmp isr64_common
%endmacro

%macro ISR_ERR 1
global isr64_%1
isr64_%1:
    push qword %1                ; the CPU already pushed the error code
    jmp isr64_common
%endmacro

%macro IRQ_STUB 1
global irq64_%1
irq64_%1:
    push qword 0
    push qword (32 + %1)
    jmp isr64_common
%endmacro

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31

; The system call gate. It is the one vector a ring-3 program may invoke
; (the IDT entry is DPL 3, see idt64_init), and it uses the same frame as
; every other trap: vector 0x80 plus a zero error-code slot.
ISR_NOERR 128

IRQ_STUB 0
IRQ_STUB 1
IRQ_STUB 2
IRQ_STUB 3
IRQ_STUB 4
IRQ_STUB 5
IRQ_STUB 6
IRQ_STUB 7
IRQ_STUB 8
IRQ_STUB 9
IRQ_STUB 10
IRQ_STUB 11
IRQ_STUB 12
IRQ_STUB 13
IRQ_STUB 14
IRQ_STUB 15

global isr64_default
isr64_default:
    push qword 0
    push qword 0xFF
    jmp isr64_common

; Vectors the local APIC delivers: the per-CPU timer and the two IPIs. They
; use the same frame as everything else, so a tick can preempt a task through
; exactly the path IRQ0 uses.
ISR_NOERR 64
ISR_NOERR 65
ISR_NOERR 66

; ------------------------------------------------------------- common path
isr64_common:
    ; A trap from ring 3 arrives with the *user* GS base, because entering
    ; the kernel does not switch it. The per-CPU block is only reachable
    ; after SWAPGS, and a trap from ring 0 (which is already running with it
    ; loaded) must not swap. The frame's CS sits 24 bytes above RSP until
    ; the general registers are pushed, and 144 bytes above once they are.
    test byte [rsp + 24], 3
    jz .same_ring
    swapgs
.same_ring:

    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    ; The Microsoft x64 ABI wants RSP 16-byte aligned at the CALL, plus 32
    ; bytes of shadow space. RBP holds the frame pointer across the call
    ; because it is callee-saved; the dispatcher returns the frame to pop,
    ; which lets a future context switch hand back a different one.
    mov rbp, rsp
    mov rcx, rsp                 ; regs64_t *frame
    and rsp, ~0xF
    sub rsp, 32
    call isr64_dispatch
    mov rbp, rax
    mov rsp, rbp

; Shared tail: RSP points at a regs64_t and IRETQ consumes its CPU frame.
; Resuming a ring-3 frame has to hand GS back to the user value, mirroring
; the entry swap; a ring-0 frame keeps the per-CPU block loaded.
isr64_restore:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                  ; vector + error code
    test byte [rsp + 8], 3       ; frame->cs
    jz .kernel_frame
    swapgs
.kernel_frame:
    iretq

; void isr64_resume64(regs64_t *frame)   [Microsoft x64: frame in RCX]
; Unwind into `frame` instead of returning. An application processor starts
; its first task this way: there is no interrupted context to return to, so
; it adopts the created frame as if it had been preempted there.
isr64_resume64:
    mov rsp, rcx
    jmp isr64_restore

; ------------------------------------------------------- SYSCALL and SYSRET
; void syscall64_setup(u64 star, u64 lstar, u64 fmask)
; STAR picks the kernel and user segments, LSTAR the entry point, and FMASK
; the RFLAGS bits SYSCALL clears on the way in. EFER.SCE enables the pair.
global syscall64_setup
syscall64_setup:
    mov r9, rcx                  ; STAR
    mov r10, rdx                 ; LSTAR
    mov r11, r8                  ; FMASK
    mov ecx, 0xC0000081
    mov rax, r9
    mov rdx, r9
    shr rdx, 32
    wrmsr
    mov ecx, 0xC0000082
    mov rax, r10
    mov rdx, r10
    shr rdx, 32
    wrmsr
    mov ecx, 0xC0000084
    mov rax, r11
    mov rdx, r11
    shr rdx, 32
    wrmsr
    mov ecx, 0xC0000080          ; EFER
    rdmsr
    or eax, 1                    ; SCE: enable SYSCALL/SYSRET
    wrmsr
    ret

; SYSCALL entry. On arrival RCX holds the user RIP, R11 the user RFLAGS,
; RSP is still the user stack, and CS/SS already name the kernel segments.
; SYSCALL does not switch GS, so the first thing the stub does is SWAPGS:
; after it, gs:[K64_CPU_RSP0] is this CPU's kernel stack top and
; gs:[K64_CPU_USER_RSP] is scratch for the user stack pointer. Both live in
; the per-CPU block, which is what makes two CPUs taking a system call at the
; same time independent.
;
; The handler wants the same regs64_t frame every interrupt builds, so the
; stub manufactures one on the task's kernel stack (RSP0). The frame
; records vector 0x80 and the user selectors, which is what the C dispatcher
; already tests with `cs & 3`. An ordinary return uses SYSRET: RCX/R11 are
; clobbered by the SYSCALL ABI anyway, so a caller cannot expect them to
; survive the call. A frame the dispatcher marks with VEC_SIGRET (a signal
; handler or an rt_sigreturn) has to preserve RCX/R11, and takes the IRETQ
; tail instead.
global syscall64_entry
syscall64_entry:
    swapgs
    mov [gs:CPU_USER_RSP], rsp
    mov rsp, [gs:CPU_RSP0]
    test rsp, rsp
    jz .no_stack

    push qword USER_SS
    push qword [gs:CPU_USER_RSP]
    push r11                     ; user RFLAGS
    push qword USER_CS
    push rcx                     ; user RIP
    push qword 0                 ; error code
    push qword 128               ; same number as the INT 0x80 gate
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rbp, rsp
    mov rcx, rsp                 ; regs64_t *frame
    and rsp, ~0xF
    sub rsp, 32                  ; shadow space
    call sys64_dispatch
    ; Signal delivery is the last step before ring 3, so a handler runs with a
    ; clean syscall behind it. Every dispatcher return goes through here,
    ; including the early ones (fork, clone, exec, futex, exit).
    mov rcx, rax
    and rsp, ~0xF
    sub rsp, 32
    call sys64_signal_deliver
    mov rsp, rax                 ; frame to resume

    ; SYSRET can only return to ring 3, and it forces RCX to the return RIP
    ; and R11 to the flags. A signal handler's first argument is in RCX, and
    ; an rt_sigreturn frame has to hand back the interrupted RCX/R11, so
    ; those frames take the IRETQ tail, which loads every register from the
    ; frame. A kernel frame (the scheduler fell back to the boot context)
    ; goes through the same tail.
    cmp qword [rsp + 120], VEC_SIGRET      ; frame->vector
    je isr64_restore
    test byte [rsp + 144], 3     ; frame->cs
    jz isr64_restore

    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                  ; vector + error code
    mov rcx, [rsp]               ; user RIP
    mov r11, [rsp + 16]          ; user RFLAGS
    mov rsp, [rsp + 24]          ; user RSP
    swapgs                       ; entry swapped in; hand GS back to ring 3
    o64 sysret                   ; 48 0F 07: SYSRETQ, returns in long mode

.no_stack:
    cli
.hang:
    hlt
    jmp .hang


; ------------------------------------------------------------- primitives
; void isr64_load_idt(u64 idtr_addr)   [Microsoft x64: address in RCX]
isr64_load_idt:
    lidt [rcx]
    ret

; void gdt64_load(u64 gdtr_addr)
; LGDT only reloads the descriptor-table register: the segment registers keep
; their cached descriptors, so nothing else has to happen here. In particular
; CS is *not* reloaded with a far return — the table gdt64.c builds keeps the
; boot code descriptor byte-for-byte at selector 0x08, so the cached one stays
; valid. (Reloading it anyway means a 64-bit far return, which faults on the
; qemu64 model the test harness boots; it buys nothing, so it is not here.
; The constraint this leaves is that index 1 must stay the kernel code
; descriptor, which gdt64.c documents.)
;
; GS and FS are deliberately absent from the reload list. In long mode a
; `mov gs, ax` reloads the *hidden* base from the descriptor, i.e. it would
; reset GS.base to 0 and drop the per-CPU block that percpu64.c installed
; with WRMSR. The selector that is already there (0x10, the boot data
; descriptor) stays valid and only the base matters, so leaving the register
; alone is what keeps gs:[off] = "this CPU" across a GDT load — including the
; one an AP performs after installing its own block.
gdt64_load:
    lgdt [rcx]
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    ret

; void tss64_load(u16 selector)   [selector in CX]
tss64_load:
    ltr cx
    ret

; void sti64(void) / void cli64(void)
sti64:
    sti
    ret

cli64:
    cli
    ret

; void apic_msr_enable64(void)
; IA32_APIC_BASE (MSR 0x1B), bit 11 is the global enable. The base stays at
; the reset default 0xFEE00000; only the enable bit is touched.
apic_msr_enable64:
    mov ecx, 01Bh
    rdmsr
    or eax, 800h
    wrmsr
    ret

; u32 cpu_atomic_exchange64(volatile u32 *address, u32 value)
; RCX holds the address and EDX the new word. xchg with a memory operand is
; implicitly locked; returns the old word in EAX.
cpu_atomic_exchange64:
    mov eax, edx
    lock xchg [rcx], eax
    ret

; u64 read_cr2_64(void)
read_cr2_64:
    mov rax, cr2
    ret

; u64 read_cr3_64(void) / void write_cr3_64(u64 cr3)
; Every process owns a PML4; switching CR3 is switching the address space.
; There are no PCIDs here, so a write also flushes the whole TLB.
read_cr3_64:
    mov rax, cr3
    ret

write_cr3_64:
    mov cr3, rcx
    ret

; void enable_sse64(void)
; Unlike the 32-bit build, the x86-64 ABI makes SSE2 part of the baseline:
; the compiler is allowed to emit XMM instructions, and with CR4.OSFXSR
; clear the first one would be a #UD. CR0.EM/TS are cleared and MP set so
; the FPU is not trapped either, and fxsave64/fxrstor64 below save the
; resulting state across a context switch.
enable_sse64:
    mov rax, cr0
    and rax, 0xFFFFFFFFFFFFFFF3      ; clear EM (bit 2) and TS (bit 3)
    or rax, 0x2                     ; MP: WAIT/FWAIT uses the FPU
    mov cr0, rax
    mov rax, cr4
    or rax, 0x600                   ; OSFXSR (9) | OSXMMEXCPT (10)
    mov cr4, rax
    ret

; void fxsave64(void *area) / void fxrstor64(void *area)
; The FXSAVE area is 512 bytes and must be 16-byte aligned; task64.c owns
; one per task.
fxsave64:
    fxsave [rcx]
    ret

fxrstor64:
    fxrstor [rcx]
    ret

; void cpu_pause64(void)
cpu_pause64:
    pause
    ret

; k64_percpu_t *k64_cpu(void)
; gs:[0] holds the block's own address (field `self`), so the accessor is one
; load. Before percpu64_init_bsp() this returns NULL, which is why every
; caller treats "no block yet" as "CPU 0".
k64_cpu:
    mov rax, [gs:0]
    ret

; u64 read_msr64(u32 msr)   [msr in ECX]
read_msr64:
    rdmsr
    shl rdx, 32
    or rax, rdx
    ret

; void write_msr64(u32 msr, u64 value)   [msr in ECX, value in RDX]
write_msr64:
    mov rax, rdx
    shr rdx, 32
    wrmsr
    ret

; u64 read_rflags64(void) / void write_rflags64(u64 flags)
; spin64_lock() saves the caller's interrupt state with these and restores it
; on unlock, so a lock taken inside a system call does not turn interrupts on.
read_rflags64:
    pushfq
    pop rax
    ret

write_rflags64:
    push rcx
    popfq
    ret

; u64 isr64_percpu_offsets(void)
; (rsp0 << 32) | user_rsp, the two k64_percpu_t offsets this file hardcodes.
; percpu64_offsets_ok() compares them against the compiler's view.
isr64_percpu_offsets:
    mov rax, ((CPU_RSP0 << 32) | CPU_USER_RSP)
    ret

; void outb64(u16 port, u8 value)   [port in CX, value in DL]
outb64:
    mov al, dl
    mov dx, cx
    out dx, al
    ret

; u8 inb64(u16 port)   [port in CX]
inb64:
    mov dx, cx
    in al, dx
    movzx eax, al
    ret

; u16 inw64(u16 port)  [port in CX]
inw64:
    mov dx, cx
    in ax, dx
    movzx eax, ax
    ret

; void outw64(u16 port, u16 value)  [port in CX, value in DX]
outw64:
    mov r8w, dx
    mov dx, cx
    mov ax, r8w
    out dx, ax
    ret

; void outl64(u16 port, u32 value)   [port in CX, value in DX]
outl64:
    mov eax, edx
    mov dx, cx
    out dx, eax
    ret

; void inw_string64(u16 port, void *destination, u32 count)
; One `rep insw`: the ATA data port is already in PIO state, so 256
; individual 16-bit reads only add latency.
inw_string64:
    mov r9, rdi
    mov rdi, rdx
    mov edx, ecx
    mov rcx, r8
    cld
    rep insw
    mov rdi, r9
    ret

; ------------------------------------------------------- exception probes
; Recovering from an exception needs the faulting instruction to be skipped.
; Rather than decoding it, each probe exports a label for the instruction and
; another for the instruction after it, so the C handler can set RIP to an
; address the assembler computed instead of a hardcoded length.

; void int3_probe64(void) — INT3 is a trap: RIP already points past it.
int3_probe64:
    int3
    ret

; u64 probe_load64(u64 address) — faults when the address is unmapped.
probe_load64:
probe_load64_fault:
    mov rax, [rcx]               ; 48 8B 01
probe_load64_resume:
    ret

; u64 probe_div64(u64 a, u64 b) — faults with #DE when b is zero.
; DIV divides RDX:RAX by its operand, so the divisor moves out of RDX first
; (R8 is caller-saved, so clobbering it is free here).
probe_div64:
    mov r8, rdx
    mov rax, rcx
    xor edx, edx                 ; high half of the dividend
probe_div64_fault:
    div r8                       ; 49 F7 F0
probe_div64_resume:
    ret
