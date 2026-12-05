    .section .rodata
    .align 4
    .global replay_fixture
    .global replay_fixture_end
replay_fixture:
    .incbin "street.bin"
replay_fixture_end:
