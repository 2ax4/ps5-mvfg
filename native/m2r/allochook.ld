/* Flat blob: entry at 0, then the rest of the code. No data (the game's code pages are execute-only). */
SECTIONS
{
    . = 0;
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
    }
    /DISCARD/ : { *(.data*) *(.bss*) *(.comment) *(.note*) *(.eh_frame*) *(.debug*) *(.llvm*) }
}
