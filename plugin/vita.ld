/* Minimal layout for building with plain arm-none-eabi + vita-elf-create */
ENTRY(module_start)
PHDRS {
  text PT_LOAD FLAGS(5);
  data PT_LOAD FLAGS(6);
}
SECTIONS {
  . = 0x81000000;
  .text : { *(.text .text.*) } :text
  .vitalink.fstubs.taihen       : { KEEP(*(.vitalink.fstubs.taihen)) } :text
  .vitalink.fstubs.SceLibKernel : { KEEP(*(.vitalink.fstubs.SceLibKernel)) } :text
  .vitalink.fstubs.SceIofilemgr : { KEEP(*(.vitalink.fstubs.SceIofilemgr)) } :text
  .rodata : { *(.rodata .rodata.*) } :text
  .ARM.extab : { *(.ARM.extab*) } :text
  .ARM.exidx : { *(.ARM.exidx*) } :text
  . = ALIGN(0x1000) + 0x10000; /* room for the SCE module info vita-elf-create appends to segment 0 */
  .data : { *(.data .data.*) } :data
  .bss : { *(.bss .bss.* COMMON) } :data
  /DISCARD/ : { *(.comment) *(.note*) }
}
