SECTIONS
{
    . = 0;
    .text : {
        KEEP(*(.text.sf))
        . = 0x400;
        KEEP(*(.text.thread))
        *(.text .text.*)
    }
    /DISCARD/ : { *(.data*) *(.bss*) *(.comment) *(.note*) *(.eh_frame*) *(.debug*) *(.llvm*) }
}
