/* SPDX-License-Identifier: ISC
 * Enters the SW2Transfer plugin core (an NRO) with the homebrew loader ABI,
 * and comes back here when it returns or exits.
 *
 * Adapted from ounce-hbloader's switch2/entry.S (ISC), itself adapted from
 * nx-hbloader/source/trampoline.s at 82b95122c5ae8dc059bf23893ba7623c72c86773.
 * Copyright 2017-2018 nx-hbloader Authors. Permission to use, copy, modify,
 * and/or distribute this software for any purpose with or without fee is
 * hereby granted, provided that the above copyright notice and this
 * permission notice appear in all copies. THE SOFTWARE IS PROVIDED "AS IS"
 * AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE.
 *
 * u32 sw2EnterCore(const ConfigEntry* entries, u64 return_handle, u64 entry, void* stack_top);
 * x0/x1 are the ABI arguments (entries, -1). The core's runtime saves x30 as
 * its loader return address; its exit jumps back to it with its own stack,
 * so the wrapper's stack pointer and registers are restored here.
 */
.section .text.sw2EnterCore, "ax", %progbits
.align 2
.global sw2EnterCore
.type sw2EnterCore, %function
sw2EnterCore:
    stp x29, x30, [sp, #-16]!
    stp x18, x19, [sp, #-16]!
    stp x20, x21, [sp, #-16]!
    stp x22, x23, [sp, #-16]!
    stp x24, x25, [sp, #-16]!
    stp x26, x27, [sp, #-16]!
    stp x28, x17, [sp, #-16]!
    stp d8, d9, [sp, #-16]!
    stp d10, d11, [sp, #-16]!
    stp d12, d13, [sp, #-16]!
    stp d14, d15, [sp, #-16]!

    adrp x9, .Lsaved_wrapper_sp
    add x9, x9, :lo12:.Lsaved_wrapper_sp
    mov x10, sp
    str x10, [x9]

    adrp x9, .Lactive_core_entry
    str x2, [x9, :lo12:.Lactive_core_entry]

    mov sp, x3
    blr x2

    adrp x9, .Lactive_core_entry
    str xzr, [x9, :lo12:.Lactive_core_entry]

    adrp x9, .Lsaved_wrapper_sp
    ldr x10, [x9, :lo12:.Lsaved_wrapper_sp]
    mov sp, x10

    ldp d14, d15, [sp], #16
    ldp d12, d13, [sp], #16
    ldp d10, d11, [sp], #16
    ldp d8, d9, [sp], #16
    ldp x28, x17, [sp], #16
    ldp x26, x27, [sp], #16
    ldp x24, x25, [sp], #16
    ldp x22, x23, [sp], #16
    ldp x20, x21, [sp], #16
    ldp x18, x19, [sp], #16
    ldp x29, x30, [sp], #16
    ret
.size sw2EnterCore, . - sw2EnterCore

/* A user-mode exception while the core runs goes to the core's entry, whose
 * runtime handles it (as hbloader does); otherwise back to the kernel. */
.section .text.__libnx_exception_entry, "ax", %progbits
.align 2
.global __libnx_exception_entry
.type __libnx_exception_entry, %function
__libnx_exception_entry:
    adrp x7, .Lactive_core_entry
    ldr x7, [x7, :lo12:.Lactive_core_entry]
    cbz x7, 1f
    br x7
1:
    mov w0, #0xf801 /* KERNELRESULT(UnhandledUserInterrupt) */
    svc 0x28        /* svcReturnFromException */
.size __libnx_exception_entry, . - __libnx_exception_entry

.section .bss.sw2EnterCore, "aw", %nobits
.align 3
.Lsaved_wrapper_sp:
    .skip 8
.Lactive_core_entry:
    .skip 8
