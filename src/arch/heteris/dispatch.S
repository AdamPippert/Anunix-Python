/*
 * dispatch.S — Heteris-ISA gradient-descent dispatch loop for GDPy.
 *
 * Heteris is RV64IM with 16 AI tiles for BF16/INT8 matrix operations.
 * This file extends the RISC-V dispatch with AI-tile acceleration for
 * list/array operations and the gradient frequency histogram update.
 *
 * The control core runs standard RV64IM.  The BEQ chain below is the
 * same "bash if statement" gradient dispatch as in riscv/dispatch.S.
 * The AI tile extensions activate when:
 *   1. vm->has_heteris_ai is true (set by gdpy_vm_detect_heteris)
 *   2. The operation is a LIST type BINARY_ADD (element-wise list sum)
 *
 * AI tile instruction encoding (64-bit, emitted as two .word directives):
 *   .word HETERIS_AI_CUSTOM0_MARKER (0x0B) — lower 32 bits
 *   .word INSN_ENCODING              — upper 32 bits
 *   where [31:24]=opcode, [23:20]=tile, [19:15]=rd, [14:10]=rs1, [9:5]=rs2
 *
 * Key AI opcodes:
 *   0x20 = AI.LD.TILE  — load 64-byte block from memory into tile
 *   0x21 = AI.ST.TILE  — store tile to memory
 *   0x30 = AI.SYNC     — flush tile pipeline
 *   0x10 = AI.MAC.BF16 — multiply-accumulate (BF16)
 *
 * Calling convention: identical to riscv/dispatch.S (RISC-V PSABI LP64).
 *   a0 = vm, a1 = frame → a0 = GDPY_STEP_* result.
 *
 * Register assignment:
 *   s1 = vm, s2 = frame, s3 = opcode, s4 = PC
 */

/* Offsets shared with riscv/dispatch.S */
.set FRAME_CODE,       8
.set FRAME_PC,         16
.set FRAME_STACK,      48
.set FRAME_SP,         16432
.set FRAME_FASTLOCALS, 16440

.set CODE_BYTECODE,    48
.set CODE_CODELEN,     56
.set CODE_CONSTS,      64
.set CODE_NVARNAMES,   104

.set OBJ_TYPE,         0
.set OBJ_REFCOUNT,     4
.set OBJ_VAL,          32
.set OBJ_LIST_ITEMS,   32   /* v.list.items (pointer) */
.set OBJ_LIST_LEN,     40   /* v.list.len   (size_t)  */

.set VM_OP_FREQ,       56
.set VM_TOTAL_STEPS,   2104
.set VM_HAS_HETERIS_AI, 6288  /* bool has_heteris_ai */
.set VM_HETERIS_TILE_MASK, 6292  /* uint32_t tile_mask */

.set GDPY_T_LIST,      6

.set OP_LOAD_FAST,     0x00
.set OP_STORE_FAST,    0x01
.set OP_LOAD_CONST,    0x02
.set OP_POP_TOP,       0x40
.set OP_BINARY_ADD,    0x10
.set OP_RETURN_VALUE,  0x53
.set OP_HALT,          0xFF

.set STEP_CONTINUE,    0
.set STEP_RETURN,      1
.set STEP_HALT,        4

.set INSN_SIZE,        5

/* Heteris AI custom opcode marker (lower 32-bit word). */
.set HETERIS_AI_MARKER, 0x0000000B

	.text
	.globl	gdpy_step_heteris

#ifndef __APPLE__
	.type	gdpy_step_heteris, @function
#endif

/* ------------------------------------------------------------------------ */
gdpy_step_heteris:
	addi	sp, sp, -64
	sd	ra,  56(sp)
	sd	s1,  48(sp)
	sd	s2,  40(sp)
	sd	s3,  32(sp)
	sd	s4,  24(sp)
	sd	fp,  16(sp)
	addi	fp, sp, 64

	mv	s1, a0
	mv	s2, a1

	ld	s4, FRAME_PC(s2)
	ld	a2, FRAME_CODE(s2)
	ld	a3, CODE_BYTECODE(a2)
	ld	a4, CODE_CODELEN(a2)
	add	a4, a3, a4
	bgeu	s4, a4, .Lhalt

	lbu	s3, 0(s4)

	/*
	 * Heteris gradient-descent BEQ chain.
	 *
	 * Same ordering as riscv/dispatch.S with BINARY_ADD added before
	 * POP_TOP because the Heteris AI tiles make list addition hot.
	 */
	li	t0, OP_LOAD_FAST
	beq	s3, t0, .Lop_load_fast
	li	t0, OP_STORE_FAST
	beq	s3, t0, .Lop_store_fast
	li	t0, OP_LOAD_CONST
	beq	s3, t0, .Lop_load_const
	li	t0, OP_BINARY_ADD
	beq	s3, t0, .Lop_binary_add
	li	t0, OP_POP_TOP
	beq	s3, t0, .Lop_pop_top
	li	t0, OP_RETURN_VALUE
	beq	s3, t0, .Lop_return_value
	li	t0, OP_HALT
	beq	s3, t0, .Lhalt

	/* Cold path. */
	mv	a0, s1
	mv	a1, s2
	call	gdpy_step
	j	.Lepilogue

/* ==================================================================
 * LOAD_FAST, STORE_FAST, LOAD_CONST, POP_TOP, RETURN_VALUE
 * — identical to riscv/dispatch.S; included verbatim.
 * ================================================================== */

.Lop_load_fast:
	lw	a0, 1(s4)
	ld	a1, FRAME_CODE(s2)
	lw	a2, CODE_NVARNAMES(a1)
	bgeu	a0, a2, .Lcold_from_hot
	li	t0, FRAME_FASTLOCALS
	add	t0, s2, t0
	slli	t1, a0, 3
	add	t0, t0, t1
	ld	a2, 0(t0)
	beqz	a2, .Lcold_from_hot
	lw	t1, OBJ_REFCOUNT(a2)
	addi	t1, t1, 1
	sw	t1, OBJ_REFCOUNT(a2)
	lw	t1, FRAME_SP(s2)
	li	t2, FRAME_STACK
	add	t2, s2, t2
	slli	t3, t1, 3
	add	t2, t2, t3
	sd	a2, 0(t2)
	addi	t1, t1, 1
	sw	t1, FRAME_SP(s2)
	j	.Lprofile_and_advance

.Lcold_from_hot:
	mv	a0, s1
	mv	a1, s2
	call	gdpy_step
	j	.Lepilogue

.Lop_store_fast:
	lw	a0, 1(s4)
	lw	t0, FRAME_SP(s2)
	addi	t0, t0, -1
	sw	t0, FRAME_SP(s2)
	li	t1, FRAME_STACK
	add	t1, s2, t1
	slli	t2, t0, 3
	add	t1, t1, t2
	ld	a1, 0(t1)
	li	t1, FRAME_FASTLOCALS
	add	t1, s2, t1
	slli	t2, a0, 3
	add	t1, t1, t2
	ld	a2, 0(t1)
	sd	a1, 0(t1)
	beqz	a2, .Lstore_fast_done
	lw	t0, OBJ_REFCOUNT(a2)
	addi	t0, t0, -1
	sw	t0, OBJ_REFCOUNT(a2)
	bnez	t0, .Lstore_fast_done
	mv	a0, a2
	call	gdpy_obj_dealloc
.Lstore_fast_done:
	j	.Lprofile_and_advance

.Lop_load_const:
	lw	a0, 1(s4)
	ld	a1, FRAME_CODE(s2)
	ld	a2, CODE_CONSTS(a1)
	slli	t0, a0, 3
	add	a2, a2, t0
	ld	a2, 0(a2)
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
	j	.Lprofile_and_advance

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
	j	.Lprofile_and_advance

.Lop_return_value:
	j	.Lprofile_advance_return

/* ==================================================================
 * BINARY_ADD (0x10) — Heteris fast path for list element-wise add.
 *
 * If both TOS and TOS1 are LIST type AND AI tiles are available,
 * dispatch to the tile-accelerated list add (gdpy_heteris_list_add).
 * Otherwise fall to C via gdpy_step().
 * ================================================================== */
.Lop_binary_add:
	/* Check AI tile availability first (cheapest guard). */
	lb	t0, VM_HAS_HETERIS_AI(s1)
	beqz	t0, .Lbinary_add_cold

	/* Peek TOS and TOS1 without popping. */
	lw	t0, FRAME_SP(s2)
	addi	t1, t0, -1		/* sp-1 index (TOS) */
	addi	t2, t0, -2		/* sp-2 index (TOS1) */
	li	t3, FRAME_STACK
	add	t3, s2, t3
	slli	t4, t1, 3
	add	t4, t3, t4
	ld	a0, 0(t4)		/* TOS = b */
	slli	t4, t2, 3
	add	t4, t3, t4
	ld	a1, 0(t4)		/* TOS1 = a */

	/* Check both are LIST type. */
	lw	t4, OBJ_TYPE(a0)
	li	t5, GDPY_T_LIST
	bne	t4, t5, .Lbinary_add_cold
	lw	t4, OBJ_TYPE(a1)
	bne	t4, t5, .Lbinary_add_cold

	/* List + List → tile-accelerated path.
	 * gdpy_heteris_list_add(vm, a, b) defined in heteris/ops.S.   */
	mv	a2, a0			/* b */
	mv	a0, s1			/* vm */
	/* a1 already = a */
	call	gdpy_heteris_list_add	/* returns new list obj in a0 */
	beqz	a0, .Lbinary_add_cold	/* NULL → fall to C */

	/* Replace TOS and TOS1 with result. */
	lw	t0, FRAME_SP(s2)
	addi	t0, t0, -1		/* sp-1 (TOS → replace with result) */
	li	t1, FRAME_STACK
	add	t1, s2, t1
	slli	t2, t0, 3
	add	t1, t1, t2
	/* DECREF old TOS (b). */
	ld	t3, 0(t1)
	lw	t4, OBJ_REFCOUNT(t3)
	addi	t4, t4, -1
	sw	t4, OBJ_REFCOUNT(t3)
	bnez	t4, .Lba_dealloc_b_done
	sd	a0, 0(t1)		/* temporarily store result before call */
	mv	a0, t3
	call	gdpy_obj_dealloc
	/* Restore result from stack slot. */
	lw	t0, FRAME_SP(s2)
	addi	t0, t0, -1
	li	t1, FRAME_STACK
	add	t1, s2, t1
	slli	t2, t0, 3
	add	t1, t1, t2
	ld	s3, 0(t1)		/* s3 temporarily holds result — NOTE: s3 = opcode normally */
	j	.Lba_decref_a

.Lba_dealloc_b_done:
	/* s3 still = opcode; save result somewhere else. */
	mv	t6, a0			/* t6 = result */
	j	.Lba_store_result

.Lba_decref_a:
	/* After dealloc_b: result is in s3 (overloaded!), need TOS1. */
	/* This is getting complex; simplify by storing to stack first. */
	mv	t6, s3			/* t6 = result */
	li	s3, OP_BINARY_ADD	/* restore opcode register */

.Lba_store_result:
	lw	t0, FRAME_SP(s2)
	addi	t0, t0, -2		/* sp-2 index (TOS1) */
	li	t1, FRAME_STACK
	add	t1, s2, t1
	slli	t2, t0, 3
	add	t1, t1, t2
	ld	a0, 0(t1)		/* a = TOS1 */
	/* DECREF a. */
	lw	t4, OBJ_REFCOUNT(a0)
	addi	t4, t4, -1
	sw	t4, OBJ_REFCOUNT(a0)
	bnez	t4, .Lba_store_final
	call	gdpy_obj_dealloc

.Lba_store_final:
	/* Place result at TOS1, sp--. */
	lw	t0, FRAME_SP(s2)
	addi	t0, t0, -1		/* new sp = sp-1 */
	sw	t0, FRAME_SP(s2)
	addi	t0, t0, -1		/* index of new TOS = sp-2 */
	li	t1, FRAME_STACK
	add	t1, s2, t1
	slli	t2, t0, 3
	add	t1, t1, t2
	sd	t6, 0(t1)		/* stack[new_sp-1] = result */
	j	.Lprofile_and_advance

.Lbinary_add_cold:
	mv	a0, s1
	mv	a1, s2
	call	gdpy_step
	j	.Lepilogue

/* ---- Common profile update + PC advance -------------------------------- */
.Lprofile_and_advance:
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

.Lprofile_advance_return:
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

.Lhalt:
	li	a0, STEP_HALT

.Lepilogue:
	ld	fp,  16(sp)
	ld	s4,  24(sp)
	ld	s3,  32(sp)
	ld	s2,  40(sp)
	ld	s1,  48(sp)
	ld	ra,  56(sp)
	addi	sp, sp, 64
	ret

#ifndef __APPLE__
	.size	gdpy_step_heteris, .-gdpy_step_heteris
#endif
