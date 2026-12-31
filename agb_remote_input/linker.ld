OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(agbInputHook)

/*
    The Arm11 can't access FCRAM anymore once the GBA is running. So everything that is needed then must be in AXIWRAM
    or VRAM. The kernel can only load us to FCRAM though (behind AgbBg) and agbInitHook copies everything from there.

    AgbBg has 0x54000 bytes of AXIWRAM mapped at 0x100000 and uses them up to 0x12D6A0. The last page is off limits
    because the kernel uses it to start the other CPU cores. All of it is in reach of a thumb bl from AgbBg's code.
*/
__load_start__ = 0x00440000;
__run_start__  = 0x0012E000;
__run_limit__  = 0x00153000;

SECTIONS
{
    . = __run_start__;

    .header : { KEEP(*(.header)) }
    .text   : { *(.text*) . = ALIGN(4); }
    .rodata : { *(.rodata*) . = ALIGN(4); }
    .data   : { *(.data*) . = ALIGN(4); }
    .bss (NOLOAD) : ALIGN(32) { *(.bss*) *(COMMON) . = ALIGN(32); }

    /* Random numbers and the Wi-Fi code. Needs up to everything that is left. See arm9/source/agb_remote_input.c */
    __data_block__ = .;
    ASSERT(__data_block__ + 0x10000 <= __run_limit__, "Error: Not enough space in AXIWRAM!")

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }
}
