// The first byte of each of the two gaps that cmake/huge-segments.ld grows
// to a multiple of 2 MiB. The second ends the code: its bytes trap.

__asm__(".pushsection .neura_code_gap,\"a\",@progbits\n"
        ".byte 0\n"
        ".popsection\n"
        ".pushsection .neura_constants_gap,\"ax\",@progbits\n"
        ".byte 0xcc\n"
        ".popsection\n");
