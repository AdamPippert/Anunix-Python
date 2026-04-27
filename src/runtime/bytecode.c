/*
 * bytecode.c — GDPy opcode metadata table.
 *
 * gdpy_opinfo_table[256] provides name, flags, and net stack delta for
 * every opcode.  Used by the disassembler and the compiler verifier.
 * Undefined slots get zero-initialised (name=NULL, flags=0, delta=0).
 */

#include "gdpy/bytecode.h"

#define HA	GDPY_OP_F_HAS_ARG
#define BR	GDPY_OP_F_BRANCH
#define PU	GDPY_OP_F_STACK_PUSH
#define PO	GDPY_OP_F_STACK_POP
#define EB	GDPY_OP_F_ENDS_BLOCK

#define V	-128	/* stack delta varies with arg */

const struct gdpy_opinfo gdpy_opinfo_table[256] = {
	/* ---- stack / name (0x00-0x0C) -------------------------------------- */
	[0x00] = { "LOAD_FAST",      HA|PU,  +1 },
	[0x01] = { "STORE_FAST",     HA|PO,  -1 },
	[0x02] = { "LOAD_CONST",     HA|PU,  +1 },
	[0x03] = { "LOAD_GLOBAL",    HA|PU,  +1 },
	[0x04] = { "STORE_GLOBAL",   HA|PO,  -1 },
	[0x05] = { "LOAD_NAME",      HA|PU,  +1 },
	[0x06] = { "STORE_NAME",     HA|PO,  -1 },
	[0x07] = { "DELETE_NAME",    HA,      0 },
	[0x08] = { "LOAD_DEREF",     HA|PU,  +1 },
	[0x09] = { "STORE_DEREF",    HA|PO,  -1 },
	[0x0A] = { "LOAD_CLASSDEREF",HA|PU,  +1 },
	[0x0B] = { "COPY_FREE_VARS", HA,      0 },
	[0x0C] = { "PUSH_NULL",      PU,     +1 },

	/* ---- binary arithmetic (0x10-0x1C) --------------------------------- */
	[0x10] = { "BINARY_ADD",      PO,    -1 },
	[0x11] = { "BINARY_SUB",      PO,    -1 },
	[0x12] = { "BINARY_MUL",      PO,    -1 },
	[0x13] = { "BINARY_DIV",      PO,    -1 },
	[0x14] = { "BINARY_MOD",      PO,    -1 },
	[0x15] = { "BINARY_POW",      PO,    -1 },
	[0x16] = { "BINARY_FLOOR_DIV",PO,    -1 },
	[0x17] = { "BINARY_MATMUL",   PO,    -1 },
	[0x18] = { "BINARY_AND",      PO,    -1 },
	[0x19] = { "BINARY_OR",       PO,    -1 },
	[0x1A] = { "BINARY_XOR",      PO,    -1 },
	[0x1B] = { "BINARY_LSHIFT",   PO,    -1 },
	[0x1C] = { "BINARY_RSHIFT",   PO,    -1 },

	/* ---- comparisons (0x20-0x2B) --------------------------------------- */
	[0x20] = { "COMPARE_EQ",      PO,    -1 },
	[0x21] = { "COMPARE_NE",      PO,    -1 },
	[0x22] = { "COMPARE_LT",      PO,    -1 },
	[0x23] = { "COMPARE_LE",      PO,    -1 },
	[0x24] = { "COMPARE_GT",      PO,    -1 },
	[0x25] = { "COMPARE_GE",      PO,    -1 },
	[0x26] = { "COMPARE_IS",      PO,    -1 },
	[0x27] = { "COMPARE_IS_NOT",  PO,    -1 },
	[0x28] = { "COMPARE_IN",      PO,    -1 },
	[0x29] = { "COMPARE_NOT_IN",  PO,    -1 },
	[0x2A] = { "CONTAINS_OP",     HA|PO, -1 },
	[0x2B] = { "IS_OP",           HA|PO, -1 },

	/* ---- control flow (0x30-0x37) -------------------------------------- */
	[0x30] = { "JUMP_FORWARD",         HA|BR|EB,  0 },
	[0x31] = { "JUMP_ABSOLUTE",        HA|BR|EB,  0 },
	[0x32] = { "POP_JUMP_IF_TRUE",     HA|BR|PO, -1 },
	[0x33] = { "POP_JUMP_IF_FALSE",    HA|BR|PO, -1 },
	[0x34] = { "JUMP_IF_TRUE_OR_POP",  HA|BR,     0 },
	[0x35] = { "JUMP_IF_FALSE_OR_POP", HA|BR,     0 },
	[0x36] = { "POP_JUMP_IF_NONE",     HA|BR|PO, -1 },
	[0x37] = { "POP_JUMP_IF_NOT_NONE", HA|BR|PO, -1 },

	/* ---- stack manipulation (0x40-0x49) -------------------------------- */
	[0x40] = { "POP_TOP",     PO,    -1 },
	[0x41] = { "DUP_TOP",     PU,    +1 },
	[0x42] = { "DUP_TOP_TWO", PU,    +2 },
	[0x43] = { "ROT_TWO",     0,      0 },
	[0x44] = { "ROT_THREE",   0,      0 },
	[0x45] = { "ROT_FOUR",    0,      0 },
	[0x46] = { "ROT_N",       HA,     0 },
	[0x47] = { "SWAP",        HA,     0 },
	[0x48] = { "COPY",        HA|PU, +1 },
	[0x49] = { "NOP",         0,      0 },

	/* ---- function call / return (0x50-0x58) ----------------------------- */
	[0x50] = { "CALL",              HA|PO,  V  },
	[0x51] = { "CALL_FUNCTION_EX",  HA|PO,  V  },
	[0x52] = { "CALL_INTRINSIC_1",  HA,     0  },
	[0x53] = { "RETURN_VALUE",      PO|EB, -1  },
	[0x54] = { "RETURN_CONST",      HA|EB,  0  },
	[0x55] = { "YIELD_VALUE",       PO,    -1  },
	[0x56] = { "YIELD_FROM",        PO,    -1  },
	[0x57] = { "MAKE_FUNCTION",     HA|PU,  V  },
	[0x58] = { "KW_NAMES",          HA,     0  },

	/* ---- object construction (0x60-0x6E) ------------------------------- */
	[0x60] = { "BUILD_LIST",       HA|PU,  V  },
	[0x61] = { "BUILD_TUPLE",      HA|PU,  V  },
	[0x62] = { "BUILD_DICT",       HA|PU,  V  },
	[0x63] = { "BUILD_SET",        HA|PU,  V  },
	[0x64] = { "BUILD_SLICE",      HA|PU,  V  },
	[0x65] = { "BUILD_STRING",     HA|PU,  V  },
	[0x66] = { "LIST_APPEND",      HA|PO, -1  },
	[0x67] = { "SET_ADD",          HA|PO, -1  },
	[0x68] = { "MAP_ADD",          HA|PO, -2  },
	[0x69] = { "LIST_EXTEND",      HA|PO, -1  },
	[0x6A] = { "DICT_UPDATE",      HA|PO, -1  },
	[0x6B] = { "DICT_MERGE",       HA|PO, -1  },
	[0x6C] = { "SET_UPDATE",       HA|PO, -1  },
	[0x6D] = { "UNPACK_SEQUENCE",  HA|PO,  V  },
	[0x6E] = { "UNPACK_EX",        HA|PO,  V  },

	/* ---- iteration (0x70-0x77) ----------------------------------------- */
	[0x70] = { "GET_ITER",           PU|PO,  0 },
	[0x71] = { "FOR_ITER",           HA|BR, +1 },
	[0x72] = { "GET_AWAITABLE",      HA,     0 },
	[0x73] = { "GET_AITER",          0,      0 },
	[0x74] = { "GET_ANEXT",          PU,    +1 },
	[0x75] = { "END_ASYNC_FOR",      PO,    -1 },
	[0x76] = { "BEFORE_ASYNC_WITH",  PU,    +1 },
	[0x77] = { "SEND",               HA,     0 },

	/* ---- attribute / subscript (0x80-0x86) ----------------------------- */
	[0x80] = { "LOAD_ATTR",    HA|PU|PO,  0 },
	[0x81] = { "STORE_ATTR",   HA|PO,    -2 },
	[0x82] = { "DELETE_ATTR",  HA|PO,    -1 },
	[0x83] = { "LOAD_SUBSCR",  PU|PO,    -1 },
	[0x84] = { "STORE_SUBSCR", PO,       -3 },
	[0x85] = { "DELETE_SUBSCR",PO,       -2 },
	[0x86] = { "LOAD_METHOD",  HA|PU,    +1 },

	/* ---- unary (0x90-0x93) --------------------------------------------- */
	[0x90] = { "UNARY_NEG",     PU|PO,  0 },
	[0x91] = { "UNARY_NOT",     PU|PO,  0 },
	[0x92] = { "UNARY_INVERT",  PU|PO,  0 },
	[0x93] = { "UNARY_POSITIVE",PU|PO,  0 },

	/* ---- import (0xB0-0xB2) -------------------------------------------- */
	[0xB0] = { "IMPORT_NAME", HA|PU|PO,  0 },
	[0xB1] = { "IMPORT_FROM", HA|PU,    +1 },
	[0xB2] = { "IMPORT_STAR", PO,       -1 },

	/* ---- exception handling (0xC0-0xC8) -------------------------------- */
	[0xC0] = { "PUSH_BLOCK",      HA,     0 },
	[0xC1] = { "POP_BLOCK",       0,      0 },
	[0xC2] = { "RAISE_VARARGS",   HA|EB,  V },
	[0xC3] = { "RERAISE",         HA|EB,  0 },
	[0xC4] = { "PUSH_EXC_INFO",   PU,    +1 },
	[0xC5] = { "POP_EXC_INFO",    PO,    -1 },
	[0xC6] = { "SETUP_CLEANUP",   HA,     0 },
	[0xC7] = { "CLEANUP_THROW",   0,      0 },
	[0xC8] = { "CHECK_EXC_MATCH", PU|PO,  0 },

	/* ---- class / closure (0xD0-0xD2) ----------------------------------- */
	[0xD0] = { "MAKE_CLASS",       HA|PU,  V },
	[0xD1] = { "LOAD_BUILD_CLASS", PU,    +1 },
	[0xD2] = { "MAKE_CELL",        HA,     0 },

	/* ---- misc (0xE0-0xE9) ---------------------------------------------- */
	[0xE0] = { "PRINT_EXPR",     PO,    -1 },
	[0xE1] = { "FORMAT_VALUE",   HA|PU|PO, 0 },
	[0xE2] = { "MATCH_CLASS",    HA|PO, -1 },
	[0xE3] = { "MATCH_MAPPING",  PU,    +1 },
	[0xE4] = { "MATCH_SEQUENCE", PU,    +1 },
	[0xE5] = { "MATCH_KEYS",     PU,    +2 },
	[0xE6] = { "GET_LEN",        PU,    +1 },
	[0xE7] = { "ASSERT_FAIL",    HA|EB,  V },
	[0xE8] = { "DELETE_FAST",    HA,     0 },
	[0xE9] = { "GLOBAL_DEL",     HA,     0 },

	/* ---- halt (0xFF) --------------------------------------------------- */
	[0xFF] = { "HALT", EB, 0 },
};

#undef HA
#undef BR
#undef PU
#undef PO
#undef EB
#undef V
