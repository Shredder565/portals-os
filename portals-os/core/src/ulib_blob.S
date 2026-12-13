/* ulib_blob.S - portals.dll (the user-mode library, built first by build.sh)
 * embedded in the kernel; process.c maps it into every process. */
    .section .rdata, "dr"
    .balign 16
    .globl ulib_image, ulib_image_end
ulib_image:
    .incbin ULIB_PATH
ulib_image_end:
