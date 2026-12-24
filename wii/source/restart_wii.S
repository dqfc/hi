// How the program starts itself again without anybody at the Wii, even after a crash.
// libogc ends every program with a jump to 0x80001800 if a loader left its mark there.
// The Homebrew Channel does that, to be started again. While hi-wii runs, reload_stub
// is in that place instead. It jumps to reload_code in the second memory, which copies
// the program, also kept there, back to its place and starts it.
	.section .rodata
	.align 5
	.globl reload_stub, reload_stub_end, reload_code, reload_code_end
reload_stub:
	b 1f
	.ascii "STUBHAXX"
	.ascii "HIWI"
	.long 0                 // 0x10: Kept
	.long 0                 // 0x14: reload_code
1:	lis 3, 0x8000
	ori 3, 3, 0x1800
	lwz 4, 0x14(3)
	lwz 3, 0x10(3)
	mtctr 4
	bctr
	.align 5
reload_stub_end:

reload_code:                    // r3: Kept, whose second word is the address of the file
	lwz 31, 4(3)
	li 30, 0
1:	add 10, 31, 30          // for all 18 sections
	lwz 5, 0(10)            // where in the file
	lwz 4, 0x48(10)         // where in memory
	lwz 6, 0x90(10)         // how long
	add 5, 5, 31
	addi 6, 6, 3
	srwi. 6, 6, 2
	beq 3f
	mtctr 6
2:	lwz 7, 0(5)
	stw 7, 0(4)
	dcbst 0, 4
	sync
	icbi 0, 4
	addi 5, 5, 4
	addi 4, 4, 4
	bdnz 2b
3:	addi 30, 30, 4
	cmpwi 30, 72
	blt 1b
	sync
	isync
	lwz 4, 0xE0(31)
	mtctr 4
	bctr
	.align 5
reload_code_end:
	.section .note.GNU-stack,"",@progbits
