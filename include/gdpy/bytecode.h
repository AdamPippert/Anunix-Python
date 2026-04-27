/*
 * bytecode.h — GDPy bytecode instruction set.
 *
 * Each instruction is 5 bytes: 1-byte opcode + 4-byte little-endian
 * argument. Instructions that don't use the argument emit 0x00000000.
 * This fixed-width format lets the dispatch loop advance PC by 5 each
 * step without inspecting the opcode.
 *
 * The opcode values are ordered by expected execution frequency so that
 * the if-chain dispatch (the gradient direction selector) hits the most
 * common cases first. This ordering is the initial "prior" — the gradient
 * descent adaptive sort refines it at runtime from actual profiles.
 *
 * Opcode groups:
 *   0x00-0x0F  Stack and name operations  (highest frequency)
 *   0x10-0x1F  Binary arithmetic
 *   0x20-0x2F  Comparisons
 *   0x30-0x3F  Control flow
 *   0x40-0x4F  Stack manipulation
 *   0x50-0x5F  Function call / return
 *   0x60-0x6F  Object construction
 *   0x70-0x7F  Iteration
 *   0x80-0x8F  Attribute / subscript
 *   0x90-0x9F  Unary operations
 *   0xA0-0xAF  Augmented assignment helpers
 *   0xB0-0xBF  Import
 *   0xC0-0xCF  Exception handling
 *   0xD0-0xDF  Class / closure
 *   0xE0-0xEE  Miscellaneous
 *   0xFF       HALT
 */

#ifndef GDPY_BYTECODE_H
#define GDPY_BYTECODE_H

#include "common.h"

/* ---------- instruction encoding -------------------------------------- */

#define GDPY_INSN_SIZE		5	/* bytes per instruction */
#define GDPY_INSN_ARG(p)	(*(uint32_t *)((p) + 1))	/* little-endian */

/* ---------- stack/name (0x00-0x0F) ------------------------------------ */

#define GDPY_OP_LOAD_FAST	0x00	/* arg: local slot index */
#define GDPY_OP_STORE_FAST	0x01	/* arg: local slot index */
#define GDPY_OP_LOAD_CONST	0x02	/* arg: const pool index */
#define GDPY_OP_LOAD_GLOBAL	0x03	/* arg: name pool index */
#define GDPY_OP_STORE_GLOBAL	0x04	/* arg: name pool index */
#define GDPY_OP_LOAD_NAME	0x05	/* arg: name pool index (local→global) */
#define GDPY_OP_STORE_NAME	0x06	/* arg: name pool index */
#define GDPY_OP_DELETE_NAME	0x07	/* arg: name pool index */
#define GDPY_OP_LOAD_DEREF	0x08	/* arg: cell slot index */
#define GDPY_OP_STORE_DEREF	0x09	/* arg: cell slot index */
#define GDPY_OP_LOAD_CLASSDEREF 0x0A	/* arg: cell slot index */
#define GDPY_OP_COPY_FREE_VARS	0x0B	/* arg: count */
#define GDPY_OP_PUSH_NULL	0x0C	/* no arg: push NULL sentinel */
#define GDPY_OP_LOAD_CLOSURE	0x0D	/* arg: cell slot index, push cell obj */
/* 0x0E-0x0F reserved */

/* ---------- binary arithmetic (0x10-0x1F) ----------------------------- */

#define GDPY_OP_BINARY_ADD	0x10
#define GDPY_OP_BINARY_SUB	0x11
#define GDPY_OP_BINARY_MUL	0x12
#define GDPY_OP_BINARY_DIV	0x13	/* true division */
#define GDPY_OP_BINARY_MOD	0x14
#define GDPY_OP_BINARY_POW	0x15
#define GDPY_OP_BINARY_FLOOR_DIV 0x16
#define GDPY_OP_BINARY_MATMUL	0x17	/* @ operator */
#define GDPY_OP_BINARY_AND	0x18
#define GDPY_OP_BINARY_OR	0x19
#define GDPY_OP_BINARY_XOR	0x1A
#define GDPY_OP_BINARY_LSHIFT	0x1B
#define GDPY_OP_BINARY_RSHIFT	0x1C
/* 0x1D-0x1F reserved */

/* ---------- comparisons (0x20-0x2F) ----------------------------------- */

#define GDPY_OP_COMPARE_EQ	0x20
#define GDPY_OP_COMPARE_NE	0x21
#define GDPY_OP_COMPARE_LT	0x22
#define GDPY_OP_COMPARE_LE	0x23
#define GDPY_OP_COMPARE_GT	0x24
#define GDPY_OP_COMPARE_GE	0x25
#define GDPY_OP_COMPARE_IS	0x26
#define GDPY_OP_COMPARE_IS_NOT	0x27
#define GDPY_OP_COMPARE_IN	0x28
#define GDPY_OP_COMPARE_NOT_IN	0x29
#define GDPY_OP_CONTAINS_OP	0x2A	/* arg: 0=in, 1=not in */
#define GDPY_OP_IS_OP		0x2B	/* arg: 0=is, 1=is not */
/* 0x2C-0x2F reserved */

/* ---------- control flow (0x30-0x3F) ---------------------------------- */

#define GDPY_OP_JUMP_FORWARD	0x30	/* arg: byte offset from next insn */
#define GDPY_OP_JUMP_ABSOLUTE	0x31	/* arg: absolute byte position */
#define GDPY_OP_POP_JUMP_IF_TRUE  0x32	/* arg: target byte pos, pop TOS */
#define GDPY_OP_POP_JUMP_IF_FALSE 0x33	/* arg: target byte pos, pop TOS */
#define GDPY_OP_JUMP_IF_TRUE_OR_POP  0x34 /* arg: target (don't pop if true) */
#define GDPY_OP_JUMP_IF_FALSE_OR_POP 0x35 /* arg: target (don't pop if false) */
#define GDPY_OP_POP_JUMP_IF_NONE     0x36 /* arg: target byte pos */
#define GDPY_OP_POP_JUMP_IF_NOT_NONE 0x37 /* arg: target byte pos */
/* 0x38-0x3F reserved */

/* ---------- stack manipulation (0x40-0x4F) ---------------------------- */

#define GDPY_OP_POP_TOP		0x40
#define GDPY_OP_DUP_TOP		0x41
#define GDPY_OP_DUP_TOP_TWO	0x42
#define GDPY_OP_ROT_TWO		0x43
#define GDPY_OP_ROT_THREE	0x44
#define GDPY_OP_ROT_FOUR	0x45
#define GDPY_OP_ROT_N		0x46	/* arg: N */
#define GDPY_OP_SWAP		0x47	/* arg: delta (swap TOS with TOS[delta]) */
#define GDPY_OP_COPY		0x48	/* arg: delta (copy TOS[delta] to TOS) */
#define GDPY_OP_NOP		0x49
/* 0x4A-0x4F reserved */

/* ---------- function call / return (0x50-0x5F) ------------------------ */

#define GDPY_OP_CALL		0x50	/* arg: argc (positional) */
#define GDPY_OP_CALL_FUNCTION_EX 0x51	/* arg: flags (0=no kwargs, 1=kwargs) */
#define GDPY_OP_CALL_INTRINSIC_1 0x52	/* arg: intrinsic id */
#define GDPY_OP_RETURN_VALUE	0x53
#define GDPY_OP_RETURN_CONST	0x54	/* arg: const index (fast return) */
#define GDPY_OP_YIELD_VALUE	0x55
#define GDPY_OP_YIELD_FROM	0x56
#define GDPY_OP_MAKE_FUNCTION	0x57	/* arg: flags */
#define GDPY_OP_KW_NAMES	0x58	/* arg: const index → tuple of kwarg names */
/* 0x59-0x5F reserved */

/* ---------- object construction (0x60-0x6F) --------------------------- */

#define GDPY_OP_BUILD_LIST	0x60	/* arg: count */
#define GDPY_OP_BUILD_TUPLE	0x61	/* arg: count */
#define GDPY_OP_BUILD_DICT	0x62	/* arg: count (key-value pairs) */
#define GDPY_OP_BUILD_SET	0x63	/* arg: count */
#define GDPY_OP_BUILD_SLICE	0x64	/* arg: 2 or 3 */
#define GDPY_OP_BUILD_STRING	0x65	/* arg: count (join N str from stack) */
#define GDPY_OP_LIST_APPEND	0x66	/* arg: delta to list from TOS */
#define GDPY_OP_SET_ADD		0x67	/* arg: delta to set */
#define GDPY_OP_MAP_ADD		0x68	/* arg: delta to dict */
#define GDPY_OP_LIST_EXTEND	0x69	/* arg: delta to list */
#define GDPY_OP_DICT_UPDATE	0x6A	/* arg: delta to dict */
#define GDPY_OP_DICT_MERGE	0x6B	/* arg: delta to dict */
#define GDPY_OP_SET_UPDATE	0x6C	/* arg: delta to set */
#define GDPY_OP_UNPACK_SEQUENCE	0x6D	/* arg: count */
#define GDPY_OP_UNPACK_EX	0x6E	/* arg: (before) | ((after) << 8) */
/* 0x6F reserved */

/* ---------- iteration (0x70-0x7F) ------------------------------------- */

#define GDPY_OP_GET_ITER	0x70	/* TOS = iter(TOS) */
#define GDPY_OP_FOR_ITER	0x71	/* arg: jump offset if exhausted */
#define GDPY_OP_GET_AWAITABLE	0x72	/* arg: 0=initial, 1=send */
#define GDPY_OP_GET_AITER	0x73
#define GDPY_OP_GET_ANEXT	0x74
#define GDPY_OP_END_ASYNC_FOR	0x75
#define GDPY_OP_BEFORE_ASYNC_WITH 0x76
#define GDPY_OP_SEND		0x77	/* arg: jump if yielded */
/* 0x78-0x7F reserved */

/* ---------- attribute / subscript (0x80-0x8F) ------------------------- */

#define GDPY_OP_LOAD_ATTR	0x80	/* arg: name pool index */
#define GDPY_OP_STORE_ATTR	0x81	/* arg: name pool index */
#define GDPY_OP_DELETE_ATTR	0x82	/* arg: name pool index */
#define GDPY_OP_LOAD_SUBSCR	0x83	/* TOS = TOS1[TOS] */
#define GDPY_OP_STORE_SUBSCR	0x84	/* TOS1[TOS] = TOS2 */
#define GDPY_OP_DELETE_SUBSCR	0x85
#define GDPY_OP_LOAD_METHOD	0x86	/* arg: name pool index */
/* 0x87-0x8F reserved */

/* ---------- unary operations (0x90-0x9F) ------------------------------ */

#define GDPY_OP_UNARY_NEG	0x90
#define GDPY_OP_UNARY_NOT	0x91
#define GDPY_OP_UNARY_INVERT	0x92
#define GDPY_OP_UNARY_POSITIVE	0x93
/* 0x94-0x9F reserved */

/* ---------- import (0xB0-0xBF) ---------------------------------------- */

#define GDPY_OP_IMPORT_NAME	0xB0	/* arg: name pool index */
#define GDPY_OP_IMPORT_FROM	0xB1	/* arg: name pool index */
#define GDPY_OP_IMPORT_STAR	0xB2
/* 0xB3-0xBF reserved */

/* ---------- exception handling (0xC0-0xCF) ---------------------------- */

#define GDPY_OP_PUSH_BLOCK	0xC0	/* arg: handler offset (try) */
#define GDPY_OP_POP_BLOCK	0xC1
#define GDPY_OP_RAISE_VARARGS	0xC2	/* arg: 0, 1, or 2 */
#define GDPY_OP_RERAISE		0xC3	/* arg: 0=reraise, 1=clear lasti */
#define GDPY_OP_PUSH_EXC_INFO	0xC4
#define GDPY_OP_POP_EXC_INFO	0xC5
#define GDPY_OP_SETUP_CLEANUP	0xC6	/* arg: finally handler offset */
#define GDPY_OP_CLEANUP_THROW	0xC7
#define GDPY_OP_CHECK_EXC_MATCH	0xC8	/* TOS = isinstance(exc, TOS1) */
/* 0xC9-0xCF reserved */

/* ---------- class / closure (0xD0-0xDF) ------------------------------- */

#define GDPY_OP_MAKE_CLASS	0xD0	/* arg: flags */
#define GDPY_OP_LOAD_BUILD_CLASS 0xD1
#define GDPY_OP_MAKE_CELL	0xD2	/* arg: local slot */
/* 0xD3-0xDF reserved */

/* ---------- misc (0xE0-0xEE) ------------------------------------------ */

#define GDPY_OP_PRINT_EXPR	0xE0	/* interactive mode expression print */
#define GDPY_OP_FORMAT_VALUE	0xE1	/* arg: flags for f-string formatting */
#define GDPY_OP_MATCH_CLASS	0xE2	/* arg: count */
#define GDPY_OP_MATCH_MAPPING	0xE3
#define GDPY_OP_MATCH_SEQUENCE	0xE4
#define GDPY_OP_MATCH_KEYS	0xE5
#define GDPY_OP_GET_LEN		0xE6	/* push len(TOS) without popping TOS */
#define GDPY_OP_ASSERT_FAIL	0xE7	/* arg: 0=no msg, 1=msg on stack */
#define GDPY_OP_DELETE_FAST	0xE8	/* arg: local slot */
#define GDPY_OP_GLOBAL_DEL	0xE9	/* arg: name pool index */
/* 0xEA-0xEE reserved */

/* ---------- halt -------------------------------------------------------- */

#define GDPY_OP_HALT		0xFF	/* terminate VM */

/* ---------- opcode metadata ------------------------------------------- */

/* Flags for gdpy_opcode_info.flags */
#define GDPY_OP_F_HAS_ARG	0x01	/* instruction uses its 4-byte arg */
#define GDPY_OP_F_BRANCH	0x02	/* instruction may jump */
#define GDPY_OP_F_STACK_PUSH	0x04	/* pushes at least one value */
#define GDPY_OP_F_STACK_POP	0x08	/* pops at least one value */
#define GDPY_OP_F_ENDS_BLOCK	0x10	/* terminates basic block */

struct gdpy_opinfo {
	const char	*name;
	uint8_t		 flags;
	int8_t		 stack_delta;	/* net stack change (negative = consumes) */
};

/* Defined in bytecode.c */
extern const struct gdpy_opinfo gdpy_opinfo_table[256];

/* Helpers */
static inline const char *gdpy_opname(uint8_t op)
{
	return gdpy_opinfo_table[op].name;
}

static inline bool gdpy_op_has_arg(uint8_t op)
{
	return (gdpy_opinfo_table[op].flags & GDPY_OP_F_HAS_ARG) != 0;
}

#endif /* GDPY_BYTECODE_H */
