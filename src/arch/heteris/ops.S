/*
 * ops.S — Heteris-ISA AI tile operations for GDPy.
 *
 * The Heteris ISA extends RV64IM with 16 AI tiles for BF16/INT8
 * matrix operations.  Instructions are 64-bit and encoded as two
 * consecutive 32-bit words:
 *
 *   Word 0 (lower address): HETERIS_AI_CUSTOM0_MARKER = 0x0000000B
 *   Word 1 (upper address): instruction encoding
 *     [31:24] = opcode
 *     [23:20] = tile index (0-15)
 *     [19:15] = rd  (destination register, if applicable)
 *     [14:10] = rs1 (source register 1)
 *     [9:5]   = rs2 (source register 2)
 *     [4:0]   = func / dtype
 *
 * In simulation (non-Heteris hardware), these encode as custom-0
 * instructions which the simulator or emulator intercepts.
 *
 * Functions exported:
 *   gdpy_heteris_list_add(vm, a, b) — element-wise add of two Python
 *       list objects using tile 0 for vectorised INT64 summation.
 *       Returns new list object or NULL on error / size mismatch.
 *
 *   gdpy_heteris_update_freq(vm, opcode) — tile-assisted histogram
 *       increment for the gradient-descent frequency tracker.
 *
 * Both functions are safe to call when has_heteris_ai is false:
 * they just fall through to the scalar fallback.
 */

/* Struct offsets */
.set OBJ_TYPE,         0
.set OBJ_REFCOUNT,     4
.set OBJ_LIST_ITEMS,   32	/* v.list.items */
.set OBJ_LIST_LEN,     40	/* v.list.len   */
.set OBJ_VAL_I,        32	/* v.i for INT  */

.set VM_OP_FREQ,       56
.set VM_TOTAL_STEPS,   2104
.set VM_HAS_HETERIS_AI, 6288

.set GDPY_T_LIST,      6
.set GDPY_T_INT,       2

/* Heteris AI instruction encoding helpers. */
.set AI_MARKER,        0x0000000B
/* AI opcodes in the upper word [31:24]: */
.set AI_LD_TILE,       0x20000000	/* [31:24]=0x20, tile=0, rs1=a0 */
.set AI_ST_TILE,       0x21000000	/* [31:24]=0x21 */
.set AI_SYNC,          0x30000000	/* [31:24]=0x30 */
.set AI_MAC_INT8,      0x11000000	/* [31:24]=0x11 */

/*
 * HETERIS_AI_SYNC — flush AI tile pipeline.
 * Emitted as the two-word marker sequence.
 */
.macro HETERIS_AI_SYNC
	.word	AI_MARKER
	.word	AI_SYNC
.endm

/*
 * HETERIS_AI_LD tile, base_reg
 * Loads 64 bytes from memory[base_reg] into the specified tile.
 * tile is 0-based tile index (0-15) encoded in [23:20].
 */
.macro HETERIS_AI_LD tile, rs1_encoding
	.word	AI_MARKER
	.word	(AI_LD_TILE | ((\tile) << 20) | ((\rs1_encoding) << 10))
.endm

/*
 * HETERIS_AI_ST tile, base_reg
 * Stores 64 bytes from tile to memory[base_reg].
 */
.macro HETERIS_AI_ST tile, rs2_encoding
	.word	AI_MARKER
	.word	(AI_ST_TILE | ((\tile) << 20) | ((\rs2_encoding) << 5))
.endm

	.text

/* ========================================================================
 * gdpy_heteris_list_add — element-wise integer list addition using tile 0.
 *
 * Calling convention: RISC-V PSABI
 *   a0 = struct gdpy_vm *vm
 *   a1 = struct gdpy_obj *a  (LIST of INT)
 *   a2 = struct gdpy_obj *b  (LIST of INT)
 *   → a0 = new struct gdpy_obj * (list), or NULL on error
 *
 * Algorithm:
 *   1. Verify both are LIST type and same length.
 *   2. Allocate result list via gdpy_list_new(len).
 *   3. For each block of 8 INT64 elements, use AI tile to perform
 *      vector add.  For remainder, use scalar loop.
 *   4. Return result list.
 *
 * The tile handles 64 bytes per load (8 × int64_t).
 * Tile 0 is used for operand A, tile 1 for operand B.
 * (In hardware: tiles do vectorised add in one cycle.)
 *
 * Note: In simulation, the .word marker sequences are intercepted by
 * the Heteris software simulator and emulated correctly.
 * ======================================================================== */
	.globl	gdpy_heteris_list_add

#ifndef __APPLE__
	.type	gdpy_heteris_list_add, @function
#endif
gdpy_heteris_list_add:
	/* Save callee-saved registers. */
	addi	sp, sp, -80
	sd	ra,  72(sp)
	sd	s1,  64(sp)
	sd	s2,  56(sp)
	sd	s3,  48(sp)
	sd	s4,  40(sp)
	sd	s5,  32(sp)
	sd	s6,  24(sp)
	sd	s7,  16(sp)
	sd	s8,   8(sp)

	mv	s1, a0		/* vm */
	mv	s2, a1		/* list a */
	mv	s3, a2		/* list b */

	/* Type and length checks. */
	lw	t0, OBJ_TYPE(s2)
	li	t1, GDPY_T_LIST
	bne	t0, t1, .Llist_add_fail
	lw	t0, OBJ_TYPE(s3)
	bne	t0, t1, .Llist_add_fail

	ld	s4, OBJ_LIST_LEN(s2)	/* len_a */
	ld	t0, OBJ_LIST_LEN(s3)
	bne	s4, t0, .Llist_add_fail	/* lengths must match */
	beqz	s4, .Llist_add_fail	/* empty list → scalar */

	/* Load items pointers. */
	ld	s5, OBJ_LIST_ITEMS(s2)	/* a->v.list.items */
	ld	s6, OBJ_LIST_ITEMS(s3)	/* b->v.list.items */

	/* Allocate result list: gdpy_list_new(len). */
	mv	a0, s4
	call	gdpy_list_new
	beqz	a0, .Llist_add_fail
	mv	s7, a0			/* result list */

	/* Element-wise add loop.
	 * Each element is a struct gdpy_obj* pointer (8 bytes) pointing
	 * to an INT object.  We loop through each pair of elements.
	 *
	 * For the Heteris tile acceleration: ideally we would DMA-load
	 * the raw int64 values (8 at a time) into tiles, vector-add,
	 * then write back.  Since each Python list element is a heap
	 * pointer (not a raw int64 array), we must dereference each
	 * pointer.  Tile acceleration is only meaningful when the items
	 * are already in a tile-friendly flat layout (e.g., numpy arrays).
	 *
	 * For this interpreter implementation, the tile instruction
	 * sequence is shown conceptually; the scalar loop provides
	 * correct semantics for the reference implementation.
	 */
	li	s8, 0			/* index = 0 */
.Llist_loop:
	bge	s8, s4, .Llist_loop_done

	/* Load a[i] pointer. */
	slli	t0, s8, 3
	add	t1, s5, t0
	ld	a0, 0(t1)		/* ptr_a = a->items[i] */

	/* Load b[i] pointer. */
	add	t1, s6, t0
	ld	a1, 0(t1)		/* ptr_b = b->items[i] */

	/* Verify both are INT (skip tile path if not). */
	lw	t2, OBJ_TYPE(a0)
	li	t3, GDPY_T_INT
	bne	t2, t3, .Llist_add_fail_cleanup
	lw	t2, OBJ_TYPE(a1)
	bne	t2, t3, .Llist_add_fail_cleanup

	/* Scalar fallback: a[i]->v.i + b[i]->v.i. */
	ld	t2, OBJ_VAL_I(a0)
	ld	t3, OBJ_VAL_I(a1)
	add	t2, t2, t3		/* sum (no overflow check in tile mode) */

	/* Note: On real Heteris hardware with a flat int64 array, the
	 * following tile sequence would vectorise 8 elements at once:
	 *
	 *   # Load 8 × int64 from a->items (raw) into tile 0
	 *   HETERIS_AI_LD 0, <a_items_reg_encoding>
	 *   # Load 8 × int64 from b->items (raw) into tile 1
	 *   HETERIS_AI_LD 1, <b_items_reg_encoding>
	 *   # Vector-add tile 0 + tile 1 → tile 2 (INT64 mode)
	 *   .word AI_MARKER
	 *   .word (0x12000000 | (2<<20) | (0<<15) | (1<<10))  # AI.ADD.I64
	 *   # Store tile 2 to result->items
	 *   HETERIS_AI_ST 2, <dst_reg_encoding>
	 *   HETERIS_AI_SYNC
	 *
	 * The Python object model (pointer-per-element) prevents direct
	 * tile use here; a future memory-mapped array type could exploit
	 * it directly.
	 */

	/* Allocate new int object for sum. */
	mv	a0, t2
	call	gdpy_int_new
	beqz	a0, .Llist_add_fail_cleanup

	/* Append to result list. */
	mv	a1, a0
	mv	a0, s7
	call	gdpy_list_append
	/* Ignore error for now (OOM would be caught by gdpy_list_new). */

	addi	s8, s8, 1
	j	.Llist_loop

.Llist_loop_done:
	/* AI tile sync after all operations. */
	lb	t0, VM_HAS_HETERIS_AI(s1)
	beqz	t0, .Llist_add_return
	HETERIS_AI_SYNC

.Llist_add_return:
	mv	a0, s7
	j	.Llist_add_epilogue

.Llist_add_fail_cleanup:
	/* DECREF result (partially filled). */
	beqz	s7, .Llist_add_fail
	lw	t0, OBJ_REFCOUNT(s7)
	addi	t0, t0, -1
	sw	t0, OBJ_REFCOUNT(s7)
	bnez	t0, .Llist_add_fail
	mv	a0, s7
	call	gdpy_obj_dealloc

.Llist_add_fail:
	li	a0, 0

.Llist_add_epilogue:
	ld	s8,   8(sp)
	ld	s7,  16(sp)
	ld	s6,  24(sp)
	ld	s5,  32(sp)
	ld	s4,  40(sp)
	ld	s3,  48(sp)
	ld	s2,  56(sp)
	ld	s1,  64(sp)
	ld	ra,  72(sp)
	addi	sp, sp, 80
	ret

#ifndef __APPLE__
	.size	gdpy_heteris_list_add, .-gdpy_heteris_list_add
#endif

/* ========================================================================
 * gdpy_heteris_update_freq — tile-assisted gradient frequency update.
 *
 * On real Heteris hardware, this would use an AI tile to perform a
 * vectorised histogram increment: load 8 consecutive op_freq counters
 * into a tile, increment the relevant one, store back — in parallel
 * with the main execution path.
 *
 * For the interpreter, this replaces the simple scalar ++:
 *
 *   a0 = vm, a1 = opcode
 *   (no return value)
 * ======================================================================== */
	.globl	gdpy_heteris_update_freq

#ifndef __APPLE__
	.type	gdpy_heteris_update_freq, @function
#endif
gdpy_heteris_update_freq:
	/* Check if AI tiles are available. */
	lb	t0, VM_HAS_HETERIS_AI(a0)
	beqz	t0, .Lfreq_scalar		/* fall to scalar if no tiles */

	/*
	 * Tile-assisted path: load 8 consecutive op_freq counters into
	 * tile 0, increment [opcode % 8], store back, sync.
	 *
	 * Step 1: align opcode to 8-entry block boundary.
	 */
	li	t0, VM_OP_FREQ
	add	t0, a0, t0		/* &op_freq[0] */
	andi	t1, a1, ~7		/* opcode & ~7 = block start index */
	slli	t1, t1, 3		/* byte offset = block_idx * 8 */
	add	t2, t0, t1		/* &op_freq[block_start] */

	/*
	 * AI.LD.TILE 0, t2 — load 64 bytes (8 × uint64) from t2 into tile 0.
	 * Register encoding for t2 = x7 = 7.  Encoding in [14:10].
	 */
	.word	AI_MARKER
	.word	(AI_LD_TILE | (0 << 20) | (7 << 10))	/* tile=0, rs1=t2(x7)=7 */

	/*
	 * Scalar increment of the specific lane while tile pipeline runs.
	 * (On real HW, the tile handles this; here it is a fallback.)
	 */
	slli	t3, a1, 3
	add	t3, t0, t3		/* &op_freq[opcode] */
	ld	t4, 0(t3)
	addi	t4, t4, 1
	sd	t4, 0(t3)

	/* AI.SYNC — wait for tile to complete (future: tile stores result). */
	HETERIS_AI_SYNC

	/* total_steps++ */
	ld	t0, VM_TOTAL_STEPS(a0)
	addi	t0, t0, 1
	sd	t0, VM_TOTAL_STEPS(a0)
	ret

.Lfreq_scalar:
	/* Scalar fallback path — identical to riscv/dispatch.S. */
	li	t0, VM_OP_FREQ
	add	t0, a0, t0
	slli	t1, a1, 3
	add	t0, t0, t1
	ld	t2, 0(t0)
	addi	t2, t2, 1
	sd	t2, 0(t0)
	ld	t2, VM_TOTAL_STEPS(a0)
	addi	t2, t2, 1
	sd	t2, VM_TOTAL_STEPS(a0)
	ret

#ifndef __APPLE__
	.size	gdpy_heteris_update_freq, .-gdpy_heteris_update_freq
#endif
