/* extra linker script (tools/build.py adds it with -Wl,-T when it is here).
   1. The ARM interpreter (src/core/pix_cpu.c, which builds tools/pix/pc_core/arm_core.c) and the picture renderer (pix_ppu.c) run
      from internal instruction RAM instead of through the 16 KB flash cache, with the machine's functions they call per page or per
      sprite row (page look-up, the picture-skip notes, mem_mapped). Matched by object file and function because the core is built
      unchanged (no section attributes in it). The section goes right after the IDF's own IRAM code: matched there, before
      .flash.text claims every other .text, and the IDF's interrupt code keeps its distance from the vectors.
   2. The interpreter's and the renderer's read-only data (jump tables, the colour tables, the zero and BKPT pages) and initialised
      data go into internal data RAM, not flash-mapped rodata, which is read through the same 32 KB data cache as PSRAM. The
      renderer's sections are named one by one: a new table in pix_ppu.c falls back to flash until it is added here (the build still
      works; the profiler's "flash code" share and the map would show it).
   Symbols for the profiler (src/app/profiler.cpp): the section's bounds, and ppu_picture's (the renderer's one hot function). */
SECTIONS
{
  .iram_pix : ALIGN(4)
  {
    _iram_pix_start = ABSOLUTE(.);
    /* all of the interpreter except the section .text.pixcold with its literals (core_board.h ARM_COLD: natives that run
       around a photo only), which stays in flash: the patterns below are ".text.*" less the names that begin "pixc" */
    *pix_cpu.c.o(.literal .literal.[!p]* .literal.p .literal.p[!i]* .literal.pi .literal.pi[!x]* .literal.pix .literal.pix[!c]* .text .text.[!p]* .text.p .text.p[!i]* .text.pi .text.pi[!x]* .text.pix .text.pix[!c]*)
    *pix_machine.c.o(.literal.armmem_* .text.armmem_* .literal.flash_pg .text.flash_pg .literal.ram_slot .text.ram_slot
                     .literal.note_ix .text.note_ix .literal.noted .text.noted .literal.pic_note .text.pic_note
                     .literal.pic_changed .text.pic_changed .literal.mem_mapped .text.mem_mapped .literal.area_of .text.area_of)
    _pix_ppu_picture_start = ABSOLUTE(.);
    *pix_ppu.c.o(.literal.ppu_picture .text.ppu_picture)
    _pix_ppu_picture_end = ABSOLUTE(.);
    *pix_ppu.c.o(.literal .literal.* .text .text.*)
    _iram_pix_end = ABSOLUTE(.);
  } > iram0_0_seg
}
INSERT AFTER .iram0.text;

SECTIONS
{
  .dram_pix : ALIGN(4)
  {
    *pix_cpu.c.o(.rodata .rodata.* .data .data.*)
    *pix_ppu.c.o(.rodata .rodata.G56 .rodata.W5 .rodata.W6 .rodata.BOX_SHIFT .data .data.*)
    /* not .rodata.zeros (4 KB, read only for sprite rows in RAM that was never written): internal RAM is short, it stays in flash */
  } > dram0_0_seg
}
INSERT AFTER .dram0.data;
