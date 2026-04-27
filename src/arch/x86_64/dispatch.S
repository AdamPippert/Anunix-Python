/*
 * dispatch.S — x86_64 gradient-descent dispatch loop for GDPy.
 *
 * Implements gdpy_step_x86_64(vm, frame): the hot-path opcode dispatch
 * using the "bash if statement" model — a CMP+Jcc chain ordered by
 * observed execution frequency (the gradient descent ordering).
 *
 * This function handles one instruction per call.  The hot opcodes are
 * inlined here; everything else falls through to the C gdpy_step().
 *
 * Calling convention: System V AMD64
 *   in:  %rdi = struct gdpy_vm *vm
 *        %rsi = struct gdpy_frame *frame
 *   out: %eax = GDPY_STEP_* result code
 *
 * Register assignment for the body:
 *   %rbx = vm  (callee-saved)
 *   %r12 = frame  (callee-saved)
 *   %r14 = current PC  (callee-saved, loaded once per call)
 *   %r15 = opcode byte  (callee-saved)
 *
 * Struct offsets — must match include/gdpy/vm.h and object.h exactly.
 * Recompute with: gcc -c -xc - <<< '#include "gdpy/vm.h"' && pahole a.out
 */

/* ---- struct gdpy_frame offsets ---------------------------------------- */
.set FRAME_CODE,       8
.set FRAME_PC,         16
.set FRAME_STACK,      48       /* stack[0] at this offset */
.set FRAME_SP,         16432    /* int sp */
.set FRAME_FASTLOCALS, 16440    /* fastlocals[0] */

/* ---- struct gdpy_code offsets ----------------------------------------- */
.set CODE_BYTECODE,    48       /* uint8_t *code */
.set CODE_CODELEN,     56       /* size_t codelen */
.set CODE_CONSTS,      64       /* struct gdpy_obj **consts */
.set CODE_NVARNAMES,   104      /* int nvarnames */

/* ---- struct gdpy_obj offsets ------------------------------------------ */
.set OBJ_TYPE,         0        /* gdpy_type_tag_t (int) */
.set OBJ_REFCOUNT,     4        /* uint32_t */
.set OBJ_OPS,          8        /* struct gdpy_type_ops * */
.set OBJ_VAL,          32       /* union v (v.i = int64, v.f = double, …) */

/* ---- struct gdpy_vm offsets ------------------------------------------- */
.set VM_OP_FREQ,       56       /* uint64_t op_freq[256] */
.set VM_TOTAL_STEPS,   2104     /* uint64_t total_steps */

/* ---- GDPy opcodes (ordered by expected dispatch frequency) ------------- */
.set OP_LOAD_FAST,     0x00
.set OP_STORE_FAST,    0x01
.set OP_LOAD_CONST,    0x02
.set OP_LOAD_GLOBAL,   0x03
.set OP_POP_TOP,       0x40
.set OP_RETURN_VALUE,  0x53
.set OP_HALT,          0xFF

/* ---- Step result codes ------------------------------------------------- */
.set STEP_CONTINUE,    0
.set STEP_RETURN,      1
.set STEP_HALT,        4

/* ---- Instruction size -------------------------------------------------- */
.set INSN_SIZE,        5        /* 1-byte opcode + 4-byte LE arg */

/*
 * SYM — cross-platform C symbol naming.
 * Mach-O (macOS) prepends '_' to all C-ABI symbols; ELF (Linux) does not.
 * Use SYM(name) for every .globl directive, label definition, and external
 * call/jump target so the assembler emits the correct name for the target ABI.
 */
#ifdef __APPLE__
# define SYM(name)  _##name
#else
# define SYM(name)  name
#endif

	.text
	.globl	SYM(gdpy_step_x86_64)

#ifndef __APPLE__
	.type	gdpy_step_x86_64, @function
#endif

/* ------------------------------------------------------------------------ */
/* gdpy_step_x86_64 — execute one bytecode instruction (the gradient step). */
/* ------------------------------------------------------------------------ */
SYM(gdpy_step_x86_64):
	/* Prologue: save callee-saved registers.
	 * After these 5 pushes (+ return address = 6 × 8 = 48 bytes),
	 * %rsp is 16-byte aligned — required before any nested call.  */
	pushq	%rbp
	movq	%rsp, %rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r14
	pushq	%r15

	movq	%rdi, %rbx		/* vm */
	movq	%rsi, %r12		/* frame */

	/* Load and bounds-check PC. */
	movq	FRAME_PC(%r12), %r14	/* pc */
	movq	FRAME_CODE(%r12), %rax	/* frame->code */
	movq	CODE_BYTECODE(%rax), %rcx	/* code->code */
	movq	CODE_CODELEN(%rax), %rdx	/* code->codelen */
	addq	%rcx, %rdx		/* end = code->code + codelen */
	cmpq	%rdx, %r14		/* pc >= end? */
	jae	.Lhalt			/* yes → HALT */

	/* Fetch opcode byte (zero-extended to 64-bit for SIB addressing). */
	movzbq	(%r14), %r15		/* opcode */

	/*
	 * The gradient-descent ordered CMP chain.
	 *
	 * This is the "bash if statement" model in x86_64 assembly.
	 * Each cmpb+je pair is one test.  Opcodes are ordered by expected
	 * execution frequency so the most common ones match earliest,
	 * minimising the average number of comparisons per step.
	 *
	 * After GDPY_GD_WARMUP_STEPS steps, gdpy_gd_resort() re-orders the
	 * C if-chain in gradient.c; the assembly here represents the static
	 * prior based on typical Python workloads.
	 */
	cmpb	$OP_LOAD_FAST,    %r15b
	je	.Lop_load_fast
	cmpb	$OP_STORE_FAST,   %r15b
	je	.Lop_store_fast
	cmpb	$OP_LOAD_CONST,   %r15b
	je	.Lop_load_const
	cmpb	$OP_POP_TOP,      %r15b
	je	.Lop_pop_top
	cmpb	$OP_RETURN_VALUE, %r15b
	je	.Lop_return_value
	cmpb	$OP_HALT,         %r15b
	je	.Lhalt

	/* ---- Cold fallback: call the C dispatch for everything else ------ */
	/* frame->pc has NOT been modified — gdpy_step() re-reads it and
	 * advances it itself, so there is no double-advance.              */
.Lcold_fallback:
	movq	%rbx, %rdi
	movq	%r12, %rsi
	call	SYM(gdpy_step)		/* C does profile update + dispatch */
	/* Return value in %eax; skip our own PC update. */
	jmp	.Lepilogue

/* ==================================================================
 * LOAD_FAST (0x00) — push fastlocals[arg] onto the value stack.
 * Fast path: slot is non-NULL and arg is in range.
 * ================================================================== */
.Lop_load_fast:
	/* Read 4-byte LE argument from PC+1. */
	movl	1(%r14), %eax		/* arg (zero-extended to %rax) */

	/* Bounds check: arg < code->nvarnames. */
	movq	FRAME_CODE(%r12), %rcx
	movl	CODE_NVARNAMES(%rcx), %r8d
	cmpl	%r8d, %eax
	jae	.Lcold_fallback		/* out of range → C error path */

	/* Load fastlocals[arg]. */
	movq	FRAME_FASTLOCALS(%r12,%rax,8), %rdx
	testq	%rdx, %rdx
	jz	.Lcold_fallback		/* NULL → UnboundLocalError in C */

	/* INCREF: stack gets an owned reference. */
	incl	OBJ_REFCOUNT(%rdx)

	/* stack[sp] = value; sp++. */
	movl	FRAME_SP(%r12), %ecx	/* sp (zero-extended to %rcx) */
	movq	%rdx, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)

	/* Update gradient profile and advance PC. */
	incq	VM_OP_FREQ(%rbx,%r15,8)
	incq	VM_TOTAL_STEPS(%rbx)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)

	xorl	%eax, %eax		/* STEP_CONTINUE */
	jmp	.Lepilogue

/* ==================================================================
 * STORE_FAST (0x01) — pop TOS and store into fastlocals[arg].
 * Reference is transferred (no net INCREF), old value is DECREF'd.
 * ================================================================== */
.Lop_store_fast:
	movl	1(%r14), %r13d		/* arg — keep in callee-saved %r13 */

	/* Pop TOS: sp--; tos = stack[sp] (reference transfer — no DECREF). */
	movl	FRAME_SP(%r12), %eax
	subl	$1, %eax
	movq	FRAME_STACK(%r12,%rax,8), %rsi	/* TOS (new value) */
	movl	%eax, FRAME_SP(%r12)

	/* DECREF old fastlocals[arg]; store new value. */
	movq	FRAME_FASTLOCALS(%r12,%r13,8), %rcx	/* old */
	/* Store new value FIRST so the slot is never dangling. */
	movq	%rsi, FRAME_FASTLOCALS(%r12,%r13,8)

	testq	%rcx, %rcx
	jz	.Lstore_fast_done
	subl	$1, OBJ_REFCOUNT(%rcx)
	jnz	.Lstore_fast_done
	/* Refcount hit 0 — dealloc. Stack is 16-byte aligned here. */
	movq	%rcx, %rdi
	call	SYM(gdpy_obj_dealloc)

.Lstore_fast_done:
	incq	VM_OP_FREQ(%rbx,%r15,8)
	incq	VM_TOTAL_STEPS(%rbx)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	xorl	%eax, %eax
	jmp	.Lepilogue

/* ==================================================================
 * LOAD_CONST (0x02) — push code->consts[arg] onto the value stack.
 * ================================================================== */
.Lop_load_const:
	movl	1(%r14), %eax		/* arg */
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_CONSTS(%rcx), %rdx	/* consts array */
	movq	(%rdx,%rax,8), %rsi	/* consts[arg] */
	testq	%rsi, %rsi
	jz	.Lcold_fallback		/* NULL const (should not happen) */

	incl	OBJ_REFCOUNT(%rsi)

	movl	FRAME_SP(%r12), %ecx
	movq	%rsi, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)

	incq	VM_OP_FREQ(%rbx,%r15,8)
	incq	VM_TOTAL_STEPS(%rbx)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	xorl	%eax, %eax
	jmp	.Lepilogue

/* ==================================================================
 * POP_TOP (0x40) — pop and DECREF TOS.
 * ================================================================== */
.Lop_pop_top:
	movl	FRAME_SP(%r12), %eax
	subl	$1, %eax
	movq	FRAME_STACK(%r12,%rax,8), %rcx	/* TOS */
	movl	%eax, FRAME_SP(%r12)

	testq	%rcx, %rcx
	jz	.Lpop_top_done
	subl	$1, OBJ_REFCOUNT(%rcx)
	jnz	.Lpop_top_done
	movq	%rcx, %rdi
	call	SYM(gdpy_obj_dealloc)

.Lpop_top_done:
	incq	VM_OP_FREQ(%rbx,%r15,8)
	incq	VM_TOTAL_STEPS(%rbx)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	xorl	%eax, %eax
	jmp	.Lepilogue

/* ==================================================================
 * RETURN_VALUE (0x53) — signal return to the eval loop.
 * The return value is left on the stack; gdpy_eval() pops it.
 * ================================================================== */
.Lop_return_value:
	incq	VM_OP_FREQ(%rbx,%r15,8)
	incq	VM_TOTAL_STEPS(%rbx)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	movl	$STEP_RETURN, %eax
	jmp	.Lepilogue

/* ==================================================================
 * HALT (0xFF) — terminate execution.
 * ================================================================== */
.Lhalt:
	movl	$STEP_HALT, %eax
	/* Fall through to epilogue (no PC advance for HALT). */

/* ---- Epilogue --------------------------------------------------------- */
.Lepilogue:
	popq	%r15
	popq	%r14
	popq	%r12
	popq	%rbx
	popq	%rbp
	ret


#ifndef __APPLE__
	.size	gdpy_step_x86_64, .-gdpy_step_x86_64
#endif
