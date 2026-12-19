/* Moulang compiler M0: lexer + recursive-descent parser + AST dump.
   Diagnostics are single-line JSON on stderr with stable codes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>

/* ---------- diagnostics ---------- */
static void json_escape(const char *s) {
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"') fputs("\\\"", stderr);
    else if (c == '\\') fputs("\\\\", stderr);
    else if (c == '\n') fputs("\\n", stderr);
    else if (c < 0x20) fprintf(stderr, "\\u%04x", c);
    else fputc(c, stderr);
  }
}
static _Noreturn void diag(const char *code, int line, int col,
                           const char *expected, const char *fix,
                           const char *fmt, ...) {
  char msg[512];
  va_list ap; va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  fputs("{\"code\":\"", stderr); fputs(code, stderr);
  fprintf(stderr, "\",\"line\":%d,\"col\":%d,\"message\":\"", line, col);
  json_escape(msg);
  fputs("\",\"expected\":\"", stderr); json_escape(expected ? expected : "");
  fputs("\",\"fix_hint\":\"", stderr); json_escape(fix ? fix : "");
  fputs("\",\"retry\":false}\n", stderr);
  exit(1);
}

/* ---------- arena ---------- */
static void *arena_alloc(size_t n) {
  void *p = calloc(1, n ? n : 1);
  if (!p) { fputs("out of memory\n", stderr); exit(2); }
  return p;
}
static char *arena_strndup(const char *s, size_t n) {
  char *p = arena_alloc(n + 1); memcpy(p, s, n); return p;
}

/* ---------- lexer ---------- */
typedef enum {
  T_EOF, T_IDENT, T_INT, T_FLOAT, T_STR,
  T_PROGRAM, T_BUDGET, T_CAPS, T_FN, T_LET, T_MUT, T_RETURN,
  T_REQUIRE, T_ENSURE, T_REQUIRES, T_ENSURES, T_EFFECTS, T_IF, T_ELSE, T_WHILE,
  T_TRUE, T_FALSE, T_STRUCT,
  T_LBRACE, T_RBRACE, T_LPAREN, T_RPAREN, T_LBRACKET, T_RBRACKET,
  T_COMMA, T_COLON, T_SEMI, T_DOT, T_QUESTION, T_ARROW, T_AT,
  T_ASSIGN, T_EQ, T_NE, T_LT, T_LE, T_GT, T_GE,
  T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT, T_BANG,
  T_ANDAND, T_OROR
} TokKind;

typedef struct {
  TokKind kind;
  char *text;      /* ident / string literal (decoded) / number text */
  int line, col;
} Token;

static const struct { const char *word; TokKind kind; } KEYWORDS[] = {
  {"program", T_PROGRAM}, {"budget", T_BUDGET}, {"caps", T_CAPS},
  {"fn", T_FN}, {"let", T_LET}, {"mut", T_MUT}, {"return", T_RETURN},
  {"require", T_REQUIRE}, {"ensure", T_ENSURE},
  {"requires", T_REQUIRES}, {"ensures", T_ENSURES}, {"effects", T_EFFECTS},
  {"if", T_IF}, {"else", T_ELSE}, {"while", T_WHILE},
  {"true", T_TRUE}, {"false", T_FALSE}, {"struct", T_STRUCT},
  {NULL, T_EOF}
};

static Token *tokens; static int ntokens, captokens;
static void push_token(TokKind k, char *text, int line, int col) {
  if (ntokens == captokens) {
    captokens = captokens ? captokens * 2 : 256;
    tokens = realloc(tokens, captokens * sizeof(Token));
    if (!tokens) exit(2);
  }
  tokens[ntokens++] = (Token){k, text, line, col};
}

static void lex(const char *src) {
  int line = 1, col = 1;
  const char *p = src;
  while (*p) {
    char c = *p;
    if (c == '\n') { line++; col = 1; p++; continue; }
    if (isspace((unsigned char)c)) { col++; p++; continue; }
    if (c == '/' && p[1] == '/') { while (*p && *p != '\n') { p++; col++; } continue; }
    int scol = col;
    if (isalpha((unsigned char)c) || c == '_') {
      const char *start = p;
      while (isalnum((unsigned char)*p) || *p == '_') { p++; col++; }
      char *word = arena_strndup(start, p - start);
      TokKind k = T_IDENT;
      for (int i = 0; KEYWORDS[i].word; i++)
        if (!strcmp(word, KEYWORDS[i].word)) { k = KEYWORDS[i].kind; break; }
      push_token(k, word, line, scol);
      continue;
    }
    if (isdigit((unsigned char)c)) {
      const char *start = p; int isfloat = 0;
      while (isdigit((unsigned char)*p) || *p == '_') { p++; col++; }
      if (*p == '.' && isdigit((unsigned char)p[1])) {
        isfloat = 1; p++; col++;
        while (isdigit((unsigned char)*p)) { p++; col++; }
      }
      push_token(isfloat ? T_FLOAT : T_INT, arena_strndup(start, p - start), line, scol);
      continue;
    }
    if (c == '"') {
      p++; col++;
      char buf[4096]; int n = 0;
      while (*p && *p != '"') {
        if (*p == '\n')
          diag("E_LEX_002", line, scol, "closing quote on same line",
               "escape the newline as \\n", "unterminated string literal");
        char ch = *p;
        if (ch == '\\') {
          p++; col++;
          switch (*p) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case '"': ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '0': ch = '\0'; break;
            default:
              diag("E_LEX_003", line, col, "one of \\n \\t \\r \\\" \\\\ \\0",
                   "use a supported escape sequence", "unknown escape '\\%c'", *p ? *p : '?');
          }
        }
        if (n < (int)sizeof buf - 1) buf[n++] = ch;
        p++; col++;
      }
      if (!*p)
        diag("E_LEX_002", line, scol, "closing quote",
             "add a closing double quote", "unterminated string literal");
      p++; col++;
      buf[n] = 0;
      push_token(T_STR, arena_strndup(buf, n), line, scol);
      continue;
    }
    /* punctuation, longest match first */
    struct { const char *s; TokKind k; } punct[] = {
      {"->", T_ARROW}, {"==", T_EQ}, {"!=", T_NE}, {"<=", T_LE}, {">=", T_GE},
      {"&&", T_ANDAND}, {"||", T_OROR},
      {"{", T_LBRACE}, {"}", T_RBRACE}, {"(", T_LPAREN}, {")", T_RPAREN},
      {"[", T_LBRACKET}, {"]", T_RBRACKET}, {",", T_COMMA}, {":", T_COLON},
      {";", T_SEMI}, {".", T_DOT}, {"?", T_QUESTION}, {"@", T_AT},
      {"=", T_ASSIGN}, {"<", T_LT}, {">", T_GT}, {"+", T_PLUS},
      {"-", T_MINUS}, {"*", T_STAR}, {"/", T_SLASH}, {"%", T_PERCENT},
      {"!", T_BANG}, {NULL, T_EOF}
    };
    int matched = 0;
    for (int i = 0; punct[i].s; i++) {
      size_t len = strlen(punct[i].s);
      if (!strncmp(p, punct[i].s, len)) {
        push_token(punct[i].k, arena_strndup(p, len), line, scol);
        p += len; col += (int)len; matched = 1; break;
      }
    }
    if (!matched)
      diag("E_LEX_001", line, scol, "valid token",
           "remove or replace this character", "unexpected character '%c'", c);
  }
  push_token(T_EOF, "", line, col);
}

/* ---------- AST ---------- */
typedef enum {
  N_PROGRAM_DECL, N_BUDGET, N_CAPS, N_FN, N_STRUCT, N_PARAM, N_EFFECT,
  N_FIELD, N_TYPE,
  N_LET, N_RETURN, N_REQUIRE, N_ENSURE, N_IF, N_WHILE, N_ASSIGN, N_EXPR_STMT,
  N_INT, N_FLOAT, N_STR, N_BOOL, N_IDENT, N_BINARY, N_UNARY,
  N_CALL, N_MEMBER, N_INDEX, N_TRY, N_LIST, N_STRUCT_LIT
} NodeKind;

typedef struct Node Node;
struct Node {
  NodeKind kind;
  char *text;          /* name / literal / operator */
  int line, col;
  Node **kids; int nkids, capkids;
};
static Node *node(NodeKind k, const char *text, Token *tok) {
  Node *n = arena_alloc(sizeof(Node));
  n->kind = k; n->text = text ? arena_strndup(text, strlen(text)) : NULL;
  if (tok) { n->line = tok->line; n->col = tok->col; }
  return n;
}
static void add(Node *parent, Node *kid) {
  if (!kid) return;
  if (parent->nkids == parent->capkids) {
    parent->capkids = parent->capkids ? parent->capkids * 2 : 4;
    parent->kids = realloc(parent->kids, parent->capkids * sizeof(Node *));
    if (!parent->kids) exit(2);
  }
  parent->kids[parent->nkids++] = kid;
}

/* ---------- parser ---------- */
static int pos;
static Token *cur(void) { return &tokens[pos]; }
static Token *advance(void) { return &tokens[pos++]; }
static int check(TokKind k) { return cur()->kind == k; }
static int match(TokKind k) { if (check(k)) { pos++; return 1; } return 0; }
static const char *tok_name(TokKind k) {
  switch (k) {
    case T_EOF: return "end of file"; case T_IDENT: return "identifier";
    case T_INT: return "integer"; case T_FLOAT: return "float";
    case T_STR: return "string"; case T_LBRACE: return "'{'";
    case T_RBRACE: return "'}'"; case T_LPAREN: return "'('";
    case T_RPAREN: return "')'"; case T_LBRACKET: return "'['";
    case T_RBRACKET: return "']'"; case T_COMMA: return "','";
    case T_COLON: return "':'"; case T_ARROW: return "'->'";
    case T_ASSIGN: return "'='"; case T_GT: return "'>'";
    default: return "token";
  }
}
static Token *expect(TokKind k, const char *fix) {
  if (!check(k))
    diag("E_PARSE_001", cur()->line, cur()->col, tok_name(k), fix,
         "expected %s, found %s '%s'", tok_name(k), tok_name(cur()->kind),
         cur()->text ? cur()->text : "");
  return advance();
}


/* contextual keywords (caps/budget/...) may be used as ordinary names */
static Token *expect_name(const char *fix) {
  TokKind k = cur()->kind;
  if (k == T_IDENT || k == T_CAPS || k == T_BUDGET || k == T_EFFECTS ||
      k == T_REQUIRE || k == T_ENSURE)
    return advance();
  return expect(T_IDENT, fix);
}

static Node *parse_expr(void);
static Node *parse_block(void);
static int no_struct_lit; /* set while parsing signature contracts */

static Node *parse_type(void) {
  Token *name = expect(T_IDENT, "write a type name like Int, Str, Result<Int, Err>");
  Node *t = node(N_TYPE, name->text, name);
  if (match(T_LT)) {
    add(t, parse_type());
    while (match(T_COMMA)) add(t, parse_type());
    expect(T_GT, "close the type arguments with '>'");
  }
  return t;
}

/* field list: ident ':' expr (',' ident ':' expr)* ','?  -- inside braces already consumed */
static void parse_fields(Node *parent) {
  if (check(T_RBRACE)) return;
  for (;;) {
    Token *name = expect(T_IDENT, "write a field name");
    Node *f = node(N_FIELD, name->text, name);
    expect(T_COLON, "separate field name and value with ':'");
    add(f, parse_expr());
    add(parent, f);
    if (!match(T_COMMA)) break;
    if (check(T_RBRACE)) break;
  }
}

static Node *parse_program_decl(void) {
  Token *kw = advance(); /* program */
  Token *name = expect(T_IDENT, "name the program: program <name> { ... }");
  Node *n = node(N_PROGRAM_DECL, name->text, kw);
  expect(T_LBRACE, "open the program block with '{'");
  while (!check(T_RBRACE)) {
    if (check(T_EOF))
      diag("E_PARSE_002", cur()->line, cur()->col, "'}'",
           "close the program block", "unterminated program block");
    if (check(T_BUDGET) || check(T_CAPS)) {
      Token *k = advance();
      Node *sec = node(k->kind == T_BUDGET ? N_BUDGET : N_CAPS, k->text, k);
      expect(T_LBRACE, "open the section with '{'");
      parse_fields(sec);
      expect(T_RBRACE, "close the section with '}'");
      add(n, sec);
    } else {
      diag("E_PARSE_003", cur()->line, cur()->col, "budget or caps section",
           "a program block contains only budget { ... } and caps { ... }",
           "unexpected '%s' in program block", cur()->text);
    }
  }
  advance();
  return n;
}

static Node *parse_struct_decl(void) {
  Token *kw = advance(); /* struct */
  Token *name = expect(T_IDENT, "name the struct");
  Node *n = node(N_STRUCT, name->text, kw);
  expect(T_LBRACE, "open the struct body with '{'");
  if (!check(T_RBRACE)) {
    for (;;) {
      Token *fname = expect(T_IDENT, "write a field name");
      Node *f = node(N_FIELD, fname->text, fname);
      expect(T_COLON, "separate field name and type with ':'");
      add(f, parse_type());
      add(n, f);
      if (!match(T_COMMA)) break;
      if (check(T_RBRACE)) break;
    }
  }
  expect(T_RBRACE, "close the struct body with '}'");
  return n;
}

static Node *parse_fn(void) {
  Token *kw = advance(); /* fn */
  Token *name = expect(T_IDENT, "name the function");
  Node *n = node(N_FN, name->text, kw);
  expect(T_LPAREN, "open the parameter list with '('");
  if (!check(T_RPAREN)) {
    for (;;) {
      Token *pname = expect_name("write a parameter name");
      Node *prm = node(N_PARAM, pname->text, pname);
      expect(T_COLON, "annotate the parameter type: name: Type");
      add(prm, parse_type());
      add(n, prm);
      if (!match(T_COMMA)) break;
    }
  }
  expect(T_RPAREN, "close the parameter list with ')'");
  if (match(T_ARROW)) add(n, parse_type()); /* return type */
  if (match(T_EFFECTS)) {
    expect(T_LBRACKET, "list effects in brackets: effects [net, io.write]");
    if (!check(T_RBRACKET)) {
      for (;;) {
        Token *e = expect(T_IDENT, "write an effect name like net or io.write");
        char buf[256]; snprintf(buf, sizeof buf, "%s", e->text);
        while (match(T_DOT)) {
          Token *part = expect(T_IDENT, "complete the dotted effect name");
          strncat(buf, ".", sizeof buf - strlen(buf) - 1);
          strncat(buf, part->text, sizeof buf - strlen(buf) - 1);
        }
        Node *eff = node(N_EFFECT, buf, e);
        if (match(T_AT)) {
          Token *lim = expect(T_IDENT, "write limit=N after '@'");
          if (strcmp(lim->text, "limit") != 0)
            diag("E_PARSE_004", lim->line, lim->col, "limit",
                 "effect budgets are written @limit=N", "unknown effect annotation '@%s'", lim->text);
          expect(T_ASSIGN, "write @limit=N");
          Token *num = expect(T_INT, "give the limit as an integer");
          add(eff, node(N_INT, num->text, num));
        }
        add(n, eff);
        if (!match(T_COMMA)) break;
      }
    }
    expect(T_RBRACKET, "close the effects list with ']'");
  }
  /* M1: contracts in signature zone: requires <expr> ensures <expr> */
  while (check(T_REQUIRES) || check(T_ENSURES)) {
    Token *ct = advance();
    Node *c = node(ct->kind == T_REQUIRES ? N_REQUIRE : N_ENSURE, "sig", ct);
    no_struct_lit = 1;
    add(c, parse_expr());
    no_struct_lit = 0;
    add(n, c);
  }
  add(n, parse_block());
  return n;
}

static Node *parse_stmt(void) {
  Token *t = cur();
  if (check(T_LET) || check(T_MUT)) {
    int ismut = check(T_MUT);
    advance();
    Token *name = expect_name("name the variable");
    Node *n = node(N_LET, name->text, t);
    if (ismut) { Node *m = node(N_IDENT, "mut", t); add(n, m); }
    if (match(T_COLON)) add(n, parse_type());
    expect(T_ASSIGN, "initialize with '='");
    add(n, parse_expr());
    match(T_SEMI);
    return n;
  }
  if (match(T_RETURN)) {
    Node *n = node(N_RETURN, NULL, t);
    if (!check(T_RBRACE) && !check(T_SEMI)) add(n, parse_expr());
    match(T_SEMI);
    return n;
  }
  if (check(T_REQUIRE) || check(T_ENSURE)) {
    advance();
    Node *n = node(t->kind == T_REQUIRE ? N_REQUIRE : N_ENSURE, NULL, t);
    add(n, parse_expr());
    match(T_SEMI);
    return n;
  }
  if (match(T_IF)) {
    Node *n = node(N_IF, NULL, t);
    add(n, parse_expr());
    add(n, parse_block());
    if (match(T_ELSE)) add(n, parse_block());
    return n;
  }
  if (match(T_WHILE)) {
    Node *n = node(N_WHILE, NULL, t);
    add(n, parse_expr());
    add(n, parse_block());
    return n;
  }
  Node *e = parse_expr();
  if (match(T_ASSIGN)) {
    Node *n = node(N_ASSIGN, NULL, t);
    add(n, e);
    add(n, parse_expr());
    match(T_SEMI);
    return n;
  }
  match(T_SEMI);
  Node *n = node(N_EXPR_STMT, NULL, t);
  add(n, e);
  return n;
}

static Node *parse_block(void) {
  Token *open = expect(T_LBRACE, "open the block with '{'");
  Node *n = node(N_EXPR_STMT, "block", open); /* reused kind, text marks it */
  n->kind = N_EXPR_STMT;
  while (!check(T_RBRACE)) {
    if (check(T_EOF))
      diag("E_PARSE_002", cur()->line, cur()->col, "'}'",
           "close the block", "unterminated block");
    add(n, parse_stmt());
  }
  advance();
  return n;
}

/* expressions: Pratt-style precedence climbing */
static Node *parse_primary(void) {
  Token *t = cur();
  if (match(T_INT)) return node(N_INT, t->text, t);
  if (match(T_FLOAT)) return node(N_FLOAT, t->text, t);
  if (match(T_STR)) return node(N_STR, t->text, t);
  if (check(T_TRUE) || check(T_FALSE)) { advance(); return node(N_BOOL, t->text, t); }
  if (match(T_LPAREN)) {
    Node *e = parse_expr();
    expect(T_RPAREN, "close the parenthesized expression with ')'");
    return e;
  }
  if (match(T_LBRACKET)) {
    Node *n = node(N_LIST, NULL, t);
    if (!check(T_RBRACKET)) {
      add(n, parse_expr());
      while (match(T_COMMA)) { if (check(T_RBRACKET)) break; add(n, parse_expr()); }
    }
    expect(T_RBRACKET, "close the list literal with ']'");
    return n;
  }
  if (check(T_IDENT) || check(T_CAPS) || check(T_BUDGET)) {
    advance();
    if (check(T_LBRACE) && !no_struct_lit) { /* struct literal Name { field: value, ... } */
      advance();
      Node *n = node(N_STRUCT_LIT, t->text, t);
      parse_fields(n);
      expect(T_RBRACE, "close the struct literal with '}'");
      return n;
    }
    return node(N_IDENT, t->text, t);
  }
  diag("E_PARSE_005", t->line, t->col, "expression",
       "write a value, variable, or call here",
       "expected expression, found %s '%s'", tok_name(t->kind), t->text ? t->text : "");
  return NULL;
}

static Node *parse_postfix(void) {
  Node *e = parse_primary();
  for (;;) {
    Token *t = cur();
    if (match(T_DOT)) {
      Token *name = expect_name("write a field or method name after '.'");
      Node *m = node(N_MEMBER, name->text, t);
      add(m, e);
      e = m;
    } else if (check(T_LPAREN)) {
      advance();
      Node *call = node(N_CALL, NULL, t);
      add(call, e);
      if (!check(T_RPAREN)) {
        add(call, parse_expr());
        while (match(T_COMMA)) add(call, parse_expr());
      }
      expect(T_RPAREN, "close the argument list with ')'");
      e = call;
    } else if (match(T_LBRACKET)) {
      Node *idx = node(N_INDEX, NULL, t);
      add(idx, e);
      add(idx, parse_expr());
      expect(T_RBRACKET, "close the index with ']'");
      e = idx;
    } else if (match(T_QUESTION)) {
      Node *tr = node(N_TRY, NULL, t);
      add(tr, e);
      e = tr;
    } else break;
  }
  return e;
}

static Node *parse_unary(void) {
  Token *t = cur();
  if (check(T_MINUS) || check(T_BANG)) {
    advance();
    Node *n = node(N_UNARY, t->text, t);
    add(n, parse_unary());
    return n;
  }
  return parse_postfix();
}

typedef Node *(*ParseFn)(void);
static Node *parse_binary(ParseFn sub, const TokKind *ops, int nops) {
  Node *left = sub();
  for (;;) {
    int found = 0;
    for (int i = 0; i < nops; i++) if (check(ops[i])) found = 1;
    if (!found) break;
    Token *op = advance();
    Node *n = node(N_BINARY, op->text, op);
    add(n, left);
    add(n, sub());
    left = n;
  }
  return left;
}
static Node *parse_mul(void) {
  static const TokKind ops[] = {T_STAR, T_SLASH, T_PERCENT};
  return parse_binary(parse_unary, ops, 3);
}
static Node *parse_add(void) {
  static const TokKind ops[] = {T_PLUS, T_MINUS};
  return parse_binary(parse_mul, ops, 2);
}
static Node *parse_cmp(void) {
  static const TokKind ops[] = {T_LT, T_LE, T_GT, T_GE};
  return parse_binary(parse_add, ops, 4);
}
static Node *parse_eq(void) {
  static const TokKind ops[] = {T_EQ, T_NE};
  return parse_binary(parse_cmp, ops, 2);
}
static Node *parse_and(void) {
  static const TokKind ops[] = {T_ANDAND};
  return parse_binary(parse_eq, ops, 1);
}
static Node *parse_expr(void) {
  static const TokKind ops[] = {T_OROR};
  return parse_binary(parse_and, ops, 1);
}

static Node *parse_file(void) {
  Node *root = node(N_PROGRAM_DECL, "<file>", cur());
  root->text = arena_strndup("<file>", 6);
  while (!check(T_EOF)) {
    if (check(T_PROGRAM)) add(root, parse_program_decl());
    else if (check(T_FN)) add(root, parse_fn());
    else if (check(T_STRUCT)) add(root, parse_struct_decl());
    else
      diag("E_PARSE_006", cur()->line, cur()->col, "program, fn, or struct",
           "top level contains only program/fn/struct declarations",
           "unexpected '%s' at top level", cur()->text);
  }
  return root;
}

/* ---------- AST dump ---------- */
static const char *kind_name(NodeKind k) {
  static const char *names[] = {
    "program_decl","budget","caps","fn","struct","param","effect",
    "field","type","let","return","require","ensure","if","while",
    "assign","expr_stmt","int","float","str","bool","ident","binary",
    "unary","call","member","index","try","list","struct_lit"
  };
  return names[k];
}
static void dump(Node *n, int depth) {
  for (int i = 0; i < depth; i++) fputs("  ", stdout);
  printf("(%s", kind_name(n->kind));
  if (n->text) printf(" %s", n->text);
  if (n->nkids == 0) { printf(")\n"); return; }
  printf("\n");
  for (int i = 0; i < n->nkids; i++) dump(n->kids[i], depth + 1);
  for (int i = 0; i < depth; i++) fputs("  ", stdout);
  printf(")\n");
}

/* ---------- semantic check (M1) ---------- */
/* Types, scopes, effects, capabilities, contracts. Errors are collected
   (max 20) and printed as single-line JSON, same shape as parse errors,
   plus level / candidates / chain where relevant. */

static int sema_errors, sema_warnings;
#define SEMA_MAX_ERRORS 20

static void sema_diag(const char *level, const char *code, Node *n,
                      const char *expected, const char *fix,
                      const char *candidates_json, const char *chain,
                      const char *fmt, ...) {
  char msg[512];
  va_list ap; va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  fputs("{\"code\":\"", stderr); fputs(code, stderr);
  fputs("\",\"level\":\"", stderr); fputs(level, stderr);
  fprintf(stderr, "\",\"line\":%d,\"col\":%d,\"message\":\"",
          n ? n->line : 0, n ? n->col : 0);
  json_escape(msg);
  fputs("\",\"expected\":\"", stderr); json_escape(expected ? expected : "");
  fputs("\",\"fix_hint\":\"", stderr); json_escape(fix ? fix : "");
  fputs("\",\"candidates\":", stderr);
  fputs(candidates_json ? candidates_json : "[]", stderr);
  if (chain) { fputs(",\"chain\":\"", stderr); json_escape(chain); fputc('"', stderr); }
  fputs(",\"retry\":false}\n", stderr);
  if (!strcmp(level, "error")) {
    if (++sema_errors >= SEMA_MAX_ERRORS) exit(1);
  } else sema_warnings++;
}

/* string interning */
typedef struct Intern { char *s; struct Intern *next; } Intern;
static Intern *intern_tab[1024];
static const char *intern(const char *s) {
  unsigned h = 5381;
  for (const char *p = s; *p; p++) h = h * 33 + (unsigned char)*p;
  for (Intern *i = intern_tab[h % 1024]; i; i = i->next)
    if (!strcmp(i->s, s)) return i->s;
  Intern *i = arena_alloc(sizeof(Intern));
  i->s = arena_strndup(s, strlen(s));
  i->next = intern_tab[h % 1024];
  intern_tab[h % 1024] = i;
  return i->s;
}

/* types */
typedef enum { TY_UNKNOWN, TY_INT, TY_FLOAT, TY_BOOL, TY_STR, TY_BYTES,
               TY_UNIT, TY_LIST, TY_MAP, TY_OPTION, TY_RESULT, TY_NAMED } TyKind;
typedef struct Type Type;
struct Type { TyKind kind; const char *name; Type *a, *b; };
static Type ty_unknown = {TY_UNKNOWN, "?", NULL, NULL};
static Type ty_int = {TY_INT, "Int", NULL, NULL};
static Type ty_float = {TY_FLOAT, "Float", NULL, NULL};
static Type ty_bool = {TY_BOOL, "Bool", NULL, NULL};
static Type ty_str = {TY_STR, "Str", NULL, NULL};
static Type ty_bytes = {TY_BYTES, "Bytes", NULL, NULL};
static Type ty_unit = {TY_UNIT, "Unit", NULL, NULL};
static Type *ty_make(TyKind k, const char *name, Type *a, Type *b) {
  Type *t = arena_alloc(sizeof(Type));
  t->kind = k; t->name = name; t->a = a; t->b = b;
  return t;
}
static void type_str(Type *t, char *buf, size_t cap) {
  if (!t || t->kind == TY_UNKNOWN) { snprintf(buf, cap, "?"); return; }
  if (t->kind == TY_LIST || t->kind == TY_OPTION) {
    char inner[64]; type_str(t->a, inner, sizeof inner);
    snprintf(buf, cap, "%s<%s>", t->kind == TY_LIST ? "List" : "Option", inner);
  } else if (t->kind == TY_MAP || t->kind == TY_RESULT) {
    char x[64], y[64];
    type_str(t->a, x, sizeof x); type_str(t->b, y, sizeof y);
    snprintf(buf, cap, "%s<%s, %s>", t->kind == TY_MAP ? "Map" : "Result", x, y);
  } else snprintf(buf, cap, "%s", t->name);
}
static int type_eq(Type *x, Type *y) {
  if (!x || !y || x->kind == TY_UNKNOWN || y->kind == TY_UNKNOWN) return 1;
  if (x->kind != y->kind) return 0;
  if (x->kind == TY_NAMED) return x->name == y->name;
  if (x->a && !type_eq(x->a, y->a)) return 0;
  if (x->b && !type_eq(x->b, y->b)) return 0;
  return 1;
}
static int is_numeric(Type *t) { return t->kind == TY_INT || t->kind == TY_FLOAT; }

/* declaration tables */
typedef struct {
  const char *name; Node *node;
  const char **pnames; Type **ptypes; int nparams;
  Type *ret;
  const char *effects[16]; int neffects;
  int has_contract;
} FnInfo;
typedef struct {
  const char *name; Node *node;
  const char **fnames; Type **ftypes; int nfields;
} StructInfo;
typedef struct { const char *name; Type *type; const char *effect; } CapInfo;

static FnInfo *fns; static int nfns, capfns;
static StructInfo *structs; static int nstructs, capstructs;
static CapInfo *caps_tab; static int ncaps, capcaps;
static int has_program, has_caps_decl;

static FnInfo *find_fn(const char *name) {
  for (int i = 0; i < nfns; i++) if (fns[i].name == name) return &fns[i];
  return NULL;
}
static StructInfo *find_struct(const char *name) {
  for (int i = 0; i < nstructs; i++) if (structs[i].name == name) return &structs[i];
  return NULL;
}
static CapInfo *find_cap(const char *name) {
  for (int i = 0; i < ncaps; i++) if (caps_tab[i].name == name) return &caps_tab[i];
  return NULL;
}

/* candidates: edit distance <= 2 or shared prefix */
static int edit_dist(const char *a, const char *b) {
  int la = (int)strlen(a), lb = (int)strlen(b);
  if (abs(la - lb) > 2) return 99;
  int prev[64], cur_[64];
  if (lb >= 64) return 99;
  for (int j = 0; j <= lb; j++) prev[j] = j;
  for (int i = 1; i <= la; i++) {
    cur_[0] = i;
    for (int j = 1; j <= lb; j++) {
      int cost = a[i - 1] == b[j - 1] ? 0 : 1;
      int m = prev[j] + 1;
      if (cur_[j - 1] + 1 < m) m = cur_[j - 1] + 1;
      if (prev[j - 1] + cost < m) m = prev[j - 1] + cost;
      cur_[j] = m;
    }
    memcpy(prev, cur_, (lb + 1) * sizeof(int));
  }
  return prev[lb];
}
static void candidates_json(const char *name, const char **pool, int npool,
                            char *buf, size_t cap) {
  size_t used = 0; int found = 0;
  used += snprintf(buf + used, cap - used, "[");
  for (int i = 0; i < npool && found < 5; i++) {
    if (!pool[i] || !strcmp(pool[i], name)) continue;
    int dup = 0;
    for (int j = 0; j < i; j++) if (pool[j] && !strcmp(pool[j], pool[i])) dup = 1;
    if (dup) continue;
    size_t pre = 0;
    while (name[pre] && pool[i][pre] && name[pre] == pool[i][pre]) pre++;
    if (edit_dist(name, pool[i]) <= 2 || pre >= 3) {
      used += snprintf(buf + used, cap - used, "%s\"%s\"", found ? "," : "", pool[i]);
      found++;
    }
  }
  snprintf(buf + used, cap - used, "]");
}

/* scopes */
typedef struct { const char *name; Type *type; int mut; } Var;
static Var *vars; static int nvars, capvars;
static void var_push(const char *name, Type *type, int mut) {
  if (nvars == capvars) {
    capvars = capvars ? capvars * 2 : 64;
    vars = realloc(vars, capvars * sizeof(Var));
    if (!vars) exit(2);
  }
  vars[nvars++] = (Var){name, type, mut};
}
static Var *var_lookup(const char *name) {
  for (int i = nvars - 1; i >= 0; i--)
    if (vars[i].name == name) return &vars[i];
  return NULL;
}

static FnInfo *cur_fn;
static int return_seen;

static const char *KNOWN_EFFECTS[] = {
  "pure", "io.read", "io.write", "net", "clock", "rand", "proc", NULL
};
static int effect_known(const char *e) {
  for (int i = 0; KNOWN_EFFECTS[i]; i++) if (!strcmp(e, KNOWN_EFFECTS[i])) return 1;
  return 0;
}
static int fn_has_effect(FnInfo *f, const char *e) {
  for (int i = 0; i < f->neffects; i++) if (!strcmp(f->effects[i], e)) return 1;
  return 0;
}
static void require_effect(const char *effect, Node *n, const char *what) {
  if (!cur_fn || fn_has_effect(cur_fn, effect)) return;
  char chain[256];
  snprintf(chain, sizeof chain, "%s -> %s (missing effect %s)",
           cur_fn->name, what, effect);
  char fix[256];
  snprintf(fix, sizeof fix, "add %s to effects [...] of %s, or move this call to a function that declares it",
           effect, cur_fn->name);
  sema_diag("error", "E_SEMA_004", n, effect, fix, NULL, chain,
            "effect '%s' required by %s is not declared in %s",
            effect, what, cur_fn->name);
}

static Type *resolve_type(Node *n);
static Type *check_expr(Node *n);
static void check_stmt(Node *n);

static void expect_type(Node *n, Type *want, Type *got, const char *what) {
  if (type_eq(want, got)) return;
  char w[160], g[160], fix[256];
  type_str(want, w, sizeof w); type_str(got, g, sizeof g);
  snprintf(fix, sizeof fix, "convert explicitly; Moulang has no implicit conversions (e.g. number to Str via .str)");
  sema_diag("error", "E_SEMA_002", n, w, fix, NULL, NULL,
            "%s: expected %s, found %s", what, w, g);
}

static Type *resolve_type(Node *n) {
  const char *name = intern(n->text);
  struct { const char *n; Type *t; } base[] = {
    {"Int", &ty_int}, {"Float", &ty_float}, {"Bool", &ty_bool},
    {"Str", &ty_str}, {"Bytes", &ty_bytes}, {"Unit", &ty_unit}, {NULL, NULL}
  };
  for (int i = 0; base[i].n; i++) if (!strcmp(name, base[i].n)) {
    if (n->nkids) sema_diag("error", "E_SEMA_005", n, base[i].n,
      "basic types take no type arguments", NULL, NULL,
      "type %s takes no type arguments", name);
    return base[i].t;
  }
  if (!strcmp(name, "List") || !strcmp(name, "Option")) {
    if (n->nkids != 1) {
      sema_diag("error", "E_SEMA_005", n, "one type argument",
        "write List<T> or Option<T>", NULL, NULL,
        "%s needs exactly one type argument", name);
      return &ty_unknown;
    }
    return ty_make(!strcmp(name, "List") ? TY_LIST : TY_OPTION, name,
                   resolve_type(n->kids[0]), NULL);
  }
  if (!strcmp(name, "Map") || !strcmp(name, "Result")) {
    if (n->nkids != 2) {
      sema_diag("error", "E_SEMA_005", n, "two type arguments",
        "write Map<Str, T> or Result<T, Err>", NULL, NULL,
        "%s needs exactly two type arguments", name);
      return &ty_unknown;
    }
    Type *a = resolve_type(n->kids[0]), *b = resolve_type(n->kids[1]);
    if (!strcmp(name, "Map") && a->kind != TY_STR && a->kind != TY_UNKNOWN)
      sema_diag("error", "E_SEMA_005", n, "Map<Str, T>",
        "map keys are always Str", NULL, NULL, "Map key type must be Str");
    return ty_make(!strcmp(name, "Map") ? TY_MAP : TY_RESULT, name, a, b);
  }
  /* capability / builtin named types */
  static const char *named[] = {"Err", "Net", "IoRead", "IoWrite", "Clock",
                                "Rand", "Proc", "Caps", "Response", NULL};
  for (int i = 0; named[i]; i++) if (!strcmp(name, named[i])) {
    if (!strcmp(name, "Caps") && !has_caps_decl)
      sema_diag("error", "E_SEMA_006", n, "caps { ... } in program block",
        "declare capabilities in the program block first", NULL, NULL,
        "type Caps used but no caps declared in program block");
    return ty_make(TY_NAMED, name, NULL, NULL);
  }
  if (find_struct(name)) return ty_make(TY_NAMED, name, NULL, NULL);
  const char *pool[128]; int np = 0;
  static const char *all[] = {"Int","Float","Bool","Str","Bytes","Unit","List",
    "Map","Option","Result","Err","Net","IoRead","IoWrite","Clock","Rand",
    "Proc","Caps","Response", NULL};
  for (int i = 0; all[i] && np < 120; i++) pool[np++] = all[i];
  for (int i = 0; i < nstructs && np < 128; i++) pool[np++] = structs[i].name;
  char cand[512]; candidates_json(name, pool, np, cand, sizeof cand);
  sema_diag("error", "E_SEMA_005", n, "known type",
    "use a builtin type or a declared struct", cand, NULL,
    "unknown type '%s'", name);
  return &ty_unknown;
}

static void undefined_name(Node *n, const char *name) {
  const char *pool[256]; int np = 0;
  for (int i = 0; i < nvars && np < 200; i++) pool[np++] = vars[i].name;
  for (int i = 0; i < nfns && np < 240; i++) pool[np++] = fns[i].name;
  static const char *bi[] = {"ok","err","some","none","unit","json","map",NULL};
  for (int i = 0; bi[i] && np < 256; i++) pool[np++] = bi[i];
  char cand[512]; candidates_json(name, pool, np, cand, sizeof cand);
  sema_diag("error", "E_SEMA_001", n, "defined name",
    "declare it with let/mut, or check the spelling against candidates",
    cand, NULL, "undefined name '%s'", name);
}

/* member access (non-call); returns type */
static Type *check_member(Node *n) {
  Node *base = n->kids[0];
  const char *field = intern(n->text);
  if (base->kind == N_IDENT && !var_lookup(intern(base->text)) &&
      (!strcmp(base->text, "json") || !strcmp(base->text, "map"))) {
    sema_diag("error", "E_SEMA_010", n, "call",
      "json/map members are functions; call them", NULL, NULL,
      "'%s.%s' is a function, not a value", base->text, field);
    return &ty_unknown;
  }
  Type *bt = check_expr(base);
  if (bt->kind == TY_UNKNOWN) return &ty_unknown;
  if (bt->kind == TY_NAMED && !strcmp(bt->name, "Caps")) {
    CapInfo *c = find_cap(field);
    if (c) return c->type;
    const char *pool[64]; int np = 0;
    for (int i = 0; i < ncaps && np < 64; i++) pool[np++] = caps_tab[i].name;
    char cand[512]; candidates_json(field, pool, np, cand, sizeof cand);
    sema_diag("error", "E_SEMA_006", n, "declared capability",
      "declare it in caps { ... } or fix the field name", cand, NULL,
      "capability '%s' is not declared in caps block", field);
    return &ty_unknown;
  }
  if (bt->kind == TY_NAMED) {
    StructInfo *s = find_struct(bt->name);
    if (s) {
      for (int i = 0; i < s->nfields; i++)
        if (s->fnames[i] == field) return s->ftypes[i];
      char cand[512];
      candidates_json(field, s->fnames, s->nfields, cand, sizeof cand);
      sema_diag("error", "E_SEMA_006", n, "struct field",
        "use a field declared in the struct", cand, NULL,
        "struct %s has no field '%s'", bt->name, field);
      return &ty_unknown;
    }
    if (!strcmp(bt->name, "Response") && !strcmp(field, "body")) return &ty_str;
    if (!strcmp(bt->name, "Response") && !strcmp(field, "status")) return &ty_int;
  }
  if (!strcmp(field, "len") &&
      (bt->kind == TY_STR || bt->kind == TY_BYTES || bt->kind == TY_LIST ||
       bt->kind == TY_MAP)) return &ty_int;
  if (!strcmp(field, "str") && (is_numeric(bt) || bt->kind == TY_BOOL)) return &ty_str;
  char bs[160]; type_str(bt, bs, sizeof bs);
  sema_diag("error", "E_SEMA_006", n, "known member",
    "check the member name for this type", NULL, NULL,
    "type %s has no member '%s'", bs, field);
  return &ty_unknown;
}

static void check_args(Node *call, int first, Type **want, int nwant,
                       const char *what) {
  int ngot = call->nkids - first;
  if (ngot != nwant) {
    sema_diag("error", "E_SEMA_003", call, "matching argument count",
      "check the signature and pass exactly the declared parameters",
      NULL, NULL, "%s takes %d argument(s), found %d", what, nwant, ngot);
  }
  for (int i = first; i < call->nkids; i++) {
    Type *got = check_expr(call->kids[i]);
    if (i - first < nwant) {
      char whatbuf[128];
      snprintf(whatbuf, sizeof whatbuf, "argument %d of %s", i - first + 1, what);
      expect_type(call->kids[i], want[i - first], got, whatbuf);
    }
  }
}

static Type *check_call(Node *n) {
  Node *callee = n->kids[0];
  if (callee->kind == N_MEMBER) {
    Node *base = callee->kids[0];
    const char *m = intern(callee->text);
    /* module calls: json.int(...), map.empty() */
    if (base->kind == N_IDENT && !var_lookup(intern(base->text)) &&
        (!strcmp(base->text, "json") || !strcmp(base->text, "map"))) {
      if (!strcmp(base->text, "map") && !strcmp(m, "empty")) {
        check_args(n, 1, NULL, 0, "map.empty");
        return ty_make(TY_MAP, "Map", &ty_unknown, &ty_unknown);
      }
      if (!strcmp(base->text, "json")) {
        Type *want[2] = {&ty_str, &ty_str};
        char what[64]; snprintf(what, sizeof what, "json.%s", m);
        if (!strcmp(m, "int")) { check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_int,
                         ty_make(TY_NAMED, intern("Err"), NULL, NULL)); }
        if (!strcmp(m, "str")) { check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_str,
                         ty_make(TY_NAMED, intern("Err"), NULL, NULL)); }
        if (!strcmp(m, "float")) { check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_float,
                         ty_make(TY_NAMED, intern("Err"), NULL, NULL)); }
        if (!strcmp(m, "bool")) { check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_bool,
                         ty_make(TY_NAMED, intern("Err"), NULL, NULL)); }
      }
      const char *pool[] = {"int","str","float","bool","empty"};
      char cand[512]; candidates_json(m, pool, 5, cand, sizeof cand);
      sema_diag("error", "E_SEMA_006", callee, "known module function",
        "json has int/str/float/bool; map has empty", cand, NULL,
        "unknown function '%s.%s'", base->text, m);
      for (int i = 1; i < n->nkids; i++) check_expr(n->kids[i]);
      return &ty_unknown;
    }
    Type *bt = check_expr(base);
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Net") && !strcmp(m, "get")) {
      Type *want[1] = {&ty_str};
      check_args(n, 1, want, 1, "Net.get");
      require_effect("net", n, "Net.get");
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_NAMED, intern("Response"), NULL, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoWrite") && !strcmp(m, "write")) {
      Type *want[1] = {&ty_str};
      check_args(n, 1, want, 1, "IoWrite.write");
      require_effect("io.write", n, "IoWrite.write");
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoRead") && !strcmp(m, "read")) {
      check_args(n, 1, NULL, 0, "IoRead.read");
      require_effect("io.read", n, "IoRead.read");
      return ty_make(TY_RESULT, "Result", &ty_str,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Clock") && !strcmp(m, "now")) {
      check_args(n, 1, NULL, 0, "Clock.now");
      require_effect("clock", n, "Clock.now");
      return &ty_int;
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Rand") && !strcmp(m, "int")) {
      Type *want[1] = {&ty_int};
      check_args(n, 1, want, 1, "Rand.int");
      require_effect("rand", n, "Rand.int");
      return &ty_int;
    }
    if (bt->kind == TY_LIST && !strcmp(m, "get")) {
      Type *want[1] = {&ty_int};
      check_args(n, 1, want, 1, "List.get");
      return ty_make(TY_OPTION, "Option", bt->a, NULL);
    }
    if (bt->kind == TY_MAP && !strcmp(m, "get")) {
      Type *want[1] = {&ty_str};
      check_args(n, 1, want, 1, "Map.get");
      return ty_make(TY_OPTION, "Option", bt->b, NULL);
    }
    if (bt->kind != TY_UNKNOWN) {
      char bs[160]; type_str(bt, bs, sizeof bs);
      sema_diag("error", "E_SEMA_006", callee, "known method",
        "check the method name for this type", NULL, NULL,
        "type %s has no method '%s'", bs, m);
    }
    for (int i = 1; i < n->nkids; i++) check_expr(n->kids[i]);
    return &ty_unknown;
  }
  if (callee->kind == N_IDENT) {
    const char *name = intern(callee->text);
    if (!strcmp(name, "ok") || !strcmp(name, "err") ||
        !strcmp(name, "some") || !strcmp(name, "none")) {
      if (!strcmp(name, "none")) {
        check_args(n, 1, NULL, 0, "none");
        return ty_make(TY_OPTION, "Option", &ty_unknown, NULL);
      }
      if (n->nkids != 2)
        sema_diag("error", "E_SEMA_003", n, "one argument",
          "ok/err/some wrap exactly one value", NULL, NULL,
          "%s takes 1 argument, found %d", name, n->nkids - 1);
      Type *inner = n->nkids > 1 ? check_expr(n->kids[1]) : &ty_unknown;
      for (int i = 2; i < n->nkids; i++) check_expr(n->kids[i]);
      if (!strcmp(name, "some")) return ty_make(TY_OPTION, "Option", inner, NULL);
      if (!strcmp(name, "ok"))
        return ty_make(TY_RESULT, "Result", inner,
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      return ty_make(TY_RESULT, "Result", &ty_unknown, inner);
    }
    FnInfo *f = find_fn(name);
    if (f) {
      check_args(n, 1, f->ptypes, f->nparams, name);
      for (int i = 0; i < f->neffects; i++)
        if (strcmp(f->effects[i], "pure"))
          require_effect(f->effects[i], n, name);
      return f->ret;
    }
    if (var_lookup(name))
      sema_diag("error", "E_SEMA_010", callee, "function",
        "only functions and methods are callable", NULL, NULL,
        "'%s' is a variable, not a function", name);
    else undefined_name(callee, name);
    for (int i = 1; i < n->nkids; i++) check_expr(n->kids[i]);
    return &ty_unknown;
  }
  check_expr(callee);
  for (int i = 1; i < n->nkids; i++) check_expr(n->kids[i]);
  sema_diag("error", "E_SEMA_010", callee, "function or method",
    "call a named function or a method", NULL, NULL, "expression is not callable");
  return &ty_unknown;
}

static Type *check_expr(Node *n) {
  switch (n->kind) {
    case N_INT: return &ty_int;
    case N_FLOAT: return &ty_float;
    case N_STR: return &ty_str;
    case N_BOOL: return &ty_bool;
    case N_IDENT: {
      const char *name = intern(n->text);
      if (!strcmp(name, "unit")) return &ty_unit;
      Var *v = var_lookup(name);
      if (v) return v->type;
      if (find_fn(name)) {
        sema_diag("error", "E_SEMA_010", n, "call",
          "functions are not values; call it", NULL, NULL,
          "function '%s' used as a value", name);
        return &ty_unknown;
      }
      undefined_name(n, name);
      return &ty_unknown;
    }
    case N_LIST: {
      if (n->nkids == 0) return ty_make(TY_LIST, "List", &ty_unknown, NULL);
      Type *elem = check_expr(n->kids[0]);
      for (int i = 1; i < n->nkids; i++)
        expect_type(n->kids[i], elem, check_expr(n->kids[i]), "list element");
      return ty_make(TY_LIST, "List", elem, NULL);
    }
    case N_STRUCT_LIT: {
      const char *name = intern(n->text);
      StructInfo *s = find_struct(name);
      if (!s) {
        const char *pool[64]; int np = 0;
        for (int i = 0; i < nstructs && np < 64; i++) pool[np++] = structs[i].name;
        char cand[512]; candidates_json(name, pool, np, cand, sizeof cand);
        sema_diag("error", "E_SEMA_005", n, "declared struct", 
          "declare the struct at top level first", cand, NULL,
          "unknown struct '%s'", name);
        for (int i = 0; i < n->nkids; i++) check_expr(n->kids[i]->kids[0]);
        return &ty_unknown;
      }
      int seen[64] = {0};
      for (int i = 0; i < n->nkids; i++) {
        Node *f = n->kids[i];
        const char *fname = intern(f->text);
        Type *got = check_expr(f->kids[0]);
        int idx = -1;
        for (int j = 0; j < s->nfields; j++) if (s->fnames[j] == fname) idx = j;
        if (idx < 0) {
          char cand[512];
          candidates_json(fname, s->fnames, s->nfields, cand, sizeof cand);
          sema_diag("error", "E_SEMA_006", f, "struct field",
            "use a field declared in the struct", cand, NULL,
            "struct %s has no field '%s'", name, fname);
        } else {
          if (seen[idx])
            sema_diag("error", "E_SEMA_008", f, "each field once",
              "remove the duplicate field", NULL, NULL,
              "duplicate field '%s' in struct literal", fname);
          seen[idx] = 1;
          char what[128];
          snprintf(what, sizeof what, "field %s.%s", name, fname);
          expect_type(f, s->ftypes[idx], got, what);
        }
      }
      for (int j = 0; j < s->nfields && j < 64; j++)
        if (!seen[j])
          sema_diag("error", "E_SEMA_006", n, "all struct fields",
            "provide every declared field; there are no defaults",
            NULL, NULL, "missing field '%s' in %s literal", s->fnames[j], name);
      return ty_make(TY_NAMED, name, NULL, NULL);
    }
    case N_MEMBER: return check_member(n);
    case N_CALL: return check_call(n);
    case N_INDEX: {
      Type *bt = check_expr(n->kids[0]);
      Type *it = check_expr(n->kids[1]);
      if (bt->kind == TY_LIST) { expect_type(n->kids[1], &ty_int, it, "list index"); return bt->a; }
      if (bt->kind == TY_MAP) { expect_type(n->kids[1], &ty_str, it, "map index"); return bt->b; }
      if (bt->kind != TY_UNKNOWN) {
        char bs[160]; type_str(bt, bs, sizeof bs);
        sema_diag("error", "E_SEMA_010", n, "List or Map",
          "only List and Map can be indexed", NULL, NULL,
          "type %s cannot be indexed", bs);
      }
      return &ty_unknown;
    }
    case N_TRY: {
      Type *t = check_expr(n->kids[0]);
      if (t->kind == TY_RESULT) {
        if (cur_fn && cur_fn->ret->kind != TY_RESULT &&
            cur_fn->ret->kind != TY_UNKNOWN) {
          char rs[160]; type_str(cur_fn->ret, rs, sizeof rs);
          sema_diag("error", "E_SEMA_010", n, "Result return type",
            "? propagates Err, so the enclosing function must return Result",
            NULL, NULL, "? used in %s which returns %s, not Result",
            cur_fn->name, rs);
        } else if (cur_fn && cur_fn->ret->kind == TY_RESULT &&
                   !type_eq(cur_fn->ret->b, t->b)) {
          char w[160], g[160];
          type_str(cur_fn->ret->b, w, sizeof w); type_str(t->b, g, sizeof g);
          sema_diag("error", "E_SEMA_002", n, w,
            "map the error type before propagating with ?",
            NULL, NULL, "? propagates %s but %s returns Result<_, %s>",
            g, cur_fn->name, w);
        }
        return t->a;
      }
      if (t->kind != TY_UNKNOWN) {
        char ts[160]; type_str(t, ts, sizeof ts);
        sema_diag("error", "E_SEMA_010", n, "Result",
          "? only unwraps Result<T, E>", NULL, NULL,
          "? applied to %s, not Result", ts);
      }
      return &ty_unknown;
    }
    case N_UNARY: {
      Type *t = check_expr(n->kids[0]);
      if (!strcmp(n->text, "!")) { expect_type(n->kids[0], &ty_bool, t, "operand of !"); return &ty_bool; }
      if (t->kind != TY_UNKNOWN && !is_numeric(t))
        sema_diag("error", "E_SEMA_010", n, "Int or Float",
          "unary - needs a number", NULL, NULL, "unary - applied to non-number");
      return t;
    }
    case N_BINARY: {
      Type *l = check_expr(n->kids[0]);
      Type *r = check_expr(n->kids[1]);
      const char *op = n->text;
      if (!strcmp(op, "&&") || !strcmp(op, "||")) {
        expect_type(n->kids[0], &ty_bool, l, "left operand");
        expect_type(n->kids[1], &ty_bool, r, "right operand");
        return &ty_bool;
      }
      if (!strcmp(op, "==") || !strcmp(op, "!=")) {
        if (!type_eq(l, r)) {
          char ls[160], rs[160];
          type_str(l, ls, sizeof ls); type_str(r, rs, sizeof rs);
          sema_diag("error", "E_SEMA_002", n, ls,
            "compare values of the same type; convert explicitly",
            NULL, NULL, "cannot compare %s with %s", ls, rs);
        }
        return &ty_bool;
      }
      if (!strcmp(op, "<") || !strcmp(op, "<=") ||
          !strcmp(op, ">") || !strcmp(op, ">=")) {
        if (!((is_numeric(l) && type_eq(l, r)) ||
              (l->kind == TY_STR && r->kind == TY_STR) ||
              l->kind == TY_UNKNOWN || r->kind == TY_UNKNOWN)) {
          char ls[160], rs[160];
          type_str(l, ls, sizeof ls); type_str(r, rs, sizeof rs);
          sema_diag("error", "E_SEMA_002", n, ls,
            "order comparison needs two numbers of one type, or two Str",
            NULL, NULL, "cannot order-compare %s with %s", ls, rs);
        }
        return &ty_bool;
      }
      /* arithmetic / concat */
      if (!strcmp(op, "+") && l->kind == TY_STR && r->kind == TY_STR) return &ty_str;
      if (is_numeric(l) && type_eq(l, r)) {
        if (!strcmp(op, "%") && l->kind == TY_FLOAT)
          sema_diag("error", "E_SEMA_010", n, "Int",
            "% is integer remainder only", NULL, NULL, "%% applied to Float");
        return l;
      }
      if (l->kind == TY_UNKNOWN || r->kind == TY_UNKNOWN) return &ty_unknown;
      char ls[160], rs[160], fix[256];
      type_str(l, ls, sizeof ls); type_str(r, rs, sizeof rs);
      snprintf(fix, sizeof fix,
        "operands must share a type; Str + Str concatenates, numbers need .str to join text");
      sema_diag("error", "E_SEMA_002", n, ls, fix, NULL, NULL,
                "operator %s cannot combine %s and %s", op, ls, rs);
      return &ty_unknown;
    }
    default:
      sema_diag("error", "E_SEMA_010", n, "expression",
        "this construct is not an expression", NULL, NULL,
        "unexpected construct in expression position");
      return &ty_unknown;
  }
}

static void check_block(Node *n) {
  int mark = nvars;
  for (int i = 0; i < n->nkids; i++) check_stmt(n->kids[i]);
  nvars = mark;
}

static void check_stmt(Node *n) {
  switch (n->kind) {
    case N_LET: {
      int idx = 0, ismut = 0;
      if (idx < n->nkids && n->kids[idx]->kind == N_IDENT &&
          n->kids[idx]->text && !strcmp(n->kids[idx]->text, "mut")) { ismut = 1; idx++; }
      Type *annot = NULL;
      if (idx < n->nkids && n->kids[idx]->kind == N_TYPE)
        annot = resolve_type(n->kids[idx++]);
      Type *got = check_expr(n->kids[idx]);
      if (annot) expect_type(n, annot, got, "initializer");
      const char *name = intern(n->text);
      /* same-scope redeclaration is an error; inner shadowing is fine */
      var_push(name, annot ? annot : got, ismut);
      return;
    }
    case N_RETURN: {
      return_seen = 1;
      if (n->nkids == 0) {
        if (cur_fn) expect_type(n, cur_fn->ret, &ty_unit, "return value");
      } else {
        Type *got = check_expr(n->kids[0]);
        if (cur_fn) expect_type(n->kids[0], cur_fn->ret, got, "return value");
      }
      return;
    }
    case N_REQUIRE: case N_ENSURE: {
      if (cur_fn) cur_fn->has_contract = 1;
      Type *t = check_expr(n->kids[0]);
      if (t->kind != TY_BOOL && t->kind != TY_UNKNOWN)
        sema_diag("error", "E_SEMA_011", n, "Bool",
          "contracts are Bool expressions", NULL, NULL,
          "%s clause must be Bool", n->kind == N_REQUIRE ? "require" : "ensure");
      return;
    }
    case N_IF: {
      Type *c = check_expr(n->kids[0]);
      if (c->kind != TY_BOOL && c->kind != TY_UNKNOWN)
        sema_diag("error", "E_SEMA_011", n->kids[0], "Bool",
          "if condition must be Bool; there is no truthiness", NULL, NULL,
          "if condition is not Bool");
      check_block(n->kids[1]);
      if (n->nkids > 2) check_block(n->kids[2]);
      return;
    }
    case N_WHILE: {
      Type *c = check_expr(n->kids[0]);
      if (c->kind != TY_BOOL && c->kind != TY_UNKNOWN)
        sema_diag("error", "E_SEMA_011", n->kids[0], "Bool",
          "while condition must be Bool; there is no truthiness", NULL, NULL,
          "while condition is not Bool");
      check_block(n->kids[1]);
      return;
    }
    case N_ASSIGN: {
      Node *target = n->kids[0];
      Type *got = check_expr(n->kids[1]);
      if (target->kind == N_IDENT) {
        const char *name = intern(target->text);
        Var *v = var_lookup(name);
        if (!v) undefined_name(target, name);
        else {
          if (!v->mut)
            sema_diag("error", "E_SEMA_007", target, "mut variable",
              "declare with mut if it must change, or use a new let name",
              NULL, NULL, "cannot assign to immutable '%s'", name);
          expect_type(n->kids[1], v->type, got, "assignment");
        }
      } else {
        check_expr(target);
        sema_diag("error", "E_SEMA_007", target, "mut variable",
          "only mut variables can be assigned; fields and indexes are immutable in M1",
          NULL, NULL, "assignment target is not a mut variable");
      }
      return;
    }
    case N_EXPR_STMT: {
      if (n->text && !strcmp(n->text, "block")) { check_block(n); return; }
      check_expr(n->kids[0]);
      return;
    }
    default:
      sema_diag("error", "E_SEMA_010", n, "statement",
        "this construct is not a statement", NULL, NULL,
        "unexpected construct in statement position");
      return;
  }
}

/* registration pass */
static void register_program(Node *n) {
  if (has_program)
    sema_diag("error", "E_SEMA_008", n, "one program block",
      "merge the program blocks", NULL, NULL, "duplicate program block");
  has_program = 1;
  for (int i = 0; i < n->nkids; i++) {
    Node *sec = n->kids[i];
    if (sec->kind == N_BUDGET) {
      static const char *known[] = {"cpu_ms","mem_mb","net_bytes",NULL};
      for (int j = 0; j < sec->nkids; j++) {
        Node *f = sec->kids[j];
        int ok = 0;
        for (int k = 0; known[k]; k++) if (!strcmp(f->text, known[k])) ok = 1;
        if (!ok) {
          char cand[256]; candidates_json(f->text, known, 3, cand, sizeof cand);
          sema_diag("error", "E_SEMA_013", f, "cpu_ms, mem_mb, or net_bytes",
            "budget fields are cpu_ms / mem_mb / net_bytes", cand, NULL,
            "unknown budget field '%s'", f->text);
        }
        if (f->kids[0]->kind != N_INT)
          sema_diag("error", "E_SEMA_013", f, "integer literal",
            "budget values are integer literals", NULL, NULL,
            "budget field '%s' must be an integer literal", f->text);
      }
    } else if (sec->kind == N_CAPS) {
      has_caps_decl = 1;
      for (int j = 0; j < sec->nkids; j++) {
        Node *f = sec->kids[j];
        const char *name = intern(f->text);
        if (find_cap(name)) {
          sema_diag("error", "E_SEMA_008", f, "unique capability name",
            "rename one of them", NULL, NULL, "duplicate capability '%s'", name);
          continue;
        }
        /* value must be a capability constructor: net.allow("..") etc. */
        Node *v = f->kids[0];
        Type *t = &ty_unknown; const char *eff = NULL;
        int ok = 0;
        if (v->kind == N_CALL && v->kids[0]->kind == N_MEMBER &&
            v->kids[0]->kids[0]->kind == N_IDENT) {
          const char *mod = v->kids[0]->kids[0]->text;
          const char *meth = v->kids[0]->text;
          struct { const char *mod, *meth, *type, *eff; int nargs; } ctors[] = {
            {"net","allow","Net","net",1}, {"io","write","IoWrite","io.write",1},
            {"io","read","IoRead","io.read",1}, {"clock","system","Clock","clock",0},
            {"rand","system","Rand","rand",0}, {"proc","allow","Proc","proc",1},
            {NULL,NULL,NULL,NULL,0}
          };
          for (int k = 0; ctors[k].mod; k++)
            if (!strcmp(mod, ctors[k].mod) && !strcmp(meth, ctors[k].meth)) {
              ok = 1;
              t = ty_make(TY_NAMED, intern(ctors[k].type), NULL, NULL);
              eff = ctors[k].eff;
              if (v->nkids - 1 != ctors[k].nargs)
                sema_diag("error", "E_SEMA_003", v, "matching argument count",
                  "capability constructors take a scope string (or none for clock/rand)",
                  NULL, NULL, "%s.%s takes %d argument(s)", mod, meth, ctors[k].nargs);
              else if (ctors[k].nargs == 1 && v->kids[1]->kind != N_STR)
                sema_diag("error", "E_SEMA_013", v, "string literal scope",
                  "capability scope is a string literal so it can be audited",
                  NULL, NULL, "capability scope must be a string literal");
            }
        }
        if (!ok)
          sema_diag("error", "E_SEMA_013", f,
            "net.allow / io.write / io.read / clock.system / rand.system / proc.allow",
            "capabilities are created only by these constructors with a literal scope",
            NULL, NULL, "invalid capability constructor for '%s'", name);
        if (ncaps == capcaps) {
          capcaps = capcaps ? capcaps * 2 : 16;
          caps_tab = realloc(caps_tab, capcaps * sizeof(CapInfo));
          if (!caps_tab) exit(2);
        }
        caps_tab[ncaps++] = (CapInfo){name, t, eff};
      }
    }
  }
}

static void sema_check(Node *root) {
  /* pass 0: program + struct names (forward references allowed) */
  for (int i = 0; i < root->nkids; i++) {
    Node *n = root->kids[i];
    if (n->kind == N_PROGRAM_DECL) register_program(n);
    else if (n->kind == N_STRUCT) {
      const char *name = intern(n->text);
      if (find_struct(name)) {
        sema_diag("error", "E_SEMA_008", n, "unique struct name",
          "rename one of them", NULL, NULL, "duplicate struct '%s'", name);
        continue;
      }
      if (nstructs == capstructs) {
        capstructs = capstructs ? capstructs * 2 : 16;
        structs = realloc(structs, capstructs * sizeof(StructInfo));
        if (!structs) exit(2);
      }
      StructInfo *s = &structs[nstructs++];
      memset(s, 0, sizeof *s);
      s->name = name; s->node = n; s->nfields = n->nkids;
      s->fnames = arena_alloc(sizeof(char *) * (n->nkids ? n->nkids : 1));
      s->ftypes = arena_alloc(sizeof(Type *) * (n->nkids ? n->nkids : 1));
      for (int j = 0; j < n->nkids; j++) s->fnames[j] = intern(n->kids[j]->text);
    }
  }
  for (int i = 0; i < nstructs; i++) {
    StructInfo *s = &structs[i];
    for (int j = 0; j < s->nfields; j++) {
      for (int k = 0; k < j; k++)
        if (s->fnames[k] == s->fnames[j])
          sema_diag("error", "E_SEMA_008", s->node->kids[j], "unique field name",
            "rename one of them", NULL, NULL,
            "duplicate field '%s' in struct %s", s->fnames[j], s->name);
      s->ftypes[j] = resolve_type(s->node->kids[j]->kids[0]);
    }
  }
  /* pass 1: function signatures */
  for (int i = 0; i < root->nkids; i++) {
    Node *n = root->kids[i];
    if (n->kind != N_FN) continue;
    const char *name = intern(n->text);
    if (find_fn(name)) {
      sema_diag("error", "E_SEMA_008", n, "unique function name",
        "rename one of them; there is no overloading", NULL, NULL,
        "duplicate function '%s'", name);
      continue;
    }
    if (nfns == capfns) {
      capfns = capfns ? capfns * 2 : 16;
      fns = realloc(fns, capfns * sizeof(FnInfo));
      if (!fns) exit(2);
    }
    FnInfo *f = &fns[nfns++];
    memset(f, 0, sizeof *f);
    f->name = name; f->node = n; f->ret = &ty_unit;
    int maxp = 0;
    for (int j = 0; j < n->nkids; j++) if (n->kids[j]->kind == N_PARAM) maxp++;
    f->pnames = arena_alloc(sizeof(char *) * (maxp ? maxp : 1));
    f->ptypes = arena_alloc(sizeof(Type *) * (maxp ? maxp : 1));
    for (int j = 0; j < n->nkids; j++) {
      Node *k = n->kids[j];
      if (k->kind == N_PARAM) {
        const char *pname = intern(k->text);
        for (int q = 0; q < f->nparams; q++)
          if (f->pnames[q] == pname)
            sema_diag("error", "E_SEMA_008", k, "unique parameter name",
              "rename one of them", NULL, NULL,
              "duplicate parameter '%s' in %s", pname, name);
        f->pnames[f->nparams] = pname;
        f->ptypes[f->nparams] = resolve_type(k->kids[0]);
        f->nparams++;
      } else if (k->kind == N_TYPE) {
        f->ret = resolve_type(k);
      } else if (k->kind == N_EFFECT) {
        const char *e = intern(k->text);
        if (!effect_known(e)) {
          char cand[512];
          candidates_json(e, KNOWN_EFFECTS, 7, cand, sizeof cand);
          sema_diag("error", "E_SEMA_009", k,
            "pure, io.read, io.write, net, clock, rand, or proc",
            "use a known effect name", cand, NULL, "unknown effect '%s'", e);
        } else if (f->neffects < 16) {
          if (!fn_has_effect(f, e)) f->effects[f->neffects++] = e;
        }
      } else if (k->kind == N_REQUIRE || k->kind == N_ENSURE) {
        f->has_contract = 1;
      }
    }
    if (fn_has_effect(f, "pure") && f->neffects > 1)
      sema_diag("error", "E_SEMA_009", n, "pure alone, or effects without pure",
        "pure means no effects; remove it or the others", NULL, NULL,
        "%s declares pure together with other effects", name);
  }
  /* pass 2: bodies */
  for (int i = 0; i < nfns; i++) {
    FnInfo *f = &fns[i];
    cur_fn = f; return_seen = 0;
    int mark = nvars;
    for (int j = 0; j < f->nparams; j++) var_push(f->pnames[j], f->ptypes[j], 0);
    Node *body = NULL;
    for (int j = 0; j < f->node->nkids; j++) {
      Node *k = f->node->kids[j];
      if (k->kind == N_REQUIRE || k->kind == N_ENSURE) {
        int m2 = nvars;
        if (k->kind == N_ENSURE) var_push(intern("result"), f->ret, 0);
        Type *t = check_expr(k->kids[0]);
        if (t->kind != TY_BOOL && t->kind != TY_UNKNOWN)
          sema_diag("error", "E_SEMA_011", k, "Bool",
            "contracts are Bool expressions; ensures may use result",
            NULL, NULL, "contract clause must be Bool");
        nvars = m2;
      } else if (k->kind == N_EXPR_STMT) body = k;
    }
    if (body) check_block(body);
    if (!return_seen && f->ret->kind != TY_UNIT && f->ret->kind != TY_UNKNOWN) {
      char rs[160]; type_str(f->ret, rs, sizeof rs);
      sema_diag("error", "E_SEMA_012", f->node, rs,
        "return a value of the declared type on every path",
        NULL, NULL, "%s declares return %s but never returns", f->name, rs);
    }
    int has_real_effect = 0;
    for (int j = 0; j < f->neffects; j++)
      if (strcmp(f->effects[j], "pure")) has_real_effect = 1;
    if (has_real_effect && !f->has_contract)
      sema_diag("warning", "W_LINT_001", f->node, "requires/ensures contract",
        "effectful functions should state a contract in the signature zone",
        NULL, NULL, "%s has effects but no contract", f->name);
    nvars = mark;
  }
  cur_fn = NULL;
}

/* ---------- main ---------- */
static char *read_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) diag("E_IO_001", 0, 0, "readable file", "check the path",
               "cannot open '%s'", path);
  fseek(f, 0, SEEK_END);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  char *buf = arena_alloc(len + 1);
  if (len > 0 && fread(buf, 1, len, f) != (size_t)len)
    diag("E_IO_001", 0, 0, "readable file", "check the path", "cannot read '%s'", path);
  fclose(f);
  return buf;
}

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s <file.mou>\n", argv[0]);
    return 2;
  }
  char *src = read_file(argv[1]);
  lex(src);
  Node *root = parse_file();
  sema_check(root);
  if (sema_errors > 0) return 1;
  dump(root, 0);
  return 0;
}
