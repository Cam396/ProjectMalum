/* SPDX-License-Identifier: MIT
 * Linker script for malum_el2_rk3588 (Radxa ROCK 5B / RK3588).
 * Separates RX (.text/.rodata) and RW (.data/.bss) PT_LOAD segments (zero RWX LOAD segments).
 */
ENTRY(_start)

PHDRS
{
  text PT_LOAD FLAGS(5); /* PF_R | PF_X */
  data PT_LOAD FLAGS(6); /* PF_R | PF_W */
}

SECTIONS
{
  . = 0x40080000;

  .text : {
    *(.text.boot)
    *(.text*)
  } :text

  .rodata : ALIGN(16) {
    *(.rodata*)
  } :text

  . = ALIGN(64);
  .data : {
    *(.data*)
  } :data

  .bss (NOLOAD) : ALIGN(16) {
    __bss_start = .;
    *(.bss*)
    *(COMMON)
    . = ALIGN(16);
    __bss_end = .;
  } :data

  /DISCARD/ : {
    *(.comment*)
    *(.eh_frame*)
    *(.note*)
    *(.ARM.attributes*)
  }
}
