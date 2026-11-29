/* Flat blob: entry at 0, then the rest of the code. No data (the game's code pages are execute-only).
 * hook2 (the second direct-memory allocator's forward hook) is placed at a fixed 0x1000 so m2inj can
 * compute its runtime address as cave + 0x1000. */
SECTIONS
{
    . = 0;
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        . = 0xC00;
        KEEP(*(.hook2text))
    }
    /DISCARD/ : { *(.data*) *(.bss*) *(.comment) *(.note*) *(.eh_frame*) *(.debug*) *(.llvm*) }
}
