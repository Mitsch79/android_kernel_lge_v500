/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/linkage.h>
#include <asm/assembler.h>
#include <asm/opcodes-sec.h>

	.text
	.arm
ENTRY(v500_cpu0_flush_and_smc)
	@ APQ8064 Krait's unified L2 is in the architected CLIDR hierarchy.
	@ Reserve the legacy context slot and all saved registers before flushing.
	push	{r0-r2, r4-r7, lr}
	cmp	r1, #0
	bne	1f			@ HSFS cleans all levels
	@ LG idle-v7.S tests L1 D-cache write-back support on GDHS.
	mrc	p15, 2, r4, c0, c0, 0	@ save CSSELR
	mov	r3, #0
	mcr	p15, 2, r3, c0, c0, 0
	isb
	mrc	p15, 1, r3, c0, c0, 0	@ CCSIDR, level 1 data
	mcr	p15, 2, r4, c0, c0, 0
	isb
	tst	r3, #(1 << 30)
	beq	2f
1:	bl	v7_flush_kern_cache_all
2:
	ldr	r0, [sp]		@ SCM legacy atomic ID from the SCM driver
	add	r1, sp, #8		@ writable context_id
	ldr	r2, [sp, #4]		@ LG SCM L2 flag
	mov	r3, #0
	mov	r4, #0
	mov	r5, #0
	mov	r6, #0
	mov	r7, #0
	dsb	sy
	__SMC(0)
	@ Fall-through means the powerdown was aborted.
	add	sp, sp, #12
	pop	{r4-r7, pc}
ENDPROC(v500_cpu0_flush_and_smc)
