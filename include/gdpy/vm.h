/*
 * vm.h — GDPy virtual machine state.
 *
 * struct gdpy_frame is a single call frame (one function invocation).
 * struct gdpy_vm holds the entire interpreter state.
 *
 * The "gradient descent state" lives here: op_freq[] tracks how many
 * times each opcode has been executed. The gradient engine uses this
 * to re-sort the dispatch chain when GDPY_GD_SORT_INTERVAL is reached.
 */

#ifndef GDPY_VM_H
#define GDPY_VM_H

#include "common.h"
#include "object.h"

/* ---------- exception tracking --------------------------------------- */

struct gdpy_exc_state {
	struct gdpy_obj	*type;
	struct gdpy_obj	*value;
	bool		 active;
};

/* ---------- block (try/except/finally/with) stack -------------------- */

#define GDPY_BLOCK_EXCEPT	1
#define GDPY_BLOCK_FINALLY	2
#define GDPY_BLOCK_WITH		3
#define GDPY_BLOCK_LOOP		4

struct gdpy_block {
	int	 type;
	uint8_t	*handler;	/* PC of handler */
	int	 stack_level;	/* value stack level at PUSH_BLOCK */
};

#define GDPY_MAX_BLOCKS		20

/* ---------- execution frame ------------------------------------------ */

struct gdpy_frame {
	struct gdpy_frame *back;	/* caller's frame (NULL at module level) */
	struct gdpy_code  *code;	/* code object being executed */
	uint8_t		  *pc;		/* program counter into code->code */
	struct gdpy_obj   *globals;	/* module globals dict */
	struct gdpy_obj   *locals;	/* locals dict (NULL = use fastlocals) */
	struct gdpy_obj   *builtins;	/* builtins dict */

	/* Value stack: grows upward; sp points to one past TOS */
	struct gdpy_obj	  *stack[GDPY_MAX_STACK];
	int		   sp;
	int		   nvarnames;	/* cached code->nvarnames — same cache line as sp */

	/* Fast locals (nlocals slots, indexed by varname index) */
	struct gdpy_obj	  *fastlocals[GDPY_MAX_LOCALS];

	/* Cell and free variables for closures */
	struct gdpy_obj	  *cells[64];
	int		   ncells;

	/* Exception handling block stack */
	struct gdpy_block  blocks[GDPY_MAX_BLOCKS];
	int		   block_depth;

	/* Current exception in this frame */
	struct gdpy_exc_state exc;

	int		   depth;	/* call depth (for recursion limit) */

	/* Pending keyword argument names from KW_NAMES opcode (NULL if none) */
	struct gdpy_obj   *pending_kwnames;
};

/* ---------- interpreter state ---------------------------------------- */

struct gdpy_vm {
	/* Execution state */
	struct gdpy_frame *frame;	/* current (innermost) frame */

	/* Global exception state (propagated across frames) */
	struct gdpy_exc_state exc;

	/* Interpreter globals (builtins, sys, etc.) */
	struct gdpy_obj	*builtins;	/* dict */
	struct gdpy_obj	*sys_modules;	/* dict of module name → module */
	struct gdpy_obj	*main_module;	/* __main__ module */

	/* Gradient-descent profile: cumulative opcode frequencies */
	uint64_t	 op_freq[256];
	uint64_t	 total_steps;

	/*
	 * Dispatch table: array of handler function pointers, indexed
	 * by opcode. The gradient engine may reorder this to place
	 * hot opcodes first in the if-chain approximation.
	 *
	 * On architectures with computed-goto support, this is the
	 * direct-threading label array. On others it drives the
	 * sorted if-chain.
	 */
	void		*dispatch_table[256];

	/* GC state */
	struct gdpy_obj	*gc_head;	/* head of all live objects */
	size_t		 gc_count;
	size_t		 gc_threshold;

	/* Interned strings table */
	struct gdpy_dict *intern_table;

	/* Small integer cache: -5 to 256 */
	struct gdpy_obj	 *int_cache[262];

	/* Heteris AI tile availability (RISC-V targets only) */
	bool		  has_heteris_ai;
	uint32_t	  heteris_tile_mask;	/* bitmask of available tiles */
};

/* ---------- stack operations (inline for hot path) ------------------- */

static inline void gdpy_push(struct gdpy_frame *f, struct gdpy_obj *v)
{
	f->stack[f->sp++] = v;
}

static inline struct gdpy_obj *gdpy_pop(struct gdpy_frame *f)
{
	return f->stack[--f->sp];
}

static inline struct gdpy_obj *gdpy_peek(struct gdpy_frame *f, int delta)
{
	return f->stack[f->sp - 1 - delta];
}

static inline void gdpy_set_top(struct gdpy_frame *f, struct gdpy_obj *v)
{
	f->stack[f->sp - 1] = v;
}

#define GDPY_TOS(f)	gdpy_peek((f), 0)
#define GDPY_TOS1(f)	gdpy_peek((f), 1)
#define GDPY_TOS2(f)	gdpy_peek((f), 2)

/* ---------- VM lifecycle --------------------------------------------- */

struct gdpy_vm *gdpy_vm_create(void);
void		gdpy_vm_destroy(struct gdpy_vm *vm);
int		gdpy_vm_init_builtins(struct gdpy_vm *vm);
int		gdpy_vm_detect_heteris(struct gdpy_vm *vm);

/* ---------- frame management ----------------------------------------- */

struct gdpy_frame *gdpy_frame_new(struct gdpy_vm *vm,
				  struct gdpy_code *code,
				  struct gdpy_obj *globals,
				  struct gdpy_obj *locals);
void		   gdpy_frame_free(struct gdpy_frame *frame);

/* Fast variants for the asm call path — skip cold cache lines. */
struct gdpy_frame *gdpy_frame_new_fast(struct gdpy_vm *vm,
				       struct gdpy_code *code,
				       struct gdpy_obj *globals);
void		   gdpy_frame_free_fast(struct gdpy_frame *frame);

/* Frame pool — exposed for inline asm in dispatch.S. */
#define GDPY_FRAME_POOL_CAP 64
extern struct gdpy_frame *gdpy_frame_pool[GDPY_FRAME_POOL_CAP];
extern int                gdpy_frame_pool_size;

/* ---------- exception helpers ---------------------------------------- */

void gdpy_vm_set_exc(struct gdpy_vm *vm, const char *type,
		     const char *fmt, ...);
void gdpy_vm_clear_exc(struct gdpy_vm *vm);
bool gdpy_vm_has_exc(struct gdpy_vm *vm);

#endif /* GDPY_VM_H */
