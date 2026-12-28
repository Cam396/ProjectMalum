/* SPDX-License-Identifier: MIT
 *
 * The first code of the boot image: the header of a Linux arm64 Image, for U-Boot's booti, and the way to rk3588_loader.c. Runs
 * at EL2 with the MMU and caches off, wherever booti puts it (a multiple of 2 MiB).
 *
 * U-Boot's `go` also works. booti removes U-Boot's active devices, which turns the USB controllers and PHYs
 * off; go leaves them on for the kernel's driver, but also leaves the MMU and caches on. */
    .section .text.head, "ax"
    .global _start
_start:
    b       entry                   /* code0 */
    .long   0                       /* code1 */
    .quad   0                       /* text_offset */
    .quad   0                       /* image_size: written by rk3588_pack.py (payloads included) */
    .quad   0x8                     /* flags: little-endian, page size unspecified, any 2 MiB-aligned base */
    .quad   0, 0, 0                 /* res2..res4 */
    .ascii  "ARM\x64"               /* magic */
    .long   0                       /* res5 */

    .text
/* Clean and invalidate every data cache level by set/way. Uses registers only: x0, x4-x15. One CPU runs. */
flush_dcache_all:
    dsb     sy
    mrs     x4, clidr_el1
    ubfx    x5, x4, #24, #3         /* level of coherency */
    mov     x6, #0                  /* level * 2, as in CSSELR_EL1 */
1:  cmp     x5, x6, lsr #1
    b.ls    5f
    add     x7, x6, x6, lsr #1
    lsr     x7, x4, x7
    and     x7, x7, #7              /* type of this level: 2 or more has a data cache */
    cmp     x7, #2
    b.lt    4f
    msr     csselr_el1, x6
    isb
    mrs     x7, ccsidr_el1
    mrs     x8, id_aa64mmfr2_el1
    ubfx    x8, x8, #20, #4         /* CCIDX: the 64-bit CCSIDR format */
    and     x9, x7, #7
    add     x9, x9, #4              /* log2(line size) */
    ubfx    x10, x7, #3, #10        /* ways - 1 */
    ubfx    x11, x7, #13, #15       /* sets - 1 */
    cbz     x8, 2f
    ubfx    x10, x7, #3, #21
    ubfx    x11, x7, #32, #24
2:  clz     w12, w10                /* shift of the way field */
3:  mov     x13, x10
6:  lsl     x14, x13, x12
    lsl     x15, x11, x9
    orr     x14, x14, x15
    orr     x14, x14, x6
    dc      cisw, x14
    subs    x13, x13, #1
    b.ge    6b
    subs    x11, x11, #1
    b.ge    3b
4:  add     x6, x6, #2
    b       1b
5:  msr     csselr_el1, xzr
    dsb     sy
    isb
    ret

entry:
    msr     daifset, #0xf
    mrs     x1, sctlr_el2
    mov     x2, #0x1005             /* M, C, I */
    tst     x1, x2
    b.eq    1f
    bl      flush_dcache_all        /* this code, before the CPU fetches it from RAM */
    bic     x1, x1, x2
    msr     sctlr_el2, x1
    isb
    bl      flush_dcache_all
    ic      iallu
    tlbi    alle2
    dsb     sy
    isb
1:
    adr     x1, stack_end
    mov     sp, x1
    adr     x0, _start
    bl      loader_main             /* does not return */
1:  wfe
    b       1b

    .bss
    .balign 16
    .space  0x2000
stack_end:
