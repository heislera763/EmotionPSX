    .macro input_driver name, file
    .section .rodata.\name,"a",@progbits
    .balign 64
    .global \name, \name\()_end
\name:
    .incbin "\file"
\name\()_end:
    .endm
    input_driver sdk_sio2, freesio2.irx
    input_driver sdk_mtap, freemtap.irx
    input_driver sdk_pad, freepad.irx
