// The font the window draws its text in, as bytes of the executable, where the
// Windows build has it as a resource. MIKANTAP_UI_FONT_PATH is the font file.

	.section .rodata
	.balign 16
	.global g_mikanTapFont
	.type g_mikanTapFont, %object
g_mikanTapFont:
	.incbin MIKANTAP_UI_FONT_PATH
	.global g_mikanTapFontEnd
	.type g_mikanTapFontEnd, %object
g_mikanTapFontEnd:
	.byte 0
	.size g_mikanTapFont, g_mikanTapFontEnd - g_mikanTapFont
	.size g_mikanTapFontEnd, 1

	.section .note.GNU-stack, "", %progbits
