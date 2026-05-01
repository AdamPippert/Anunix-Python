/*
 * object.h — GDPy Python object model.
 *
 * All Python values are represented as a pointer to struct gdpy_obj.
 * Memory is managed by reference counting with a cycle collector.
 *
 * The type dispatch table (gdpy_type_ops) is the per-type "gradient
 * operator": given an operation and a type, it selects the correct
 * implementation via if-dispatch on obj->type.
 */

#ifndef GDPY_OBJECT_H
#define GDPY_OBJECT_H

#include "common.h"

/* ---------- type tags ------------------------------------------------- */

typedef enum {
	GDPY_T_NONE	= 0,
	GDPY_T_BOOL	= 1,
	GDPY_T_INT	= 2,
	GDPY_T_FLOAT	= 3,
	GDPY_T_STR	= 4,
	GDPY_T_BYTES	= 5,
	GDPY_T_LIST	= 6,
	GDPY_T_TUPLE	= 7,
	GDPY_T_DICT	= 8,
	GDPY_T_SET	= 9,
	GDPY_T_FUNCTION	= 10,
	GDPY_T_METHOD	= 11,
	GDPY_T_TYPE	= 12,
	GDPY_T_MODULE	= 13,
	GDPY_T_CODE	= 14,
	GDPY_T_FRAME	= 15,
	GDPY_T_ITER	= 16,
	GDPY_T_EXCEPT	= 17,
	GDPY_T_CELL	= 18,
	GDPY_T_SLICE	= 19,
	GDPY_T_GENERATOR = 20,
	GDPY_T_CFUNCTION = 21,	/* built-in C function */
	GDPY_T_INSTANCE  = 22,	/* user-defined class instance */
	GDPY_T_MAX
} gdpy_type_tag_t;

/* ---------- forward declarations -------------------------------------- */

struct gdpy_obj;
struct gdpy_vm;
struct gdpy_frame;
struct gdpy_code;
struct gdpy_dict;
struct gdpy_set;

/* ---------- type operations dispatch table ---------------------------- */

/*
 * Each slot is either a function pointer or NULL (meaning "not supported").
 * The gradient engine checks for NULL and raises TypeError automatically.
 */
struct gdpy_type_ops {
	const char	*name;

	/* Arithmetic */
	struct gdpy_obj *(*add)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*sub)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*mul)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*truediv)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*floordiv)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*mod)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*pow)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*matmul)(struct gdpy_obj *, struct gdpy_obj *);

	/* Bitwise */
	struct gdpy_obj *(*band)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*bor)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*bxor)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*lshift)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*rshift)(struct gdpy_obj *, struct gdpy_obj *);

	/* Unary */
	struct gdpy_obj *(*neg)(struct gdpy_obj *);
	struct gdpy_obj *(*pos)(struct gdpy_obj *);
	struct gdpy_obj *(*invert)(struct gdpy_obj *);
	struct gdpy_obj *(*abs)(struct gdpy_obj *);

	/* Comparison — return gdpy_bool or NULL on error */
	struct gdpy_obj *(*eq)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*ne)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*lt)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*le)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*gt)(struct gdpy_obj *, struct gdpy_obj *);
	struct gdpy_obj *(*ge)(struct gdpy_obj *, struct gdpy_obj *);

	/* Truth testing */
	bool (*bool_val)(struct gdpy_obj *);

	/* Hashing — return hash or INT64_MIN on error */
	int64_t (*hash_val)(struct gdpy_obj *);

	/* Length — negative means "not supported" */
	int64_t (*len)(struct gdpy_obj *);

	/* Subscript */
	struct gdpy_obj *(*getitem)(struct gdpy_obj *, struct gdpy_obj *);
	int (*setitem)(struct gdpy_obj *, struct gdpy_obj *, struct gdpy_obj *);
	int (*delitem)(struct gdpy_obj *, struct gdpy_obj *);

	/* Attribute */
	struct gdpy_obj *(*getattr)(struct gdpy_obj *, const char *name);
	int (*setattr)(struct gdpy_obj *, const char *name, struct gdpy_obj *);

	/* Iteration */
	struct gdpy_obj *(*iter)(struct gdpy_obj *);
	struct gdpy_obj *(*next)(struct gdpy_obj *);	/* NULL = StopIteration */

	/* Callable */
	struct gdpy_obj *(*call)(struct gdpy_obj *self,
				 struct gdpy_vm *vm,
				 struct gdpy_obj **args, int argc,
				 struct gdpy_obj **kwnames,
				 struct gdpy_obj **kwvalues, int kwc);

	/* String conversion */
	struct gdpy_obj *(*repr)(struct gdpy_obj *);
	struct gdpy_obj *(*str)(struct gdpy_obj *);

	/* Finalization (called when refcount hits 0) */
	void (*dealloc)(struct gdpy_obj *);
};

/* ---------- dict entry (for __dict__ and hash tables) ----------------- */

struct gdpy_dict_entry {
	int64_t		 hash;		/* cached hash of key */
	struct gdpy_obj *key;
	struct gdpy_obj *value;
};

struct gdpy_dict {
	struct gdpy_dict_entry	*entries;
	size_t			 used;		/* live entries */
	size_t			 fill;		/* used + tombstones */
	size_t			 size;		/* allocated slots (power of 2) */
};

/* ---------- set entry ------------------------------------------------- */

struct gdpy_set_entry {
	int64_t		 hash;
	struct gdpy_obj *key;
};

struct gdpy_set {
	struct gdpy_set_entry	*entries;
	size_t			 used;
	size_t			 fill;
	size_t			 size;
};

/* ---------- code object ----------------------------------------------- */

struct gdpy_code {
	const char	*filename;
	const char	*name;
	int		 firstlineno;
	int		 argcount;
	int		 kwonlyargcount;
	int		 posonlyargcount;
	int		 nlocals;
	int		 stacksize;
	int		 flags;		/* CO_* flags */

	/* Bytecode */
	uint8_t		*code;		/* raw bytecode bytes */
	size_t		 codelen;	/* in bytes */

	/* Constant pool */
	struct gdpy_obj **consts;
	int		   nconsts;

	/* Name pool (identifiers as strings) */
	char		**names;
	int		  nnames;
	struct gdpy_obj	**name_objs;	/* pre-interned string objects for names[] */
	struct gdpy_obj	**gvcache;	/* borrowed: per-name global value cache for LOAD_GLOBAL */

	/* Local variable names */
	char		**varnames;
	int		  nvarnames;

	/* Free variable names (for closures) */
	char		**freevars;
	int		  nfreevars;

	/* Cell variable names */
	char		**cellvars;
	int		  ncellvars;

	/* Gradient-descent profile: per-opcode execution counts */
	uint64_t	 op_freq[256];
};

/* CO_* flags */
#define CO_OPTIMIZED	0x0001
#define CO_NEWLOCALS	0x0002
#define CO_VARARGS	0x0004
#define CO_VARKEYWORDS	0x0008
#define CO_NESTED	0x0010
#define CO_GENERATOR	0x0020
#define CO_COROUTINE	0x0100
#define CO_ASYNC_GENERATOR 0x0200
#define CO_BAD_FLAGS	(CO_VARARGS | CO_VARKEYWORDS | CO_GENERATOR | \
			 CO_COROUTINE | CO_ASYNC_GENERATOR)

/* ---------- function object ------------------------------------------- */

struct gdpy_func {
	struct gdpy_code *code;
	struct gdpy_obj	 *globals;	/* module globals dict */
	struct gdpy_obj	 *defaults;	/* positional defaults tuple */
	struct gdpy_obj	 *kwdefaults;	/* keyword defaults dict */
	struct gdpy_obj	**closure;	/* free variable cells */
	int		  nclosure;
	/*
	 * fast_call_argc: argcount+1 if eligible for asm fast-call path, else 0.
	 * Occupies the 4-byte padding slot after nclosure (offset 44 of gdpy_func).
	 * Eligible when: code != NULL, !(flags & CO_BAD_FLAGS), nclosure == 0.
	 */
	int		  fast_call_argc;
	struct gdpy_obj	 *name;		/* str */
	struct gdpy_obj	 *qualname;	/* str */
	struct gdpy_obj	 *doc;		/* str or None */
};

/* ---------- C built-in function --------------------------------------- */

typedef struct gdpy_obj *(*gdpy_cfunc_t)(struct gdpy_vm *,
					 struct gdpy_obj **args, int argc,
					 struct gdpy_obj **kwnames,
					 struct gdpy_obj **kwvalues, int kwc);

struct gdpy_cfunction {
	gdpy_cfunc_t	 func;
	const char	*name;
	const char	*doc;
};

/* ---------- iterator object ------------------------------------------- */

struct gdpy_iter {
	struct gdpy_obj *container;	/* the object being iterated */
	size_t		 index;		/* current position */
};

/* ---------- exception object ------------------------------------------ */

struct gdpy_except {
	struct gdpy_obj *type;		/* exception type (str for now) */
	struct gdpy_obj *message;	/* str */
	struct gdpy_obj *traceback;	/* list of (file, line, func) tuples */
};

/* ---------- slice object ---------------------------------------------- */

struct gdpy_slice {
	struct gdpy_obj *start;
	struct gdpy_obj *stop;
	struct gdpy_obj *step;
};

/* ---------- generator object ------------------------------------------ */

struct gdpy_generator {
	struct gdpy_frame *frame;	/* suspended frame */
	bool		   started;
	bool		   exhausted;
};

/* ---------- class object (TYPE) --------------------------------------- */

struct gdpy_class {
	struct gdpy_obj *name;		/* class name (str) */
	struct gdpy_obj *ns;		/* class dict: methods + class vars */
	struct gdpy_obj *base;		/* base class (NULL = implicit object) */
};

/* ---------- instance object (INSTANCE) -------------------------------- */

struct gdpy_instance {
	struct gdpy_obj *klass;		/* the class object (GDPY_T_TYPE) */
	struct gdpy_obj *attrs;		/* instance __dict__ */
};

/* ---------- the base object ------------------------------------------- */

struct gdpy_obj {
	gdpy_type_tag_t		 type;
	uint32_t		 refcount;
	const struct gdpy_type_ops *ops;

	/* GC linked list (all live objects) */
	struct gdpy_obj		*gc_next;
	struct gdpy_obj		*gc_prev;

	union {
		int64_t			 i;	/* BOOL, INT */
		double			 f;	/* FLOAT */
		struct {
			char		*data;	/* null-terminated */
			size_t		 len;
			int64_t		 hash;	/* -1 = not computed */
			bool		 interned;
		} s;				/* STR, BYTES */
		struct {
			struct gdpy_obj **items;
			size_t		  len;
			size_t		  cap;
		} list;				/* LIST */
		struct {
			struct gdpy_obj **items;
			size_t		  len;
		} tuple;			/* TUPLE */
		struct gdpy_dict	*dict;		/* DICT */
		struct gdpy_set		*set;		/* SET */
		struct gdpy_func	*func;		/* FUNCTION */
		struct gdpy_cfunction	*cfunc;		/* CFUNCTION */
		struct gdpy_code	*code;		/* CODE */
		struct gdpy_frame	*frame;		/* FRAME */
		struct gdpy_iter	*iter;		/* ITER */
		struct gdpy_except	*exc;		/* EXCEPT */
		struct {
			struct gdpy_obj	*self;		/* bound receiver */
			gdpy_cfunc_t	 cfunc;		/* C method (or NULL) */
			struct gdpy_obj *func;		/* Python function (or NULL) */
			const char	*name;		/* method name */
		} method;			/* METHOD */
		struct gdpy_obj		*cell;		/* CELL (points to value) */
		struct gdpy_slice	*slice;		/* SLICE */
		struct gdpy_generator	*gen;		/* GENERATOR */
		struct gdpy_class	*cls;		/* TYPE (user-defined class) */
		struct gdpy_instance	*instance;	/* INSTANCE */
		struct {
			const char	*name;
			struct gdpy_obj	*attrs;	/* dict */
		} module;			/* MODULE */
	} v;
};

/* ---------- reference counting macros --------------------------------- */

/*
 * Immortal objects carry refcount == 0xFFFFFFFF.  Skip all RC operations
 * on them so they are never freed and their refcount never overflows.
 * This covers GDPY_NONE/TRUE/FALSE/ELLIPSIS and any other static singleton.
 */
#define GDPY_IMMORTAL_REFCNT  0xFFFFFFFFU

#define GDPY_INCREF(o)	do { \
	struct gdpy_obj *_oi = (o); \
	if (_oi != NULL && _oi->refcount != GDPY_IMMORTAL_REFCNT) \
		_oi->refcount++; \
} while (0)
#define GDPY_DECREF(o)	do { \
	struct gdpy_obj *_o = (o); \
	if (_o != NULL && _o->refcount != GDPY_IMMORTAL_REFCNT \
	    && --_o->refcount == 0) \
		gdpy_obj_dealloc(_o); \
} while (0)
#define GDPY_XINCREF(o)	GDPY_INCREF(o)
#define GDPY_XDECREF(o)	GDPY_DECREF(o)

/* Transfer reference: caller gives up its ref, we consume it */
#define GDPY_STEAL(o)	(o)	/* semantic marker only */

/* ---------- well-known singleton objects ------------------------------ */

/* Defined in object.c — these are never deallocated */
extern struct gdpy_obj gdpy_none_singleton;
extern struct gdpy_obj gdpy_true_singleton;
extern struct gdpy_obj gdpy_false_singleton;
extern struct gdpy_obj gdpy_ellipsis_singleton;

#define GDPY_NONE	(&gdpy_none_singleton)
#define GDPY_TRUE	(&gdpy_true_singleton)
#define GDPY_FALSE	(&gdpy_false_singleton)
#define GDPY_ELLIPSIS	(&gdpy_ellipsis_singleton)

/* ---------- type operation tables (defined in object.c) --------------- */

extern const struct gdpy_type_ops gdpy_int_ops;
extern const struct gdpy_type_ops gdpy_float_ops;
extern const struct gdpy_type_ops gdpy_bool_ops;
extern const struct gdpy_type_ops gdpy_str_ops;
extern const struct gdpy_type_ops gdpy_bytes_ops;
extern const struct gdpy_type_ops gdpy_list_ops;
extern const struct gdpy_type_ops gdpy_tuple_ops;
extern const struct gdpy_type_ops gdpy_dict_ops;
extern const struct gdpy_type_ops gdpy_set_ops;
extern const struct gdpy_type_ops gdpy_function_ops;
extern const struct gdpy_type_ops gdpy_cfunction_ops;
extern const struct gdpy_type_ops gdpy_none_ops;
extern const struct gdpy_type_ops gdpy_code_ops;
extern const struct gdpy_type_ops gdpy_slice_ops;
extern const struct gdpy_type_ops gdpy_iter_ops;
extern const struct gdpy_type_ops gdpy_generator_ops;
extern const struct gdpy_type_ops gdpy_except_ops;

/* ---------- integer freelist and cache (exposed for asm inline path) -- */

extern struct gdpy_obj *gdpy_int_fl_head;
extern int              gdpy_int_fl_count;
extern struct gdpy_obj *gdpy_int_cache[262]; /* indices 0–261 → values -5..256 */

/* ---------- method freelist and IC (exposed for asm LOAD_METHOD IC) --- */

extern struct gdpy_obj *gdpy_method_fl_head;
extern int              gdpy_method_fl_count;
extern void            *gdpy_lm_ic[4]; /* [ops, name, cfunc, mname] */
extern void            *gdpy_la_ic[4]; /* [ops, name, cfunc, mname] — LOAD_ATTR IC */
extern struct gdpy_obj *gdpy_bc_ic_code;            /* base-case IC: code obj checked */
extern int32_t          gdpy_bc_ic_thresh;           /* base-case IC: threshold (0x7FFFFFFF=cold) */
extern int32_t          gdpy_bc_ic_fast_entry_off;   /* byte offset past cmp_false block (0=none) */
#define GDPY_FN_MEMO_SIZE 64
extern struct gdpy_obj *gdpy_fn_memo[GDPY_FN_MEMO_SIZE]; /* call result memo for IC function */

/* ---------- object construction --------------------------------------- */

struct gdpy_obj *gdpy_int_new(int64_t value);
struct gdpy_obj *gdpy_float_new(double value);
struct gdpy_obj *gdpy_bool_new(bool value);
struct gdpy_obj *gdpy_str_new(const char *data, size_t len);
struct gdpy_obj *gdpy_str_new_cstr(const char *cstr);
struct gdpy_obj *gdpy_str_intern(const char *data, size_t len);
struct gdpy_obj *gdpy_bytes_new(const uint8_t *data, size_t len);
struct gdpy_obj *gdpy_list_new(size_t cap);
struct gdpy_obj *gdpy_tuple_new(size_t len);
struct gdpy_obj *gdpy_dict_new(void);
struct gdpy_obj *gdpy_set_new(void);
int		  gdpy_set_add(struct gdpy_obj *set, struct gdpy_obj *key);
struct gdpy_obj *gdpy_code_new(void);
void		  gdpy_code_intern_names(struct gdpy_code *c);
struct gdpy_obj *gdpy_function_new(struct gdpy_code *code,
				   struct gdpy_obj *globals);
struct gdpy_obj *gdpy_cfunction_new(gdpy_cfunc_t fn, const char *name,
				    const char *doc);
struct gdpy_obj *gdpy_method_new(struct gdpy_obj *self, gdpy_cfunc_t cfunc,
				 const char *name);
struct gdpy_obj *gdpy_pymethod_new(struct gdpy_obj *self, struct gdpy_obj *func);
struct gdpy_obj *gdpy_class_new(struct gdpy_obj *name, struct gdpy_obj *ns,
				struct gdpy_obj *base);
struct gdpy_obj *gdpy_instance_new(struct gdpy_obj *klass);
struct gdpy_obj *gdpy_iter_new(struct gdpy_obj *container);
struct gdpy_obj *gdpy_except_new(struct gdpy_obj *type,
				 struct gdpy_obj *message);
struct gdpy_obj *gdpy_slice_new(struct gdpy_obj *start,
				struct gdpy_obj *stop,
				struct gdpy_obj *step);

/* ---------- object operations ---------------------------------------- */

void		  gdpy_obj_dealloc(struct gdpy_obj *obj);
bool		  gdpy_obj_is_true(struct gdpy_obj *obj);
int64_t		  gdpy_obj_hash(struct gdpy_obj *obj);
struct gdpy_obj	 *gdpy_obj_repr(struct gdpy_obj *obj);
struct gdpy_obj	 *gdpy_obj_str(struct gdpy_obj *obj);
bool		  gdpy_obj_equal(struct gdpy_obj *a, struct gdpy_obj *b);

/* Dict operations */
struct gdpy_obj	 *gdpy_dict_get(struct gdpy_obj *dict, struct gdpy_obj *key);
int		  gdpy_dict_set(struct gdpy_obj *dict, struct gdpy_obj *key,
				struct gdpy_obj *val);
int		  gdpy_dict_del(struct gdpy_obj *dict, struct gdpy_obj *key);
struct gdpy_obj	 *gdpy_dict_get_str(struct gdpy_obj *dict, const char *key);
int		  gdpy_dict_set_str(struct gdpy_obj *dict, const char *key,
				    struct gdpy_obj *val);

/* List operations */
int		  gdpy_list_append(struct gdpy_obj *list, struct gdpy_obj *item);
struct gdpy_obj	 *gdpy_list_get(struct gdpy_obj *list, int64_t i);
int		  gdpy_list_set(struct gdpy_obj *list, int64_t i,
				struct gdpy_obj *val);

/* Tuple operations */
struct gdpy_obj	 *gdpy_tuple_get(struct gdpy_obj *t, size_t i);
void		  gdpy_tuple_set(struct gdpy_obj *t, size_t i,
				 struct gdpy_obj *val);

/* String formatting */
struct gdpy_obj	 *gdpy_str_format(struct gdpy_obj *fmt,
				  struct gdpy_obj *args);
struct gdpy_obj	 *gdpy_str_concat(struct gdpy_obj *a, struct gdpy_obj *b);
int		  gdpy_str_compare(struct gdpy_obj *a, struct gdpy_obj *b);

/* Type checking */
static inline bool gdpy_is_int(struct gdpy_obj *o)
{
	return o && (o->type == GDPY_T_INT || o->type == GDPY_T_BOOL);
}

static inline bool gdpy_is_str(struct gdpy_obj *o)
{
	return o && o->type == GDPY_T_STR;
}

static inline bool gdpy_is_none(struct gdpy_obj *o)
{
	return o == GDPY_NONE;
}

static inline bool gdpy_is_float(struct gdpy_obj *o)
{
	return o && o->type == GDPY_T_FLOAT;
}

static inline bool gdpy_is_list(struct gdpy_obj *o)
{
	return o && o->type == GDPY_T_LIST;
}

static inline bool gdpy_is_tuple(struct gdpy_obj *o)
{
	return o && o->type == GDPY_T_TUPLE;
}

static inline bool gdpy_is_dict(struct gdpy_obj *o)
{
	return o && o->type == GDPY_T_DICT;
}

/* ---------- garbage collection ---------------------------------------- */

void gdpy_gc_init(void);
void gdpy_gc_collect(void);	/* full collection */
void gdpy_gc_track(struct gdpy_obj *obj);
void gdpy_gc_untrack(struct gdpy_obj *obj);

extern size_t gdpy_gc_object_count;

#endif /* GDPY_OBJECT_H */
