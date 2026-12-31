OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_start)

/* Linked for address 0. start.s adds the real address to everything in .rel.dyn */
SECTIONS
{
    . = 0;

    .header   : { KEEP(*(.header)) }
    .text     : { *(.text*) . = ALIGN(4); }
    .rodata   : { *(.rodata*) . = ALIGN(4); }
    .rel.dyn  : { __rel_start__ = .; *(.rel*) __rel_end__ = .; }
    .dynamic  : { *(.dynamic) }
    .dynsym   : { *(.dynsym) }
    .dynstr   : { *(.dynstr) }
    .hash     : { *(.hash) *(.gnu.hash) }
    .data     : { *(.got*) *(.data*) . = ALIGN(32); }
    __bss_start__ = .;
    .bss (NOLOAD) : { *(.bss*) *(COMMON) . = ALIGN(32); }
    __mem_end__ = .;

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) *(.interp) }
}
