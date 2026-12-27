/* Embed the unmodified TI-92+ file directly in the ESP32 application image.
 * GNU assembler resolves assets/netlink.9xz relative to the PlatformIO project root.
 */
.section .rodata.netlink_app,"a",@progbits
.balign 4
.global netlink_bin_start
.global netlink_bin_end
netlink_bin_start:
.incbin "assets/netlink.9xz"
netlink_bin_end:
