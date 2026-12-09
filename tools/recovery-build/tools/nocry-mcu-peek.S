@ nocry-mcu's reader: sends the chip's memory from START to END on the serial port its boot
@ loader left running, then restarts the chip (so its loader answers again). 56 bytes: it
@ takes the place of the program's initial stack pointer, reset vector and twelve fault
@ vectors, which nocry-mcu rebuilds and writes back. Thumb-1 only (Cortex-M3/M4, M0+, M23).
@ It needs no stack, no clock or serial setup (the loader's stay), and no interrupts.
@
@ nocry-mcu fills in before the upload: USART (the port's base address), END, -LENGTH, and
@ the offsets of the status and data registers in the three instructions marked below.
@
@   clang --target=thumbv6m-none-eabi -c peek.S -o peek.o
@   ld.lld -Ttext=0x08003000 -e 0x08003000 -o peek.elf peek.o
@   llvm-objcopy -O binary peek.elf peek.bin
    .syntax unified
    .thumb
    .text
    .word 0x20000400          @ initial stack pointer (never used)
    .word start + 1           @ reset vector
start:
    ldr     r0, .Lusart
    ldr     r1, .Lend
    ldr     r4, .Lneglen      @ counts up to zero
    ldr     r3, [r0, #0]      @ STAT (patched), read once before the first byte: the loader leaves
                              @ TC set, and it is only cleared by a read of STAT followed by a
                              @ write of DATA. Without this the second byte follows the first at
                              @ once and replaces it (seen on a GD32F303: the first byte was lost)
loop:
    ldrb    r2, [r1, r4]
    str     r2, [r0, #4]      @ DATA (patched)
wait:
    ldr     r3, [r0, #0]      @ STAT (patched)
    lsls    r3, r3, #25       @ TC (bit 6): the byte has left the chip completely
    bpl     wait
    adds    r4, r4, #1
    bne     loop
    ldr     r0, .Laircr       @ everything is sent: restart the chip
    ldr     r1, .Lkey
    str     r1, [r0]
    @ No "b ." here: there is no room for it in 56 bytes. Until the reset takes hold (a few
    @ clock cycles) the chip runs into the words below, which are placed so that the first six
    @ half words are harmless instructions (adds, ands, lsls, lsls, movs, lsrs).
    .balign 4
.Lusart:  .word 0x40004400
.Lkey:    .word 0x05FA0004    @ VECTKEY | SYSRESETREQ
.Lend:    .word 0x08080000
.Lneglen: .word 0xFFF80000
.Laircr:  .word 0xE000ED0C    @ SCB AIRCR
