OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(run)

/* __run_start__ comes from CMakeLists.txt. */
SECTIONS
{
    . = __run_start__;

    /* .info must follow directly. The others are for starting without nds-bootstrap. */
    .header : { KEEP(*(.header)) KEEP(*(.info)) *(.boot) . = ALIGN(4); }
    .text   : { *(.text*) *(.glue_7*) *(.v4_bx) . = ALIGN(4); }
    .rodata : { *(.rodata*) . = ALIGN(4); }
    .data   : { *(.data*) . = ALIGN(4); }
    __data_end__ = .;
    .bss (NOLOAD) : ALIGN(8) { *(.bss*) *(COMMON) . = ALIGN(8); }
    __run_end__ = .;

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }
}
