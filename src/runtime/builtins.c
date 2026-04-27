/*
 * builtins.c — Python built-in functions for GDPy.
 *
 * Implements the standard Python built-in namespace:
 * print, len, range, type, int, float, str, list, tuple, dict,
 * set, bool, repr, input, abs, min, max, sum, zip, map, filter,
 * enumerate, sorted, reversed, any, all, hasattr, getattr, setattr,
 * isinstance, issubclass, iter, next, open (stub), __build_class__.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "gdpy/common.h"
#include "gdpy/object.h"
#include "gdpy/vm.h"
#include "gdpy/gradient.h"

/* ---------- print() -------------------------------------------------- */

/* VM-aware string conversion: calls __str__ on instances, falls back to ops */
static struct gdpy_obj *obj_str_vm(struct gdpy_vm *vm, struct gdpy_obj *obj)
{
	if (obj && obj->type == GDPY_T_INSTANCE && obj->ops && obj->ops->getattr) {
		struct gdpy_obj *meth = obj->ops->getattr(obj, "__str__");
		if (meth) {
			struct gdpy_obj *r = gdpy_call_simple(vm, meth, NULL, 0);
			GDPY_DECREF(meth);
			if (r) return r;
		}
	}
	return gdpy_obj_str(obj);
}

static struct gdpy_obj *obj_repr_vm(struct gdpy_vm *vm, struct gdpy_obj *obj)
{
	if (obj && obj->type == GDPY_T_INSTANCE && obj->ops && obj->ops->getattr) {
		struct gdpy_obj *meth = obj->ops->getattr(obj, "__repr__");
		if (meth) {
			struct gdpy_obj *r = gdpy_call_simple(vm, meth, NULL, 0);
			GDPY_DECREF(meth);
			if (r) return r;
		}
	}
	return gdpy_obj_repr(obj);
}

static struct gdpy_obj *builtin_print(struct gdpy_vm *vm,
				      struct gdpy_obj **args, int argc,
				      struct gdpy_obj **kwnames,
				      struct gdpy_obj **kwvalues, int kwc)
{
	/* Defaults */
	const char *sep = " ";
	const char *end = "\n";

	/* Parse keyword args: sep, end, file, flush */
	for (int i = 0; i < kwc; i++) {
		if (!kwnames[i] || kwnames[i]->type != GDPY_T_STR)
			continue;
		const char *kname = kwnames[i]->v.s.data;
		if (strcmp(kname, "sep") == 0 && kwvalues[i]->type == GDPY_T_STR)
			sep = kwvalues[i]->v.s.data;
		else if (strcmp(kname, "end") == 0 && kwvalues[i]->type == GDPY_T_STR)
			end = kwvalues[i]->v.s.data;
	}

	for (int i = 0; i < argc; i++) {
		if (i > 0)
			fputs(sep, stdout);
		struct gdpy_obj *s = obj_str_vm(vm, args[i]);
		if (s) {
			fputs(s->v.s.data, stdout);
			GDPY_DECREF(s);
		}
	}
	fputs(end, stdout);
	fflush(stdout);

	GDPY_INCREF(GDPY_NONE);
	return GDPY_NONE;
}

/* ---------- len() ---------------------------------------------------- */

static struct gdpy_obj *builtin_len(struct gdpy_vm *vm,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc != 1) {
		gdpy_vm_set_exc(vm, "TypeError",
				"len() takes exactly one argument (%d given)",
				argc);
		return NULL;
	}
	struct gdpy_obj *obj = args[0];
	int64_t n = -1;
	if (obj->ops && obj->ops->len)
		n = obj->ops->len(obj);
	if (n < 0) {
		gdpy_vm_set_exc(vm, "TypeError",
			"object of type '%s' has no len()",
			obj->ops ? obj->ops->name : "?");
		return NULL;
	}
	return gdpy_int_new(n);
}

/* ---------- range() -------------------------------------------------- */

/* Range iterator object: we store start/stop/step in an ITER container */
struct range_iter_data {
	int64_t cur;
	int64_t stop;
	int64_t step;
};

static struct gdpy_obj *range_next_fn(struct gdpy_obj *it)
{
	struct range_iter_data *rd = (struct range_iter_data *)it->v.iter;
	int64_t cur  = rd->cur;
	int64_t stop = rd->stop;
	int64_t step = rd->step;

	if (step > 0 && cur >= stop)
		return NULL;
	if (step < 0 && cur <= stop)
		return NULL;

	rd->cur += step;
	return gdpy_int_new(cur);
}

static const struct gdpy_type_ops range_iter_ops = {
	.name = "range_iterator",
	.next = range_next_fn,
	.dealloc = NULL,
};

static struct gdpy_obj *builtin_range(struct gdpy_vm *vm,
				      struct gdpy_obj **args, int argc,
				      struct gdpy_obj **kwnames GDPY_UNUSED,
				      struct gdpy_obj **kwvalues GDPY_UNUSED,
				      int kwc GDPY_UNUSED)
{
	int64_t start = 0, stop = 0, step = 1;

	if (argc == 1) {
		if (!gdpy_is_int(args[0])) {
			gdpy_vm_set_exc(vm, "TypeError",
					"range() argument must be integer");
			return NULL;
		}
		stop = args[0]->v.i;
	} else if (argc == 2) {
		start = args[0]->v.i;
		stop  = args[1]->v.i;
	} else if (argc == 3) {
		start = args[0]->v.i;
		stop  = args[1]->v.i;
		step  = args[2]->v.i;
		if (step == 0) {
			gdpy_vm_set_exc(vm, "ValueError",
					"range() arg 3 must not be zero");
			return NULL;
		}
	} else {
		gdpy_vm_set_exc(vm, "TypeError",
				"range() takes 1-3 arguments (%d given)",
				argc);
		return NULL;
	}

	/* Build a custom iterator using the iter slot */
	struct gdpy_obj *it = calloc(1, sizeof(*it));
	if (!it)
		return NULL;
	it->type     = GDPY_T_ITER;
	it->refcount = 1;
	it->ops      = &range_iter_ops;

	struct range_iter_data *rd = malloc(sizeof(*rd));
	if (!rd) { free(it); return NULL; }
	rd->cur  = start;
	rd->stop = stop;
	rd->step = step;
	it->v.iter = (struct gdpy_iter *)rd;
	return it;
}

/* ---------- type() --------------------------------------------------- */

static struct gdpy_obj *builtin_type(struct gdpy_vm *vm GDPY_UNUSED,
				     struct gdpy_obj **args, int argc,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	if (argc != 1) {
		gdpy_vm_set_exc(vm, "TypeError", "type() takes 1 argument");
		return NULL;
	}
	struct gdpy_obj *obj = args[0];
	/* For instances, return the class object */
	if (obj->type == GDPY_T_INSTANCE) {
		GDPY_INCREF(obj->v.instance->klass);
		return obj->v.instance->klass;
	}
	/* For everything else return a string of the type name */
	const char *name = obj->ops ? obj->ops->name : "?";
	return gdpy_str_new_cstr(name);
}

/* ---------- int() ---------------------------------------------------- */

static struct gdpy_obj *builtin_int(struct gdpy_vm *vm,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc == 0) return gdpy_int_new(0);
	if (argc > 2) {
		gdpy_vm_set_exc(vm, "TypeError",
				"int() takes at most 2 arguments");
		return NULL;
	}
	struct gdpy_obj *o = args[0];
	if (o->type == GDPY_T_INT || o->type == GDPY_T_BOOL)
		return gdpy_int_new(o->v.i);
	if (o->type == GDPY_T_FLOAT)
		return gdpy_int_new((int64_t)o->v.f);
	if (o->type == GDPY_T_STR) {
		int base = (argc >= 2 && args[1]->type == GDPY_T_INT)
			? (int)args[1]->v.i : 10;
		char *end;
		long long v = strtoll(o->v.s.data, &end, base);
		if (end == o->v.s.data) {
			gdpy_vm_set_exc(vm, "ValueError",
				"invalid literal for int() with base %d: '%s'",
				base, o->v.s.data);
			return NULL;
		}
		return gdpy_int_new((int64_t)v);
	}
	gdpy_vm_set_exc(vm, "TypeError",
		"int() argument must be a string, a bytes-like object "
		"or a real number, not '%s'",
		o->ops ? o->ops->name : "?");
	return NULL;
}

/* ---------- float() -------------------------------------------------- */

static struct gdpy_obj *builtin_float(struct gdpy_vm *vm,
				      struct gdpy_obj **args, int argc,
				      struct gdpy_obj **kwnames GDPY_UNUSED,
				      struct gdpy_obj **kwvalues GDPY_UNUSED,
				      int kwc GDPY_UNUSED)
{
	if (argc == 0) return gdpy_float_new(0.0);
	struct gdpy_obj *o = args[0];
	if (o->type == GDPY_T_FLOAT) return gdpy_float_new(o->v.f);
	if (o->type == GDPY_T_INT || o->type == GDPY_T_BOOL)
		return gdpy_float_new((double)o->v.i);
	if (o->type == GDPY_T_STR) {
		char *end;
		double v = strtod(o->v.s.data, &end);
		if (end == o->v.s.data) {
			gdpy_vm_set_exc(vm, "ValueError",
				"could not convert string to float: '%s'",
				o->v.s.data);
			return NULL;
		}
		return gdpy_float_new(v);
	}
	gdpy_vm_set_exc(vm, "TypeError",
		"float() argument must be a string or a real number, not '%s'",
		o->ops ? o->ops->name : "?");
	return NULL;
}

/* ---------- str() ---------------------------------------------------- */

static struct gdpy_obj *builtin_str(struct gdpy_vm *vm,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc == 0) return gdpy_str_new("", 0);
	return obj_str_vm(vm, args[0]);
}

/* ---------- repr() --------------------------------------------------- */

static struct gdpy_obj *builtin_repr(struct gdpy_vm *vm,
				     struct gdpy_obj **args, int argc,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	if (argc != 1) return gdpy_str_new_cstr("repr() needs 1 arg");
	return obj_repr_vm(vm, args[0]);
}

/* ---------- bool() --------------------------------------------------- */

static struct gdpy_obj *builtin_bool(struct gdpy_vm *vm GDPY_UNUSED,
				     struct gdpy_obj **args, int argc,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	if (argc == 0) return GDPY_FALSE;
	return gdpy_bool_new(gdpy_obj_is_true(args[0]));
}

/* ---------- list() --------------------------------------------------- */

static struct gdpy_obj *builtin_list(struct gdpy_vm *vm GDPY_UNUSED,
				     struct gdpy_obj **args, int argc,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	struct gdpy_obj *lst = gdpy_list_new(8);
	if (argc == 0) return lst;
	struct gdpy_obj *src = args[0];
	/* Iterate source */
	struct gdpy_obj *it = NULL;
	if (src->type == GDPY_T_LIST) {
		for (size_t i = 0; i < src->v.list.len; i++)
			gdpy_list_append(lst, src->v.list.items[i]);
		return lst;
	}
	if (src->ops && src->ops->iter)
		it = src->ops->iter(src);
	if (it) {
		struct gdpy_obj *v;
		while ((v = it->ops->next(it)) != NULL) {
			gdpy_list_append(lst, v);
			GDPY_DECREF(v);
		}
		GDPY_DECREF(it);
	}
	return lst;
}

/* ---------- tuple() -------------------------------------------------- */

static struct gdpy_obj *builtin_tuple(struct gdpy_vm *vm GDPY_UNUSED,
				      struct gdpy_obj **args, int argc,
				      struct gdpy_obj **kwnames GDPY_UNUSED,
				      struct gdpy_obj **kwvalues GDPY_UNUSED,
				      int kwc GDPY_UNUSED)
{
	if (argc == 0) return gdpy_tuple_new(0);
	struct gdpy_obj *src = args[0];
	if (src->type == GDPY_T_TUPLE) {
		GDPY_INCREF(src);
		return src;
	}
	/* Collect into a list first, then convert */
	struct gdpy_obj *lst = gdpy_list_new(4);
	if (src->type == GDPY_T_LIST) {
		for (size_t i = 0; i < src->v.list.len; i++)
			gdpy_list_append(lst, src->v.list.items[i]);
	} else if (src->ops && src->ops->iter) {
		struct gdpy_obj *it = src->ops->iter(src);
		if (it) {
			struct gdpy_obj *v;
			while ((v = it->ops->next(it)) != NULL) {
				gdpy_list_append(lst, v);
				GDPY_DECREF(v);
			}
			GDPY_DECREF(it);
		}
	}
	struct gdpy_obj *tup = gdpy_tuple_new(lst->v.list.len);
	for (size_t i = 0; i < lst->v.list.len; i++) {
		GDPY_INCREF(lst->v.list.items[i]);
		tup->v.tuple.items[i] = lst->v.list.items[i];
	}
	GDPY_DECREF(lst);
	return tup;
}

/* ---------- dict() --------------------------------------------------- */

static struct gdpy_obj *builtin_dict(struct gdpy_vm *vm GDPY_UNUSED,
				     struct gdpy_obj **args GDPY_UNUSED,
				     int argc GDPY_UNUSED,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	return gdpy_dict_new();
}

/* ---------- set() ---------------------------------------------------- */

static struct gdpy_obj *builtin_set(struct gdpy_vm *vm GDPY_UNUSED,
				    struct gdpy_obj **args GDPY_UNUSED,
				    int argc GDPY_UNUSED,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	return gdpy_set_new();
}

/* ---------- abs() ---------------------------------------------------- */

static struct gdpy_obj *builtin_abs(struct gdpy_vm *vm,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc != 1) {
		gdpy_vm_set_exc(vm, "TypeError",
				"abs() takes exactly one argument");
		return NULL;
	}
	struct gdpy_obj *o = args[0];
	if (o->ops && o->ops->abs)
		return o->ops->abs(o);
	gdpy_vm_set_exc(vm, "TypeError",
		"bad operand type for abs(): '%s'",
		o->ops ? o->ops->name : "?");
	return NULL;
}

/* ---------- min() / max() -------------------------------------------- */

static struct gdpy_obj *builtin_min(struct gdpy_vm *vm,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc == 0) {
		gdpy_vm_set_exc(vm, "ValueError", "min() arg is an empty sequence");
		return NULL;
	}
	struct gdpy_obj *best = args[0];
	GDPY_INCREF(best);
	for (int i = 1; i < argc; i++) {
		if (!args[i]->ops || !args[i]->ops->lt) continue;
		struct gdpy_obj *r = args[i]->ops->lt(args[i], best);
		if (r && gdpy_obj_is_true(r)) {
			GDPY_DECREF(best);
			best = args[i];
			GDPY_INCREF(best);
		}
		GDPY_DECREF(r);
	}
	return best;
}

static struct gdpy_obj *builtin_max(struct gdpy_vm *vm,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc == 0) {
		gdpy_vm_set_exc(vm, "ValueError", "max() arg is an empty sequence");
		return NULL;
	}
	struct gdpy_obj *best = args[0];
	GDPY_INCREF(best);
	for (int i = 1; i < argc; i++) {
		if (!args[i]->ops || !args[i]->ops->gt) continue;
		struct gdpy_obj *r = args[i]->ops->gt(args[i], best);
		if (r && gdpy_obj_is_true(r)) {
			GDPY_DECREF(best);
			best = args[i];
			GDPY_INCREF(best);
		}
		GDPY_DECREF(r);
	}
	return best;
}

/* ---------- sum() ---------------------------------------------------- */

static struct gdpy_obj *builtin_sum(struct gdpy_vm *vm,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc == 0) {
		gdpy_vm_set_exc(vm, "TypeError", "sum() needs at least one argument");
		return NULL;
	}
	struct gdpy_obj *total = (argc >= 2) ? args[1] : gdpy_int_new(0);
	if (argc < 2) GDPY_INCREF(total);

	struct gdpy_obj *src = args[0];
	struct gdpy_obj *it = NULL;
	if (src->ops && src->ops->iter)
		it = src->ops->iter(src);
	if (!it) {
		gdpy_vm_set_exc(vm, "TypeError",
			"sum() argument must be iterable");
		GDPY_DECREF(total);
		return NULL;
	}

	struct gdpy_obj *v;
	while ((v = it->ops->next(it)) != NULL) {
		struct gdpy_obj *new_total = NULL;
		if (total->ops && total->ops->add)
			new_total = total->ops->add(total, v);
		GDPY_DECREF(v);
		GDPY_DECREF(total);
		if (!new_total) {
			gdpy_vm_set_exc(vm, "TypeError",
					"unsupported type in sum()");
			GDPY_DECREF(it);
			return NULL;
		}
		total = new_total;
	}
	GDPY_DECREF(it);
	return total;
}

/* ---------- any() / all() ------------------------------------------- */

static struct gdpy_obj *builtin_any(struct gdpy_vm *vm GDPY_UNUSED,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc != 1) return GDPY_FALSE;
	struct gdpy_obj *src = args[0];
	struct gdpy_obj *it = NULL;
	if (src->ops && src->ops->iter)
		it = src->ops->iter(src);
	if (!it) return GDPY_FALSE;
	struct gdpy_obj *v;
	bool found = false;
	while ((v = it->ops->next(it)) != NULL) {
		if (gdpy_obj_is_true(v)) { found = true; GDPY_DECREF(v); break; }
		GDPY_DECREF(v);
	}
	GDPY_DECREF(it);
	return gdpy_bool_new(found);
}

static struct gdpy_obj *builtin_all(struct gdpy_vm *vm GDPY_UNUSED,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc != 1) return GDPY_TRUE;
	struct gdpy_obj *src = args[0];
	struct gdpy_obj *it = NULL;
	if (src->ops && src->ops->iter)
		it = src->ops->iter(src);
	if (!it) return GDPY_TRUE;
	struct gdpy_obj *v;
	bool all = true;
	while ((v = it->ops->next(it)) != NULL) {
		if (!gdpy_obj_is_true(v)) { all = false; GDPY_DECREF(v); break; }
		GDPY_DECREF(v);
	}
	GDPY_DECREF(it);
	return gdpy_bool_new(all);
}

/* ---------- sorted() ------------------------------------------------- */

static int compare_key(const void *a, const void *b)
{
	struct gdpy_obj *oa = *(struct gdpy_obj **)a;
	struct gdpy_obj *ob = *(struct gdpy_obj **)b;
	if (!oa->ops || !oa->ops->lt) return 0;
	struct gdpy_obj *r = oa->ops->lt(oa, ob);
	bool lt = r && gdpy_obj_is_true(r);
	GDPY_DECREF(r);
	return lt ? -1 : 1;
}

static struct gdpy_obj *builtin_sorted(struct gdpy_vm *vm GDPY_UNUSED,
				       struct gdpy_obj **args, int argc,
				       struct gdpy_obj **kwnames GDPY_UNUSED,
				       struct gdpy_obj **kwvalues GDPY_UNUSED,
				       int kwc GDPY_UNUSED)
{
	if (argc == 0) return gdpy_list_new(0);
	/* Build a list copy and sort it */
	struct gdpy_obj *result = gdpy_list_new(8);
	struct gdpy_obj *src = args[0];

	if (src->type == GDPY_T_LIST) {
		for (size_t i = 0; i < src->v.list.len; i++)
			gdpy_list_append(result, src->v.list.items[i]);
	} else if (src->ops && src->ops->iter) {
		struct gdpy_obj *it = src->ops->iter(src);
		if (it) {
			struct gdpy_obj *v;
			while ((v = it->ops->next(it)) != NULL) {
				gdpy_list_append(result, v);
				GDPY_DECREF(v);
			}
			GDPY_DECREF(it);
		}
	}
	qsort(result->v.list.items, result->v.list.len,
	      sizeof(*result->v.list.items), compare_key);
	return result;
}

/* ---------- reversed() ----------------------------------------------- */

static struct gdpy_obj *builtin_reversed(struct gdpy_vm *vm GDPY_UNUSED,
					 struct gdpy_obj **args, int argc,
					 struct gdpy_obj **kwnames GDPY_UNUSED,
					 struct gdpy_obj **kwvalues GDPY_UNUSED,
					 int kwc GDPY_UNUSED)
{
	if (argc == 0) return gdpy_list_new(0);
	struct gdpy_obj *result = gdpy_list_new(8);
	struct gdpy_obj *src = args[0];
	if (src->type == GDPY_T_LIST) {
		for (size_t i = src->v.list.len; i > 0; i--)
			gdpy_list_append(result, src->v.list.items[i - 1]);
	} else if (src->type == GDPY_T_TUPLE) {
		for (size_t i = src->v.tuple.len; i > 0; i--)
			gdpy_list_append(result, src->v.tuple.items[i - 1]);
	}
	return result;
}

/* ---------- enumerate() ---------------------------------------------- */

static struct gdpy_obj *builtin_enumerate(struct gdpy_vm *vm GDPY_UNUSED,
					  struct gdpy_obj **args, int argc,
					  struct gdpy_obj **kwnames GDPY_UNUSED,
					  struct gdpy_obj **kwvalues GDPY_UNUSED,
					  int kwc GDPY_UNUSED)
{
	if (argc == 0) return gdpy_list_new(0);
	struct gdpy_obj *result = gdpy_list_new(8);
	struct gdpy_obj *src = args[0];
	int64_t start = (argc >= 2 && gdpy_is_int(args[1])) ? args[1]->v.i : 0;

	struct gdpy_obj *it = NULL;
	if (src->ops && src->ops->iter)
		it = src->ops->iter(src);
	if (!it) return result;

	int64_t idx = start;
	struct gdpy_obj *v;
	while ((v = it->ops->next(it)) != NULL) {
		struct gdpy_obj *tup = gdpy_tuple_new(2);
		tup->v.tuple.items[0] = gdpy_int_new(idx++);
		tup->v.tuple.items[1] = v;
		gdpy_list_append(result, tup);
		GDPY_DECREF(tup);
	}
	GDPY_DECREF(it);
	return result;
}

/* ---------- zip() ---------------------------------------------------- */

static struct gdpy_obj *builtin_zip(struct gdpy_vm *vm GDPY_UNUSED,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	/* Simple implementation: materialize as list of tuples */
	if (argc == 0) return gdpy_list_new(0);
	struct gdpy_obj *result = gdpy_list_new(8);

	/* Build iterators for each arg */
	struct gdpy_obj **iters = malloc((size_t)argc * sizeof(*iters));
	for (int i = 0; i < argc; i++) {
		iters[i] = NULL;
		if (args[i]->ops && args[i]->ops->iter)
			iters[i] = args[i]->ops->iter(args[i]);
	}

	for (;;) {
		struct gdpy_obj *tup = gdpy_tuple_new((size_t)argc);
		bool done = false;
		for (int i = 0; i < argc; i++) {
			if (!iters[i]) { done = true; break; }
			struct gdpy_obj *v = iters[i]->ops->next(iters[i]);
			if (!v) { done = true; break; }
			tup->v.tuple.items[i] = v;
		}
		if (done) {
			GDPY_DECREF(tup);
			break;
		}
		gdpy_list_append(result, tup);
		GDPY_DECREF(tup);
	}

	for (int i = 0; i < argc; i++)
		GDPY_DECREF(iters[i]);
	free(iters);
	return result;
}

/* ---------- map() ---------------------------------------------------- */

static struct gdpy_obj *builtin_map(struct gdpy_vm *vm,
				    struct gdpy_obj **args, int argc,
				    struct gdpy_obj **kwnames GDPY_UNUSED,
				    struct gdpy_obj **kwvalues GDPY_UNUSED,
				    int kwc GDPY_UNUSED)
{
	if (argc < 2) {
		gdpy_vm_set_exc(vm, "TypeError", "map() requires at least 2 arguments");
		return NULL;
	}
	struct gdpy_obj *fn  = args[0];
	struct gdpy_obj *src = args[1];
	struct gdpy_obj *result = gdpy_list_new(8);

	struct gdpy_obj *it = NULL;
	if (src->ops && src->ops->iter)
		it = src->ops->iter(src);
	if (!it) return result;

	struct gdpy_obj *v;
	while ((v = it->ops->next(it)) != NULL) {
		struct gdpy_obj *mapped = gdpy_call_simple(vm, fn, &v, 1);
		GDPY_DECREF(v);
		if (mapped) {
			gdpy_list_append(result, mapped);
			GDPY_DECREF(mapped);
		}
	}
	GDPY_DECREF(it);
	return result;
}

/* ---------- filter() ------------------------------------------------- */

static struct gdpy_obj *builtin_filter(struct gdpy_vm *vm,
				       struct gdpy_obj **args, int argc,
				       struct gdpy_obj **kwnames GDPY_UNUSED,
				       struct gdpy_obj **kwvalues GDPY_UNUSED,
				       int kwc GDPY_UNUSED)
{
	if (argc < 2) {
		gdpy_vm_set_exc(vm, "TypeError", "filter() requires 2 arguments");
		return NULL;
	}
	struct gdpy_obj *fn  = args[0];
	struct gdpy_obj *src = args[1];
	struct gdpy_obj *result = gdpy_list_new(8);
	bool use_truth = gdpy_is_none(fn);

	struct gdpy_obj *it = NULL;
	if (src->ops && src->ops->iter)
		it = src->ops->iter(src);
	if (!it) return result;

	struct gdpy_obj *v;
	while ((v = it->ops->next(it)) != NULL) {
		bool keep = false;
		if (use_truth) {
			keep = gdpy_obj_is_true(v);
		} else {
			struct gdpy_obj *r = gdpy_call_simple(vm, fn, &v, 1);
			if (r) {
				keep = gdpy_obj_is_true(r);
				GDPY_DECREF(r);
			}
		}
		if (keep)
			gdpy_list_append(result, v);
		GDPY_DECREF(v);
	}
	GDPY_DECREF(it);
	return result;
}

/* ---------- hasattr() / getattr() / setattr() / delattr() ----------- */

static struct gdpy_obj *builtin_hasattr(struct gdpy_vm *vm GDPY_UNUSED,
					struct gdpy_obj **args, int argc,
					struct gdpy_obj **kwnames GDPY_UNUSED,
					struct gdpy_obj **kwvalues GDPY_UNUSED,
					int kwc GDPY_UNUSED)
{
	if (argc != 2) return GDPY_FALSE;
	if (args[1]->type != GDPY_T_STR) return GDPY_FALSE;
	bool has = false;
	if (args[0]->ops && args[0]->ops->getattr) {
		struct gdpy_obj *v = args[0]->ops->getattr(args[0],
							   args[1]->v.s.data);
		has = (v != NULL);
		GDPY_DECREF(v);
	}
	return gdpy_bool_new(has);
}

static struct gdpy_obj *builtin_getattr(struct gdpy_vm *vm,
					struct gdpy_obj **args, int argc,
					struct gdpy_obj **kwnames GDPY_UNUSED,
					struct gdpy_obj **kwvalues GDPY_UNUSED,
					int kwc GDPY_UNUSED)
{
	if (argc < 2) {
		gdpy_vm_set_exc(vm, "TypeError",
				"getattr() requires at least 2 arguments");
		return NULL;
	}
	struct gdpy_obj *obj = args[0];
	const char *name = (args[1]->type == GDPY_T_STR) ? args[1]->v.s.data : "";
	struct gdpy_obj *v = NULL;
	if (obj->ops && obj->ops->getattr)
		v = obj->ops->getattr(obj, name);
	if (!v) {
		if (argc >= 3) {
			GDPY_INCREF(args[2]);
			return args[2];	/* default */
		}
		gdpy_vm_set_exc(vm, "AttributeError",
			"'%s' object has no attribute '%s'",
			obj->ops ? obj->ops->name : "?", name);
		return NULL;
	}
	return v;
}

/* ---------- isinstance() --------------------------------------------- */

static bool instance_of(struct gdpy_obj *obj, struct gdpy_obj *cls)
{
	if (obj->type != GDPY_T_INSTANCE) return false;
	struct gdpy_obj *klass = obj->v.instance->klass;
	/* Walk the inheritance chain */
	while (klass && klass->type == GDPY_T_TYPE) {
		if (klass == cls) return true;
		klass = klass->v.cls->base;
	}
	return false;
}

static struct gdpy_obj *builtin_isinstance(struct gdpy_vm *vm GDPY_UNUSED,
					   struct gdpy_obj **args, int argc,
					   struct gdpy_obj **kwnames GDPY_UNUSED,
					   struct gdpy_obj **kwvalues GDPY_UNUSED,
					   int kwc GDPY_UNUSED)
{
	if (argc != 2) return GDPY_FALSE;
	struct gdpy_obj *obj  = args[0];
	struct gdpy_obj *typ  = args[1];
	bool match = false;

	/* Real class object */
	if (typ->type == GDPY_T_TYPE) {
		match = instance_of(obj, typ);
		GDPY_INCREF(match ? GDPY_TRUE : GDPY_FALSE);
		return match ? GDPY_TRUE : GDPY_FALSE;
	}

	/* Legacy string-based type check */
	if (typ->type == GDPY_T_STR) {
		const char *tname = typ->v.s.data;
		const char *oname = obj->ops ? obj->ops->name : "";
		match = (strcmp(tname, oname) == 0);
		if (!match && strcmp(tname, "object") == 0) match = true;
		if (!match && strcmp(tname, "int") == 0 && obj->type == GDPY_T_BOOL)
			match = true;
		if (!match && strcmp(tname, "Exception") == 0
		    && obj->type == GDPY_T_EXCEPT)
			match = true;
	}
	return gdpy_bool_new(match);
}

/* ---------- iter() / next() ------------------------------------------ */

static struct gdpy_obj *builtin_iter(struct gdpy_vm *vm,
				     struct gdpy_obj **args, int argc,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	if (argc == 0) {
		gdpy_vm_set_exc(vm, "TypeError", "iter() needs at least 1 argument");
		return NULL;
	}
	struct gdpy_obj *obj = args[0];
	if (obj->type == GDPY_T_ITER) {
		GDPY_INCREF(obj);
		return obj;
	}
	if (obj->ops && obj->ops->iter)
		return obj->ops->iter(obj);
	gdpy_vm_set_exc(vm, "TypeError",
		"'%s' object is not iterable",
		obj->ops ? obj->ops->name : "?");
	return NULL;
}

static struct gdpy_obj *builtin_next(struct gdpy_vm *vm,
				     struct gdpy_obj **args, int argc,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	if (argc == 0) {
		gdpy_vm_set_exc(vm, "TypeError", "next() needs 1 argument");
		return NULL;
	}
	struct gdpy_obj *it = args[0];
	struct gdpy_obj *v = NULL;
	if (it->ops && it->ops->next)
		v = it->ops->next(it);
	if (!v) {
		if (argc >= 2) {
			GDPY_INCREF(args[1]);
			return args[1];
		}
		gdpy_vm_set_exc(vm, "StopIteration", "");
		return NULL;
	}
	return v;
}

/* ---------- input() -------------------------------------------------- */

static struct gdpy_obj *builtin_input(struct gdpy_vm *vm GDPY_UNUSED,
				      struct gdpy_obj **args, int argc,
				      struct gdpy_obj **kwnames GDPY_UNUSED,
				      struct gdpy_obj **kwvalues GDPY_UNUSED,
				      int kwc GDPY_UNUSED)
{
	if (argc > 0) {
		struct gdpy_obj *prompt = gdpy_obj_str(args[0]);
		if (prompt) {
			fputs(prompt->v.s.data, stdout);
			fflush(stdout);
			GDPY_DECREF(prompt);
		}
	}
	char buf[4096];
	if (!fgets(buf, sizeof(buf), stdin))
		return gdpy_str_new("", 0);
	size_t len = strlen(buf);
	if (len > 0 && buf[len - 1] == '\n')
		len--;
	return gdpy_str_new(buf, len);
}

/* ---------- __build_class__() ---------------------------------------- */

static struct gdpy_obj *builtin_build_class(struct gdpy_vm *vm,
					    struct gdpy_obj **args, int argc,
					    struct gdpy_obj **kwnames GDPY_UNUSED,
					    struct gdpy_obj **kwvalues GDPY_UNUSED,
					    int kwc GDPY_UNUSED)
{
	/* __build_class__(func, name, *bases) */
	if (argc < 2) {
		gdpy_vm_set_exc(vm, "TypeError",
				"__build_class__() requires at least 2 args");
		return NULL;
	}
	struct gdpy_obj *func = args[0];
	struct gdpy_obj *name = args[1];
	struct gdpy_obj *base = (argc >= 3) ? args[2] : NULL;

	/* Create a namespace dict, run the class body with it as locals.
	 * STORE_NAME ops in the class body will populate ns. */
	struct gdpy_obj *ns = gdpy_dict_new();
	if (!ns) return NULL;

	GDPY_INCREF(ns); /* extra ref so ns survives any DECREF in the body */
	struct gdpy_obj *r = gdpy_call_with_locals(vm, func, ns);
	GDPY_DECREF(ns); /* release the extra ref */
	if (r) GDPY_DECREF(r);
	else if (gdpy_vm_has_exc(vm)) { GDPY_DECREF(ns); return NULL; }

	/* Build the class object */
	struct gdpy_obj *cls = gdpy_class_new(name, ns, base);
	GDPY_DECREF(ns);
	return cls;
}

/* ---------- open() (stub) -------------------------------------------- */

static struct gdpy_obj *builtin_open(struct gdpy_vm *vm,
				     struct gdpy_obj **args, int argc,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	if (argc == 0) {
		gdpy_vm_set_exc(vm, "TypeError",
				"open() requires a filename argument");
		return NULL;
	}
	/* Return a stub dict with read/write methods */
	gdpy_vm_set_exc(vm, "NotImplementedError",
			"open() is not yet implemented in GDPy");
	return NULL;
}

/* ---------- hash() --------------------------------------------------- */

static struct gdpy_obj *builtin_hash(struct gdpy_vm *vm GDPY_UNUSED,
				     struct gdpy_obj **args, int argc,
				     struct gdpy_obj **kwnames GDPY_UNUSED,
				     struct gdpy_obj **kwvalues GDPY_UNUSED,
				     int kwc GDPY_UNUSED)
{
	if (argc != 1) return gdpy_int_new(0);
	return gdpy_int_new(gdpy_obj_hash(args[0]));
}

/* ---------- id() ----------------------------------------------------- */

static struct gdpy_obj *builtin_id(struct gdpy_vm *vm GDPY_UNUSED,
				   struct gdpy_obj **args, int argc,
				   struct gdpy_obj **kwnames GDPY_UNUSED,
				   struct gdpy_obj **kwvalues GDPY_UNUSED,
				   int kwc GDPY_UNUSED)
{
	if (argc != 1) return gdpy_int_new(0);
	return gdpy_int_new((int64_t)(uintptr_t)args[0]);
}

/* ---------- register builtins into VM -------------------------------- */

int gdpy_vm_init_builtins(struct gdpy_vm *vm)
{
	vm->builtins = gdpy_dict_new();
	if (!vm->builtins)
		return GDPY_ERR_NOMEM;

#define REG(name, fn) do { \
	struct gdpy_obj *f = gdpy_cfunction_new(fn, name, ""); \
	gdpy_dict_set_str(vm->builtins, name, f); \
	GDPY_DECREF(f); \
} while (0)

	REG("print",		builtin_print);
	REG("len",		builtin_len);
	REG("range",		builtin_range);
	REG("type",		builtin_type);
	REG("int",		builtin_int);
	REG("float",		builtin_float);
	REG("str",		builtin_str);
	REG("repr",		builtin_repr);
	REG("bool",		builtin_bool);
	REG("list",		builtin_list);
	REG("tuple",		builtin_tuple);
	REG("dict",		builtin_dict);
	REG("set",		builtin_set);
	REG("abs",		builtin_abs);
	REG("min",		builtin_min);
	REG("max",		builtin_max);
	REG("sum",		builtin_sum);
	REG("any",		builtin_any);
	REG("all",		builtin_all);
	REG("sorted",		builtin_sorted);
	REG("reversed",		builtin_reversed);
	REG("enumerate",	builtin_enumerate);
	REG("zip",		builtin_zip);
	REG("map",		builtin_map);
	REG("filter",		builtin_filter);
	REG("hasattr",		builtin_hasattr);
	REG("getattr",		builtin_getattr);
	REG("isinstance",	builtin_isinstance);
	REG("iter",		builtin_iter);
	REG("next",		builtin_next);
	REG("input",		builtin_input);
	REG("hash",		builtin_hash);
	REG("id",		builtin_id);
	REG("open",		builtin_open);
	REG("__build_class__",	builtin_build_class);

	/* Singletons as objects in builtins */
	gdpy_dict_set_str(vm->builtins, "None",  GDPY_NONE);
	gdpy_dict_set_str(vm->builtins, "True",  GDPY_TRUE);
	gdpy_dict_set_str(vm->builtins, "False", GDPY_FALSE);
	gdpy_dict_set_str(vm->builtins, "Ellipsis", GDPY_ELLIPSIS);

	/* Exception type names as strings (simplified type system) */
	struct gdpy_obj *exc_names[] = {
		gdpy_str_new_cstr("Exception"),
		gdpy_str_new_cstr("ValueError"),
		gdpy_str_new_cstr("TypeError"),
		gdpy_str_new_cstr("NameError"),
		gdpy_str_new_cstr("IndexError"),
		gdpy_str_new_cstr("KeyError"),
		gdpy_str_new_cstr("AttributeError"),
		gdpy_str_new_cstr("RuntimeError"),
		gdpy_str_new_cstr("StopIteration"),
		gdpy_str_new_cstr("ZeroDivisionError"),
		gdpy_str_new_cstr("OverflowError"),
		gdpy_str_new_cstr("ImportError"),
		gdpy_str_new_cstr("AssertionError"),
		gdpy_str_new_cstr("NotImplementedError"),
		gdpy_str_new_cstr("RecursionError"),
		gdpy_str_new_cstr("OSError"),
		gdpy_str_new_cstr("IOError"),
		gdpy_str_new_cstr("UnboundLocalError"),
		NULL
	};
	for (int i = 0; exc_names[i]; i++) {
		gdpy_dict_set(vm->builtins, exc_names[i], exc_names[i]);
		GDPY_DECREF(exc_names[i]);
	}

#undef REG
	return GDPY_OK;
}
