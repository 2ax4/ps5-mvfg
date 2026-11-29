/* testpie.ld - minimal PIE layout for the loader test. Two PT_LOAD segments: RX text, RW data.
 * Base vaddr 0x10000 so segments don't overlap vaddr 0 (the ELF header is not mapped by our loader). */
ENTRY(test_entry)
SECTIONS
{
    . = 0x10000;
    .text : { *(.text .text.*) } :text
    .rodata : { *(.rodata .rodata.*) } :data
    .data.rel.ro : { *(.data.rel.ro .data.rel.ro.*) } :data
    .data : { *(.data .data.*) } :data
    .bss : { *(.bss .bss.*) *(COMMON) } :data
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.debug*) }
}
PHDRS
{
    text PT_LOAD FLAGS(5);  /* R-X */
    data PT_LOAD FLAGS(6);  /* RW- */
}
