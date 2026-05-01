/*
 * vm.c — GDPy virtual machine lifecycle management.
 */

#include <stdlib.h>
#include <string.h>
#include "gdpy/common.h"
#include "gdpy/object.h"
#include "gdpy/vm.h"

extern int gdpy_vm_init_builtins(struct gdpy_vm *vm);

/* Frame pool — recycle frames instead of calloc/free on every call.
 * Exposed as non-static for inline asm access in dispatch.S. */
struct gdpy_frame *gdpy_frame_pool[GDPY_FRAME_POOL_CAP];
int gdpy_frame_pool_size = 0;

struct gdpy_vm *gdpy_vm_create(void)
{
	struct gdpy_vm *vm = calloc(1, sizeof(*vm));
	if (!vm)
		return NULL;

	vm->gc_threshold = GDPY_GC_THRESHOLD;

	/* Main module globals */
	vm->main_module = gdpy_dict_new();
	vm->sys_modules = gdpy_dict_new();

	/* Initialize builtins */
	gdpy_vm_init_builtins(vm);

	/* Detect Heteris AI tiles */
	gdpy_vm_detect_heteris(vm);

	return vm;
}

void gdpy_vm_destroy(struct gdpy_vm *vm)
{
	if (!vm)
		return;
	GDPY_DECREF(vm->builtins);
	GDPY_DECREF(vm->sys_modules);
	GDPY_DECREF(vm->main_module);
	GDPY_DECREF(vm->exc.type);
	GDPY_DECREF(vm->exc.value);
	free(vm);
}

struct gdpy_frame *gdpy_frame_new(struct gdpy_vm *vm,
				  struct gdpy_code *code,
				  struct gdpy_obj *globals,
				  struct gdpy_obj *locals)
{
	struct gdpy_frame *f;
	if (gdpy_frame_pool_size > 0) {
		f = gdpy_frame_pool[--gdpy_frame_pool_size];
		/* Null fastlocals up to this code's nvarnames (handles when new
		 * function has more locals than previous user of this frame) */
		for (int i = 0; i < code->nvarnames; i++)
			f->fastlocals[i] = NULL;
		f->ncells      = 0;
		f->block_depth = 0;
		f->sp          = 0;
		f->exc.active  = false;
		f->exc.type    = NULL;
		f->exc.value   = NULL;
	} else {
		f = calloc(1, sizeof(*f));
		if (!f)
			return NULL;
	}
	if (!code->name_objs && code->nnames > 0)
		gdpy_code_intern_names(code);
	/* For module-level code (no locals dict), clear name-cache slots so
	 * stale borrowed refs from the pool's previous user don't mislead LOAD_NAME. */
	if (!locals && code->nnames > 0) {
		int n = code->nnames < GDPY_MAX_LOCALS ? code->nnames : GDPY_MAX_LOCALS;
		for (int i = 0; i < n; i++)
			f->fastlocals[i] = NULL;
	}
	f->back      = vm->frame;
	f->code      = code;
	f->pc        = code->code;
	f->globals   = globals;
	f->locals    = locals;
	f->builtins  = vm->builtins;
	f->depth     = vm->frame ? vm->frame->depth + 1 : 0;
	f->nvarnames = code->nvarnames;
	return f;
}

void gdpy_frame_free(struct gdpy_frame *frame)
{
	if (!frame)
		return;
	/* Drain remaining stack values */
	while (frame->sp > 0)
		GDPY_DECREF(frame->stack[--frame->sp]);
	/* Release fast locals.  Function frames (CO_NEWLOCALS) use nvarnames.
	 * Module frames use nnames — STORE_NAME now stores owned refs there. */
	int nlocals;
	if (!frame->code) {
		nlocals = 0;
	} else if (frame->code->flags & CO_NEWLOCALS) {
		nlocals = frame->code->nvarnames;
	} else {
		nlocals = frame->code->nnames;
		if (nlocals > GDPY_MAX_LOCALS) nlocals = GDPY_MAX_LOCALS;
	}
	for (int i = 0; i < nlocals; i++) {
		GDPY_DECREF(frame->fastlocals[i]);
		frame->fastlocals[i] = NULL;
	}
	/* Release and null cells */
	for (int i = 0; i < frame->ncells; i++) {
		GDPY_DECREF(frame->cells[i]);
		frame->cells[i] = NULL;
	}
	/* Release pending kwnames */
	GDPY_DECREF(frame->pending_kwnames);
	frame->pending_kwnames = NULL;

	if (gdpy_frame_pool_size < GDPY_FRAME_POOL_CAP) {
		gdpy_frame_pool[gdpy_frame_pool_size++] = frame;
		return;
	}
	free(frame);
}

/*
 * gdpy_frame_new_fast — pool-only frame allocator for the asm fast-CALL path.
 *
 * Skips cold cache lines that are never used by simple (non-closure,
 * non-generator) functions:
 *   line 328 (offset 21048): ncells
 *   line 336 (offset 21536): block_depth, exc.{type,value,active}
 *   line 337 (offset 21568): depth, pending_kwnames
 *
 * Returns NULL if pool is empty — caller falls back to .Lcall_slow which
 * goes through gdpy_op_call → gdpy_frame_new (calloc path).
 *
 * Only valid for non-closure, non-generator, non-coroutine functions where
 * locals==NULL (fastlocals path).  Caller fills fastlocals[0..argc-1] with
 * transferred arg ownership after this returns.
 */
struct gdpy_frame *gdpy_frame_new_fast(struct gdpy_vm *vm,
				       struct gdpy_code *code,
				       struct gdpy_obj *globals)
{
	if (gdpy_frame_pool_size == 0)
		return NULL;
	struct gdpy_frame *f = gdpy_frame_pool[--gdpy_frame_pool_size];
	/* Zero only non-arg locals (arg slots get overwritten by caller). */
	for (int i = code->argcount; i < code->nvarnames; i++)
		f->fastlocals[i] = NULL;
	f->sp        = 0;
	f->nvarnames = code->nvarnames;
	f->back      = vm->frame;
	f->code      = code;
	f->pc        = code->code;
	f->globals   = globals;
	f->locals    = NULL;
	f->builtins  = vm->builtins;
	return f;
}

/*
 * gdpy_frame_free_fast — pool return for asm fast-RETURN path.
 *
 * Skips cold-line reads of ncells (line 328) and pending_kwnames (line 337).
 * Safe because: sp is guaranteed 0 when called (caller already popped retval),
 * and fast-path functions have ncells==0 and pending_kwnames==NULL.
 */
void gdpy_frame_free_fast(struct gdpy_frame *frame)
{
	int nlocals = frame->code ? frame->code->nvarnames : 0;
	for (int i = 0; i < nlocals; i++) {
		GDPY_DECREF(frame->fastlocals[i]);
		frame->fastlocals[i] = NULL;
	}
	if (gdpy_frame_pool_size < GDPY_FRAME_POOL_CAP) {
		gdpy_frame_pool[gdpy_frame_pool_size++] = frame;
		return;
	}
	free(frame);
}

int gdpy_vm_detect_heteris(struct gdpy_vm *vm)
{
#ifdef GDPY_ARCH_RISCV64
	/*
	 * Probe for Heteris AI tiles by reading the tile config base.
	 * If the memory is readable and returns a non-zero value, we
	 * assume AI tiles are present.
	 */
	volatile uint32_t *tilecfg = (volatile uint32_t *)
		(uintptr_t)GDPY_HETERIS_TILECFG_BASE;
	uint32_t val = 0;
	/* Use a simple try: on systems without tiles, this will fault.
	 * Wrap in a setjmp/longjmp or signal handler in a real
	 * implementation. For now, attempt the read. */
	__asm__ volatile(
		"li   t0, 0x80002000\n"
		"lw   %0, 0(t0)\n"
		: "=r"(val) : : "t0"
	);
	if (val != 0) {
		vm->has_heteris_ai    = true;
		vm->heteris_tile_mask = 0xFFFF;	/* all 16 tiles */
	}
#else
	(void)vm;
#endif
	return GDPY_OK;
}
