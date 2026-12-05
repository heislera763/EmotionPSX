    .section .rodata
    .align 4
    .global openbios_blob
    .global openbios_end
openbios_blob:
    .incbin "openbios.bin"
openbios_end:
