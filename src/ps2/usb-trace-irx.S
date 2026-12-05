    .section .rodata.usb_trace,"a",@progbits
    .balign 64
    .global bench_usbd, bench_usbd_end, bench_trace, bench_trace_end
bench_usbd:
    .incbin "usbd.irx"
bench_usbd_end:
    .balign 64
bench_trace:
    .incbin "usb-trace.irx"
bench_trace_end:
