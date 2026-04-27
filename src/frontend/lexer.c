/*
 * lexer.c — Python 3 tokenizer for GDPy.
 *
 * Produces tokens from UTF-8 source text. Handles all Python 3
 * lexical forms including indentation-based INDENT/DEDENT tokens.
 *
 * Reference: https://docs.python.org/3/reference/lexical_analysis.html
 */

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <errno.h>
#include "gdpy/common.h"
#include "gdpy/compiler.h"

/* ---------- keyword table --------------------------------------------- */

struct keyword_entry {
	const char	*word;
	gdpy_tok_t	 tok;
};

static const struct keyword_entry keywords[] = {
	{ "False",	TOK_FALSE    },
	{ "None",	TOK_NONE     },
	{ "True",	TOK_TRUE     },
	{ "and",	TOK_AND      },
	{ "as",		TOK_AS       },
	{ "assert",	TOK_ASSERT   },
	{ "async",	TOK_ASYNC    },
	{ "await",	TOK_AWAIT    },
	{ "break",	TOK_BREAK    },
	{ "class",	TOK_CLASS    },
	{ "continue",	TOK_CONTINUE },
	{ "def",	TOK_DEF      },
	{ "del",	TOK_DEL      },
	{ "elif",	TOK_ELIF     },
	{ "else",	TOK_ELSE     },
	{ "except",	TOK_EXCEPT   },
	{ "finally",	TOK_FINALLY  },
	{ "for",	TOK_FOR      },
	{ "from",	TOK_FROM     },
	{ "global",	TOK_GLOBAL   },
	{ "if",		TOK_IF       },
	{ "import",	TOK_IMPORT   },
	{ "in",		TOK_IN       },
	{ "is",		TOK_IS       },
	{ "lambda",	TOK_LAMBDA   },
	{ "nonlocal",	TOK_NONLOCAL },
	{ "not",	TOK_NOT      },
	{ "or",		TOK_OR       },
	{ "pass",	TOK_PASS     },
	{ "raise",	TOK_RAISE    },
	{ "return",	TOK_RETURN   },
	{ "try",	TOK_TRY      },
	{ "while",	TOK_WHILE    },
	{ "with",	TOK_WITH     },
	{ "yield",	TOK_YIELD    },
	{ NULL, 0 }
};

/* ---------- helpers --------------------------------------------------- */

static int cur(struct gdpy_lexer *lex)
{
	if (lex->pos >= lex->src_len)
		return -1;
	return (unsigned char)lex->src[lex->pos];
}

static int peek_at(struct gdpy_lexer *lex, size_t offset)
{
	size_t p = lex->pos + offset;
	if (p >= lex->src_len)
		return -1;
	return (unsigned char)lex->src[p];
}

static int advance(struct gdpy_lexer *lex)
{
	int c = cur(lex);
	if (c < 0)
		return c;
	if (c == '\n') {
		lex->line++;
		lex->col = 0;
	} else {
		lex->col++;
	}
	lex->pos++;
	return c;
}

static void pending_push(struct gdpy_lexer *lex, struct gdpy_token t)
{
	lex->pending[lex->pending_tail] = t;
	lex->pending_tail = (lex->pending_tail + 1) % 8;
}

static struct gdpy_token pending_pop(struct gdpy_lexer *lex)
{
	struct gdpy_token t = lex->pending[lex->pending_head];
	lex->pending_head = (lex->pending_head + 1) % 8;
	return t;
}

static bool pending_empty(struct gdpy_lexer *lex)
{
	return lex->pending_head == lex->pending_tail;
}

static struct gdpy_token make_tok(struct gdpy_lexer *lex, gdpy_tok_t type,
				  const char *start, size_t len)
{
	struct gdpy_token t;
	memset(&t, 0, sizeof(t));
	t.type  = type;
	t.start = start;
	t.len   = len;
	t.line  = lex->line;
	t.col   = lex->col;
	return t;
}

static struct gdpy_token error_tok(struct gdpy_lexer *lex, const char *msg)
{
	snprintf(lex->errmsg, sizeof(lex->errmsg), "line %d: %s",
		 lex->line, msg);
	return make_tok(lex, TOK_ERROR, lex->src + lex->pos, 0);
}

/* ---------- number parsing -------------------------------------------- */

static struct gdpy_token lex_number(struct gdpy_lexer *lex)
{
	const char *start = lex->src + lex->pos;
	int line = lex->line, col = lex->col;
	bool is_float = false;

	int c = cur(lex);

	/* Check for 0x, 0o, 0b prefixes */
	if (c == '0') {
		int next = peek_at(lex, 1);
		if (next == 'x' || next == 'X') {
			advance(lex); advance(lex);
			size_t digits = 0;
			while (isxdigit(cur(lex)) || cur(lex) == '_') {
				advance(lex);
				if (lex->src[lex->pos-1] != '_')
					digits++;
			}
			if (!digits)
				return error_tok(lex, "invalid hex literal");
			size_t len = (size_t)(lex->src + lex->pos - start);
			struct gdpy_token t = make_tok(lex, TOK_INT, start, len);
			t.line = line; t.col = col;
			/* Parse value */
			char *buf = strndup(start + 2, len - 2);
			/* Remove underscores */
			char *p = buf;
			for (size_t i = 0; buf[i]; i++)
				if (buf[i] != '_')
					*p++ = buf[i];
			*p = '\0';
			t.v.i = (int64_t)strtoll(buf, NULL, 16);
			free(buf);
			return t;
		}
		if (next == 'o' || next == 'O') {
			advance(lex); advance(lex);
			size_t digits = 0;
			while ((cur(lex) >= '0' && cur(lex) <= '7')
			       || cur(lex) == '_') {
				advance(lex);
				if (lex->src[lex->pos-1] != '_')
					digits++;
			}
			if (!digits)
				return error_tok(lex, "invalid octal literal");
			size_t len = (size_t)(lex->src + lex->pos - start);
			struct gdpy_token t = make_tok(lex, TOK_INT, start, len);
			t.line = line; t.col = col;
			char *buf = strndup(start + 2, len - 2);
			char *p = buf;
			for (size_t i = 0; buf[i]; i++)
				if (buf[i] != '_')
					*p++ = buf[i];
			*p = '\0';
			t.v.i = (int64_t)strtoll(buf, NULL, 8);
			free(buf);
			return t;
		}
		if (next == 'b' || next == 'B') {
			advance(lex); advance(lex);
			size_t digits = 0;
			while (cur(lex) == '0' || cur(lex) == '1'
			       || cur(lex) == '_') {
				advance(lex);
				if (lex->src[lex->pos-1] != '_')
					digits++;
			}
			if (!digits)
				return error_tok(lex, "invalid binary literal");
			size_t len = (size_t)(lex->src + lex->pos - start);
			struct gdpy_token t = make_tok(lex, TOK_INT, start, len);
			t.line = line; t.col = col;
			char *buf = strndup(start + 2, len - 2);
			char *p = buf;
			for (size_t i = 0; buf[i]; i++)
				if (buf[i] != '_')
					*p++ = buf[i];
			*p = '\0';
			t.v.i = (int64_t)strtoll(buf, NULL, 2);
			free(buf);
			return t;
		}
	}

	/* Decimal integer or float */
	while (isdigit(cur(lex)) || cur(lex) == '_')
		advance(lex);

	if (cur(lex) == '.') {
		int next = peek_at(lex, 1);
		if (isdigit(next) || next == 'e' || next == 'E'
		    || next == '_' || next == '\0' || !isalpha(next)) {
			is_float = true;
			advance(lex);	/* consume '.' */
			while (isdigit(cur(lex)) || cur(lex) == '_')
				advance(lex);
		}
	}

	if (cur(lex) == 'e' || cur(lex) == 'E') {
		is_float = true;
		advance(lex);
		if (cur(lex) == '+' || cur(lex) == '-')
			advance(lex);
		if (!isdigit(cur(lex)))
			return error_tok(lex, "invalid float literal");
		while (isdigit(cur(lex)) || cur(lex) == '_')
			advance(lex);
	}

	/* Complex suffix */
	bool is_complex = false;
	if (cur(lex) == 'j' || cur(lex) == 'J') {
		is_complex = true;
		advance(lex);
	}

	size_t len = (size_t)(lex->src + lex->pos - start);

	/* Build a clean copy without underscores for strtod/strtoll */
	char *buf = malloc(len + 1);
	char *p = buf;
	for (size_t i = 0; i < len; i++) {
		if (start[i] != '_')
			*p++ = start[i];
	}
	*p = '\0';

	struct gdpy_token t;
	if (is_complex) {
		t = make_tok(lex, TOK_COMPLEX, start, len);
		t.v.f = strtod(buf, NULL);
	} else if (is_float) {
		t = make_tok(lex, TOK_FLOAT, start, len);
		t.v.f = strtod(buf, NULL);
	} else {
		t = make_tok(lex, TOK_INT, start, len);
		t.v.i = (int64_t)strtoll(buf, NULL, 10);
	}
	t.line = line;
	t.col  = col;
	free(buf);
	return t;
}

/* ---------- string parsing -------------------------------------------- */

/* Process escape sequences, writing to buf (which must be pre-allocated) */
static size_t unescape(const char *src, size_t len, char *buf, bool raw)
{
	size_t wi = 0;
	for (size_t i = 0; i < len; ) {
		if (!raw && src[i] == '\\' && i + 1 < len) {
			i++;
			switch (src[i]) {
			case 'n':  buf[wi++] = '\n'; i++; break;
			case 't':  buf[wi++] = '\t'; i++; break;
			case 'r':  buf[wi++] = '\r'; i++; break;
			case '\\': buf[wi++] = '\\'; i++; break;
			case '\'': buf[wi++] = '\''; i++; break;
			case '"':  buf[wi++] = '"';  i++; break;
			case '0':  buf[wi++] = '\0'; i++; break;
			case 'a':  buf[wi++] = '\a'; i++; break;
			case 'b':  buf[wi++] = '\b'; i++; break;
			case 'f':  buf[wi++] = '\f'; i++; break;
			case 'v':  buf[wi++] = '\v'; i++; break;
			case 'x': {
				if (i + 2 < len && isxdigit(src[i+1])
				    && isxdigit(src[i+2])) {
					char hex[3] = { src[i+1], src[i+2], 0 };
					buf[wi++] = (char)strtol(hex, NULL, 16);
					i += 3;
				} else {
					buf[wi++] = '\\';
					buf[wi++] = 'x';
					i++;
				}
				break;
			}
			default:
				buf[wi++] = '\\';
				buf[wi++] = src[i++];
				break;
			}
		} else {
			buf[wi++] = src[i++];
		}
	}
	buf[wi] = '\0';
	return wi;
}

static struct gdpy_token lex_string(struct gdpy_lexer *lex)
{
	const char *start = lex->src + lex->pos;
	int line = lex->line, col = lex->col;

	/* Check prefix: r/b/f/u and combinations */
	bool raw   = false;
	bool bytes  = false;
	bool fstr   = false;

	int c = cur(lex);
	if (c == 'r' || c == 'R') { raw = true;   advance(lex); c = cur(lex); }
	else if (c == 'b' || c == 'B') {
		bytes = true; advance(lex); c = cur(lex);
		if (c == 'r' || c == 'R') { raw = true; advance(lex); c = cur(lex); }
	} else if (c == 'f' || c == 'F') {
		fstr = true;  advance(lex); c = cur(lex);
		if (c == 'r' || c == 'R') { raw = true; advance(lex); c = cur(lex); }
	} else if (c == 'u' || c == 'U') {
		advance(lex); c = cur(lex);
	}

	if (c != '\'' && c != '"')
		return error_tok(lex, "expected string delimiter");

	char quote = (char)c;
	bool triple = false;

	advance(lex);
	if (cur(lex) == quote && peek_at(lex, 1) == quote) {
		triple = true;
		advance(lex);
		advance(lex);
	}

	/* Collect raw string content */
	size_t content_cap = 256;
	char *content = malloc(content_cap);
	size_t content_len = 0;

	for (;;) {
		int ch = cur(lex);
		if (ch < 0) {
			free(content);
			return error_tok(lex, "unterminated string literal");
		}
		if (ch == quote) {
			if (triple) {
				if (peek_at(lex, 1) == quote
				    && peek_at(lex, 2) == quote) {
					advance(lex);
					advance(lex);
					advance(lex);
					break;
				}
			} else {
				advance(lex);
				break;
			}
		}
		if (!triple && ch == '\n') {
			free(content);
			return error_tok(lex, "unterminated string literal");
		}
		if (content_len + 4 >= content_cap) {
			content_cap *= 2;
			content = realloc(content, content_cap);
		}
		/* Keep escape sequences as-is for now; unescape below */
		content[content_len++] = (char)advance(lex);
	}

	/* Unescape */
	char *unescaped = malloc(content_len + 1);
	size_t unesc_len = unescape(content, content_len, unescaped, raw);
	free(content);

	size_t tok_len = (size_t)(lex->src + lex->pos - start);
	gdpy_tok_t tok_type = fstr ? TOK_FSTRING : (bytes ? TOK_BYTES : TOK_STRING);
	struct gdpy_token t = make_tok(lex, tok_type, start, tok_len);
	t.line  = line;
	t.col   = col;
	t.v.s   = unescaped;	/* caller must free */
	return t;
}

/* ---------- indentation ----------------------------------------------- */

static void lex_handle_indent(struct gdpy_lexer *lex,
			       int new_indent)
{
	int cur_indent = lex->indent_stack[lex->indent_depth];

	if (new_indent > cur_indent) {
		/* INDENT */
		if (lex->indent_depth + 1 >= GDPY_MAX_INDENT)
			return;
		lex->indent_depth++;
		lex->indent_stack[lex->indent_depth] = new_indent;
		struct gdpy_token t = make_tok(lex, TOK_INDENT, NULL, 0);
		pending_push(lex, t);
	} else {
		/* One or more DEDENTs */
		while (lex->indent_depth > 0
		       && lex->indent_stack[lex->indent_depth] > new_indent) {
			lex->indent_depth--;
			struct gdpy_token t = make_tok(lex, TOK_DEDENT, NULL, 0);
			pending_push(lex, t);
		}
		if (lex->indent_stack[lex->indent_depth] != new_indent) {
			/* Inconsistent indentation */
			pending_push(lex, error_tok(lex,
				"inconsistent indentation"));
		}
	}
}

/* ---------- main scan ------------------------------------------------- */

void gdpy_lexer_init(struct gdpy_lexer *lex, const char *src, size_t len)
{
	memset(lex, 0, sizeof(*lex));
	lex->src       = src;
	lex->src_len   = len;
	lex->line      = 1;
	lex->col       = 1;
	lex->indent_stack[0] = 0;
	lex->last_type = TOK_NEWLINE;	/* treat start of file as newline */
}

static struct gdpy_token lex_scan(struct gdpy_lexer *lex)
{
	/* Drain pending queue */
	if (!pending_empty(lex)) {
		struct gdpy_token t = pending_pop(lex);
		lex->last_type = t.type;
		return t;
	}

	/* Skip whitespace, comments, and handle indentation */
restart:
	/* Handle newline → check indentation on next line */
	if (lex->last_type == TOK_NEWLINE && lex->paren_depth == 0) {
		/* Count leading spaces/tabs */
		size_t saved_pos = lex->pos;
		int indent = 0;
		while (cur(lex) == ' ' || cur(lex) == '\t') {
			if (cur(lex) == '\t')
				indent = (indent + 8) & ~7;	/* tab stop */
			else
				indent++;
			advance(lex);
		}
		/* Skip blank lines and comment-only lines */
		if (cur(lex) == '\n' || cur(lex) == '\r' || cur(lex) == '#'
		    || cur(lex) < 0) {
			/* don't emit indent tokens for blank lines */
			if (cur(lex) == '#') {
				while (cur(lex) != '\n' && cur(lex) >= 0)
					advance(lex);
			}
			if (cur(lex) == '\n') {
				advance(lex);
			}
			lex->last_type = TOK_NEWLINE;
			/* At EOF, fall through to the EOF handler below
			 * rather than restarting (which would loop forever). */
			if (cur(lex) >= 0)
				goto restart;
		}
		/* Emit INDENT/DEDENT if indentation changed */
		if (indent != lex->indent_stack[lex->indent_depth]) {
			lex_handle_indent(lex, indent);
			if (!pending_empty(lex)) {
				struct gdpy_token t = pending_pop(lex);
				lex->last_type = t.type;
				return t;
			}
		}
		(void)saved_pos;
	} else {
		/* Skip horizontal whitespace */
		while (cur(lex) == ' ' || cur(lex) == '\t'
		       || cur(lex) == '\r')
			advance(lex);
		/* Skip comments */
		if (cur(lex) == '#') {
			while (cur(lex) != '\n' && cur(lex) >= 0)
				advance(lex);
		}
		/* Explicit line continuation */
		if (cur(lex) == '\\') {
			int next = peek_at(lex, 1);
			if (next == '\n') {
				advance(lex);
				advance(lex);
				goto restart;
			}
		}
	}

	if (cur(lex) < 0) {
		/* EOF: emit pending DEDENTs */
		if (lex->indent_depth > 0) {
			lex->indent_depth--;
			struct gdpy_token t = make_tok(lex, TOK_DEDENT, NULL, 0);
			return t;
		}
		return make_tok(lex, TOK_EOF, NULL, 0);
	}

	int c = cur(lex);
	const char *start = lex->src + lex->pos;
	int line = lex->line, col = lex->col;

	/* Newline */
	if (c == '\n') {
		advance(lex);
		if (lex->paren_depth > 0) {
			/* Implicit line continuation inside parens */
			lex->last_type = TOK_NEWLINE;
			goto restart;
		}
		struct gdpy_token t = make_tok(lex, TOK_NEWLINE, start, 1);
		t.line = line; t.col = col;
		lex->last_type = TOK_NEWLINE;
		return t;
	}

	/* Identifiers and keywords */
	if (isalpha(c) || c == '_') {
		/* Check for string prefixes: r, b, f, u, rb, br, fr, rf */
		int next = peek_at(lex, 1);
		bool is_str_prefix = false;
		if ((c == 'r' || c == 'R' || c == 'b' || c == 'B'
		     || c == 'f' || c == 'F' || c == 'u' || c == 'U')
		    && (next == '\'' || next == '"')) {
			is_str_prefix = true;
		}
		if ((c == 'r' || c == 'R') &&
		    (next == 'b' || next == 'B') &&
		    (peek_at(lex, 2) == '\'' || peek_at(lex, 2) == '"')) {
			is_str_prefix = true;
		}
		if ((c == 'b' || c == 'B') &&
		    (next == 'r' || next == 'R') &&
		    (peek_at(lex, 2) == '\'' || peek_at(lex, 2) == '"')) {
			is_str_prefix = true;
		}
		if ((c == 'f' || c == 'F') &&
		    (next == 'r' || next == 'R') &&
		    (peek_at(lex, 2) == '\'' || peek_at(lex, 2) == '"')) {
			is_str_prefix = true;
		}

		if (is_str_prefix) {
			struct gdpy_token t = lex_string(lex);
			t.line = line; t.col = col;
			lex->last_type = t.type;
			return t;
		}

		while (isalnum(cur(lex)) || cur(lex) == '_')
			advance(lex);
		size_t len = (size_t)(lex->src + lex->pos - start);

		/* Check keywords */
		for (int i = 0; keywords[i].word; i++) {
			if (strlen(keywords[i].word) == len
			    && memcmp(keywords[i].word, start, len) == 0) {
				struct gdpy_token t = make_tok(lex,
					keywords[i].tok, start, len);
				t.line = line; t.col = col;
				lex->last_type = t.type;
				return t;
			}
		}
		struct gdpy_token t = make_tok(lex, TOK_NAME, start, len);
		t.line = line; t.col = col;
		lex->last_type = t.type;
		return t;
	}

	/* Numbers */
	if (isdigit(c) || (c == '.' && isdigit(peek_at(lex, 1)))) {
		struct gdpy_token t = lex_number(lex);
		t.line = line; t.col = col;
		lex->last_type = t.type;
		return t;
	}

	/* Strings */
	if (c == '\'' || c == '"') {
		struct gdpy_token t = lex_string(lex);
		t.line = line; t.col = col;
		lex->last_type = t.type;
		return t;
	}

	/* Operators and delimiters */
	advance(lex);
	int next = cur(lex);

#define TOK2(a, b, tok) if (c == a && next == b) { advance(lex); \
	struct gdpy_token t = make_tok(lex, tok, start, 2); \
	t.line = line; t.col = col; lex->last_type = tok; return t; }
#define TOK3(a, b, cc, tok) if (c == a && next == b && peek_at(lex,1) == cc) { \
	advance(lex); advance(lex); \
	struct gdpy_token t = make_tok(lex, tok, start, 3); \
	t.line = line; t.col = col; lex->last_type = tok; return t; }
#define TOK1(a, tok) if (c == a) { \
	struct gdpy_token t = make_tok(lex, tok, start, 1); \
	t.line = line; t.col = col; lex->last_type = tok; return t; }

	/* Ellipsis */
	if (c == '.' && next == '.' && peek_at(lex, 1) == '.') {
		advance(lex); advance(lex);
		struct gdpy_token t = make_tok(lex, TOK_ELLIPSIS, start, 3);
		t.line = line; t.col = col;
		lex->last_type = TOK_ELLIPSIS;
		return t;
	}

	/* Three-char augmented assign */
	TOK3('<', '<', '=', TOK_LSHIFT_EQ)
	TOK3('>', '>', '=', TOK_RSHIFT_EQ)
	TOK3('*', '*', '=', TOK_STARSTAR_EQ)
	TOK3('/', '/', '=', TOK_DSLASH_EQ)

	/* Two-char operators */
	TOK2('*', '*', TOK_STARSTAR)
	TOK2('/', '/', TOK_DSLASH)
	TOK2('<', '<', TOK_LSHIFT)
	TOK2('>', '>', TOK_RSHIFT)
	TOK2('<', '=', TOK_LE)
	TOK2('>', '=', TOK_GE)
	TOK2('=', '=', TOK_EQEQ)
	TOK2('!', '=', TOK_NEQ)
	TOK2(':', '=', TOK_WALRUS)
	TOK2('-', '>', TOK_ARROW)
	TOK2('+', '=', TOK_PLUS_EQ)
	TOK2('-', '=', TOK_MINUS_EQ)
	TOK2('*', '=', TOK_STAR_EQ)
	TOK2('/', '=', TOK_SLASH_EQ)
	TOK2('%', '=', TOK_PERCENT_EQ)
	TOK2('@', '=', TOK_AT_EQ)
	TOK2('&', '=', TOK_AMP_EQ)
	TOK2('|', '=', TOK_PIPE_EQ)
	TOK2('^', '=', TOK_CARET_EQ)

	/* Single-char */
	TOK1('+', TOK_PLUS)
	TOK1('-', TOK_MINUS)
	TOK1('*', TOK_STAR)
	TOK1('/', TOK_SLASH)
	TOK1('%', TOK_PERCENT)
	TOK1('@', TOK_AT)
	TOK1('&', TOK_AMP)
	TOK1('|', TOK_PIPE)
	TOK1('^', TOK_CARET)
	TOK1('~', TOK_TILDE)
	TOK1('<', TOK_LT)
	TOK1('>', TOK_GT)
	TOK1('(', TOK_LPAREN)
	TOK1(')', TOK_RPAREN)
	TOK1('[', TOK_LBRACKET)
	TOK1(']', TOK_RBRACKET)
	TOK1('{', TOK_LBRACE)
	TOK1('}', TOK_RBRACE)
	TOK1(',', TOK_COMMA)
	TOK1(':', TOK_COLON)
	TOK1(';', TOK_SEMICOLON)
	TOK1('.', TOK_DOT)
	TOK1('=', TOK_ASSIGN)

	/* Update paren depth */
	/* (This happens after we return the token below, but we
	 * need to track it for INDENT/DEDENT suppression.) */

	return error_tok(lex, "unexpected character");

#undef TOK1
#undef TOK2
#undef TOK3
}

/* Post-process token: update paren depth */
static struct gdpy_token postprocess(struct gdpy_lexer *lex,
				     struct gdpy_token t)
{
	switch (t.type) {
	case TOK_LPAREN:
	case TOK_LBRACKET:
	case TOK_LBRACE:
		lex->paren_depth++;
		break;
	case TOK_RPAREN:
	case TOK_RBRACKET:
	case TOK_RBRACE:
		if (lex->paren_depth > 0)
			lex->paren_depth--;
		break;
	default:
		break;
	}
	return t;
}

struct gdpy_token gdpy_lexer_next(struct gdpy_lexer *lex)
{
	struct gdpy_token t = lex_scan(lex);
	return postprocess(lex, t);
}

/* One-token peek: scan and push back */
struct gdpy_token gdpy_lexer_peek(struct gdpy_lexer *lex)
{
	struct gdpy_lexer saved = *lex;
	struct gdpy_token t = gdpy_lexer_next(lex);
	*lex = saved;
	/* Restore: can't restore heap-allocated string in token */
	if (t.type == TOK_STRING || t.type == TOK_BYTES)
		free(t.v.s);	/* free the copy; caller uses the re-lexed version */
	return t;
}
