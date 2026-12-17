/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/linkage.h>
#include <asm/assembler.h>
#include <soc/qcom/v500-secondary.h>

	.text
	.arm
ENTRY(v500_secondary_warm_entry)
	ARM_BE8(setend be)
	cpsid	if
	mrc	p15, 0, r0, c0, c0, 5		@ MPIDR
	and	r0, r0, #0xff
	cmp	r0, #V500_KRAIT_CORES
	bhs	cpu_resume_arm
	adr	r1, 2f
	ldr	r2, [r1]
	add	r1, r1, r2
	add	r1, r1, r0, lsl #2
	ldr	r2, [r1]
	cmp	r2, #V500_WARM_IDLE
	beq	cpu_resume_arm

	/* Wait for __cpu_up() to publish secondary_data and release us. */
1:	cmp	r2, #V500_WARM_RELEASE
	beq	secondary_startup_arm
	wfe
	ldr	r2, [r1]
	b	1b
	.align	2
2:	.long	v500_secondary_warm_state - .
ENDPROC(v500_secondary_warm_entry)
