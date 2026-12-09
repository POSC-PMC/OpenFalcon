/* SPDX-License-Identifier: MIT */
    .section .rodata
    .balign 8
    .global of_pinyin_dict_aligned_start
    .hidden of_pinyin_dict_aligned_start
of_pinyin_dict_aligned_start:
    .incbin "dict_pinyin_aligned.bin"
    .global of_pinyin_dict_aligned_end
    .hidden of_pinyin_dict_aligned_end
of_pinyin_dict_aligned_end:
    .section .note.GNU-stack,"",%progbits
