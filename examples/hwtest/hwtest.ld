MEMORY
{
  dram0_0_seg : org = 0x3FFE8000, len = 0x14000
  iram1_0_seg : org = 0x40100000, len = 0x8000
  irom0_0_seg : org = 0x40210000, len = 0xF0000
}
PHDRS { iram_phdr PT_LOAD; dram_phdr PT_LOAD; irom_phdr PT_LOAD; }
ENTRY(entry)
SECTIONS
{
  .text : ALIGN(4) {
    KEEP(*(.entry))
    *(.iram.text .text .text.* .literal .literal.*)
    . = ALIGN(4);
  } >iram1_0_seg :iram_phdr
  .irom0.text : ALIGN(4) { *(.literal.irom0.text .irom0.literal) *(.irom0.text) . = ALIGN(4); } >irom0_0_seg :irom_phdr
  .data : ALIGN(4) { *(.data .data.* .rodata .rodata.* .sdata .sdata.*) . = ALIGN(4); } >dram0_0_seg :dram_phdr
  .bss (NOLOAD) : ALIGN(4) { *(.bss .bss.* COMMON) } >dram0_0_seg :dram_phdr
}
