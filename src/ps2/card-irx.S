    .section .rodata.ps1_card_driver,"a",@progbits
    .balign 64
    .global ps1_card_irx, ps1_card_irx_end
ps1_card_irx:
    .incbin "ps1-card.irx"
ps1_card_irx_end:
