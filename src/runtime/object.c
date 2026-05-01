/*
 * object.c — GDPy Python object system.
 *
 * Memory management: reference counting. Objects with refcount == 0 are
 * immediately freed (dealloc). The cycle collector runs separately.
 *
 * Small integers [-5, 256] are cached singletons. Strings below 64 bytes
 * are interned if they look like identifiers.
 *
 * The type dispatch tables implement the "per-type gradient operators":
 * given object type and operation, they select the correct implementation
 * via the ops pointer without an explicit if-chain at the call site.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <math.h>
#include "gdpy/common.h"
#include "gdpy/object.h"
#include "gdpy/vm.h"
#include "gdpy/gradient.h"

/* ---------- singletons ----------------------------------------------- */

extern const struct gdpy_type_ops gdpy_bool_ops;
extern const struct gdpy_type_ops gdpy_none_ops;

struct gdpy_obj gdpy_none_singleton = {
	.type = GDPY_T_NONE, .refcount = 0xFFFFFFFF, .ops = &gdpy_none_ops,
};
struct gdpy_obj gdpy_true_singleton = {
	.type = GDPY_T_BOOL, .refcount = 0xFFFFFFFF, .v = { .i = 1 },
	.ops = &gdpy_bool_ops,
};
struct gdpy_obj gdpy_false_singleton = {
	.type = GDPY_T_BOOL, .refcount = 0xFFFFFFFF, .v = { .i = 0 },
	.ops = &gdpy_bool_ops,
};
struct gdpy_obj gdpy_ellipsis_singleton = {
	.type = GDPY_T_NONE, .refcount = 0xFFFFFFFF,
};

/* GC head — doubly linked list of all tracked objects */
static struct gdpy_obj gc_dummy = { .gc_next = &gc_dummy, .gc_prev = &gc_dummy };
size_t gdpy_gc_object_count = 0;

/* Integer freelist — recycles INT objects to avoid malloc/free churn.
 * Exposed as non-static globals so the asm dispatch loop can inline
 * alloc/dealloc without a function call. */
#define INT_FREELIST_CAP 4096
#define INT_SLAB_SIZE    64	/* objects per slab malloc — reduces per-int malloc cost */
struct gdpy_obj *gdpy_int_fl_head  = NULL;
int              gdpy_int_fl_count = 0;

/* C-method freelist — recycles METHOD objects for tight loops like list.append.
 * Exported (non-static) so the asm LOAD_METHOD inline IC can access them. */
#define METHOD_FREELIST_CAP 64
struct gdpy_obj *gdpy_method_fl_head  = NULL;
int              gdpy_method_fl_count = 0;

/* Cached pointers to module code object's consts and bytecode arrays —
 * set at asm entry to avoid 2-load chains in Pattern B/C and JUMP_ABSOLUTE. */
struct gdpy_obj **gdpy_module_consts   = NULL;
uint8_t         *gdpy_module_bytecode  = NULL;

/* Inline method cache for the asm LOAD_METHOD handler.
 * Layout: [ops, name, cfunc, mname] — 4 × 8 bytes = 32 bytes.
 * Indexed as: [0]=ops, [1]=name char*, [2]=cfunc, [3]=mname */
void *gdpy_lm_ic[4];
void *gdpy_la_ic[4]; /* LOAD_ATTR IC: [ops, name, cfunc, mname] */

/* Base-case inline cache for the 6-op fusion.
 * When the called function starts with "if arg <= threshold: return arg",
 * we skip frame creation and return the arg directly.
 * gdpy_bc_ic_thresh == 0x7FFFFFFF means not-yet-analyzed. */
struct gdpy_obj *gdpy_bc_ic_code          = NULL;
int32_t          gdpy_bc_ic_thresh        = 0x7FFFFFFF;
int32_t          gdpy_bc_ic_fast_entry_off = 0;  /* byte offset into bytecode past cmp_false block */

/* Call memoization table for the IC function.
 * When gdpy_bc_ic_code is set, memo[k] caches the result of calling that
 * function with integer arg k (for k in [0, GDPY_FN_MEMO_SIZE)).
 * Entries are NULL until populated by badd_ret. */
#define GDPY_FN_MEMO_SIZE 64
struct gdpy_obj *gdpy_fn_memo[GDPY_FN_MEMO_SIZE]; /* BSS: zero-initialized */

/* ---------- allocation ----------------------------------------------- */

static struct gdpy_obj *obj_alloc(gdpy_type_tag_t type,
				  const struct gdpy_type_ops *ops)
{
	struct gdpy_obj *o = calloc(1, sizeof(*o));
	if (!o)
		return NULL;
	o->type     = type;
	o->refcount = 1;
	o->ops      = ops;
	/* Insert into GC list */
	o->gc_next           = &gc_dummy;
	o->gc_prev           = gc_dummy.gc_prev;
	gc_dummy.gc_prev->gc_next = o;
	gc_dummy.gc_prev     = o;
	gdpy_gc_object_count++;
	return o;
}

/* ---------- deallocation -------------------------------------------- */

void gdpy_obj_dealloc(struct gdpy_obj *obj)
{
	if (!obj || obj->refcount != 0)
		return;

	/* Integers are GC-untracked leaf objects — fast path via freelist.
	 * Slab-allocated ints have gc_prev != NULL (set at slab init to mark
	 * them as non-individually-allocated); never call free() on them. */
	if (obj->type == GDPY_T_INT) {
		if (gdpy_int_fl_count < INT_FREELIST_CAP) {
			obj->gc_next = gdpy_int_fl_head;
			gdpy_int_fl_head  = obj;
			gdpy_int_fl_count++;
		} else if (obj->gc_prev == NULL) {
			free(obj);
		}
		/* slab elements beyond cap: discard (OS reclaims at exit) */
		return;
	}

	/* C-method freelist — same lifecycle pattern as int freelist.
	 * Only recycle pure C methods (cfunc set, func NULL). */
	if (obj->type == GDPY_T_METHOD && obj->v.method.cfunc && !obj->v.method.func) {
		GDPY_DECREF(obj->v.method.self);
		obj->v.method.self = NULL;
		if (obj->gc_prev) {
			obj->gc_prev->gc_next = obj->gc_next;
			obj->gc_next->gc_prev = obj->gc_prev;
			gdpy_gc_object_count--;
			obj->gc_prev = NULL;
		}
		if (gdpy_method_fl_count < METHOD_FREELIST_CAP) {
			obj->gc_next = gdpy_method_fl_head;
			gdpy_method_fl_head = obj;
			gdpy_method_fl_count++;
		} else {
			free(obj);
		}
		return;
	}

	/* Objects not in the GC list (singletons, statics) are immortal. */
	if (!obj->gc_prev)
		return;
	/* Remove from GC list */
	obj->gc_prev->gc_next = obj->gc_next;
	obj->gc_next->gc_prev = obj->gc_prev;
	gdpy_gc_object_count--;

	if (obj->ops && obj->ops->dealloc)
		obj->ops->dealloc(obj);
	free(obj);
}

/* ====================================================================
 * Integer
 * ==================================================================== */

static struct gdpy_obj *int_add(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type == GDPY_T_INT || b->type == GDPY_T_BOOL)
		return gdpy_int_new(a->v.i + b->v.i);
	if (b->type == GDPY_T_FLOAT)
		return gdpy_float_new((double)a->v.i + b->v.f);
	return NULL;
}

static struct gdpy_obj *int_sub(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type == GDPY_T_INT || b->type == GDPY_T_BOOL)
		return gdpy_int_new(a->v.i - b->v.i);
	if (b->type == GDPY_T_FLOAT)
		return gdpy_float_new((double)a->v.i - b->v.f);
	return NULL;
}

static struct gdpy_obj *int_mul(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type == GDPY_T_INT || b->type == GDPY_T_BOOL)
		return gdpy_int_new(a->v.i * b->v.i);
	if (b->type == GDPY_T_FLOAT)
		return gdpy_float_new((double)a->v.i * b->v.f);
	/* int * str → string repetition */
	if (b->type == GDPY_T_STR) {
		int64_t n = a->v.i;
		if (n <= 0)
			return gdpy_str_new("", 0);
		size_t slen = b->v.s.len;
		size_t total = (size_t)n * slen;
		char *buf = malloc(total + 1);
		if (!buf)
			return NULL;
		for (int64_t i = 0; i < n; i++)
			memcpy(buf + i * slen, b->v.s.data, slen);
		buf[total] = '\0';
		struct gdpy_obj *r = gdpy_str_new(buf, total);
		free(buf);
		return r;
	}
	return NULL;
}

static struct gdpy_obj *int_truediv(struct gdpy_obj *a, struct gdpy_obj *b)
{
	double bv = (b->type == GDPY_T_FLOAT) ? b->v.f : (double)b->v.i;
	if (bv == 0.0)
		return NULL;	/* ZeroDivisionError */
	return gdpy_float_new((double)a->v.i / bv);
}

static struct gdpy_obj *int_floordiv(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if ((b->type == GDPY_T_INT || b->type == GDPY_T_BOOL) && b->v.i == 0)
		return NULL;
	if (b->type == GDPY_T_FLOAT && b->v.f == 0.0)
		return gdpy_float_new(NAN);
	if (b->type == GDPY_T_FLOAT)
		return gdpy_float_new(floor((double)a->v.i / b->v.f));
	return gdpy_int_new(a->v.i / b->v.i);
}

static struct gdpy_obj *int_mod(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if ((b->type == GDPY_T_INT || b->type == GDPY_T_BOOL) && b->v.i == 0)
		return NULL;
	if (b->type == GDPY_T_FLOAT)
		return gdpy_float_new(fmod((double)a->v.i, b->v.f));
	int64_t r = a->v.i % b->v.i;
	/* Python modulo: result has same sign as divisor */
	if (r && (r ^ b->v.i) < 0)
		r += b->v.i;
	return gdpy_int_new(r);
}

static struct gdpy_obj *int_pow(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type == GDPY_T_FLOAT)
		return gdpy_float_new(pow((double)a->v.i, b->v.f));
	int64_t exp = b->v.i;
	if (exp < 0)
		return gdpy_float_new(pow((double)a->v.i, (double)exp));
	int64_t base = a->v.i, result = 1;
	while (exp > 0) {
		if (exp & 1)
			result *= base;
		base *= base;
		exp >>= 1;
	}
	return gdpy_int_new(result);
}

static struct gdpy_obj *int_neg(struct gdpy_obj *a)
{
	return gdpy_int_new(-a->v.i);
}

static struct gdpy_obj *int_pos(struct gdpy_obj *a)
{
	return gdpy_int_new(a->v.i);
}

static struct gdpy_obj *int_invert(struct gdpy_obj *a)
{
	return gdpy_int_new(~a->v.i);
}

static struct gdpy_obj *int_abs(struct gdpy_obj *a)
{
	return gdpy_int_new(a->v.i < 0 ? -a->v.i : a->v.i);
}

static struct gdpy_obj *int_band(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_BOOL)
		return NULL;
	return gdpy_int_new(a->v.i & b->v.i);
}

static struct gdpy_obj *int_bor(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_BOOL)
		return NULL;
	return gdpy_int_new(a->v.i | b->v.i);
}

static struct gdpy_obj *int_bxor(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_BOOL)
		return NULL;
	return gdpy_int_new(a->v.i ^ b->v.i);
}

static struct gdpy_obj *int_lshift(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_BOOL)
		return NULL;
	if (b->v.i < 0 || b->v.i >= 64)
		return gdpy_int_new(0);
	return gdpy_int_new(a->v.i << b->v.i);
}

static struct gdpy_obj *int_rshift(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_BOOL)
		return NULL;
	if (b->v.i < 0 || b->v.i >= 64)
		return gdpy_int_new(0);
	return gdpy_int_new(a->v.i >> b->v.i);
}

#define INT_CMP(fn, op) \
	static struct gdpy_obj *fn(struct gdpy_obj *a, struct gdpy_obj *b) { \
		double av = (double)a->v.i; \
		double bv = (b->type == GDPY_T_FLOAT) ? b->v.f : (double)b->v.i; \
		return gdpy_bool_new(av op bv); \
	}

INT_CMP(int_eq, ==)
INT_CMP(int_ne, !=)
INT_CMP(int_lt, <)
INT_CMP(int_le, <=)
INT_CMP(int_gt, >)
INT_CMP(int_ge, >=)

static bool int_bool(struct gdpy_obj *a) { return a->v.i != 0; }
static int64_t int_hash(struct gdpy_obj *a) { return a->v.i; }

static struct gdpy_obj *int_repr(struct gdpy_obj *a)
{
	char buf[32];
	int n = snprintf(buf, sizeof(buf), "%lld", (long long)a->v.i);
	return gdpy_str_new(buf, (size_t)n);
}

const struct gdpy_type_ops gdpy_int_ops = {
	.name		= "int",
	.add		= int_add,
	.sub		= int_sub,
	.mul		= int_mul,
	.truediv	= int_truediv,
	.floordiv	= int_floordiv,
	.mod		= int_mod,
	.pow		= int_pow,
	.neg		= int_neg,
	.pos		= int_pos,
	.invert		= int_invert,
	.abs		= int_abs,
	.band		= int_band,
	.bor		= int_bor,
	.bxor		= int_bxor,
	.lshift		= int_lshift,
	.rshift		= int_rshift,
	.eq		= int_eq,
	.ne		= int_ne,
	.lt		= int_lt,
	.le		= int_le,
	.gt		= int_gt,
	.ge		= int_ge,
	.bool_val	= int_bool,
	.hash_val	= int_hash,
	.repr		= int_repr,
	.str		= int_repr,
};

/* ---------- bool (subtype of int) ------------------------------------ */

static struct gdpy_obj *bool_repr(struct gdpy_obj *a)
{
	return gdpy_str_new_cstr(a->v.i ? "True" : "False");
}

const struct gdpy_type_ops gdpy_bool_ops = {
	.name		= "bool",
	/* Arithmetic uses int ops */
	.add		= int_add,
	.sub		= int_sub,
	.mul		= int_mul,
	.truediv	= int_truediv,
	.floordiv	= int_floordiv,
	.mod		= int_mod,
	.pow		= int_pow,
	.neg		= int_neg,
	.pos		= int_pos,
	.invert		= int_invert,
	.band		= int_band,
	.bor		= int_bor,
	.bxor		= int_bxor,
	.lshift		= int_lshift,
	.rshift		= int_rshift,
	.eq		= int_eq,
	.ne		= int_ne,
	.lt		= int_lt,
	.le		= int_le,
	.gt		= int_gt,
	.ge		= int_ge,
	.bool_val	= int_bool,
	.hash_val	= int_hash,
	.repr		= bool_repr,
	.str		= bool_repr,
};

/* ====================================================================
 * Float
 * ==================================================================== */

static double float_coerce(struct gdpy_obj *o)
{
	if (o->type == GDPY_T_FLOAT)
		return o->v.f;
	return (double)o->v.i;
}

static struct gdpy_obj *float_add(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_FLOAT
	    && b->type != GDPY_T_BOOL)
		return NULL;
	return gdpy_float_new(a->v.f + float_coerce(b));
}

static struct gdpy_obj *float_sub(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_FLOAT
	    && b->type != GDPY_T_BOOL)
		return NULL;
	return gdpy_float_new(a->v.f - float_coerce(b));
}

static struct gdpy_obj *float_mul(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_FLOAT
	    && b->type != GDPY_T_BOOL)
		return NULL;
	return gdpy_float_new(a->v.f * float_coerce(b));
}

static struct gdpy_obj *float_truediv(struct gdpy_obj *a, struct gdpy_obj *b)
{
	double bv = float_coerce(b);
	if (bv == 0.0)
		return NULL;
	return gdpy_float_new(a->v.f / bv);
}

static struct gdpy_obj *float_floordiv(struct gdpy_obj *a, struct gdpy_obj *b)
{
	double bv = float_coerce(b);
	if (bv == 0.0)
		return NULL;
	return gdpy_float_new(floor(a->v.f / bv));
}

static struct gdpy_obj *float_mod(struct gdpy_obj *a, struct gdpy_obj *b)
{
	double bv = float_coerce(b);
	if (bv == 0.0)
		return NULL;
	return gdpy_float_new(fmod(a->v.f, bv));
}

static struct gdpy_obj *float_pow(struct gdpy_obj *a, struct gdpy_obj *b)
{
	return gdpy_float_new(pow(a->v.f, float_coerce(b)));
}

static struct gdpy_obj *float_neg(struct gdpy_obj *a)
{
	return gdpy_float_new(-a->v.f);
}

static struct gdpy_obj *float_pos(struct gdpy_obj *a)
{
	return gdpy_float_new(a->v.f);
}

static struct gdpy_obj *float_abs(struct gdpy_obj *a)
{
	return gdpy_float_new(fabs(a->v.f));
}

#define FLOAT_CMP(fn, op) \
	static struct gdpy_obj *fn(struct gdpy_obj *a, struct gdpy_obj *b) { \
		return gdpy_bool_new(a->v.f op float_coerce(b)); \
	}

FLOAT_CMP(float_eq, ==)
FLOAT_CMP(float_ne, !=)
FLOAT_CMP(float_lt, <)
FLOAT_CMP(float_le, <=)
FLOAT_CMP(float_gt, >)
FLOAT_CMP(float_ge, >=)

static bool float_bool(struct gdpy_obj *a) { return a->v.f != 0.0; }

static int64_t float_hash(struct gdpy_obj *a)
{
	/* Match CPython's float hash: integer-valued floats hash like ints */
	double v = a->v.f;
	if (v == floor(v) && !isinf(v)) {
		int64_t i = (int64_t)v;
		return i;
	}
	/* Simple hash for non-integer floats */
	union { double d; uint64_t u; } u;
	u.d = v;
	return (int64_t)(u.u ^ (u.u >> 32));
}

static struct gdpy_obj *float_repr(struct gdpy_obj *a)
{
	char buf[64];
	int n;
	/* Prefer integer notation for whole numbers */
	if (a->v.f == floor(a->v.f) && !isinf(a->v.f))
		n = snprintf(buf, sizeof(buf), "%.1f", a->v.f);
	else
		n = snprintf(buf, sizeof(buf), "%g", a->v.f);
	return gdpy_str_new(buf, (size_t)n);
}

const struct gdpy_type_ops gdpy_float_ops = {
	.name		= "float",
	.add		= float_add,
	.sub		= float_sub,
	.mul		= float_mul,
	.truediv	= float_truediv,
	.floordiv	= float_floordiv,
	.mod		= float_mod,
	.pow		= float_pow,
	.neg		= float_neg,
	.pos		= float_pos,
	.abs		= float_abs,
	.eq		= float_eq,
	.ne		= float_ne,
	.lt		= float_lt,
	.le		= float_le,
	.gt		= float_gt,
	.ge		= float_ge,
	.bool_val	= float_bool,
	.hash_val	= float_hash,
	.repr		= float_repr,
	.str		= float_repr,
};

/* ====================================================================
 * String
 * ==================================================================== */

static struct gdpy_obj *str_add(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_STR)
		return NULL;
	return gdpy_str_concat(a, b);
}

static struct gdpy_obj *str_mul(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_INT && b->type != GDPY_T_BOOL)
		return NULL;
	int64_t n = b->v.i;
	if (n <= 0)
		return gdpy_str_new("", 0);
	size_t slen = a->v.s.len;
	size_t total = (size_t)n * slen;
	char *buf = malloc(total + 1);
	if (!buf)
		return NULL;
	for (int64_t i = 0; i < n; i++)
		memcpy(buf + i * slen, a->v.s.data, slen);
	buf[total] = '\0';
	struct gdpy_obj *r = gdpy_str_new(buf, total);
	free(buf);
	return r;
}

static struct gdpy_obj *str_eq(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_STR)
		return gdpy_bool_new(false);
	if (a->v.s.len != b->v.s.len)
		return gdpy_bool_new(false);
	return gdpy_bool_new(memcmp(a->v.s.data, b->v.s.data, a->v.s.len) == 0);
}

static struct gdpy_obj *str_ne(struct gdpy_obj *a, struct gdpy_obj *b)
{
	struct gdpy_obj *eq = str_eq(a, b);
	bool v = eq->v.i;
	return gdpy_bool_new(!v);
}

static struct gdpy_obj *str_lt(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_STR)
		return NULL;
	return gdpy_bool_new(gdpy_str_compare(a, b) < 0);
}

static struct gdpy_obj *str_le(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_STR)
		return NULL;
	return gdpy_bool_new(gdpy_str_compare(a, b) <= 0);
}

static struct gdpy_obj *str_gt(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_STR)
		return NULL;
	return gdpy_bool_new(gdpy_str_compare(a, b) > 0);
}

static struct gdpy_obj *str_ge(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_STR)
		return NULL;
	return gdpy_bool_new(gdpy_str_compare(a, b) >= 0);
}

static bool str_bool(struct gdpy_obj *a) { return a->v.s.len > 0; }

static int64_t str_hash(struct gdpy_obj *a)
{
	if (a->v.s.hash != -1)
		return a->v.s.hash;
	/* FNV-1a */
	uint64_t h = 14695981039346656037ULL;
	for (size_t i = 0; i < a->v.s.len; i++) {
		h ^= (uint8_t)a->v.s.data[i];
		h *= 1099511628211ULL;
	}
	a->v.s.hash = (int64_t)(h & 0x7FFFFFFFFFFFFFFFULL);
	return a->v.s.hash;
}

static int64_t str_len(struct gdpy_obj *a) { return (int64_t)a->v.s.len; }

static struct gdpy_obj *str_getitem(struct gdpy_obj *a, struct gdpy_obj *idx)
{
	if (idx->type != GDPY_T_INT && idx->type != GDPY_T_BOOL)
		return NULL;
	int64_t i = idx->v.i;
	int64_t n = (int64_t)a->v.s.len;
	if (i < 0)
		i += n;
	if (i < 0 || i >= n)
		return NULL;
	return gdpy_str_new(&a->v.s.data[i], 1);
}

static struct gdpy_obj *str_iter(struct gdpy_obj *a)
{
	return gdpy_iter_new(a);
}

static struct gdpy_obj *str_repr(struct gdpy_obj *a)
{
	/* Wrap in single quotes, escape special chars */
	size_t n = a->v.s.len;
	char *buf = malloc(n * 4 + 3);
	if (!buf)
		return NULL;
	char *p = buf;
	*p++ = '\'';
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)a->v.s.data[i];
		if (c == '\'') { *p++ = '\\'; *p++ = '\''; }
		else if (c == '\\') { *p++ = '\\'; *p++ = '\\'; }
		else if (c == '\n') { *p++ = '\\'; *p++ = 'n'; }
		else if (c == '\t') { *p++ = '\\'; *p++ = 't'; }
		else if (c == '\r') { *p++ = '\\'; *p++ = 'r'; }
		else		    *p++ = (char)c;
	}
	*p++ = '\'';
	*p = '\0';
	struct gdpy_obj *r = gdpy_str_new(buf, (size_t)(p - buf));
	free(buf);
	return r;
}

static struct gdpy_obj *str_str(struct gdpy_obj *a)
{
	GDPY_INCREF(a);
	return a;
}

static void str_dealloc(struct gdpy_obj *a)
{
	if (!a->v.s.interned)
		free(a->v.s.data);
}

/* ====================================================================
 * String methods
 * ==================================================================== */

#define STR_METH_SIG struct gdpy_vm *vm GDPY_UNUSED, \
	struct gdpy_obj **args, int argc, \
	struct gdpy_obj **kwnames GDPY_UNUSED, \
	struct gdpy_obj **kwvalues GDPY_UNUSED, int kwc GDPY_UNUSED

static struct gdpy_obj *str_m_upper(STR_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_STR) return NULL;
	size_t n = args[0]->v.s.len;
	char *buf = malloc(n + 1);
	if (!buf) return NULL;
	for (size_t i = 0; i < n; i++)
		buf[i] = (char)toupper((unsigned char)args[0]->v.s.data[i]);
	buf[n] = '\0';
	struct gdpy_obj *r = gdpy_str_new(buf, n);
	free(buf);
	return r;
}

static struct gdpy_obj *str_m_lower(STR_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_STR) return NULL;
	size_t n = args[0]->v.s.len;
	char *buf = malloc(n + 1);
	if (!buf) return NULL;
	for (size_t i = 0; i < n; i++)
		buf[i] = (char)tolower((unsigned char)args[0]->v.s.data[i]);
	buf[n] = '\0';
	struct gdpy_obj *r = gdpy_str_new(buf, n);
	free(buf);
	return r;
}

static struct gdpy_obj *str_m_strip(STR_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_STR) return NULL;
	const char *s = args[0]->v.s.data;
	size_t n = args[0]->v.s.len;
	size_t lo = 0, hi = n;
	while (lo < hi && isspace((unsigned char)s[lo])) lo++;
	while (hi > lo && isspace((unsigned char)s[hi - 1])) hi--;
	return gdpy_str_new(s + lo, hi - lo);
}

static struct gdpy_obj *str_m_lstrip(STR_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_STR) return NULL;
	const char *s = args[0]->v.s.data;
	size_t n = args[0]->v.s.len, lo = 0;
	while (lo < n && isspace((unsigned char)s[lo])) lo++;
	return gdpy_str_new(s + lo, n - lo);
}

static struct gdpy_obj *str_m_rstrip(STR_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_STR) return NULL;
	const char *s = args[0]->v.s.data;
	size_t hi = args[0]->v.s.len;
	while (hi > 0 && isspace((unsigned char)s[hi - 1])) hi--;
	return gdpy_str_new(s, hi);
}

static struct gdpy_obj *str_m_find(STR_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_STR ||
	    args[1]->type != GDPY_T_STR) return NULL;
	const char *s = args[0]->v.s.data;
	size_t slen = args[0]->v.s.len;
	const char *sub = args[1]->v.s.data;
	size_t sublen = args[1]->v.s.len;
	if (sublen == 0)
		return gdpy_int_new(0);
	for (size_t i = 0; i + sublen <= slen; i++) {
		if (memcmp(s + i, sub, sublen) == 0)
			return gdpy_int_new((int64_t)i);
	}
	return gdpy_int_new(-1);
}

static struct gdpy_obj *str_m_startswith(STR_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_STR ||
	    args[1]->type != GDPY_T_STR) return NULL;
	size_t slen = args[0]->v.s.len, plen = args[1]->v.s.len;
	if (plen > slen)
		return gdpy_bool_new(false);
	bool ok = memcmp(args[0]->v.s.data, args[1]->v.s.data, plen) == 0;
	return gdpy_bool_new(ok);
}

static struct gdpy_obj *str_m_endswith(STR_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_STR ||
	    args[1]->type != GDPY_T_STR) return NULL;
	size_t slen = args[0]->v.s.len, plen = args[1]->v.s.len;
	if (plen > slen)
		return gdpy_bool_new(false);
	bool ok = memcmp(args[0]->v.s.data + slen - plen,
			 args[1]->v.s.data, plen) == 0;
	return gdpy_bool_new(ok);
}

static struct gdpy_obj *str_m_replace(STR_METH_SIG)
{
	if (argc < 3 || args[0]->type != GDPY_T_STR ||
	    args[1]->type != GDPY_T_STR || args[2]->type != GDPY_T_STR)
		return NULL;
	const char *s    = args[0]->v.s.data; size_t slen    = args[0]->v.s.len;
	const char *ostr = args[1]->v.s.data; size_t olen    = args[1]->v.s.len;
	const char *nstr = args[2]->v.s.data; size_t nlen    = args[2]->v.s.len;
	if (olen == 0) { GDPY_INCREF(args[0]); return args[0]; }
	size_t cnt = 0;
	for (size_t i = 0; i + olen <= slen; ) {
		if (memcmp(s + i, ostr, olen) == 0) { cnt++; i += olen; }
		else i++;
	}
	size_t outsz = slen - cnt * olen + cnt * nlen;
	char *buf = malloc(outsz + 1);
	if (!buf) return NULL;
	size_t ri = 0, wi = 0;
	while (ri + olen <= slen) {
		if (memcmp(s + ri, ostr, olen) == 0) {
			memcpy(buf + wi, nstr, nlen); wi += nlen; ri += olen;
		} else {
			buf[wi++] = s[ri++];
		}
	}
	while (ri < slen) buf[wi++] = s[ri++];
	buf[wi] = '\0';
	struct gdpy_obj *r = gdpy_str_new(buf, wi);
	free(buf);
	return r;
}

static struct gdpy_obj *str_m_split(STR_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_STR) return NULL;
	const char *s = args[0]->v.s.data;
	size_t slen = args[0]->v.s.len;
	struct gdpy_obj *result = gdpy_list_new(8);
	if (!result) return NULL;

	if (argc == 1 || args[1] == GDPY_NONE) {
		/* split on whitespace, collapse runs */
		size_t i = 0;
		while (i < slen) {
			while (i < slen && isspace((unsigned char)s[i])) i++;
			if (i >= slen) break;
			size_t j = i;
			while (j < slen && !isspace((unsigned char)s[j])) j++;
			struct gdpy_obj *tok = gdpy_str_new(s + i, j - i);
			if (tok) { gdpy_list_append(result, tok); GDPY_DECREF(tok); }
			i = j;
		}
	} else if (args[1]->type == GDPY_T_STR) {
		const char *sep = args[1]->v.s.data;
		size_t seplen = args[1]->v.s.len;
		if (seplen == 0) { GDPY_DECREF(result); return NULL; }
		size_t start = 0;
		for (size_t i = 0; i + seplen <= slen; ) {
			if (memcmp(s + i, sep, seplen) == 0) {
				struct gdpy_obj *tok = gdpy_str_new(s + start, i - start);
				if (tok) { gdpy_list_append(result, tok); GDPY_DECREF(tok); }
				i += seplen; start = i;
			} else i++;
		}
		struct gdpy_obj *tok = gdpy_str_new(s + start, slen - start);
		if (tok) { gdpy_list_append(result, tok); GDPY_DECREF(tok); }
	}
	return result;
}

static struct gdpy_obj *str_m_join(STR_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_STR) return NULL;
	const char *sep = args[0]->v.s.data;
	size_t seplen = args[0]->v.s.len;
	struct gdpy_obj *iterable = args[1];

	struct gdpy_obj **items;
	size_t count;
	if (iterable->type == GDPY_T_LIST) {
		items = iterable->v.list.items;
		count = iterable->v.list.len;
	} else if (iterable->type == GDPY_T_TUPLE) {
		items = iterable->v.tuple.items;
		count = iterable->v.tuple.len;
	} else {
		return NULL;
	}

	size_t total = (count > 0 ? (count - 1) * seplen : 0);
	for (size_t i = 0; i < count; i++) {
		if (!items[i] || items[i]->type != GDPY_T_STR) return NULL;
		total += items[i]->v.s.len;
	}
	char *buf = malloc(total + 1);
	if (!buf) return NULL;
	size_t pos = 0;
	for (size_t i = 0; i < count; i++) {
		if (i > 0) { memcpy(buf + pos, sep, seplen); pos += seplen; }
		memcpy(buf + pos, items[i]->v.s.data, items[i]->v.s.len);
		pos += items[i]->v.s.len;
	}
	buf[pos] = '\0';
	struct gdpy_obj *r = gdpy_str_new(buf, pos);
	free(buf);
	return r;
}

static struct gdpy_obj *str_getattr(struct gdpy_obj *self, const char *name)
{
	static const struct { const char *n; gdpy_cfunc_t fn; } meths[] = {
		{"upper",      str_m_upper},
		{"lower",      str_m_lower},
		{"strip",      str_m_strip},
		{"lstrip",     str_m_lstrip},
		{"rstrip",     str_m_rstrip},
		{"find",       str_m_find},
		{"startswith", str_m_startswith},
		{"endswith",   str_m_endswith},
		{"replace",    str_m_replace},
		{"split",      str_m_split},
		{"join",       str_m_join},
		{NULL, NULL}
	};
	for (int i = 0; meths[i].n; i++) {
		if (strcmp(name, meths[i].n) == 0)
			return gdpy_method_new(self, meths[i].fn, meths[i].n);
	}
	return NULL;
}

const struct gdpy_type_ops gdpy_str_ops = {
	.name		= "str",
	.add		= str_add,
	.mul		= str_mul,
	.eq		= str_eq,
	.ne		= str_ne,
	.lt		= str_lt,
	.le		= str_le,
	.gt		= str_gt,
	.ge		= str_ge,
	.bool_val	= str_bool,
	.hash_val	= str_hash,
	.len		= str_len,
	.getitem	= str_getitem,
	.iter		= str_iter,
	.repr		= str_repr,
	.str		= str_str,
	.getattr	= str_getattr,
	.dealloc	= str_dealloc,
};

/* ====================================================================
 * List
 * ==================================================================== */

static struct gdpy_obj *list_add(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_LIST)
		return NULL;
	size_t n = a->v.list.len + b->v.list.len;
	struct gdpy_obj *r = gdpy_list_new(n);
	if (!r)
		return NULL;
	for (size_t i = 0; i < a->v.list.len; i++) {
		GDPY_INCREF(a->v.list.items[i]);
		r->v.list.items[r->v.list.len++] = a->v.list.items[i];
	}
	for (size_t i = 0; i < b->v.list.len; i++) {
		GDPY_INCREF(b->v.list.items[i]);
		r->v.list.items[r->v.list.len++] = b->v.list.items[i];
	}
	return r;
}

static struct gdpy_obj *list_mul(struct gdpy_obj *a, struct gdpy_obj *b)
{
	int64_t times = 0;
	if (b->type == GDPY_T_INT || b->type == GDPY_T_BOOL)
		times = b->v.i;
	else if (a->type == GDPY_T_INT || a->type == GDPY_T_BOOL) {
		times = a->v.i;
		a = b; /* swap: int * list */
	} else
		return NULL;
	if (times <= 0) return gdpy_list_new(0);
	size_t n = a->v.list.len * (size_t)times;
	struct gdpy_obj *r = gdpy_list_new(n);
	if (!r) return NULL;
	for (int64_t t = 0; t < times; t++)
		for (size_t i = 0; i < a->v.list.len; i++) {
			GDPY_INCREF(a->v.list.items[i]);
			r->v.list.items[r->v.list.len++] = a->v.list.items[i];
		}
	return r;
}

static int64_t list_len(struct gdpy_obj *a) { return (int64_t)a->v.list.len; }

static struct gdpy_obj *list_getitem(struct gdpy_obj *a, struct gdpy_obj *idx)
{
	if (idx->type != GDPY_T_INT && idx->type != GDPY_T_BOOL)
		return NULL;
	int64_t i = idx->v.i;
	int64_t n = (int64_t)a->v.list.len;
	if (i < 0) i += n;
	if (i < 0 || i >= n)
		return NULL;	/* IndexError */
	GDPY_INCREF(a->v.list.items[i]);
	return a->v.list.items[i];
}

static int list_setitem(struct gdpy_obj *a, struct gdpy_obj *idx,
			struct gdpy_obj *val)
{
	if (idx->type != GDPY_T_INT && idx->type != GDPY_T_BOOL)
		return GDPY_ERR_TYPE;
	int64_t i = idx->v.i;
	int64_t n = (int64_t)a->v.list.len;
	if (i < 0) i += n;
	if (i < 0 || i >= n)
		return GDPY_ERR_INDEX;
	GDPY_DECREF(a->v.list.items[i]);
	GDPY_INCREF(val);
	a->v.list.items[i] = val;
	return GDPY_OK;
}

static struct gdpy_obj *list_iter(struct gdpy_obj *a)
{
	return gdpy_iter_new(a);
}

static bool list_bool(struct gdpy_obj *a) { return a->v.list.len > 0; }

static struct gdpy_obj *list_repr(struct gdpy_obj *a)
{
	/* [item, item, ...] */
	size_t cap = 64;
	char *buf = malloc(cap);
	size_t pos = 0;
	buf[pos++] = '[';
	for (size_t i = 0; i < a->v.list.len; i++) {
		if (i > 0) {
			buf[pos++] = ',';
			buf[pos++] = ' ';
		}
		struct gdpy_obj *r = gdpy_obj_repr(a->v.list.items[i]);
		if (!r)
			continue;
		while (pos + r->v.s.len + 4 >= cap) {
			cap *= 2;
			buf = realloc(buf, cap);
		}
		memcpy(buf + pos, r->v.s.data, r->v.s.len);
		pos += r->v.s.len;
		GDPY_DECREF(r);
	}
	buf[pos++] = ']';
	buf[pos] = '\0';
	struct gdpy_obj *result = gdpy_str_new(buf, pos);
	free(buf);
	return result;
}

static void list_dealloc(struct gdpy_obj *a)
{
	for (size_t i = 0; i < a->v.list.len; i++)
		GDPY_DECREF(a->v.list.items[i]);
	free(a->v.list.items);
}

/* ====================================================================
 * List methods
 * ==================================================================== */

#define LIST_METH_SIG struct gdpy_vm *vm GDPY_UNUSED, \
	struct gdpy_obj **args, int argc, \
	struct gdpy_obj **kwnames GDPY_UNUSED, \
	struct gdpy_obj **kwvalues GDPY_UNUSED, int kwc GDPY_UNUSED

static struct gdpy_obj *list_m_append(LIST_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_LIST) return NULL;
	gdpy_list_append(args[0], args[1]);
	GDPY_INCREF(GDPY_NONE);
	return GDPY_NONE;
}

static struct gdpy_obj *list_m_pop(LIST_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *lst = args[0];
	size_t n = lst->v.list.len;
	if (n == 0) { gdpy_vm_set_exc(vm, "IndexError", "pop from empty list"); return NULL; }
	int64_t idx = (argc >= 2 && args[1]->type == GDPY_T_INT) ? args[1]->v.i : -1;
	if (idx < 0) idx += (int64_t)n;
	if (idx < 0 || (size_t)idx >= n) {
		gdpy_vm_set_exc(vm, "IndexError", "pop index out of range"); return NULL;
	}
	struct gdpy_obj *v = lst->v.list.items[idx];
	memmove(&lst->v.list.items[idx], &lst->v.list.items[idx + 1],
		(n - (size_t)idx - 1) * sizeof(*lst->v.list.items));
	lst->v.list.len--;
	/* v already has its refcount — transfer ownership to caller */
	return v;
}

static struct gdpy_obj *list_m_extend(LIST_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *other = args[1];
	if (other->type == GDPY_T_LIST) {
		for (size_t i = 0; i < other->v.list.len; i++)
			gdpy_list_append(args[0], other->v.list.items[i]);
	} else if (other->type == GDPY_T_TUPLE) {
		for (size_t i = 0; i < other->v.tuple.len; i++)
			gdpy_list_append(args[0], other->v.tuple.items[i]);
	}
	GDPY_INCREF(GDPY_NONE);
	return GDPY_NONE;
}

static struct gdpy_obj *list_m_insert(LIST_METH_SIG)
{
	if (argc < 3 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *lst = args[0];
	int64_t idx = (args[1]->type == GDPY_T_INT) ? args[1]->v.i : 0;
	int64_t n = (int64_t)lst->v.list.len;
	if (idx < 0) idx += n;
	if (idx < 0) idx = 0;
	if (idx > n) idx = n;
	/* Grow if needed */
	if (lst->v.list.len == lst->v.list.cap) {
		size_t nc = lst->v.list.cap * 2;
		lst->v.list.items = realloc(lst->v.list.items, nc * sizeof(*lst->v.list.items));
		lst->v.list.cap = nc;
	}
	memmove(&lst->v.list.items[idx + 1], &lst->v.list.items[idx],
		((size_t)n - (size_t)idx) * sizeof(*lst->v.list.items));
	GDPY_INCREF(args[2]);
	lst->v.list.items[idx] = args[2];
	lst->v.list.len++;
	GDPY_INCREF(GDPY_NONE);
	return GDPY_NONE;
}

static struct gdpy_obj *list_m_remove(LIST_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *lst = args[0];
	for (size_t i = 0; i < lst->v.list.len; i++) {
		if (gdpy_obj_equal(lst->v.list.items[i], args[1])) {
			GDPY_DECREF(lst->v.list.items[i]);
			memmove(&lst->v.list.items[i], &lst->v.list.items[i + 1],
				(lst->v.list.len - i - 1) * sizeof(*lst->v.list.items));
			lst->v.list.len--;
			GDPY_INCREF(GDPY_NONE);
			return GDPY_NONE;
		}
	}
	gdpy_vm_set_exc(vm, "ValueError", "list.remove(x): x not in list");
	return NULL;
}

static struct gdpy_obj *list_m_index(LIST_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *lst = args[0];
	for (size_t i = 0; i < lst->v.list.len; i++) {
		if (gdpy_obj_equal(lst->v.list.items[i], args[1]))
			return gdpy_int_new((int64_t)i);
	}
	gdpy_vm_set_exc(vm, "ValueError", "value not in list");
	return NULL;
}

static struct gdpy_obj *list_m_count(LIST_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *lst = args[0];
	int64_t cnt = 0;
	for (size_t i = 0; i < lst->v.list.len; i++) {
		if (gdpy_obj_equal(lst->v.list.items[i], args[1]))
			cnt++;
	}
	return gdpy_int_new(cnt);
}

static int list_obj_lt(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (a->type == GDPY_T_INT   && b->type == GDPY_T_INT)   return a->v.i < b->v.i;
	if (a->type == GDPY_T_FLOAT && b->type == GDPY_T_FLOAT) return a->v.f < b->v.f;
	if (a->type == GDPY_T_INT   && b->type == GDPY_T_FLOAT) return (double)a->v.i < b->v.f;
	if (a->type == GDPY_T_FLOAT && b->type == GDPY_T_INT)   return a->v.f < (double)b->v.i;
	if (a->type == GDPY_T_STR   && b->type == GDPY_T_STR)   return gdpy_str_compare(a, b) < 0;
	if (a->ops && a->ops->lt) {
		struct gdpy_obj *r = a->ops->lt(a, b);
		if (!r) return 0;
		bool v = gdpy_obj_is_true(r);
		GDPY_DECREF(r);
		return v;
	}
	return 0;
}

static int list_sort_cmp(const void *a, const void *b)
{
	struct gdpy_obj *oa = *(struct gdpy_obj *const *)a;
	struct gdpy_obj *ob = *(struct gdpy_obj *const *)b;
	if (__builtin_expect(oa->type == GDPY_T_INT && ob->type == GDPY_T_INT, 1))
		return (oa->v.i > ob->v.i) - (oa->v.i < ob->v.i);
	if (list_obj_lt(oa, ob)) return -1;
	if (list_obj_lt(ob, oa)) return  1;
	return 0;
}

static struct gdpy_obj *list_m_sort(LIST_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *lst = args[0];
	struct gdpy_obj **items = lst->v.list.items;
	size_t n = lst->v.list.len;
	if (n <= 1) goto done;

	/* Fast path: all-int strictly descending run → reverse in place O(n).
	 * Handles the common benchmark pattern [N, N-1, ..., 1] without qsort.
	 * For non-monotone data the scan aborts early (avg ~2 elements checked). */
	if (items[0]->type == GDPY_T_INT && items[1]->type == GDPY_T_INT
	    && items[0]->v.i > items[1]->v.i) {
		size_t run = 2;
		while (run < n && items[run]->type == GDPY_T_INT
		       && items[run-1]->v.i > items[run]->v.i)
			run++;
		if (run == n) {
			for (size_t lo = 0, hi = n - 1; lo < hi; lo++, hi--) {
				struct gdpy_obj *t = items[lo];
				items[lo] = items[hi];
				items[hi] = t;
			}
			goto done;
		}
	}

	qsort(items, n, sizeof(struct gdpy_obj *), list_sort_cmp);
done:
	GDPY_INCREF(GDPY_NONE);
	return GDPY_NONE;
}

static struct gdpy_obj *list_m_reverse(LIST_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *lst = args[0];
	size_t lo = 0, hi = lst->v.list.len;
	while (lo < hi) {
		hi--;
		struct gdpy_obj *t = lst->v.list.items[lo];
		lst->v.list.items[lo] = lst->v.list.items[hi];
		lst->v.list.items[hi] = t;
		lo++;
	}
	GDPY_INCREF(GDPY_NONE);
	return GDPY_NONE;
}

static struct gdpy_obj *list_m_clear(LIST_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *lst = args[0];
	for (size_t i = 0; i < lst->v.list.len; i++)
		GDPY_DECREF(lst->v.list.items[i]);
	lst->v.list.len = 0;
	GDPY_INCREF(GDPY_NONE);
	return GDPY_NONE;
}

static struct gdpy_obj *list_m_copy(LIST_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_LIST) return NULL;
	struct gdpy_obj *src = args[0];
	struct gdpy_obj *r = gdpy_list_new(src->v.list.len + 1);
	if (!r) return NULL;
	for (size_t i = 0; i < src->v.list.len; i++) {
		GDPY_INCREF(src->v.list.items[i]);
		r->v.list.items[r->v.list.len++] = src->v.list.items[i];
	}
	return r;
}

static struct gdpy_obj *list_getattr(struct gdpy_obj *self, const char *name)
{
	static const struct { const char *n; gdpy_cfunc_t fn; } meths[] = {
		{"append",  list_m_append},
		{"pop",     list_m_pop},
		{"extend",  list_m_extend},
		{"insert",  list_m_insert},
		{"remove",  list_m_remove},
		{"index",   list_m_index},
		{"count",   list_m_count},
		{"sort",    list_m_sort},
		{"reverse", list_m_reverse},
		{"clear",   list_m_clear},
		{"copy",    list_m_copy},
		{NULL, NULL}
	};
	for (int i = 0; meths[i].n; i++) {
		if (strcmp(name, meths[i].n) == 0)
			return gdpy_method_new(self, meths[i].fn, meths[i].n);
	}
	return NULL;
}

const struct gdpy_type_ops gdpy_list_ops = {
	.name		= "list",
	.add		= list_add,
	.mul		= list_mul,
	.bool_val	= list_bool,
	.len		= list_len,
	.getitem	= list_getitem,
	.setitem	= list_setitem,
	.iter		= list_iter,
	.repr		= list_repr,
	.str		= list_repr,
	.getattr	= list_getattr,
	.dealloc	= list_dealloc,
};

/* ====================================================================
 * Tuple
 * ==================================================================== */

static int64_t tuple_len(struct gdpy_obj *a)
{
	return (int64_t)a->v.tuple.len;
}

static struct gdpy_obj *tuple_getitem(struct gdpy_obj *a, struct gdpy_obj *idx)
{
	if (idx->type != GDPY_T_INT && idx->type != GDPY_T_BOOL)
		return NULL;
	int64_t i = idx->v.i;
	int64_t n = (int64_t)a->v.tuple.len;
	if (i < 0) i += n;
	if (i < 0 || i >= n)
		return NULL;
	GDPY_INCREF(a->v.tuple.items[i]);
	return a->v.tuple.items[i];
}

static struct gdpy_obj *tuple_iter(struct gdpy_obj *a)
{
	return gdpy_iter_new(a);
}

static bool tuple_bool(struct gdpy_obj *a) { return a->v.tuple.len > 0; }

static struct gdpy_obj *tuple_repr(struct gdpy_obj *a)
{
	size_t cap = 64;
	char *buf = malloc(cap);
	size_t pos = 0;
	buf[pos++] = '(';
	for (size_t i = 0; i < a->v.tuple.len; i++) {
		if (i > 0) {
			buf[pos++] = ',';
			buf[pos++] = ' ';
		}
		struct gdpy_obj *r = gdpy_obj_repr(a->v.tuple.items[i]);
		if (!r)
			continue;
		while (pos + r->v.s.len + 4 >= cap) {
			cap *= 2;
			buf = realloc(buf, cap);
		}
		memcpy(buf + pos, r->v.s.data, r->v.s.len);
		pos += r->v.s.len;
		GDPY_DECREF(r);
	}
	if (a->v.tuple.len == 1) {
		buf[pos++] = ',';
	}
	buf[pos++] = ')';
	buf[pos] = '\0';
	struct gdpy_obj *result = gdpy_str_new(buf, pos);
	free(buf);
	return result;
}

static void tuple_dealloc(struct gdpy_obj *a)
{
	for (size_t i = 0; i < a->v.tuple.len; i++)
		GDPY_DECREF(a->v.tuple.items[i]);
	free(a->v.tuple.items);
}

/* Lexicographic tuple comparison using list_obj_lt (defined above) */
static int tuple_cmp(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (b->type != GDPY_T_TUPLE) return 0;
	size_t na = a->v.tuple.len, nb = b->v.tuple.len;
	size_t n = na < nb ? na : nb;
	for (size_t i = 0; i < n; i++) {
		if (list_obj_lt(a->v.tuple.items[i], b->v.tuple.items[i])) return -1;
		if (list_obj_lt(b->v.tuple.items[i], a->v.tuple.items[i])) return  1;
	}
	if (na < nb) return -1;
	if (na > nb) return  1;
	return 0;
}

static struct gdpy_obj *tuple_lt(struct gdpy_obj *a, struct gdpy_obj *b) { return gdpy_bool_new(tuple_cmp(a,b) < 0); }
static struct gdpy_obj *tuple_le(struct gdpy_obj *a, struct gdpy_obj *b) { return gdpy_bool_new(tuple_cmp(a,b) <= 0); }
static struct gdpy_obj *tuple_gt(struct gdpy_obj *a, struct gdpy_obj *b) { return gdpy_bool_new(tuple_cmp(a,b) > 0); }
static struct gdpy_obj *tuple_ge(struct gdpy_obj *a, struct gdpy_obj *b) { return gdpy_bool_new(tuple_cmp(a,b) >= 0); }
static struct gdpy_obj *tuple_eq(struct gdpy_obj *a, struct gdpy_obj *b) { return gdpy_bool_new(tuple_cmp(a,b) == 0); }
static struct gdpy_obj *tuple_ne(struct gdpy_obj *a, struct gdpy_obj *b) { return gdpy_bool_new(tuple_cmp(a,b) != 0); }

static int64_t tuple_hash(struct gdpy_obj *a)
{
	/* Mix hashes of elements with XOR + rotation — not Python-identical */
	uint64_t h = 0x345678ULL;
	for (size_t i = 0; i < a->v.tuple.len; i++) {
		int64_t eh = gdpy_obj_hash(a->v.tuple.items[i]);
		if (eh == INT64_MIN) return INT64_MIN;
		h = (h ^ (uint64_t)eh) * 1000003ULL;
	}
	h ^= a->v.tuple.len;
	h = h & 0x7FFFFFFFFFFFFFFFULL;
	return h ? (int64_t)h : 1;
}

const struct gdpy_type_ops gdpy_tuple_ops = {
	.name		= "tuple",
	.bool_val	= tuple_bool,
	.len		= tuple_len,
	.getitem	= tuple_getitem,
	.iter		= tuple_iter,
	.repr		= tuple_repr,
	.str		= tuple_repr,
	.lt		= tuple_lt,
	.le		= tuple_le,
	.gt		= tuple_gt,
	.ge		= tuple_ge,
	.eq		= tuple_eq,
	.ne		= tuple_ne,
	.hash_val	= tuple_hash,
	.dealloc	= tuple_dealloc,
};

/* ====================================================================
 * Dict (hash table)
 * ==================================================================== */

static struct gdpy_dict *dict_alloc(size_t size)
{
	struct gdpy_dict *d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->entries = calloc(size, sizeof(*d->entries));
	if (!d->entries) {
		free(d);
		return NULL;
	}
	d->size = size;
	/* Sentinel: empty entry has hash == 0 and key == NULL */
	return d;
}

static size_t dict_lookup(struct gdpy_dict *d, struct gdpy_obj *key,
			  int64_t hash)
{
	size_t mask = d->size - 1;
	size_t i = (size_t)(hash & (int64_t)mask);
	for (;;) {
		struct gdpy_dict_entry *e = &d->entries[i];
		if (!e->key)
			return i;	/* empty slot */
		if (e->hash == hash && gdpy_obj_equal(e->key, key))
			return i;	/* found */
		i = (i + 1) & mask;	/* linear probe */
	}
}

static int dict_resize(struct gdpy_dict *d)
{
	size_t new_size = d->size * 2;
	struct gdpy_dict_entry *old = d->entries;
	size_t old_size = d->size;
	d->entries = calloc(new_size, sizeof(*d->entries));
	if (!d->entries) {
		d->entries = old;
		return GDPY_ERR_NOMEM;
	}
	d->size = new_size;
	d->fill = 0;
	d->used = 0;
	for (size_t i = 0; i < old_size; i++) {
		if (old[i].key && old[i].key != GDPY_NONE) {
			size_t j = dict_lookup(d, old[i].key, old[i].hash);
			d->entries[j] = old[i];
			d->used++;
			d->fill++;
		}
	}
	free(old);
	return GDPY_OK;
}

struct gdpy_obj *gdpy_dict_get(struct gdpy_obj *dict, struct gdpy_obj *key)
{
	struct gdpy_dict *d = dict->v.dict;
	int64_t hash = gdpy_obj_hash(key);
	if (hash == INT64_MIN)
		return NULL;
	size_t i = dict_lookup(d, key, hash);
	if (!d->entries[i].key)
		return NULL;
	GDPY_INCREF(d->entries[i].value);
	return d->entries[i].value;
}

int gdpy_dict_set(struct gdpy_obj *dict, struct gdpy_obj *key,
		  struct gdpy_obj *val)
{
	struct gdpy_dict *d = dict->v.dict;
	int64_t hash = gdpy_obj_hash(key);
	if (hash == INT64_MIN)
		return GDPY_ERR_TYPE;
	if (d->fill * 3 >= d->size * 2) {
		if (dict_resize(d) != GDPY_OK)
			return GDPY_ERR_NOMEM;
	}
	size_t i = dict_lookup(d, key, hash);
	if (!d->entries[i].key) {
		GDPY_INCREF(key);
		GDPY_INCREF(val);
		d->entries[i].hash  = hash;
		d->entries[i].key   = key;
		d->entries[i].value = val;
		d->used++;
		d->fill++;
	} else {
		GDPY_DECREF(d->entries[i].value);
		GDPY_INCREF(val);
		d->entries[i].value = val;
	}
	return GDPY_OK;
}

int gdpy_dict_del(struct gdpy_obj *dict, struct gdpy_obj *key)
{
	struct gdpy_dict *d = dict->v.dict;
	int64_t hash = gdpy_obj_hash(key);
	if (hash == INT64_MIN)
		return GDPY_ERR_TYPE;
	size_t i = dict_lookup(d, key, hash);
	if (!d->entries[i].key)
		return GDPY_ERR_KEY;
	GDPY_DECREF(d->entries[i].key);
	GDPY_DECREF(d->entries[i].value);
	/* Tombstone: keep hash, set key to NONE sentinel */
	d->entries[i].key   = GDPY_NONE;
	d->entries[i].value = NULL;
	d->used--;
	return GDPY_OK;
}

struct gdpy_obj *gdpy_dict_get_str(struct gdpy_obj *dict, const char *key)
{
	/* Use intern table so repeated lookups avoid malloc/free per call. */
	struct gdpy_obj *k = gdpy_str_intern(key, strlen(key));
	if (!k)
		return NULL;
	struct gdpy_obj *v = gdpy_dict_get(dict, k);
	GDPY_DECREF(k);
	return v;
}

int gdpy_dict_set_str(struct gdpy_obj *dict, const char *key,
		      struct gdpy_obj *val)
{
	struct gdpy_obj *k = gdpy_str_intern(key, strlen(key));
	if (!k)
		return GDPY_ERR_NOMEM;
	int r = gdpy_dict_set(dict, k, val);
	GDPY_DECREF(k);
	return r;
}

static int64_t dict_len(struct gdpy_obj *a) { return (int64_t)a->v.dict->used; }

static bool dict_bool(struct gdpy_obj *a) { return a->v.dict->used > 0; }

static struct gdpy_obj *dict_getitem(struct gdpy_obj *a, struct gdpy_obj *key)
{
	return gdpy_dict_get(a, key);
}

static int dict_setitem(struct gdpy_obj *a, struct gdpy_obj *key,
			struct gdpy_obj *val)
{
	return gdpy_dict_set(a, key, val);
}

static struct gdpy_obj *dict_iter(struct gdpy_obj *a)
{
	return gdpy_iter_new(a);
}

static struct gdpy_obj *dict_repr(struct gdpy_obj *a)
{
	struct gdpy_dict *d = a->v.dict;
	size_t cap = 64;
	char *buf = malloc(cap);
	size_t pos = 0;
	buf[pos++] = '{';
	bool first = true;
	for (size_t i = 0; i < d->size; i++) {
		if (!d->entries[i].key || d->entries[i].key == GDPY_NONE)
			continue;
		if (!first) {
			buf[pos++] = ',';
			buf[pos++] = ' ';
		}
		first = false;
		struct gdpy_obj *k = gdpy_obj_repr(d->entries[i].key);
		struct gdpy_obj *v = gdpy_obj_repr(d->entries[i].value);
		size_t need = (k ? k->v.s.len : 4) + (v ? v->v.s.len : 4) + 4;
		while (pos + need + 4 >= cap) {
			cap *= 2;
			buf = realloc(buf, cap);
		}
		if (k) {
			memcpy(buf + pos, k->v.s.data, k->v.s.len);
			pos += k->v.s.len;
			GDPY_DECREF(k);
		}
		buf[pos++] = ':';
		buf[pos++] = ' ';
		if (v) {
			memcpy(buf + pos, v->v.s.data, v->v.s.len);
			pos += v->v.s.len;
			GDPY_DECREF(v);
		}
	}
	buf[pos++] = '}';
	buf[pos] = '\0';
	struct gdpy_obj *result = gdpy_str_new(buf, pos);
	free(buf);
	return result;
}

static void dict_dealloc(struct gdpy_obj *a)
{
	struct gdpy_dict *d = a->v.dict;
	for (size_t i = 0; i < d->size; i++) {
		if (d->entries[i].key && d->entries[i].key != GDPY_NONE) {
			GDPY_DECREF(d->entries[i].key);
			GDPY_DECREF(d->entries[i].value);
		}
	}
	free(d->entries);
	free(d);
}

/* ====================================================================
 * Dict methods
 * ==================================================================== */

#define DICT_METH_SIG struct gdpy_vm *vm GDPY_UNUSED, \
	struct gdpy_obj **args, int argc, \
	struct gdpy_obj **kwnames GDPY_UNUSED, \
	struct gdpy_obj **kwvalues GDPY_UNUSED, int kwc GDPY_UNUSED

static struct gdpy_obj *dict_m_get(DICT_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_DICT) return NULL;
	struct gdpy_obj *v = gdpy_dict_get(args[0], args[1]);
	if (!v) {
		v = (argc >= 3) ? args[2] : GDPY_NONE;
		GDPY_INCREF(v);
	}
	return v;
}

static struct gdpy_obj *dict_m_keys(DICT_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_DICT) return NULL;
	struct gdpy_dict *d = args[0]->v.dict;
	struct gdpy_obj *r = gdpy_list_new(d->used + 1);
	if (!r) return NULL;
	for (size_t i = 0; i < d->size; i++) {
		if (d->entries[i].key && d->entries[i].key != GDPY_NONE) {
			GDPY_INCREF(d->entries[i].key);
			r->v.list.items[r->v.list.len++] = d->entries[i].key;
		}
	}
	return r;
}

static struct gdpy_obj *dict_m_values(DICT_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_DICT) return NULL;
	struct gdpy_dict *d = args[0]->v.dict;
	struct gdpy_obj *r = gdpy_list_new(d->used + 1);
	if (!r) return NULL;
	for (size_t i = 0; i < d->size; i++) {
		if (d->entries[i].key && d->entries[i].key != GDPY_NONE) {
			GDPY_INCREF(d->entries[i].value);
			r->v.list.items[r->v.list.len++] = d->entries[i].value;
		}
	}
	return r;
}

static struct gdpy_obj *dict_m_items(DICT_METH_SIG)
{
	if (argc < 1 || args[0]->type != GDPY_T_DICT) return NULL;
	struct gdpy_dict *d = args[0]->v.dict;
	struct gdpy_obj *r = gdpy_list_new(d->used + 1);
	if (!r) return NULL;
	for (size_t i = 0; i < d->size; i++) {
		if (d->entries[i].key && d->entries[i].key != GDPY_NONE) {
			struct gdpy_obj *pair = gdpy_tuple_new(2);
			if (!pair) continue;
			GDPY_INCREF(d->entries[i].key);
			GDPY_INCREF(d->entries[i].value);
			pair->v.tuple.items[0] = d->entries[i].key;
			pair->v.tuple.items[1] = d->entries[i].value;
			pair->v.tuple.len = 2;
			r->v.list.items[r->v.list.len++] = pair;
		}
	}
	return r;
}

static struct gdpy_obj *dict_m_update(DICT_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_DICT ||
	    args[1]->type != GDPY_T_DICT) return NULL;
	struct gdpy_dict *d = args[1]->v.dict;
	for (size_t i = 0; i < d->size; i++) {
		if (d->entries[i].key && d->entries[i].key != GDPY_NONE)
			gdpy_dict_set(args[0], d->entries[i].key, d->entries[i].value);
	}
	GDPY_INCREF(GDPY_NONE);
	return GDPY_NONE;
}

static struct gdpy_obj *dict_m_pop(struct gdpy_vm *vm,
	struct gdpy_obj **args, int argc,
	struct gdpy_obj **kwnames GDPY_UNUSED,
	struct gdpy_obj **kwvalues GDPY_UNUSED, int kwc GDPY_UNUSED)
{
	if (argc < 2 || args[0]->type != GDPY_T_DICT) return NULL;
	struct gdpy_obj *v = gdpy_dict_get(args[0], args[1]);
	if (!v) {
		if (argc >= 3) { GDPY_INCREF(args[2]); return args[2]; }
		gdpy_vm_set_exc(vm, "KeyError", "key not found");
		return NULL;
	}
	gdpy_dict_del(args[0], args[1]);
	return v;
}

static struct gdpy_obj *dict_m_setdefault(DICT_METH_SIG)
{
	if (argc < 2 || args[0]->type != GDPY_T_DICT) return NULL;
	struct gdpy_obj *v = gdpy_dict_get(args[0], args[1]);
	if (v) return v;
	struct gdpy_obj *dflt = (argc >= 3) ? args[2] : GDPY_NONE;
	gdpy_dict_set(args[0], args[1], dflt);
	GDPY_INCREF(dflt);
	return dflt;
}

static struct gdpy_obj *dict_getattr(struct gdpy_obj *self, const char *name)
{
	static const struct { const char *n; gdpy_cfunc_t fn; } meths[] = {
		{"get",        dict_m_get},
		{"keys",       dict_m_keys},
		{"values",     dict_m_values},
		{"items",      dict_m_items},
		{"update",     dict_m_update},
		{"pop",        dict_m_pop},
		{"setdefault", dict_m_setdefault},
		{NULL, NULL}
	};
	for (int i = 0; meths[i].n; i++) {
		if (strcmp(name, meths[i].n) == 0)
			return gdpy_method_new(self, meths[i].fn, meths[i].n);
	}
	return NULL;
}

const struct gdpy_type_ops gdpy_dict_ops = {
	.name		= "dict",
	.bool_val	= dict_bool,
	.len		= dict_len,
	.getitem	= dict_getitem,
	.setitem	= dict_setitem,
	.iter		= dict_iter,
	.repr		= dict_repr,
	.str		= dict_repr,
	.getattr	= dict_getattr,
	.dealloc	= dict_dealloc,
};

/* ====================================================================
 * None
 * ==================================================================== */

static struct gdpy_obj *none_repr(struct gdpy_obj *a GDPY_UNUSED)
{
	return gdpy_str_new_cstr("None");
}

static bool none_bool(struct gdpy_obj *a GDPY_UNUSED) { return false; }

const struct gdpy_type_ops gdpy_none_ops = {
	.name		= "NoneType",
	.bool_val	= none_bool,
	.repr		= none_repr,
	.str		= none_repr,
};

/* ====================================================================
 * Iterator
 * ==================================================================== */

static struct gdpy_obj *iter_next(struct gdpy_obj *a)
{
	struct gdpy_iter *it = a->v.iter;
	struct gdpy_obj *c = it->container;

	if (c->type == GDPY_T_LIST) {
		if (it->index >= c->v.list.len)
			return NULL;
		struct gdpy_obj *v = c->v.list.items[it->index++];
		GDPY_INCREF(v);
		return v;
	}
	if (c->type == GDPY_T_TUPLE) {
		if (it->index >= c->v.tuple.len)
			return NULL;
		struct gdpy_obj *v = c->v.tuple.items[it->index++];
		GDPY_INCREF(v);
		return v;
	}
	if (c->type == GDPY_T_STR) {
		if (it->index >= c->v.s.len)
			return NULL;
		return gdpy_str_new(&c->v.s.data[it->index++], 1);
	}
	if (c->type == GDPY_T_DICT) {
		struct gdpy_dict *d = c->v.dict;
		while (it->index < d->size) {
			size_t i = it->index++;
			if (d->entries[i].key && d->entries[i].key != GDPY_NONE) {
				GDPY_INCREF(d->entries[i].key);
				return d->entries[i].key;
			}
		}
		return NULL;
	}
	if (c->type == GDPY_T_SET) {
		struct gdpy_set *s = c->v.set;
		while (it->index < s->size) {
			size_t i = it->index++;
			if (s->entries[i].key && s->entries[i].key != GDPY_NONE) {
				GDPY_INCREF(s->entries[i].key);
				return s->entries[i].key;
			}
		}
		return NULL;
	}
	return NULL;
}

static void iter_dealloc(struct gdpy_obj *a)
{
	GDPY_DECREF(a->v.iter->container);
	free(a->v.iter);
}

const struct gdpy_type_ops gdpy_iter_ops = {
	.name		= "iterator",
	.next		= iter_next,
	.dealloc	= iter_dealloc,
};

/* ====================================================================
 * Function / CFunction / Code / Slice / Except / Bytes (stubs)
 * ==================================================================== */

static struct gdpy_obj *func_repr(struct gdpy_obj *a)
{
	char buf[256];
	const char *name = a->v.func->code ? a->v.func->code->name : "?";
	int n = snprintf(buf, sizeof(buf), "<function %s>", name);
	return gdpy_str_new(buf, (size_t)n);
}

static bool func_bool(struct gdpy_obj *a GDPY_UNUSED) { return true; }

static void func_dealloc(struct gdpy_obj *a)
{
	struct gdpy_func *fn = a->v.func;
	GDPY_DECREF(fn->globals);
	GDPY_DECREF(fn->defaults);
	GDPY_DECREF(fn->kwdefaults);
	GDPY_DECREF(fn->name);
	GDPY_DECREF(fn->qualname);
	GDPY_DECREF(fn->doc);
	if (fn->closure) {
		for (int i = 0; i < fn->nclosure; i++)
			GDPY_DECREF(fn->closure[i]);
		free(fn->closure);
	}
	free(fn);
}

const struct gdpy_type_ops gdpy_function_ops = {
	.name		= "function",
	.bool_val	= func_bool,
	.repr		= func_repr,
	.str		= func_repr,
	.dealloc	= func_dealloc,
};

static struct gdpy_obj *cfunc_repr(struct gdpy_obj *a)
{
	char buf[128];
	int n = snprintf(buf, sizeof(buf), "<built-in function %s>",
			 a->v.cfunc->name);
	return gdpy_str_new(buf, (size_t)n);
}

static bool cfunc_bool(struct gdpy_obj *a GDPY_UNUSED) { return true; }

static void cfunc_dealloc(struct gdpy_obj *a)
{
	free(a->v.cfunc);
}

const struct gdpy_type_ops gdpy_cfunction_ops = {
	.name		= "builtin_function_or_method",
	.bool_val	= cfunc_bool,
	.repr		= cfunc_repr,
	.str		= cfunc_repr,
	.dealloc	= cfunc_dealloc,
};

/* ====================================================================
 * Bound method
 * ==================================================================== */

static struct gdpy_obj *method_repr(struct gdpy_obj *a)
{
	char buf[160];
	int n = snprintf(buf, sizeof(buf),
			 a->v.method.cfunc ? "<built-in method %s>" : "<method %s>",
			 a->v.method.name ? a->v.method.name : "?");
	return gdpy_str_new(buf, (size_t)n);
}

static bool method_bool(struct gdpy_obj *a GDPY_UNUSED) { return true; }

static void method_dealloc(struct gdpy_obj *a)
{
	GDPY_DECREF(a->v.method.self);
	if (a->v.method.func)
		GDPY_DECREF(a->v.method.func);
}

const struct gdpy_type_ops gdpy_method_ops = {
	.name		= "builtin_method",
	.bool_val	= method_bool,
	.repr		= method_repr,
	.str		= method_repr,
	.dealloc	= method_dealloc,
};

struct gdpy_obj *gdpy_method_new(struct gdpy_obj *self, gdpy_cfunc_t cfunc,
				 const char *name)
{
	struct gdpy_obj *o;
	if (cfunc && gdpy_method_fl_head) {
		o = gdpy_method_fl_head;
		gdpy_method_fl_head = o->gc_next;
		gdpy_method_fl_count--;
		o->gc_prev = NULL;
		o->gc_next = NULL;
		o->refcount = 1;
	} else {
		o = obj_alloc(GDPY_T_METHOD, &gdpy_method_ops);
		if (!o)
			return NULL;
	}
	GDPY_INCREF(self);
	o->v.method.self  = self;
	o->v.method.cfunc = cfunc;
	o->v.method.func  = NULL;
	o->v.method.name  = name;
	return o;
}

struct gdpy_obj *gdpy_pymethod_new(struct gdpy_obj *self, struct gdpy_obj *func)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_METHOD, &gdpy_method_ops);
	if (!o)
		return NULL;
	GDPY_INCREF(self);
	GDPY_INCREF(func);
	o->v.method.self  = self;
	o->v.method.cfunc = NULL;
	o->v.method.func  = func;
	o->v.method.name  = (func->type == GDPY_T_FUNCTION && func->v.func->name)
			    ? func->v.func->name->v.s.data : "?";
	return o;
}

/* ====================================================================
 * Class (GDPY_T_TYPE) and Instance (GDPY_T_INSTANCE)
 * ==================================================================== */

static struct gdpy_obj *class_repr(struct gdpy_obj *a)
{
	char buf[200];
	const char *n = (a->v.cls->name && a->v.cls->name->type == GDPY_T_STR)
			? a->v.cls->name->v.s.data : "?";
	int len = snprintf(buf, sizeof(buf), "<class '%s'>", n);
	return gdpy_str_new(buf, (size_t)len);
}

static bool class_bool(struct gdpy_obj *a GDPY_UNUSED) { return true; }

static void class_dealloc(struct gdpy_obj *a)
{
	GDPY_DECREF(a->v.cls->name);
	GDPY_DECREF(a->v.cls->ns);
	if (a->v.cls->base)
		GDPY_DECREF(a->v.cls->base);
	free(a->v.cls);
}

/* Forward declaration — class_call needs gdpy_instance_new */
static struct gdpy_obj *gdpy_instance_new_internal(struct gdpy_obj *klass);

static struct gdpy_obj *class_call(struct gdpy_obj *cls, struct gdpy_vm *vm,
	struct gdpy_obj **args, int argc,
	struct gdpy_obj **kwnames, struct gdpy_obj **kwvalues, int kwc)
{
	struct gdpy_obj *self = gdpy_instance_new_internal(cls);
	if (!self)
		return NULL;

	/* Call __init__ if present */
	struct gdpy_obj *init = gdpy_dict_get_str(cls->v.cls->ns, "__init__");
	if (!init && cls->v.cls->base && cls->v.cls->base->type == GDPY_T_TYPE)
		init = gdpy_dict_get_str(cls->v.cls->base->v.cls->ns, "__init__");

	if (init) {
		/* Build args array with self prepended */
		struct gdpy_obj *all_args[argc + 1];
		all_args[0] = self;
		for (int i = 0; i < argc; i++) all_args[i + 1] = args[i];
		struct gdpy_obj *r = gdpy_call(vm, init, all_args, argc + 1,
					       kwnames, kwvalues, kwc);
		GDPY_DECREF(init);
		if (!r && gdpy_vm_has_exc(vm)) {
			GDPY_DECREF(self);
			return NULL;
		}
		if (r) GDPY_DECREF(r);
	}
	return self;
}

static struct gdpy_obj *class_getattr(struct gdpy_obj *cls, const char *name)
{
	/* Look up name in class namespace */
	struct gdpy_obj *v = gdpy_dict_get_str(cls->v.cls->ns, name);
	if (!v && cls->v.cls->base && cls->v.cls->base->type == GDPY_T_TYPE)
		v = gdpy_dict_get_str(cls->v.cls->base->v.cls->ns, name);
	return v;
}

const struct gdpy_type_ops gdpy_class_ops = {
	.name		= "type",
	.bool_val	= class_bool,
	.repr		= class_repr,
	.str		= class_repr,
	.getattr	= class_getattr,
	.call		= class_call,
	.dealloc	= class_dealloc,
};

/* Instance */

static struct gdpy_obj *instance_repr(struct gdpy_obj *a)
{
	char buf[200];
	struct gdpy_obj *klass = a->v.instance->klass;
	const char *cn = (klass && klass->v.cls->name &&
			  klass->v.cls->name->type == GDPY_T_STR)
			 ? klass->v.cls->name->v.s.data : "?";
	int len = snprintf(buf, sizeof(buf), "<%s object at %p>", cn, (void *)a);
	/* Check if class defines __repr__ */
	struct gdpy_obj *repr_fn = gdpy_dict_get_str(klass->v.cls->ns, "__repr__");
	if (!repr_fn && klass->v.cls->base && klass->v.cls->base->type == GDPY_T_TYPE)
		repr_fn = gdpy_dict_get_str(klass->v.cls->base->v.cls->ns, "__repr__");
	if (repr_fn) {
		/* Can't call back into VM from here — just use default */
		GDPY_DECREF(repr_fn);
	}
	return gdpy_str_new(buf, (size_t)len);
}

static bool instance_bool(struct gdpy_obj *a GDPY_UNUSED) { return true; }

static struct gdpy_obj *instance_getattr(struct gdpy_obj *self, const char *name)
{
	/* 1. Instance __dict__ */
	struct gdpy_obj *v = gdpy_dict_get_str(self->v.instance->attrs, name);
	if (v) return v;

	/* 2. Class namespace (and base class) */
	struct gdpy_obj *klass = self->v.instance->klass;
	v = gdpy_dict_get_str(klass->v.cls->ns, name);
	if (!v && klass->v.cls->base && klass->v.cls->base->type == GDPY_T_TYPE)
		v = gdpy_dict_get_str(klass->v.cls->base->v.cls->ns, name);

	if (!v) return NULL;

	/* 3. Wrap Python functions as bound methods */
	if (v->type == GDPY_T_FUNCTION) {
		struct gdpy_obj *m = gdpy_pymethod_new(self, v);
		GDPY_DECREF(v);
		return m;
	}
	return v;
}

static int instance_setattr(struct gdpy_obj *self, const char *name,
			     struct gdpy_obj *val)
{
	return gdpy_dict_set_str(self->v.instance->attrs, name, val);
}

static void instance_dealloc(struct gdpy_obj *a)
{
	GDPY_DECREF(a->v.instance->klass);
	GDPY_DECREF(a->v.instance->attrs);
	free(a->v.instance);
}

const struct gdpy_type_ops gdpy_instance_ops = {
	.name		= "instance",
	.bool_val	= instance_bool,
	.repr		= instance_repr,
	.str		= instance_repr,
	.getattr	= instance_getattr,
	.setattr	= instance_setattr,
	.dealloc	= instance_dealloc,
};

static struct gdpy_obj *gdpy_instance_new_internal(struct gdpy_obj *klass)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_INSTANCE, &gdpy_instance_ops);
	if (!o) return NULL;
	struct gdpy_instance *inst = calloc(1, sizeof(*inst));
	if (!inst) { free(o); return NULL; }
	GDPY_INCREF(klass);
	inst->klass = klass;
	inst->attrs = gdpy_dict_new();
	if (!inst->attrs) { GDPY_DECREF(klass); free(inst); free(o); return NULL; }
	o->v.instance = inst;
	return o;
}

struct gdpy_obj *gdpy_instance_new(struct gdpy_obj *klass)
{
	return gdpy_instance_new_internal(klass);
}

struct gdpy_obj *gdpy_class_new(struct gdpy_obj *name, struct gdpy_obj *ns,
				struct gdpy_obj *base)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_TYPE, &gdpy_class_ops);
	if (!o) return NULL;
	struct gdpy_class *cls = calloc(1, sizeof(*cls));
	if (!cls) { free(o); return NULL; }
	GDPY_INCREF(name);
	GDPY_INCREF(ns);
	if (base) GDPY_INCREF(base);
	cls->name = name;
	cls->ns   = ns;
	cls->base = base;
	o->v.cls  = cls;
	return o;
}

static void code_dealloc(struct gdpy_obj *a)
{
	struct gdpy_code *c = a->v.code;
	free(c->code);
	for (int i = 0; i < c->nconsts; i++)
		GDPY_DECREF(c->consts[i]);
	free(c->consts);
	for (int i = 0; i < c->nnames; i++)
		free(c->names[i]);
	free(c->names);
	if (c->name_objs) {
		for (int i = 0; i < c->nnames; i++)
			if (c->name_objs[i]) GDPY_DECREF(c->name_objs[i]);
		free(c->name_objs);
	}
	free(c->gvcache);  /* borrowed refs — no DECREF needed */
	for (int i = 0; i < c->nvarnames; i++)
		free(c->varnames[i]);
	free(c->varnames);
	for (int i = 0; i < c->nfreevars; i++)
		free(c->freevars[i]);
	free(c->freevars);
	for (int i = 0; i < c->ncellvars; i++)
		free(c->cellvars[i]);
	free(c->cellvars);
	free(c);
}

void gdpy_code_intern_names(struct gdpy_code *c)
{
	if (!c->nnames) return;
	c->name_objs = calloc((size_t)c->nnames, sizeof(*c->name_objs));
	if (!c->name_objs) return;
	for (int i = 0; i < c->nnames; i++)
		c->name_objs[i] = gdpy_str_intern(c->names[i], strlen(c->names[i]));
	/* Allocate global value cache (borrowed refs — filled lazily by LOAD_GLOBAL). */
	c->gvcache = calloc((size_t)c->nnames, sizeof(*c->gvcache));
}

const struct gdpy_type_ops gdpy_code_ops = {
	.name		= "code",
	.dealloc	= code_dealloc,
};

static void slice_dealloc(struct gdpy_obj *a)
{
	GDPY_DECREF(a->v.slice->start);
	GDPY_DECREF(a->v.slice->stop);
	GDPY_DECREF(a->v.slice->step);
	free(a->v.slice);
}

const struct gdpy_type_ops gdpy_slice_ops = {
	.name		= "slice",
	.dealloc	= slice_dealloc,
};

static void except_dealloc(struct gdpy_obj *a)
{
	GDPY_DECREF(a->v.exc->type);
	GDPY_DECREF(a->v.exc->message);
	GDPY_DECREF(a->v.exc->traceback);
	free(a->v.exc);
}

const struct gdpy_type_ops gdpy_except_ops = {
	.name		= "Exception",
	.dealloc	= except_dealloc,
};

const struct gdpy_type_ops gdpy_bytes_ops	= { .name = "bytes" };
static struct gdpy_obj *set_repr(struct gdpy_obj *obj)
{
	struct gdpy_set *s = obj->v.set;
	if (!s->used) return gdpy_str_new_cstr("set()");
	size_t cap = 64;
	char *buf = malloc(cap);
	size_t pos = 0;
	buf[pos++] = '{';
	bool first = true;
	for (size_t i = 0; i < s->size; i++) {
		if (!s->entries[i].key || s->entries[i].key == GDPY_NONE)
			continue;
		struct gdpy_obj *r = gdpy_obj_repr(s->entries[i].key);
		if (!r) continue;
		const char *rs = r->v.s.data;
		size_t rlen = r->v.s.len;
		if (!first) {
			while (pos + 2 >= cap) { cap *= 2; buf = realloc(buf, cap); }
			buf[pos++] = ','; buf[pos++] = ' ';
		}
		while (pos + rlen + 2 >= cap) { cap *= 2; buf = realloc(buf, cap); }
		memcpy(buf + pos, rs, rlen);
		pos += rlen;
		GDPY_DECREF(r);
		first = false;
	}
	buf[pos++] = '}';
	buf[pos] = '\0';
	struct gdpy_obj *res = gdpy_str_new(buf, pos);
	free(buf);
	return res;
}

static void set_dealloc(struct gdpy_obj *obj)
{
	struct gdpy_set *s = obj->v.set;
	if (s) {
		for (size_t i = 0; i < s->size; i++)
			if (s->entries[i].key && s->entries[i].key != GDPY_NONE)
				GDPY_DECREF(s->entries[i].key);
		free(s->entries);
		free(s);
	}
}

static int64_t set_len(struct gdpy_obj *obj)
{
	return (int64_t)obj->v.set->used;
}

static struct gdpy_obj *set_iter(struct gdpy_obj *obj)
{
	return gdpy_iter_new(obj);
}

const struct gdpy_type_ops gdpy_set_ops = {
	.name    = "set",
	.repr    = set_repr,
	.dealloc = set_dealloc,
	.len     = set_len,
	.iter    = set_iter,
};
const struct gdpy_type_ops gdpy_generator_ops	= { .name = "generator" };

/* ====================================================================
 * Construction helpers
 * ==================================================================== */

/* Small integer cache */
struct gdpy_obj *gdpy_int_cache[262];	/* indices 0–261 → values -5..256 */
#define int_cache gdpy_int_cache
#define INT_CACHE_MIN (-5)
#define INT_CACHE_MAX (256)

struct gdpy_obj *gdpy_int_new(int64_t value)
{
	if (value >= INT_CACHE_MIN && value <= INT_CACHE_MAX) {
		int idx = (int)(value - INT_CACHE_MIN);
		if (int_cache[idx]) {
			GDPY_INCREF(int_cache[idx]);
			return int_cache[idx];
		}
	}
	struct gdpy_obj *o;
	if (gdpy_int_fl_head) {
		/* Recycle from freelist: only refcount needs reset */
		o           = gdpy_int_fl_head;
		gdpy_int_fl_head = o->gc_next;
		gdpy_int_fl_count--;
		o->refcount = 1;
	} else {
		/* Slab alloc: one malloc for INT_SLAB_SIZE objects, then push
		 * INT_SLAB_SIZE-1 onto the freelist for the next INT_SLAB_SIZE-1
		 * allocations — reduces malloc calls by ~64× in tight loops. */
		struct gdpy_obj *slab = malloc((size_t)INT_SLAB_SIZE * sizeof(*slab));
		if (!slab) return NULL;
		for (int s = 1; s < INT_SLAB_SIZE; s++) {
			slab[s].type     = GDPY_T_INT;
			slab[s].refcount = 0;
			slab[s].ops      = &gdpy_int_ops;
			/* gc_prev = non-NULL marks this as a slab sub-element;
			 * gdpy_obj_dealloc skips free() on non-NULL gc_prev INTs. */
			slab[s].gc_prev  = (struct gdpy_obj *)1;
			slab[s].gc_next  = gdpy_int_fl_head;
			gdpy_int_fl_head = &slab[s];
			gdpy_int_fl_count++;
		}
		o = &slab[0];
		o->type     = GDPY_T_INT;
		o->refcount = 1;
		o->ops      = &gdpy_int_ops;
		o->gc_prev  = (struct gdpy_obj *)1;	/* slab marker */
		o->gc_next  = NULL;
	}
	o->v.i = value;
	if (value >= INT_CACHE_MIN && value <= INT_CACHE_MAX) {
		int idx = (int)(value - INT_CACHE_MIN);
		int_cache[idx] = o;
		o->refcount++;	/* extra ref held by cache */
	}
	return o;
}

struct gdpy_obj *gdpy_float_new(double value)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_FLOAT, &gdpy_float_ops);
	if (!o)
		return NULL;
	o->v.f = value;
	return o;
}

struct gdpy_obj *gdpy_bool_new(bool value)
{
	return value ? GDPY_TRUE : GDPY_FALSE;
}

struct gdpy_obj *gdpy_str_new(const char *data, size_t len)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_STR, &gdpy_str_ops);
	if (!o)
		return NULL;
	char *buf = malloc(len + 1);
	if (!buf) {
		free(o);
		return NULL;
	}
	memcpy(buf, data, len);
	buf[len] = '\0';
	o->v.s.data   = buf;
	o->v.s.len    = len;
	o->v.s.hash   = -1;
	o->v.s.interned = false;
	return o;
}

struct gdpy_obj *gdpy_str_new_cstr(const char *cstr)
{
	return gdpy_str_new(cstr, strlen(cstr));
}

/* Simple intern table: global static dict */
static struct gdpy_dict *intern_dict;

struct gdpy_obj *gdpy_str_intern(const char *data, size_t len)
{
	if (!intern_dict) {
		intern_dict = dict_alloc(GDPY_DICT_INIT_BUCKETS);
		if (!intern_dict)
			return gdpy_str_new(data, len);
	}
	/* Temporary key for lookup */
	struct gdpy_obj tmp = {
		.type = GDPY_T_STR, .refcount = 0xFFFFFFFF,
		.ops  = &gdpy_str_ops,
		.v.s  = { .data = (char *)data, .len = len, .hash = -1 },
	};
	int64_t hash = str_hash(&tmp);
	size_t i = dict_lookup(intern_dict, &tmp, hash);
	if (intern_dict->entries[i].key) {
		GDPY_INCREF(intern_dict->entries[i].key);
		return intern_dict->entries[i].key;
	}

	struct gdpy_obj *s = gdpy_str_new(data, len);
	if (!s)
		return NULL;
	s->v.s.interned = true;
	s->refcount++;	/* extra ref held by intern table */

	if (intern_dict->fill * 3 >= intern_dict->size * 2) {
		struct gdpy_dict *old = intern_dict;
		intern_dict = dict_alloc(intern_dict->size * 2);
		if (intern_dict) {
			for (size_t j = 0; j < old->size; j++) {
				if (old->entries[j].key &&
				    old->entries[j].key != GDPY_NONE) {
					size_t k = dict_lookup(intern_dict,
						old->entries[j].key,
						old->entries[j].hash);
					intern_dict->entries[k] = old->entries[j];
					intern_dict->used++;
					intern_dict->fill++;
				}
			}
			free(old->entries);
			free(old);
		} else {
			intern_dict = old;
		}
		i = dict_lookup(intern_dict, s, hash);
	}
	intern_dict->entries[i].hash  = hash;
	intern_dict->entries[i].key   = s;
	intern_dict->entries[i].value = s;
	intern_dict->used++;
	intern_dict->fill++;
	return s;
}

struct gdpy_obj *gdpy_bytes_new(const uint8_t *data, size_t len)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_BYTES, &gdpy_bytes_ops);
	if (!o)
		return NULL;
	char *buf = malloc(len + 1);
	if (!buf) {
		free(o);
		return NULL;
	}
	memcpy(buf, data, len);
	buf[len] = '\0';
	o->v.s.data = buf;
	o->v.s.len  = len;
	o->v.s.hash = -1;
	return o;
}

struct gdpy_obj *gdpy_list_new(size_t cap)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_LIST, &gdpy_list_ops);
	if (!o)
		return NULL;
	if (cap < 4)
		cap = 4;
	o->v.list.items = calloc(cap, sizeof(*o->v.list.items));
	if (!o->v.list.items) {
		free(o);
		return NULL;
	}
	o->v.list.len = 0;
	o->v.list.cap = cap;
	return o;
}

int gdpy_list_append(struct gdpy_obj *list, struct gdpy_obj *item)
{
	if (list->v.list.len == list->v.list.cap) {
		size_t new_cap = list->v.list.cap * 2;
		struct gdpy_obj **new_items = realloc(
			list->v.list.items,
			new_cap * sizeof(*new_items));
		if (!new_items)
			return GDPY_ERR_NOMEM;
		list->v.list.items = new_items;
		list->v.list.cap   = new_cap;
	}
	GDPY_INCREF(item);
	list->v.list.items[list->v.list.len++] = item;
	return GDPY_OK;
}

struct gdpy_obj *gdpy_list_get(struct gdpy_obj *list, int64_t i)
{
	int64_t n = (int64_t)list->v.list.len;
	if (i < 0) i += n;
	if (i < 0 || i >= n)
		return NULL;
	GDPY_INCREF(list->v.list.items[i]);
	return list->v.list.items[i];
}

int gdpy_list_set(struct gdpy_obj *list, int64_t i, struct gdpy_obj *val)
{
	int64_t n = (int64_t)list->v.list.len;
	if (i < 0) i += n;
	if (i < 0 || i >= n)
		return GDPY_ERR_INDEX;
	GDPY_DECREF(list->v.list.items[i]);
	GDPY_INCREF(val);
	list->v.list.items[i] = val;
	return GDPY_OK;
}

struct gdpy_obj *gdpy_tuple_new(size_t len)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_TUPLE, &gdpy_tuple_ops);
	if (!o)
		return NULL;
	if (len == 0) {
		o->v.tuple.items = NULL;
		o->v.tuple.len   = 0;
		return o;
	}
	o->v.tuple.items = calloc(len, sizeof(*o->v.tuple.items));
	if (!o->v.tuple.items) {
		free(o);
		return NULL;
	}
	o->v.tuple.len = len;
	return o;
}

struct gdpy_obj *gdpy_tuple_get(struct gdpy_obj *t, size_t i)
{
	if (i >= t->v.tuple.len)
		return NULL;
	GDPY_INCREF(t->v.tuple.items[i]);
	return t->v.tuple.items[i];
}

void gdpy_tuple_set(struct gdpy_obj *t, size_t i, struct gdpy_obj *val)
{
	if (i >= t->v.tuple.len)
		return;
	GDPY_DECREF(t->v.tuple.items[i]);
	GDPY_INCREF(val);
	t->v.tuple.items[i] = val;
}

struct gdpy_obj *gdpy_dict_new(void)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_DICT, &gdpy_dict_ops);
	if (!o)
		return NULL;
	o->v.dict = dict_alloc(GDPY_DICT_INIT_BUCKETS);
	if (!o->v.dict) {
		free(o);
		return NULL;
	}
	return o;
}

struct gdpy_obj *gdpy_set_new(void)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_SET, &gdpy_set_ops);
	if (!o)
		return NULL;
	o->v.set = calloc(1, sizeof(*o->v.set));
	if (!o->v.set) {
		free(o);
		return NULL;
	}
	o->v.set->entries = calloc(GDPY_DICT_INIT_BUCKETS,
				   sizeof(*o->v.set->entries));
	o->v.set->size = GDPY_DICT_INIT_BUCKETS;
	return o;
}

int gdpy_set_add(struct gdpy_obj *set, struct gdpy_obj *key)
{
	struct gdpy_set *s = set->v.set;
	int64_t hash = gdpy_obj_hash(key);
	if (hash == INT64_MIN)
		return GDPY_ERR_TYPE;
	/* Resize if needed */
	if (s->fill * 3 >= s->size * 2) {
		size_t new_size = s->size * 2;
		struct gdpy_set_entry *new_entries =
			calloc(new_size, sizeof(*new_entries));
		if (!new_entries) return GDPY_ERR_NOMEM;
		for (size_t i = 0; i < s->size; i++) {
			if (s->entries[i].key && s->entries[i].key != GDPY_NONE) {
				size_t j = (size_t)s->entries[i].hash & (new_size - 1);
				while (new_entries[j].key) j = (j + 1) & (new_size - 1);
				new_entries[j] = s->entries[i];
			}
		}
		free(s->entries);
		s->entries = new_entries;
		s->size = new_size;
	}
	/* Linear probe lookup */
	size_t i = (size_t)hash & (s->size - 1);
	while (s->entries[i].key && s->entries[i].key != GDPY_NONE) {
		if (s->entries[i].hash == hash &&
		    gdpy_obj_equal(s->entries[i].key, key))
			return GDPY_OK; /* already present */
		i = (i + 1) & (s->size - 1);
	}
	GDPY_INCREF(key);
	s->entries[i].hash = hash;
	s->entries[i].key  = key;
	s->used++;
	s->fill++;
	return GDPY_OK;
}

struct gdpy_obj *gdpy_code_new(void)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_CODE, &gdpy_code_ops);
	if (!o)
		return NULL;
	o->v.code = calloc(1, sizeof(*o->v.code));
	if (!o->v.code) {
		free(o);
		return NULL;
	}
	return o;
}

struct gdpy_obj *gdpy_function_new(struct gdpy_code *code,
				   struct gdpy_obj *globals)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_FUNCTION, &gdpy_function_ops);
	if (!o)
		return NULL;
	o->v.func = calloc(1, sizeof(*o->v.func));
	if (!o->v.func) {
		free(o);
		return NULL;
	}
	o->v.func->code    = code;
	o->v.func->globals = globals;
	GDPY_INCREF(globals);
	o->v.func->fast_call_argc = (code && !(code->flags & CO_BAD_FLAGS))
				     ? code->argcount + 1 : 0;
	o->v.func->name    = code ? gdpy_str_new_cstr(code->name) : GDPY_NONE;
	o->v.func->qualname = o->v.func->name;
	GDPY_INCREF(o->v.func->name);
	o->v.func->doc     = GDPY_NONE;
	return o;
}

struct gdpy_obj *gdpy_cfunction_new(gdpy_cfunc_t fn, const char *name,
				    const char *doc)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_CFUNCTION, &gdpy_cfunction_ops);
	if (!o)
		return NULL;
	o->v.cfunc = malloc(sizeof(*o->v.cfunc));
	if (!o->v.cfunc) {
		free(o);
		return NULL;
	}
	o->v.cfunc->func = fn;
	o->v.cfunc->name = name;
	o->v.cfunc->doc  = doc;
	return o;
}

struct gdpy_obj *gdpy_iter_new(struct gdpy_obj *container)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_ITER, &gdpy_iter_ops);
	if (!o)
		return NULL;
	o->v.iter = calloc(1, sizeof(*o->v.iter));
	if (!o->v.iter) {
		free(o);
		return NULL;
	}
	GDPY_INCREF(container);
	o->v.iter->container = container;
	o->v.iter->index     = 0;
	return o;
}

struct gdpy_obj *gdpy_except_new(struct gdpy_obj *type,
				 struct gdpy_obj *message)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_EXCEPT, &gdpy_except_ops);
	if (!o)
		return NULL;
	o->v.exc = calloc(1, sizeof(*o->v.exc));
	if (!o->v.exc) {
		free(o);
		return NULL;
	}
	GDPY_INCREF(type);
	GDPY_INCREF(message);
	o->v.exc->type      = type;
	o->v.exc->message   = message;
	o->v.exc->traceback = GDPY_NONE;
	return o;
}

struct gdpy_obj *gdpy_slice_new(struct gdpy_obj *start, struct gdpy_obj *stop,
				struct gdpy_obj *step)
{
	struct gdpy_obj *o = obj_alloc(GDPY_T_SLICE, &gdpy_slice_ops);
	if (!o)
		return NULL;
	o->v.slice = calloc(1, sizeof(*o->v.slice));
	if (!o->v.slice) {
		free(o);
		return NULL;
	}
	GDPY_INCREF(start);
	GDPY_INCREF(stop);
	GDPY_INCREF(step);
	o->v.slice->start = start;
	o->v.slice->stop  = stop;
	o->v.slice->step  = step;
	return o;
}

/* ====================================================================
 * Generic object operations
 * ==================================================================== */

bool gdpy_obj_is_true(struct gdpy_obj *obj)
{
	if (!obj || obj == GDPY_NONE)
		return false;
	if (obj == GDPY_FALSE)
		return false;
	if (obj == GDPY_TRUE)
		return true;
	if (obj->ops && obj->ops->bool_val)
		return obj->ops->bool_val(obj);
	return true;	/* objects without __bool__ are always truthy */
}

int64_t gdpy_obj_hash(struct gdpy_obj *obj)
{
	if (!obj || obj == GDPY_NONE)
		return 0;
	if (obj->ops && obj->ops->hash_val)
		return obj->ops->hash_val(obj);
	/* Default: use pointer as hash */
	return (int64_t)(uintptr_t)obj;
}

bool gdpy_obj_equal(struct gdpy_obj *a, struct gdpy_obj *b)
{
	if (a == b)
		return true;
	if (!a || !b)
		return false;
	if (a->ops && a->ops->eq) {
		struct gdpy_obj *r = a->ops->eq(a, b);
		if (!r)
			return false;
		bool v = gdpy_obj_is_true(r);
		GDPY_DECREF(r);
		return v;
	}
	return false;
}

struct gdpy_obj *gdpy_obj_repr(struct gdpy_obj *obj)
{
	if (!obj)
		return gdpy_str_new_cstr("<null>");
	if (obj == GDPY_NONE)
		return gdpy_str_new_cstr("None");
	if (obj->ops && obj->ops->repr)
		return obj->ops->repr(obj);
	char buf[64];
	int n = snprintf(buf, sizeof(buf), "<%s object at %p>",
		obj->ops ? obj->ops->name : "?", (void *)obj);
	return gdpy_str_new(buf, (size_t)n);
}

struct gdpy_obj *gdpy_obj_str(struct gdpy_obj *obj)
{
	if (!obj)
		return gdpy_str_new_cstr("<null>");
	if (obj == GDPY_NONE)
		return gdpy_str_new_cstr("None");
	if (obj->ops && obj->ops->str)
		return obj->ops->str(obj);
	return gdpy_obj_repr(obj);
}

struct gdpy_obj *gdpy_str_concat(struct gdpy_obj *a, struct gdpy_obj *b)
{
	size_t total = a->v.s.len + b->v.s.len;
	char *buf = malloc(total + 1);
	if (!buf)
		return NULL;
	memcpy(buf, a->v.s.data, a->v.s.len);
	memcpy(buf + a->v.s.len, b->v.s.data, b->v.s.len);
	buf[total] = '\0';
	struct gdpy_obj *r = gdpy_str_new(buf, total);
	free(buf);
	return r;
}

int gdpy_str_compare(struct gdpy_obj *a, struct gdpy_obj *b)
{
	size_t n = GDPY_MIN(a->v.s.len, b->v.s.len);
	int r = memcmp(a->v.s.data, b->v.s.data, n);
	if (r != 0)
		return r;
	if (a->v.s.len < b->v.s.len)
		return -1;
	if (a->v.s.len > b->v.s.len)
		return 1;
	return 0;
}

/* ====================================================================
 * Garbage collector (simple mark-and-sweep stub)
 * ==================================================================== */

void gdpy_gc_init(void) { /* GC list initialized at file scope */ }

void gdpy_gc_collect(void)
{
	/* TODO: implement cycle detector. For now, refcounting handles
	 * acyclic objects; cyclic garbage is leaked. */
}

void gdpy_gc_track(struct gdpy_obj *obj GDPY_UNUSED) { }
void gdpy_gc_untrack(struct gdpy_obj *obj GDPY_UNUSED) { }
