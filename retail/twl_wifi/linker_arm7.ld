OUTPUT_FORMAT("elf32-littlearm", "elf32-bigarm", "elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(run)

/* __run_start__ comes from the Makefile. */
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
    /* __run_limit__ comes from the Makefile: on the 3DS nds-bootstrap's cache starts there
       (dev_CACHE_ADRESS_START_TWLSDK_SMALL). Beyond it, the variables overwrite it and the core doesn't start. */
    ASSERT(__run_end__ <= __run_limit__, "The core is too big for the space nds-bootstrap leaves it")

    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }
}
