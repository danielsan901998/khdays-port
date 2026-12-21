/* The switch between execution contexts on x86-64 Linux (context_linux.c): the registers the
 * SysV ABI keeps across a call -- rbx, rbp, r12-r15 -- and the ones this port also keeps for the
 * game's sake, xmm6-xmm15, MXCSR's control bits and the x87 control word -- on the context's own
 * stack, the stack pointer kept in the context. (Windows additionally switches the thread's stack
 * bounds with it; Linux has no portable equivalent of those -- see context_linux.c.) */

    .intel_syntax noprefix
    .text

/* void khdays_context_jump(void **save_sp, void *load_sp)  -- rdi, rsi */
    .globl khdays_context_jump
    .type khdays_context_jump, @function
khdays_context_jump:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15
    sub rsp, 168                  /* xmm6-xmm15, then MXCSR and the x87 control word */
    movups [rsp + 0], xmm6
    movups [rsp + 16], xmm7
    movups [rsp + 32], xmm8
    movups [rsp + 48], xmm9
    movups [rsp + 64], xmm10
    movups [rsp + 80], xmm11
    movups [rsp + 96], xmm12
    movups [rsp + 112], xmm13
    movups [rsp + 128], xmm14
    movups [rsp + 144], xmm15
    stmxcsr dword ptr [rsp + 160]
    fnstcw word ptr [rsp + 164]
    mov [rdi], rsp                /* where this context stopped */
    mov rsp, rsi                  /* the other context's stack pointer */
    movups xmm6, [rsp + 0]
    movups xmm7, [rsp + 16]
    movups xmm8, [rsp + 32]
    movups xmm9, [rsp + 48]
    movups xmm10, [rsp + 64]
    movups xmm11, [rsp + 80]
    movups xmm12, [rsp + 96]
    movups xmm13, [rsp + 112]
    movups xmm14, [rsp + 128]
    movups xmm15, [rsp + 144]
    ldmxcsr dword ptr [rsp + 160]
    fldcw word ptr [rsp + 164]
    add rsp, 168
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret
    .size khdays_context_jump, . - khdays_context_jump

/* A new context's first return lands here, its KhdaysContext in rbx (context_linux.c's frame);
 * the stack at the alignment a call's own return leaves it at. */
    .globl khdays_context_trampoline
    .type khdays_context_trampoline, @function
khdays_context_trampoline:
    mov rdi, rbx                  /* the context: SysV's first argument */
    sub rsp, 8                    /* aligned for the call below */
    call khdays_context_started
    ud2                           /* khdays_context_started does not return */
    .size khdays_context_trampoline, . - khdays_context_trampoline

/* Marked as not needing an executable stack. */
    .section .note.GNU-stack,"",@progbits