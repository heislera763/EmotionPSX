    .section .rodata.pcm_modules,"a",@progbits
    .balign 64
    .global pcm_libsd, pcm_libsd_end, pcm_irx, pcm_irx_end
pcm_libsd:
    .incbin "libsd.irx"
pcm_libsd_end:
    .balign 64
pcm_irx:
    .incbin "emotion-pcm.irx"
pcm_irx_end:
