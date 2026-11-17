/* extra linker script (added with -Wl,-T): the hot translated functions go into a section of their own at the END of internal instruction RAM, so the IDF's interrupt vector code (reached by 128 KB jumps) stays near the vectors */
SECTIONS
{
  .iram_hot : ALIGN(4)
  {
    *(.iram_hot .iram_hot.*)
  } > iram0_0_seg
}
INSERT BEFORE .iram0.text_end;
