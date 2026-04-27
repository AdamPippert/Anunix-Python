/*
 * dispatch.S — AArch64 gradient-descent dispatch loop for GDPy.
 *
 * Implements gdpy_step_aarch64(vm, frame): the hot-path opcode dispatch
 * using the "bash if statement" model — a CMP+B.cond chain ordered by
 * observed execution frequency (the gradient descent ordering).
 *
 * One instruction is dispatched per call.  Hot opcodes are handled inline;
 * cold opcodes fall through to the C gdpy_step().
 *
 * Calling convention: ARM64 (AAPCS64)
 *   in:  x0 = struct gdpy_vm *vm
 *        x1 = struct gdpy_frame *frame
 *   out: w0 = GDPY_STEP_* result code
 *
 * Register assignment for the body:
 *   x19 = vm   (callee-saved)
 *   x20 = frame  (callee-saved)
 *   x21 = current PC  (callee-saved)
 *   x22 = opcode  (callee-saved)
 *
 * Struct offsets — identical to x86_64 (both are LP64).
 */

/* ---- struct gdpy_frame offsets ---------------------------------------- */
.set FRAME_CODE,       8
.set FRAME_PC,         16
.set FRAME_STACK,      48

/*
 * FRAME_SP = 16432 and FRAME_FASTLOCALS = 16440 are too large for AArch64
 * immediate addressing (max unsigned offset for 32-bit stores = 4095*4 =
 * 16380; add-immediate max = 4095).  We decompose via a high base:
 *
 *   frame_hi = frame + 16384   (= frame + (4 << 12))
 *   FRAME_SP         = frame_hi + 48
 *   FRAME_FASTLOCALS = frame_hi + 56
 */
.set FRAME_HI_SHIFT,   4       /* add xN, x20, #FRAME_HI_SHIFT, lsl #12 */
.set FRAME_SP_LO,      48      /* [frame_hi, #FRAME_SP_LO]  → frame->sp */
.set FRAME_FL_LO,      56      /* frame_hi + FRAME_FL_LO → &fastlocals[0] */

/* ---- struct gdpy_code offsets ----------------------------------------- */
.set CODE_BYTECODE,    48
.set CODE_CODELEN,     56
.set CODE_CONSTS,      64
.set CODE_NVARNAMES,   104

/* ---- struct gdpy_obj offsets ------------------------------------------ */
.set OBJ_REFCOUNT,     4
.set OBJ_VAL,          32

/* ---- struct gdpy_vm offsets ------------------------------------------- */
.set VM_OP_FREQ,       56
.set VM_TOTAL_STEPS,   2104

/* ---- GDPy opcodes (gradient-descent ordered) -------------------------- */
.set OP_LOAD_FAST,     0x00
.set OP_STORE_FAST,    0x01
.set OP_LOAD_CONST,    0x02
.set OP_POP_TOP,       0x40
.set OP_RETURN_VALUE,  0x53
.set OP_HALT,          0xFF

/* ---- Step result codes ------------------------------------------------- */
.set STEP_CONTINUE,    0
.set STEP_RETURN,      1
.set STEP_HALT,        4

/* ---- Instruction size -------------------------------------------------- */
.set INSN_SIZE,        5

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
	.globl	SYM(gdpy_step_aarch64)

#ifndef __APPLE__
	.type	gdpy_step_aarch64, %function
#endif

/* ------------------------------------------------------------------------ */
SYM(gdpy_step_aarch64):
	/* Prologue: allocate 64-byte frame, save callee-saved pairs.
	 * stp with pre-index write-back (!): sp -= 64, then store.      */
	stp	x29, x30, [sp, #-64]!
	mov	x29, sp
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]

	mov	x19, x0		/* vm */
	mov	x20, x1		/* frame */

	/* Load PC and bounds-check. */
	ldr	x21, [x20, #FRAME_PC]		/* pc */
	ldr	x0,  [x20, #FRAME_CODE]	/* frame->code */
	ldr	x1,  [x0,  #CODE_BYTECODE]	/* code->code */
	ldr	x2,  [x0,  #CODE_CODELEN]	/* codelen */
	add	x2,  x1, x2			/* end = code + codelen */
	cmp	x21, x2
	b.hs	.Lhalt				/* pc >= end → HALT */

	/* Fetch opcode byte (zero-extend). */
	ldrb	w22, [x21]

	/*
	 * Gradient-descent CMP chain ("bash if statements" in AArch64).
	 * Each cmp+b.eq pair is one conditional branch test.
	 * Ordered by expected Python execution frequency.
	 */
	cmp	w22, #OP_LOAD_FAST
	b.eq	.Lop_load_fast
	cmp	w22, #OP_STORE_FAST
	b.eq	.Lop_store_fast
	cmp	w22, #OP_LOAD_CONST
	b.eq	.Lop_load_const
	cmp	w22, #OP_POP_TOP
	b.eq	.Lop_pop_top
	cmp	w22, #OP_RETURN_VALUE
	b.eq	.Lop_return_value
	cmp	w22, #OP_HALT
	b.eq	.Lhalt

	/* Cold fallback: frame->pc unchanged, let gdpy_step() handle it. */
	mov	x0, x19
	mov	x1, x20
	bl	SYM(gdpy_step)
	b	.Lepilogue

/* ==================================================================
 * LOAD_FAST (0x00)
 * ================================================================== */
.Lop_load_fast:
	/* Read 4-byte LE argument at PC+1. */
	ldr	w0, [x21, #1]			/* arg (zero-extended) */

	/* Bounds check. */
	ldr	x1, [x20, #FRAME_CODE]
	ldr	w2, [x1, #CODE_NVARNAMES]
	cmp	w0, w2
	b.hs	.Lcold_from_hot			/* out of range */

	/* Load fastlocals[arg].
	 * frame_hi (x8) = frame + 16384; fastlocals base = frame_hi + FL_LO. */
	add	x8, x20, #FRAME_HI_SHIFT, lsl #12
	add	x1, x8, #FRAME_FL_LO		/* &fastlocals[0] */
	ldr	x2, [x1, x0, lsl #3]		/* fastlocals[arg] */
	cbz	x2, .Lcold_from_hot		/* NULL → UnboundLocalError */

	/* INCREF. */
	ldr	w3, [x2, #OBJ_REFCOUNT]
	add	w3, w3, #1
	str	w3, [x2, #OBJ_REFCOUNT]

	/* stack[sp] = value; sp++.
	 * x8 already = frame + 16384; sp is at [x8, #FRAME_SP_LO]. */
	ldr	w3, [x8, #FRAME_SP_LO]		/* sp */
	add	x4, x20, #FRAME_STACK
	str	x2, [x4, x3, lsl #3]		/* stack[sp] = value */
	add	w3, w3, #1
	str	w3, [x8, #FRAME_SP_LO]		/* frame->sp++ */

	/* Profile update. */
	add	x4, x19, #VM_OP_FREQ
	ldr	x5, [x4, x22, lsl #3]
	add	x5, x5, #1
	str	x5, [x4, x22, lsl #3]
	ldr	x5, [x19, #VM_TOTAL_STEPS]
	add	x5, x5, #1
	str	x5, [x19, #VM_TOTAL_STEPS]

	/* PC += 5; write back. */
	add	x21, x21, #INSN_SIZE
	str	x21, [x20, #FRAME_PC]
	mov	w0, #STEP_CONTINUE
	b	.Lepilogue

.Lcold_from_hot:
	/* Called from a hot-path that detected an edge case.
	 * frame->pc is still at the current instruction.           */
	mov	x0, x19
	mov	x1, x20
	bl	SYM(gdpy_step)
	b	.Lepilogue

/* ==================================================================
 * STORE_FAST (0x01)
 * ================================================================== */
.Lop_store_fast:
	ldr	w2, [x21, #1]		/* arg */

	/* Pop TOS (reference transfer).
	 * x8 = frame + 16384; sp at [x8, #FRAME_SP_LO]. */
	add	x8, x20, #FRAME_HI_SHIFT, lsl #12
	ldr	w3, [x8, #FRAME_SP_LO]
	sub	w3, w3, #1
	str	w3, [x8, #FRAME_SP_LO]
	add	x4, x20, #FRAME_STACK
	ldr	x1, [x4, x3, lsl #3]	/* TOS (new value) */

	/* Store new value into fastlocals[arg] and DECREF old. */
	add	x5, x8, #FRAME_FL_LO	/* &fastlocals[0] */
	ldr	x6, [x5, x2, lsl #3]	/* old = fastlocals[arg] */
	str	x1, [x5, x2, lsl #3]	/* fastlocals[arg] = TOS */

	cbz	x6, .Lstore_fast_done
	ldr	w7, [x6, #OBJ_REFCOUNT]
	subs	w7, w7, #1
	str	w7, [x6, #OBJ_REFCOUNT]
	b.ne	.Lstore_fast_done
	/* Refcount hit 0 — dealloc via tail call isn't possible here
	 * since we need to continue after, so use a regular call.   */
	mov	x0, x6
	bl	SYM(gdpy_obj_dealloc)

.Lstore_fast_done:
	add	x4, x19, #VM_OP_FREQ
	ldr	x5, [x4, x22, lsl #3]
	add	x5, x5, #1
	str	x5, [x4, x22, lsl #3]
	ldr	x5, [x19, #VM_TOTAL_STEPS]
	add	x5, x5, #1
	str	x5, [x19, #VM_TOTAL_STEPS]
	add	x21, x21, #INSN_SIZE
	str	x21, [x20, #FRAME_PC]
	mov	w0, #STEP_CONTINUE
	b	.Lepilogue

/* ==================================================================
 * LOAD_CONST (0x02)
 * ================================================================== */
.Lop_load_const:
	ldr	w0, [x21, #1]		/* arg */
	ldr	x1, [x20, #FRAME_CODE]
	ldr	x2, [x1, #CODE_CONSTS]
	ldr	x3, [x2, x0, lsl #3]	/* consts[arg] */
	cbz	x3, .Lcold_from_hot

	/* INCREF. */
	ldr	w4, [x3, #OBJ_REFCOUNT]
	add	w4, w4, #1
	str	w4, [x3, #OBJ_REFCOUNT]

	/* Push.
	 * x8 = frame + 16384; sp at [x8, #FRAME_SP_LO]. */
	add	x8, x20, #FRAME_HI_SHIFT, lsl #12
	ldr	w4, [x8, #FRAME_SP_LO]
	add	x5, x20, #FRAME_STACK
	str	x3, [x5, x4, lsl #3]
	add	w4, w4, #1
	str	w4, [x8, #FRAME_SP_LO]

	add	x4, x19, #VM_OP_FREQ
	ldr	x5, [x4, x22, lsl #3]
	add	x5, x5, #1
	str	x5, [x4, x22, lsl #3]
	ldr	x5, [x19, #VM_TOTAL_STEPS]
	add	x5, x5, #1
	str	x5, [x19, #VM_TOTAL_STEPS]
	add	x21, x21, #INSN_SIZE
	str	x21, [x20, #FRAME_PC]
	mov	w0, #STEP_CONTINUE
	b	.Lepilogue

/* ==================================================================
 * POP_TOP (0x40)
 * ================================================================== */
.Lop_pop_top:
	/* x8 = frame + 16384; sp at [x8, #FRAME_SP_LO]. */
	add	x8, x20, #FRAME_HI_SHIFT, lsl #12
	ldr	w0, [x8, #FRAME_SP_LO]
	sub	w0, w0, #1
	str	w0, [x8, #FRAME_SP_LO]
	add	x1, x20, #FRAME_STACK
	ldr	x2, [x1, x0, lsl #3]

	cbz	x2, .Lpop_top_done
	ldr	w3, [x2, #OBJ_REFCOUNT]
	subs	w3, w3, #1
	str	w3, [x2, #OBJ_REFCOUNT]
	b.ne	.Lpop_top_done
	mov	x0, x2
	bl	SYM(gdpy_obj_dealloc)

.Lpop_top_done:
	add	x4, x19, #VM_OP_FREQ
	ldr	x5, [x4, x22, lsl #3]
	add	x5, x5, #1
	str	x5, [x4, x22, lsl #3]
	ldr	x5, [x19, #VM_TOTAL_STEPS]
	add	x5, x5, #1
	str	x5, [x19, #VM_TOTAL_STEPS]
	add	x21, x21, #INSN_SIZE
	str	x21, [x20, #FRAME_PC]
	mov	w0, #STEP_CONTINUE
	b	.Lepilogue

/* ==================================================================
 * RETURN_VALUE (0x53)
 * ================================================================== */
.Lop_return_value:
	add	x4, x19, #VM_OP_FREQ
	ldr	x5, [x4, x22, lsl #3]
	add	x5, x5, #1
	str	x5, [x4, x22, lsl #3]
	ldr	x5, [x19, #VM_TOTAL_STEPS]
	add	x5, x5, #1
	str	x5, [x19, #VM_TOTAL_STEPS]
	add	x21, x21, #INSN_SIZE
	str	x21, [x20, #FRAME_PC]
	mov	w0, #STEP_RETURN
	b	.Lepilogue

/* ==================================================================
 * HALT (0xFF)
 * ================================================================== */
.Lhalt:
	mov	w0, #STEP_HALT

/* ---- Epilogue --------------------------------------------------------- */
.Lepilogue:
	ldp	x21, x22, [sp, #32]
	ldp	x19, x20, [sp, #16]
	ldp	x29, x30, [sp], #64
	ret

#ifndef __APPLE__
	.size	gdpy_step_aarch64, .-gdpy_step_aarch64
#endif
