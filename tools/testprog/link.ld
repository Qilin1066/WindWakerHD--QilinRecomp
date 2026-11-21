/* The layout of a Wii U program, as its RPX gives it: code at 0x02000000 with
 * the function imports after it (so a call reaches its import directly), data
 * at 0x10000000 with the data imports after it. */
ENTRY(_start)
SECTIONS
{
    . = 0x02000000;
    .text : { *(.text .text.*) }
    .fimport_coreinit ALIGN(32) : { KEEP(*(.fimport_coreinit)) }
    .fimport_vpad ALIGN(32) : { KEEP(*(.fimport_vpad)) }
    .fimport_nn_save ALIGN(32) : { KEEP(*(.fimport_nn_save)) }
    .fimport_proc_ui ALIGN(32) : { KEEP(*(.fimport_proc_ui)) }
    .fimport_snd_core ALIGN(32) : { KEEP(*(.fimport_snd_core)) }
    .fimport_gx2 ALIGN(32) : { KEEP(*(.fimport_gx2)) }
    . = 0x10000000;
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.* .sdata .sdata.* .sdata2 .sdata2.*) }
    .dimport_coreinit ALIGN(32) : { KEEP(*(.dimport_coreinit)) }
    .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) }
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.gnu.attributes) }
}
