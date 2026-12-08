.section .rodata.user,"a"
.global smoke_image_start, smoke_image_end
smoke_image_start:
    .incbin "build/user/smoke.elf"
smoke_image_end:

.global programs_image_start, programs_image_end
programs_image_start:
    .incbin "build/user/programs.img"
programs_image_end:

.section .note.GNU-stack,"",@progbits
