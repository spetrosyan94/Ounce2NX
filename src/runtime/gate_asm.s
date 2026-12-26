// SVC gate trampolines. See include/o2n/gate.h for the register contract.

    .section .text.o2n_gate, "ax", %progbits

// Entered from a rewritten SVC site's stub with:
//   x0..x7 = SVC arguments, w16 = SVC number, x17 = this address,
//   x30 = return address into the stub, sp 16-byte aligned.
    .global o2n_svc_trampoline
    .type o2n_svc_trampoline, %function
    .balign 16
o2n_svc_trampoline:
    sub  sp, sp, #0xF0
    stp  x0, x1, [sp, #0x00]
    stp  x2, x3, [sp, #0x10]
    stp  x4, x5, [sp, #0x20]
    stp  x6, x7, [sp, #0x30]
    stp  x8, x9, [sp, #0x40]
    stp  x10, x11, [sp, #0x50]
    stp  x12, x13, [sp, #0x60]
    stp  x14, x15, [sp, #0x70]
    stp  x16, x18, [sp, #0x80]
    mrs  x9, nzcv
    stp  x30, x9, [sp, #0x90]
    stp  x19, x20, [sp, #0xA0]  // O2nGateFrame.cs: read only, never restored
    stp  x21, x22, [sp, #0xB0]
    stp  x23, x24, [sp, #0xC0]
    stp  x25, x26, [sp, #0xD0]
    stp  x27, x28, [sp, #0xE0]
    mov  x0, sp
    mov  x1, x29            // the game's frame pointer, for backtraces
    bl   o2n_gate_dispatch
    // The return address of every gate call (the stall report's freeze
    // profile sorts samples with it in their frame chain as gate code).
    .global o2n_svc_trampoline_ret
o2n_svc_trampoline_ret:
    ldp  x30, x9, [sp, #0x90]
    msr  nzcv, x9
    ldp  x16, x18, [sp, #0x80]
    ldp  x14, x15, [sp, #0x70]
    ldp  x12, x13, [sp, #0x60]
    ldp  x10, x11, [sp, #0x50]
    ldp  x8, x9, [sp, #0x40]
    ldp  x6, x7, [sp, #0x30]
    ldp  x4, x5, [sp, #0x20]
    ldp  x2, x3, [sp, #0x10]
    ldp  x0, x1, [sp, #0x00]
    add  sp, sp, #0xF0
    ret
    .size o2n_svc_trampoline, . - o2n_svc_trampoline

// void o2n_svc_invoke(uint64_t regs[8], uint32_t num)  -- num < 0x80
    .global o2n_svc_invoke
    .type o2n_svc_invoke, %function
    .balign 16
o2n_svc_invoke:
    stp  x19, x30, [sp, #-16]!
    mov  x19, x0
    adr  x16, .Lsvc_table
    and  w1, w1, #0x7F
    add  x16, x16, w1, uxtw #3
    ldp  x0, x1, [x19, #0x00]
    ldp  x2, x3, [x19, #0x10]
    ldp  x4, x5, [x19, #0x20]
    ldp  x6, x7, [x19, #0x30]
    br   x16
.Lsvc_done:
    stp  x0, x1, [x19, #0x00]
    stp  x2, x3, [x19, #0x10]
    stp  x4, x5, [x19, #0x20]
    stp  x6, x7, [x19, #0x30]
    ldp  x19, x30, [sp], #16
    ret

    .balign 8
    // 0x80 entries of 8 bytes (svc, b): a thread in the kernel for SVC n
    // has its pc at entry n (the stall report reads n from it).
    .global o2n_svc_table
.Lsvc_table:
o2n_svc_table:
    .set o2n_svc_n, 0
    .rept 0x80
    svc  #o2n_svc_n
    b    .Lsvc_done
    .set o2n_svc_n, o2n_svc_n + 1
    .endr
    .size o2n_svc_invoke, . - o2n_svc_invoke

// Game main thread entry. x0 = O2nGameBoot *; sp = the game's stack.
// Enters the first module the way the kernel enters a process:
// x0 = 0, x1 = main thread handle.
    .global o2n_game_entry
    .type o2n_game_entry, %function
    .balign 16
o2n_game_entry:
    ldr  x16, [x0, #0]
    ldr  x1, [x0, #8]
    mov  x0, #0
    mov  x29, #0
    adr  x30, .Lgame_returned
    br   x16
.Lgame_returned:
    bl   o2n_gate_on_return
    b    .
    .size o2n_game_entry, . - o2n_game_entry
