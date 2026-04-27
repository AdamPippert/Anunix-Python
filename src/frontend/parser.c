/*
 * parser.c — Recursive descent parser for Python 3 → GDPy AST.
 *
 * Grammar reference: docs.python.org/3/reference/grammar.html
 * Supports: Python 3.10+ grammar (including match/case as soft keywords).
 *
 * Error recovery is minimal: the first parse error aborts the parse.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "gdpy/common.h"
#include "gdpy/object.h"
#include "gdpy/compiler.h"

/* ---------- AST node allocation --------------------------------------- */

struct ast_node *ast_node_new(ast_kind_t kind, int line, int col)
{
	struct ast_node *n = calloc(1, sizeof(*n));
	if (!n)
		return NULL;
	n->kind = kind;
	n->line = line;
	n->col  = col;
	return n;
}

void ast_node_add_child(struct ast_node *parent, struct ast_node *child)
{
	if (!child)
		return;
	if (parent->nchildren == parent->children_cap) {
		int new_cap = parent->children_cap ? parent->children_cap * 2 : 4;
		parent->children = realloc(parent->children,
					   (size_t)new_cap * sizeof(*parent->children));
		parent->children_cap = new_cap;
	}
	parent->children[parent->nchildren++] = child;
}

void ast_node_free(struct ast_node *node)
{
	if (!node)
		return;
	for (int i = 0; i < node->nchildren; i++)
		ast_node_free(node->children[i]);
	free(node->children);
	free(node->name);
	if (node->const_val)
		GDPY_DECREF(node->const_val);
	free(node);
}

/* ---------- parser helpers -------------------------------------------- */

static void parser_advance(struct gdpy_parser *p)
{
	p->cur  = p->peek;
	p->peek = gdpy_lexer_next(&p->lex);
}

static bool match(struct gdpy_parser *p, gdpy_tok_t type)
{
	if (p->cur.type == type) {
		parser_advance(p);
		return true;
	}
	return false;
}

static bool check(struct gdpy_parser *p, gdpy_tok_t type)
{
	return p->cur.type == type;
}

static bool check2(struct gdpy_parser *p, gdpy_tok_t type)
{
	return p->peek.type == type;
}

static struct gdpy_token consume(struct gdpy_parser *p, gdpy_tok_t type,
				 const char *msg)
{
	if (p->cur.type != type) {
		snprintf(p->errmsg, sizeof(p->errmsg),
			 "line %d: expected %s, got token type %d",
			 p->cur.line, msg, (int)p->cur.type);
		p->error_line = p->cur.line;
		/* Return EOF token as error sentinel */
		return (struct gdpy_token){ .type = TOK_EOF };
	}
	struct gdpy_token t = p->cur;
	parser_advance(p);
	return t;
}

static bool had_error(struct gdpy_parser *p)
{
	return p->errmsg[0] != '\0';
}

#define CHECK_ERROR(p) do { if (had_error(p)) return NULL; } while (0)

static void skip_newlines(struct gdpy_parser *p)
{
	while (check(p, TOK_NEWLINE))
		parser_advance(p);
}

/* ---------- forward declarations ------------------------------------- */

static struct ast_node *parse_stmt(struct gdpy_parser *p);
static struct ast_node *parse_expr(struct gdpy_parser *p);
static struct ast_node *parse_test(struct gdpy_parser *p);
static struct ast_node *parse_atom_expr(struct gdpy_parser *p);
static struct ast_node *parse_or_test(struct gdpy_parser *p);
static struct ast_node *parse_and_test(struct gdpy_parser *p);
static struct ast_node *parse_not_test(struct gdpy_parser *p);
static struct ast_node *parse_comparison(struct gdpy_parser *p);
static struct ast_node *parse_bitor(struct gdpy_parser *p);
static struct ast_node *parse_arith(struct gdpy_parser *p);
static struct ast_node *parse_term(struct gdpy_parser *p);
static struct ast_node *parse_factor(struct gdpy_parser *p);
static struct ast_node *parse_power(struct gdpy_parser *p);
static struct ast_node *parse_atom_expr(struct gdpy_parser *p);
static struct ast_node *parse_atom(struct gdpy_parser *p);
static struct ast_node *parse_funcdef(struct gdpy_parser *p, bool is_async);
static struct ast_node *parse_classdef(struct gdpy_parser *p);
static struct ast_node *parse_suite(struct gdpy_parser *p);
static struct ast_node *parse_arguments(struct gdpy_parser *p);

/* ---------- statement parsing ---------------------------------------- */

static struct ast_node *parse_simple_stmt(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	gdpy_tok_t t = p->cur.type;

	/* pass */
	if (t == TOK_PASS) {
		parser_advance(p);
		return ast_node_new(AST_PASS, line, col);
	}

	/* break / continue */
	if (t == TOK_BREAK) {
		parser_advance(p);
		return ast_node_new(AST_BREAK, line, col);
	}
	if (t == TOK_CONTINUE) {
		parser_advance(p);
		return ast_node_new(AST_CONTINUE, line, col);
	}

	/* return [expr] */
	if (t == TOK_RETURN) {
		parser_advance(p);
		struct ast_node *n = ast_node_new(AST_RETURN, line, col);
		if (!check(p, TOK_NEWLINE) && !check(p, TOK_SEMICOLON)
		    && !check(p, TOK_EOF)) {
			struct ast_node *val = parse_expr(p);
			CHECK_ERROR(p);
			ast_node_add_child(n, val);
		}
		return n;
	}

	/* yield expr */
	if (t == TOK_YIELD) {
		parser_advance(p);
		struct ast_node *n = ast_node_new(AST_YIELD, line, col);
		if (!check(p, TOK_NEWLINE) && !check(p, TOK_SEMICOLON)
		    && !check(p, TOK_EOF)) {
			struct ast_node *val = parse_expr(p);
			CHECK_ERROR(p);
			ast_node_add_child(n, val);
		}
		return n;
	}

	/* raise [expr [from expr]] */
	if (t == TOK_RAISE) {
		parser_advance(p);
		struct ast_node *n = ast_node_new(AST_RAISE, line, col);
		if (!check(p, TOK_NEWLINE) && !check(p, TOK_SEMICOLON)
		    && !check(p, TOK_EOF)) {
			struct ast_node *exc = parse_test(p);
			CHECK_ERROR(p);
			ast_node_add_child(n, exc);
			if (match(p, TOK_FROM)) {
				struct ast_node *cause = parse_test(p);
				CHECK_ERROR(p);
				ast_node_add_child(n, cause);
			}
		}
		return n;
	}

	/* del expr */
	if (t == TOK_DEL) {
		parser_advance(p);
		struct ast_node *n = ast_node_new(AST_DELETE, line, col);
		struct ast_node *target = parse_expr(p);
		CHECK_ERROR(p);
		ast_node_add_child(n, target);
		while (match(p, TOK_COMMA)) {
			if (check(p, TOK_NEWLINE) || check(p, TOK_SEMICOLON))
				break;
			struct ast_node *t2 = parse_expr(p);
			CHECK_ERROR(p);
			ast_node_add_child(n, t2);
		}
		return n;
	}

	/* global / nonlocal */
	if (t == TOK_GLOBAL || t == TOK_NONLOCAL) {
		ast_kind_t kind = (t == TOK_GLOBAL) ? AST_GLOBAL : AST_NONLOCAL;
		parser_advance(p);
		struct ast_node *n = ast_node_new(kind, line, col);
		do {
			struct gdpy_token name = consume(p, TOK_NAME, "identifier");
			if (had_error(p))
				return NULL;
			struct ast_node *id = ast_node_new(AST_NAME, name.line,
							   name.col);
			id->name = strndup(name.start, name.len);
			ast_node_add_child(n, id);
		} while (match(p, TOK_COMMA));
		return n;
	}

	/* import */
	if (t == TOK_IMPORT) {
		parser_advance(p);
		struct ast_node *n = ast_node_new(AST_IMPORT, line, col);
		do {
			struct gdpy_token name = consume(p, TOK_NAME, "module name");
			if (had_error(p))
				return NULL;
			struct ast_node *alias = ast_node_new(AST_ALIAS,
							      name.line, name.col);
			alias->name = strndup(name.start, name.len);
			/* Handle dotted names: a.b.c */
			while (check(p, TOK_DOT) && check2(p, TOK_NAME)) {
				parser_advance(p);
				struct gdpy_token part = p->cur;
				parser_advance(p);
				size_t old_len = strlen(alias->name);
				alias->name = realloc(alias->name,
						      old_len + part.len + 2);
				alias->name[old_len] = '.';
				memcpy(alias->name + old_len + 1,
				       part.start, part.len);
				alias->name[old_len + 1 + part.len] = '\0';
			}
			/* as name */
			if (match(p, TOK_AS)) {
				struct gdpy_token asname = consume(p, TOK_NAME,
								   "name");
				if (had_error(p))
					return NULL;
				struct ast_node *asn = ast_node_new(AST_NAME,
					asname.line, asname.col);
				asn->name = strndup(asname.start, asname.len);
				ast_node_add_child(alias, asn);
			}
			ast_node_add_child(n, alias);
		} while (match(p, TOK_COMMA));
		return n;
	}

	/* from ... import ... */
	if (t == TOK_FROM) {
		parser_advance(p);
		struct ast_node *n = ast_node_new(AST_IMPORT_FROM, line, col);
		/* Collect module name (possibly relative: from . import) */
		size_t dots = 0;
		while (check(p, TOK_DOT) || check(p, TOK_ELLIPSIS)) {
			dots += (p->cur.type == TOK_ELLIPSIS) ? 3 : 1;
			parser_advance(p);
		}
		char *modname = NULL;
		if (check(p, TOK_NAME)) {
			size_t cap = 64;
			modname = malloc(cap);
			size_t mlen = 0;
			/* Add leading dots */
			for (size_t i = 0; i < dots; i++)
				modname[mlen++] = '.';
			while (check(p, TOK_NAME)) {
				struct gdpy_token part = p->cur;
				parser_advance(p);
				while (mlen + part.len + 2 >= cap) {
					cap *= 2;
					modname = realloc(modname, cap);
				}
				memcpy(modname + mlen, part.start, part.len);
				mlen += part.len;
				if (check(p, TOK_DOT) && check2(p, TOK_NAME)) {
					modname[mlen++] = '.';
					parser_advance(p);
				} else break;
			}
			modname[mlen] = '\0';
		}
		n->name = modname;
		consume(p, TOK_IMPORT, "'import'");
		if (had_error(p))
			return NULL;
		if (check(p, TOK_STAR)) {
			parser_advance(p);
			struct ast_node *star = ast_node_new(AST_ALIAS, line, col);
			star->name = strdup("*");
			ast_node_add_child(n, star);
		} else {
			bool parens = match(p, TOK_LPAREN);
			do {
				if (check(p, TOK_RPAREN))
					break;
				struct gdpy_token nm = consume(p, TOK_NAME, "name");
				if (had_error(p))
					return NULL;
				struct ast_node *alias = ast_node_new(AST_ALIAS,
					nm.line, nm.col);
				alias->name = strndup(nm.start, nm.len);
				if (match(p, TOK_AS)) {
					struct gdpy_token asn =
						consume(p, TOK_NAME, "name");
					if (had_error(p))
						return NULL;
					struct ast_node *an = ast_node_new(
						AST_NAME, asn.line, asn.col);
					an->name = strndup(asn.start, asn.len);
					ast_node_add_child(alias, an);
				}
				ast_node_add_child(n, alias);
			} while (match(p, TOK_COMMA));
			if (parens)
				consume(p, TOK_RPAREN, "')'");
		}
		return n;
	}

	/* assert test [, msg] */
	if (t == TOK_ASSERT) {
		parser_advance(p);
		struct ast_node *n = ast_node_new(AST_ASSERT, line, col);
		struct ast_node *cond = parse_test(p);
		CHECK_ERROR(p);
		ast_node_add_child(n, cond);
		if (match(p, TOK_COMMA)) {
			struct ast_node *msg = parse_test(p);
			CHECK_ERROR(p);
			ast_node_add_child(n, msg);
		}
		return n;
	}

	/* Expression statement or assignment */
	struct ast_node *lhs = parse_expr(p);
	CHECK_ERROR(p);

	/* Augmented assignment: +=, -=, etc. */
	gdpy_tok_t op = p->cur.type;
	ast_binop_t aop = AOP_ADD;
	bool is_aug = true;
	switch (op) {
	case TOK_PLUS_EQ:    aop = AOP_ADD;     break;
	case TOK_MINUS_EQ:   aop = AOP_SUB;     break;
	case TOK_STAR_EQ:    aop = AOP_MUL;     break;
	case TOK_SLASH_EQ:   aop = AOP_DIV;     break;
	case TOK_DSLASH_EQ:  aop = AOP_FLOORDIV;break;
	case TOK_PERCENT_EQ: aop = AOP_MOD;     break;
	case TOK_AT_EQ:      aop = AOP_MATMUL;  break;
	case TOK_STARSTAR_EQ:aop = AOP_POW;     break;
	case TOK_AMP_EQ:     aop = AOP_BAND;    break;
	case TOK_PIPE_EQ:    aop = AOP_BOR;     break;
	case TOK_CARET_EQ:   aop = AOP_BXOR;   break;
	case TOK_LSHIFT_EQ:  aop = AOP_LSHIFT;  break;
	case TOK_RSHIFT_EQ:  aop = AOP_RSHIFT;  break;
	default:             is_aug = false;     break;
	}

	if (is_aug) {
		parser_advance(p);
		struct ast_node *rhs = parse_expr(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_AUG_ASSIGN, line, col);
		n->op = (int)aop;
		ast_node_add_child(n, lhs);
		ast_node_add_child(n, rhs);
		return n;
	}

	/* Annotated assignment: name: type [= value] */
	if (check(p, TOK_COLON) && !check2(p, TOK_ASSIGN)) {
		parser_advance(p);	/* consume ':' */
		struct ast_node *annotation = parse_test(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_ANN_ASSIGN, line, col);
		ast_node_add_child(n, lhs);
		ast_node_add_child(n, annotation);
		if (match(p, TOK_ASSIGN)) {
			struct ast_node *val = parse_expr(p);
			CHECK_ERROR(p);
			ast_node_add_child(n, val);
		}
		return n;
	}

	/* Simple assignment: a = b = c */
	if (check(p, TOK_ASSIGN)) {
		struct ast_node *n = ast_node_new(AST_ASSIGN, line, col);
		ast_node_add_child(n, lhs);
		while (match(p, TOK_ASSIGN)) {
			struct ast_node *rhs = parse_expr(p);
			CHECK_ERROR(p);
			ast_node_add_child(n, rhs);
		}
		return n;
	}

	/* Plain expression statement */
	struct ast_node *n = ast_node_new(AST_EXPR_STMT, line, col);
	ast_node_add_child(n, lhs);
	return n;
}

static struct ast_node *parse_suite(struct gdpy_parser *p)
{
	/* suite: ':' (simple_stmt | NEWLINE INDENT stmt+ DEDENT) */
	consume(p, TOK_COLON, "':'");
	if (had_error(p))
		return NULL;

	struct ast_node *suite = ast_node_new(AST_MODULE, p->cur.line,
					      p->cur.col);

	if (check(p, TOK_NEWLINE)) {
		parser_advance(p);
		consume(p, TOK_INDENT, "INDENT");
		if (had_error(p))
			return NULL;
		while (!check(p, TOK_DEDENT) && !check(p, TOK_EOF)) {
			skip_newlines(p);
			if (check(p, TOK_DEDENT))
				break;
			struct ast_node *s = parse_stmt(p);
			if (had_error(p))
				return NULL;
			ast_node_add_child(suite, s);
		}
		consume(p, TOK_DEDENT, "DEDENT");
		if (had_error(p))
			return NULL;
	} else {
		/* Single line: if x: pass */
		struct ast_node *s = parse_simple_stmt(p);
		if (had_error(p))
			return NULL;
		ast_node_add_child(suite, s);
		/* Consume optional semicolons and trailing newline */
		while (match(p, TOK_SEMICOLON)) {
			if (check(p, TOK_NEWLINE) || check(p, TOK_EOF))
				break;
			struct ast_node *s2 = parse_simple_stmt(p);
			if (had_error(p))
				return NULL;
			ast_node_add_child(suite, s2);
		}
		match(p, TOK_NEWLINE);
	}
	return suite;
}

static struct ast_node *parse_if_stmt(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	consume(p, TOK_IF, "'if'");
	if (had_error(p))
		return NULL;

	struct ast_node *node = ast_node_new(AST_IF, line, col);
	struct ast_node *cond = parse_test(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, cond);

	struct ast_node *body = parse_suite(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, body);

	/* elif chains */
	while (check(p, TOK_ELIF)) {
		int eline = p->cur.line, ecol = p->cur.col;
		parser_advance(p);
		struct ast_node *elif_cond = parse_test(p);
		CHECK_ERROR(p);
		struct ast_node *elif_body = parse_suite(p);
		CHECK_ERROR(p);
		/* Wrap as nested if in the else branch */
		struct ast_node *elif_node = ast_node_new(AST_IF, eline, ecol);
		ast_node_add_child(elif_node, elif_cond);
		ast_node_add_child(elif_node, elif_body);
		ast_node_add_child(node, elif_node);
	}

	/* else */
	if (check(p, TOK_ELSE)) {
		parser_advance(p);
		struct ast_node *else_body = parse_suite(p);
		CHECK_ERROR(p);
		ast_node_add_child(node, else_body);
	}
	return node;
}

static struct ast_node *parse_while_stmt(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	consume(p, TOK_WHILE, "'while'");
	if (had_error(p))
		return NULL;

	struct ast_node *node = ast_node_new(AST_WHILE, line, col);
	struct ast_node *cond = parse_test(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, cond);

	struct ast_node *body = parse_suite(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, body);

	if (check(p, TOK_ELSE)) {
		parser_advance(p);
		struct ast_node *else_body = parse_suite(p);
		CHECK_ERROR(p);
		ast_node_add_child(node, else_body);
	}
	return node;
}

/* Parse a for-loop target (name, tuple, subscript) without going through
 * parse_comparison, which would greedily consume 'in' as an operator. */
static struct ast_node *parse_for_target(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	struct ast_node *first = parse_atom_expr(p);
	CHECK_ERROR(p);
	if (!check(p, TOK_COMMA))
		return first;
	struct ast_node *tup = ast_node_new(AST_TUPLE_EXPR, line, col);
	ast_node_add_child(tup, first);
	while (match(p, TOK_COMMA)) {
		if (check(p, TOK_IN) || check(p, TOK_NEWLINE) || check(p, TOK_EOF))
			break;
		struct ast_node *elem = parse_atom_expr(p);
		CHECK_ERROR(p);
		ast_node_add_child(tup, elem);
	}
	return tup;
}

static struct ast_node *parse_for_stmt(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	bool is_async = false;

	if (check(p, TOK_ASYNC)) {
		is_async = true;
		parser_advance(p);
	}
	consume(p, TOK_FOR, "'for'");
	if (had_error(p))
		return NULL;

	struct ast_node *node = ast_node_new(AST_FOR, line, col);
	node->is_async = is_async;

	/* Target: variable or tuple — must not consume 'in' */
	struct ast_node *target = parse_for_target(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, target);

	consume(p, TOK_IN, "'in'");
	if (had_error(p))
		return NULL;

	struct ast_node *iter = parse_expr(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, iter);

	struct ast_node *body = parse_suite(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, body);

	if (check(p, TOK_ELSE)) {
		parser_advance(p);
		struct ast_node *else_body = parse_suite(p);
		CHECK_ERROR(p);
		ast_node_add_child(node, else_body);
	}
	return node;
}

static struct ast_node *parse_try_stmt(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	consume(p, TOK_TRY, "'try'");
	if (had_error(p))
		return NULL;

	struct ast_node *node = ast_node_new(AST_TRY, line, col);

	struct ast_node *body = parse_suite(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, body);

	/* except clauses */
	while (check(p, TOK_EXCEPT)) {
		int eline = p->cur.line, ecol = p->cur.col;
		parser_advance(p);
		struct ast_node *handler = ast_node_new(AST_EXCEPT_HANDLER,
							eline, ecol);
		if (!check(p, TOK_COLON)) {
			struct ast_node *exc_type = parse_test(p);
			CHECK_ERROR(p);
			ast_node_add_child(handler, exc_type);
			if (match(p, TOK_AS)) {
				struct gdpy_token nm = consume(p, TOK_NAME, "name");
				if (had_error(p))
					return NULL;
				struct ast_node *nm_node = ast_node_new(
					AST_NAME, nm.line, nm.col);
				nm_node->name = strndup(nm.start, nm.len);
				ast_node_add_child(handler, nm_node);
			}
		}
		struct ast_node *hbody = parse_suite(p);
		CHECK_ERROR(p);
		ast_node_add_child(handler, hbody);
		ast_node_add_child(node, handler);
	}

	/* else */
	if (check(p, TOK_ELSE)) {
		parser_advance(p);
		struct ast_node *else_body = parse_suite(p);
		CHECK_ERROR(p);
		ast_node_add_child(node, else_body);
	}

	/* finally */
	if (check(p, TOK_FINALLY)) {
		parser_advance(p);
		struct ast_node *fin_body = parse_suite(p);
		CHECK_ERROR(p);
		ast_node_add_child(node, fin_body);
	}

	return node;
}

static struct ast_node *parse_with_stmt(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	bool is_async = false;

	if (check(p, TOK_ASYNC)) {
		is_async = true;
		parser_advance(p);
	}
	consume(p, TOK_WITH, "'with'");
	if (had_error(p))
		return NULL;

	struct ast_node *node = ast_node_new(AST_WITH, line, col);
	node->is_async = is_async;

	do {
		struct ast_node *ctx = parse_test(p);
		CHECK_ERROR(p);
		struct ast_node *wi = ast_node_new(AST_WITHITEM,
						   ctx->line, ctx->col);
		ast_node_add_child(wi, ctx);
		if (match(p, TOK_AS)) {
			struct ast_node *target = parse_expr(p);
			CHECK_ERROR(p);
			ast_node_add_child(wi, target);
		}
		ast_node_add_child(node, wi);
	} while (match(p, TOK_COMMA));

	struct ast_node *body = parse_suite(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, body);
	return node;
}

static struct ast_node *parse_funcdef(struct gdpy_parser *p, bool is_async)
{
	int line = p->cur.line, col = p->cur.col;
	consume(p, TOK_DEF, "'def'");
	if (had_error(p))
		return NULL;

	struct gdpy_token name = consume(p, TOK_NAME, "function name");
	if (had_error(p))
		return NULL;

	struct ast_node *node = ast_node_new(AST_FUNC_DEF, line, col);
	node->name      = strndup(name.start, name.len);
	node->is_async  = is_async;

	/* Arguments */
	consume(p, TOK_LPAREN, "'('");
	if (had_error(p))
		return NULL;

	struct ast_node *args = parse_arguments(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, args);

	consume(p, TOK_RPAREN, "')'");
	if (had_error(p))
		return NULL;

	/* Optional return annotation: -> type */
	if (match(p, TOK_ARROW)) {
		struct ast_node *ret_ann = parse_test(p);
		CHECK_ERROR(p);
		ast_node_add_child(node, ret_ann);
	}

	struct ast_node *body = parse_suite(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, body);

	return node;
}

static struct ast_node *parse_arguments(struct gdpy_parser *p)
{
	struct ast_node *args = ast_node_new(AST_ARGUMENTS, p->cur.line,
					     p->cur.col);
	bool seen_star = false;
	bool seen_default = false;

	while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
		int aline = p->cur.line, acol = p->cur.col;

		/* **kwargs */
		if (check(p, TOK_STARSTAR)) {
			parser_advance(p);
			struct gdpy_token nm = consume(p, TOK_NAME, "parameter name");
			if (had_error(p))
				return NULL;
			struct ast_node *arg = ast_node_new(AST_ARG, aline, acol);
			arg->name = strndup(nm.start, nm.len);
			arg->op   = 2;	/* **kwargs marker */
			ast_node_add_child(args, arg);
			break;
		}

		/* *args or bare * */
		if (check(p, TOK_STAR)) {
			parser_advance(p);
			seen_star = true;
			if (!check(p, TOK_COMMA) && !check(p, TOK_RPAREN)) {
				struct gdpy_token nm = consume(p, TOK_NAME,
							       "parameter name");
				if (had_error(p))
					return NULL;
				struct ast_node *arg = ast_node_new(AST_ARG,
								    aline, acol);
				arg->name = strndup(nm.start, nm.len);
				arg->op   = 1;	/* *args marker */
				/* Optional type annotation */
				if (check(p, TOK_COLON)) {
					parser_advance(p);
					struct ast_node *ann = parse_test(p);
					CHECK_ERROR(p);
					ast_node_add_child(arg, ann);
				}
				ast_node_add_child(args, arg);
			}
			if (check(p, TOK_RPAREN))
				break;
			match(p, TOK_COMMA);
			continue;
		}

		/* Regular positional or keyword parameter */
		struct gdpy_token nm = consume(p, TOK_NAME, "parameter name");
		if (had_error(p))
			return NULL;

		struct ast_node *arg = ast_node_new(AST_ARG, aline, acol);
		arg->name = strndup(nm.start, nm.len);
		arg->op   = seen_star ? 3 : 0;	/* 3=keyword-only */

		/* Type annotation */
		if (check(p, TOK_COLON)) {
			parser_advance(p);
			struct ast_node *ann = parse_test(p);
			CHECK_ERROR(p);
			ast_node_add_child(arg, ann);
		}

		/* Default value */
		if (check(p, TOK_ASSIGN)) {
			parser_advance(p);
			seen_default = true;
			struct ast_node *dflt = parse_test(p);
			CHECK_ERROR(p);
			/* Second child = default (first = annotation or none) */
			if (arg->nchildren == 0) {
				ast_node_add_child(arg, ast_node_new(AST_CONSTANT,
								     aline, acol));
			}
			ast_node_add_child(arg, dflt);
		} else if (seen_default && !seen_star && arg->op == 0) {
			snprintf(p->errmsg, sizeof(p->errmsg),
				 "line %d: non-default after default argument",
				 aline);
			return NULL;
		}

		ast_node_add_child(args, arg);

		if (!match(p, TOK_COMMA))
			break;
	}
	return args;
}

static struct ast_node *parse_classdef(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	consume(p, TOK_CLASS, "'class'");
	if (had_error(p))
		return NULL;

	struct gdpy_token name = consume(p, TOK_NAME, "class name");
	if (had_error(p))
		return NULL;

	struct ast_node *node = ast_node_new(AST_CLASS_DEF, line, col);
	node->name = strndup(name.start, name.len);

	/* Optional base classes */
	if (match(p, TOK_LPAREN)) {
		while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
			struct ast_node *base = parse_test(p);
			CHECK_ERROR(p);
			ast_node_add_child(node, base);
			if (!match(p, TOK_COMMA))
				break;
		}
		consume(p, TOK_RPAREN, "')'");
		if (had_error(p))
			return NULL;
	}

	struct ast_node *body = parse_suite(p);
	CHECK_ERROR(p);
	ast_node_add_child(node, body);
	return node;
}

static struct ast_node *parse_stmt(struct gdpy_parser *p)
{
	skip_newlines(p);
	int line = p->cur.line;
	gdpy_tok_t t = p->cur.type;

	if (t == TOK_IF)       return parse_if_stmt(p);
	if (t == TOK_WHILE)    return parse_while_stmt(p);
	if (t == TOK_FOR)      return parse_for_stmt(p);
	if (t == TOK_TRY)      return parse_try_stmt(p);
	if (t == TOK_WITH)     return parse_with_stmt(p);
	if (t == TOK_DEF)      return parse_funcdef(p, false);
	if (t == TOK_CLASS)    return parse_classdef(p);
	if (t == TOK_ASYNC) {
		parser_advance(p);
		if (check(p, TOK_DEF))
			return parse_funcdef(p, true);
		if (check(p, TOK_FOR))
			return parse_for_stmt(p);
		if (check(p, TOK_WITH))
			return parse_with_stmt(p);
		snprintf(p->errmsg, sizeof(p->errmsg),
			 "line %d: unexpected token after 'async'", line);
		return NULL;
	}
	if (t == TOK_AT) {
		/* Decorator: @expr NEWLINE def/class */
		parser_advance(p);
		struct ast_node *dec = parse_test(p);
		CHECK_ERROR(p);
		match(p, TOK_NEWLINE);
		skip_newlines(p);
		struct ast_node *target;
		if (check(p, TOK_DEF))
			target = parse_funcdef(p, false);
		else if (check(p, TOK_CLASS))
			target = parse_classdef(p);
		else {
			snprintf(p->errmsg, sizeof(p->errmsg),
				 "line %d: decorator must precede def or class",
				 line);
			return NULL;
		}
		CHECK_ERROR(p);
		/* Prepend decorator as first child */
		struct ast_node **new_children = malloc(
			(size_t)(target->nchildren + 1) *
			sizeof(*new_children));
		new_children[0] = dec;
		memcpy(new_children + 1, target->children,
		       (size_t)target->nchildren * sizeof(*new_children));
		free(target->children);
		target->children = new_children;
		target->nchildren++;
		target->children_cap = target->nchildren;
		return target;
	}

	/* Simple statement */
	struct ast_node *n = parse_simple_stmt(p);
	CHECK_ERROR(p);
	/* Consume trailing newline / semicolons */
	while (match(p, TOK_SEMICOLON)) {
		if (check(p, TOK_NEWLINE) || check(p, TOK_EOF))
			break;
		/* Additional statements on same line — wrap in a compound node */
		struct ast_node *s2 = parse_simple_stmt(p);
		if (had_error(p))
			return n;
		/* Create a block to hold multiple statements */
		struct ast_node *block = ast_node_new(AST_MODULE, n->line,
						      n->col);
		ast_node_add_child(block, n);
		ast_node_add_child(block, s2);
		n = block;
	}
	match(p, TOK_NEWLINE);
	return n;
}

/* ---------- expression parsing --------------------------------------- */

/*
 * Expression precedence (low to high):
 *  lambda
 *  if-else (ternary)
 *  or
 *  and
 *  not
 *  comparisons (==, !=, <, >, in, is, ...)
 *  | (bitor)
 *  ^ (bitxor)
 *  & (bitand)
 *  << >>
 *  + -
 *  * / // % @
 *  +x -x ~x (unary)
 *  **
 *  await
 *  x.y  x[y]  x(...)
 *  atom
 */

static struct ast_node *parse_expr(struct gdpy_parser *p)
{
	/* Handle starred expression for unpacking */
	if (check(p, TOK_STAR)) {
		int line = p->cur.line, col = p->cur.col;
		parser_advance(p);
		struct ast_node *val = parse_test(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_STARRED, line, col);
		ast_node_add_child(n, val);
		return n;
	}

	struct ast_node *first = parse_test(p);
	CHECK_ERROR(p);

	/* Tuple: a, b, c */
	if (check(p, TOK_COMMA)) {
		struct ast_node *tup = ast_node_new(AST_TUPLE_EXPR,
						    first->line, first->col);
		ast_node_add_child(tup, first);
		while (match(p, TOK_COMMA)) {
			if (check(p, TOK_NEWLINE) || check(p, TOK_SEMICOLON)
			    || check(p, TOK_EOF) || check(p, TOK_COLON)
			    || check(p, TOK_RPAREN) || check(p, TOK_RBRACKET)
			    || check(p, TOK_RBRACE) || check(p, TOK_ASSIGN)
			    || check(p, TOK_IN))
				break;
			struct ast_node *elem = parse_test(p);
			CHECK_ERROR(p);
			ast_node_add_child(tup, elem);
		}
		return tup;
	}

	return first;
}

static struct ast_node *parse_test(struct gdpy_parser *p)
{
	/* Lambda */
	if (check(p, TOK_LAMBDA)) {
		int line = p->cur.line, col = p->cur.col;
		parser_advance(p);
		struct ast_node *lam = ast_node_new(AST_LAMBDA, line, col);
		if (!check(p, TOK_COLON)) {
			struct ast_node *args = parse_arguments(p);
			CHECK_ERROR(p);
			ast_node_add_child(lam, args);
		}
		consume(p, TOK_COLON, "':'");
		if (had_error(p))
			return NULL;
		struct ast_node *body = parse_test(p);
		CHECK_ERROR(p);
		ast_node_add_child(lam, body);
		return lam;
	}

	struct ast_node *node = parse_or_test(p);
	CHECK_ERROR(p);

	/* Ternary: a if cond else b */
	if (check(p, TOK_IF)) {
		int line = node->line, col = node->col;
		parser_advance(p);
		struct ast_node *cond = parse_or_test(p);
		CHECK_ERROR(p);
		consume(p, TOK_ELSE, "'else'");
		if (had_error(p))
			return NULL;
		struct ast_node *otherwise = parse_test(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_IF_EXP, line, col);
		ast_node_add_child(n, node);	/* value if true */
		ast_node_add_child(n, cond);	/* condition */
		ast_node_add_child(n, otherwise); /* value if false */
		return n;
	}

	/* Walrus: name := expr */
	if (check(p, TOK_WALRUS)) {
		int line = node->line, col = node->col;
		parser_advance(p);
		struct ast_node *val = parse_test(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_NAMED_EXPR, line, col);
		ast_node_add_child(n, node);
		ast_node_add_child(n, val);
		return n;
	}

	return node;
}

static struct ast_node *parse_or_test(struct gdpy_parser *p)
{
	struct ast_node *left = parse_and_test(p);
	CHECK_ERROR(p);

	while (check(p, TOK_OR)) {
		int line = p->cur.line, col = p->cur.col;
		parser_advance(p);
		struct ast_node *right = parse_and_test(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_BOOL_OP, line, col);
		n->op = (int)ABOOL_OR;
		ast_node_add_child(n, left);
		ast_node_add_child(n, right);
		left = n;
	}
	return left;
}

static struct ast_node *parse_and_test(struct gdpy_parser *p)
{
	struct ast_node *left = parse_not_test(p);
	CHECK_ERROR(p);

	while (check(p, TOK_AND)) {
		int line = p->cur.line, col = p->cur.col;
		parser_advance(p);
		struct ast_node *right = parse_not_test(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_BOOL_OP, line, col);
		n->op = (int)ABOOL_AND;
		ast_node_add_child(n, left);
		ast_node_add_child(n, right);
		left = n;
	}
	return left;
}

static struct ast_node *parse_not_test(struct gdpy_parser *p)
{
	if (check(p, TOK_NOT)) {
		int line = p->cur.line, col = p->cur.col;
		parser_advance(p);
		struct ast_node *val = parse_not_test(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_UNARY_OP, line, col);
		n->op = (int)AOP_NOT;
		ast_node_add_child(n, val);
		return n;
	}
	return parse_comparison(p);
}

static struct ast_node *parse_comparison(struct gdpy_parser *p)
{
	struct ast_node *left = parse_bitor(p);
	CHECK_ERROR(p);

	gdpy_tok_t t = p->cur.type;
	ast_cmpop_t cmpop = ACMP_EQ;
	bool is_cmp = false;

	while (true) {
		t = p->cur.type;
		if (t == TOK_EQEQ)         { cmpop = ACMP_EQ;     is_cmp = true; }
		else if (t == TOK_NEQ)     { cmpop = ACMP_NE;     is_cmp = true; }
		else if (t == TOK_LT)      { cmpop = ACMP_LT;     is_cmp = true; }
		else if (t == TOK_LE)      { cmpop = ACMP_LE;     is_cmp = true; }
		else if (t == TOK_GT)      { cmpop = ACMP_GT;     is_cmp = true; }
		else if (t == TOK_GE)      { cmpop = ACMP_GE;     is_cmp = true; }
		else if (t == TOK_IN)      { cmpop = ACMP_IN;     is_cmp = true; }
		else if (t == TOK_IS) {
			parser_advance(p);
			if (check(p, TOK_NOT)) {
				parser_advance(p);
				cmpop = ACMP_IS_NOT;
			} else {
				cmpop = ACMP_IS;
			}
			is_cmp = true;
			goto build_cmp;
		}
		else if (t == TOK_NOT && p->peek.type == TOK_IN) {
			parser_advance(p);
			cmpop = ACMP_NOT_IN;
			is_cmp = true;
		}
		else break;

		parser_advance(p);
build_cmp:;
		int line = p->cur.line, col = p->cur.col;
		struct ast_node *right = parse_bitor(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_COMPARE, line, col);
		n->op = (int)cmpop;
		ast_node_add_child(n, left);
		ast_node_add_child(n, right);
		left = n;
		(void)is_cmp;
	}
	return left;
}

/* Forward declarations for sub-parsers used by PARSE_BINOP */
static struct ast_node *parse_bitxor(struct gdpy_parser *p);
static struct ast_node *parse_bitand(struct gdpy_parser *p);
static struct ast_node *parse_shift(struct gdpy_parser *p);
static struct ast_node *parse_arith(struct gdpy_parser *p);
static struct ast_node *parse_term(struct gdpy_parser *p);
static struct ast_node *parse_factor(struct gdpy_parser *p);

/* Binary expressions using left-recursive descent */
#define PARSE_BINOP(fn, sub, ...) \
static struct ast_node *fn(struct gdpy_parser *p) { \
	struct ast_node *left = sub(p); \
	if (had_error(p)) return NULL; \
	for (;;) { \
		gdpy_tok_t t = p->cur.type; \
		ast_binop_t aop; \
		__VA_ARGS__ \
		else break; \
		int line = p->cur.line, col = p->cur.col; \
		parser_advance(p); \
		struct ast_node *right = sub(p); \
		if (had_error(p)) return NULL; \
		struct ast_node *n = ast_node_new(AST_BIN_OP, line, col); \
		n->op = (int)aop; \
		ast_node_add_child(n, left); \
		ast_node_add_child(n, right); \
		left = n; \
	} \
	return left; \
}

PARSE_BINOP(parse_bitor, parse_bitxor,
	if (t == TOK_PIPE) aop = AOP_BOR;)

static struct ast_node *parse_bitxor(struct gdpy_parser *p)
{
	struct ast_node *left = parse_bitand(p);
	if (had_error(p)) return NULL;
	for (;;) {
		if (!check(p, TOK_CARET)) break;
		int line = p->cur.line, col = p->cur.col;
		parser_advance(p);
		struct ast_node *right = parse_bitand(p);
		if (had_error(p)) return NULL;
		struct ast_node *n = ast_node_new(AST_BIN_OP, line, col);
		n->op = (int)AOP_BXOR;
		ast_node_add_child(n, left);
		ast_node_add_child(n, right);
		left = n;
	}
	return left;
}

static struct ast_node *parse_bitand(struct gdpy_parser *p)
{
	struct ast_node *left = parse_shift(p);
	if (had_error(p)) return NULL;
	for (;;) {
		if (!check(p, TOK_AMP)) break;
		int line = p->cur.line, col = p->cur.col;
		parser_advance(p);
		struct ast_node *right = parse_shift(p);
		if (had_error(p)) return NULL;
		struct ast_node *n = ast_node_new(AST_BIN_OP, line, col);
		n->op = (int)AOP_BAND;
		ast_node_add_child(n, left);
		ast_node_add_child(n, right);
		left = n;
	}
	return left;
}

PARSE_BINOP(parse_shift, parse_arith,
	if (t == TOK_LSHIFT) aop = AOP_LSHIFT;
	else if (t == TOK_RSHIFT) aop = AOP_RSHIFT;)

PARSE_BINOP(parse_arith, parse_term,
	if (t == TOK_PLUS) aop = AOP_ADD;
	else if (t == TOK_MINUS) aop = AOP_SUB;)

PARSE_BINOP(parse_term, parse_factor,
	if (t == TOK_STAR) aop = AOP_MUL;
	else if (t == TOK_SLASH) aop = AOP_DIV;
	else if (t == TOK_DSLASH) aop = AOP_FLOORDIV;
	else if (t == TOK_PERCENT) aop = AOP_MOD;
	else if (t == TOK_AT) aop = AOP_MATMUL;)

static struct ast_node *parse_factor(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	if (check(p, TOK_PLUS)) {
		parser_advance(p);
		struct ast_node *val = parse_factor(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_UNARY_OP, line, col);
		n->op = (int)AOP_POS;
		ast_node_add_child(n, val);
		return n;
	}
	if (check(p, TOK_MINUS)) {
		parser_advance(p);
		struct ast_node *val = parse_factor(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_UNARY_OP, line, col);
		n->op = (int)AOP_NEG;
		ast_node_add_child(n, val);
		return n;
	}
	if (check(p, TOK_TILDE)) {
		parser_advance(p);
		struct ast_node *val = parse_factor(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_UNARY_OP, line, col);
		n->op = (int)AOP_INVERT;
		ast_node_add_child(n, val);
		return n;
	}
	return parse_power(p);
}

static struct ast_node *parse_power(struct gdpy_parser *p)
{
	struct ast_node *base = parse_atom_expr(p);
	CHECK_ERROR(p);
	if (check(p, TOK_STARSTAR)) {
		int line = p->cur.line, col = p->cur.col;
		parser_advance(p);
		struct ast_node *exp = parse_factor(p);
		CHECK_ERROR(p);
		struct ast_node *n = ast_node_new(AST_BIN_OP, line, col);
		n->op = (int)AOP_POW;
		ast_node_add_child(n, base);
		ast_node_add_child(n, exp);
		return n;
	}
	return base;
}

static struct ast_node *parse_atom_expr(struct gdpy_parser *p)
{
	/* await expr */
	bool is_await = false;
	int line = p->cur.line, col = p->cur.col;
	if (check(p, TOK_AWAIT)) {
		is_await = true;
		parser_advance(p);
	}

	struct ast_node *node = parse_atom(p);
	CHECK_ERROR(p);

	if (is_await) {
		struct ast_node *a = ast_node_new(AST_AWAIT, line, col);
		ast_node_add_child(a, node);
		node = a;
	}

	/* Trailers: .attr, [subscript], (call) */
	for (;;) {
		if (check(p, TOK_DOT)) {
			int tline = p->cur.line, tcol = p->cur.col;
			parser_advance(p);
			struct gdpy_token attr = consume(p, TOK_NAME,
							 "attribute name");
			if (had_error(p))
				return NULL;
			struct ast_node *n = ast_node_new(AST_ATTR, tline, tcol);
			n->name = strndup(attr.start, attr.len);
			ast_node_add_child(n, node);
			node = n;
		} else if (check(p, TOK_LBRACKET)) {
			int tline = p->cur.line, tcol = p->cur.col;
			parser_advance(p);
			/* Subscript: could be a slice or expression */
			struct ast_node *idx;
			if (check(p, TOK_COLON)) {
				/* slice starting from 0 */
				parser_advance(p);
				struct ast_node *sl = ast_node_new(AST_SLICE,
								   tline, tcol);
				ast_node_add_child(sl, ast_node_new(
					AST_CONSTANT, tline, tcol));
				if (!check(p, TOK_RBRACKET)
				    && !check(p, TOK_COLON)) {
					struct ast_node *stop = parse_test(p);
					CHECK_ERROR(p);
					ast_node_add_child(sl, stop);
				}
				if (match(p, TOK_COLON)) {
					if (!check(p, TOK_RBRACKET)) {
						struct ast_node *step =
							parse_test(p);
						CHECK_ERROR(p);
						ast_node_add_child(sl, step);
					}
				}
				idx = sl;
			} else {
				idx = parse_test(p);
				CHECK_ERROR(p);
				/* Check for slice a:b:c */
				if (check(p, TOK_COLON)) {
					parser_advance(p);
					struct ast_node *sl = ast_node_new(
						AST_SLICE, tline, tcol);
					ast_node_add_child(sl, idx);
					if (!check(p, TOK_RBRACKET)
					    && !check(p, TOK_COLON)) {
						struct ast_node *stop =
							parse_test(p);
						CHECK_ERROR(p);
						ast_node_add_child(sl, stop);
					}
					if (match(p, TOK_COLON)) {
						if (!check(p, TOK_RBRACKET)) {
							struct ast_node *step =
								parse_test(p);
							CHECK_ERROR(p);
							ast_node_add_child(sl,
								step);
						}
					}
					idx = sl;
				}
			}
			consume(p, TOK_RBRACKET, "']'");
			if (had_error(p))
				return NULL;
			struct ast_node *n = ast_node_new(AST_SUBSCRIPT, tline,
							  tcol);
			ast_node_add_child(n, node);
			ast_node_add_child(n, idx);
			node = n;
		} else if (check(p, TOK_LPAREN)) {
			int tline = p->cur.line, tcol = p->cur.col;
			parser_advance(p);
			struct ast_node *call = ast_node_new(AST_CALL, tline,
							     tcol);
			ast_node_add_child(call, node);
			/* Parse arguments */
			while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
				/* **kwargs */
				if (check(p, TOK_STARSTAR)) {
					parser_advance(p);
					struct ast_node *kw = parse_test(p);
					CHECK_ERROR(p);
					struct ast_node *kn = ast_node_new(
						AST_KEYWORD, kw->line, kw->col);
					kn->op = 2;	/* **kwargs */
					ast_node_add_child(kn, kw);
					ast_node_add_child(call, kn);
				}
				/* *args */
				else if (check(p, TOK_STAR)) {
					parser_advance(p);
					struct ast_node *sa = parse_test(p);
					CHECK_ERROR(p);
					struct ast_node *sn = ast_node_new(
						AST_STARRED, sa->line, sa->col);
					ast_node_add_child(sn, sa);
					ast_node_add_child(call, sn);
				}
				/* keyword arg: name=val */
				else if (check(p, TOK_NAME)
					 && p->peek.type == TOK_ASSIGN) {
					struct gdpy_token kname = p->cur;
					parser_advance(p);
					parser_advance(p);
					struct ast_node *val = parse_test(p);
					CHECK_ERROR(p);
					struct ast_node *kw = ast_node_new(
						AST_KEYWORD, kname.line,
						kname.col);
					kw->name = strndup(kname.start,
							   kname.len);
					ast_node_add_child(kw, val);
					ast_node_add_child(call, kw);
				}
				/* Positional arg */
				else {
					struct ast_node *arg = parse_test(p);
					CHECK_ERROR(p);
					ast_node_add_child(call, arg);
				}
				if (!match(p, TOK_COMMA))
					break;
			}
			consume(p, TOK_RPAREN, "')'");
			if (had_error(p))
				return NULL;
			node = call;
		} else {
			break;
		}
	}
	return node;
}

/* Parse f-string content into AST_JOINSTR / AST_FMTVAL / AST_CONSTANT nodes */
static struct ast_node *parse_fstring_content(struct gdpy_parser *outer_p,
					       const char *content,
					       int line, int col)
{
	struct ast_node *joinstr = ast_node_new(AST_JOINSTR, line, col);
	const char *s = content;

	size_t lit_cap = 256;
	char *lit_buf = malloc(lit_cap);
	size_t lit_len = 0;

	while (*s) {
		if (s[0] == '{' && s[1] == '{') {
			/* Escaped { */
			if (lit_len + 1 >= lit_cap) { lit_cap *= 2; lit_buf = realloc(lit_buf, lit_cap); }
			lit_buf[lit_len++] = '{';
			s += 2;
		} else if (s[0] == '}' && s[1] == '}') {
			/* Escaped } */
			if (lit_len + 1 >= lit_cap) { lit_cap *= 2; lit_buf = realloc(lit_buf, lit_cap); }
			lit_buf[lit_len++] = '}';
			s += 2;
		} else if (s[0] == '{') {
			/* Flush literal part */
			if (lit_len > 0) {
				struct ast_node *lit = ast_node_new(AST_CONSTANT, line, col);
				lit->const_val = gdpy_str_new(lit_buf, lit_len);
				ast_node_add_child(joinstr, lit);
				lit_len = 0;
			}
			/* Find matching closing } (track nesting) */
			const char *expr_start = s + 1;
			int depth = 1;
			const char *e = expr_start;
			while (*e && depth > 0) {
				if (*e == '{') depth++;
				else if (*e == '}') { depth--; if (depth == 0) break; }
				e++;
			}
			size_t expr_len = (size_t)(e - expr_start);

			/* Check for !s / !r / !a conversion at end of expression */
			int conversion = 0;
			if (expr_len >= 2 && expr_start[expr_len - 2] == '!') {
				char cv = expr_start[expr_len - 1];
				if (cv == 's' || cv == 'a') { conversion = 0; expr_len -= 2; }
				else if (cv == 'r') { conversion = 1; expr_len -= 2; }
			}

			/* Parse the embedded expression with a sub-parser */
			char *expr_src = malloc(expr_len + 1);
			memcpy(expr_src, expr_start, expr_len);
			expr_src[expr_len] = '\0';

			struct gdpy_parser sub;
			gdpy_parser_init(&sub, expr_src, expr_len);
			struct ast_node *expr_node = parse_expr(&sub);
			free(expr_src);

			if (!expr_node || had_error(&sub)) {
				snprintf(outer_p->errmsg, sizeof(outer_p->errmsg),
					 "f-string: invalid expression in {}");
				outer_p->error_line = line;
				ast_node_free(joinstr);
				free(lit_buf);
				return NULL;
			}

			struct ast_node *fmtval = ast_node_new(AST_FMTVAL, line, col);
			fmtval->op = conversion;
			ast_node_add_child(fmtval, expr_node);
			ast_node_add_child(joinstr, fmtval);

			s = e + 1; /* skip past '}' */
		} else {
			if (lit_len + 1 >= lit_cap) { lit_cap *= 2; lit_buf = realloc(lit_buf, lit_cap); }
			lit_buf[lit_len++] = *s++;
		}
	}

	/* Flush trailing literal segment */
	if (lit_len > 0) {
		struct ast_node *lit = ast_node_new(AST_CONSTANT, line, col);
		lit->const_val = gdpy_str_new(lit_buf, lit_len);
		ast_node_add_child(joinstr, lit);
	}
	free(lit_buf);

	/* Optimize single-child joinstr */
	if (joinstr->nchildren == 1) {
		struct ast_node *only = joinstr->children[0];
		joinstr->nchildren = 0;
		ast_node_free(joinstr);
		return only;
	}
	/* Empty f-string */
	if (joinstr->nchildren == 0) {
		ast_node_free(joinstr);
		struct ast_node *empty = ast_node_new(AST_CONSTANT, line, col);
		empty->const_val = gdpy_str_new("", 0);
		return empty;
	}
	return joinstr;
}

static struct ast_node *parse_atom(struct gdpy_parser *p)
{
	int line = p->cur.line, col = p->cur.col;
	gdpy_tok_t t = p->cur.type;

	/* Parenthesized expression, tuple, or generator */
	if (t == TOK_LPAREN) {
		parser_advance(p);
		if (check(p, TOK_RPAREN)) {
			parser_advance(p);
			struct ast_node *n = ast_node_new(AST_TUPLE_EXPR, line,
							  col);
			return n;
		}
		struct ast_node *inner = parse_expr(p);
		CHECK_ERROR(p);
		consume(p, TOK_RPAREN, "')'");
		if (had_error(p))
			return NULL;
		return inner;
	}

	/* List literal or list comprehension */
	if (t == TOK_LBRACKET) {
		parser_advance(p);
		struct ast_node *n = ast_node_new(AST_LIST_EXPR, line, col);
		if (!check(p, TOK_RBRACKET)) {
			struct ast_node *first = parse_test(p);
			CHECK_ERROR(p);
			if (check(p, TOK_FOR)) {
				/* List comprehension */
				n->kind = AST_LIST_COMP;
				ast_node_add_child(n, first);
				while (check(p, TOK_FOR)) {
					parser_advance(p);
					struct ast_node *target =
						parse_for_target(p);
					CHECK_ERROR(p);
					consume(p, TOK_IN, "'in'");
					if (had_error(p))
						return NULL;
					struct ast_node *iter =
						parse_or_test(p);
					CHECK_ERROR(p);
					struct ast_node *comp = ast_node_new(
						AST_COMPREHENSION,
						target->line, target->col);
					ast_node_add_child(comp, target);
					ast_node_add_child(comp, iter);
					if (check(p, TOK_IF)) {
						parser_advance(p);
						struct ast_node *cond =
							parse_or_test(p);
						CHECK_ERROR(p);
						ast_node_add_child(comp, cond);
					}
					ast_node_add_child(n, comp);
				}
			} else {
				ast_node_add_child(n, first);
				while (match(p, TOK_COMMA)) {
					if (check(p, TOK_RBRACKET))
						break;
					struct ast_node *elem = parse_test(p);
					CHECK_ERROR(p);
					ast_node_add_child(n, elem);
				}
			}
		}
		consume(p, TOK_RBRACKET, "']'");
		if (had_error(p))
			return NULL;
		return n;
	}

	/* Dict or set literal */
	if (t == TOK_LBRACE) {
		parser_advance(p);
		if (check(p, TOK_RBRACE)) {
			parser_advance(p);
			return ast_node_new(AST_DICT_EXPR, line, col);
		}
		struct ast_node *first = parse_test(p);
		CHECK_ERROR(p);
		if (check(p, TOK_COLON)) {
			/* Dict literal or dict comprehension */
			parser_advance(p);
			struct ast_node *first_val = parse_test(p);
			CHECK_ERROR(p);
			if (check(p, TOK_FOR)) {
				/* Dict comprehension: {key: val for ...} */
				struct ast_node *n = ast_node_new(AST_DICT_COMP, line, col);
				ast_node_add_child(n, first);       /* key expr */
				ast_node_add_child(n, first_val);   /* val expr */
				while (check(p, TOK_FOR)) {
					parser_advance(p);
					struct ast_node *comp = ast_node_new(AST_COMPREHENSION, line, col);
					struct ast_node *tgt = parse_for_target(p);
					CHECK_ERROR(p);
					consume(p, TOK_IN, "'in'");
					if (had_error(p)) return NULL;
					struct ast_node *iter = parse_or_test(p);
					CHECK_ERROR(p);
					ast_node_add_child(comp, tgt);
					ast_node_add_child(comp, iter);
					if (check(p, TOK_IF)) {
						parser_advance(p);
						struct ast_node *cond = parse_or_test(p);
						CHECK_ERROR(p);
						ast_node_add_child(comp, cond);
					}
					ast_node_add_child(n, comp);
				}
				consume(p, TOK_RBRACE, "'}'");
				if (had_error(p)) return NULL;
				return n;
			}
			struct ast_node *n = ast_node_new(AST_DICT_EXPR, line, col);
			ast_node_add_child(n, first);
			ast_node_add_child(n, first_val);
			while (match(p, TOK_COMMA)) {
				if (check(p, TOK_RBRACE))
					break;
				struct ast_node *k = parse_test(p);
				CHECK_ERROR(p);
				consume(p, TOK_COLON, "':'");
				if (had_error(p))
					return NULL;
				struct ast_node *v = parse_test(p);
				CHECK_ERROR(p);
				ast_node_add_child(n, k);
				ast_node_add_child(n, v);
			}
			consume(p, TOK_RBRACE, "'}'");
			if (had_error(p))
				return NULL;
			return n;
		} else if (check(p, TOK_FOR)) {
			/* Set comprehension: {expr for ...} */
			struct ast_node *n = ast_node_new(AST_SET_COMP, line, col);
			ast_node_add_child(n, first);
			while (check(p, TOK_FOR)) {
				parser_advance(p);
				struct ast_node *comp = ast_node_new(AST_COMPREHENSION, line, col);
				struct ast_node *tgt = parse_for_target(p);
				CHECK_ERROR(p);
				consume(p, TOK_IN, "'in'");
				if (had_error(p)) return NULL;
				struct ast_node *iter = parse_or_test(p);
				CHECK_ERROR(p);
				ast_node_add_child(comp, tgt);
				ast_node_add_child(comp, iter);
				if (check(p, TOK_IF)) {
					parser_advance(p);
					struct ast_node *cond = parse_or_test(p);
					CHECK_ERROR(p);
					ast_node_add_child(comp, cond);
				}
				ast_node_add_child(n, comp);
			}
			consume(p, TOK_RBRACE, "'}'");
			if (had_error(p)) return NULL;
			return n;
		} else {
			/* Set literal */
			struct ast_node *n = ast_node_new(AST_SET_EXPR, line,
							  col);
			ast_node_add_child(n, first);
			while (match(p, TOK_COMMA)) {
				if (check(p, TOK_RBRACE))
					break;
				struct ast_node *elem = parse_test(p);
				CHECK_ERROR(p);
				ast_node_add_child(n, elem);
			}
			consume(p, TOK_RBRACE, "'}'");
			if (had_error(p))
				return NULL;
			return n;
		}
	}

	/* Constants */
	if (t == TOK_INT) {
		struct ast_node *n = ast_node_new(AST_CONSTANT, line, col);
		n->const_val = gdpy_int_new(p->cur.v.i);
		parser_advance(p);
		return n;
	}
	if (t == TOK_FLOAT) {
		struct ast_node *n = ast_node_new(AST_CONSTANT, line, col);
		n->const_val = gdpy_float_new(p->cur.v.f);
		parser_advance(p);
		return n;
	}
	if (t == TOK_COMPLEX) {
		struct ast_node *n = ast_node_new(AST_CONSTANT, line, col);
		/* Represent as float for now (imaginary part only) */
		n->const_val = gdpy_float_new(p->cur.v.f);
		parser_advance(p);
		return n;
	}
	if (t == TOK_STRING || t == TOK_BYTES) {
		/* Concatenate adjacent string literals */
		size_t total_cap = 256;
		char *buf = malloc(total_cap);
		size_t total_len = 0;
		bool is_bytes = (t == TOK_BYTES);
		while ((p->cur.type == TOK_STRING || p->cur.type == TOK_BYTES)
		       && p->cur.v.s) {
			size_t slen = strlen(p->cur.v.s);
			while (total_len + slen + 1 >= total_cap) {
				total_cap *= 2;
				buf = realloc(buf, total_cap);
			}
			memcpy(buf + total_len, p->cur.v.s, slen);
			total_len += slen;
			free(p->cur.v.s);
			p->cur.v.s = NULL;
			parser_advance(p);
		}
		buf[total_len] = '\0';
		struct ast_node *n = ast_node_new(AST_CONSTANT, line, col);
		if (is_bytes)
			n->const_val = gdpy_bytes_new((uint8_t *)buf, total_len);
		else
			n->const_val = gdpy_str_new(buf, total_len);
		free(buf);
		return n;
	}
	if (t == TOK_FSTRING) {
		char *content = p->cur.v.s;
		p->cur.v.s = NULL;
		parser_advance(p);
		struct ast_node *n = parse_fstring_content(p, content, line, col);
		free(content);
		return n;
	}
	if (t == TOK_TRUE) {
		struct ast_node *n = ast_node_new(AST_CONSTANT, line, col);
		n->const_val = GDPY_TRUE;
		GDPY_INCREF(GDPY_TRUE);
		parser_advance(p);
		return n;
	}
	if (t == TOK_FALSE) {
		struct ast_node *n = ast_node_new(AST_CONSTANT, line, col);
		n->const_val = GDPY_FALSE;
		GDPY_INCREF(GDPY_FALSE);
		parser_advance(p);
		return n;
	}
	if (t == TOK_NONE) {
		struct ast_node *n = ast_node_new(AST_CONSTANT, line, col);
		n->const_val = GDPY_NONE;
		GDPY_INCREF(GDPY_NONE);
		parser_advance(p);
		return n;
	}
	if (t == TOK_ELLIPSIS) {
		struct ast_node *n = ast_node_new(AST_CONSTANT, line, col);
		n->const_val = GDPY_ELLIPSIS;
		GDPY_INCREF(GDPY_ELLIPSIS);
		parser_advance(p);
		return n;
	}

	/* Name */
	if (t == TOK_NAME) {
		struct ast_node *n = ast_node_new(AST_NAME, line, col);
		n->name = strndup(p->cur.start, p->cur.len);
		parser_advance(p);
		return n;
	}

	snprintf(p->errmsg, sizeof(p->errmsg),
		 "line %d: unexpected token in expression", line);
	return NULL;
}

/* ---------- top-level ------------------------------------------------ */

void gdpy_parser_init(struct gdpy_parser *p, const char *src, size_t len)
{
	memset(p, 0, sizeof(*p));
	gdpy_lexer_init(&p->lex, src, len);
	p->cur  = gdpy_lexer_next(&p->lex);
	p->peek = gdpy_lexer_next(&p->lex);
}

struct ast_node *gdpy_parse_module(struct gdpy_parser *p)
{
	struct ast_node *mod = ast_node_new(AST_MODULE, 1, 1);
	skip_newlines(p);
	while (!check(p, TOK_EOF)) {
		struct ast_node *s = parse_stmt(p);
		if (had_error(p)) {
			ast_node_free(mod);
			return NULL;
		}
		ast_node_add_child(mod, s);
		skip_newlines(p);
	}
	return mod;
}
