.section .rodata
.balign 4
.global zos_ui_atlas
.hidden zos_ui_atlas
.type zos_ui_atlas, @object
zos_ui_atlas:
.incbin "ascii.a4"
.size zos_ui_atlas, .-zos_ui_atlas
.section .note.GNU-stack,"",@progbits
