/* crt0.S - minimal startup for AVR64DU32 built with -mmcu=avrxmega2 -nostartfiles.
 * 34 interrupt vectors (4 bytes each, JMP), per ioavr64du32.h _VECTORS_SIZE.
 * Hardware initializes SP to RAMEND on modern AVRs, but we set it anyway.
 * RAMEND for AVR64DU32 = 0x7FFF (8 KiB SRAM at 0x6000).
 */

#define RAMEND_LO 0xFF
#define RAMEND_HI 0x7F

    .macro  vec name
    .weak   \name
    .set    \name, __bad_interrupt
    jmp     \name
    .endm

    .section .vectors,"ax",@progbits
    .global __vectors
__vectors:
    jmp     __init          /*  0 RESET */
    vec __vector_1          /*  NMI */
    vec __vector_2
    vec __vector_3
    vec __vector_4
    vec __vector_5
    vec __vector_6
    vec __vector_7
    vec __vector_8
    vec __vector_9
    vec __vector_10
    vec __vector_11
    vec __vector_12
    vec __vector_13
    vec __vector_14
    vec __vector_15
    vec __vector_16
    vec __vector_17
    vec __vector_18
    vec __vector_19         /* USART0_RXC */
    vec __vector_20         /* USART0_DRE */
    vec __vector_21         /* USART0_TXC */
    vec __vector_22
    vec __vector_23
    vec __vector_24
    vec __vector_25
    vec __vector_26         /* USART1_RXC */
    vec __vector_27         /* USART1_DRE */
    vec __vector_28         /* USART1_TXC */
    vec __vector_29
    vec __vector_30
    vec __vector_31
    vec __vector_32
    vec __vector_33

    .section .init0,"ax",@progbits
    .global __bad_interrupt
__bad_interrupt:
    jmp     __vectors

    .global __init
__init:
    clr     r1
    out     0x3F, r1            /* SREG = 0 */
    ldi     r28, RAMEND_LO
    ldi     r29, RAMEND_HI
    out     0x3D, r28           /* SPL */
    out     0x3E, r29           /* SPH */
    call    __do_copy_data      /* from libgcc */
    call    __do_clear_bss
    call    main
1:  rjmp    1b
