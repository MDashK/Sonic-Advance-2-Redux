/* Added to the linker's own script: the game's constant data goes into the writable part of the program, between two
   marks. In the version without ROM data (norom.sh) it is filled in from the player's ROM when the game starts
   (vita_rom.c). */
SECTIONS
{
  .romdata : ALIGN(32)
  {
    __romdata_start = .;
    :*(.rodata .rodata.*)
    . = ALIGN(32);
    __romdata_end = .;
  }
}
INSERT AFTER .data;
