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
  T_REQUIRE, T_ENSURE, T_EFFECTS, T_IF, T_ELSE, T_WHILE,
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
  {"require", T_REQUIRE}, {"ensure", T_ENSURE}, {"effects", T_EFFECTS},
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
    if (check(T_LBRACE)) { /* struct literal Name { field: value, ... } */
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
  dump(root, 0);
  return 0;
}
