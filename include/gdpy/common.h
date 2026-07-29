/*
 * common.h — GDPy shared types, macros, and ABI constants.
 *
 * GDPy (Gradient Descent Python) implements a subset of Python 3
 * semantics (not full CPython 3.12 compatibility) using a
 * gradient-descent execution model: every opcode is a discrete
 * gradient step; the dispatch table is the gradient direction
 * selector; adaptive reordering of the if-chain is the descent
 * itself.
 *
 * Targets: x86_64, AArch64, RISC-V (RV64IMFD), Heteris (RV64IM+AI).
 */

#ifndef GDPY_COMMON_H
#define GDPY_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <sys/types.h>

/* ---------- version --------------------------------------------------- */

#define GDPY_VERSION_MAJOR	3
#define GDPY_VERSION_MINOR	12
#define GDPY_VERSION_PATCH	0
#define GDPY_VERSION_STR	"3.12.0-gdpy"

/* ---------- status codes ---------------------------------------------- */

#define GDPY_OK			0
#define GDPY_ERR		(-1)
#define GDPY_ERR_NOMEM		(-2)
#define GDPY_ERR_TYPE		(-3)
#define GDPY_ERR_VALUE		(-4)
#define GDPY_ERR_NAME		(-5)
#define GDPY_ERR_INDEX		(-6)
#define GDPY_ERR_KEY		(-7)
#define GDPY_ERR_ATTR		(-8)
#define GDPY_ERR_IMPORT		(-9)
#define GDPY_ERR_STOP_ITER	(-10)
#define GDPY_ERR_OVERFLOW	(-11)
#define GDPY_ERR_ZERO_DIV	(-12)
#define GDPY_ERR_SYNTAX		(-13)
#define GDPY_ERR_RECURSION	(-14)
#define GDPY_ERR_UNKNOWN_OP	(-15)
#define GDPY_ERR_ASSERT		(-16)
#define GDPY_ERR_OS		(-17)

/* ---------- alignment / size helpers ---------------------------------- */

#define GDPY_ALIGN(x, a)	(((x) + (a) - 1) & ~((a) - 1))
#define GDPY_ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))
#define GDPY_MIN(a, b)		((a) < (b) ? (a) : (b))
#define GDPY_MAX(a, b)		((a) > (b) ? (a) : (b))

/* Attribute hints — no runtime effect, documents intent */
#define GDPY_LIKELY(x)		__builtin_expect(!!(x), 1)
#define GDPY_UNLIKELY(x)	__builtin_expect(!!(x), 0)
#define GDPY_COLD		__attribute__((cold))
#define GDPY_HOT		__attribute__((hot))
#define GDPY_NOINLINE		__attribute__((noinline))
#define GDPY_NORETURN		__attribute__((noreturn))
#define GDPY_UNUSED		__attribute__((unused))

/* ---------- memory limits --------------------------------------------- */

#define GDPY_MAX_STACK		64	/* value stack depth per frame */
#define GDPY_MAX_LOCALS		512	/* local variable slots per frame */
#define GDPY_MAX_CONSTS		65536	/* constants per code object */
#define GDPY_MAX_NAMES		65536	/* names per code object */
#define GDPY_MAX_FRAMES		256	/* call stack depth */
#define GDPY_MAX_INDENT		100	/* Python indent nesting limit */
#define GDPY_DICT_INIT_BUCKETS	8	/* initial dict hash table size */
#define GDPY_GC_THRESHOLD	700	/* objects between GC cycles */

/* ---------- gradient-descent tuning ----------------------------------- */

/*
 * The dispatch chain is sorted by observed opcode frequency after
 * GDPY_GD_WARMUP_STEPS steps. This mirrors gradient descent with
 * a learning rate that activates after sufficient sample data.
 */
#define GDPY_GD_WARMUP_STEPS	10000
#define GDPY_GD_SORT_INTERVAL	50000	/* re-sort every N steps */
#define GDPY_GD_NUM_BUCKETS	256	/* one per opcode slot */

/* ---------- target-specific ABI --------------------------------------- */

#if defined(__x86_64__) || defined(_M_X64)
#  define GDPY_ARCH_X86_64	1
#  define GDPY_PTR_SIZE		8
#elif defined(__aarch64__) || defined(_M_ARM64)
#  define GDPY_ARCH_AARCH64	1
#  define GDPY_PTR_SIZE		8
#elif defined(__riscv) && (__riscv_xlen == 64)
#  define GDPY_ARCH_RISCV64	1
#  define GDPY_PTR_SIZE		8
#else
#  error "GDPy: unsupported architecture"
#endif

/* Heteris is RISC-V + AI tiles; detected at runtime via MMIO probe */
#ifndef GDPY_HETERIS_TILECFG_BASE
#  define GDPY_HETERIS_TILECFG_BASE	0x80002000ULL
#  define GDPY_HETERIS_NUM_TILES	16
#endif

/* ---------- forward declarations -------------------------------------- */

struct gdpy_obj;
struct gdpy_vm;
struct gdpy_frame;
struct gdpy_code;
struct gdpy_dict;

#endif /* GDPY_COMMON_H */
