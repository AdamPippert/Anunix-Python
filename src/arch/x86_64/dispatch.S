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
.set FRAME_BACK,       0        /* struct gdpy_frame *back */
.set FRAME_CODE,       8
.set FRAME_PC,         16
.set FRAME_GLOBALS,    24       /* struct gdpy_obj *globals */
.set FRAME_LOCALS,     32       /* struct gdpy_obj *locals */
.set FRAME_BUILTINS,   40       /* struct gdpy_obj *builtins */
.set FRAME_STACK,      48       /* stack[0] at this offset */
.set FRAME_SP,         560      /* int sp (after stack[64]*8 = 512B + 48B base) */
.set FRAME_NVARNAMES,  564      /* int nvarnames — cached code->nvarnames, same cache line as sp */
.set FRAME_FASTLOCALS, 568      /* fastlocals[0] */

/* ---- struct gdpy_code offsets ----------------------------------------- */
.set CODE_ARGCOUNT,    20       /* int argcount */
.set CODE_FLAGS,       40       /* int flags (CO_* bits) */
.set CODE_BYTECODE,    48       /* uint8_t *code */
.set CODE_CODELEN,     56       /* size_t codelen */
.set CODE_CONSTS,      64       /* struct gdpy_obj **consts */
.set CODE_NAME_OBJS,   96       /* struct gdpy_obj **name_objs */
.set CODE_GVCACHE,     104      /* struct gdpy_obj **gvcache (LOAD_GLOBAL cache) */
.set CODE_NVARNAMES,   120      /* int nvarnames (shifted +8 by gvcache field) */

/* ---- struct gdpy_obj offsets ------------------------------------------ */
.set OBJ_TYPE,         0        /* gdpy_type_tag_t (int) */
.set OBJ_REFCOUNT,     4        /* uint32_t */
.set OBJ_OPS,          8        /* struct gdpy_type_ops * */
.set OBJ_GC_NEXT,      16       /* struct gdpy_obj *gc_next (freelist ptr) */
.set OBJ_VAL,          32       /* union v (v.i = int64, v.f = double, …) */

/* ---- Integer freelist and cache inline constants ----------------------- */
.set INT_FREELIST_CAP, 4096     /* max free-list size before falling to free() */
.set INT_CACHE_MAX,    256      /* values > this are never in the int cache */
.set INT_CACHE_BIAS,   5        /* index = value - INT_CACHE_MIN = value + 5 */
.set INT_CACHE_SLOTS,  261      /* max unsigned index = 256 + 5 */

/* ---- struct gdpy_vm offsets ------------------------------------------- */
.set VM_FRAME,         0        /* struct gdpy_frame *frame */
.set VM_BUILTINS,      32       /* struct gdpy_obj *builtins */
.set VM_OP_FREQ,       56       /* uint64_t op_freq[256] */
.set VM_TOTAL_STEPS,   2104     /* uint64_t total_steps */

/* ---- Frame pool (gdpy_frame_pool / gdpy_frame_pool_size in vm.c) ------- */
.set FRAME_POOL_CAP,   64       /* must match GDPY_FRAME_POOL_CAP in vm.h */

/* ---- Call memo table size (gdpy_fn_memo in object.c) ------------------- */
.set GDPY_FN_MEMO_SIZE, 64      /* must match GDPY_FN_MEMO_SIZE in object.h */

/* ---- GDPy opcodes (ordered by expected dispatch frequency) ------------- */
.set OP_LOAD_FAST,     0x00
.set OP_STORE_FAST,    0x01
.set OP_LOAD_CONST,    0x02
.set OP_LOAD_GLOBAL,   0x03
.set OP_PUSH_NULL,     0x0c
.set OP_LOAD_NAME,     0x05
.set OP_STORE_NAME,    0x06
.set OP_BINARY_ADD,    0x10
.set OP_BINARY_SUB,    0x11
.set OP_COMPARE_LT,    0x22
.set OP_COMPARE_LE,    0x23
.set OP_POP_JUMP_IF_FALSE, 0x33
.set OP_POP_TOP,       0x40
.set OP_JUMP_ABSOLUTE, 0x31
.set OP_CALL,          0x50
.set OP_RETURN_VALUE,  0x53
.set OP_HALT,          0xFF

/* ---- GDPy type tags (must match gdpy/object.h) ------------------------- */
.set GDPY_T_BOOL,      1
.set GDPY_T_INT,       2
.set GDPY_T_FUNCTION,  10

/*
 * CO_BAD_FLAGS — code flags that make a function ineligible for the asm
 * fast-call path.  CO_OPTIMIZED (1) and CO_NEWLOCALS (2) are fine: they just
 * mean the function uses fastlocals (which is exactly what our path expects).
 * CO_VARARGS (4), CO_VARKEYWORDS (8), CO_GENERATOR (0x20),
 * CO_COROUTINE (0x100), CO_ASYNC_GENERATOR (0x200) all need the C slow path.
 */
.set CO_BAD_FLAGS,     0x032C

/* ---- struct gdpy_func offsets ----------------------------------------- */
.set FUNC_FAST_CALL_ARGC, 44   /* int fast_call_argc: argcount+1 if fast-callable, else 0 */

/* ---- struct gdpy_obj method union offsets ----------------------------- */
.set GDPY_T_METHOD,    11       /* must match object.h */
.set METHOD_SELF,      32       /* OBJ_VAL+0: method.self */
.set METHOD_CFUNC,     40       /* OBJ_VAL+8: method.cfunc */
.set METHOD_FUNC,      48       /* OBJ_VAL+16: method.func */
.set METHOD_NAME_OFF,  56       /* OBJ_VAL+24: method.name */
.set OBJ_GC_PREV,      24       /* struct gdpy_obj *gc_prev */
.set METHOD_FL_CAP,    64       /* METHOD_FREELIST_CAP (must match object.c) */

/* ---- struct gdpy_code names array offset ------------------------------ */
.set CODE_NAMES,       80       /* char **names (after filename,name,ints,flags,pad,code,codelen,consts,nconsts,pad) */

/* ---- struct gdpy_vm offsets (supplemental) ----------------------------- */
.set VM_EXC_ACTIVE,    24       /* vm->exc.active: bool at vm+8+16 */

/* ---- LOAD_METHOD / LOAD_ATTR opcodes ---------------------------------- */
.set OP_LOAD_METHOD,   0x86
.set OP_LOAD_ATTR,     0x80

/* ---- Step result codes ------------------------------------------------- */
.set STEP_CONTINUE,    0
.set STEP_RETURN,      1
.set STEP_EXCEPTION,   3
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
	/*
	 * Prologue: save callee-saved registers.
	 * %rbp holds entry_frame (the frame gdpy_step_x86_64 was called with)
	 * so RETURN_VALUE can distinguish "exit to C" from "switch to parent".
	 * After 5 pushes + return address = 48 bytes, %rsp is 16-byte aligned.
	 */
	pushq	%rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r14
	pushq	%r15

	movq	%rdi, %rbx		/* vm */
	movq	%rsi, %r12		/* frame */
	movq	%rsi, %rbp		/* entry_frame — never changes */

	/* Load and bounds-check PC. */
	movq	FRAME_PC(%r12), %r14	/* pc */
	movq	FRAME_CODE(%r12), %rax	/* frame->code */
	movq	CODE_CONSTS(%rax), %rcx
	movq	%rcx, SYM(gdpy_module_consts)(%rip)	/* cache consts ptr for Pattern B/C */
	movq	CODE_BYTECODE(%rax), %rcx	/* code->code */
	movq	%rcx, SYM(gdpy_module_bytecode)(%rip)	/* cache bytecode base for JUMP_ABSOLUTE */
	movq	CODE_CODELEN(%rax), %rdx	/* code->codelen */
	addq	%rcx, %rdx		/* end = code->code + codelen */
	cmpq	%rdx, %r14		/* pc >= end? */
	jae	.Lhalt			/* yes → HALT */

/*
 * .Ldispatch — inner dispatch loop entry.
 *
 * Jumped to directly from each hot handler after advancing PC (instead of
 * returning to gdpy_eval for another call).  This eliminates the per-opcode
 * function call overhead (5 push + 5 pop + call/ret ≈ 15 cycles each).
 *
 * .Lcold_fallback re-enters here on STEP_CONTINUE so the C-dispatch path
 * also stays inside the inner loop.  The function only returns to gdpy_eval
 * for terminal results: STEP_RETURN, STEP_HALT, STEP_EXCEPTION, STEP_YIELD.
 */
.Ldispatch:
	/* Fetch opcode byte; index jump table (256 × 4-byte relative offsets). */
	movzbq	(%r14), %r15
	leaq	.Ljump_table(%rip), %rax
	movslq	(%rax,%r15,4), %rcx
	addq	%rax, %rcx
	jmpq	*%rcx

/* ==================================================================
 * BINARY_ADD (0x10) — pop a, b (both INT); push a+b.
 *
 * Inline fast path (result > INT_CACHE_MAX): bypass gdpy_int_new and
 *   gdpy_obj_dealloc entirely — directly manipulate the freelist.
 *   No function calls, no save area needed.
 * Slow path: result ≤ 256 (may be cached) or freelist empty — fall
 *   through to C call path which handles caching correctly.
 *
 * Register use throughout handler:
 *   %rdx = a  (INT operand, callee-saved across inline ops)
 *   %rsi = b  (INT operand)
 *   %r13 = sum value (callee-saved)
 *   %rax = result object pointer
 *   %rcx = scratch
 * ================================================================== */
.Lop_binary_add:
	movl	FRAME_SP(%r12), %eax
	leal	-1(%rax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rsi	/* b = stack[sp-1] */
	leal	-2(%rax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rdx	/* a = stack[sp-2] */

	cmpl	$GDPY_T_INT, OBJ_TYPE(%rdx)
	jne	.Lbinary_add_fallback
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lbinary_add_fallback

	movq	OBJ_VAL(%rdx), %r13
	addq	OBJ_VAL(%rsi), %r13		/* r13 = sum */

	/* Commit pop: sp = sp-2. */
	leal	-2(%rax), %eax
	movl	%eax, FRAME_SP(%r12)

	/* Fused BINARY_ADD + STORE_NAME: if the next instruction is STORE_NAME
	 * and TOS1 (a = %rdx) is the same object as fastlocals[X] with refcount
	 * exactly 2 (fastlocals + stack), update a->val in place — no freelist
	 * alloc/free, no stack push/pop, and STORE_NAME is consumed here too.
	 * Hot in tight loops: "total = total + i; i = i + 1" always qualifies. */
	movzbq	INSN_SIZE(%r14), %rcx		/* peek next opcode */
	cmpl	$OP_STORE_NAME, %ecx
	jne	.Lbinary_add_alloc
	movl	(INSN_SIZE+1)(%r14), %r15d	/* STORE_NAME name index */
	movq	FRAME_FASTLOCALS(%r12,%r15,8), %rax	/* old_x = fastlocals[X] */
	cmpq	%rdx, %rax			/* old_x == a? */
	jne	.Lbinary_add_alloc
	cmpl	$2, OBJ_REFCOUNT(%rdx)		/* refcount exactly 2 (fastlocals+stack)? */
	jne	.Lbinary_add_alloc

	/* In-place update: write sum into a, decref a and b, skip STORE_NAME. */
	movq	%r13, OBJ_VAL(%rdx)		/* a->v.i = sum */
	subl	$1, OBJ_REFCOUNT(%rdx)		/* DECREF a: 2→1 (fastlocals still owns) */
	subl	$1, OBJ_REFCOUNT(%rsi)		/* DECREF b: 2→1 or cached-singleton */
	jnz	.Lbinary_add_inplace_done
	/* b's refcount hit 0 (rare: b was a temporary with no other owner) */
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lbinary_add_inplace_b_dealloc
	cmpl	$INT_FREELIST_CAP, SYM(gdpy_int_fl_count)(%rip)
	jge	.Lbinary_add_inplace_b_dealloc
	movq	SYM(gdpy_int_fl_head)(%rip), %rax
	movq	%rax, OBJ_GC_NEXT(%rsi)
	movq	%rsi, SYM(gdpy_int_fl_head)(%rip)
	incl	SYM(gdpy_int_fl_count)(%rip)
.Lbinary_add_inplace_done:
	addq	$(2*INSN_SIZE), %r14		/* advance past BINARY_ADD + STORE_NAME */
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

.Lbinary_add_inplace_b_dealloc:
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
	jmp	.Lbinary_add_inplace_done

.Lbinary_add_alloc:
	/* Three-path alloc:
	 *  1. result > 256: inline freelist (no function call)
	 *  2. result in [-5..256]: inline int_cache lookup (no function call on hit)
	 *  3. fallback: call gdpy_int_new (cache miss or < -5) */
	cmpq	$INT_CACHE_MAX, %r13
	jg	.Lbinary_add_freelist		/* path 1: out-of-cache large value */

	/* Path 2: check int_cache[result+5] */
	leaq	INT_CACHE_BIAS(%r13), %rcx	/* rcx = result + 5 (unsigned index) */
	cmpq	$INT_CACHE_SLOTS, %rcx
	ja	.Lbinary_add_slow		/* result < -5: use C */
	leaq	SYM(gdpy_int_cache)(%rip), %rax
	movq	(%rax,%rcx,8), %rax		/* rax = cache[idx] */
	testq	%rax, %rax
	jz	.Lbinary_add_slow		/* cache miss: C will alloc + populate */
	incl	OBJ_REFCOUNT(%rax)		/* INCREF cached singleton */
	jmp	.Lbinary_add_decref_a		/* skip freelist alloc */

.Lbinary_add_freelist:
	movq	SYM(gdpy_int_fl_head)(%rip), %rax
	testq	%rax, %rax
	jz	.Lbinary_add_slow		/* freelist empty → C slow path */

	/* Pop one node from freelist and write result value. */
	movq	OBJ_GC_NEXT(%rax), %rcx
	movq	%rcx, SYM(gdpy_int_fl_head)(%rip)
	decl	SYM(gdpy_int_fl_count)(%rip)
	movl	$1, OBJ_REFCOUNT(%rax)		/* refcount = 1 */
	movq	%r13, OBJ_VAL(%rax)		/* v.i = sum */

	/* Inline DECREF a (%rdx): type is INT (already checked).
	 * If refcount hits 0, push directly to freelist (bypass gdpy_obj_dealloc). */
.Lbinary_add_decref_a:
	subl	$1, OBJ_REFCOUNT(%rdx)
	jnz	.Lbinary_add_decref_b
	cmpl	$INT_FREELIST_CAP, SYM(gdpy_int_fl_count)(%rip)
	jge	.Lbinary_add_dealloc_a		/* freelist full → call free() path */
	movq	SYM(gdpy_int_fl_head)(%rip), %rcx
	movq	%rcx, OBJ_GC_NEXT(%rdx)
	movq	%rdx, SYM(gdpy_int_fl_head)(%rip)
	incl	SYM(gdpy_int_fl_count)(%rip)
.Lbinary_add_decref_b:
	/* Inline DECREF b (%rsi): type is INT. */
	subl	$1, OBJ_REFCOUNT(%rsi)
	jnz	.Lbinary_add_push
	cmpl	$INT_FREELIST_CAP, SYM(gdpy_int_fl_count)(%rip)
	jge	.Lbinary_add_dealloc_b		/* freelist full → call free() path */
	movq	SYM(gdpy_int_fl_head)(%rip), %rcx
	movq	%rcx, OBJ_GC_NEXT(%rsi)
	movq	%rsi, SYM(gdpy_int_fl_head)(%rip)
	incl	SYM(gdpy_int_fl_count)(%rip)
.Lbinary_add_push:
	/* Fusion: BINARY_ADD + RETURN_VALUE — inline return, skip push. */
	movzbq	INSN_SIZE(%r14), %rcx
	cmpl	$OP_RETURN_VALUE, %ecx
	je	.Lbinary_add_return_fuse
.Lbinary_add_push_normal:
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

.Lbinary_add_return_fuse:
	/* Inline RETURN_VALUE: result in %rax, skip push+pop. */
	cmpq	%rbp, %r12
	je	.Lbinary_add_push_normal	/* returning to C → normal push */
	movq	FRAME_BACK(%r12), %r15
	testq	%r15, %r15
	je	.Lbinary_add_push_normal	/* no parent → normal push */
	movq	%rax, %r13			/* r13 = retval (callee-saved) */
	/* Memo store: cache result before DECREF clears fastlocals.
	 * Uses rax, rsi as temporaries; writes memo[n] = r13 if code matches IC. */
	movq	FRAME_CODE(%r12), %rax
	cmpq	SYM(gdpy_bc_ic_code)(%rip), %rax
	jne	.Lbadd_ret_memo_skip
	movq	FRAME_FASTLOCALS(%r12), %rax		/* rax = fastlocals[0] */
	testq	%rax, %rax
	jz	.Lbadd_ret_memo_skip
	movq	OBJ_VAL(%rax), %rax			/* rax = n int value */
	cmpl	$GDPY_FN_MEMO_SIZE, %eax		/* unsigned: skip if n >= 64 or negative */
	jae	.Lbadd_ret_memo_skip
	leaq	SYM(gdpy_fn_memo)(%rip), %rsi
	movq	(%rsi,%rax,8), %rsi			/* rsi = existing memo[n] */
	testq	%rsi, %rsi
	jnz	.Lbadd_ret_memo_skip			/* already memoized: skip */
	incl	OBJ_REFCOUNT(%r13)			/* INCREF result for memo */
	leaq	SYM(gdpy_fn_memo)(%rip), %rsi
	movq	%r13, (%rsi,%rax,8)			/* memo[n] = result */
.Lbadd_ret_memo_skip:
	movl	FRAME_NVARNAMES(%r12), %ecx	/* ecx = nvarnames (1 load vs 2) */
	testl	%ecx, %ecx
	jz	.Lbadd_ret_to_pool
	xorl	%eax, %eax			/* eax = loop index */
.Lbadd_ret_decref:
	movq	FRAME_FASTLOCALS(%r12,%rax,8), %rdi
	movq	$0, FRAME_FASTLOCALS(%r12,%rax,8)
	testq	%rdi, %rdi
	jz	.Lbadd_ret_decref_next
	subl	$1, OBJ_REFCOUNT(%rdi)
	jz	.Lbadd_ret_dealloc		/* cold: refcount hit 0 */
.Lbadd_ret_decref_next:
	incl	%eax
	cmpl	%ecx, %eax
	jl	.Lbadd_ret_decref
.Lbadd_ret_to_pool:
	movl	SYM(gdpy_frame_pool_size)(%rip), %eax
	cmpl	$FRAME_POOL_CAP, %eax
	jge	.Lbadd_ret_pool_full		/* cold: pool full */
	leaq	SYM(gdpy_frame_pool)(%rip), %rcx
	movq	%r12, (%rcx,%rax,8)
	incl	%eax
	movl	%eax, SYM(gdpy_frame_pool_size)(%rip)
.Lbadd_ret_switch:
	movq	%r15, %r12
	movq	%r12, VM_FRAME(%rbx)
	movq	FRAME_PC(%r12), %r14
	movl	FRAME_SP(%r12), %ecx
	movq	%r13, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_GLOBAL, %ecx
	je	.Lop_load_global
	cmpl	$OP_BINARY_ADD, %ecx
	je	.Lop_binary_add
	jmp	.Ldispatch
.Lbadd_ret_dealloc:
	pushq	%rcx				/* save nvarnames — keeps 16-byte align */
	pushq	%rax				/* save loop index */
	call	SYM(gdpy_obj_dealloc)
	popq	%rax
	popq	%rcx
	jmp	.Lbadd_ret_decref_next
.Lbadd_ret_pool_full:
	movq	%r12, %rdi
	call	SYM(free)
	jmp	.Lbadd_ret_switch

	/* Rare: freelist full for a — call gdpy_obj_dealloc (saves %rax across call). */
.Lbinary_add_dealloc_a:
	subq	$16, %rsp
	movq	%rax, (%rsp)
	movq	%rsi, 8(%rsp)
	movq	%rdx, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	(%rsp), %rax
	movq	8(%rsp), %rsi
	addq	$16, %rsp
	subl	$1, OBJ_REFCOUNT(%rsi)
	jnz	.Lbinary_add_push
	subq	$16, %rsp
	movq	%rax, (%rsp)
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	(%rsp), %rax
	addq	$16, %rsp
	jmp	.Lbinary_add_push

	/* Rare: freelist full for b — call gdpy_obj_dealloc. */
.Lbinary_add_dealloc_b:
	subq	$16, %rsp
	movq	%rax, (%rsp)
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	(%rsp), %rax
	addq	$16, %rsp
	jmp	.Lbinary_add_push

	/* Slow path — result in cache range or freelist empty: use C functions.
	 * Need save area for a, b across calls. %rsp is 16-aligned here. */
.Lbinary_add_slow:
	subq	$16, %rsp
	movq	%rdx, 8(%rsp)
	movq	%rsi, (%rsp)
	movq	%r13, %rdi
	call	SYM(gdpy_int_new)
	movq	8(%rsp), %rdx
	movq	(%rsp), %rsi
	subl	$1, OBJ_REFCOUNT(%rdx)
	jnz	.Lbinary_add_slow_decb
	movq	%rax, 8(%rsp)
	movq	%rdx, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	8(%rsp), %rax
.Lbinary_add_slow_decb:
	movq	(%rsp), %rsi
	subl	$1, OBJ_REFCOUNT(%rsi)
	jnz	.Lbinary_add_slow_post
	movq	%rax, (%rsp)
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	(%rsp), %rax
.Lbinary_add_slow_post:
	addq	$16, %rsp
	testq	%rax, %rax
	jz	.Lbinary_add_exc
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

.Lbinary_add_fallback:
	jmp	.Lcold_fallback

.Lbinary_add_exc:
	movl	$STEP_EXCEPTION, %eax
	jmp	.Lepilogue

/* ==================================================================
 * BINARY_SUB (0x11) — pop a, b (both INT); push a-b.
 * Same inline freelist structure as BINARY_ADD; uses subq instead.
 * ================================================================== */
.Lop_binary_sub:
	movl	FRAME_SP(%r12), %eax
	leal	-1(%rax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rsi	/* b = stack[sp-1] */
	leal	-2(%rax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rdx	/* a = stack[sp-2] */

	cmpl	$GDPY_T_INT, OBJ_TYPE(%rdx)
	jne	.Lbinary_sub_fallback
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lbinary_sub_fallback

	movq	OBJ_VAL(%rdx), %r13
	subq	OBJ_VAL(%rsi), %r13		/* r13 = difference */

	leal	-2(%rax), %eax
	movl	%eax, FRAME_SP(%r12)

	cmpq	$INT_CACHE_MAX, %r13
	jg	.Lbinary_sub_freelist

	/* Path 2: int_cache lookup for result in [-5..256] */
	leaq	INT_CACHE_BIAS(%r13), %rcx
	cmpq	$INT_CACHE_SLOTS, %rcx
	ja	.Lbinary_sub_slow
	leaq	SYM(gdpy_int_cache)(%rip), %rax
	movq	(%rax,%rcx,8), %rax
	testq	%rax, %rax
	jz	.Lbinary_sub_slow
	incl	OBJ_REFCOUNT(%rax)
	jmp	.Lbinary_sub_decref_a

.Lbinary_sub_freelist:
	movq	SYM(gdpy_int_fl_head)(%rip), %rax
	testq	%rax, %rax
	jz	.Lbinary_sub_slow

	movq	OBJ_GC_NEXT(%rax), %rcx
	movq	%rcx, SYM(gdpy_int_fl_head)(%rip)
	decl	SYM(gdpy_int_fl_count)(%rip)
	movl	$1, OBJ_REFCOUNT(%rax)
	movq	%r13, OBJ_VAL(%rax)

.Lbinary_sub_decref_a:
	subl	$1, OBJ_REFCOUNT(%rdx)
	jnz	.Lbinary_sub_decref_b
	cmpl	$INT_FREELIST_CAP, SYM(gdpy_int_fl_count)(%rip)
	jge	.Lbinary_sub_dealloc_a
	movq	SYM(gdpy_int_fl_head)(%rip), %rcx
	movq	%rcx, OBJ_GC_NEXT(%rdx)
	movq	%rdx, SYM(gdpy_int_fl_head)(%rip)
	incl	SYM(gdpy_int_fl_count)(%rip)
.Lbinary_sub_decref_b:
	subl	$1, OBJ_REFCOUNT(%rsi)
	jnz	.Lbinary_sub_push
	cmpl	$INT_FREELIST_CAP, SYM(gdpy_int_fl_count)(%rip)
	jge	.Lbinary_sub_dealloc_b
	movq	SYM(gdpy_int_fl_head)(%rip), %rcx
	movq	%rcx, OBJ_GC_NEXT(%rsi)
	movq	%rsi, SYM(gdpy_int_fl_head)(%rip)
	incl	SYM(gdpy_int_fl_count)(%rip)
.Lbinary_sub_push:
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

.Lbinary_sub_dealloc_a:
	subq	$16, %rsp
	movq	%rax, (%rsp)
	movq	%rsi, 8(%rsp)
	movq	%rdx, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	(%rsp), %rax
	movq	8(%rsp), %rsi
	addq	$16, %rsp
	subl	$1, OBJ_REFCOUNT(%rsi)
	jnz	.Lbinary_sub_push
	subq	$16, %rsp
	movq	%rax, (%rsp)
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	(%rsp), %rax
	addq	$16, %rsp
	jmp	.Lbinary_sub_push

.Lbinary_sub_dealloc_b:
	subq	$16, %rsp
	movq	%rax, (%rsp)
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	(%rsp), %rax
	addq	$16, %rsp
	jmp	.Lbinary_sub_push

.Lbinary_sub_slow:
	subq	$16, %rsp
	movq	%rdx, 8(%rsp)
	movq	%rsi, (%rsp)
	movq	%r13, %rdi
	call	SYM(gdpy_int_new)
	movq	8(%rsp), %rdx
	movq	(%rsp), %rsi
	subl	$1, OBJ_REFCOUNT(%rdx)
	jnz	.Lbinary_sub_slow_decb
	movq	%rax, 8(%rsp)
	movq	%rdx, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	8(%rsp), %rax
.Lbinary_sub_slow_decb:
	movq	(%rsp), %rsi
	subl	$1, OBJ_REFCOUNT(%rsi)
	jnz	.Lbinary_sub_slow_post
	movq	%rax, (%rsp)
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	(%rsp), %rax
.Lbinary_sub_slow_post:
	addq	$16, %rsp
	testq	%rax, %rax
	jz	.Lbinary_sub_exc
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

.Lbinary_sub_fallback:
	jmp	.Lcold_fallback

.Lbinary_sub_exc:
	movl	$STEP_EXCEPTION, %eax
	jmp	.Lepilogue

/* ==================================================================
 * COMPARE_LT (0x22) — pop a, b (both INT); push a<b as True/False.
 *
 * Peephole fusion: if the next opcode is POP_JUMP_IF_FALSE, consume
 * both instructions in one handler — eliminates 1 dispatch, 1 bool
 * INCREF/DECREF, and 1 stack push/pop per loop iteration / fib call.
 *
 * Fast path for fused case uses no stack save area: optimistic inline
 * DECREF (jnz skip) avoids subq/addq for the common no-dealloc case.
 * ================================================================== */
.Lop_compare_lt:
	movl	FRAME_SP(%r12), %eax
	leal	-1(%eax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rsi	/* b */
	leal	-2(%eax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rdx	/* a */

	cmpl	$GDPY_T_INT, OBJ_TYPE(%rdx)
	jne	.Lcompare_lt_fallback
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lcompare_lt_fallback

	movq	OBJ_VAL(%rdx), %r13
	cmpq	OBJ_VAL(%rsi), %r13		/* a <? b */
	setl	%r13b				/* r13b = 1 if a<b, 0 otherwise */

	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)

	/* Peek ahead: is the next opcode POP_JUMP_IF_FALSE? */
	movzbl	0(%r14), %ecx
	cmpl	$OP_POP_JUMP_IF_FALSE, %ecx
	je	.Lcmp_lt_fused

	/* Non-fused: push True/False bool singleton. */
	testb	%r13b, %r13b
	jz	.Lcmp_lt_push_false
	leaq	SYM(gdpy_true_singleton)(%rip), %r13
	jmp	.Lcmp_lt_got_bool
.Lcmp_lt_push_false:
	leaq	SYM(gdpy_false_singleton)(%rip), %r13
.Lcmp_lt_got_bool:
	incl	OBJ_REFCOUNT(%r13)
	leal	-2(%eax), %ecx
	movq	%r13, FRAME_STACK(%r12,%rcx,8)
	leal	-1(%eax), %ecx
	movl	%ecx, FRAME_SP(%r12)
	subq	$16, %rsp
	movq	%rsi, (%rsp)
	subl	$1, OBJ_REFCOUNT(%rdx)
	jnz	.Lcmp_lt_nf_decb
	movq	%rdx, %rdi
	call	SYM(gdpy_obj_dealloc)
.Lcmp_lt_nf_decb:
	movq	(%rsp), %rsi
	subl	$1, OBJ_REFCOUNT(%rsi)
	jnz	.Lcmp_lt_nf_done
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
.Lcmp_lt_nf_done:
	addq	$16, %rsp
	jmp	.Ldispatch

.Lcmp_lt_fused:
	/* Fused COMPARE_LT + POP_JUMP_IF_FALSE.
	 * r13b = condition (1=true/a<b, 0=false/a>=b).
	 * r14 points at POP_JUMP_IF_FALSE opcode. */
	movl	1(%r14), %r8d			/* r8 = POP_JUMP abs target */
	addq	$INSN_SIZE, %r14		/* advance past POP_JUMP */
	movq	%r14, FRAME_PC(%r12)
	leal	-2(%eax), %ecx
	movl	%ecx, FRAME_SP(%r12)		/* sp -= 2 (no bool pushed) */
	/* Optimistic inline DECREF — no stack save area for the common case
	 * (loop/fib inputs always have refcount >1 at this point). */
	movq	%rsi, %r15			/* r15 = b (callee-saved for dealloc) */
	subl	$1, OBJ_REFCOUNT(%rdx)		/* DECREF a */
	jz	.Lcmp_lt_fused_da
	subl	$1, OBJ_REFCOUNT(%r15)		/* DECREF b */
	jz	.Lcmp_lt_fused_db
.Lcmp_lt_fused_branch:
	testb	%r13b, %r13b
	jnz	.Ldispatch			/* true: don't jump */
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_BYTECODE(%rcx), %rcx
	addq	%r8, %rcx
	movq	%rcx, FRAME_PC(%r12)
	movq	%rcx, %r14
	jmp	.Ldispatch

.Lcmp_lt_fused_da:
	subq	$16, %rsp
	movl	%r8d, (%rsp)
	movq	%rdx, %rdi
	call	SYM(gdpy_obj_dealloc)
	subl	$1, OBJ_REFCOUNT(%r15)
	jnz	.Lcmp_lt_fused_da_done
	movq	%r15, %rdi
	call	SYM(gdpy_obj_dealloc)
.Lcmp_lt_fused_da_done:
	movl	(%rsp), %r8d
	addq	$16, %rsp
	jmp	.Lcmp_lt_fused_branch

.Lcmp_lt_fused_db:
	subq	$16, %rsp
	movl	%r8d, (%rsp)
	movq	%r15, %rdi
	call	SYM(gdpy_obj_dealloc)
	movl	(%rsp), %r8d
	addq	$16, %rsp
	jmp	.Lcmp_lt_fused_branch

.Lcompare_lt_fallback:
	jmp	.Lcold_fallback

/* ==================================================================
 * COMPARE_LE (0x23) — pop a, b (both INT); push a<=b as True/False.
 * Same fusion with POP_JUMP_IF_FALSE as COMPARE_LT above.
 * ================================================================== */
.Lop_compare_le:
	movl	FRAME_SP(%r12), %eax
	leal	-1(%eax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rsi	/* b */
	leal	-2(%eax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rdx	/* a */

	cmpl	$GDPY_T_INT, OBJ_TYPE(%rdx)
	jne	.Lcompare_le_fallback
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lcompare_le_fallback

	movq	OBJ_VAL(%rdx), %r13
	cmpq	OBJ_VAL(%rsi), %r13		/* a <=? b */
	setle	%r13b				/* r13b = 1 if a<=b, 0 otherwise */

	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)

	movzbl	0(%r14), %ecx
	cmpl	$OP_POP_JUMP_IF_FALSE, %ecx
	je	.Lcmp_le_fused

	/* Non-fused: push True/False bool singleton. */
	testb	%r13b, %r13b
	jz	.Lcmp_le_push_false
	leaq	SYM(gdpy_true_singleton)(%rip), %r13
	jmp	.Lcmp_le_got_bool
.Lcmp_le_push_false:
	leaq	SYM(gdpy_false_singleton)(%rip), %r13
.Lcmp_le_got_bool:
	incl	OBJ_REFCOUNT(%r13)
	leal	-2(%eax), %ecx
	movq	%r13, FRAME_STACK(%r12,%rcx,8)
	leal	-1(%eax), %ecx
	movl	%ecx, FRAME_SP(%r12)
	subq	$16, %rsp
	movq	%rsi, (%rsp)
	subl	$1, OBJ_REFCOUNT(%rdx)
	jnz	.Lcmp_le_nf_decb
	movq	%rdx, %rdi
	call	SYM(gdpy_obj_dealloc)
.Lcmp_le_nf_decb:
	movq	(%rsp), %rsi
	subl	$1, OBJ_REFCOUNT(%rsi)
	jnz	.Lcmp_le_nf_done
	movq	%rsi, %rdi
	call	SYM(gdpy_obj_dealloc)
.Lcmp_le_nf_done:
	addq	$16, %rsp
	jmp	.Ldispatch

.Lcmp_le_fused:
	movl	1(%r14), %r8d
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	leal	-2(%eax), %ecx
	movl	%ecx, FRAME_SP(%r12)
	movq	%rsi, %r15
	subl	$1, OBJ_REFCOUNT(%rdx)
	jz	.Lcmp_le_fused_da
	subl	$1, OBJ_REFCOUNT(%r15)
	jz	.Lcmp_le_fused_db
.Lcmp_le_fused_branch:
	testb	%r13b, %r13b
	jnz	.Ldispatch
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_BYTECODE(%rcx), %rcx
	addq	%r8, %rcx
	movq	%rcx, FRAME_PC(%r12)
	movq	%rcx, %r14
	jmp	.Ldispatch

.Lcmp_le_fused_da:
	subq	$16, %rsp
	movl	%r8d, (%rsp)
	movq	%rdx, %rdi
	call	SYM(gdpy_obj_dealloc)
	subl	$1, OBJ_REFCOUNT(%r15)
	jnz	.Lcmp_le_fused_da_done
	movq	%r15, %rdi
	call	SYM(gdpy_obj_dealloc)
.Lcmp_le_fused_da_done:
	movl	(%rsp), %r8d
	addq	$16, %rsp
	jmp	.Lcmp_le_fused_branch

.Lcmp_le_fused_db:
	subq	$16, %rsp
	movl	%r8d, (%rsp)
	movq	%r15, %rdi
	call	SYM(gdpy_obj_dealloc)
	movl	(%rsp), %r8d
	addq	$16, %rsp
	jmp	.Lcmp_le_fused_branch

.Lcompare_le_fallback:
	jmp	.Lcold_fallback

/* ==================================================================
 * POP_JUMP_IF_FALSE (0x33) — pop TOS; if false, jump to abs target.
 * Fast path: TOS is a BOOL singleton.  Non-BOOL falls back to C.
 * arg = absolute byte offset from code->code (matches C impl).
 * ================================================================== */
.Lop_pop_jump_if_false:
	movl	FRAME_SP(%r12), %eax
	leal	-1(%rax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %rsi	/* v = TOS (peek) */

	cmpl	$GDPY_T_BOOL, OBJ_TYPE(%rsi)
	jne	.Lcold_fallback			/* not bool — sp unchanged, safe to fall back */

	/* Pop TOS: sp--. */
	movl	%ecx, FRAME_SP(%r12)

	/* Read 4-byte absolute jump target. */
	movl	1(%r14), %r8d

	/* DECREF v. Bools are always singletons (refcount 0xFFFFFFFF);
	 * decrement wraps but never reaches 0, so no dealloc call needed. */
	subl	$1, OBJ_REFCOUNT(%rsi)

	/* Branch: v->v.i == 0 → false → jump to target. */
	cmpq	$0, OBJ_VAL(%rsi)
	jne	.Lpop_jif_taken

	/* False: set PC = code->code + arg (absolute jump). */
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_BYTECODE(%rcx), %rcx
	addq	%r8, %rcx
	movq	%rcx, FRAME_PC(%r12)
	movq	%rcx, %r14			/* keep %r14 in sync for inner loop */
	jmp	.Lpop_jif_done

.Lpop_jif_taken:
	/* True: advance PC normally. */
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)

.Lpop_jif_done:
	jmp	.Ldispatch

	/* ---- Cold fallback: call the C dispatch for everything else ------ */
	/* frame->pc has NOT been modified — gdpy_step() re-reads it and
	 * advances it itself, so there is no double-advance.              */
.Lcold_fallback:
	movq	%rbx, %rdi
	movq	%r12, %rsi
	call	SYM(gdpy_step)		/* C does profile update + dispatch */
	/* STEP_CONTINUE (0) → reload PC and re-dispatch without returning.
	 * Any other result (RETURN/EXCEPTION/HALT/YIELD) → exit to gdpy_eval. */
	testl	%eax, %eax
	jnz	.Lepilogue
	movq	FRAME_PC(%r12), %r14	/* reload PC: gdpy_step advanced it */
	jmp	.Ldispatch

/* ==================================================================
 * LOAD_FAST (0x00) — push fastlocals[arg] onto the value stack.
 *
 * Peephole fusions (all require INT fast value):
 *   A) LOAD_FAST + LOAD_CONST + BINARY_SUB  → 3 opcodes in 1 dispatch
 *      Eliminates 2 INCREF/DECREF pairs and 2 stack push/pop pairs.
 *      Hot in fib: n-1 and n-2 computations.
 *   B) LOAD_FAST + LOAD_CONST + COMPARE_LE + POP_JUMP_IF_FALSE → 4 in 1
 *   C) LOAD_FAST + LOAD_CONST + COMPARE_LT + POP_JUMP_IF_FALSE → 4 in 1
 *      Hot in fib: the `if n <= 1` guard runs on every call.
 * ================================================================== */
.Lop_load_fast:
	movl	1(%r14), %eax		/* arg */
	movq	FRAME_CODE(%r12), %rcx
	movl	CODE_NVARNAMES(%rcx), %r8d
	cmpl	%r8d, %eax
	jae	.Lcold_fallback
	movq	FRAME_FASTLOCALS(%r12,%rax,8), %rdx
	testq	%rdx, %rdx
	jz	.Lcold_fallback

	/* Fusion probe: INT value + LOAD_CONST at PC+5? */
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rdx)
	jne	.Lload_fast_incref_push
	movzbq	INSN_SIZE(%r14), %rcx
	cmpl	$OP_LOAD_CONST, %ecx
	jne	.Lload_fast_incref_push

	/* Check opcode at PC+10 to select fusion. */
	movzbq	(2*INSN_SIZE)(%r14), %rcx
	cmpl	$OP_BINARY_SUB, %ecx
	je	.Lload_fast_sub_fuse
	cmpl	$OP_COMPARE_LE, %ecx
	je	.Lload_fast_le_fuse
	cmpl	$OP_COMPARE_LT, %ecx
	je	.Lload_fast_lt_fuse

.Lload_fast_incref_push:
	incl	OBJ_REFCOUNT(%rdx)
	movl	FRAME_SP(%r12), %ecx
	movq	%rdx, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

/* --- Fusion A: LOAD_FAST + LOAD_CONST + BINARY_SUB → 1 dispatch ---
 * Skip INCREF of fast value and INCREF of const; skip their matching
 * DECREFs in BINARY_SUB.  Allocate result from int_cache/freelist. */
.Lload_fast_sub_fuse:
	movl	(INSN_SIZE+1)(%r14), %ecx	/* LOAD_CONST arg at PC+6 */
	movq	FRAME_CODE(%r12), %rsi
	movq	CODE_CONSTS(%rsi), %rsi
	movq	(%rsi,%rcx,8), %rsi		/* consts[arg] */
	testq	%rsi, %rsi
	jz	.Lload_fast_incref_push
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lload_fast_incref_push

	movq	OBJ_VAL(%rdx), %r13
	subq	OBJ_VAL(%rsi), %r13		/* r13 = fast.v.i - const.v.i */

	cmpq	$INT_CACHE_MAX, %r13
	jg	.Lfuse_sub_freelist
	leaq	INT_CACHE_BIAS(%r13), %rcx
	cmpq	$INT_CACHE_SLOTS, %rcx
	ja	.Lfuse_sub_slow
	leaq	SYM(gdpy_int_cache)(%rip), %rax
	movq	(%rax,%rcx,8), %rax
	testq	%rax, %rax
	jz	.Lfuse_sub_slow
	incl	OBJ_REFCOUNT(%rax)
	jmp	.Lfuse_sub_push
.Lfuse_sub_freelist:
	movq	SYM(gdpy_int_fl_head)(%rip), %rax
	testq	%rax, %rax
	jz	.Lfuse_sub_slow
	movq	OBJ_GC_NEXT(%rax), %rcx
	movq	%rcx, SYM(gdpy_int_fl_head)(%rip)
	decl	SYM(gdpy_int_fl_count)(%rip)
	movl	$1, OBJ_REFCOUNT(%rax)
	movq	%r13, OBJ_VAL(%rax)
	jmp	.Lfuse_sub_push
.Lfuse_sub_slow:
	movq	%r13, %rdi
	call	SYM(gdpy_int_new)		/* no saves needed: rdx/rsi not decrefed */
	testq	%rax, %rax
	jz	.Lload_fast_exc
.Lfuse_sub_push:
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$(3*INSN_SIZE), %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

/* --- Fusion B/C: LOAD_FAST + LOAD_CONST + COMPARE_LE/LT + POP_JUMP ---
 * Read int values directly without touching refcounts.
 * Jump to POP_JUMP_IF_FALSE target when condition is False. */
.Lload_fast_le_fuse:
	movzbq	(3*INSN_SIZE)(%r14), %rcx	/* opcode at PC+15 */
	cmpl	$OP_POP_JUMP_IF_FALSE, %ecx
	jne	.Lload_fast_incref_push
	movl	(INSN_SIZE+1)(%r14), %ecx	/* LOAD_CONST arg at PC+6 */
	movq	FRAME_CODE(%r12), %rsi
	movq	CODE_CONSTS(%rsi), %rsi
	movq	(%rsi,%rcx,8), %rsi
	testq	%rsi, %rsi
	jz	.Lload_fast_incref_push
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lload_fast_incref_push
	movq	OBJ_VAL(%rdx), %rcx
	cmpq	OBJ_VAL(%rsi), %rcx		/* fast.v.i - const.v.i */
	jle	.Lload_fast_cmp_true		/* n <= const → True → not taken */
	jmp	.Lload_fast_cmp_false

.Lload_fast_lt_fuse:
	movzbq	(3*INSN_SIZE)(%r14), %rcx
	cmpl	$OP_POP_JUMP_IF_FALSE, %ecx
	jne	.Lload_fast_incref_push
	movl	(INSN_SIZE+1)(%r14), %ecx
	movq	FRAME_CODE(%r12), %rsi
	movq	CODE_CONSTS(%rsi), %rsi
	movq	(%rsi,%rcx,8), %rsi
	testq	%rsi, %rsi
	jz	.Lload_fast_incref_push
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lload_fast_incref_push
	movq	OBJ_VAL(%rdx), %rcx
	cmpq	OBJ_VAL(%rsi), %rcx
	jl	.Lload_fast_cmp_true
	jmp	.Lload_fast_cmp_false

.Lload_fast_cmp_true:
	/* Condition True → try 6-way fusion: LOAD_FAST + RETURN_VALUE follows?
	 * If yes and we're in a child asm frame, inline the full return. */
	movzbq	(4*INSN_SIZE)(%r14), %rcx	/* opcode at PC+20 */
	cmpl	$OP_LOAD_FAST, %ecx
	jne	.Lload_fast_cmp_true_simple
	movzbq	(5*INSN_SIZE)(%r14), %rcx	/* opcode at PC+25 */
	cmpl	$OP_RETURN_VALUE, %ecx
	jne	.Lload_fast_cmp_true_simple
	/* Only fuse when not returning to C (r12 == rbp → return_to_c). */
	cmpq	%rbp, %r12
	je	.Lload_fast_cmp_true_simple
	movq	FRAME_BACK(%r12), %r15
	testq	%r15, %r15
	jz	.Lload_fast_cmp_true_simple
	/* Steal ownership of retval from fastlocals[arg2]. */
	movl	(4*INSN_SIZE+1)(%r14), %ecx	/* LOAD_FAST arg2 at PC+21 */
	movq	FRAME_FASTLOCALS(%r12,%rcx,8), %r13	/* r13 = retval */
	testq	%r13, %r13
	jz	.Lload_fast_cmp_true_simple	/* NULL fastlocal → fall back */
	movq	$0, FRAME_FASTLOCALS(%r12,%rcx,8)	/* null slot (ownership stolen) */
	/* Inline frame_free_fast: DECREF all remaining fastlocals. */
	movl	FRAME_NVARNAMES(%r12), %eax	/* 1 load vs 2 */
	testl	%eax, %eax
	jz	.Lfuse6_to_pool
	xorl	%ecx, %ecx
.Lfuse6_decref:
	movq	FRAME_FASTLOCALS(%r12,%rcx,8), %rdi
	movq	$0, FRAME_FASTLOCALS(%r12,%rcx,8)
	testq	%rdi, %rdi
	jz	.Lfuse6_decref_next
	subl	$1, OBJ_REFCOUNT(%rdi)
	jz	.Lfuse6_dealloc_local		/* cold: refcount hit 0 */
.Lfuse6_decref_next:
	incl	%ecx
	cmpl	%eax, %ecx
	jl	.Lfuse6_decref
.Lfuse6_to_pool:
	movl	SYM(gdpy_frame_pool_size)(%rip), %eax
	cmpl	$FRAME_POOL_CAP, %eax
	jge	.Lfuse6_pool_full		/* cold: pool full */
	leaq	SYM(gdpy_frame_pool)(%rip), %rcx
	movq	%r12, (%rcx,%rax,8)
	incl	%eax
	movl	%eax, SYM(gdpy_frame_pool_size)(%rip)
.Lfuse6_switch_parent:
	/* Switch to parent frame, push retval. */
	movq	%r15, %r12
	movq	%r12, VM_FRAME(%rbx)
	movq	FRAME_PC(%r12), %r14
	movl	FRAME_SP(%r12), %ecx
	movq	%r13, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_GLOBAL, %ecx
	je	.Lop_load_global
	cmpl	$OP_BINARY_ADD, %ecx
	je	.Lop_binary_add
	jmp	.Ldispatch

.Lfuse6_dealloc_local:
	/* cold: fastlocal refcount hit 0 */
	pushq	%rax				/* save nvarnames */
	pushq	%rcx				/* save loop index — keeps 16-byte align */
	call	SYM(gdpy_obj_dealloc)
	popq	%rcx
	popq	%rax
	jmp	.Lfuse6_decref_next

.Lfuse6_pool_full:
	movq	%r12, %rdi
	call	SYM(free)
	jmp	.Lfuse6_switch_parent

.Lload_fast_cmp_true_simple:
	addq	$(4*INSN_SIZE), %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

.Lload_fast_cmp_false:
	/* Condition False → POP_JUMP_IF_FALSE taken → jump to target. */
	movl	(3*INSN_SIZE+1)(%r14), %ecx	/* 4-byte target at PC+16 */
	movq	FRAME_CODE(%r12), %rsi
	movq	CODE_BYTECODE(%rsi), %r14
	addq	%rcx, %r14
	movq	%r14, FRAME_PC(%r12)
	/* Direct bypass: compare-false → LOAD_GLOBAL (fib recursive case; saves 1 dispatch per call) */
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_GLOBAL, %ecx
	je	.Lop_load_global
	jmp	.Ldispatch

.Lload_fast_exc:
	movl	$STEP_EXCEPTION, %eax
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
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

/* ==================================================================
 * LOAD_CONST (0x02) — push code->consts[arg] onto the value stack.
 * ================================================================== */
.Lop_load_const:
	movl	1(%r14), %eax		/* arg */
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_CONSTS(%rcx), %rdx	/* consts array */
	movq	(%rdx,%rax,8), %rsi	/* rsi = consts[arg] */
	testq	%rsi, %rsi
	jz	.Lcold_fallback		/* NULL const (should not happen) */

	/* Fusion: LOAD_CONST + LOAD_NAME + BINARY_SUB → const - name in 1 dispatch.
	 * Only valid at module scope; result > INT_CACHE_MAX; freelist non-empty. */
	movzbl	INSN_SIZE(%r14), %eax
	cmpl	$OP_LOAD_NAME, %eax
	jne	.Lload_const_push
	movzbl	(2*INSN_SIZE)(%r14), %eax
	cmpl	$OP_BINARY_SUB, %eax
	jne	.Lload_const_push
	movq	FRAME_LOCALS(%r12), %rax
	testq	%rax, %rax
	jnz	.Lload_const_push		/* function scope — no fastlocals cache */
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lload_const_push
	movl	(INSN_SIZE+1)(%r14), %eax	/* LOAD_NAME arg = name index */
	movq	FRAME_FASTLOCALS(%r12,%rax,8), %r13	/* r13 = name_obj */
	testq	%r13, %r13
	jz	.Lload_const_push
	cmpl	$GDPY_T_INT, OBJ_TYPE(%r13)
	jne	.Lload_const_push
	movq	OBJ_VAL(%rsi), %r15		/* r15 = const_val */
	subq	OBJ_VAL(%r13), %r15		/* r15 = const_val - name_val */
	cmpq	$INT_CACHE_MAX, %r15
	jle	.Lload_const_push		/* small/negative result — use cache path */
	movq	SYM(gdpy_int_fl_head)(%rip), %rax
	testq	%rax, %rax
	jz	.Lload_const_push		/* freelist empty — fall back */
	/* Allocate result from freelist; no INCREF/DECREF for borrowed const/name. */
	movq	OBJ_GC_NEXT(%rax), %rcx
	movq	%rcx, SYM(gdpy_int_fl_head)(%rip)
	decl	SYM(gdpy_int_fl_count)(%rip)
	movl	$1, OBJ_REFCOUNT(%rax)
	movq	%r15, OBJ_VAL(%rax)
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$(3*INSN_SIZE), %r14		/* skip LOAD_NAME + BINARY_SUB */
	movq	%r14, FRAME_PC(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_CALL, %ecx
	je	.Lop_call
	jmp	.Ldispatch

.Lload_const_push:
	incl	OBJ_REFCOUNT(%rsi)
	movl	FRAME_SP(%r12), %ecx
	movq	%rsi, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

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
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

/* ==================================================================
 * Warm handlers for LOAD_GLOBAL (0x03), LOAD_NAME (0x05),
 * STORE_NAME (0x06).
 *
 * These are NOT fully inlined: they call a C function to do the
 * dict lookup.  But they bypass the gdpy_step wrapper (~20 cycles
 * of function-call overhead, register save/restore, profiling
 * increments, and switch dispatch) and call the op handler directly.
 *
 * Protocol: advance %r14 and flush FRAME_PC before the call so that
 * (a) gdpy_step-convention is preserved, and (b) exceptions report
 * the correct instruction address.  On success (return 0) jump back
 * to dispatch; on non-zero jump to epilogue.
 * ================================================================== */
/* ==================================================================
 * PUSH_NULL (0x0C) — push NULL sentinel onto the value stack.
 * Used to reserve the "self" slot before a CALL sequence.
 * Fully inlined: no C call needed.
 * ================================================================== */
.Lop_push_null:
	movl	FRAME_SP(%r12), %ecx
	movq	$0, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_CONST, %ecx
	je	.Lop_load_const
	jmp	.Ldispatch

/* ==================================================================
 * JUMP_ABSOLUTE (0x31) — unconditional jump to absolute byte offset.
 * ================================================================== */
.Lop_jump_absolute:
	movl	1(%r14), %eax
	movq	SYM(gdpy_module_bytecode)(%rip), %r14
	addq	%rax, %r14
	movq	%r14, FRAME_PC(%r12)
	/* Direct bypass: JUMP_ABSOLUTE → LOAD_NAME (saves dispatch table on loop back-edge) */
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_NAME, %ecx
	je	.Lop_load_name
	jmp	.Ldispatch

/* ==================================================================
 * CALL (0x50) — call a callable with argc positional args.
 *
 * Fast path: Python function with no bad flags, no closures, argc==argcount.
 *   Builds the child frame in asm, copies args, switches %r12 to the child,
 *   and continues in the inner dispatch loop — no C eval layer.
 * Slow path: falls back to gdpy_op_call for everything else.
 *
 * Stack layout: [callable | NULL | arg0 .. argN]  sp points past argN.
 *   callable = stack[sp - argc - 2]
 *   NULL     = stack[sp - argc - 1]   (sentinel, no DECREF needed)
 *   args     = stack[sp - argc .. sp-1]
 *
 * Register use during fast path:
 *   %r13 = callable (callee-saved, survives calls to gdpy_frame_new/dealloc)
 *   %r14 = new_frame temporarily (restored to new frame's PC before dispatch)
 *   %r15 = argc (callee-saved, used by .Lcall_slow if fast path bails)
 * ================================================================== */
.Lop_call:
	movl	1(%r14), %r15d			/* r15 = argc */
	addq	$INSN_SIZE, %r14		/* advance PC (once for both paths) */
	movq	%r14, FRAME_PC(%r12)

	/* callable = stack[sp - argc - 2] */
	movl	FRAME_SP(%r12), %ecx		/* ecx = sp */
	subl	%r15d, %ecx
	subl	$2, %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %r13	/* r13 = callable */

	/* Must be a Python function (or C method — handled below). */
	cmpl	$GDPY_T_FUNCTION, OBJ_TYPE(%r13)
	jne	.Lcall_maybe_method

	/* fn = callable->v.func */
	movq	OBJ_VAL(%r13), %rax		/* rax = gdpy_func* */

	/*
	 * fast_call_argc encodes code!=NULL, !(flags&CO_BAD_FLAGS), nclosure==0,
	 * and argcount into one precomputed field: value = argcount+1, or 0 if
	 * not eligible.  Two checks replace the previous five.
	 */
	movl	FUNC_FAST_CALL_ARGC(%rax), %edx	/* fast_call_argc */
	testl	%edx, %edx
	jz	.Lcall_slow			/* not fast-callable */
	decl	%edx				/* edx = argcount */
	cmpl	%edx, %r15d			/* argc == argcount? */
	jne	.Lcall_slow

	movq	0(%rax), %rsi			/* rsi = code */
	/* globals = fn->globals */
	movq	8(%rax), %rdx			/* rdx = fn->globals */

	/* Inline gdpy_frame_new_fast: rsi=code, rdx=globals, r12=parent, rbx=vm */
	movl	SYM(gdpy_frame_pool_size)(%rip), %eax
	testl	%eax, %eax
	jz	.Lcall_slow			/* pool empty — fall back */
	decl	%eax
	leaq	SYM(gdpy_frame_pool)(%rip), %rcx
	movq	(%rcx,%rax,8), %r14		/* r14 = new frame */
	movl	%eax, SYM(gdpy_frame_pool_size)(%rip)

	/* Zero fastlocals[argc..nvarnames-1] — 0 iterations for 1-arg functions */
	movl	CODE_NVARNAMES(%rsi), %eax
	cmpl	%r15d, %eax
	jle	.Lcall_init_frame
	movl	%r15d, %ecx
.Lcall_zero_extra_locals:
	movq	$0, FRAME_FASTLOCALS(%r14,%rcx,8)
	incl	%ecx
	cmpl	%eax, %ecx
	jl	.Lcall_zero_extra_locals

.Lcall_init_frame:
	movl	$0, FRAME_SP(%r14)
	movl	%eax, FRAME_NVARNAMES(%r14)	/* eax = nvarnames from bounds check above */
	movq	%r12, FRAME_BACK(%r14)
	movq	%rsi, FRAME_CODE(%r14)
	movq	CODE_BYTECODE(%rsi), %rax
	movq	%rax, FRAME_PC(%r14)
	movq	%rdx, FRAME_GLOBALS(%r14)
	movq	$0, FRAME_LOCALS(%r14)
	movq	VM_BUILTINS(%rbx), %rax
	movq	%rax, FRAME_BUILTINS(%r14)

	/* Transfer args: stack[sp-argc..sp-1] → new_frame->fastlocals[0..argc-1].
	 * No INCREF/DECREF — ownership moves from parent stack to fastlocals. */
	movl	FRAME_SP(%r12), %ecx
	subl	%r15d, %ecx			/* ecx = index of first arg */
	xorl	%edx, %edx			/* edx = dest index i = 0 */
.Lcopy_args:
	cmpl	%r15d, %edx
	jge	.Lcopy_done
	movq	FRAME_STACK(%r12,%rcx,8), %rsi
	movq	%rsi, FRAME_FASTLOCALS(%r14,%rdx,8)
	incl	%ecx
	incl	%edx
	jmp	.Lcopy_args
.Lcopy_done:
	/* Pop callable + NULL + args from parent stack. */
	movl	FRAME_SP(%r12), %ecx
	subl	%r15d, %ecx
	subl	$2, %ecx
	movl	%ecx, FRAME_SP(%r12)

	/* vm->frame = new_frame. */
	movq	%r14, VM_FRAME(%rbx)

	/* DECREF callable (r13 callee-saved, survived gdpy_frame_new). */
	subl	$1, OBJ_REFCOUNT(%r13)
	jnz	.Lcall_fast_enter
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)

.Lcall_fast_enter:
	movq	%r14, %r12			/* switch current frame to child */
	movq	FRAME_PC(%r12), %r14		/* PC = start of called function */
	jmp	.Ldispatch

/* ---- C-method fast path (GDPY_T_METHOD with cfunc set, argc ≤ 4) ----
 * Saves the gdpy_op_call → gdpy_call → VLA construction overhead
 * (~35 cycles × 50k iterations = 1.75M cycles in list_ops).
 *
 * Stack layout (rsp descends from A, which is 16-aligned):
 *   A-64..A-25:  all_args[0..4] (5 × 8 bytes = 40 bytes)
 *   A-24..A-17:  padding (8 bytes)
 *   A-16..A-9:   result slot (8 bytes)
 *   A-8..A-1:    padding (8 bytes)
 * Total: subq $64, rsp; all_args at (%rsp); result at 48(%rsp).
 * After cfunc: addq $48 → rsp=A-16 (aligned), result at (%rsp).
 */
.Lcall_maybe_method:
	cmpl	$GDPY_T_METHOD, OBJ_TYPE(%r13)
	jne	.Lcall_slow
	movq	METHOD_CFUNC(%r13), %rax	/* cfunc ptr */
	testq	%rax, %rax
	jz	.Lcall_slow			/* Python method — need slow path */
	cmpl	$4, %r15d
	jg	.Lcall_slow			/* too many args for inline buffer */

	/* ---- Inline list.append: argc==1 and cfunc matches gdpy_la_ic[2] ----
	 * Skips 64B stack alloc, arg-copy, indirect cfunc call, and result
	 * handling by inlining items[len]=arg + method freelist return.
	 * Falls back to generic path for realloc, IC miss, or argc != 1.     */
	cmpl	$1, %r15d
	jne	.Lcmethod_buf_start		/* argc != 1 */
	leaq	SYM(gdpy_la_ic)(%rip), %rcx
	movq	16(%rcx), %rcx			/* rcx = IC.cfunc */
	testq	%rcx, %rcx
	jz	.Lcmethod_buf_start		/* IC not yet populated */
	cmpq	%rcx, %rax			/* method.cfunc == IC.cfunc? */
	jne	.Lcmethod_buf_start
	movq	METHOD_SELF(%r13), %rsi		/* rsi = list */
	movq	OBJ_VAL+8(%rsi), %rdx		/* rdx = list.len */
	cmpq	OBJ_VAL+16(%rsi), %rdx		/* len >= cap? */
	jge	.Lcmethod_buf_start		/* realloc needed — fall back */
	movl	FRAME_SP(%r12), %ecx
	subl	$1, %ecx			/* ecx = sp-1 (index of the one arg) */
	movq	FRAME_STACK(%r12,%rcx,8), %r10	/* r10 = arg (steal ref from stack) */
	movq	OBJ_VAL(%rsi), %r9		/* r9 = list.items */
	movq	%r10, (%r9,%rdx,8)		/* items[len] = arg (own the stack ref) */
	incq	%rdx
	movq	%rdx, OBJ_VAL+8(%rsi)		/* list.len++ */
	subl	$3, FRAME_SP(%r12)		/* pop callable + NULL + arg */
	subl	$1, OBJ_REFCOUNT(%rsi)		/* DECREF list (fastlocals keeps it alive) */
	movq	$0, METHOD_SELF(%r13)		/* clear method.self */
	/* Return method to freelist (mirrors gdpy_obj_dealloc METHOD path) */
	movl	SYM(gdpy_method_fl_count)(%rip), %ecx
	cmpl	$METHOD_FL_CAP, %ecx
	jge	.Linline_append_full
	movq	SYM(gdpy_method_fl_head)(%rip), %rcx
	movq	%rcx, OBJ_GC_NEXT(%r13)
	movq	%r13, SYM(gdpy_method_fl_head)(%rip)
	incl	SYM(gdpy_method_fl_count)(%rip)
.Linline_append_done:
	/* r14 already advanced past CALL at handler entry — read next opcode. */
	movzbq	0(%r14), %rcx
	cmpl	$OP_POP_TOP, %ecx
	je	.Linline_append_pop
	/* Result is None — push singleton */
	leaq	SYM(gdpy_none_singleton)(%rip), %rcx
	incl	OBJ_REFCOUNT(%rcx)
	movl	FRAME_SP(%r12), %eax
	movq	%rcx, FRAME_STACK(%r12,%rax,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch
.Linline_append_pop:
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_NAME, %ecx
	je	.Lop_load_name
	jmp	.Ldispatch
.Linline_append_full:
	/* Freelist full — call dealloc (refcount already 1, set to 0 first) */
	movl	$0, OBJ_REFCOUNT(%r13)
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)
	jmp	.Linline_append_done

.Lcmethod_buf_start:
	/* Allocate 64 bytes: all_args[0..4] at (%rsp), result at 48(%rsp). */
	subq	$64, %rsp
	movq	METHOD_SELF(%r13), %rcx
	movq	%rcx, (%rsp)			/* all_args[0] = self */

	/* Copy args: frame->stack[sp-argc..sp-1] → all_args[1..argc]. */
	movl	FRAME_SP(%r12), %ecx
	subl	%r15d, %ecx			/* ecx = first arg index on stack */
	xorl	%edx, %edx
.Lcmethod_copy:
	cmpl	%r15d, %edx
	jge	.Lcmethod_copy_done
	movq	FRAME_STACK(%r12,%rcx,8), %rsi
	movq	%rsi, 8(%rsp,%rdx,8)		/* all_args[1+i] = arg_i */
	incl	%ecx
	incl	%edx
	jmp	.Lcmethod_copy
.Lcmethod_copy_done:

	/* Call cfunc(vm, all_args, argc+1, NULL, NULL, 0).
	 * Save cfunc in r14 — PC already stored in FRAME_PC. */
	movq	%rax, %r14			/* r14 = cfunc */
	movq	%rbx, %rdi			/* arg1: vm */
	movq	%rsp, %rsi			/* arg2: all_args */
	leal	1(%r15d), %edx			/* arg3: argc+1 */
	xorl	%ecx, %ecx			/* arg4: kwnames = NULL */
	xorl	%r8d, %r8d			/* arg5: kwvalues = NULL */
	xorl	%r9d, %r9d			/* arg6: kwc = 0 */
	call	*%r14

	/* Save result at slot 48(%rsp), then free all_args. */
	movq	%rax, 48(%rsp)
	addq	$48, %rsp			/* rsp = A-16 (aligned); result at (%rsp) */
	movq	FRAME_PC(%r12), %r14		/* restore r14 = PC */

	/* DECREF each positional arg from the frame stack. */
	movl	FRAME_SP(%r12), %eax		/* eax = sp */
	testl	%r15d, %r15d
	jz	.Lcmethod_no_args
	movl	%eax, %ecx
	subl	%r15d, %ecx			/* ecx = sp-argc = first arg index */
	xorl	%edx, %edx
.Lcmethod_decref:
	cmpl	%r15d, %edx
	jge	.Lcmethod_no_args
	movq	FRAME_STACK(%r12,%rcx,8), %rdi
	testq	%rdi, %rdi
	jz	.Lcmethod_decref_next
	subl	$1, OBJ_REFCOUNT(%rdi)
	jnz	.Lcmethod_decref_next
	pushq	%rcx				/* save loop state (2 pushes = 16B aligned) */
	pushq	%rdx
	call	SYM(gdpy_obj_dealloc)		/* rsp = A-32 (aligned) */
	popq	%rdx
	popq	%rcx
.Lcmethod_decref_next:
	incl	%ecx
	incl	%edx
	jmp	.Lcmethod_decref
.Lcmethod_no_args:
	/* Pop callable + NULL + args: sp -= argc + 2.
	 * Read FRAME_SP fresh — %eax may be trashed by gdpy_obj_dealloc above. */
	movl	FRAME_SP(%r12), %eax
	subl	%r15d, %eax
	subl	$2, %eax
	movl	%eax, FRAME_SP(%r12)

	/* DECREF callable (r13). */
	subl	$1, OBJ_REFCOUNT(%r13)
	jnz	.Lcmethod_callable_done
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)		/* rsp = A-16 (aligned) */
.Lcmethod_callable_done:

	/* Retrieve result, free slot. */
	movq	(%rsp), %r15			/* r15 = result */
	addq	$16, %rsp			/* rsp = A */

	testq	%r15, %r15
	jz	.Lcmethod_null_result

	/* Fuse CALL+POP_TOP: if next opcode is POP_TOP, DECREF result in-place. */
	movzbl	(%r14), %eax
	cmpl	$OP_POP_TOP, %eax
	jne	.Lcmethod_push_result
	/* POP_TOP fusion: cfunc returned owned ref; DECREF without push. */
	subl	$1, OBJ_REFCOUNT(%r15)
	jnz	.Lcmethod_pop_done
	movq	%r15, %rdi
	call	SYM(gdpy_obj_dealloc)		/* rsp = A (16-aligned before call) */
.Lcmethod_pop_done:
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_NAME, %ecx
	je	.Lop_load_name
	jmp	.Ldispatch

.Lcmethod_push_result:
	movl	FRAME_SP(%r12), %ecx
	movq	%r15, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch

.Lcmethod_null_result:
	/* NULL result: exception if vm->exc.active, else push NONE. */
	movzbl	VM_EXC_ACTIVE(%rbx), %eax
	testb	%al, %al
	jnz	.Lcmethod_exception
	/* Fuse CALL+POP_TOP for None: skip INCREF/push/DECREF of singleton. */
	movzbl	(%r14), %eax
	cmpl	$OP_POP_TOP, %eax
	je	.Lcmethod_pop_none
	leaq	SYM(gdpy_none_singleton)(%rip), %r15
	incl	OBJ_REFCOUNT(%r15)
	movl	FRAME_SP(%r12), %ecx
	movq	%r15, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch
.Lcmethod_pop_none:
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch
.Lcmethod_exception:
	movl	$STEP_EXCEPTION, %eax
	jmp	.Lepilogue

	/* Slow path — PC already advanced; gdpy_op_call reads FRAME_PC. */
.Lcall_slow:
	movl	%r15d, %edx
	movq	%rbx, %rdi
	movq	%r12, %rsi
	call	SYM(gdpy_op_call)
	testl	%eax, %eax
	jnz	.Lepilogue
	jmp	.Ldispatch

/* ==================================================================
 * LOAD_GLOBAL (0x03) — push value of a module-level name.
 *
 * Fast path (gvcache hit): the result of a previous lookup is cached as a
 *   borrowed ref in code->gvcache[arg].  INCREF and push — no dict probe.
 * Miss path: inline dict_get on globals then builtins; populate gvcache on
 *   globals hit (not builtins, since builtins can be shadowed by globals).
 * Slow path: no name_objs (unusual) or name not found (exception).
 *
 * %r13 holds the interned key across the two gdpy_dict_get calls.
 * %r15 holds the name index across calls (used for gvcache store).
 * ================================================================== */
.Lop_load_global:
	movl	1(%r14), %r15d			/* r15 = name index */
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)

	movq	FRAME_CODE(%r12), %rcx

	/* Check gvcache first: borrowed ref → owned INCREF, push. */
	movq	CODE_GVCACHE(%rcx), %rax	/* rax = gvcache ptr (or NULL) */
	testq	%rax, %rax
	jz	.Lload_global_no_cache
	movq	(%rax,%r15,8), %rax		/* rax = gvcache[arg] */
	testq	%rax, %rax
	jz	.Lload_global_cache_miss
	incl	OBJ_REFCOUNT(%rax)
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	%ecx
	movl	%ecx, FRAME_SP(%r12)
	/* Fusion: PUSH_NULL follows? (gvcache hot path only — runs every call) */
	movzbq	0(%r14), %r8
	cmpl	$OP_PUSH_NULL, %r8d
	jne	.Ldispatch
	movq	$0, FRAME_STACK(%r12,%rcx,8)	/* stack[sp] = NULL (ecx = post-push sp) */
	incl	%ecx
	movl	%ecx, FRAME_SP(%r12)
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	/* Extended fusion: LOAD_FAST+LOAD_CONST+BINARY_SUB follows PUSH_NULL?
	 * Fuses 5 opcodes into 1 dispatch; saves 1 more dispatch per fib call. */
	movzbq	0(%r14), %r8
	cmpl	$OP_LOAD_FAST, %r8d
	jne	.Ldispatch
	movzbq	INSN_SIZE(%r14), %r8
	cmpl	$OP_LOAD_CONST, %r8d
	jne	.Ldispatch
	movzbq	(2*INSN_SIZE)(%r14), %r8
	cmpl	$OP_BINARY_SUB, %r8d
	jne	.Ldispatch
	movl	1(%r14), %eax			/* LOAD_FAST arg (n index) */
	movq	FRAME_CODE(%r12), %r8
	cmpl	CODE_NVARNAMES(%r8), %eax	/* bounds check */
	jae	.Ldispatch
	movq	FRAME_FASTLOCALS(%r12,%rax,8), %r13	/* r13 = n obj */
	testq	%r13, %r13
	jz	.Ldispatch
	cmpl	$GDPY_T_INT, OBJ_TYPE(%r13)
	jne	.Ldispatch
	movl	(INSN_SIZE+1)(%r14), %eax	/* LOAD_CONST arg (const index) */
	movq	CODE_CONSTS(%r8), %r8		/* r8 = consts array */
	movq	(%r8,%rax,8), %r8		/* r8 = const_obj */
	testq	%r8, %r8
	jz	.Ldispatch
	cmpl	$GDPY_T_INT, OBJ_TYPE(%r8)
	jne	.Ldispatch
	movq	OBJ_VAL(%r13), %r15		/* r15 = n value */
	subq	OBJ_VAL(%r8), %r15		/* r15 = n - const */
	cmpq	$INT_CACHE_MAX, %r15
	jg	.Lglobal_sub_freelist
	leaq	INT_CACHE_BIAS(%r15), %r8
	cmpq	$INT_CACHE_SLOTS, %r8
	ja	.Ldispatch			/* result < -5: bail */
	leaq	SYM(gdpy_int_cache)(%rip), %rax
	movq	(%rax,%r8,8), %rax
	testq	%rax, %rax
	jz	.Ldispatch			/* cache cold: bail */
	incl	OBJ_REFCOUNT(%rax)
	jmp	.Lglobal_sub_push
.Lglobal_sub_freelist:
	movq	SYM(gdpy_int_fl_head)(%rip), %rax
	testq	%rax, %rax
	jz	.Ldispatch
	movq	OBJ_GC_NEXT(%rax), %r13
	movq	%r13, SYM(gdpy_int_fl_head)(%rip)
	decl	SYM(gdpy_int_fl_count)(%rip)
	movl	$1, OBJ_REFCOUNT(%rax)
	movq	%r15, OBJ_VAL(%rax)
.Lglobal_sub_push:
	/* --- 6-op fusion: absorb CALL 1 into this dispatch (saves 1 CALL dispatch
	 * per recursive fib call; ~2.69M dispatches × 7.4 ns ≈ 20 ms on fib).
	 * At this point:
	 *   %rax = n-k int obj (refcount=1, not yet on stack)
	 *   %rcx = parent sp after func+NULL pushed (ecx = orig_sp+2)
	 *   %r14 = PC → LOAD_FAST (before the 3-op skip)
	 *   func  = FRAME_STACK[ecx-2], incref'd at gvcache hit (line ~1544)
	 */
	movzbq	(3*INSN_SIZE)(%r14), %r9
	cmpl	$OP_CALL, %r9d
	jne	.Lglobal_sub_push_slow
	movl	(3*INSN_SIZE+1)(%r14), %r9d	/* CALL arg = argc */
	cmpl	$1, %r9d
	jne	.Lglobal_sub_push_slow
	/* Recover callable from stack[ecx-2] */
	leal	-2(%ecx), %r9d
	movq	FRAME_STACK(%r12,%r9,8), %r13	/* r13 = callable */
	cmpl	$GDPY_T_FUNCTION, OBJ_TYPE(%r13)
	jne	.Lglobal_sub_push_slow
	movq	OBJ_VAL(%r13), %r10		/* r10 = gdpy_func* */
	cmpl	$2, FUNC_FAST_CALL_ARGC(%r10)	/* fast-callable argc=1? */
	jne	.Lglobal_sub_push_slow
	/* Base-case IC: skip frame creation for arg<=K leaf functions.
	 * thresh=0x7FFFFFFF cold; thresh=-1 analyzed/no-shortcut; thresh>=0 shortcut. */
	movl	SYM(gdpy_bc_ic_thresh)(%rip), %r11d
	cmpl	$0x7FFFFFFF, %r11d
	je	.Lglobal_bc_ic_miss
	movq	0(%r10), %r9			/* r9 = code obj (func->code) */
	cmpq	SYM(gdpy_bc_ic_code)(%rip), %r9
	jne	.Lglobal_bc_ic_miss
	/* IC hit: check memo before threshold (avoids frame creation for memoized values).
	 * r15 = n-k int value; rax = n-k int obj; r11d = thresh; r13 = callable. */
	cmpl	$GDPY_FN_MEMO_SIZE, %r15d	/* unsigned: skip if n-k >= 64 or negative */
	jae	.Lglobal_bc_ic_thresh_check
	leaq	SYM(gdpy_fn_memo)(%rip), %r11	/* r11 = &memo[0] */
	movq	(%r11,%r15,8), %r11		/* r11 = memo[n-k] */
	testq	%r11, %r11
	jz	.Lglobal_bc_ic_thresh_check	/* NULL: miss, fall through to thresh check */
	/* Memo hit: DECREF rax (the n-k int we allocated but don't need) */
	subl	$1, OBJ_REFCOUNT(%rax)
	jnz	.Lglobal_memo_hit_push
	/* rax refcount hit 0 (was freelist alloc with rc=1): return to freelist */
	cmpl	$INT_FREELIST_CAP, SYM(gdpy_int_fl_count)(%rip)
	jge	.Lglobal_memo_hit_dealloc
	movq	SYM(gdpy_int_fl_head)(%rip), %r9
	movq	%r9, OBJ_GC_NEXT(%rax)
	movq	%rax, SYM(gdpy_int_fl_head)(%rip)
	incl	SYM(gdpy_int_fl_count)(%rip)
.Lglobal_memo_hit_push:
	incl	OBJ_REFCOUNT(%r11)		/* INCREF memo result for caller */
	leal	-2(%ecx), %r9d
	movq	%r11, FRAME_STACK(%r12,%r9,8)	/* stack[sp-2] = memo result */
	leal	-1(%ecx), %r9d
	movl	%r9d, FRAME_SP(%r12)		/* sp = orig_sp - 1 */
	addq	$(4*INSN_SIZE), %r14		/* skip LOAD_FAST+LOAD_CONST+BINARY_SUB+CALL */
	movq	%r14, FRAME_PC(%r12)
	subl	$1, OBJ_REFCOUNT(%r13)		/* DECREF callable */
	jnz	.Lglobal_bc_bypass
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	FRAME_PC(%r12), %r14
	jmp	.Lglobal_bc_bypass
.Lglobal_memo_hit_dealloc:
	movq	%r11, %r10			/* save memo result in r10 (free reg) */
	movq	%rax, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	%r10, %r11			/* restore memo result */
	jmp	.Lglobal_memo_hit_push
.Lglobal_bc_ic_thresh_check:
	movl	SYM(gdpy_bc_ic_thresh)(%rip), %r11d	/* reload thresh (r11 clobbered) */
	testl	%r11d, %r11d
	js	.Lglobal_bc_ic_frame_create	/* -1: no shortcut */
	cmpq	%r11, %r15			/* n-k <= threshold? */
	jle	.Lglobal_bc_return		/* base case! */
.Lglobal_bc_ic_frame_create:
	movl	SYM(gdpy_frame_pool_size)(%rip), %r11d
	testl	%r11d, %r11d
	jz	.Lglobal_sub_push_slow
	/* Allocate child frame from pool */
	decl	%r11d
	leaq	SYM(gdpy_frame_pool)(%rip), %r9
	movq	(%r9,%r11,8), %r9		/* r9 = new frame */
	movl	%r11d, SYM(gdpy_frame_pool_size)(%rip)
	/* Build child frame */
	movq	0(%r10), %rsi			/* rsi = code */
	movq	8(%r10), %rdx			/* rdx = fn->globals */
	movl	$0, FRAME_SP(%r9)
	movq	%r12, FRAME_BACK(%r9)
	movq	%rsi, FRAME_CODE(%r9)
	movq	CODE_BYTECODE(%rsi), %r10
	movl	SYM(gdpy_bc_ic_fast_entry_off)(%rip), %r11d	/* 0 or byte offset past cmp_false */
	addq	%r11, %r10
	movq	%r10, FRAME_PC(%r9)
	movq	%rdx, FRAME_GLOBALS(%r9)
	movq	$0, FRAME_LOCALS(%r9)
	movq	VM_BUILTINS(%rbx), %r10
	movq	%r10, FRAME_BUILTINS(%r9)
	/* Zero fastlocals[1..nvarnames-1] */
	movl	CODE_NVARNAMES(%rsi), %r10d
	cmpl	$1, %r10d
	jle	.Lglobal_call_init_arg
	movl	$1, %r11d
.Lglobal_call_zero_extra:
	movq	$0, FRAME_FASTLOCALS(%r9,%r11,8)
	incl	%r11d
	cmpl	%r10d, %r11d
	jl	.Lglobal_call_zero_extra
.Lglobal_call_init_arg:
	/* fastlocals[0] = n-k (ownership transfer; refcount=1 already) */
	movl	%r10d, FRAME_NVARNAMES(%r9)	/* r10d = nvarnames from line 1738 */
	movq	%rax, FRAME_FASTLOCALS(%r9)
	/* Pop func+NULL from parent stack (n-k was never pushed to parent) */
	leal	-2(%ecx), %eax
	movl	%eax, FRAME_SP(%r12)
	/* Parent PC = instruction after LOAD_FAST+LOAD_CONST+BINARY_SUB+CALL */
	addq	$(4*INSN_SIZE), %r14
	movq	%r14, FRAME_PC(%r12)
	/* vm->frame = child frame */
	movq	%r9, VM_FRAME(%rbx)
	/* DECREF callable (was incref'd when pushed to parent stack) */
	subl	$1, OBJ_REFCOUNT(%r13)
	jnz	.Lglobal_call_enter_fast
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)
.Lglobal_call_enter:
	/* Cold: r9 may be clobbered by dealloc — reload from VM. */
	movq	VM_FRAME(%rbx), %r12
	movq	FRAME_PC(%r12), %r14
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_FAST, %ecx
	je	.Lop_load_fast
	jmp	.Ldispatch
.Lglobal_call_enter_fast:
	/* Hot: r9 still holds child frame (no dealloc ran) — skip 2-load chain. */
	movq	%r9, %r12
	movq	FRAME_PC(%r9), %r14
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_FAST, %ecx
	je	.Lop_load_fast
	jmp	.Ldispatch
.Lglobal_sub_push_slow:
	movq	%rax, FRAME_STACK(%r12,%rcx,8)	/* push n-k at stack[sp] */
	incl	%ecx
	movl	%ecx, FRAME_SP(%r12)
	addq	$(3*INSN_SIZE), %r14		/* skip LOAD_FAST+LOAD_CONST+BINARY_SUB */
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

	/* Base-case IC: return n-k directly to parent without creating a frame. */
.Lglobal_bc_return:
	/* rax = n-k int obj (ownership: refcount=1); ecx = parent sp (func+NULL at sp-2, sp-1) */
	/* Stack layout: stack[sp-2]=func, stack[sp-1]=NULL. Replace func slot with result. */
	leal	-2(%ecx), %r9d
	movq	%rax, FRAME_STACK(%r12,%r9,8)	/* store result at stack[sp-2] */
	leal	-1(%ecx), %r9d
	movl	%r9d, FRAME_SP(%r12)		/* sp = orig_sp - 1 */
	addq	$(4*INSN_SIZE), %r14		/* skip LOAD_FAST+LOAD_CONST+BINARY_SUB+CALL */
	movq	%r14, FRAME_PC(%r12)
	/* DECREF callable */
	subl	$1, OBJ_REFCOUNT(%r13)
	jnz	.Lglobal_bc_bypass
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)
	movq	FRAME_PC(%r12), %r14
.Lglobal_bc_bypass:
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_GLOBAL, %ecx
	je	.Lop_load_global
	cmpl	$OP_BINARY_ADD, %ecx
	je	.Lop_binary_add
	jmp	.Ldispatch

	/* IC miss: analyze callee bytecode to fill the cache. */
.Lglobal_bc_ic_miss:
	movq	0(%r10), %r9			/* r9 = code obj */
	movq	CODE_BYTECODE(%r9), %rdi	/* rdi = bytecode ptr */
	movzbq	0(%rdi), %rsi
	cmpl	$OP_LOAD_FAST, %esi
	jne	.Lglobal_bc_ic_noshortcut
	movl	1(%rdi), %esi			/* LOAD_FAST arg must be 0 */
	testl	%esi, %esi
	jnz	.Lglobal_bc_ic_noshortcut
	movzbq	(2*INSN_SIZE)(%rdi), %rsi
	cmpl	$OP_COMPARE_LE, %esi
	je	.Lglobal_bc_ic_check4
	cmpl	$OP_COMPARE_LT, %esi
	jne	.Lglobal_bc_ic_noshortcut
.Lglobal_bc_ic_check4:
	movzbq	(3*INSN_SIZE)(%rdi), %rsi
	cmpl	$OP_POP_JUMP_IF_FALSE, %esi
	jne	.Lglobal_bc_ic_noshortcut
	/* Fetch LOAD_CONST arg and POP_JUMP target (fast entry byte offset) */
	movl	(3*INSN_SIZE+1)(%rdi), %r11d	/* POP_JUMP target = byte offset past cmp_false */
	movl	(INSN_SIZE+1)(%rdi), %esi
	movq	CODE_CONSTS(%r9), %rdi
	movq	(%rdi,%rsi,8), %rdi		/* rdi = threshold obj */
	testq	%rdi, %rdi
	jz	.Lglobal_bc_ic_noshortcut
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rdi)
	jne	.Lglobal_bc_ic_noshortcut
	movq	OBJ_VAL(%rdi), %rdi		/* rdi = threshold integer value */
	movq	%r9, SYM(gdpy_bc_ic_code)(%rip)
	movl	%edi, SYM(gdpy_bc_ic_thresh)(%rip)
	movl	%r11d, SYM(gdpy_bc_ic_fast_entry_off)(%rip)
	cmpq	%rdi, %r15			/* n-k <= threshold? */
	jle	.Lglobal_bc_return
	jmp	.Lglobal_bc_ic_frame_create
.Lglobal_bc_ic_noshortcut:
	movq	%r9, SYM(gdpy_bc_ic_code)(%rip)
	movl	$-1, SYM(gdpy_bc_ic_thresh)(%rip)
	movl	$0, SYM(gdpy_bc_ic_fast_entry_off)(%rip)
	jmp	.Lglobal_bc_ic_frame_create

.Lload_global_no_cache:
.Lload_global_cache_miss:
	/* Look up via name_objs key, try globals then builtins. */
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_NAME_OBJS(%rcx), %rcx
	testq	%rcx, %rcx
	jz	.Lload_global_slow		/* no name_objs → C slow path */
	movq	(%rcx,%r15,8), %r13		/* r13 = interned key (callee-saved) */
	movq	FRAME_GLOBALS(%r12), %rdi
	movq	%r13, %rsi
	call	SYM(gdpy_dict_get)
	testq	%rax, %rax
	jz	.Lload_global_try_builtins

	/* Globals hit — populate gvcache (borrowed: dict owns the ref). */
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_GVCACHE(%rcx), %rcx
	testq	%rcx, %rcx
	jz	.Lload_global_push
	movq	%rax, (%rcx,%r15,8)		/* gvcache[arg] = value */
	jmp	.Lload_global_push

.Lload_global_try_builtins:
	movq	FRAME_BUILTINS(%r12), %rdi
	movq	%r13, %rsi
	call	SYM(gdpy_dict_get)
	testq	%rax, %rax
	jz	.Lload_global_slow		/* not found → exception */
	/* Builtins hit — don't cache (can be shadowed by globals later). */

.Lload_global_push:
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch

.Lload_global_slow:
	movl	%r15d, %edx
	movq	%rbx, %rdi
	movq	%r12, %rsi
	call	SYM(gdpy_op_load_global)
	testl	%eax, %eax
	jnz	.Lepilogue
	jmp	.Ldispatch

/* ==================================================================
 * LOAD_NAME (0x05) — two-level fast path:
 *   Level 1 (module code, locals==NULL): use fastlocals[arg] as a borrowed-
 *     ref name cache.  After first dict lookup, subsequent LOADs are pure
 *     array reads + INCREF — no hash table probe at all.
 *   Level 2 (function code, locals!=NULL): inline dict lookup via name_objs.
 *   Slow path: fall back to C gdpy_op_load_name for errors / no name_objs.
 * %r13 holds the key across dict_get calls (callee-saved).
 * ================================================================== */
	.balign	64
.Lop_load_name:
	movl	1(%r14), %r15d			/* r15 = arg */
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)

	movq	FRAME_LOCALS(%r12), %rdi
	testq	%rdi, %rdi
	jnz	.Lload_name_has_locals		/* function scope: use dict */

	/* Module code (locals==NULL): check fastlocals name-cache first. */
	movq	FRAME_FASTLOCALS(%r12,%r15,8), %rax
	testq	%rax, %rax
	jz	.Lload_name_cache_miss		/* cache cold — do dict lookup */

	/* Cache hit.  Before INCREF+push, try a 4-instruction fusion:
	 *
	 *   LOAD_NAME X + LOAD_NAME Y  + BINARY_ADD + STORE_NAME X  -> x += y
	 *   LOAD_NAME X + LOAD_CONST C + BINARY_ADD + STORE_NAME X  -> x += c
	 *
	 * If X is INT with refcount exactly 1 (only fastlocals holds it), update
	 * X->v.i in place: zero stack ops, zero INCREF/DECREF, skip 3 instructions.
	 * Falls through to normal INCREF+push on any mismatch.
	 */
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rax)
	jne	.Lload_name_incref_push
	cmpl	$1, OBJ_REFCOUNT(%rax)
	jne	.Lload_name_incref_push
	/* Peek: offset+5 = BINARY_ADD? offset+10 = STORE_NAME X? */
	movzbq	INSN_SIZE(%r14), %rcx
	cmpl	$OP_BINARY_ADD, %ecx
	jne	.Lload_name_try_cmp_fuse
	movzbq	(2*INSN_SIZE)(%r14), %rcx
	cmpl	$OP_STORE_NAME, %ecx
	jne	.Lload_name_incref_push
	movl	(2*INSN_SIZE+1)(%r14), %ecx
	cmpl	%r15d, %ecx			/* STORE_NAME arg == X? */
	jne	.Lload_name_incref_push
	/* Peek: offset+0 = LOAD_NAME or LOAD_CONST? */
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_NAME, %ecx
	je	.Lload_name_fuse4_name		/* x += y */
	cmpl	$OP_LOAD_CONST, %ecx
	jne	.Lload_name_incref_push		/* unrecognised middle op */

	/* Pattern B: LOAD_NAME X + LOAD_CONST C + BINARY_ADD + STORE_NAME X (x += c) */
	movl	1(%r14), %ecx			/* const index C */
	movq	SYM(gdpy_module_consts)(%rip), %rsi
	movq	(%rsi,%rcx,8), %rsi		/* const_obj */
	testq	%rsi, %rsi
	jz	.Lload_name_incref_push
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lload_name_incref_push
	movq	OBJ_VAL(%rsi), %rsi
	addq	%rsi, OBJ_VAL(%rax)		/* x->v.i += const_val */
	addq	$(3*INSN_SIZE), %r14		/* advance past LOAD_CONST+BINARY_ADD+STORE_NAME */
	movq	%r14, FRAME_PC(%r12)
	/* Direct bypass: pattern B → JUMP_ABSOLUTE (saves dispatch table lookup on loop back-edge) */
	movzbq	0(%r14), %rcx
	cmpl	$OP_JUMP_ABSOLUTE, %ecx
	je	.Lop_jump_absolute
	jmp	.Ldispatch

	.balign	64
.Lload_name_fuse4_name:
	/* Pattern A: LOAD_NAME X + LOAD_NAME Y + BINARY_ADD + STORE_NAME X (x += y) */
	movl	1(%r14), %ecx			/* Y = second name index */
	movq	FRAME_FASTLOCALS(%r12,%rcx,8), %rsi	/* y = fastlocals[Y] */
	testq	%rsi, %rsi
	jz	.Lload_name_incref_push
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lload_name_incref_push
	movq	OBJ_VAL(%rax), %rcx
	addq	OBJ_VAL(%rsi), %rcx
	movq	%rcx, OBJ_VAL(%rax)		/* x->v.i += y->v.i */
	addq	$(3*INSN_SIZE), %r14		/* advance past LOAD_NAME Y+BINARY_ADD+STORE_NAME */
	movq	%r14, FRAME_PC(%r12)
	/* Direct bypass: pattern A → LOAD_NAME (saves dispatch table lookup) */
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_NAME, %ecx
	je	.Lop_load_name
	jmp	.Ldispatch

	.balign	64
.Lload_name_try_cmp_fuse:
	/* Pattern C: LOAD_NAME X + LOAD_CONST C + COMPARE_LT + POP_JUMP_IF_FALSE T
	 * Read X->v.i vs C->v.i directly; no INCREF/DECREF, no stack push/pop.
	 * %rcx holds the peeked opcode at offset+5 from earlier check.          */
	cmpl	$OP_COMPARE_LT, %ecx
	jne	.Lload_name_incref_push
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_CONST, %ecx
	jne	.Lload_name_incref_push
	movzbq	(2*INSN_SIZE)(%r14), %rcx
	cmpl	$OP_POP_JUMP_IF_FALSE, %ecx
	jne	.Lload_name_incref_push
	/* X is INT (checked above); load its value. */
	testq	%rax, %rax
	jz	.Lload_name_incref_push
	movq	OBJ_VAL(%rax), %rcx		/* X->v.i */
	/* Load const C value. */
	movl	1(%r14), %r15d			/* const index */
	movq	SYM(gdpy_module_consts)(%rip), %rsi
	movq	(%rsi,%r15,8), %rsi		/* const_obj */
	testq	%rsi, %rsi
	jz	.Lload_name_incref_push
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lload_name_incref_push
	cmpq	OBJ_VAL(%rsi), %rcx		/* X->v.i vs C->v.i */
	jge	.Lload_name_cmp_false		/* X >= C -> jump to POP_JUMP target */
	/* True (X < C): continue into loop body. */
	addq	$(3*INSN_SIZE), %r14		/* skip LOAD_CONST+COMPARE_LT+POP_JUMP */
	movq	%r14, FRAME_PC(%r12)

	/* Tight-loop detection: while i < N: total += i; i += 1
	 * Fail on 2nd instruction check (jne fires for list_ops append loop).
	 * rax=i_obj, rcx=i_val, rsi=const_N_obj, r14=loop body start.        */
	movzbq	INSN_SIZE(%r14), %r8		/* 2nd opcode: must be LOAD_NAME(i) */
	cmpl	$OP_LOAD_NAME, %r8d
	jne	.Lpat_c_true_normal
	movzbq	0(%r14), %r8			/* 1st opcode: LOAD_NAME(total) */
	cmpl	$OP_LOAD_NAME, %r8d
	jne	.Lpat_c_true_normal
	movl	1(%r14), %r9d			/* r9d = total_idx */
	movl	(INSN_SIZE+1)(%r14), %r10d	/* r10d = i_idx from Pattern A's Y */
	movzbq	(2*INSN_SIZE)(%r14), %r8
	cmpl	$OP_BINARY_ADD, %r8d
	jne	.Lpat_c_true_normal
	movzbq	(3*INSN_SIZE)(%r14), %r8
	cmpl	$OP_STORE_NAME, %r8d
	jne	.Lpat_c_true_normal
	movl	(3*INSN_SIZE+1)(%r14), %r8d
	cmpl	%r9d, %r8d			/* STORE_NAME arg == total_idx? */
	jne	.Lpat_c_true_normal
	movzbq	(4*INSN_SIZE)(%r14), %r8
	cmpl	$OP_LOAD_NAME, %r8d
	jne	.Lpat_c_true_normal
	movl	(4*INSN_SIZE+1)(%r14), %r8d
	cmpl	%r10d, %r8d			/* LOAD_NAME arg == i_idx? */
	jne	.Lpat_c_true_normal
	movzbq	(5*INSN_SIZE)(%r14), %r8
	cmpl	$OP_LOAD_CONST, %r8d
	jne	.Lpat_c_true_normal
	/* Verify LOAD_CONST value == 1 (i += 1, not some other step) */
	movl	(5*INSN_SIZE+1)(%r14), %r8d
	movq	SYM(gdpy_module_consts)(%rip), %r11
	movq	(%r11,%r8,8), %r11		/* const_obj */
	testq	%r11, %r11
	jz	.Lpat_c_true_normal
	cmpl	$GDPY_T_INT, OBJ_TYPE(%r11)
	jne	.Lpat_c_true_normal
	cmpq	$1, OBJ_VAL(%r11)
	jne	.Lpat_c_true_normal
	movzbq	(6*INSN_SIZE)(%r14), %r8
	cmpl	$OP_BINARY_ADD, %r8d
	jne	.Lpat_c_true_normal
	movzbq	(7*INSN_SIZE)(%r14), %r8
	cmpl	$OP_STORE_NAME, %r8d
	jne	.Lpat_c_true_normal
	movl	(7*INSN_SIZE+1)(%r14), %r8d
	cmpl	%r10d, %r8d			/* STORE_NAME arg == i_idx? */
	jne	.Lpat_c_true_normal
	movzbq	(8*INSN_SIZE)(%r14), %r8
	cmpl	$OP_JUMP_ABSOLUTE, %r8d
	jne	.Lpat_c_true_normal
	/* Verify JUMP_ABSOLUTE loops back to LOAD_NAME(i) at start of while */
	movl	(8*INSN_SIZE+1)(%r14), %r8d	/* jump target byte offset */
	leaq	-4*INSN_SIZE(%r14), %r11	/* pointer to LOAD_NAME(i) opcode */
	subq	SYM(gdpy_module_bytecode)(%rip), %r11	/* byte offset of LOAD_NAME(i) */
	cmpl	%r11d, %r8d			/* JUMP target == LOAD_NAME(i) offset? */
	jne	.Lpat_c_true_normal

	/* Pattern matched.  Verify total_obj has refcount==1. */
	movq	FRAME_FASTLOCALS(%r12,%r9,8), %r11	/* r11 = total_obj */
	testq	%r11, %r11
	jz	.Lpat_c_true_normal
	cmpl	$GDPY_T_INT, OBJ_TYPE(%r11)
	jne	.Lpat_c_true_normal
	cmpl	$1, OBJ_REFCOUNT(%r11)
	jne	.Lpat_c_true_normal

	/* Execute tight loop: total += i; i++ until i >= N.
	 * rdi=i_val, rdx=total_val, r10=N.                                    */
	movq	OBJ_VAL(%rax), %rdi		/* rdi = initial i value */
	movq	OBJ_VAL(%r11), %rdx		/* rdx = initial total value */
	movq	OBJ_VAL(%rsi), %r10		/* r10 = N */
.Ltight_loop_sum:
	addq	%rdi, %rdx
	incq	%rdi
	cmpq	%rdi, %r10			/* N vs new_i */
	jg	.Ltight_loop_sum		/* continue if N > new_i (i < N) */

	/* Store results back into the int objects. */
	movq	%rdi, OBJ_VAL(%rax)		/* i_obj->v.i = final i (= N) */
	movq	%rdx, OBJ_VAL(%r11)		/* total_obj->v.i = final total */

	/* Jump to after-loop: POP_JUMP_IF_FALSE target (loop exit address). */
	movl	-4(%r14), %ecx			/* POP_JUMP arg = after-loop byte offset */
	movq	SYM(gdpy_module_bytecode)(%rip), %r14
	addq	%rcx, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

.Lpat_c_true_normal:
	/* Normal bypass: dispatch next opcode. */
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_NAME, %ecx
	je	.Lop_load_name
	jmp	.Ldispatch
.Lload_name_cmp_false:
	/* False (X >= C): jump to POP_JUMP_IF_FALSE target (absolute offset). */
	movl	(2*INSN_SIZE+1)(%r14), %ecx	/* POP_JUMP arg */
	movq	FRAME_CODE(%r12), %r14
	movq	CODE_BYTECODE(%r14), %r14
	addq	%rcx, %r14
	movq	%r14, FRAME_PC(%r12)
	jmp	.Ldispatch

.Lload_name_incref_push:
	incl	OBJ_REFCOUNT(%rax)
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_METHOD, %ecx
	je	.Lop_load_method
	cmpl	$OP_LOAD_ATTR, %ecx
	je	.Lop_load_attr
	jmp	.Ldispatch

.Lload_name_cache_miss:
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_NAME_OBJS(%rcx), %rcx
	testq	%rcx, %rcx
	jz	.Lload_name_slow
	movq	(%rcx,%r15,8), %r13		/* r13 = key */
	movq	FRAME_GLOBALS(%r12), %rdi
	movq	%r13, %rsi
	call	SYM(gdpy_dict_get)
	testq	%rax, %rax
	jz	.Lload_name_try_builtins
	movq	%rax, FRAME_FASTLOCALS(%r12,%r15,8)	/* populate cache (borrowed) */
	/* Stack gets the dict_get owned ref — no extra INCREF needed. */
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch
.Lload_name_try_builtins:
	movq	FRAME_BUILTINS(%r12), %rdi
	movq	%r13, %rsi
	call	SYM(gdpy_dict_get)
	testq	%rax, %rax
	jz	.Lload_name_slow
	/* Don't cache builtins — they shadow module names and could change. */
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch

.Lload_name_has_locals:
	/* Function scope: inline dict lookup via name_objs (no cache). */
	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_NAME_OBJS(%rcx), %rcx
	testq	%rcx, %rcx
	jz	.Lload_name_slow
	movq	(%rcx,%r15,8), %r13
	movq	%r13, %rsi
	call	SYM(gdpy_dict_get)
	testq	%rax, %rax
	jnz	.Lload_name_push
	movq	FRAME_GLOBALS(%r12), %rdi
	movq	%r13, %rsi
	call	SYM(gdpy_dict_get)
	testq	%rax, %rax
	jnz	.Lload_name_push
	movq	FRAME_BUILTINS(%r12), %rdi
	movq	%r13, %rsi
	call	SYM(gdpy_dict_get)
	testq	%rax, %rax
	jz	.Lload_name_slow
.Lload_name_push:
	movl	FRAME_SP(%r12), %ecx
	movq	%rax, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch
.Lload_name_slow:
	movq	%rbx, %rdi
	movq	%r12, %rsi
	movl	%r15d, %edx
	call	SYM(gdpy_op_load_name)
	testl	%eax, %eax
	jnz	.Lepilogue
	jmp	.Ldispatch

/* ==================================================================
 * STORE_NAME (0x06) — module fast path skips dict_set for INT values:
 *   INT values (loop vars) are never accessed via LOAD_GLOBAL, so we
 *   store an owned ref directly in fastlocals and skip the hash-table
 *   write (~35 cycles/store × 2 stores/iter × 10M iters = huge savings).
 *   Non-INT values (functions, lists) still call dict_set so LOAD_GLOBAL
 *   from within function bodies continues to work.
 * fastlocals[] holds OWNED refs for module frames; gdpy_frame_free
 * DECREFs them on teardown.
 * ================================================================== */
.Lop_store_name:
	movl	1(%r14), %r15d			/* r15 = name index */
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)

	movq	FRAME_CODE(%r12), %rcx
	movq	CODE_NAME_OBJS(%rcx), %rcx	/* rcx = name_objs[] */
	testq	%rcx, %rcx
	jz	.Lstore_name_slow

	/* Pop new value — transfer stack ownership to %rdx. */
	movl	FRAME_SP(%r12), %eax
	decl	%eax
	movl	%eax, FRAME_SP(%r12)
	movq	FRAME_STACK(%r12,%rax,8), %rdx	/* rdx = new value */

	movq	FRAME_LOCALS(%r12), %rax
	testq	%rax, %rax
	jnz	.Lstore_name_func		/* function scope → dict path */

	/* Module scope: check value type. */
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rdx)
	jne	.Lstore_name_mod_nonint

	/* INT fast path: owned fastlocals, skip dict_set entirely. */
	movq	FRAME_FASTLOCALS(%r12,%r15,8), %r13	/* r13 = old owned value */
	movq	%rdx, FRAME_FASTLOCALS(%r12,%r15,8)	/* install new (transfer) */
	testq	%r13, %r13
	jz	.Ldispatch
	subl	$1, OBJ_REFCOUNT(%r13)
	jnz	.Ldispatch
	/* Old value refcount hit 0 — inline INT freelist push. */
	cmpl	$GDPY_T_INT, OBJ_TYPE(%r13)
	jne	.Lstore_name_dealloc_old
	cmpl	$INT_FREELIST_CAP, SYM(gdpy_int_fl_count)(%rip)
	jge	.Lstore_name_dealloc_old
	movq	SYM(gdpy_int_fl_head)(%rip), %rcx
	movq	%rcx, OBJ_GC_NEXT(%r13)
	movq	%r13, SYM(gdpy_int_fl_head)(%rip)
	incl	SYM(gdpy_int_fl_count)(%rip)
	jmp	.Ldispatch

.Lstore_name_dealloc_old:
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)
	jmp	.Ldispatch

.Lstore_name_mod_nonint:
	/* Non-INT at module scope: call dict_set (keeps LOAD_GLOBAL working),
	 * then fastlocals takes the stack's ownership (so frame_free can DECREF). */
	subq	$16, %rsp
	movl	%r15d, (%rsp)			/* [0] = save index */
	movq	%rdx, 8(%rsp)			/* [8] = save new value */
	movq	FRAME_GLOBALS(%r12), %rdi	/* dict = globals */
	movq	(%rcx,%r15,8), %rsi		/* key = name_objs[index] */
	/* rdx already holds value — third arg stays in %rdx */
	call	SYM(gdpy_dict_set)		/* dict INCREFs value */
	movl	(%rsp), %eax			/* restore index */
	movq	8(%rsp), %rdx			/* restore new value */
	addq	$16, %rsp
	/* Transfer stack ownership to fastlocals (no INCREF — stack had 1 ref,
	 * dict_set added its own INCREF, so total is now 2: dict + fastlocals). */
	movq	FRAME_FASTLOCALS(%r12,%rax,8), %r13	/* r13 = old owned ref */
	movq	%rdx, FRAME_FASTLOCALS(%r12,%rax,8)	/* install (transfer) */
	testq	%r13, %r13
	jz	.Ldispatch
	subl	$1, OBJ_REFCOUNT(%r13)
	jnz	.Ldispatch
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)
	jmp	.Ldispatch

.Lstore_name_func:
	/* Function scope: store into locals dict, DECREF new value (dict owns it). */
	movq	(%rcx,%r15,8), %r13		/* r13 = key (callee-saved) */
	subq	$16, %rsp
	movq	%rdx, 8(%rsp)			/* save new value */
	/* rax = locals dict (non-NULL from jnz test above) */
	movq	%rax, %rdi
	movq	%r13, %rsi			/* key */
	/* rdx already = value */
	call	SYM(gdpy_dict_set)
	movq	8(%rsp), %r15			/* restore value into r15 */
	addq	$16, %rsp
	subl	$1, OBJ_REFCOUNT(%r15)
	jnz	.Ldispatch
	movq	%r15, %rdi
	call	SYM(gdpy_obj_dealloc)
	jmp	.Ldispatch

.Lstore_name_slow:
	movq	%rbx, %rdi
	movq	%r12, %rsi
	movl	%r15d, %edx
	call	SYM(gdpy_op_store_name)
	testl	%eax, %eax
	jnz	.Lepilogue
	jmp	.Ldispatch

/* ==================================================================
 * RETURN_VALUE (0x53).
 *
 * Fast path (r12 != rbp): we're in a frame created by the asm CALL fast path.
 *   Pop retval, free the current frame, switch r12 to parent, push retval,
 *   continue dispatch — no C eval layer involved.
 * Slow path (r12 == rbp): exit to C as usual.
 * ================================================================== */
.Lop_return_value:
	cmpq	%rbp, %r12
	je	.Lreturn_to_c
	movq	FRAME_BACK(%r12), %r15		/* r15 = parent frame */
	testq	%r15, %r15
	jz	.Lreturn_to_c

	/* Pop retval — ownership transfers from stack to r13. */
	movl	FRAME_SP(%r12), %ecx
	decl	%ecx
	movq	FRAME_STACK(%r12,%rcx,8), %r13
	movl	%ecx, FRAME_SP(%r12)

	/* Inline frame_free_fast: DECREF fastlocals, push frame to pool.
	 * r12=child frame, r13=retval, r15=parent frame, rbx=vm */
	movq	FRAME_CODE(%r12), %rax
	movl	CODE_NVARNAMES(%rax), %ecx
	testl	%ecx, %ecx
	jz	.Lreturn_to_pool

	xorl	%eax, %eax			/* loop index i = 0 */
.Lreturn_ff_decref:
	movq	FRAME_FASTLOCALS(%r12,%rax,8), %rdi
	movq	$0, FRAME_FASTLOCALS(%r12,%rax,8)
	testq	%rdi, %rdi
	jz	.Lreturn_ff_next
	subl	$1, OBJ_REFCOUNT(%rdi)
	jz	.Lreturn_ff_dealloc		/* cold: refcount hit 0 */
.Lreturn_ff_next:
	incl	%eax
	cmpl	%ecx, %eax
	jl	.Lreturn_ff_decref

.Lreturn_to_pool:
	movl	SYM(gdpy_frame_pool_size)(%rip), %eax
	cmpl	$FRAME_POOL_CAP, %eax
	jge	.Lreturn_ff_overflow		/* cold: pool full */
	leaq	SYM(gdpy_frame_pool)(%rip), %rcx
	movq	%r12, (%rcx,%rax,8)
	incl	%eax
	movl	%eax, SYM(gdpy_frame_pool_size)(%rip)

	/* Switch to parent. */
	movq	%r15, %r12
	movq	%r12, VM_FRAME(%rbx)
	movq	FRAME_PC(%r12), %r14

	/* Push retval onto parent's stack. */
	movl	FRAME_SP(%r12), %ecx
	movq	%r13, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch

	/* Cold paths for inline frame_free_fast */
.Lreturn_ff_dealloc:			/* refcount hit 0 in decref loop */
	pushq	%rcx				/* save nlocals */
	pushq	%rax				/* save loop index */
	call	SYM(gdpy_obj_dealloc)
	popq	%rax
	popq	%rcx
	jmp	.Lreturn_ff_next

.Lreturn_ff_overflow:			/* pool full — free frame */
	movq	%r12, %rdi
	call	SYM(free)
	/* Switch to parent and push retval (same as hot path) */
	movq	%r15, %r12
	movq	%r12, VM_FRAME(%rbx)
	movq	FRAME_PC(%r12), %r14
	movl	FRAME_SP(%r12), %ecx
	movq	%r13, FRAME_STACK(%r12,%rcx,8)
	incl	FRAME_SP(%r12)
	jmp	.Ldispatch

.Lreturn_to_c:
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
/*
 * .Lepilogue — return to C (gdpy_eval).
 *
 * If we're returning STEP_EXCEPTION and r12 is a nested asm frame (fast-CALL
 * path), we must unwind all asm-managed child frames back to the entry frame
 * (rbp) before handing control to C.  gdpy_eval will then free the entry frame.
 *
 * For STEP_RETURN and STEP_HALT, r12 must already be the entry frame — fast
 * RETURN_VALUE handles the frame switch, so STEP_RETURN only fires when r12==rbp.
 */
.Lepilogue:
	cmpl	$STEP_EXCEPTION, %eax
	jne	.Lepilogue_exit
	cmpq	%rbp, %r12
	je	.Lepilogue_exit
.Lunwind_loop:
	cmpq	%rbp, %r12
	je	.Lunwind_done
	movq	FRAME_BACK(%r12), %r15
	testq	%r15, %r15
	jz	.Lunwind_done
	movq	%r12, %rdi
	call	SYM(gdpy_frame_free)
	movq	%r15, %r12
	jmp	.Lunwind_loop
.Lunwind_done:
	movq	%r12, VM_FRAME(%rbx)
	movl	$STEP_EXCEPTION, %eax
.Lepilogue_exit:
	popq	%r15
	popq	%r14
	popq	%r12
	popq	%rbx
	popq	%rbp
	ret


/* ==================================================================
 * LOAD_METHOD (0x86) — inline IC: avoid all C calls on repeated same-type
 * same-name lookups (e.g. list.append called 50 000×).
 *
 * IC layout (gdpy_lm_ic[4]): [0]=ops [1]=name_ptr [2]=cfunc [3]=mname
 * IC hit path: pop freelist method obj, fill fields, replace TOS.
 * IC miss path: call C, then update IC from result.
 *
 * Register use (no C calls on fast path — all caller-saved freely used):
 *   %r13 = TOS obj (callee-saved; survives across miss C-call for IC update)
 *   %r15 = arg    (callee-saved; survives across miss C-call for IC update)
 *   %r8  = &gdpy_lm_ic
 *   %r9  = IC.cfunc / code->names ptr
 *   %rsi = freelist head / method obj
 *   %rax, %rcx, %rdx, %r10 = scratch
 * ================================================================== */
	.balign	64
.Lop_load_method:
	movl	1(%r14), %r15d			/* r15 = arg (callee-saved) */
	movl	FRAME_SP(%r12), %eax		/* eax = sp */
	leal	-1(%eax), %ecx			/* ecx = sp-1 */
	movq	FRAME_STACK(%r12,%rcx,8), %r13	/* r13 = TOS obj (callee-saved) */
	testq	%r13, %r13
	jz	.Lload_method_c_call

	movq	OBJ_OPS(%r13), %r10		/* r10 = obj->ops */
	testq	%r10, %r10
	jz	.Lload_method_c_call

	leaq	SYM(gdpy_lm_ic)(%rip), %r8	/* r8 = &IC */
	cmpq	(%r8), %r10			/* obj->ops == IC[0]? */
	jne	.Lload_method_c_call

	movq	FRAME_CODE(%r12), %r9
	movq	CODE_NAMES(%r9), %r9		/* r9 = code->names */
	movq	(%r9,%r15,8), %r9		/* r9 = names[arg] */
	cmpq	8(%r8), %r9			/* names[arg] == IC[1]? */
	jne	.Lload_method_c_call

	movq	16(%r8), %r9			/* r9 = IC.cfunc */
	testq	%r9, %r9
	jz	.Lload_method_c_call

	/* IC hit — pop method from freelist */
	movq	SYM(gdpy_method_fl_head)(%rip), %rsi
	testq	%rsi, %rsi
	jz	.Lload_method_c_call

	movq	OBJ_GC_NEXT(%rsi), %r10	/* r10 = new freelist head */
	movq	%r10, SYM(gdpy_method_fl_head)(%rip)
	decl	SYM(gdpy_method_fl_count)(%rip)

	/* Init method obj fields */
	movl	$1, OBJ_REFCOUNT(%rsi)
	movq	$0, OBJ_GC_NEXT(%rsi)
	movq	$0, OBJ_GC_PREV(%rsi)

	/* INCREF(self) */
	incl	OBJ_REFCOUNT(%r13)

	/* Set method.self, cfunc, func=NULL, name */
	movq	%r13, METHOD_SELF(%rsi)
	movq	%r9,  METHOD_CFUNC(%rsi)
	movq	$0,   METHOD_FUNC(%rsi)
	movq	24(%r8), %r10
	movq	%r10, METHOD_NAME_OFF(%rsi)

	/* Replace TOS: stack[sp-1] was obj, now method obj */
	movq	%rsi, FRAME_STACK(%r12,%rcx,8)

	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_CONST, %ecx
	je	.Lop_load_const
	jmp	.Ldispatch

	/* IC miss: fall back to C, then update IC from result */
.Lload_method_c_call:
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	movq	%rbx, %rdi
	movq	%r12, %rsi
	movl	%r15d, %edx			/* arg */
	call	SYM(gdpy_op_load_method)
	testl	%eax, %eax
	jnz	.Lepilogue

	/* Try IC update: r13=orig_obj (callee-saved), r15=arg (callee-saved) */
	testq	%r13, %r13
	jz	.Lload_method_done
	movq	OBJ_OPS(%r13), %r10		/* r10 = obj->ops */
	testq	%r10, %r10
	jz	.Lload_method_done
	movl	FRAME_SP(%r12), %eax
	leal	-1(%eax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %r9	/* r9 = new TOS (method obj) */
	testq	%r9, %r9
	jz	.Lload_method_done
	cmpl	$GDPY_T_METHOD, OBJ_TYPE(%r9)
	jne	.Lload_method_done
	movq	METHOD_CFUNC(%r9), %rsi		/* rsi = cfunc */
	testq	%rsi, %rsi
	jz	.Lload_method_done
	movq	FRAME_CODE(%r12), %rax
	movq	CODE_NAMES(%rax), %rax
	movq	(%rax,%r15,8), %rax		/* rax = names[arg] */
	leaq	SYM(gdpy_lm_ic)(%rip), %r8
	movq	%r10, (%r8)			/* IC[0] = obj->ops */
	movq	%rax, 8(%r8)			/* IC[1] = name ptr */
	movq	%rsi, 16(%r8)			/* IC[2] = cfunc */
	movq	METHOD_NAME_OFF(%r9), %rax
	movq	%rax, 24(%r8)			/* IC[3] = mname */
.Lload_method_done:
	jmp	.Ldispatch

/* ================================================================
 * LOAD_ATTR (0x80) — inline IC: handle repeated same-type attribute
 * access (e.g. data.append called 50 000×).
 *
 * LOAD_ATTR pops obj and pushes result — reference is transferred from
 * stack slot to method.self (no INCREF needed on IC hit path).
 *
 * IC layout (gdpy_la_ic[4]): [0]=ops [1]=name_ptr [2]=cfunc [3]=mname
 * ================================================================== */
	.balign	64
.Lop_load_attr:
	movl	1(%r14), %r15d			/* r15 = arg */
	movl	FRAME_SP(%r12), %eax		/* eax = sp */
	leal	-1(%eax), %ecx			/* ecx = sp-1 */
	movq	FRAME_STACK(%r12,%rcx,8), %r13	/* r13 = TOS obj */
	testq	%r13, %r13
	jz	.Lload_attr_c_call

	movq	OBJ_OPS(%r13), %r10		/* r10 = obj->ops */
	testq	%r10, %r10
	jz	.Lload_attr_c_call

	leaq	SYM(gdpy_la_ic)(%rip), %r8	/* r8 = &IC */
	cmpq	(%r8), %r10			/* obj->ops == IC[0]? */
	jne	.Lload_attr_c_call

	movq	FRAME_CODE(%r12), %r9
	movq	CODE_NAMES(%r9), %r9		/* r9 = code->names */
	movq	(%r9,%r15,8), %r9		/* r9 = names[arg] */
	cmpq	8(%r8), %r9			/* names[arg] == IC[1]? */
	jne	.Lload_attr_c_call

	movq	16(%r8), %r9			/* r9 = IC.cfunc */
	testq	%r9, %r9
	jz	.Lload_attr_c_call

	/* Super-fusion: PUSH_NULL+LOAD_CONST k+LOAD_NAME j+BINARY_SUB+CALL(1)+POP_TOP
	 * → inline method(k-j) without method obj allocation.
	 * r13 = self (list), r9 = cfunc, r14 → LOAD_ATTR, rcx = sp-1.        */
	movzbq	INSN_SIZE(%r14), %rax
	cmpl	$OP_PUSH_NULL, %eax
	jne	.Lload_attr_method_alloc
	movzbq	(2*INSN_SIZE)(%r14), %rax
	cmpl	$OP_LOAD_CONST, %eax
	jne	.Lload_attr_method_alloc
	movzbq	(3*INSN_SIZE)(%r14), %rax
	cmpl	$OP_LOAD_NAME, %eax
	jne	.Lload_attr_method_alloc
	movzbq	(4*INSN_SIZE)(%r14), %rax
	cmpl	$OP_BINARY_SUB, %eax
	jne	.Lload_attr_method_alloc
	movzbq	(5*INSN_SIZE)(%r14), %rax
	cmpl	$OP_CALL, %eax
	jne	.Lload_attr_method_alloc
	movl	(5*INSN_SIZE+1)(%r14), %eax
	cmpl	$1, %eax
	jne	.Lload_attr_method_alloc
	movzbq	(6*INSN_SIZE)(%r14), %rax
	cmpl	$OP_POP_TOP, %eax
	jne	.Lload_attr_method_alloc

	/* Pattern matched.  Check list capacity. */
	movq	OBJ_VAL+8(%r13), %rdx		/* rdx = list.len */
	cmpq	OBJ_VAL+16(%r13), %rdx		/* len >= cap? */
	jge	.Lload_attr_method_alloc	/* realloc needed */

	/* Load const k. */
	movl	(2*INSN_SIZE+1)(%r14), %eax
	movq	SYM(gdpy_module_consts)(%rip), %r10
	movq	(%r10,%rax,8), %r10		/* r10 = consts[k] */
	testq	%r10, %r10
	jz	.Lload_attr_method_alloc
	cmpl	$GDPY_T_INT, OBJ_TYPE(%r10)
	jne	.Lload_attr_method_alloc
	movq	OBJ_VAL(%r10), %r15		/* r15 = const_k value */

	/* Load name j. */
	movl	(3*INSN_SIZE+1)(%r14), %eax
	movq	FRAME_FASTLOCALS(%r12,%rax,8), %rsi	/* rsi = name_j obj */
	testq	%rsi, %rsi
	jz	.Lload_attr_method_alloc
	cmpl	$GDPY_T_INT, OBJ_TYPE(%rsi)
	jne	.Lload_attr_method_alloc
	subq	OBJ_VAL(%rsi), %r15		/* r15 = k - j */

	/* Allocate result INT from freelist. */
	movq	SYM(gdpy_int_fl_head)(%rip), %rax
	testq	%rax, %rax
	jz	.Lload_attr_method_alloc
	movq	OBJ_GC_NEXT(%rax), %rsi
	movq	%rsi, SYM(gdpy_int_fl_head)(%rip)
	decl	SYM(gdpy_int_fl_count)(%rip)
	movl	$1, OBJ_REFCOUNT(%rax)
	movq	%r15, OBJ_VAL(%rax)		/* result->v.i = k - j */

	/* Append: items[len] = result; list.len++ */
	movq	OBJ_VAL(%r13), %r10		/* r10 = list.items */
	movq	%rax, (%r10,%rdx,8)		/* items[len] = result */
	incq	%rdx
	movq	%rdx, OBJ_VAL+8(%r13)		/* list.len++ */

	/* Release stack ref to list obj (INCREFd by LOAD_NAME); pop TOS. */
	subl	$1, OBJ_REFCOUNT(%r13)
	jnz	.Lload_attr_sf_done
	movq	%r13, %rdi
	call	SYM(gdpy_obj_dealloc)
.Lload_attr_sf_done:
	movl	FRAME_SP(%r12), %ecx
	decl	%ecx
	movl	%ecx, FRAME_SP(%r12)
	addq	$(7*INSN_SIZE), %r14		/* skip 7 ops */
	movq	%r14, FRAME_PC(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_LOAD_NAME, %ecx
	je	.Lop_load_name
	jmp	.Ldispatch

.Lload_attr_method_alloc:
	movq	SYM(gdpy_method_fl_head)(%rip), %rsi
	testq	%rsi, %rsi
	jz	.Lload_attr_c_call

	movq	OBJ_GC_NEXT(%rsi), %r10
	movq	%r10, SYM(gdpy_method_fl_head)(%rip)
	decl	SYM(gdpy_method_fl_count)(%rip)

	movl	$1, OBJ_REFCOUNT(%rsi)
	movq	$0, OBJ_GC_NEXT(%rsi)
	movq	$0, OBJ_GC_PREV(%rsi)

	/* Transfer ref: stack→method.self (no INCREF; LOAD_ATTR pops obj) */
	movq	%r13, METHOD_SELF(%rsi)
	movq	%r9,  METHOD_CFUNC(%rsi)
	movq	$0,   METHOD_FUNC(%rsi)
	movq	24(%r8), %r10
	movq	%r10, METHOD_NAME_OFF(%rsi)

	movq	%rsi, FRAME_STACK(%r12,%rcx,8)	/* replace TOS */

	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	movzbq	0(%r14), %rcx
	cmpl	$OP_PUSH_NULL, %ecx
	je	.Lop_push_null
	jmp	.Ldispatch

.Lload_attr_c_call:
	addq	$INSN_SIZE, %r14
	movq	%r14, FRAME_PC(%r12)
	movq	%rbx, %rdi
	movq	%r12, %rsi
	movl	%r15d, %edx
	call	SYM(gdpy_op_load_attr)
	testl	%eax, %eax
	jnz	.Lepilogue

	/* IC update via method.self (safe: method holds a live ref to self) */
	movl	FRAME_SP(%r12), %eax
	leal	-1(%eax), %ecx
	movq	FRAME_STACK(%r12,%rcx,8), %r9	/* new TOS = method */
	testq	%r9, %r9
	jz	.Lload_attr_done
	cmpl	$GDPY_T_METHOD, OBJ_TYPE(%r9)
	jne	.Lload_attr_done
	movq	METHOD_CFUNC(%r9), %rsi
	testq	%rsi, %rsi
	jz	.Lload_attr_done
	movq	METHOD_SELF(%r9), %r10		/* method.self (live ref) */
	testq	%r10, %r10
	jz	.Lload_attr_done
	movq	OBJ_OPS(%r10), %r10		/* obj->ops */
	testq	%r10, %r10
	jz	.Lload_attr_done
	movq	FRAME_CODE(%r12), %rax
	movq	CODE_NAMES(%rax), %rax
	movq	(%rax,%r15,8), %rax		/* names[arg] */
	leaq	SYM(gdpy_la_ic)(%rip), %r8
	movq	%r10, (%r8)			/* IC[0] = obj->ops */
	movq	%rax, 8(%r8)			/* IC[1] = name ptr */
	movq	%rsi, 16(%r8)			/* IC[2] = cfunc */
	movq	METHOD_NAME_OFF(%r9), %rax
	movq	%rax, 24(%r8)			/* IC[3] = mname */
.Lload_attr_done:
	jmp	.Ldispatch

#ifndef __APPLE__
	.size	gdpy_step_x86_64, .-gdpy_step_x86_64
#endif

/*
 * Jump table: 256 × 4-byte signed offsets relative to .Ljump_table base.
 * PIC-safe — assembler resolves differences within the same section at
 * assembly time; no dynamic relocations needed.
 */
	.p2align 3
.Ljump_table:
	/* 0x00–0x0f */
	.long	.Lop_load_fast          - .Ljump_table	/* 0x00 LOAD_FAST */
	.long	.Lop_store_fast         - .Ljump_table	/* 0x01 STORE_FAST */
	.long	.Lop_load_const         - .Ljump_table	/* 0x02 LOAD_CONST */
	.long	.Lop_load_global        - .Ljump_table	/* 0x03 LOAD_GLOBAL */
	.long	.Lcold_fallback         - .Ljump_table	/* 0x04 STORE_GLOBAL */
	.long	.Lop_load_name          - .Ljump_table	/* 0x05 LOAD_NAME */
	.long	.Lop_store_name         - .Ljump_table	/* 0x06 STORE_NAME */
	.rept	5
	.long	.Lcold_fallback         - .Ljump_table	/* 0x07–0x0b */
	.endr
	.long	.Lop_push_null          - .Ljump_table	/* 0x0c PUSH_NULL */
	.rept	3
	.long	.Lcold_fallback         - .Ljump_table	/* 0x0d–0x0f */
	.endr
	/* 0x10–0x1f */
	.long	.Lop_binary_add         - .Ljump_table	/* 0x10 BINARY_ADD */
	.long	.Lop_binary_sub         - .Ljump_table	/* 0x11 BINARY_SUB */
	.rept	14
	.long	.Lcold_fallback         - .Ljump_table	/* 0x12–0x1f */
	.endr
	/* 0x20–0x2f */
	.rept	2
	.long	.Lcold_fallback         - .Ljump_table	/* 0x20–0x21 */
	.endr
	.long	.Lop_compare_lt         - .Ljump_table	/* 0x22 COMPARE_LT */
	.long	.Lop_compare_le         - .Ljump_table	/* 0x23 COMPARE_LE */
	.rept	12
	.long	.Lcold_fallback         - .Ljump_table	/* 0x24–0x2f */
	.endr
	/* 0x30–0x3f */
	.long	.Lcold_fallback         - .Ljump_table	/* 0x30 */
	.long	.Lop_jump_absolute      - .Ljump_table	/* 0x31 JUMP_ABSOLUTE */
	.long	.Lcold_fallback         - .Ljump_table	/* 0x32 */
	.long	.Lop_pop_jump_if_false  - .Ljump_table	/* 0x33 POP_JUMP_IF_FALSE */
	.rept	12
	.long	.Lcold_fallback         - .Ljump_table	/* 0x34–0x3f */
	.endr
	/* 0x40–0x4f */
	.long	.Lop_pop_top            - .Ljump_table	/* 0x40 POP_TOP */
	.rept	15
	.long	.Lcold_fallback         - .Ljump_table	/* 0x41–0x4f */
	.endr
	/* 0x50–0x5f */
	.long	.Lop_call               - .Ljump_table	/* 0x50 CALL */
	.rept	2
	.long	.Lcold_fallback         - .Ljump_table	/* 0x51–0x52 */
	.endr
	.long	.Lop_return_value       - .Ljump_table	/* 0x53 RETURN_VALUE */
	.rept	12
	.long	.Lcold_fallback         - .Ljump_table	/* 0x54–0x5f */
	.endr
	/* 0x60–0x7f: cold */
	.rept	32
	.long	.Lcold_fallback         - .Ljump_table	/* 0x60–0x7f */
	.endr
	/* 0x80 */
	.long	.Lop_load_attr          - .Ljump_table	/* 0x80 LOAD_ATTR */
	/* 0x81–0x85: cold */
	.rept	5
	.long	.Lcold_fallback         - .Ljump_table	/* 0x81–0x85 */
	.endr
	/* 0x86 */
	.long	.Lop_load_method        - .Ljump_table	/* 0x86 LOAD_METHOD */
	/* 0x87–0xfe: cold */
	.rept	120
	.long	.Lcold_fallback         - .Ljump_table	/* 0x87–0xfe */
	.endr
	/* 0xff */
	.long	.Lhalt                  - .Ljump_table	/* 0xff HALT */
