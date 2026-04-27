/*
 * ops.S — RISC-V (RV64IM) fast-path Python arithmetic operations.
 *
 * RISC-V does not have a flag register.  Overflow detection for signed
 * 64-bit addition uses the identity:
 *
 *   overflow iff  (a > 0 && b > 0 && sum < 0)
 *              || (a < 0 && b < 0 && sum >= 0)
 *
 * Which simplifies to: the signs of a and b match, but the sign of
 * sum differs.  Implemented with SLT and XOR.
 *
 * For multiplication, MULH (signed high half) detects overflow by
 * checking whether the high 64 bits equal the sign-extension of the
 * low 64 bits (same technique as AArch64).
 */

.set OBJ_REFCOUNT,  4
.set OBJ_VAL,       32
.set GDPY_T_INT,    2
.set GDPY_T_BOOL,   1

	.text

/* ========================================================================
 * gdpy_asm_decref
 *   a0 = struct gdpy_obj * (may be NULL)
 * ======================================================================== */
	.globl	gdpy_asm_decref

#ifndef __APPLE__
	.type	gdpy_asm_decref, @function
#endif
gdpy_asm_decref:
	beqz	a0, .Ldecref_null
	lw	t0, OBJ_REFCOUNT(a0)
	addi	t0, t0, -1
	sw	t0, OBJ_REFCOUNT(a0)
	bnez	t0, .Ldecref_null
	tail	gdpy_obj_dealloc	/* tail call */
.Ldecref_null:
	ret

#ifndef __APPLE__
	.size	gdpy_asm_decref, .-gdpy_asm_decref
#endif

/* ========================================================================
 * gdpy_asm_int_add — add two Python int objects.
 *   a0 = a, a1 = b  → a0 = new gdpy_obj* or NULL
 * ======================================================================== */
	.globl	gdpy_asm_int_add

#ifndef __APPLE__
	.type	gdpy_asm_int_add, @function
#endif
gdpy_asm_int_add:
	/* Type check a. */
	lw	t0, 0(a0)
	li	t1, GDPY_T_INT
	beq	t0, t1, .Ladd_a_ok
	li	t1, GDPY_T_BOOL
	bne	t0, t1, .Ladd_fail
.Ladd_a_ok:
	/* Type check b. */
	lw	t0, 0(a1)
	li	t1, GDPY_T_INT
	beq	t0, t1, .Ladd_b_ok
	li	t1, GDPY_T_BOOL
	bne	t0, t1, .Ladd_fail
.Ladd_b_ok:
	ld	t0, OBJ_VAL(a0)		/* a->v.i */
	ld	t1, OBJ_VAL(a1)		/* b->v.i */
	add	t2, t0, t1		/* sum = a + b */

	/*
	 * Signed overflow detection (no flag register on RISC-V):
	 *   ovf = (a ^ sum) & (b ^ sum) & INT64_MIN
	 * If the top bit of this expression is set, overflow occurred.
	 */
	xor	t3, t0, t2		/* a ^ sum */
	xor	t4, t1, t2		/* b ^ sum */
	and	t3, t3, t4		/* (a^sum) & (b^sum) */
	bltz	t3, .Ladd_fail		/* sign bit set → overflow */

	mv	a0, t2
	tail	gdpy_int_new		/* tail call */

.Ladd_fail:
	li	a0, 0
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_add, .-gdpy_asm_int_add
#endif

/* ========================================================================
 * gdpy_asm_int_sub
 * ======================================================================== */
	.globl	gdpy_asm_int_sub

#ifndef __APPLE__
	.type	gdpy_asm_int_sub, @function
#endif
gdpy_asm_int_sub:
	lw	t0, 0(a0)
	li	t1, GDPY_T_INT
	beq	t0, t1, .Lsub_a_ok
	li	t1, GDPY_T_BOOL
	bne	t0, t1, .Lsub_fail
.Lsub_a_ok:
	lw	t0, 0(a1)
	li	t1, GDPY_T_INT
	beq	t0, t1, .Lsub_b_ok
	li	t1, GDPY_T_BOOL
	bne	t0, t1, .Lsub_fail
.Lsub_b_ok:
	ld	t0, OBJ_VAL(a0)
	ld	t1, OBJ_VAL(a1)
	sub	t2, t0, t1

	/* Overflow: (a ^ b) & (a ^ sum) with sign bit test. */
	xor	t3, t0, t1
	xor	t4, t0, t2
	and	t3, t3, t4
	bltz	t3, .Lsub_fail

	mv	a0, t2
	tail	gdpy_int_new

.Lsub_fail:
	li	a0, 0
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_sub, .-gdpy_asm_int_sub
#endif

/* ========================================================================
 * gdpy_asm_int_mul
 * ======================================================================== */
	.globl	gdpy_asm_int_mul

#ifndef __APPLE__
	.type	gdpy_asm_int_mul, @function
#endif
gdpy_asm_int_mul:
	lw	t0, 0(a0)
	li	t1, GDPY_T_INT
	beq	t0, t1, .Lmul_a_ok
	li	t1, GDPY_T_BOOL
	bne	t0, t1, .Lmul_fail
.Lmul_a_ok:
	lw	t0, 0(a1)
	li	t1, GDPY_T_INT
	beq	t0, t1, .Lmul_b_ok
	li	t1, GDPY_T_BOOL
	bne	t0, t1, .Lmul_fail
.Lmul_b_ok:
	ld	t0, OBJ_VAL(a0)
	ld	t1, OBJ_VAL(a1)
	mul	t2, t0, t1		/* low 64 bits */
	mulh	t3, t0, t1		/* high 64 bits (signed) */
	srai	t4, t2, 63		/* sign extension of low half */
	bne	t3, t4, .Lmul_fail	/* high != sign-ext → overflow */

	mv	a0, t2
	tail	gdpy_int_new

.Lmul_fail:
	li	a0, 0
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_mul, .-gdpy_asm_int_mul
#endif

/* ========================================================================
 * gdpy_asm_int_cmp — compare two Python ints.
 *   a0 = a, a1 = b → a0 = -1/0/+1, or 0x80000000 on type error.
 * ======================================================================== */
	.globl	gdpy_asm_int_cmp

#ifndef __APPLE__
	.type	gdpy_asm_int_cmp, @function
#endif
gdpy_asm_int_cmp:
	lw	t0, 0(a0)
	li	t1, GDPY_T_INT
	beq	t0, t1, .Lcmp_a_ok
	li	t1, GDPY_T_BOOL
	bne	t0, t1, .Lcmp_fail
.Lcmp_a_ok:
	lw	t0, 0(a1)
	li	t1, GDPY_T_INT
	beq	t0, t1, .Lcmp_b_ok
	li	t1, GDPY_T_BOOL
	bne	t0, t1, .Lcmp_fail
.Lcmp_b_ok:
	ld	t0, OBJ_VAL(a0)
	ld	t1, OBJ_VAL(a1)
	slt	a0, t0, t1		/* a0 = 1 if a < b */
	slt	t2, t1, t0		/* t2 = 1 if b < a (i.e. a > b) */
	sub	a0, t2, a0		/* -1 (a<b), 0 (a==b), +1 (a>b) */
	ret
.Lcmp_fail:
	li	a0, 0x80000000
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_cmp, .-gdpy_asm_int_cmp
#endif
