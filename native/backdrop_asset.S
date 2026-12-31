.section .rodata
.balign 4
.global zos_backdrop_start, zos_backdrop_end
zos_backdrop_start:
.incbin "evergreen.bmp"
zos_backdrop_end:
.section .note.GNU-stack,"",@progbits
