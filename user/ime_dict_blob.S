    .section .rodata
    .global ime_dict_blob
    .global ime_dict_blob_end
    .align 16
ime_dict_blob:
    .incbin "user/ime_dict.bin"
ime_dict_blob_end:
