/* Added to the linker's own script for libneura-core on x86-64 Linux: the
   code and the constants start at multiples of 2 MiB from the library's
   start, so that where the kernel loads the library at such a multiple,
   huge pages can hold all of the code and of .rodata
   (src/server/huge_segments.hpp).

   Two sections of padding (src/platform/segment_gaps.cpp) fill the space in
   front of them in the file too. Without it the code's offset in the file
   and its address would differ within 2 MiB, and the kernel could not map
   the file's own large pages. Unlike -z max-page-size=0x200000, padding
   does not raise the alignment that the program headers ask for: the loader
   still asks for a 4 KiB boundary, and the library's address stays as
   random as before. */
SECTIONS
{
  .neura_code_gap : { KEEP(*(.neura_code_gap)) . = ALIGN(0x200000); }
}
INSERT BEFORE .init;
SECTIONS
{
  .neura_constants_gap : { KEEP(*(.neura_constants_gap)) . = ALIGN(0x200000); } =0xcccccccc
}
INSERT AFTER .fini;
