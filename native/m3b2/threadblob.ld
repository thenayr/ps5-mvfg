SECTIONS
{
    . = 0;
    .text : {
        KEEP(*(.text.sf))
        . = 0x420; /* m2r/reg_shared.h TB_THREAD_OFF: VI-Patch's code sits between the two parts (build-blobs.sh checks) */
        KEEP(*(.text.thread))
        *(.text .text.*)
    }
    /DISCARD/ : { *(.data*) *(.bss*) *(.comment) *(.note*) *(.eh_frame*) *(.debug*) *(.llvm*) }
}
