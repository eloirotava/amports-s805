/* overlay DT embutido (dt/amvdecw-s805.dtso) */
	.section .rodata
	.balign 8
	.global vw_dtbo_start, vw_dtbo_end
vw_dtbo_start:
	.incbin "amvdecw-s805.dtbo"
vw_dtbo_end:
