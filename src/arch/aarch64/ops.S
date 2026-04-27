/*
 * ops.S — AArch64 fast-path Python arithmetic operations.
 *
 * Mirror of x86_64/ops.S using ARM64 instructions.
 * ADDS/SUBS set the overflow flag (V) which we check with B.VS.
 */

.set OBJ_REFCOUNT,  4
.set OBJ_VAL,       32
.set GDPY_T_INT,    2
.set GDPY_T_BOOL,   1

/*
 * SYM — cross-platform C symbol naming.
 * Mach-O (macOS) prepends '_' to all C-ABI symbols; ELF (Linux) does not.
 */
#ifdef __APPLE__
# define SYM(name)  _##name
#else
# define SYM(name)  name
#endif

	.text

/* ========================================================================
 * gdpy_asm_decref — decrement refcount; tail-call dealloc if zero.
 *   in:  x0 = struct gdpy_obj * (may be NULL/0)
 * ======================================================================== */
	.globl	SYM(gdpy_asm_decref)

#ifndef __APPLE__
	.type	gdpy_asm_decref, %function
#endif
SYM(gdpy_asm_decref):
	cbz	x0, .Ldecref_null
	ldr	w1, [x0, #OBJ_REFCOUNT]
	subs	w1, w1, #1
	str	w1, [x0, #OBJ_REFCOUNT]
	b.ne	.Ldecref_null
	b	SYM(gdpy_obj_dealloc)		/* tail call */
.Ldecref_null:
	ret

#ifndef __APPLE__
	.size	gdpy_asm_decref, .-gdpy_asm_decref
#endif

/* ========================================================================
 * gdpy_asm_int_add — add two Python int objects; return new int or NULL.
 *
 *   in:  x0 = a, x1 = b
 *   out: x0 = new gdpy_obj* or NULL
 *
 * Uses ADDS (add and set flags) for 64-bit signed overflow detection via
 * the V (overflow) flag.
 * ======================================================================== */
	.globl	SYM(gdpy_asm_int_add)

#ifndef __APPLE__
	.type	gdpy_asm_int_add, %function
#endif
SYM(gdpy_asm_int_add):
	ldr	w2, [x0, #0]		/* a->type */
	cmp	w2, #GDPY_T_INT
	b.eq	.Ladd_a_ok
	cmp	w2, #GDPY_T_BOOL
	b.ne	.Ladd_fail
.Ladd_a_ok:
	ldr	w2, [x1, #0]		/* b->type */
	cmp	w2, #GDPY_T_INT
	b.eq	.Ladd_b_ok
	cmp	w2, #GDPY_T_BOOL
	b.ne	.Ladd_fail
.Ladd_b_ok:
	ldr	x2, [x0, #OBJ_VAL]	/* a->v.i */
	ldr	x3, [x1, #OBJ_VAL]	/* b->v.i */
	adds	x2, x2, x3		/* x2 = a + b, sets V on overflow */
	b.vs	.Ladd_fail

	/* gdpy_int_new(result) — tail call */
	mov	x0, x2
	b	SYM(gdpy_int_new)

.Ladd_fail:
	mov	x0, #0
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_add, .-gdpy_asm_int_add
#endif

/* ========================================================================
 * gdpy_asm_int_sub
 * ======================================================================== */
	.globl	SYM(gdpy_asm_int_sub)

#ifndef __APPLE__
	.type	gdpy_asm_int_sub, %function
#endif
SYM(gdpy_asm_int_sub):
	ldr	w2, [x0, #0]
	cmp	w2, #GDPY_T_INT
	b.eq	.Lsub_a_ok
	cmp	w2, #GDPY_T_BOOL
	b.ne	.Lsub_fail
.Lsub_a_ok:
	ldr	w2, [x1, #0]
	cmp	w2, #GDPY_T_INT
	b.eq	.Lsub_b_ok
	cmp	w2, #GDPY_T_BOOL
	b.ne	.Lsub_fail
.Lsub_b_ok:
	ldr	x2, [x0, #OBJ_VAL]
	ldr	x3, [x1, #OBJ_VAL]
	subs	x2, x2, x3		/* V flag set on signed overflow */
	b.vs	.Lsub_fail

	mov	x0, x2
	b	SYM(gdpy_int_new)

.Lsub_fail:
	mov	x0, #0
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_sub, .-gdpy_asm_int_sub
#endif

/* ========================================================================
 * gdpy_asm_int_mul — multiply two Python int objects.
 *
 * AArch64 does not have a single multiplying instruction that sets the
 * overflow flag for 64-bit signed inputs.  We detect overflow by computing
 * the high 64 bits with SMULH and checking whether they match the sign
 * extension of the lower 64 bits.
 * ======================================================================== */
	.globl	SYM(gdpy_asm_int_mul)

#ifndef __APPLE__
	.type	gdpy_asm_int_mul, %function
#endif
SYM(gdpy_asm_int_mul):
	ldr	w2, [x0, #0]
	cmp	w2, #GDPY_T_INT
	b.eq	.Lmul_a_ok
	cmp	w2, #GDPY_T_BOOL
	b.ne	.Lmul_fail
.Lmul_a_ok:
	ldr	w2, [x1, #0]
	cmp	w2, #GDPY_T_INT
	b.eq	.Lmul_b_ok
	cmp	w2, #GDPY_T_BOOL
	b.ne	.Lmul_fail
.Lmul_b_ok:
	ldr	x2, [x0, #OBJ_VAL]
	ldr	x3, [x1, #OBJ_VAL]
	mul	x4, x2, x3		/* low 64 bits of product */
	smulh	x5, x2, x3		/* high 64 bits (signed) */
	/* Overflow if high bits ≠ sign extension of low bits. */
	asr	x6, x4, #63		/* sign-extend low result */
	cmp	x5, x6
	b.ne	.Lmul_fail

	mov	x0, x4
	b	SYM(gdpy_int_new)

.Lmul_fail:
	mov	x0, #0
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_mul, .-gdpy_asm_int_mul
#endif

/* ========================================================================
 * gdpy_asm_int_cmp — compare two Python int objects.
 *   out: w0 = -1 / 0 / +1, or 0x80000000 on type error.
 * ======================================================================== */
	.globl	SYM(gdpy_asm_int_cmp)

#ifndef __APPLE__
	.type	gdpy_asm_int_cmp, %function
#endif
SYM(gdpy_asm_int_cmp):
	ldr	w2, [x0, #0]
	cmp	w2, #GDPY_T_INT
	b.eq	.Lcmp_a_ok
	cmp	w2, #GDPY_T_BOOL
	b.ne	.Lcmp_fail
.Lcmp_a_ok:
	ldr	w2, [x1, #0]
	cmp	w2, #GDPY_T_INT
	b.eq	.Lcmp_b_ok
	cmp	w2, #GDPY_T_BOOL
	b.ne	.Lcmp_fail
.Lcmp_b_ok:
	ldr	x2, [x0, #OBJ_VAL]
	ldr	x3, [x1, #OBJ_VAL]
	cmp	x2, x3
	cset	w4, gt			/* 1 if a > b */
	cset	w5, lt			/* 1 if a < b */
	sub	w0, w4, w5		/* -1 / 0 / +1 */
	ret
.Lcmp_fail:
	mov	w0, #0
	movk	w0, #0x8000, lsl #16	/* 0x80000000 */
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_cmp, .-gdpy_asm_int_cmp
#endif
