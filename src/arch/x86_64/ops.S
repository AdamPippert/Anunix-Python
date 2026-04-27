/*
 * ops.S — x86_64 fast-path implementations of Python arithmetic operations.
 *
 * These functions are called by the C runtime when both operands are known
 * to be INT type (fast path in binary_add, binary_sub, etc.).  They use
 * hardware overflow detection and return NULL on overflow so the caller
 * can fall through to the slow path (arbitrary precision via a library).
 *
 * Calling convention: System V AMD64.
 */

/* ---- struct gdpy_obj offsets (must match object.h) --------------------- */
.set OBJ_TYPE,         0
.set OBJ_REFCOUNT,     4
.set OBJ_OPS,          8
.set OBJ_VAL,          32       /* v.i = int64 at this offset */

/* ---- Type tags --------------------------------------------------------- */
.set GDPY_T_INT,       2
.set GDPY_T_BOOL,      1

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
 * gdpy_asm_decref — decrement refcount; dealloc if zero.
 *
 * Implements the GDPY_DECREF macro in assembly for hot callers.
 * Uses a tail call to gdpy_obj_dealloc when refcount hits zero to avoid
 * the cost of a call/ret pair.
 *
 *   in:  %rdi = struct gdpy_obj * (may be NULL)
 *   out: (none)
 * ======================================================================== */
	.globl	SYM(gdpy_asm_decref)

#ifndef __APPLE__
	.type	gdpy_asm_decref, @function
#endif
SYM(gdpy_asm_decref):
	testq	%rdi, %rdi
	jz	.Ldecref_done
	subl	$1, OBJ_REFCOUNT(%rdi)
	jnz	.Ldecref_done
	jmp	SYM(gdpy_obj_dealloc)	/* tail call: return address already set */
.Ldecref_done:
	ret

#ifndef __APPLE__
	.size	gdpy_asm_decref, .-gdpy_asm_decref
#endif

/* ========================================================================
 * gdpy_asm_int_add — add two Python int objects, return new int or NULL.
 *
 * Fast path: both operands are T_INT, result fits in int64_t.
 * If either operand is not T_INT, or overflow occurs, returns NULL so
 * the caller falls back to the type-dispatch path.
 *
 * Does NOT DECREF a or b; caller is responsible.
 *
 *   in:  %rdi = struct gdpy_obj *a
 *        %rsi = struct gdpy_obj *b
 *   out: %rax = new struct gdpy_obj *, or NULL on type mismatch / overflow
 * ======================================================================== */
	.globl	SYM(gdpy_asm_int_add)

#ifndef __APPLE__
	.type	gdpy_asm_int_add, @function
#endif
SYM(gdpy_asm_int_add):
	/* Type check: a->type must be T_INT or T_BOOL. */
	movl	OBJ_TYPE(%rdi), %eax
	cmpl	$GDPY_T_INT, %eax
	je	.Ladd_a_ok
	cmpl	$GDPY_T_BOOL, %eax
	jne	.Ladd_type_fail
.Ladd_a_ok:
	movl	OBJ_TYPE(%rsi), %eax
	cmpl	$GDPY_T_INT, %eax
	je	.Ladd_b_ok
	cmpl	$GDPY_T_BOOL, %eax
	jne	.Ladd_type_fail
.Ladd_b_ok:
	/* Integer addition with hardware overflow detection. */
	movq	OBJ_VAL(%rdi), %rax	/* a->v.i */
	addq	OBJ_VAL(%rsi), %rax	/* rax = a + b */
	jo	.Ladd_overflow		/* signed overflow → NULL */

	/* Call gdpy_int_new(rax) — result already in %rdi after move. */
	movq	%rax, %rdi
	jmp	SYM(gdpy_int_new)	/* tail call */

.Ladd_type_fail:
.Ladd_overflow:
	xorl	%eax, %eax		/* return NULL */
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_add, .-gdpy_asm_int_add
#endif

/* ========================================================================
 * gdpy_asm_int_sub — subtract two Python int objects.
 *
 * Same contract as gdpy_asm_int_add.
 * ======================================================================== */
	.globl	SYM(gdpy_asm_int_sub)

#ifndef __APPLE__
	.type	gdpy_asm_int_sub, @function
#endif
SYM(gdpy_asm_int_sub):
	movl	OBJ_TYPE(%rdi), %eax
	cmpl	$GDPY_T_INT, %eax
	je	.Lsub_a_ok
	cmpl	$GDPY_T_BOOL, %eax
	jne	.Lsub_type_fail
.Lsub_a_ok:
	movl	OBJ_TYPE(%rsi), %eax
	cmpl	$GDPY_T_INT, %eax
	je	.Lsub_b_ok
	cmpl	$GDPY_T_BOOL, %eax
	jne	.Lsub_type_fail
.Lsub_b_ok:
	movq	OBJ_VAL(%rdi), %rax
	subq	OBJ_VAL(%rsi), %rax
	jo	.Lsub_overflow

	movq	%rax, %rdi
	jmp	SYM(gdpy_int_new)	/* tail call */

.Lsub_type_fail:
.Lsub_overflow:
	xorl	%eax, %eax
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_sub, .-gdpy_asm_int_sub
#endif

/* ========================================================================
 * gdpy_asm_int_mul — multiply two Python int objects.
 *
 * Uses IMULQ which sets OF on 64-bit overflow.
 * ======================================================================== */
	.globl	SYM(gdpy_asm_int_mul)

#ifndef __APPLE__
	.type	gdpy_asm_int_mul, @function
#endif
SYM(gdpy_asm_int_mul):
	movl	OBJ_TYPE(%rdi), %eax
	cmpl	$GDPY_T_INT, %eax
	je	.Lmul_a_ok
	cmpl	$GDPY_T_BOOL, %eax
	jne	.Lmul_type_fail
.Lmul_a_ok:
	movl	OBJ_TYPE(%rsi), %eax
	cmpl	$GDPY_T_INT, %eax
	je	.Lmul_b_ok
	cmpl	$GDPY_T_BOOL, %eax
	jne	.Lmul_type_fail
.Lmul_b_ok:
	movq	OBJ_VAL(%rdi), %rax
	imulq	OBJ_VAL(%rsi), %rax	/* sets OF on overflow */
	jo	.Lmul_overflow

	movq	%rax, %rdi
	jmp	SYM(gdpy_int_new)	/* tail call */

.Lmul_type_fail:
.Lmul_overflow:
	xorl	%eax, %eax
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_mul, .-gdpy_asm_int_mul
#endif

/* ========================================================================
 * gdpy_asm_int_cmp — compare two Python int objects.
 *
 * Returns: -1 (a<b), 0 (a==b), +1 (a>b), or INT32_MIN on type mismatch.
 *
 *   in:  %rdi = struct gdpy_obj *a
 *        %rsi = struct gdpy_obj *b
 *   out: %eax = -1 / 0 / +1 / INT32_MIN
 * ======================================================================== */
	.globl	SYM(gdpy_asm_int_cmp)

#ifndef __APPLE__
	.type	gdpy_asm_int_cmp, @function
#endif
SYM(gdpy_asm_int_cmp):
	movl	OBJ_TYPE(%rdi), %eax
	cmpl	$GDPY_T_INT,  %eax
	je	.Lcmp_a_ok
	cmpl	$GDPY_T_BOOL, %eax
	jne	.Lcmp_type_fail
.Lcmp_a_ok:
	movl	OBJ_TYPE(%rsi), %eax
	cmpl	$GDPY_T_INT,  %eax
	je	.Lcmp_b_ok
	cmpl	$GDPY_T_BOOL, %eax
	jne	.Lcmp_type_fail
.Lcmp_b_ok:
	movq	OBJ_VAL(%rdi), %rax
	cmpq	OBJ_VAL(%rsi), %rax
	/* Branchless tri-value: (a > b) - (a < b) */
	setg	%cl			/* 1 if a > b */
	setl	%dl			/* 1 if a < b */
	movzbl	%cl, %eax
	movzbl	%dl, %ecx
	subl	%ecx, %eax		/* -1, 0, or +1 */
	ret

.Lcmp_type_fail:
	movl	$0x80000000, %eax	/* INT32_MIN as error sentinel */
	ret

#ifndef __APPLE__
	.size	gdpy_asm_int_cmp, .-gdpy_asm_int_cmp
#endif
