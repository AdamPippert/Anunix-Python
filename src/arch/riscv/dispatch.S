/*
 * dispatch.S — RISC-V (RV64IM) gradient-descent dispatch loop for GDPy.
 *
 * Implements gdpy_step_riscv64(vm, frame): the hot-path opcode dispatch
 * using the "bash if statement" model — BEQ chains ordered by observed
 * execution frequency (the gradient descent ordering).
 *
 * RISC-V has no CMP+branch-on-equality-to-immediate instruction.
 * Instead each test is:
 *     li  t0, OPCODE
 *     beq s3, t0, .Lhandler
 *
 * This two-instruction pair is the RISC-V equivalent of the x86_64
 * cmpb+je "bash if statement".  The opcode order (most-frequent first)
 * is the gradient descent ordering that minimises average dispatch cost.
 *
 * Calling convention: RISC-V PSABI (LP64)
 *   in:  a0 = struct gdpy_vm *vm
 *        a1 = struct gdpy_frame *frame
 *   out: a0 = GDPY_STEP_* result code
 *
 * Register assignment:
 *   s1 = vm   (callee-saved)
 *   s2 = frame  (callee-saved)
 *   s3 = opcode (callee-saved, loaded once per call)
 *   s4 = current PC (callee-saved)
 *
 * Struct offsets — same as x86_64/aarch64 (all three are LP64).
 */

/* ---- struct gdpy_frame offsets ---------------------------------------- */
.set FRAME_CODE,       8
.set FRAME_PC,         16
.set FRAME_STACK,      48
.set FRAME_SP,         16432
.set FRAME_FASTLOCALS, 16440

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

	.text
	.globl	gdpy_step_riscv64

#ifndef __APPLE__
	.type	gdpy_step_riscv64, @function
#endif

/* ------------------------------------------------------------------------ */
gdpy_step_riscv64:
	/* Prologue: save callee-saved regs and ra on the stack.
	 * Allocate 64 bytes (multiple of 16 per RISC-V ABI).             */
	addi	sp, sp, -64
	sd	ra,  56(sp)
	sd	s1,  48(sp)
	sd	s2,  40(sp)
	sd	s3,  32(sp)
	sd	s4,  24(sp)
	sd	fp,  16(sp)
	addi	fp, sp, 64

	mv	s1, a0			/* vm */
	mv	s2, a1			/* frame */

	/* Load and bounds-check PC. */
	ld	s4, FRAME_PC(s2)	/* pc */
	ld	a2, FRAME_CODE(s2)	/* frame->code */
	ld	a3, CODE_BYTECODE(a2)	/* code->code */
	ld	a4, CODE_CODELEN(a2)	/* codelen */
	add	a4, a3, a4		/* end = code + codelen */
	bgeu	s4, a4, .Lhalt		/* pc >= end → HALT */

	/* Fetch opcode byte (zero-extend from byte). */
	lbu	s3, 0(s4)		/* opcode */

	/*
	 * Gradient-descent BEQ chain — "bash if statements" in RISC-V.
	 *
	 * Each pair (li t0, OP; beq s3, t0, handler) is the RISC-V
	 * two-instruction equivalent of x86_64's cmpb+je.  Ordered by
	 * expected execution frequency so the most-common opcodes branch
	 * first, minimising mean instructions per dispatch.
	 */
	li	t0, OP_LOAD_FAST
	beq	s3, t0, .Lop_load_fast
	li	t0, OP_STORE_FAST
	beq	s3, t0, .Lop_store_fast
	li	t0, OP_LOAD_CONST
	beq	s3, t0, .Lop_load_const
	li	t0, OP_POP_TOP
	beq	s3, t0, .Lop_pop_top
	li	t0, OP_RETURN_VALUE
	beq	s3, t0, .Lop_return_value
	li	t0, OP_HALT
	beq	s3, t0, .Lhalt

	/* Cold fallback: frame->pc unchanged. */
	mv	a0, s1
	mv	a1, s2
	call	gdpy_step
	j	.Lepilogue

/* ==================================================================
 * LOAD_FAST (0x00)
 * ================================================================== */
.Lop_load_fast:
	/* Read 4-byte LE arg at PC+1. */
	lw	a0, 1(s4)		/* arg (zero-extended on RV64) */

	/* Bounds check: arg < code->nvarnames. */
	ld	a1, FRAME_CODE(s2)
	lw	a2, CODE_NVARNAMES(a1)
	bgeu	a0, a2, .Lcold_from_hot

	/* Load fastlocals[arg]. */
	li	t0, FRAME_FASTLOCALS
	add	t0, s2, t0		/* &fastlocals[0] */
	slli	t1, a0, 3		/* arg * 8 */
	add	t0, t0, t1
	ld	a2, 0(t0)		/* fastlocals[arg] */
	beqz	a2, .Lcold_from_hot

	/* INCREF. */
	lw	t1, OBJ_REFCOUNT(a2)
	addi	t1, t1, 1
	sw	t1, OBJ_REFCOUNT(a2)

	/* stack[sp] = value; sp++. */
	lw	t1, FRAME_SP(s2)	/* sp */
	li	t2, FRAME_STACK
	add	t2, s2, t2		/* &stack[0] */
	slli	t3, t1, 3
	add	t2, t2, t3
	sd	a2, 0(t2)		/* stack[sp] = value */
	addi	t1, t1, 1
	sw	t1, FRAME_SP(s2)

	/* Profile: op_freq[opcode]++; total_steps++. */
	li	t0, VM_OP_FREQ
	add	t0, s1, t0
	slli	t1, s3, 3
	add	t0, t0, t1
	ld	t2, 0(t0)
	addi	t2, t2, 1
	sd	t2, 0(t0)
	ld	t2, VM_TOTAL_STEPS(s1)
	addi	t2, t2, 1
	sd	t2, VM_TOTAL_STEPS(s1)

	/* PC += 5. */
	addi	s4, s4, INSN_SIZE
	sd	s4, FRAME_PC(s2)
	li	a0, STEP_CONTINUE
	j	.Lepilogue

.Lcold_from_hot:
	mv	a0, s1
	mv	a1, s2
	call	gdpy_step
	j	.Lepilogue

/* ==================================================================
 * STORE_FAST (0x01)
 * ================================================================== */
.Lop_store_fast:
	lw	a0, 1(s4)		/* arg */

	/* Pop TOS. */
	lw	t0, FRAME_SP(s2)
	addi	t0, t0, -1
	sw	t0, FRAME_SP(s2)
	li	t1, FRAME_STACK
	add	t1, s2, t1
	slli	t2, t0, 3
	add	t1, t1, t2
	ld	a1, 0(t1)		/* TOS (new value) */

	/* Swap fastlocals[arg] with TOS. */
	li	t1, FRAME_FASTLOCALS
	add	t1, s2, t1
	slli	t2, a0, 3
	add	t1, t1, t2
	ld	a2, 0(t1)		/* old = fastlocals[arg] */
	sd	a1, 0(t1)		/* fastlocals[arg] = TOS */

	/* DECREF old. */
	beqz	a2, .Lstore_fast_done
	lw	t0, OBJ_REFCOUNT(a2)
	addi	t0, t0, -1
	sw	t0, OBJ_REFCOUNT(a2)
	bnez	t0, .Lstore_fast_done
	mv	a0, a2
	call	gdpy_obj_dealloc

.Lstore_fast_done:
	li	t0, VM_OP_FREQ
	add	t0, s1, t0
	slli	t1, s3, 3
	add	t0, t0, t1
	ld	t2, 0(t0)
	addi	t2, t2, 1
	sd	t2, 0(t0)
	ld	t2, VM_TOTAL_STEPS(s1)
	addi	t2, t2, 1
	sd	t2, VM_TOTAL_STEPS(s1)
	addi	s4, s4, INSN_SIZE
	sd	s4, FRAME_PC(s2)
	li	a0, STEP_CONTINUE
	j	.Lepilogue

/* ==================================================================
 * LOAD_CONST (0x02)
 * ================================================================== */
.Lop_load_const:
	lw	a0, 1(s4)		/* arg */
	ld	a1, FRAME_CODE(s2)
	ld	a2, CODE_CONSTS(a1)
	slli	t0, a0, 3
	add	a2, a2, t0
	ld	a2, 0(a2)		/* consts[arg] */
	beqz	a2, .Lcold_from_hot

	lw	t0, OBJ_REFCOUNT(a2)
	addi	t0, t0, 1
	sw	t0, OBJ_REFCOUNT(a2)

	lw	t0, FRAME_SP(s2)
	li	t1, FRAME_STACK
	add	t1, s2, t1
	slli	t2, t0, 3
	add	t1, t1, t2
	sd	a2, 0(t1)
	addi	t0, t0, 1
	sw	t0, FRAME_SP(s2)

	li	t0, VM_OP_FREQ
	add	t0, s1, t0
	slli	t1, s3, 3
	add	t0, t0, t1
	ld	t2, 0(t0)
	addi	t2, t2, 1
	sd	t2, 0(t0)
	ld	t2, VM_TOTAL_STEPS(s1)
	addi	t2, t2, 1
	sd	t2, VM_TOTAL_STEPS(s1)
	addi	s4, s4, INSN_SIZE
	sd	s4, FRAME_PC(s2)
	li	a0, STEP_CONTINUE
	j	.Lepilogue

/* ==================================================================
 * POP_TOP (0x40)
 * ================================================================== */
.Lop_pop_top:
	lw	t0, FRAME_SP(s2)
	addi	t0, t0, -1
	sw	t0, FRAME_SP(s2)
	li	t1, FRAME_STACK
	add	t1, s2, t1
	slli	t2, t0, 3
	add	t1, t1, t2
	ld	a2, 0(t1)

	beqz	a2, .Lpop_top_done
	lw	t0, OBJ_REFCOUNT(a2)
	addi	t0, t0, -1
	sw	t0, OBJ_REFCOUNT(a2)
	bnez	t0, .Lpop_top_done
	mv	a0, a2
	call	gdpy_obj_dealloc

.Lpop_top_done:
	li	t0, VM_OP_FREQ
	add	t0, s1, t0
	slli	t1, s3, 3
	add	t0, t0, t1
	ld	t2, 0(t0)
	addi	t2, t2, 1
	sd	t2, 0(t0)
	ld	t2, VM_TOTAL_STEPS(s1)
	addi	t2, t2, 1
	sd	t2, VM_TOTAL_STEPS(s1)
	addi	s4, s4, INSN_SIZE
	sd	s4, FRAME_PC(s2)
	li	a0, STEP_CONTINUE
	j	.Lepilogue

/* ==================================================================
 * RETURN_VALUE (0x53)
 * ================================================================== */
.Lop_return_value:
	li	t0, VM_OP_FREQ
	add	t0, s1, t0
	slli	t1, s3, 3
	add	t0, t0, t1
	ld	t2, 0(t0)
	addi	t2, t2, 1
	sd	t2, 0(t0)
	ld	t2, VM_TOTAL_STEPS(s1)
	addi	t2, t2, 1
	sd	t2, VM_TOTAL_STEPS(s1)
	addi	s4, s4, INSN_SIZE
	sd	s4, FRAME_PC(s2)
	li	a0, STEP_RETURN
	j	.Lepilogue

/* ==================================================================
 * HALT (0xFF)
 * ================================================================== */
.Lhalt:
	li	a0, STEP_HALT

/* ---- Epilogue --------------------------------------------------------- */
.Lepilogue:
	ld	fp,  16(sp)
	ld	s4,  24(sp)
	ld	s3,  32(sp)
	ld	s2,  40(sp)
	ld	s1,  48(sp)
	ld	ra,  56(sp)
	addi	sp,  sp, 64
	ret

#ifndef __APPLE__
	.size	gdpy_step_riscv64, .-gdpy_step_riscv64
#endif
