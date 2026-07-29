/*
 * compiler.h — GDPy front-end: lexer, parser, and AST-to-bytecode compiler.
 *
 * Pipeline: source text → tokens → AST → gdpy_code object.
 *
 * The frontend is architecture-independent. The resulting code object
 * contains GDPy bytecode that runs on all target backends.
 */

#ifndef GDPY_COMPILER_H
#define GDPY_COMPILER_H

#include "common.h"
#include "object.h"

/* ====================================================================
 * Lexer
 * ==================================================================== */

typedef enum {
	/* Literals */
	TOK_INT,	TOK_FLOAT,	TOK_COMPLEX,
	TOK_STRING,	TOK_BYTES,	TOK_FSTRING,

	/* Identifiers / keywords */
	TOK_NAME,
	TOK_FALSE,	TOK_NONE,	TOK_TRUE,
	TOK_AND,	TOK_AS,		TOK_ASSERT,
	TOK_ASYNC,	TOK_AWAIT,	TOK_BREAK,
	TOK_CLASS,	TOK_CONTINUE,	TOK_DEF,
	TOK_DEL,	TOK_ELIF,	TOK_ELSE,
	TOK_EXCEPT,	TOK_FINALLY,	TOK_FOR,
	TOK_FROM,	TOK_GLOBAL,	TOK_IF,
	TOK_IMPORT,	TOK_IN,		TOK_IS,
	TOK_LAMBDA,	TOK_NONLOCAL,	TOK_NOT,
	TOK_OR,		TOK_PASS,	TOK_RAISE,
	TOK_RETURN,	TOK_TRY,	TOK_WHILE,
	TOK_WITH,	TOK_YIELD,
	/* soft keywords (match/case/type treated as NAME until context) */

	/* Operators */
	TOK_PLUS,	TOK_MINUS,	TOK_STAR,	TOK_STARSTAR,
	TOK_SLASH,	TOK_DSLASH,	TOK_PERCENT,	TOK_AT,
	TOK_LSHIFT,	TOK_RSHIFT,	TOK_AMP,	TOK_PIPE,
	TOK_CARET,	TOK_TILDE,
	TOK_LT,		TOK_GT,		TOK_LE,		TOK_GE,
	TOK_EQEQ,	TOK_NEQ,
	TOK_WALRUS,	TOK_ARROW,

	/* Augmented assignment */
	TOK_PLUS_EQ,	TOK_MINUS_EQ,	TOK_STAR_EQ,	TOK_SLASH_EQ,
	TOK_DSLASH_EQ,	TOK_PERCENT_EQ,	TOK_AT_EQ,	TOK_STARSTAR_EQ,
	TOK_AMP_EQ,	TOK_PIPE_EQ,	TOK_CARET_EQ,
	TOK_LSHIFT_EQ,	TOK_RSHIFT_EQ,

	/* Delimiters */
	TOK_LPAREN,	TOK_RPAREN,
	TOK_LBRACKET,	TOK_RBRACKET,
	TOK_LBRACE,	TOK_RBRACE,
	TOK_COMMA,	TOK_COLON,	TOK_SEMICOLON,
	TOK_DOT,	TOK_ELLIPSIS,
	TOK_ASSIGN,

	/* Structural */
	TOK_NEWLINE,
	TOK_INDENT,
	TOK_DEDENT,
	TOK_EOF,
	TOK_ERROR,
} gdpy_tok_t;

struct gdpy_token {
	gdpy_tok_t	type;
	const char	*start;		/* pointer into source text */
	size_t		 len;
	int		 line;
	int		 col;
	union {
		int64_t		i;	/* TOK_INT */
		double		f;	/* TOK_FLOAT */
		char	       *s;	/* TOK_STRING / TOK_BYTES (heap-allocated, unescaped) */
	} v;
};

struct gdpy_lexer {
	const char	*src;
	size_t		 src_len;
	size_t		 pos;
	int		 line;
	int		 col;

	/* Indentation stack */
	int		 indent_stack[GDPY_MAX_INDENT];
	int		 indent_depth;

	/* Pending synthetic tokens (INDENT / DEDENT) */
	struct gdpy_token pending[8];
	int		  pending_head;
	int		  pending_tail;

	/* Paren/bracket/brace nesting depth — suppresses INDENT/DEDENT */
	int		 paren_depth;

	/* Last emitted token (to suppress duplicate NEWLINEs) */
	gdpy_tok_t	 last_type;

	/* Error message (if TOK_ERROR) */
	char		 errmsg[256];
};

void		    gdpy_lexer_init(struct gdpy_lexer *lex,
				    const char *src, size_t len);
struct gdpy_token   gdpy_lexer_next(struct gdpy_lexer *lex);
struct gdpy_token   gdpy_lexer_peek(struct gdpy_lexer *lex);

/* ====================================================================
 * AST
 * ==================================================================== */

typedef enum {
	/* Statements */
	AST_MODULE,		AST_FUNC_DEF,		AST_CLASS_DEF,
	AST_RETURN,		AST_DELETE,		AST_ASSIGN,
	AST_AUG_ASSIGN,		AST_ANN_ASSIGN,		AST_FOR,
	AST_WHILE,		AST_IF,			AST_WITH,
	AST_MATCH,		AST_RAISE,		AST_TRY,
	AST_IMPORT,		AST_IMPORT_FROM,	AST_GLOBAL,
	AST_NONLOCAL,		AST_EXPR_STMT,		AST_PASS,
	AST_BREAK,		AST_CONTINUE,		AST_ASSERT,

	/* Expressions */
	AST_BOOL_OP,		AST_NAMED_EXPR,		AST_BIN_OP,
	AST_UNARY_OP,		AST_LAMBDA,		AST_IF_EXP,
	AST_DICT_EXPR,		AST_SET_EXPR,		AST_LIST_COMP,
	AST_SET_COMP,		AST_DICT_COMP,		AST_GEN_EXP,
	AST_AWAIT,		AST_YIELD,		AST_YIELD_FROM,
	AST_COMPARE,		AST_CALL,		AST_FMTVAL,
	AST_JOINSTR,		AST_ATTR,		AST_SUBSCRIPT,
	AST_STARRED,		AST_NAME,		AST_LIST_EXPR,
	AST_TUPLE_EXPR,		AST_SLICE,		AST_CONSTANT,

	/* Helpers */
	AST_ARGUMENTS,		AST_ARG,		AST_KEYWORD,
	AST_ALIAS,		AST_WITHITEM,		AST_COMPREHENSION,
	AST_EXCEPT_HANDLER,	AST_MATCH_CASE,		AST_PATTERN,
} ast_kind_t;

/* Binary / unary / boolean / comparison operator codes */
typedef enum {
	AOP_ADD, AOP_SUB, AOP_MUL, AOP_DIV, AOP_FLOORDIV,
	AOP_MOD, AOP_POW, AOP_MATMUL,
	AOP_LSHIFT, AOP_RSHIFT, AOP_BAND, AOP_BOR, AOP_BXOR,
} ast_binop_t;

typedef enum {
	AOP_NEG, AOP_POS, AOP_INVERT, AOP_NOT,
} ast_unop_t;

typedef enum {
	ACMP_EQ, ACMP_NE, ACMP_LT, ACMP_LE, ACMP_GT, ACMP_GE,
	ACMP_IS, ACMP_IS_NOT, ACMP_IN, ACMP_NOT_IN,
} ast_cmpop_t;

typedef enum {
	ABOOL_AND, ABOOL_OR,
} ast_boolop_t;

struct ast_node {
	ast_kind_t	kind;
	int		line;
	int		col;

	/* Generic child list */
	struct ast_node **children;
	int		  nchildren;
	int		  children_cap;

	/* Operator codes */
	int		op;		/* ast_binop_t / ast_unop_t / etc. */

	/* Identifier / attribute name */
	char		*name;

	/* For constants */
	struct gdpy_obj	*const_val;

	/* Boolean: is this an async construct? */
	bool		 is_async;
};

struct ast_node *ast_node_new(ast_kind_t kind, int line, int col);
void		 ast_node_add_child(struct ast_node *parent,
				    struct ast_node *child);
void		 ast_node_free(struct ast_node *node);

/* ====================================================================
 * Parser
 * ==================================================================== */

struct gdpy_parser {
	struct gdpy_lexer  lex;
	struct gdpy_token  cur;		/* current token */
	struct gdpy_token  peek;	/* one-token lookahead */
	bool		   at_eof;
	char		   errmsg[512];
	int		   error_line;
};

void		  gdpy_parser_init(struct gdpy_parser *p,
				   const char *src, size_t len);
struct ast_node	 *gdpy_parse_module(struct gdpy_parser *p);

/* ====================================================================
 * Compiler  (AST → gdpy_code)
 * ==================================================================== */

/* One entry per lexically enclosing loop (while/for), pushed on entry
 * and popped once the loop's break targets are known. */
struct gdpy_loop_ctx {
	size_t	 continue_target;	/* absolute bc pos `continue` jumps to */
	size_t	*break_patches;		/* bc positions needing the break target */
	int	 nbreak_patches;
	int	 break_patches_cap;
	bool	 is_for_loop;		/* true: TOS holds a live iterator that
					 * `break` must POP_TOP before jumping,
					 * matching FOR_ITER's own exhaustion path */
};

struct gdpy_compiler {
	struct gdpy_code	*code;		/* code object being built */
	struct gdpy_compiler	*parent;	/* enclosing scope (for closures) */

	/* Bytecode buffer */
	uint8_t			*bytecode;
	size_t			 bc_len;
	size_t			 bc_cap;

	/* Constant pool */
	struct gdpy_obj		**consts;
	int			  nconsts;
	int			  consts_cap;

	/* Name pool */
	char			**names;
	int			  nnames;
	int			  names_cap;

	/* Local variable table */
	char			**varnames;
	int			  nvarnames;
	int			  varnames_cap;

	/* Free/cell variable tables (closures) */
	char			**freevars;
	int			  nfreevars;
	char			**cellvars;
	int			  ncellvars;

	int			  depth;	/* nesting depth */
	bool			  is_class;	/* class body: use STORE/LOAD_NAME */
	char			  errmsg[512];

	/* Loop context stack for break/continue target patching */
	struct gdpy_loop_ctx	 *loop_stack;
	int			  loop_stack_len;
	int			  loop_stack_cap;
};

struct gdpy_code *gdpy_compile(struct ast_node *module_ast,
			       const char *filename);

/* Compile source text directly (convenience) */
struct gdpy_code *gdpy_compile_src(const char *src, size_t len,
				   const char *filename);

/* Disassemble a code object to stdout (for debugging) */
void gdpy_disassemble(struct gdpy_code *code);

#endif /* GDPY_COMPILER_H */
