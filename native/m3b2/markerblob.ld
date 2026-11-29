SECTIONS
{
    . = 0;
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
    }
    /DISCARD/ : { *(.data*) *(.bss*) *(.comment) *(.note*) *(.eh_frame*) *(.debug*) *(.llvm*) }
}
