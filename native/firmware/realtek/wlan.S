.section .rodata
.balign 4
.global zos_rtl_wlan_fw, zos_rtl_wlan_fw_end
zos_rtl_wlan_fw:
.incbin "rtw8821c_fw.bin"
zos_rtl_wlan_fw_end:
.section .note.GNU-stack,"",@progbits
