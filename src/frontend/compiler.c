/*
 * compiler.c — AST-to-GDPy-bytecode compiler.
 *
 * Walks the AST produced by parser.c and emits GDPy bytecode into a
 * gdpy_code object. Each AST node kind corresponds to a sequence of
 * gradient steps (opcodes).
 *
 * Scope analysis: the compiler does a two-pass approach — first
 * identifies free variables for closure cells, then emits bytecode.
 * For simplicity, non-closures use LOAD_NAME / STORE_NAME at module
 * level and LOAD_FAST / STORE_FAST inside functions.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <assert.h>
#include "gdpy/common.h"
#include "gdpy/object.h"
#include "gdpy/bytecode.h"
#include "gdpy/compiler.h"

/* ---------- compiler context ------------------------------------------ */

static int compiler_init(struct gdpy_compiler *c, const char *filename,
			  const char *name, struct gdpy_compiler *parent)
{
	memset(c, 0, sizeof(*c));
	c->parent = parent;
	c->depth  = parent ? parent->depth + 1 : 0;

	/* Allocate code object */
	struct gdpy_obj *cobj = gdpy_code_new();
	if (!cobj)
		return GDPY_ERR_NOMEM;
	c->code = cobj->v.code;
	c->code->filename    = filename;
	c->code->name        = name ? strdup(name) : "<module>";
	c->code->stacksize   = 64;	/* initial estimate */
	c->code->flags       = CO_OPTIMIZED | CO_NEWLOCALS;

	/* Initial bytecode buffer */
	c->bc_cap    = 256;
	c->bytecode  = malloc(c->bc_cap);

	c->consts_cap = 16;
	c->consts     = malloc((size_t)c->consts_cap * sizeof(*c->consts));

	c->names_cap  = 16;
	c->names      = malloc((size_t)c->names_cap * sizeof(*c->names));

	c->varnames_cap = 16;
	c->varnames     = malloc((size_t)c->varnames_cap * sizeof(*c->varnames));

	c->freevars = malloc(8 * sizeof(*c->freevars));
	c->cellvars = malloc(8 * sizeof(*c->cellvars));

	if (!c->bytecode || !c->consts || !c->names || !c->varnames ||
	    !c->freevars || !c->cellvars)
		return GDPY_ERR_NOMEM;
	return GDPY_OK;
}

/* ---------- emit helpers --------------------------------------------- */

static void emit_byte(struct gdpy_compiler *c, uint8_t b)
{
	if (c->bc_len + 1 > c->bc_cap) {
		c->bc_cap *= 2;
		c->bytecode = realloc(c->bytecode, c->bc_cap);
	}
	c->bytecode[c->bc_len++] = b;
}

/* Emit a 5-byte instruction: opcode + 4-byte LE argument */
static size_t emit(struct gdpy_compiler *c, uint8_t opcode, uint32_t arg)
{
	size_t pos = c->bc_len;
	if (c->bc_len + GDPY_INSN_SIZE > c->bc_cap) {
		c->bc_cap = (c->bc_cap ? c->bc_cap * 2 : 64);
		c->bytecode = realloc(c->bytecode, c->bc_cap);
	}
	c->bytecode[c->bc_len++] = opcode;
	c->bytecode[c->bc_len++] = (uint8_t)(arg & 0xFF);
	c->bytecode[c->bc_len++] = (uint8_t)((arg >> 8) & 0xFF);
	c->bytecode[c->bc_len++] = (uint8_t)((arg >> 16) & 0xFF);
	c->bytecode[c->bc_len++] = (uint8_t)((arg >> 24) & 0xFF);
	return pos;
}

/* Patch a forward jump: fill in the target address at patch_pos */
static void patch_jump(struct gdpy_compiler *c, size_t patch_pos,
		       size_t target_pos)
{
	uint32_t addr = (uint32_t)target_pos;
	c->bytecode[patch_pos + 1] = (uint8_t)(addr & 0xFF);
	c->bytecode[patch_pos + 2] = (uint8_t)((addr >> 8) & 0xFF);
	c->bytecode[patch_pos + 3] = (uint8_t)((addr >> 16) & 0xFF);
	c->bytecode[patch_pos + 4] = (uint8_t)((addr >> 24) & 0xFF);
}

/* ---------- loop context stack (break/continue) ------------------------ */

static void loop_push(struct gdpy_compiler *c, size_t continue_target,
		      bool is_for_loop)
{
	if (c->loop_stack_len + 1 > c->loop_stack_cap) {
		c->loop_stack_cap = c->loop_stack_cap ? c->loop_stack_cap * 2 : 8;
		c->loop_stack = realloc(c->loop_stack,
		    (size_t)c->loop_stack_cap * sizeof(*c->loop_stack));
	}
	struct gdpy_loop_ctx *lc = &c->loop_stack[c->loop_stack_len++];
	lc->continue_target   = continue_target;
	lc->break_patches     = NULL;
	lc->nbreak_patches    = 0;
	lc->break_patches_cap = 0;
	lc->is_for_loop       = is_for_loop;
}

static void loop_add_break(struct gdpy_compiler *c, size_t patch_pos)
{
	struct gdpy_loop_ctx *lc = &c->loop_stack[c->loop_stack_len - 1];
	if (lc->nbreak_patches + 1 > lc->break_patches_cap) {
		lc->break_patches_cap = lc->break_patches_cap
		    ? lc->break_patches_cap * 2 : 4;
		lc->break_patches = realloc(lc->break_patches,
		    (size_t)lc->break_patches_cap * sizeof(*lc->break_patches));
	}
	lc->break_patches[lc->nbreak_patches++] = patch_pos;
}

/* Pop the innermost loop context and patch every `break` in it to jump
 * to break_target (the first instruction after the whole loop statement,
 * including any while/for `else` clause). */
static void loop_pop_and_patch(struct gdpy_compiler *c, size_t break_target)
{
	struct gdpy_loop_ctx *lc = &c->loop_stack[c->loop_stack_len - 1];
	for (int i = 0; i < lc->nbreak_patches; i++)
		patch_jump(c, lc->break_patches[i], break_target);
	free(lc->break_patches);
	c->loop_stack_len--;
}

/* ---------- pool management ------------------------------------------ */

static int add_const(struct gdpy_compiler *c, struct gdpy_obj *val)
{
	/* Check if already in pool (identity check for speed) */
	for (int i = 0; i < c->nconsts; i++)
		if (c->consts[i] == val)
			return i;
	if (c->nconsts == c->consts_cap) {
		c->consts_cap *= 2;
		c->consts = realloc(c->consts,
				    (size_t)c->consts_cap * sizeof(*c->consts));
	}
	GDPY_INCREF(val);
	c->consts[c->nconsts] = val;
	return c->nconsts++;
}

static int add_name(struct gdpy_compiler *c, const char *name)
{
	for (int i = 0; i < c->nnames; i++)
		if (strcmp(c->names[i], name) == 0)
			return i;
	if (c->nnames == c->names_cap) {
		c->names_cap *= 2;
		c->names = realloc(c->names,
				   (size_t)c->names_cap * sizeof(*c->names));
	}
	c->names[c->nnames] = strdup(name);
	return c->nnames++;
}

static int add_varname(struct gdpy_compiler *c, const char *name)
{
	for (int i = 0; i < c->nvarnames; i++)
		if (strcmp(c->varnames[i], name) == 0)
			return i;
	if (c->nvarnames == c->varnames_cap) {
		c->varnames_cap *= 2;
		c->varnames = realloc(c->varnames,
				      (size_t)c->varnames_cap *
				      sizeof(*c->varnames));
	}
	c->varnames[c->nvarnames] = strdup(name);
	return c->nvarnames++;
}

static int add_freevar(struct gdpy_compiler *c, const char *name)
{
	for (int i = 0; i < c->nfreevars; i++)
		if (strcmp(c->freevars[i], name) == 0)
			return i;
	c->freevars = realloc(c->freevars,
			      (size_t)(c->nfreevars + 1) * sizeof(*c->freevars));
	c->freevars[c->nfreevars] = strdup(name);
	return c->nfreevars++;
}

static int add_cellvar(struct gdpy_compiler *c, const char *name)
{
	for (int i = 0; i < c->ncellvars; i++)
		if (strcmp(c->cellvars[i], name) == 0)
			return i;
	c->cellvars = realloc(c->cellvars,
			      (size_t)(c->ncellvars + 1) * sizeof(*c->cellvars));
	c->cellvars[c->ncellvars] = strdup(name);
	return c->ncellvars++;
}

/* Walk an AST node (not recursing into nested func/class bodies), collecting
 * all AST_NAME identifiers into `out[]`. `out` is borrowed — caller manages. */
static void collect_names(struct ast_node *node,
			  const char ***out, int *n, int *cap)
{
	if (!node) return;
	if (node->kind == AST_FUNC_DEF || node->kind == AST_CLASS_DEF) return;
	if (node->kind == AST_NAME && node->name) {
		for (int i = 0; i < *n; i++)
			if (strcmp((*out)[i], node->name) == 0) return;
		if (*n == *cap) {
			*cap *= 2;
			*out = realloc((void *)*out, (size_t)*cap * sizeof(**out));
		}
		(*out)[(*n)++] = node->name;
		return;
	}
	for (int i = 0; i < node->nchildren; i++)
		collect_names(node->children[i], out, n, cap);
}

/* Determine load/store opcode based on scope */
static void emit_load_name_op(struct gdpy_compiler *c, const char *name)
{
	/* Class body: all names go through LOAD_NAME (→ f->locals = class ns) */
	if (c->is_class) {
		int idx = add_name(c, name);
		emit(c, GDPY_OP_LOAD_NAME, (uint32_t)idx);
		return;
	}
	if (c->parent) {
		/* cellvar in current scope (shared with nested function) */
		for (int i = 0; i < c->ncellvars; i++) {
			if (strcmp(c->cellvars[i], name) == 0) {
				emit(c, GDPY_OP_LOAD_DEREF, (uint32_t)i);
				return;
			}
		}
		/* freevar from enclosing scope */
		for (int i = 0; i < c->nfreevars; i++) {
			if (strcmp(c->freevars[i], name) == 0) {
				emit(c, GDPY_OP_LOAD_DEREF, (uint32_t)i);
				return;
			}
		}
		/* local variable */
		for (int i = 0; i < c->nvarnames; i++) {
			if (strcmp(c->varnames[i], name) == 0) {
				emit(c, GDPY_OP_LOAD_FAST, (uint32_t)i);
				return;
			}
		}
		/* fall through to global lookup */
		int idx = add_name(c, name);
		emit(c, GDPY_OP_LOAD_GLOBAL, (uint32_t)idx);
	} else {
		int idx = add_name(c, name);
		emit(c, GDPY_OP_LOAD_NAME, (uint32_t)idx);
	}
}

static void emit_store_name_op(struct gdpy_compiler *c, const char *name)
{
	/* Class body: all stores go through STORE_NAME (→ f->locals = class ns) */
	if (c->is_class) {
		int idx = add_name(c, name);
		emit(c, GDPY_OP_STORE_NAME, (uint32_t)idx);
		return;
	}
	if (c->parent) {
		/* cellvar */
		for (int i = 0; i < c->ncellvars; i++) {
			if (strcmp(c->cellvars[i], name) == 0) {
				emit(c, GDPY_OP_STORE_DEREF, (uint32_t)i);
				return;
			}
		}
		/* freevar */
		for (int i = 0; i < c->nfreevars; i++) {
			if (strcmp(c->freevars[i], name) == 0) {
				emit(c, GDPY_OP_STORE_DEREF, (uint32_t)i);
				return;
			}
		}
		/* local */
		int idx = add_varname(c, name);
		emit(c, GDPY_OP_STORE_FAST, (uint32_t)idx);
	} else {
		int idx = add_name(c, name);
		emit(c, GDPY_OP_STORE_NAME, (uint32_t)idx);
	}
}

/* ---------- code generation ------------------------------------------ */

static int compile_node(struct gdpy_compiler *c, struct ast_node *node);

static int compile_stmt_list(struct gdpy_compiler *c, struct ast_node *suite)
{
	for (int i = 0; i < suite->nchildren; i++) {
		int r = compile_node(c, suite->children[i]);
		if (r != GDPY_OK)
			return r;
	}
	return GDPY_OK;
}

static int compile_load_target(struct gdpy_compiler *c, struct ast_node *node)
{
	switch (node->kind) {
	case AST_NAME:
		emit_load_name_op(c, node->name);
		break;
	case AST_ATTR: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		int idx = add_name(c, node->name);
		emit(c, GDPY_OP_LOAD_ATTR, (uint32_t)idx);
		break;
	}
	case AST_SUBSCRIPT: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		r = compile_node(c, node->children[1]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_LOAD_SUBSCR, 0);
		break;
	}
	default:
		return compile_node(c, node);
	}
	return GDPY_OK;
}

static int compile_store_target(struct gdpy_compiler *c, struct ast_node *node)
{
	switch (node->kind) {
	case AST_NAME:
		emit_store_name_op(c, node->name);
		break;
	case AST_ATTR: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		int idx = add_name(c, node->name);
		emit(c, GDPY_OP_STORE_ATTR, (uint32_t)idx);
		break;
	}
	case AST_SUBSCRIPT: {
		/* Stack: val, obj, key → STORE_SUBSCR */
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		r = compile_node(c, node->children[1]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_STORE_SUBSCR, 0);
		break;
	}
	case AST_TUPLE_EXPR:
	case AST_LIST_EXPR:
		/* Unpack sequence */
		emit(c, GDPY_OP_UNPACK_SEQUENCE,
		     (uint32_t)node->nchildren);
		for (int i = 0; i < node->nchildren; i++) {
			int r = compile_store_target(c, node->children[i]);
			if (r != GDPY_OK) return r;
		}
		break;
	default:
		snprintf(c->errmsg, sizeof(c->errmsg),
			 "invalid assignment target (kind=%d)", node->kind);
		return GDPY_ERR_SYNTAX;
	}
	return GDPY_OK;
}

static int compile_func(struct gdpy_compiler *parent, struct ast_node *node)
{
	/* node: AST_FUNC_DEF, children[0]=args, children[1]=body,
	 *       optional children[2]=return annotation */
	struct gdpy_compiler child;
	if (compiler_init(&child, parent->code->filename, node->name,
			  parent) != GDPY_OK)
		return GDPY_ERR_NOMEM;
	child.code->flags = CO_OPTIMIZED | CO_NEWLOCALS;

	struct ast_node *args = node->children[0];
	/* Register parameter names as locals */
	for (int i = 0; i < args->nchildren; i++) {
		struct ast_node *arg = args->children[i];
		if (arg->op == 0 || arg->op == 3) { /* positional / kw-only */
			add_varname(&child, arg->name);
		} else if (arg->op == 1) {
			child.code->flags |= CO_VARARGS;
			add_varname(&child, arg->name);
		} else if (arg->op == 2) {
			child.code->flags |= CO_VARKEYWORDS;
			add_varname(&child, arg->name);
		}
	}

	child.code->argcount = 0;
	for (int i = 0; i < args->nchildren; i++) {
		struct ast_node *arg = args->children[i];
		if (arg->op == 0) child.code->argcount++;
	}
	child.code->nlocals = child.nvarnames;

	/* Find the body (last suite child) */
	struct ast_node *body = node->children[node->nchildren - 1];
	if (body->kind != AST_MODULE) {
		snprintf(parent->errmsg, sizeof(parent->errmsg),
			 "expected function body suite");
		return GDPY_ERR_SYNTAX;
	}

	/* Pre-scan body for local variable names */
	for (int i = 0; i < body->nchildren; i++) {
		struct ast_node *s = body->children[i];
		if (s->kind == AST_ASSIGN && s->nchildren >= 2) {
			struct ast_node *target = s->children[0];
			if (target->kind == AST_NAME)
				add_varname(&child, target->name);
		}
		if (s->kind == AST_AUG_ASSIGN) {
			struct ast_node *target = s->children[0];
			if (target->kind == AST_NAME)
				add_varname(&child, target->name);
		}
		if (s->kind == AST_FOR) {
			struct ast_node *target = s->children[0];
			if (target->kind == AST_NAME)
				add_varname(&child, target->name);
		}
	}
	child.code->nlocals = child.nvarnames;

	/* Identify freevars: names accessed in this body that are cellvars in
	 * the immediately enclosing function scope (parent). */
	if (parent->parent != NULL && parent->ncellvars > 0) {
		const char **accessed = malloc(16 * sizeof(*accessed));
		int naccessed = 0, cap = 16;
		collect_names(body, &accessed, &naccessed, &cap);
		for (int i = 0; i < naccessed; i++) {
			bool local = false;
			for (int j = 0; j < child.nvarnames; j++)
				if (strcmp(child.varnames[j], accessed[i]) == 0) {
					local = true; break;
				}
			if (local) continue;
			for (int j = 0; j < parent->ncellvars; j++)
				if (strcmp(parent->cellvars[j], accessed[i]) == 0) {
					add_freevar(&child, accessed[i]);
					break;
				}
		}
		free(accessed);
	}

	/* Identify cellvars: names used by directly nested functions that are
	 * defined in our varnames (params or locals). */
	for (int i = 0; i < body->nchildren; i++) {
		struct ast_node *stmt = body->children[i];
		if (stmt->kind != AST_FUNC_DEF) continue;
		struct ast_node *inner_body =
			stmt->children[stmt->nchildren - 1];
		const char **accessed = malloc(16 * sizeof(*accessed));
		int naccessed = 0, cap = 16;
		collect_names(inner_body, &accessed, &naccessed, &cap);
		for (int j = 0; j < naccessed; j++) {
			for (int k = 0; k < child.nvarnames; k++) {
				if (strcmp(child.varnames[k], accessed[j]) == 0) {
					add_cellvar(&child, accessed[j]);
					break;
				}
			}
		}
		free(accessed);
	}

	/* Emit MAKE_CELL for each cellvar at function entry */
	for (int i = 0; i < child.ncellvars; i++) {
		for (int j = 0; j < child.nvarnames; j++) {
			if (strcmp(child.varnames[j], child.cellvars[i]) == 0) {
				emit(&child, GDPY_OP_MAKE_CELL, (uint32_t)j);
				break;
			}
		}
	}

	int r = compile_stmt_list(&child, body);
	if (r != GDPY_OK) {
		strncpy(parent->errmsg, child.errmsg,
			sizeof(parent->errmsg));
		return r;
	}

	/* Implicit return None */
	int nc_idx = add_const(&child, GDPY_NONE);
	emit(&child, GDPY_OP_LOAD_CONST, (uint32_t)nc_idx);
	emit(&child, GDPY_OP_RETURN_VALUE, 0);

	/* Finalize code object */
	child.code->code    = child.bytecode;
	child.code->codelen = child.bc_len;
	child.bytecode      = NULL;

	child.code->consts   = child.consts;
	child.code->nconsts  = child.nconsts;
	child.consts         = NULL;

	child.code->names    = child.names;
	child.code->nnames   = child.nnames;
	child.names          = NULL;

	child.code->varnames  = child.varnames;
	child.code->nvarnames = child.nvarnames;
	child.varnames        = NULL;

	/* Transfer freevar/cellvar tables to code object */
	child.code->freevars  = child.freevars;
	child.code->nfreevars = child.nfreevars;
	child.freevars        = NULL;
	child.code->cellvars  = child.cellvars;
	child.code->ncellvars = child.ncellvars;
	child.cellvars        = NULL;

	/* Wrap code object in a Python object and add to parent's constants */
	struct gdpy_obj *code_obj = gdpy_code_new();
	*code_obj->v.code = *child.code;	/* shallow copy */
	free(child.code);
	child.code = code_obj->v.code;

	int code_idx = add_const(parent, code_obj);
	GDPY_DECREF(code_obj);

	/* Emit LOAD_CLOSURE for each freevar (loads cell from parent frame),
	 * then LOAD_CONST code, LOAD_CONST name, MAKE_FUNCTION nclosure. */
	int nfreevars = child.code->nfreevars;
	for (int i = 0; i < nfreevars; i++) {
		for (int j = 0; j < parent->ncellvars; j++) {
			if (strcmp(parent->cellvars[j],
				   child.code->freevars[i]) == 0) {
				emit(parent, GDPY_OP_LOAD_CLOSURE, (uint32_t)j);
				break;
			}
		}
	}

	/* Collect positional defaults (args with default values) */
	int ndefaults = 0;
	for (int i = 0; i < args->nchildren; i++) {
		struct ast_node *arg = args->children[i];
		if (arg->op == 0 && arg->nchildren >= 2) { /* positional with default */
			int r2 = compile_node(parent, arg->children[arg->nchildren - 1]);
			if (r2 != GDPY_OK) return r2;
			ndefaults++;
		}
	}
	if (ndefaults > 0)
		emit(parent, GDPY_OP_BUILD_TUPLE, (uint32_t)ndefaults);

	emit(parent, GDPY_OP_LOAD_CONST, (uint32_t)code_idx);

	struct gdpy_obj *name_str = gdpy_str_new_cstr(node->name);
	int name_idx = add_const(parent, name_str);
	GDPY_DECREF(name_str);
	emit(parent, GDPY_OP_LOAD_CONST, (uint32_t)name_idx);

	/* Encode: lower 8 bits = nfreevars, bit 8 = has positional defaults */
	uint32_t make_func_arg = (uint32_t)nfreevars
				 | (ndefaults > 0 ? (1u << 8) : 0u);
	emit(parent, GDPY_OP_MAKE_FUNCTION, make_func_arg);

	/* Store the function under its name */
	emit_store_name_op(parent, node->name);

	free(child.freevars); /* NULL if transferred */
	free(child.cellvars);
	return GDPY_OK;
}

static int compile_class(struct gdpy_compiler *c, struct ast_node *node)
{
	/* Simple class: emit __build_class__(func, name, *bases) */
	int load_bc = add_name(c, "__build_class__");
	emit(c, GDPY_OP_LOAD_NAME, (uint32_t)load_bc);
	emit(c, GDPY_OP_PUSH_NULL, 0);

	/* Build a function for the class body */
	struct gdpy_compiler child;
	if (compiler_init(&child, c->code->filename, node->name, c) != GDPY_OK)
		return GDPY_ERR_NOMEM;
	child.is_class = true; /* use STORE_NAME/LOAD_NAME → class namespace */

	/* Class body */
	struct ast_node *body = node->children[node->nchildren - 1];
	int r = compile_stmt_list(&child, body);
	if (r != GDPY_OK) {
		strncpy(c->errmsg, child.errmsg, sizeof(c->errmsg));
		return r;
	}

	/* Class body populates f->locals (the ns dict) via STORE_NAME.
	 * Just return None — builtin_build_class uses the locals dict directly. */
	int none_idx = add_const(&child, GDPY_NONE);
	emit(&child, GDPY_OP_LOAD_CONST, (uint32_t)none_idx);
	emit(&child, GDPY_OP_RETURN_VALUE, 0);

	/* Finalize child code */
	child.code->code    = child.bytecode;
	child.code->codelen = child.bc_len;
	child.bytecode      = NULL;
	child.code->consts  = child.consts;
	child.code->nconsts = child.nconsts;
	child.consts        = NULL;
	child.code->names   = child.names;
	child.code->nnames  = child.nnames;
	child.names         = NULL;
	child.code->varnames = child.varnames;
	child.code->nvarnames = child.nvarnames;
	child.varnames = NULL;

	struct gdpy_obj *code_obj = gdpy_code_new();
	*code_obj->v.code = *child.code;
	free(child.code);

	int code_idx = add_const(c, code_obj);
	GDPY_DECREF(code_obj);

	struct gdpy_obj *name_str = gdpy_str_new_cstr(node->name);
	int name_idx = add_const(c, name_str);
	GDPY_DECREF(name_str);

	emit(c, GDPY_OP_LOAD_CONST, (uint32_t)code_idx);
	emit(c, GDPY_OP_LOAD_CONST, (uint32_t)name_idx);
	emit(c, GDPY_OP_MAKE_FUNCTION, 0);

	/* Load class name */
	emit(c, GDPY_OP_LOAD_CONST, (uint32_t)name_idx);

	/* Load base classes */
	int nbases = node->nchildren - 1;	/* last child is body */
	for (int i = 0; i < nbases; i++) {
		int br = compile_node(c, node->children[i]);
		if (br != GDPY_OK) return br;
	}

	/* Call __build_class__(func, name, *bases) */
	emit(c, GDPY_OP_CALL, (uint32_t)(2 + nbases));

	/* Store class under its name */
	emit_store_name_op(c, node->name);
	free(child.freevars);
	free(child.cellvars);
	return GDPY_OK;
}

static int compile_node(struct gdpy_compiler *c, struct ast_node *node)
{
	if (!node)
		return GDPY_OK;

	switch (node->kind) {

	/* ---- Module (list of statements) ---- */
	case AST_MODULE:
		return compile_stmt_list(c, node);

	/* ---- Pass / Break / Continue ---- */
	case AST_PASS:
		return GDPY_OK;

	case AST_BREAK: {
		if (c->loop_stack_len == 0) {
			snprintf(c->errmsg, sizeof(c->errmsg),
			    "'break' outside loop");
			return GDPY_ERR_SYNTAX;
		}
		struct gdpy_loop_ctx *lc = &c->loop_stack[c->loop_stack_len - 1];
		if (lc->is_for_loop)
			/* FOR_ITER leaves its iterator on TOS across the loop
			 * and only pops it on the exhaustion path; break must
			 * drop it explicitly to keep the stack balanced. */
			emit(c, GDPY_OP_POP_TOP, 0);
		size_t pos = emit(c, GDPY_OP_JUMP_ABSOLUTE, 0);
		loop_add_break(c, pos);
		return GDPY_OK;
	}

	case AST_CONTINUE: {
		if (c->loop_stack_len == 0) {
			snprintf(c->errmsg, sizeof(c->errmsg),
			    "'continue' not properly in loop");
			return GDPY_ERR_SYNTAX;
		}
		size_t target =
		    c->loop_stack[c->loop_stack_len - 1].continue_target;
		emit(c, GDPY_OP_JUMP_ABSOLUTE, (uint32_t)target);
		return GDPY_OK;
	}

	/* ---- Expression statement ---- */
	case AST_EXPR_STMT:
		if (node->nchildren == 0)
			return GDPY_OK;
		{
			int r = compile_node(c, node->children[0]);
			if (r != GDPY_OK) return r;
			emit(c, GDPY_OP_POP_TOP, 0);
		}
		return GDPY_OK;

	/* ---- Constant ---- */
	case AST_CONSTANT: {
		struct gdpy_obj *v = node->const_val ? node->const_val : GDPY_NONE;
		int idx = add_const(c, v);
		emit(c, GDPY_OP_LOAD_CONST, (uint32_t)idx);
		return GDPY_OK;
	}

	/* ---- Name ---- */
	case AST_NAME:
		emit_load_name_op(c, node->name);
		return GDPY_OK;

	/* ---- Assignment ---- */
	case AST_ASSIGN: {
		/* Last child is the value, all before are targets */
		int n = node->nchildren;
		int r = compile_node(c, node->children[n - 1]);
		if (r != GDPY_OK) return r;
		for (int i = 0; i < n - 1; i++) {
			if (i < n - 2) {
				emit(c, GDPY_OP_DUP_TOP, 0);
			}
			r = compile_store_target(c, node->children[i]);
			if (r != GDPY_OK) return r;
		}
		return GDPY_OK;
	}

	/* ---- Augmented assignment ---- */
	case AST_AUG_ASSIGN: {
		struct ast_node *target = node->children[0];
		struct ast_node *rhs    = node->children[1];

		int r = compile_load_target(c, target);
		if (r != GDPY_OK) return r;
		r = compile_node(c, rhs);
		if (r != GDPY_OK) return r;

		uint8_t op;
		switch ((ast_binop_t)node->op) {
		case AOP_ADD:      op = GDPY_OP_BINARY_ADD;      break;
		case AOP_SUB:      op = GDPY_OP_BINARY_SUB;      break;
		case AOP_MUL:      op = GDPY_OP_BINARY_MUL;      break;
		case AOP_DIV:      op = GDPY_OP_BINARY_DIV;      break;
		case AOP_FLOORDIV: op = GDPY_OP_BINARY_FLOOR_DIV; break;
		case AOP_MOD:      op = GDPY_OP_BINARY_MOD;      break;
		case AOP_POW:      op = GDPY_OP_BINARY_POW;      break;
		case AOP_MATMUL:   op = GDPY_OP_BINARY_MATMUL;   break;
		case AOP_BAND:     op = GDPY_OP_BINARY_AND;      break;
		case AOP_BOR:      op = GDPY_OP_BINARY_OR;       break;
		case AOP_BXOR:     op = GDPY_OP_BINARY_XOR;      break;
		case AOP_LSHIFT:   op = GDPY_OP_BINARY_LSHIFT;   break;
		case AOP_RSHIFT:   op = GDPY_OP_BINARY_RSHIFT;   break;
		default:           op = GDPY_OP_BINARY_ADD;      break;
		}
		emit(c, op, 0);
		r = compile_store_target(c, target);
		return r;
	}

	/* ---- Binary operation ---- */
	case AST_BIN_OP: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		r = compile_node(c, node->children[1]);
		if (r != GDPY_OK) return r;
		uint8_t op;
		switch ((ast_binop_t)node->op) {
		case AOP_ADD:      op = GDPY_OP_BINARY_ADD;      break;
		case AOP_SUB:      op = GDPY_OP_BINARY_SUB;      break;
		case AOP_MUL:      op = GDPY_OP_BINARY_MUL;      break;
		case AOP_DIV:      op = GDPY_OP_BINARY_DIV;      break;
		case AOP_FLOORDIV: op = GDPY_OP_BINARY_FLOOR_DIV; break;
		case AOP_MOD:      op = GDPY_OP_BINARY_MOD;      break;
		case AOP_POW:      op = GDPY_OP_BINARY_POW;      break;
		case AOP_MATMUL:   op = GDPY_OP_BINARY_MATMUL;   break;
		case AOP_BAND:     op = GDPY_OP_BINARY_AND;      break;
		case AOP_BOR:      op = GDPY_OP_BINARY_OR;       break;
		case AOP_BXOR:     op = GDPY_OP_BINARY_XOR;      break;
		case AOP_LSHIFT:   op = GDPY_OP_BINARY_LSHIFT;   break;
		case AOP_RSHIFT:   op = GDPY_OP_BINARY_RSHIFT;   break;
		default:           op = GDPY_OP_BINARY_ADD;      break;
		}
		emit(c, op, 0);
		return GDPY_OK;
	}

	/* ---- Unary operation ---- */
	case AST_UNARY_OP: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		uint8_t op;
		switch ((ast_unop_t)node->op) {
		case AOP_NEG:    op = GDPY_OP_UNARY_NEG;    break;
		case AOP_POS:    op = GDPY_OP_UNARY_POSITIVE; break;
		case AOP_INVERT: op = GDPY_OP_UNARY_INVERT;  break;
		case AOP_NOT:    op = GDPY_OP_UNARY_NOT;     break;
		default:         op = GDPY_OP_UNARY_NEG;     break;
		}
		emit(c, op, 0);
		return GDPY_OK;
	}

	/* ---- Boolean operation ---- */
	case AST_BOOL_OP: {
		/* Short-circuit evaluation */
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		/* Jump if the condition short-circuits */
		uint8_t jop = ((ast_boolop_t)node->op == ABOOL_AND)
			? GDPY_OP_JUMP_IF_FALSE_OR_POP
			: GDPY_OP_JUMP_IF_TRUE_OR_POP;
		size_t jpos = emit(c, jop, 0);
		for (int i = 1; i < node->nchildren; i++) {
			r = compile_node(c, node->children[i]);
			if (r != GDPY_OK) return r;
			if (i < node->nchildren - 1) {
				jpos = emit(c, jop, 0);
			}
		}
		patch_jump(c, jpos, c->bc_len);
		return GDPY_OK;
	}

	/* ---- Comparison ---- */
	case AST_COMPARE: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		r = compile_node(c, node->children[1]);
		if (r != GDPY_OK) return r;
		uint8_t op;
		switch ((ast_cmpop_t)node->op) {
		case ACMP_EQ:     op = GDPY_OP_COMPARE_EQ;     break;
		case ACMP_NE:     op = GDPY_OP_COMPARE_NE;     break;
		case ACMP_LT:     op = GDPY_OP_COMPARE_LT;     break;
		case ACMP_LE:     op = GDPY_OP_COMPARE_LE;     break;
		case ACMP_GT:     op = GDPY_OP_COMPARE_GT;     break;
		case ACMP_GE:     op = GDPY_OP_COMPARE_GE;     break;
		case ACMP_IS:     op = GDPY_OP_COMPARE_IS;     break;
		case ACMP_IS_NOT: op = GDPY_OP_COMPARE_IS_NOT; break;
		case ACMP_IN:     op = GDPY_OP_COMPARE_IN;     break;
		case ACMP_NOT_IN: op = GDPY_OP_COMPARE_NOT_IN; break;
		default:          op = GDPY_OP_COMPARE_EQ;     break;
		}
		emit(c, op, 0);
		return GDPY_OK;
	}

	/* ---- If-else ternary ---- */
	case AST_IF_EXP: {
		/* children: [value_if_true, condition, value_if_false] */
		int r = compile_node(c, node->children[1]);	/* condition */
		if (r != GDPY_OK) return r;
		size_t jfalse = emit(c, GDPY_OP_POP_JUMP_IF_FALSE, 0);
		r = compile_node(c, node->children[0]);	/* value if true */
		if (r != GDPY_OK) return r;
		size_t jend = emit(c, GDPY_OP_JUMP_FORWARD, 0);
		patch_jump(c, jfalse, c->bc_len);
		r = compile_node(c, node->children[2]);	/* value if false */
		if (r != GDPY_OK) return r;
		patch_jump(c, jend, c->bc_len);
		return GDPY_OK;
	}

	/* ---- If statement ---- */
	case AST_IF: {
		/* children: [cond, body, [elif_cond, elif_body]*, [else_body]] */
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		size_t jfalse = emit(c, GDPY_OP_POP_JUMP_IF_FALSE, 0);
		r = compile_node(c, node->children[1]);
		if (r != GDPY_OK) return r;
		size_t jend = emit(c, GDPY_OP_JUMP_FORWARD, 0);
		patch_jump(c, jfalse, c->bc_len);
		/* elif / else */
		for (int i = 2; i < node->nchildren; i++) {
			r = compile_node(c, node->children[i]);
			if (r != GDPY_OK) return r;
		}
		patch_jump(c, jend, c->bc_len);
		return GDPY_OK;
	}

	/* ---- While statement ---- */
	case AST_WHILE: {
		size_t loop_start = c->bc_len;
		loop_push(c, loop_start, false);	/* continue re-evaluates cond */
		int r = compile_node(c, node->children[0]);	/* cond */
		if (r != GDPY_OK) return r;
		size_t jend = emit(c, GDPY_OP_POP_JUMP_IF_FALSE, 0);
		r = compile_node(c, node->children[1]);		/* body */
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_JUMP_ABSOLUTE, (uint32_t)loop_start);
		patch_jump(c, jend, c->bc_len);
		/* else clause (skipped by `break`, run on normal exit) */
		if (node->nchildren > 2) {
			r = compile_node(c, node->children[2]);
			if (r != GDPY_OK) return r;
		}
		loop_pop_and_patch(c, c->bc_len);
		return GDPY_OK;
	}

	/* ---- For statement ---- */
	case AST_FOR: {
		/* children: [target, iter, body, optional_else] */
		int r = compile_node(c, node->children[1]);	/* iter expr */
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_GET_ITER, 0);
		size_t loop_start = c->bc_len;
		loop_push(c, loop_start, true);	/* continue re-invokes FOR_ITER */
		size_t for_iter_pos = emit(c, GDPY_OP_FOR_ITER, 0);
		/* Store into target */
		r = compile_store_target(c, node->children[0]);
		if (r != GDPY_OK) return r;
		/* Body */
		r = compile_node(c, node->children[2]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_JUMP_ABSOLUTE, (uint32_t)loop_start);
		patch_jump(c, for_iter_pos, c->bc_len);
		/* else clause (skipped by `break`, run on normal exit) */
		if (node->nchildren > 3) {
			r = compile_node(c, node->children[3]);
			if (r != GDPY_OK) return r;
		}
		loop_pop_and_patch(c, c->bc_len);
		return GDPY_OK;
	}

	/* ---- Return ---- */
	case AST_RETURN: {
		if (node->nchildren > 0) {
			int r = compile_node(c, node->children[0]);
			if (r != GDPY_OK) return r;
		} else {
			int idx = add_const(c, GDPY_NONE);
			emit(c, GDPY_OP_LOAD_CONST, (uint32_t)idx);
		}
		emit(c, GDPY_OP_RETURN_VALUE, 0);
		return GDPY_OK;
	}

	/* ---- Function definition ---- */
	case AST_FUNC_DEF:
		return compile_func(c, node);

	/* ---- Class definition ---- */
	case AST_CLASS_DEF:
		return compile_class(c, node);

	/* ---- Function call ---- */
	case AST_CALL: {
		/* children[0] = callable, rest = args/keywords */
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_PUSH_NULL, 0);
		int argc = 0;
		int kwc = 0;

		/* Positional args first */
		for (int i = 1; i < node->nchildren; i++) {
			struct ast_node *arg = node->children[i];
			if (arg->kind != AST_KEYWORD) {
				r = compile_node(c, arg->kind == AST_STARRED
						 ? arg->children[0] : arg);
				if (r != GDPY_OK) return r;
				argc++;
			}
		}

		/* Keyword args: values first, then emit KW_NAMES */
		for (int i = 1; i < node->nchildren; i++) {
			struct ast_node *arg = node->children[i];
			if (arg->kind == AST_KEYWORD) {
				r = compile_node(c, arg->children[0]);
				if (r != GDPY_OK) return r;
				argc++;
				kwc++;
			}
		}

		/* Emit KW_NAMES with tuple of keyword names */
		if (kwc > 0) {
			struct gdpy_obj *names = gdpy_tuple_new((size_t)kwc);
			int ki = 0;
			for (int i = 1; i < node->nchildren; i++) {
				struct ast_node *arg = node->children[i];
				if (arg->kind == AST_KEYWORD) {
					names->v.tuple.items[ki++] =
						gdpy_str_new_cstr(arg->name);
				}
			}
			int names_idx = add_const(c, names);
			GDPY_DECREF(names);
			emit(c, GDPY_OP_KW_NAMES, (uint32_t)names_idx);
		}

		emit(c, GDPY_OP_CALL, (uint32_t)argc);
		return GDPY_OK;
	}

	/* ---- Attribute access ---- */
	case AST_ATTR: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		int idx = add_name(c, node->name);
		emit(c, GDPY_OP_LOAD_ATTR, (uint32_t)idx);
		return GDPY_OK;
	}

	/* ---- Subscript ---- */
	case AST_SUBSCRIPT: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		r = compile_node(c, node->children[1]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_LOAD_SUBSCR, 0);
		return GDPY_OK;
	}

	/* ---- Slice ---- */
	case AST_SLICE: {
		/* children: [start?, stop?, step?] */
		struct gdpy_obj *none_val = GDPY_NONE;
		int none_idx = add_const(c, none_val);
		for (int i = 0; i < 3; i++) {
			if (i < node->nchildren) {
				int r = compile_node(c, node->children[i]);
				if (r != GDPY_OK) return r;
			} else {
				emit(c, GDPY_OP_LOAD_CONST,
				     (uint32_t)none_idx);
			}
		}
		emit(c, GDPY_OP_BUILD_SLICE, 3);
		return GDPY_OK;
	}

	/* ---- List literal ---- */
	case AST_LIST_EXPR: {
		for (int i = 0; i < node->nchildren; i++) {
			int r = compile_node(c, node->children[i]);
			if (r != GDPY_OK) return r;
		}
		emit(c, GDPY_OP_BUILD_LIST, (uint32_t)node->nchildren);
		return GDPY_OK;
	}

	/* ---- Tuple literal ---- */
	case AST_TUPLE_EXPR: {
		for (int i = 0; i < node->nchildren; i++) {
			int r = compile_node(c, node->children[i]);
			if (r != GDPY_OK) return r;
		}
		emit(c, GDPY_OP_BUILD_TUPLE, (uint32_t)node->nchildren);
		return GDPY_OK;
	}

	/* ---- Dict literal ---- */
	case AST_DICT_EXPR: {
		/* Children alternate: key, value, key, value, ... */
		for (int i = 0; i < node->nchildren; i++) {
			int r = compile_node(c, node->children[i]);
			if (r != GDPY_OK) return r;
		}
		emit(c, GDPY_OP_BUILD_DICT,
		     (uint32_t)(node->nchildren / 2));
		return GDPY_OK;
	}

	/* ---- Set literal ---- */
	case AST_SET_EXPR: {
		for (int i = 0; i < node->nchildren; i++) {
			int r = compile_node(c, node->children[i]);
			if (r != GDPY_OK) return r;
		}
		emit(c, GDPY_OP_BUILD_SET, (uint32_t)node->nchildren);
		return GDPY_OK;
	}

	/* ---- List comprehension ---- */
	case AST_LIST_COMP: {
		/* children[0]=expr, children[1..n-1]=comprehension clauses */
		int nloops = node->nchildren - 1;
		emit(c, GDPY_OP_BUILD_LIST, 0);

		size_t loop_pos[32], for_iter_pos[32];

		for (int ci = 0; ci < nloops && ci < 32; ci++) {
			struct ast_node *comp = node->children[ci + 1];
			int r = compile_node(c, comp->children[1]);
			if (r != GDPY_OK) return r;
			emit(c, GDPY_OP_GET_ITER, 0);
			loop_pos[ci] = c->bc_len;
			for_iter_pos[ci] = emit(c, GDPY_OP_FOR_ITER, 0);
			r = compile_store_target(c, comp->children[0]);
			if (r != GDPY_OK) return r;
			if (comp->nchildren > 2) {
				r = compile_node(c, comp->children[2]);
				if (r != GDPY_OK) return r;
				/* False → skip body, retry this loop */
				emit(c, GDPY_OP_POP_JUMP_IF_FALSE,
				     (uint32_t)loop_pos[ci]);
			}
		}

		/* Compile element expression and append */
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_LIST_APPEND, (uint32_t)(nloops + 1));

		/* Close loops from innermost to outermost */
		for (int ci = nloops - 1; ci >= 0; ci--) {
			emit(c, GDPY_OP_JUMP_ABSOLUTE, (uint32_t)loop_pos[ci]);
			patch_jump(c, for_iter_pos[ci], c->bc_len);
		}
		return GDPY_OK;
	}

	/* ---- Dict comprehension ---- */
	case AST_DICT_COMP: {
		/* children[0]=key_expr, children[1]=val_expr, children[2..]=clauses */
		int nloops = node->nchildren - 2;
		emit(c, GDPY_OP_BUILD_DICT, 0);
		size_t loop_pos[32], for_iter_pos[32];
		for (int ci = 0; ci < nloops && ci < 32; ci++) {
			struct ast_node *comp = node->children[ci + 2];
			int r = compile_node(c, comp->children[1]);
			if (r != GDPY_OK) return r;
			emit(c, GDPY_OP_GET_ITER, 0);
			loop_pos[ci] = c->bc_len;
			for_iter_pos[ci] = emit(c, GDPY_OP_FOR_ITER, 0);
			r = compile_store_target(c, comp->children[0]);
			if (r != GDPY_OK) return r;
			if (comp->nchildren > 2) {
				r = compile_node(c, comp->children[2]);
				if (r != GDPY_OK) return r;
				emit(c, GDPY_OP_POP_JUMP_IF_FALSE, (uint32_t)loop_pos[ci]);
			}
		}
		/* Emit key then value, then MAP_ADD */
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		r = compile_node(c, node->children[1]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_MAP_ADD, (uint32_t)(nloops + 1));
		for (int ci = nloops - 1; ci >= 0; ci--) {
			emit(c, GDPY_OP_JUMP_ABSOLUTE, (uint32_t)loop_pos[ci]);
			patch_jump(c, for_iter_pos[ci], c->bc_len);
		}
		return GDPY_OK;
	}

	/* ---- Set comprehension ---- */
	case AST_SET_COMP: {
		/* children[0]=expr, children[1..]=clauses */
		int nloops = node->nchildren - 1;
		emit(c, GDPY_OP_BUILD_SET, 0);
		size_t loop_pos[32], for_iter_pos[32];
		for (int ci = 0; ci < nloops && ci < 32; ci++) {
			struct ast_node *comp = node->children[ci + 1];
			int r = compile_node(c, comp->children[1]);
			if (r != GDPY_OK) return r;
			emit(c, GDPY_OP_GET_ITER, 0);
			loop_pos[ci] = c->bc_len;
			for_iter_pos[ci] = emit(c, GDPY_OP_FOR_ITER, 0);
			r = compile_store_target(c, comp->children[0]);
			if (r != GDPY_OK) return r;
			if (comp->nchildren > 2) {
				r = compile_node(c, comp->children[2]);
				if (r != GDPY_OK) return r;
				emit(c, GDPY_OP_POP_JUMP_IF_FALSE, (uint32_t)loop_pos[ci]);
			}
		}
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_SET_ADD, (uint32_t)(nloops + 1));
		for (int ci = nloops - 1; ci >= 0; ci--) {
			emit(c, GDPY_OP_JUMP_ABSOLUTE, (uint32_t)loop_pos[ci]);
			patch_jump(c, for_iter_pos[ci], c->bc_len);
		}
		return GDPY_OK;
	}

	/* ---- Assert ---- */
	case AST_ASSERT: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		size_t jpass = emit(c, GDPY_OP_POP_JUMP_IF_TRUE, 0);
		if (node->nchildren > 1) {
			r = compile_node(c, node->children[1]);
			if (r != GDPY_OK) return r;
			emit(c, GDPY_OP_ASSERT_FAIL, 1);
		} else {
			emit(c, GDPY_OP_ASSERT_FAIL, 0);
		}
		patch_jump(c, jpass, c->bc_len);
		return GDPY_OK;
	}

	/* ---- Delete ---- */
	case AST_DELETE: {
		for (int i = 0; i < node->nchildren; i++) {
			struct ast_node *target = node->children[i];
			if (target->kind == AST_NAME) {
				int idx = add_name(c, target->name);
				emit(c, GDPY_OP_DELETE_NAME, (uint32_t)idx);
			} else if (target->kind == AST_SUBSCRIPT) {
				int r = compile_node(c, target->children[0]);
				if (r != GDPY_OK) return r;
				r = compile_node(c, target->children[1]);
				if (r != GDPY_OK) return r;
				emit(c, GDPY_OP_DELETE_SUBSCR, 0);
			} else if (target->kind == AST_ATTR) {
				int r = compile_node(c, target->children[0]);
				if (r != GDPY_OK) return r;
				int idx = add_name(c, target->name);
				emit(c, GDPY_OP_DELETE_ATTR, (uint32_t)idx);
			}
		}
		return GDPY_OK;
	}

	/* ---- Global / Nonlocal ---- */
	case AST_GLOBAL:
	case AST_NONLOCAL:
		/* Compile-time annotation only; no runtime effect here */
		return GDPY_OK;

	/* ---- Raise ---- */
	case AST_RAISE: {
		if (node->nchildren == 0) {
			emit(c, GDPY_OP_RAISE_VARARGS, 0);
		} else {
			int r = compile_node(c, node->children[0]);
			if (r != GDPY_OK) return r;
			if (node->nchildren > 1) {
				r = compile_node(c, node->children[1]);
				if (r != GDPY_OK) return r;
				emit(c, GDPY_OP_RAISE_VARARGS, 2);
			} else {
				emit(c, GDPY_OP_RAISE_VARARGS, 1);
			}
		}
		return GDPY_OK;
	}

	/* ---- Try / Except / Finally ---- */
	case AST_TRY: {
		/* children[0]=body, then except_handlers..., [else], [finally] */
		struct ast_node *body = node->children[0];
		/* Find except handlers (AST_EXCEPT_HANDLER nodes) */
		int nexcept = 0;
		for (int i = 1; i < node->nchildren; i++) {
			if (node->children[i]->kind == AST_EXCEPT_HANDLER)
				nexcept++;
		}

		/* Emit PUSH_BLOCK with placeholder handler address */
		size_t push_block_pos = emit(c, GDPY_OP_PUSH_BLOCK, 0);
		int r = compile_node(c, body);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_POP_BLOCK, 0);
		size_t jend = emit(c, GDPY_OP_JUMP_FORWARD, 0);

		/* Handler code */
		patch_jump(c, push_block_pos, c->bc_len);

		for (int i = 1; i <= nexcept; i++) {
			struct ast_node *handler = node->children[i];
			/* handler->children[0] = exception type
			 * handler->children[1] = name (optional)
			 * handler->children[-1] = body suite */
			if (handler->nchildren >= 2) {
				/* Check exception type */
				r = compile_node(c, handler->children[0]);
				if (r != GDPY_OK) return r;
				emit(c, GDPY_OP_CHECK_EXC_MATCH, 0);
				size_t jnomatch = emit(c,
					GDPY_OP_POP_JUMP_IF_FALSE, 0);
				/* Bind exception to name */
				if (handler->nchildren >= 3
				    && handler->children[1]->kind == AST_NAME) {
					emit_store_name_op(c,
						handler->children[1]->name);
				} else {
					emit(c, GDPY_OP_POP_TOP, 0);
				}
				/* Compile handler body */
				r = compile_node(c,
					handler->children[handler->nchildren-1]);
				if (r != GDPY_OK) return r;
				emit(c, GDPY_OP_POP_EXC_INFO, 0);
				size_t jskip = emit(c, GDPY_OP_JUMP_FORWARD, 0);
				patch_jump(c, jnomatch, c->bc_len);
				patch_jump(c, jskip, c->bc_len + GDPY_INSN_SIZE);
			} else {
				/* Bare except: */
				emit(c, GDPY_OP_POP_TOP, 0);
				r = compile_node(c,
					handler->children[handler->nchildren-1]);
				if (r != GDPY_OK) return r;
				emit(c, GDPY_OP_POP_EXC_INFO, 0);
			}
		}

		patch_jump(c, jend, c->bc_len);
		return GDPY_OK;
	}

	/* ---- With statement ---- */
	case AST_WITH: {
		/* Simplified: call __enter__, execute body, call __exit__ */
		struct ast_node *withitem = node->children[0];
		struct ast_node *ctx = withitem->children[0];
		int r = compile_node(c, ctx);
		if (r != GDPY_OK) return r;
		/* ctx.__enter__() */
		emit(c, GDPY_OP_DUP_TOP, 0);
		int enter_idx = add_name(c, "__enter__");
		emit(c, GDPY_OP_LOAD_METHOD, (uint32_t)enter_idx);
		emit(c, GDPY_OP_CALL, 0);
		/* Bind 'as' target */
		if (withitem->nchildren > 1) {
			r = compile_store_target(c, withitem->children[1]);
			if (r != GDPY_OK) return r;
		} else {
			emit(c, GDPY_OP_POP_TOP, 0);
		}
		/* Body (last child) */
		struct ast_node *body = node->children[node->nchildren - 1];
		r = compile_node(c, body);
		if (r != GDPY_OK) return r;
		/* ctx.__exit__(None, None, None) */
		int none_idx = add_const(c, GDPY_NONE);
		int exit_idx = add_name(c, "__exit__");
		emit(c, GDPY_OP_LOAD_METHOD, (uint32_t)exit_idx);
		emit(c, GDPY_OP_LOAD_CONST, (uint32_t)none_idx);
		emit(c, GDPY_OP_LOAD_CONST, (uint32_t)none_idx);
		emit(c, GDPY_OP_LOAD_CONST, (uint32_t)none_idx);
		emit(c, GDPY_OP_CALL, 3);
		emit(c, GDPY_OP_POP_TOP, 0);
		return GDPY_OK;
	}

	/* ---- Import ---- */
	case AST_IMPORT: {
		for (int i = 0; i < node->nchildren; i++) {
			struct ast_node *alias = node->children[i];
			int idx = add_name(c, alias->name);
			int none_idx = add_const(c, GDPY_NONE);
			emit(c, GDPY_OP_LOAD_CONST, (uint32_t)none_idx);
			emit(c, GDPY_OP_IMPORT_NAME, (uint32_t)idx);
			/* Store as module name or alias */
			const char *store_name = alias->name;
			if (alias->nchildren > 0)
				store_name = alias->children[0]->name;
			emit_store_name_op(c, store_name);
		}
		return GDPY_OK;
	}

	case AST_IMPORT_FROM: {
		int none_idx = add_const(c, GDPY_NONE);
		int mod_idx  = add_name(c, node->name ? node->name : "");
		emit(c, GDPY_OP_LOAD_CONST, (uint32_t)none_idx);
		emit(c, GDPY_OP_IMPORT_NAME, (uint32_t)mod_idx);
		for (int i = 0; i < node->nchildren; i++) {
			struct ast_node *alias = node->children[i];
			if (strcmp(alias->name, "*") == 0) {
				emit(c, GDPY_OP_IMPORT_STAR, 0);
			} else {
				int nm_idx = add_name(c, alias->name);
				emit(c, GDPY_OP_IMPORT_FROM, (uint32_t)nm_idx);
				const char *store_name = alias->name;
				if (alias->nchildren > 0)
					store_name = alias->children[0]->name;
				emit_store_name_op(c, store_name);
			}
		}
		emit(c, GDPY_OP_POP_TOP, 0);
		return GDPY_OK;
	}

	/* ---- Yield ---- */
	case AST_YIELD: {
		if (node->nchildren > 0) {
			int r = compile_node(c, node->children[0]);
			if (r != GDPY_OK) return r;
		} else {
			int none_idx = add_const(c, GDPY_NONE);
			emit(c, GDPY_OP_LOAD_CONST, (uint32_t)none_idx);
		}
		emit(c, GDPY_OP_YIELD_VALUE, 0);
		c->code->flags |= CO_GENERATOR;
		return GDPY_OK;
	}

	/* ---- Starred (should not appear as standalone expression) ---- */
	case AST_STARRED: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		return GDPY_OK;
	}

	/* ---- Named expression (walrus) ---- */
	case AST_NAMED_EXPR: {
		int r = compile_node(c, node->children[1]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_DUP_TOP, 0);
		r = compile_store_target(c, node->children[0]);
		return r;
	}

	/* ---- Format value (f-string component) ---- */
	case AST_FMTVAL: {
		int r = compile_node(c, node->children[0]);
		if (r != GDPY_OK) return r;
		emit(c, GDPY_OP_FORMAT_VALUE, (uint32_t)node->op);
		return GDPY_OK;
	}

	/* ---- Join strings (f-string) ---- */
	case AST_JOINSTR: {
		for (int i = 0; i < node->nchildren; i++) {
			int r = compile_node(c, node->children[i]);
			if (r != GDPY_OK) return r;
		}
		emit(c, GDPY_OP_BUILD_STRING, (uint32_t)node->nchildren);
		return GDPY_OK;
	}

	default:
		snprintf(c->errmsg, sizeof(c->errmsg),
			 "compile_node: unhandled AST kind %d", (int)node->kind);
		return GDPY_ERR_SYNTAX;
	}
}

/* ---------- public API ----------------------------------------------- */

struct gdpy_code *gdpy_compile(struct ast_node *ast, const char *filename)
{
	if (!ast || ast->kind != AST_MODULE) {
		fprintf(stderr, "gdpy_compile: expected AST_MODULE\n");
		return NULL;
	}

	struct gdpy_compiler c;
	if (compiler_init(&c, filename, "<module>", NULL) != GDPY_OK)
		return NULL;
	c.code->flags = 0;	/* module level: no CO_OPTIMIZED */

	int r = compile_stmt_list(&c, ast);
	if (r != GDPY_OK) {
		fprintf(stderr, "compile error: %s\n", c.errmsg);
		free(c.bytecode);
		free(c.consts);
		free(c.names);
		free(c.varnames);
		return NULL;
	}

	/* Implicit return None at module level */
	int none_idx = add_const(&c, GDPY_NONE);
	emit(&c, GDPY_OP_LOAD_CONST, (uint32_t)none_idx);
	emit(&c, GDPY_OP_RETURN_VALUE, 0);

	/* Finalize */
	struct gdpy_code *code = c.code;
	code->code    = c.bytecode;
	code->codelen = c.bc_len;
	code->consts  = c.consts;
	code->nconsts = c.nconsts;
	code->names   = c.names;
	code->nnames  = c.nnames;
	code->varnames = c.varnames;
	code->nvarnames = c.nvarnames;

	free(c.freevars);
	free(c.cellvars);
	return code;
}

struct gdpy_code *gdpy_compile_src(const char *src, size_t len,
				   const char *filename)
{
	struct gdpy_parser p;
	gdpy_parser_init(&p, src, len);
	struct ast_node *ast = gdpy_parse_module(&p);
	if (!ast) {
		fprintf(stderr, "parse error: %s\n", p.errmsg);
		return NULL;
	}
	struct gdpy_code *code = gdpy_compile(ast, filename);
	ast_node_free(ast);
	return code;
}

/* ---------- disassembler (debug) ------------------------------------- */

void gdpy_disassemble(struct gdpy_code *code)
{
	printf("Disassembly of '%s' (%zu bytes):\n",
	       code->name, code->codelen);
	size_t i = 0;
	while (i < code->codelen) {
		uint8_t op = code->code[i];
		uint32_t arg = (i + GDPY_INSN_SIZE <= code->codelen)
			? GDPY_INSN_ARG(code->code + i) : 0;
		printf("  %4zu  %02X  %s", i, op,
		       op < 0xFF ? "op" : "HALT");
		/* Print arg for named ops */
		if (op == GDPY_OP_LOAD_CONST && arg < (uint32_t)code->nconsts) {
			struct gdpy_obj *v = code->consts[arg];
			struct gdpy_obj *repr = gdpy_obj_repr(v);
			printf("  %u (%s)", arg,
			       repr ? repr->v.s.data : "?");
			if (repr) GDPY_DECREF(repr);
		} else if (op == GDPY_OP_LOAD_NAME || op == GDPY_OP_STORE_NAME
			   || op == GDPY_OP_LOAD_GLOBAL || op == GDPY_OP_STORE_GLOBAL
			   || op == GDPY_OP_LOAD_ATTR || op == GDPY_OP_STORE_ATTR) {
			if (arg < (uint32_t)code->nnames)
				printf("  %u (%s)", arg, code->names[arg]);
		} else if (op == GDPY_OP_LOAD_FAST || op == GDPY_OP_STORE_FAST) {
			if (arg < (uint32_t)code->nvarnames)
				printf("  %u (%s)", arg, code->varnames[arg]);
		} else {
			printf("  %u", arg);
		}
		printf("\n");
		i += GDPY_INSN_SIZE;
	}
	/* Recursively disassemble nested code objects */
	for (int j = 0; j < code->nconsts; j++) {
		if (code->consts[j] && code->consts[j]->type == GDPY_T_CODE)
			gdpy_disassemble(code->consts[j]->v.code);
	}
}
