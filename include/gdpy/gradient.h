/*
 * gradient.h — GDPy gradient descent execution engine.
 *
 * The interpreter loop is framed as gradient descent over the space
 * of VM states:
 *
 *   loss(state)    = 0 when the frame has returned, positive otherwise
 *   gradient(state)= the bytecode instruction at state.pc
 *   step(state)    = apply that instruction, advancing state
 *
 * The "bash if statement" dispatch is the gradient direction selector:
 * a linear chain of if-tests that maps opcode → handler. After
 * GDPY_GD_WARMUP_STEPS executions, handlers are sorted by frequency
 * so that the most-executed opcodes are tested first, minimizing the
 * average number of comparisons per step (descending the loss).
 *
 * The assembly backends (dispatch.S) implement the hot inner loop
 * using direct threading: each handler fetches the next opcode and
 * jumps directly to its handler without returning to a central loop.
 *
 * On Heteris targets, AI tiles are used to accelerate:
 *   - List/array element-wise operations (matrix ops on tiles)
 *   - Gradient frequency estimation (tile-based histogram update)
 */

#ifndef GDPY_GRADIENT_H
#define GDPY_GRADIENT_H

#include "common.h"
#include "vm.h"
#include "object.h"

/* ---------- result codes from a single gradient step ----------------- */

#define GDPY_STEP_CONTINUE	0	/* normal: keep stepping */
#define GDPY_STEP_RETURN	1	/* RETURN_VALUE encountered */
#define GDPY_STEP_YIELD		2	/* YIELD_VALUE encountered */
#define GDPY_STEP_EXCEPTION	3	/* exception raised */
#define GDPY_STEP_HALT		4	/* HALT opcode */

/* ---------- the gradient engine API ---------------------------------- */

/*
 * gdpy_eval() — run the current frame to completion.
 *
 * Returns the return value of the frame, or NULL with vm->exc set
 * on exception. Consumes the frame.
 */
struct gdpy_obj *gdpy_eval(struct gdpy_vm *vm, struct gdpy_frame *frame);

/*
 * gdpy_call() — call a callable object with arguments.
 *
 * Handles both Python functions and C built-ins.
 */
struct gdpy_obj *gdpy_call(struct gdpy_vm *vm, struct gdpy_obj *callable,
			   struct gdpy_obj **args, int argc,
			   struct gdpy_obj **kwnames,
			   struct gdpy_obj **kwvalues, int kwc);

/*
 * gdpy_call_simple() — call with positional args only (convenience).
 */
struct gdpy_obj *gdpy_call_simple(struct gdpy_vm *vm,
				  struct gdpy_obj *callable,
				  struct gdpy_obj **args, int argc);
struct gdpy_obj *gdpy_call_with_locals(struct gdpy_vm *vm,
				       struct gdpy_obj *callable,
				       struct gdpy_obj *locals);

/* ---------- gradient step (the core dispatch function) -------------- */

/*
 * gdpy_step() — execute exactly one instruction.
 *
 * This is the C fallback. The assembly dispatch.S overrides this on
 * supported architectures for the hot path.
 *
 * Returns GDPY_STEP_* code.
 */
int gdpy_step(struct gdpy_vm *vm, struct gdpy_frame *frame);

/*
 * Architecture-specific hot-path dispatch.
 *
 * gdpy_step_x86_64 / _aarch64 / _riscv64 / _heteris each handle the
 * most frequent opcodes inline in assembly (the "gradient descent bash
 * if statement" chain) and fall back to gdpy_step() for cold opcodes.
 *
 * GDPY_STEP_ARCH expands to the right function for the current target,
 * or to gdpy_step() when no assembly backend is available.
 */
#if defined(GDPY_ARCH_X86_64)
int gdpy_step_x86_64(struct gdpy_vm *vm, struct gdpy_frame *frame);
#  define GDPY_STEP_ARCH  gdpy_step_x86_64
#elif defined(GDPY_ARCH_AARCH64)
int gdpy_step_aarch64(struct gdpy_vm *vm, struct gdpy_frame *frame);
#  define GDPY_STEP_ARCH  gdpy_step_aarch64
#elif defined(GDPY_ARCH_RISCV64)
#  if defined(GDPY_HETERIS)
int gdpy_step_heteris(struct gdpy_vm *vm, struct gdpy_frame *frame);
#    define GDPY_STEP_ARCH  gdpy_step_heteris
#  else
int gdpy_step_riscv64(struct gdpy_vm *vm, struct gdpy_frame *frame);
#    define GDPY_STEP_ARCH  gdpy_step_riscv64
#  endif
#else
#  define GDPY_STEP_ARCH  gdpy_step
#endif

/* ---------- adaptive dispatch ---------------------------------------- */

/*
 * gdpy_gd_update_profile() — record that opcode was executed.
 * Called after every step; cheap (single array increment).
 */
static inline void gdpy_gd_update_profile(struct gdpy_vm *vm, uint8_t opcode)
{
	vm->op_freq[opcode]++;
	vm->total_steps++;
}

/*
 * gdpy_gd_should_resort() — true when it's time to re-sort the dispatch chain.
 */
static inline bool gdpy_gd_should_resort(struct gdpy_vm *vm)
{
	return (vm->total_steps % GDPY_GD_SORT_INTERVAL) == 0 &&
	       vm->total_steps >= GDPY_GD_WARMUP_STEPS;
}

/*
 * gdpy_gd_resort() — re-sort the dispatch table by observed frequency.
 * This is the actual gradient descent step: it reduces the expected
 * number of if-comparisons per dispatch proportional to opcode entropy.
 */
void gdpy_gd_resort(struct gdpy_vm *vm);

/* ---------- individual opcode handlers -------------------------------- */
/*
 * These implement the gradient step for each opcode.
 * They are called from gdpy_step() and from the assembly dispatch.S
 * via the dispatch table. Each returns GDPY_STEP_*.
 */

int gdpy_op_load_fast(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_store_fast(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_load_const(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_load_global(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_store_global(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_load_name(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_store_name(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_delete_name(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_load_attr(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_store_attr(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_load_subscr(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_store_subscr(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_add(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_sub(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_mul(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_div(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_mod(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_pow(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_floor_div(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_matmul(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_and(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_or(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_xor(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_lshift(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_binary_rshift(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_unary_neg(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_unary_not(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_unary_invert(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_unary_pos(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_compare(struct gdpy_vm *, struct gdpy_frame *, uint8_t cmp_op);
int gdpy_op_jump_forward(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_jump_absolute(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_pop_jump_if_true(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_pop_jump_if_false(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_pop_top(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_dup_top(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_rot_two(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_rot_three(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_call(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_call_function_ex(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_return_value(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_make_function(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_build_list(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_build_tuple(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_build_dict(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_build_set(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_build_string(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_list_append(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_set_add(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_map_add(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_get_iter(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_for_iter(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_unpack_sequence(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_push_block(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_pop_block(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_raise_varargs(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_import_name(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_import_from(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_make_class(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_format_value(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_assert_fail(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_get_len(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_push_null(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_load_method(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_load_deref(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_store_deref(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_make_cell(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_copy_free_vars(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);
int gdpy_op_yield_value(struct gdpy_vm *, struct gdpy_frame *);
int gdpy_op_send(struct gdpy_vm *, struct gdpy_frame *, uint32_t arg);

/* ---------- Heteris AI tile acceleration ----------------------------- */

#ifdef GDPY_ARCH_RISCV64
/*
 * On Heteris, list element-wise ops can be dispatched to AI tiles.
 * Returns true if the operation was handled by a tile, false to
 * fall back to the scalar implementation.
 */
bool gdpy_heteris_try_list_binop(struct gdpy_vm *vm,
				 struct gdpy_obj *a,
				 struct gdpy_obj *b,
				 uint8_t op,
				 struct gdpy_obj **result);

/* Submit a frequency histogram update to tile 0 */
void gdpy_heteris_update_freq(struct gdpy_vm *vm, uint8_t opcode);
#endif

#endif /* GDPY_GRADIENT_H */
