    .section .rodata.net_blocklist,"a",%progbits
    .balign 8
    .global net_blocklist
net_blocklist:
    .incbin "3ds/net-blocklist.bin"
    .global net_blocklist_count
net_blocklist_count:
    .long (net_blocklist_count - net_blocklist) / 8

#ifndef __3DS__
    .section .note.GNU-stack,"",%progbits
#endif
