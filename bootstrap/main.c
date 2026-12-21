/* Moulang compiler: lexer + parser + sema + C/asm codegen (M5).
   M5 adds modules (import "x.mou", flat merge), directory-scoped io
   capabilities and the str/list/map/err/option stdlib modules.
   Modes: mouc file.mou (AST dump) |
          mouc build [--backend=c|asm] file.mou [-o prog].
   Diagnostics are single-line JSON on stderr with stable codes. */
#define _POSIX_C_SOURCE 200809L
#define _POSIX_C_SOURCE 200809L /* realpath */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <limits.h>
#include <errno.h>
#include <stdint.h>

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
static const char *cur_file = ""; /* file being lexed/parsed (M5) */
static _Noreturn void diag(const char *code, int line, int col,
                           const char *expected, const char *fix,
                           const char *fmt, ...) {
  char msg[512];
  va_list ap; va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  fputs("{\"code\":\"", stderr); fputs(code, stderr);
  fputs("\",\"level\":\"error\",\"file\":\"", stderr);
  json_escape(cur_file ? cur_file : "");
  fprintf(stderr, "\",\"line\":%d,\"col\":%d,\"message\":\"", line, col);
  json_escape(msg);
  fputs("\",\"expected\":\"", stderr); json_escape(expected ? expected : "");
  fputs("\",\"fix_hint\":\"", stderr); json_escape(fix ? fix : "");
  fputs("\",\"candidates\":[],\"retry\":false}\n", stderr);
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
  T_TRUE, T_FALSE, T_STRUCT, T_IMPORT,
  T_LBRACE, T_RBRACE, T_LPAREN, T_RPAREN, T_LBRACKET, T_RBRACKET,
  T_COMMA, T_COLON, T_SEMI, T_DOT, T_QUESTION, T_ARROW, T_AT,
  T_ASSIGN, T_EQ, T_NE, T_LT, T_LE, T_GT, T_GE,
  T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT, T_BANG,
  T_ANDAND, T_OROR, T_FOR, T_IN, T_BREAK, T_CONTINUE
} TokKind;

typedef struct {
  TokKind kind;
  char *text;      /* ident / string literal (decoded) / number text */
  int line, col;
  const char *file; /* M5: source file (normalized display path) */
} Token;

static const struct { const char *word; TokKind kind; } KEYWORDS[] = {
  {"program", T_PROGRAM}, {"budget", T_BUDGET}, {"caps", T_CAPS},
  {"fn", T_FN}, {"let", T_LET}, {"mut", T_MUT}, {"return", T_RETURN},
  {"require", T_REQUIRE}, {"ensure", T_ENSURE},
  {"requires", T_REQUIRES}, {"ensures", T_ENSURES}, {"effects", T_EFFECTS},
  {"if", T_IF}, {"else", T_ELSE}, {"while", T_WHILE},
  {"true", T_TRUE}, {"false", T_FALSE}, {"struct", T_STRUCT},
  {"import", T_IMPORT}, {"for", T_FOR}, {"in", T_IN},
  {"break", T_BREAK}, {"continue", T_CONTINUE},
  {NULL, T_EOF}
};

static Token *tokens; static int ntokens, captokens;
static void push_token(TokKind k, char *text, int line, int col) {
  if (ntokens == captokens) {
    captokens = captokens ? captokens * 2 : 256;
    tokens = realloc(tokens, captokens * sizeof(Token));
    if (!tokens) exit(2);
  }
  tokens[ntokens++] = (Token){k, text, line, col, cur_file};
}

/* f-string desugaring (lexer level, no new token kind):
   f"a{x}b" -> ( "a" + ( x ).str + "b" ).  The interpolation body is
   scanned for its matching '}' (balanced braces; plain strings and
   nested f-strings skipped whole; // comment = unterminated), then
   lexed recursively with newline/space padding so diagnostics keep
   their original line/col. */
static void lex(const char *src);
static int scan_interp_body(const char **pp, int *pcol);
static int skip_plain_string(const char **pp, int *pcol) {
  const char *p = *pp; int col = *pcol; /* p at opening quote */
  p++; col++;
  while (*p && *p != '"' && *p != '\n') {
    if (*p == '\\' && p[1] && p[1] != '\n') { p += 2; col += 2; }
    else { p++; col++; }
  }
  if (*p != '"') return 0;
  p++; col++;
  *pp = p; *pcol = col;
  return 1;
}
static int skip_fstring(const char **pp, int *pcol) {
  const char *p = *pp; int col = *pcol; /* p at 'f', p[1] == '"' */
  p += 2; col += 2;
  for (;;) {
    char c = *p;
    if (!c || c == '\n') return 0;
    if (c == '"') { p++; col++; *pp = p; *pcol = col; return 1; }
    if (c == '\\') {
      if (p[1] && p[1] != '\n') { p += 2; col += 2; }
      else { p++; col++; }
      continue;
    }
    if (c == '{') {
      if (p[1] == '{') { p += 2; col += 2; continue; }
      p++; col++;
      if (!scan_interp_body(&p, &col)) return 0;
      continue;
    }
    if (c == '}' && p[1] == '}') { p += 2; col += 2; continue; }
    p++; col++; /* lone '}' included: recursive lex diagnoses it */
  }
}
/* p just past the interpolation '{'; consume through matching '}' */
static int scan_interp_body(const char **pp, int *pcol) {
  const char *p = *pp; int col = *pcol;
  int depth = 1;
  for (;;) {
    char c = *p;
    if (!c || c == '\n') return 0;
    if (c == '/' && p[1] == '/') return 0; /* comment eats the rest */
    if (c == '"') {
      if (!skip_plain_string(&p, &col)) return 0;
      continue;
    }
    if (c == 'f' && p[1] == '"' &&
        !(isalpha((unsigned char)p[-1]) || p[-1] == '_')) {
      if (!skip_fstring(&p, &col)) return 0;
      continue;
    }
    if (c == '{') { depth++; p++; col++; continue; }
    if (c == '}') {
      depth--; p++; col++;
      if (depth == 0) { *pp = p; *pcol = col; return 1; }
      continue;
    }
    p++; col++;
  }
}
static void lex_fstring(const char **pp, int *pcol, int line, int fcol) {
  const char *p = *pp; int col = *pcol; /* p at opening quote */
  p++; col++;
  push_token(T_LPAREN, arena_strndup("(", 1), line, fcol);
  int nparts = 0;
  size_t bufcap = 256; int n = 0;
  char *buf = malloc(bufcap);
  if (!buf) exit(2);
  int litcol = col;
  for (;;) {
    char c = *p;
    if (c == '"') {
      if (n > 0) {
        if (nparts > 0) push_token(T_PLUS, arena_strndup("+", 1), line, litcol);
        push_token(T_STR, arena_strndup(buf, n), line, litcol);
        nparts++; n = 0;
      }
      if (nparts == 0)
        push_token(T_STR, arena_strndup("", 0), line, fcol + 1);
      push_token(T_RPAREN, arena_strndup(")", 1), line, col);
      p++; col++;
      break;
    }
    if (c == '\n')
      diag("E_LEX_002", line, fcol, "closing quote on same line",
           "escape the newline as \\n", "unterminated string literal");
    if (!c)
      diag("E_LEX_002", line, fcol, "closing quote",
           "add a closing double quote", "unterminated string literal");
    if (c == '{' && p[1] != '{') {
      /* interpolation */
      if (n > 0) {
        if (nparts > 0) push_token(T_PLUS, arena_strndup("+", 1), line, litcol);
        push_token(T_STR, arena_strndup(buf, n), line, litcol);
        nparts++; n = 0;
      }
      int bracecol = col;
      const char *seg = p + 1;
      const char *q = seg; int qcol = col + 1;
      if (!scan_interp_body(&q, &qcol))
        diag("E_LEX_005", line, bracecol, "'}' closing the interpolation",
             "close the interpolation with '}'",
             "unterminated interpolation in f-string");
      const char *segend = q - 1; /* matching '}' */
      int empty = 1;
      for (const char *s = seg; s < segend; s++)
        if (!isspace((unsigned char)*s)) { empty = 0; break; }
      if (empty)
        diag("E_LEX_005", line, bracecol, "expression inside { }",
             "write a value to interpolate, e.g. f\"{name}\"",
             "empty interpolation in f-string");
      if (nparts > 0) push_token(T_PLUS, arena_strndup("+", 1), line, bracecol);
      push_token(T_LPAREN, arena_strndup("(", 1), line, bracecol);
      int segcol = bracecol + 1;
      size_t seglen = (size_t)(segend - seg);
      size_t pad = (size_t)(line - 1) + (size_t)(segcol - 1);
      char *padded = malloc(pad + seglen + 1);
      if (!padded) exit(2);
      memset(padded, '\n', (size_t)(line - 1));
      memset(padded + (line - 1), ' ', (size_t)(segcol - 1));
      memcpy(padded + pad, seg, seglen);
      padded[pad + seglen] = 0;
      lex(padded); /* appends tokens; drop its EOF */
      ntokens--;
      free(padded);
      push_token(T_RPAREN, arena_strndup(")", 1), line, bracecol);
      push_token(T_DOT, arena_strndup(".", 1), line, bracecol);
      push_token(T_IDENT, arena_strndup("str", 3), line, bracecol);
      nparts++;
      p = q; col = qcol;
      litcol = col;
      continue;
    }
    if (c == '}' && p[1] != '}')
      diag("E_LEX_005", line, col, "{{ or }} for a literal brace",
           "write }} for a literal '}' in an f-string",
           "lone '}' in f-string");
    /* literal character: plain, escape, {{ or }} */
    if (n == 0) litcol = col;
    char ch = c;
    if (c == '\\') {
      p++; col++;
      switch (*p) {
        case 'n': ch = '\n'; break;
        case 't': ch = '\t'; break;
        case 'r': ch = '\r'; break;
        case '"': ch = '"'; break;
        case '\\': ch = '\\'; break;
        case '0':
          diag("E_LEX_004", line, col, "no embedded NUL in Str",
               "Str cannot contain NUL bytes; use Bytes or split the string",
               "\\0 escape is not supported in Str literals");
        default:
          diag("E_LEX_003", line, col, "one of \\n \\t \\r \\\" \\\\",
               "use a supported escape sequence", "unknown escape '\\%c'", *p ? *p : '?');
      }
      p++; col++;
    } else if ((c == '{' && p[1] == '{') || (c == '}' && p[1] == '}')) {
      p += 2; col += 2;
    } else {
      p++; col++;
    }
    if ((size_t)n + 2 > bufcap) {
      bufcap *= 2;
      buf = realloc(buf, bufcap);
      if (!buf) exit(2);
    }
    buf[n++] = ch;
  }
  free(buf);
  *pp = p; *pcol = col;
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
      if (!strcmp(word, "f") && *p == '"') {
        lex_fstring(&p, &col, line, scol);
        continue;
      }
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
      size_t bufcap = 256; int n = 0;
      char *buf = malloc(bufcap);
      if (!buf) exit(2);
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
            case '0':
              diag("E_LEX_004", line, col, "no embedded NUL in Str",
                   "Str cannot contain NUL bytes; use Bytes or split the string",
                   "\\0 escape is not supported in Str literals");
            default:
              diag("E_LEX_003", line, col, "one of \\n \\t \\r \\\" \\\\",
                   "use a supported escape sequence", "unknown escape '\\%c'", *p ? *p : '?');
          }
        }
        if ((size_t)n + 2 > bufcap) {
          bufcap *= 2;
          buf = realloc(buf, bufcap);
          if (!buf) exit(2);
        }
        buf[n++] = ch;
        p++; col++;
      }
      if (!*p)
        diag("E_LEX_002", line, scol, "closing quote",
             "add a closing double quote", "unterminated string literal");
      p++; col++;
      buf[n] = 0;
      push_token(T_STR, arena_strndup(buf, n), line, scol);
      free(buf);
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
  N_CALL, N_MEMBER, N_INDEX, N_TRY, N_LIST, N_STRUCT_LIT, N_IMPORT,
  N_BREAK, N_CONTINUE, N_RECORD_UPDATE
} NodeKind;

typedef struct Node Node;
typedef struct Type Type;
struct Node {
  NodeKind kind;
  char *text;          /* name / literal / operator */
  int line, col;
  Node **kids; int nkids, capkids;
  const char *file;    /* M5: source file this node came from */
  Type *ty;            /* sema backfill: expression type (M2 codegen) */
  int uid;             /* sema backfill: unique variable id for codegen */
  int aux;             /* sema backfill: `result` uid on ensure nodes */
};
static Node *node(NodeKind k, const char *text, Token *tok) {
  Node *n = arena_alloc(sizeof(Node));
  n->kind = k; n->text = text ? arena_strndup(text, strlen(text)) : NULL;
  if (tok) { n->line = tok->line; n->col = tok->col; n->file = tok->file; }
  else n->file = cur_file;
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
    case T_RPAREN: return "')'"; case T_DOT: return "'.'";
    case T_LBRACKET: return "'['";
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
  if (!isupper((unsigned char)name->text[0]))
    diag("E_PARSE_001", name->line, name->col, "capitalized struct name",
         "struct names start with an uppercase letter, e.g. Point",
         "struct name '%s' must start with an uppercase letter", name->text);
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
    add(c, parse_expr());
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
  if (check(T_BREAK) || check(T_CONTINUE)) {
    advance();
    match(T_SEMI);
    return node(t->kind == T_BREAK ? N_BREAK : N_CONTINUE, NULL, t);
  }
  if (match(T_FOR)) {
    /* desugar: for x in xs { body } -> index while loop (see
       selfhost parser; tree shape and temp names must match) */
    static int for_seq;
    Token *name = expect_name(
      "name the loop variable: for x in xs { ... }");
    expect(T_IN,
           "write 'in' after the loop variable: for x in xs { ... }");
    Node *iter = parse_expr();
    Node *body = parse_block();
    int seq = for_seq++;
    char xsname[32], iname[32];
    snprintf(xsname, sizeof xsname, "_for_xs_%d", seq);
    snprintf(iname, sizeof iname, "_for_i_%d", seq);
    Node *letxs = node(N_LET, xsname, t);
    add(letxs, iter);
    Node *leti = node(N_LET, iname, t);
    add(leti, node(N_IDENT, "mut", t));
    add(leti, node(N_INT, "0", t));
    Node *lenm = node(N_MEMBER, "len", t);
    add(lenm, node(N_IDENT, xsname, t));
    Node *cond = node(N_BINARY, "<", t);
    add(cond, node(N_IDENT, iname, t));
    add(cond, lenm);
    Node *index = node(N_INDEX, NULL, t);
    add(index, node(N_IDENT, xsname, t));
    add(index, node(N_IDENT, iname, t));
    Node *letx = node(N_LET, name->text, t);
    add(letx, index);
    Node *plus = node(N_BINARY, "+", t);
    add(plus, node(N_IDENT, iname, t));
    add(plus, node(N_INT, "1", t));
    Node *incr = node(N_ASSIGN, NULL, t);
    add(incr, node(N_IDENT, iname, t));
    add(incr, plus);
    Node *inner = node(N_EXPR_STMT, "block", t);
    add(inner, letx);
    add(inner, incr);
    for (int i = 0; i < body->nkids; i++) add(inner, body->kids[i]);
    Node *whilen = node(N_WHILE, NULL, t);
    add(whilen, cond);
    add(whilen, inner);
    Node *outer = node(N_EXPR_STMT, "block", t);
    add(outer, letxs);
    add(outer, leti);
    add(outer, whilen);
    return outer;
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
  if (check(T_LBRACE)) {
    /* record update { ..base, field: value, ... } */
    advance();
    Node *n = node(N_RECORD_UPDATE, NULL, t);
    expect(T_DOT, "write '..' before the base value: { ..s, field: v }");
    expect(T_DOT, "write '..' before the base value: { ..s, field: v }");
    add(n, parse_expr());
    while (match(T_COMMA)) {
      if (check(T_RBRACE)) break;
      Token *name = expect(T_IDENT, "write a field name");
      Node *f = node(N_FIELD, name->text, name);
      expect(T_COLON, "separate field name and value with ':'");
      add(f, parse_expr());
      add(n, f);
    }
    expect(T_RBRACE, "close the record update with '}'");
    return n;
  }
  if (check(T_IDENT) || check(T_CAPS) || check(T_BUDGET)) {
    advance();
    if (check(T_LBRACE) && isupper((unsigned char)t->text[0])) {
      /* struct literal Name { field: value, ... }; capitalized names only,
         so `if x { }` / `ensures ok { }` stay unambiguous */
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
  int seen_decl = 0;
  while (!check(T_EOF)) {
    if (check(T_IMPORT)) {
      Token *kw = advance();
      if (seen_decl)
        diag("E_PARSE_006", kw->line, kw->col, "import before other declarations",
             "move all import declarations to the top of the file",
             "import must come before program/fn/struct declarations");
      Token *path = expect(T_STR, "write the module path as a string: import \"lexer.mou\"");
      Node *n = node(N_IMPORT, path->text, kw);
      match(T_SEMI);
      add(root, n);
    }
    else if (check(T_PROGRAM)) { seen_decl = 1; add(root, parse_program_decl()); }
    else if (check(T_FN)) { seen_decl = 1; add(root, parse_fn()); }
    else if (check(T_STRUCT)) { seen_decl = 1; add(root, parse_struct_decl()); }
    else
      diag("E_PARSE_006", cur()->line, cur()->col, "import, program, fn, or struct",
           "top level contains only import/program/fn/struct declarations",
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
    "unary","call","member","index","try","list","struct_lit","import",
    "break","continue","record_update"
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
  fputs("\",\"file\":\"", stderr);
  json_escape(n && n->file ? n->file : "");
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
  const char **pnames; Type **ptypes; int *puids; int nparams;
  Type *ret;
  const char **effects; long long *limits; /* parallel; -1 = no @limit */
  int neffects, capeffects;
  int has_contract;
} FnInfo;
typedef struct {
  const char *name; Node *node;
  const char **fnames; Type **ftypes; int nfields;
} StructInfo;
typedef struct { const char *name; Type *type; const char *effect;
                 const char *kind; const char *scope; } CapInfo;
static long long budget_cpu_ms, budget_mem_mb, budget_net_bytes;
static int budget_cpu_set, budget_mem_set, budget_net_set; /* unset = unlimited */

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
typedef struct { const char *name; Type *type; int mut; int uid; } Var;
static int next_uid = 1;
static Var *vars; static int nvars, capvars;
static int var_push(const char *name, Type *type, int mut) {
  if (nvars == capvars) {
    capvars = capvars ? capvars * 2 : 64;
    vars = realloc(vars, capvars * sizeof(Var));
    if (!vars) exit(2);
  }
  int uid = next_uid++;
  vars[nvars++] = (Var){name, type, mut, uid};
  return uid;
}
static Var *var_lookup(const char *name) {
  for (int i = nvars - 1; i >= 0; i--)
    if (vars[i].name == name) return &vars[i];
  return NULL;
}

static FnInfo *cur_fn;
static int loop_depth;
static int in_contract;       /* checking a contract expression */
static int contract_diag_done; /* one E_SEMA_014 per contract clause */

static const char *KNOWN_EFFECTS[] = {
  "pure", "io.read", "io.write", "net", "clock", "rand", "proc", "args",
  "sys", NULL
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
  if (in_contract) {
    /* contracts must be pure: no effectful calls, whatever the fn declares */
    if (!contract_diag_done) {
      contract_diag_done = 1;
      sema_diag("error", "E_SEMA_014", n, "pure contract expression",
        "contracts may only call pure functions; move effectful work into the body",
        NULL, NULL, "contract expression uses effect '%s' via %s", effect, what);
    }
    return;
  }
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
  static const char *named[] = {"Err", "Net", "IoRead", "IoWrite",
                                "IoReadDir", "IoWriteDir", "Clock",
                                "Rand", "Proc", "Args", "Caps", "Response",
                                "ProcResult", "Sys", "Json", "Reader",
                                "Writer", "AtomicWriter", "Lock",
                                "NetSession", "Pager", NULL};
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
    "Map","Option","Result","Err","Net","IoRead","IoWrite","IoReadDir",
    "IoWriteDir","Clock","Rand",
    "Proc","Args","Caps","Response","ProcResult","Sys","Json","Reader",
    "Writer","AtomicWriter","Lock","NetSession","Pager", NULL};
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
  static const char *bi[] = {"ok","err","some","none","unit","json","map",
                             "str","list","err","option","result","int",
                             "float","time","re","csv","html","hash","enc",
                             "glob",NULL};
  for (int i = 0; bi[i] && np < 256; i++) pool[np++] = bi[i];
  char cand[512]; candidates_json(name, pool, np, cand, sizeof cand);
  sema_diag("error", "E_SEMA_001", n, "defined name",
    "declare it with let/mut, or check the spelling against candidates",
    cand, NULL, "undefined name '%s'", name);
}

/* builtin stdlib modules (M5): one entry per operation, module form
   like json.int; a local variable with the same name shadows it */
static int is_module_name(const char *name) {
  static const char *mods[] = {"json","map","str","list","err","option",
                               "result","int","float","time","re","csv",
                               "html","hash","enc","glob",NULL};
  for (int i = 0; mods[i]; i++) if (!strcmp(name, mods[i])) return 1;
  return 0;
}

static const char *module_names[] = {"json","map","str","list","err",
  "option","result","int","float","time","re","csv","html","hash",
  "enc","glob",NULL};

/* `yaml.parse(...)`: base is neither a variable nor a module.
   The plain undefined-name diagnostic taught nothing here (its
   candidates even suggested an unrelated module); list the
   module table so a zero-context reader can self-correct. */
static void undefined_module_diag(Node *base) {
  char cand[512];
  candidates_json(base->text, module_names, 16, cand, sizeof cand);
  sema_diag("error", "E_SEMA_001", base,
    "defined name or stdlib module",
    "stdlib modules are json/map/str/list/err/option/result/int/"
    "float/time/re/csv/html/hash/enc/glob; if you meant a "
    "value, declare it "
    "with let/mut first",
    cand, NULL,
    "undefined name '%s' (not a variable or stdlib module)",
    base->text);
}
static int is_undefined_base(Node *base) {
  return base->kind == N_IDENT && !var_lookup(intern(base->text)) &&
         !find_fn(intern(base->text)) && !is_module_name(base->text);
}
/* for-loop desugar temp (_for_xs_N): member/index on it with a
   non-List type means `for x in <non-List>`; report that, not
   the desugared .len/index failures. The _for_ prefix is
   reserved for compiler temps. */
static int is_for_temp(Node *base) {
  return base->kind == N_IDENT &&
         !strncmp(base->text, "_for_xs_", 8);
}
static void for_iter_diag(Node *n, Type *bt) {
  char bs[160]; type_str(bt, bs, sizeof bs);
  sema_diag("error", "E_SEMA_002", n, "List",
    "for x in xs iterates a List; wrap the value in a list or "
    "iterate a list you build (map.keys(m), str.split(...), ...)",
    NULL, NULL,
    "for loop cannot iterate %s; expected a List", bs);
}

/* member access (non-call); returns type */
static Type *check_member(Node *n) {
  Node *base = n->kids[0];
  const char *field = intern(n->text);
  if (base->kind == N_IDENT && !var_lookup(intern(base->text)) &&
      is_module_name(base->text)) {
    sema_diag("error", "E_SEMA_010", n, "call",
      "stdlib module members are functions; call them", NULL, NULL,
      "'%s.%s' is a function, not a value", base->text, field);
    return &ty_unknown;
  }
  if (is_undefined_base(base)) {
    undefined_module_diag(base);
    return &ty_unknown;
  }
  Type *bt = check_expr(base);
  if (bt->kind == TY_UNKNOWN) return &ty_unknown;
  if (is_for_temp(base) && bt->kind != TY_LIST) {
    for_iter_diag(n, bt);
    return !strcmp(field, "len") ? &ty_int : &ty_unknown;
  }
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
    if (!strcmp(bt->name, "Err") && !strcmp(field, "code")) return &ty_str;
    if (!strcmp(bt->name, "Err") && !strcmp(field, "message")) return &ty_str;
    if (!strcmp(bt->name, "Response") &&
        (!strcmp(field, "body") || !strcmp(field, "headers")))
      return &ty_str;
    if (!strcmp(bt->name, "Response") && !strcmp(field, "status")) return &ty_int;
    if (!strcmp(bt->name, "ProcResult") && !strcmp(field, "exit_code")) return &ty_int;
    if (!strcmp(bt->name, "ProcResult") && !strcmp(field, "stdout")) return &ty_str;
    if (!strcmp(bt->name, "ProcResult") && !strcmp(field, "stderr")) return &ty_str;
  }
  if (!strcmp(field, "len") &&
      (bt->kind == TY_STR || bt->kind == TY_BYTES || bt->kind == TY_LIST ||
       bt->kind == TY_MAP)) return &ty_int;
  if (!strcmp(field, "str") &&
      (is_numeric(bt) || bt->kind == TY_BOOL || bt->kind == TY_STR))
    return &ty_str;
  char bs[160]; type_str(bt, bs, sizeof bs);
  if (!strcmp(field, "str"))
    sema_diag("error", "E_SEMA_006", n, "Int, Float, Bool, or Str",
      ".str and f-string interpolation cover scalars only; "
      "format this value explicitly", NULL, NULL,
      "type %s has no member '%s'", bs, field);
  else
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
    if (is_undefined_base(base)) {
      undefined_module_diag(base);
      for (int i = 1; i < n->nkids; i++) check_expr(n->kids[i]);
      return &ty_unknown;
    }
    /* module calls: json.int(...), str.find(...), list.push(...) */
    if (base->kind == N_IDENT && !var_lookup(intern(base->text)) &&
        is_module_name(base->text)) {
      const char *mod = base->text;
      char what[64]; snprintf(what, sizeof what, "%s.%s", mod, m);
      Type *err_ty = ty_make(TY_NAMED, intern("Err"), NULL, NULL);
      if (!strcmp(mod, "map") && !strcmp(m, "empty")) {
        check_args(n, 1, NULL, 0, what);
        return ty_make(TY_MAP, "Map", &ty_unknown, &ty_unknown);
      }
      if (!strcmp(mod, "json")) {
        Type *want[2] = {&ty_str, &ty_str};
        if (!strcmp(m, "int")) { check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_int, err_ty); }
        if (!strcmp(m, "str")) { check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_str, err_ty); }
        if (!strcmp(m, "float")) { check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_float, err_ty); }
        if (!strcmp(m, "bool")) { check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_bool, err_ty); }
        Type *json_ty = ty_make(TY_NAMED, intern("Json"), NULL, NULL);
        if (!strcmp(m, "parse")) {
          Type *w[1] = {&ty_str};
          check_args(n, 1, w, 1, what);
          return ty_make(TY_RESULT, "Result", json_ty, err_ty);
        }
        if (!strcmp(m, "get")) {
          Type *w[2] = {json_ty, &ty_str};
          check_args(n, 1, w, 2, what);
          return ty_make(TY_RESULT, "Result", json_ty, err_ty);
        }
        if (!strcmp(m, "keys")) {
          Type *w[1] = {json_ty};
          check_args(n, 1, w, 1, what);
          return ty_make(TY_LIST, "List", &ty_str, NULL);
        }
        if (!strcmp(m, "len")) {
          Type *w[1] = {json_ty};
          check_args(n, 1, w, 1, what);
          return &ty_int;
        }
        if (!strcmp(m, "as_int") || !strcmp(m, "as_str") ||
            !strcmp(m, "as_float") || !strcmp(m, "as_bool")) {
          Type *w[1] = {json_ty};
          check_args(n, 1, w, 1, what);
          Type *inner = !strcmp(m, "as_int") ? &ty_int :
                        !strcmp(m, "as_str") ? &ty_str :
                        !strcmp(m, "as_float") ? &ty_float : &ty_bool;
          return ty_make(TY_RESULT, "Result", inner, err_ty);
        }
        if (!strcmp(m, "stringify") || !strcmp(m, "type_of")) {
          Type *w[1] = {json_ty};
          check_args(n, 1, w, 1, what);
          return &ty_str;
        }
        if (!strcmp(m, "is_null")) {
          Type *w[1] = {json_ty};
          check_args(n, 1, w, 1, what);
          return &ty_bool;
        }
        if (!strcmp(m, "from_str") || !strcmp(m, "from_int") ||
            !strcmp(m, "from_float") || !strcmp(m, "from_bool")) {
          Type *w[1] = {!strcmp(m, "from_str") ? &ty_str :
                        !strcmp(m, "from_int") ? &ty_int :
                        !strcmp(m, "from_float") ? &ty_float : &ty_bool};
          check_args(n, 1, w, 1, what);
          return json_ty;
        }
        if (!strcmp(m, "null") || !strcmp(m, "object")) {
          check_args(n, 1, NULL, 0, what);
          return json_ty;
        }
        if (!strcmp(m, "array")) {
          Type *w[1] = {ty_make(TY_LIST, "List", json_ty, NULL)};
          check_args(n, 1, w, 1, what);
          return json_ty;
        }
        if (!strcmp(m, "put")) {
          Type *w[3] = {json_ty, &ty_str, json_ty};
          check_args(n, 1, w, 3, what);
          return ty_make(TY_RESULT, "Result", json_ty, err_ty);
        }
        if (!strcmp(m, "stringify_pretty")) {
          Type *w[2] = {json_ty, &ty_int};
          check_args(n, 1, w, 2, what);
          return &ty_str;
        }
        if (!strcmp(m, "items")) {
          Type *w[1] = {json_ty};
          check_args(n, 1, w, 1, what);
          return ty_make(TY_LIST, "List", json_ty, NULL);
        }
        if (!strcmp(m, "get_int") || !strcmp(m, "get_str") ||
            !strcmp(m, "get_float") || !strcmp(m, "get_bool")) {
          Type *w[2] = {json_ty, &ty_str};
          check_args(n, 1, w, 2, what);
          Type *inner = !strcmp(m, "get_int") ? &ty_int :
                        !strcmp(m, "get_str") ? &ty_str :
                        !strcmp(m, "get_float") ? &ty_float : &ty_bool;
          return ty_make(TY_RESULT, "Result", inner, err_ty);
        }
      }
      if (!strcmp(mod, "str")) {
        if (!strcmp(m, "find")) {
          Type *want[3] = {&ty_str, &ty_str, &ty_int};
          check_args(n, 1, want, 3, what);
          return &ty_int;
        }
        if (!strcmp(m, "slice")) {
          Type *want[3] = {&ty_str, &ty_int, &ty_int};
          check_args(n, 1, want, 3, what);
          return &ty_str;
        }
        if (!strcmp(m, "byte_at")) {
          Type *want[2] = {&ty_str, &ty_int};
          check_args(n, 1, want, 2, what);
          return &ty_int;
        }
        if (!strcmp(m, "intern") || !strcmp(m, "copy")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return &ty_str;
        }
        if (!strcmp(m, "to_int")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return ty_make(TY_RESULT, "Result", &ty_int, err_ty);
        }
      }
      if (!strcmp(mod, "str")) {
        if (!strcmp(m, "split")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return ty_make(TY_LIST, "List", &ty_str, NULL);
        }
        if (!strcmp(m, "trim")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return &ty_str;
        }
        if (!strcmp(m, "contains")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return &ty_bool;
        }
        if (!strcmp(m, "to_float")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return ty_make(TY_RESULT, "Result", &ty_float, err_ty);
        }
        if (!strcmp(m, "join")) {
          Type *list_str = ty_make(TY_LIST, "List", &ty_str, NULL);
          Type *want[2] = {list_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return &ty_str;
        }
        if (!strcmp(m, "replace")) {
          Type *want[3] = {&ty_str, &ty_str, &ty_str};
          check_args(n, 1, want, 3, what);
          return &ty_str;
        }
        if (!strcmp(m, "lower") || !strcmp(m, "upper")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return &ty_str;
        }
        if (!strcmp(m, "starts_with") || !strcmp(m, "ends_with")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return &ty_bool;
        }
        if (!strcmp(m, "split_whitespace")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return ty_make(TY_LIST, "List", &ty_str, NULL);
        }
        if (!strcmp(m, "pad_left") || !strcmp(m, "pad_right")) {
          Type *want[3] = {&ty_str, &ty_int, &ty_str};
          check_args(n, 1, want, 3, what);
          return &ty_str;
        }
        if (!strcmp(m, "repeat")) {
          Type *want[2] = {&ty_str, &ty_int};
          check_args(n, 1, want, 2, what);
          return &ty_str;
        }
        if (!strcmp(m, "format")) {
          Type *list_str = ty_make(TY_LIST, "List", &ty_str, NULL);
          Type *want[2] = {&ty_str, list_str};
          check_args(n, 1, want, 2, what);
          return &ty_str;
        }
        if (!strcmp(m, "char_len")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return &ty_int;
        }
        if (!strcmp(m, "char_slice")) {
          Type *want[3] = {&ty_str, &ty_int, &ty_int};
          check_args(n, 1, want, 3, what);
          return &ty_str;
        }
      }
      if (!strcmp(mod, "int")) {
        if (!strcmp(m, "to_float")) {
          Type *want[1] = {&ty_int};
          check_args(n, 1, want, 1, what);
          return &ty_float;
        }
        if (!strcmp(m, "abs")) {
          Type *want[1] = {&ty_int};
          check_args(n, 1, want, 1, what);
          return &ty_int;
        }
        if (!strcmp(m, "min") || !strcmp(m, "max")) {
          Type *want[2] = {&ty_int, &ty_int};
          check_args(n, 1, want, 2, what);
          return &ty_int;
        }
      }
      if (!strcmp(mod, "float")) {
        if (!strcmp(m, "to_int")) {
          Type *want[1] = {&ty_float};
          check_args(n, 1, want, 1, what);
          return &ty_int;
        }
        if (!strcmp(m, "format_fixed") ||
            !strcmp(m, "format_signed")) {
          Type *want[2] = {&ty_float, &ty_int};
          check_args(n, 1, want, 2, what);
          return &ty_str;
        }
        if (!strcmp(m, "abs") || !strcmp(m, "floor") ||
            !strcmp(m, "ceil") || !strcmp(m, "sqrt")) {
          Type *want[1] = {&ty_float};
          check_args(n, 1, want, 1, what);
          return &ty_float;
        }
        if (!strcmp(m, "min") || !strcmp(m, "max")) {
          Type *want[2] = {&ty_float, &ty_float};
          check_args(n, 1, want, 2, what);
          return &ty_float;
        }
        if (!strcmp(m, "round")) {
          Type *want[2] = {&ty_float, &ty_int};
          check_args(n, 1, want, 2, what);
          return &ty_float;
        }
      }
      if (!strcmp(mod, "list") &&
          (!strcmp(m, "push") || !strcmp(m, "sort") ||
           !strcmp(m, "sort_by") || !strcmp(m, "slice") ||
           !strcmp(m, "reverse") || !strcmp(m, "remove") ||
           !strcmp(m, "contains") || !strcmp(m, "index_of") ||
           !strcmp(m, "unique") || !strcmp(m, "sum") ||
           !strcmp(m, "min") || !strcmp(m, "max"))) {
        if (n->nkids < 2) {
          check_args(n, 1, NULL,
                     !strcmp(m, "slice") ? 3 :
                     (!strcmp(m, "sort") || !strcmp(m, "reverse") ||
                      !strcmp(m, "unique") || !strcmp(m, "sum") ||
                      !strcmp(m, "min") || !strcmp(m, "max")) ? 1 : 2,
                     what);
          return &ty_unknown;
        }
        Type *lt = check_expr(n->kids[1]);
        if (lt->kind != TY_LIST && lt->kind != TY_UNKNOWN)
          sema_diag("error", "E_SEMA_002", n->kids[1], "List",
            "list functions take a List as first argument",
            NULL, NULL, "%s: expected List, found non-List", what);
        if (!strcmp(m, "slice") || !strcmp(m, "reverse") ||
            !strcmp(m, "remove") || !strcmp(m, "contains") ||
            !strcmp(m, "index_of") || !strcmp(m, "unique") ||
            !strcmp(m, "sum") || !strcmp(m, "min") ||
            !strcmp(m, "max")) {
          int nargs = !strcmp(m, "slice") ? 3 :
                      (!strcmp(m, "reverse") ||
                       !strcmp(m, "unique") || !strcmp(m, "sum") ||
                       !strcmp(m, "min") || !strcmp(m, "max")) ? 1 : 2;
          if (n->nkids != nargs + 1) {
            const char *exp = nargs == 3 ? "three arguments" :
                              nargs == 1 ? "one argument" :
                                           "two arguments";
            const char *hint =
              !strcmp(m, "slice")
                ? "list.slice(xs, start, end) clamps like str.slice" :
              !strcmp(m, "reverse")
                ? "list.reverse(xs) returns a new list in reverse order" :
              !strcmp(m, "remove")
                ? "list.remove(xs, index) returns a new list "
                  "without that element" :
              !strcmp(m, "index_of")
                ? "list.index_of(xs, value) returns the first "
                  "index or -1" :
              !strcmp(m, "unique")
                ? "list.unique(xs) keeps first occurrences" :
              (!strcmp(m, "sum") || !strcmp(m, "min") ||
               !strcmp(m, "max"))
                ? "list.sum/min/max(xs) aggregate a List<Int> or "
                  "List<Float>" :
                  "list.contains(xs, value) tests deep equality";
            sema_diag("error", "E_SEMA_003", n, exp, hint, NULL, NULL,
              "%s takes %d argument(s), found %d", what, nargs,
              n->nkids - 1);
          }
          if (n->nkids > 2) {
            Type *vt = check_expr(n->kids[2]);
            char label[96];
            if (!strcmp(m, "slice") || !strcmp(m, "remove")) {
              snprintf(label, sizeof label, "%s index", what);
              expect_type(n->kids[2], &ty_int, vt, label);
            }
            if ((!strcmp(m, "contains") || !strcmp(m, "index_of")) &&
                lt->kind == TY_LIST) {
              snprintf(label, sizeof label, "%s value", what);
              expect_type(n->kids[2], lt->a, vt, label);
            }
          }
          if (!strcmp(m, "slice") && n->nkids > 3)
            expect_type(n->kids[3], &ty_int, check_expr(n->kids[3]),
                        "list.slice end");
          for (int i = nargs + 1; i < n->nkids; i++) check_expr(n->kids[i]);
          if (!strcmp(m, "contains")) return &ty_bool;
          if (!strcmp(m, "index_of")) return &ty_int;
          if (!strcmp(m, "sum") || !strcmp(m, "min") ||
              !strcmp(m, "max")) {
            if (lt->kind == TY_LIST && lt->a->kind != TY_INT &&
                lt->a->kind != TY_FLOAT && lt->a->kind != TY_UNKNOWN) {
              char es[160]; type_str(lt->a, es, sizeof es);
              sema_diag("error", "E_SEMA_002", n->kids[1],
                "List<Int> or List<Float>",
                "list.sum/min/max aggregate numbers only",
                NULL, NULL, "%s does not aggregate List<%s>", what, es);
              return &ty_unknown;
            }
            return lt->kind == TY_LIST && lt->a->kind == TY_FLOAT
                     ? &ty_float : &ty_int;
          }
          return lt->kind == TY_LIST ? lt
            : ty_make(TY_LIST, "List", &ty_unknown, NULL);
        }
        if (!strcmp(m, "sort_by")) {
          if (n->nkids != 3)
            sema_diag("error", "E_SEMA_003", n, "two arguments",
              "list.sort_by(xs, keys) sorts xs by parallel Int/Str keys",
              NULL, NULL, "list.sort_by takes 2 argument(s), found %d",
              n->nkids - 1);
          if (n->nkids > 2) {
            Type *kt = check_expr(n->kids[2]);
            if (kt->kind != TY_LIST && kt->kind != TY_UNKNOWN)
              sema_diag("error", "E_SEMA_002", n->kids[2],
                "List<Int> or List<Str>",
                "list.sort_by keys must be a List<Int> or List<Str>",
                NULL, NULL, "list.sort_by: expected List keys, found non-List");
            else if (kt->kind == TY_LIST && kt->a->kind != TY_INT &&
                     kt->a->kind != TY_STR && kt->a->kind != TY_UNKNOWN) {
              char es[160]; type_str(kt->a, es, sizeof es);
              sema_diag("error", "E_SEMA_002", n->kids[2],
                "List<Int> or List<Str>",
                "list.sort_by keys must be Int or Str",
                NULL, NULL, "list.sort_by does not sort by List<%s>", es);
            }
          }
          for (int i = 3; i < n->nkids; i++) check_expr(n->kids[i]);
          return lt->kind == TY_LIST ? lt
            : ty_make(TY_LIST, "List", &ty_unknown, NULL);
        }
        if (!strcmp(m, "push")) {
          if (n->nkids != 3)
            sema_diag("error", "E_SEMA_003", n, "two arguments",
              "list.push(xs, value) returns the updated list; assign it back",
              NULL, NULL, "list.push takes 2 argument(s), found %d",
              n->nkids - 1);
          if (n->nkids > 2) {
            Type *vt = check_expr(n->kids[2]);
            if (lt->kind == TY_LIST)
              expect_type(n->kids[2], lt->a, vt, "list.push value");
          }
          for (int i = 3; i < n->nkids; i++) check_expr(n->kids[i]);
          return lt->kind == TY_LIST ? lt
            : ty_make(TY_LIST, "List", &ty_unknown, NULL);
        }
        if (n->nkids != 2)
          sema_diag("error", "E_SEMA_003", n, "one argument",
            "list.sort(xs) returns a new sorted list", NULL, NULL,
            "list.sort takes 1 argument, found %d", n->nkids - 1);
        for (int i = 2; i < n->nkids; i++) check_expr(n->kids[i]);
        if (lt->kind == TY_LIST && lt->a->kind != TY_INT &&
            lt->a->kind != TY_STR && lt->a->kind != TY_UNKNOWN) {
          char es[160]; type_str(lt->a, es, sizeof es);
          sema_diag("error", "E_SEMA_002", n->kids[1], "List<Int> or List<Str>",
            "only Int and Str lists sort; sort keys and look values up",
            NULL, NULL, "list.sort does not sort List<%s>", es);
        }
        return lt->kind == TY_LIST ? lt
          : ty_make(TY_LIST, "List", &ty_unknown, NULL);
      }
      if (!strcmp(mod, "map") &&
          (!strcmp(m, "put") || !strcmp(m, "put_in_place"))) {
        if (n->nkids < 2) {
          check_args(n, 1, NULL, 3, what);
          return &ty_unknown;
        }
        Type *mt = check_expr(n->kids[1]);
        if (mt->kind != TY_MAP && mt->kind != TY_UNKNOWN) {
          char hint[128];
          snprintf(hint, sizeof hint,
                   "%s takes a Map as first argument", what);
          sema_diag("error", "E_SEMA_002", n->kids[1], "Map", hint,
            NULL, NULL, "%s: expected Map, found non-Map", what);
        }
        if (n->nkids != 4) {
          char hint[128];
          snprintf(hint, sizeof hint,
            "%s(m, key, value) returns the updated map; assign it back",
            what);
          sema_diag("error", "E_SEMA_003", n, "three arguments", hint,
            NULL, NULL, "%s takes 3 argument(s), found %d", what,
            n->nkids - 1);
        }
        if (n->nkids > 2) {
          char label[96];
          snprintf(label, sizeof label, "%s key", what);
          expect_type(n->kids[2], &ty_str, check_expr(n->kids[2]),
                      label);
        }
        if (n->nkids > 3) {
          Type *vt = check_expr(n->kids[3]);
          if (mt->kind == TY_MAP) {
            char label[96];
            snprintf(label, sizeof label, "%s value", what);
            expect_type(n->kids[3], mt->b, vt, label);
          }
        }
        for (int i = 4; i < n->nkids; i++) check_expr(n->kids[i]);
        return mt->kind == TY_MAP ? mt
          : ty_make(TY_MAP, "Map", &ty_str, &ty_unknown);
      }
      if (!strcmp(mod, "map") && !strcmp(m, "keys")) {
        if (n->nkids < 2) {
          check_args(n, 1, NULL, 1, what);
          return ty_make(TY_LIST, "List", &ty_str, NULL);
        }
        Type *mt = check_expr(n->kids[1]);
        if (mt->kind != TY_MAP && mt->kind != TY_UNKNOWN)
          sema_diag("error", "E_SEMA_002", n->kids[1], "Map",
            "map.keys takes a Map", NULL, NULL,
            "map.keys: expected Map, found non-Map");
        if (n->nkids != 2)
          sema_diag("error", "E_SEMA_003", n, "one argument",
            "map.keys(m) returns the keys sorted ascending", NULL, NULL,
            "map.keys takes 1 argument, found %d", n->nkids - 1);
        for (int i = 2; i < n->nkids; i++) check_expr(n->kids[i]);
        return ty_make(TY_LIST, "List", &ty_str, NULL);
      }
      if (!strcmp(mod, "map") &&
          (!strcmp(m, "values") || !strcmp(m, "keys_by_value") ||
           !strcmp(m, "remove") || !strcmp(m, "bump") ||
           !strcmp(m, "bump_in_place"))) {
        int nargs = (!strcmp(m, "values") ||
                     !strcmp(m, "keys_by_value")) ? 1 :
                    !strcmp(m, "remove") ? 2 : 3;
        if (n->nkids < 2) {
          check_args(n, 1, NULL, nargs, what);
          return &ty_unknown;
        }
        Type *mt = check_expr(n->kids[1]);
        if (mt->kind != TY_MAP && mt->kind != TY_UNKNOWN)
          sema_diag("error", "E_SEMA_002", n->kids[1], "Map",
            "map functions take a Map as first argument",
            NULL, NULL, "%s: expected Map, found non-Map", what);
        if ((!strcmp(m, "bump") || !strcmp(m, "bump_in_place") ||
             !strcmp(m, "keys_by_value")) &&
            mt->kind == TY_MAP && mt->b->kind != TY_INT &&
            mt->b->kind != TY_UNKNOWN) {
          char es[160]; type_str(mt->b, es, sizeof es);
          sema_diag("error", "E_SEMA_002", n->kids[1], "Map<Str, Int>",
            "map.bump/bump_in_place/keys_by_value count Int values (Counter)",
            NULL, NULL, "%s: expected Map<Str, Int>, found Map<Str, %s>",
            what, es);
        }
        if (n->nkids != nargs + 1) {
          const char *exp = nargs == 1 ? "one argument" :
                            nargs == 2 ? "two arguments" :
                                         "three arguments";
          const char *hint =
            !strcmp(m, "values")
              ? "map.values(m) returns values in ascending key order" :
            !strcmp(m, "keys_by_value")
              ? "map.keys_by_value(m) orders keys by Int value "
                "descending, ties by key" :
            !strcmp(m, "remove")
              ? "map.remove(m, key) returns a new map without the key" :
                NULL;
          char bump_hint[128];
          if (!hint) {
            snprintf(bump_hint, sizeof bump_hint,
                     "%s(m, key, by) adds by to the Int count", what);
            hint = bump_hint;
          }
          sema_diag("error", "E_SEMA_003", n, exp, hint, NULL, NULL,
            "%s takes %d argument(s), found %d", what, nargs,
            n->nkids - 1);
        }
        if (n->nkids > 2) {
          char label[96];
          snprintf(label, sizeof label, "%s key", what);
          expect_type(n->kids[2], &ty_str, check_expr(n->kids[2]),
                      label);
        }
        if (n->nkids > 3) {
          char label[96];
          snprintf(label, sizeof label, "%s by", what);
          expect_type(n->kids[3], &ty_int, check_expr(n->kids[3]),
                      label);
        }
        for (int i = nargs + 1; i < n->nkids; i++) check_expr(n->kids[i]);
        if (!strcmp(m, "values"))
          return ty_make(TY_LIST, "List",
                         mt->kind == TY_MAP ? mt->b : &ty_unknown, NULL);
        if (!strcmp(m, "keys_by_value"))
          return ty_make(TY_LIST, "List", &ty_str, NULL);
        return mt->kind == TY_MAP ? mt
          : ty_make(TY_MAP, "Map", &ty_str, &ty_unknown);
      }
      if (!strcmp(mod, "err") && !strcmp(m, "make")) {
        Type *want[2] = {&ty_str, &ty_str};
        check_args(n, 1, want, 2, what);
        return err_ty;
      }
      if (!strcmp(mod, "option") && (!strcmp(m, "or") ||
          !strcmp(m, "is_some") || !strcmp(m, "is_none") ||
          !strcmp(m, "unwrap"))) {
        if (n->nkids < 2) {
          check_args(n, 1, NULL, !strcmp(m, "or") ? 2 : 1, what);
          return &ty_unknown;
        }
        Type *ot = check_expr(n->kids[1]);
        if (ot->kind != TY_OPTION && ot->kind != TY_UNKNOWN)
          sema_diag("error", "E_SEMA_002", n->kids[1], "Option",
            "option functions take an Option as first argument",
            NULL, NULL, "%s: expected Option, found non-Option", what);
        if (strcmp(m, "or")) {
          if (n->nkids != 2)
            sema_diag("error", "E_SEMA_003", n, "one argument",
              !strcmp(m, "unwrap")
                ? "option.unwrap(opt) yields the value, panicking "
                  "on none"
                : "option.is_some(opt) / option.is_none(opt) test "
                  "an Option",
              NULL, NULL, "%s takes 1 argument, found %d", what,
              n->nkids - 1);
          for (int i = 2; i < n->nkids; i++) check_expr(n->kids[i]);
          if (!strcmp(m, "unwrap"))
            return ot->kind == TY_OPTION ? ot->a : &ty_unknown;
          return &ty_bool;
        }
        if (n->nkids != 3)
          sema_diag("error", "E_SEMA_003", n, "two arguments",
            "option.or(opt, fallback) yields the value or the fallback",
            NULL, NULL, "option.or takes 2 argument(s), found %d",
            n->nkids - 1);
        if (n->nkids > 2) {
          Type *vt = check_expr(n->kids[2]);
          if (ot->kind == TY_OPTION)
            expect_type(n->kids[2], ot->a, vt, "option.or fallback");
        }
        for (int i = 3; i < n->nkids; i++) check_expr(n->kids[i]);
        return ot->kind == TY_OPTION ? ot->a : &ty_unknown;
      }
      if (!strcmp(mod, "result") && (!strcmp(m, "is_ok") ||
          !strcmp(m, "error"))) {
        if (n->nkids < 2) {
          check_args(n, 1, NULL, 1, what);
          return &ty_bool;
        }
        Type *rt = check_expr(n->kids[1]);
        if (rt->kind != TY_RESULT && rt->kind != TY_UNKNOWN)
          sema_diag("error", "E_SEMA_002", n->kids[1], "Result",
            "result functions take a Result as first argument",
            NULL, NULL, "%s: expected Result, found non-Result", what);
        if (n->nkids != 2)
          sema_diag("error", "E_SEMA_003", n, "one argument",
            !strcmp(m, "error")
              ? "result.error(r) yields the Err as an Option "
                "for log-and-continue"
              : "result.is_ok(r) tests whether a Result is Ok",
            NULL, NULL, "%s takes 1 argument, found %d", what,
            n->nkids - 1);
        for (int i = 2; i < n->nkids; i++) check_expr(n->kids[i]);
        if (!strcmp(m, "error"))
          return ty_make(TY_OPTION, "Option",
                         rt->kind == TY_RESULT ? rt->b : &ty_unknown,
                         NULL);
        return &ty_bool;
      }
      if (!strcmp(mod, "time")) {
        if (!strcmp(m, "format")) {
          Type *want[2] = {&ty_int, &ty_str};
          check_args(n, 1, want, 2, what);
          return &ty_str;
        }
        if (!strcmp(m, "parse")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_int, err_ty);
        }
        if (!strcmp(m, "format_offset")) {
          Type *want[3] = {&ty_int, &ty_str, &ty_int};
          check_args(n, 1, want, 3, what);
          return &ty_str;
        }
        if (!strcmp(m, "parse_offset")) {
          Type *want[3] = {&ty_str, &ty_str, &ty_int};
          check_args(n, 1, want, 3, what);
          return ty_make(TY_RESULT, "Result", &ty_int, err_ty);
        }
      }
      if (!strcmp(mod, "re")) {
        if (!strcmp(m, "find_all")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result",
                         ty_make(TY_LIST, "List", &ty_str, NULL), err_ty);
        }
        if (!strcmp(m, "is_match")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_bool, err_ty);
        }
        if (!strcmp(m, "replace")) {
          Type *want[3] = {&ty_str, &ty_str, &ty_str};
          check_args(n, 1, want, 3, what);
          return ty_make(TY_RESULT, "Result", &ty_str, err_ty);
        }
        if (!strcmp(m, "captures")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result",
                         ty_make(TY_LIST, "List", &ty_str, NULL), err_ty);
        }
        if (!strcmp(m, "find_captures")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result",
                         ty_make(TY_LIST, "List",
                                 ty_make(TY_LIST, "List", &ty_str, NULL),
                                 NULL),
                         err_ty);
        }
      }
      if (!strcmp(mod, "csv")) {
        if (!strcmp(m, "parse")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return ty_make(TY_RESULT, "Result",
                         ty_make(TY_LIST, "List",
                                 ty_make(TY_LIST, "List", &ty_str, NULL),
                                 NULL),
                         err_ty);
        }
        if (!strcmp(m, "format_row")) {
          Type *want[1] = {ty_make(TY_LIST, "List", &ty_str, NULL)};
          check_args(n, 1, want, 1, what);
          return &ty_str;
        }
      }
      if (!strcmp(mod, "html")) {
        if (!strcmp(m, "unescape") || !strcmp(m, "strip_tags")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return &ty_str;
        }
      }
      if (!strcmp(mod, "hash")) {
        if (!strcmp(m, "sha256") || !strcmp(m, "sha1") ||
            !strcmp(m, "md5")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return &ty_str;
        }
        if (!strcmp(m, "hmac_sha256") || !strcmp(m, "hmac_sha1")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return &ty_str;
        }
      }
      if (!strcmp(mod, "enc")) {
        if (!strcmp(m, "base64_encode") ||
            !strcmp(m, "base64_url_encode") ||
            !strcmp(m, "hex_encode") || !strcmp(m, "url_encode")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return &ty_str;
        }
        if (!strcmp(m, "base64_decode") ||
            !strcmp(m, "base64_url_decode") ||
            !strcmp(m, "hex_decode") || !strcmp(m, "url_decode")) {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
          return ty_make(TY_RESULT, "Result", &ty_str, err_ty);
        }
      }
      if (!strcmp(mod, "glob")) {
        if (!strcmp(m, "match")) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
          return ty_make(TY_RESULT, "Result", &ty_bool, err_ty);
        }
      }
      static const char *pool[] = {"int","str","float","bool","empty","put",
        "keys","find","slice","byte_at","intern","to_int","push","sort",
        "make","or","is_ok","split","trim","contains","join","to_float",
        "sort_by","parse","get","len","as_int","as_str","as_float",
        "as_bool","format_fixed","replace","lower","upper","starts_with",
        "ends_with","split_whitespace","reverse","remove","index_of",
        "stringify","type_of","is_null","from_str","from_int",
        "from_float","from_bool","null","object","array","error",
        "is_some","is_none","format","find_all","is_match",
        "stringify_pretty","items","get_int","get_str","get_float",
        "get_bool","pad_left","pad_right","repeat","abs","min","max",
        "floor","ceil","sqrt","round","format_signed","unique","sum",
        "bump","values","keys_by_value","captures","find_captures",
        "unescape","strip_tags","format_row","char_len","char_slice",
        "format_offset","parse_offset","copy","put_in_place",
        "bump_in_place", "unwrap", "sha256", "sha1", "md5",
        "hmac_sha256", "hmac_sha1", "base64_encode", "base64_decode",
        "base64_url_encode", "base64_url_decode", "hex_encode",
        "hex_decode", "url_encode", "url_decode", "match"};
      char cand[512];
      candidates_json(m, pool, (int)(sizeof pool / sizeof pool[0]),
                      cand, sizeof cand);
      sema_diag("error", "E_SEMA_006", callee, "known module function",
        "json: int/str/float/bool/parse/get/keys/len/as_int/as_str/"
        "as_float/as_bool/stringify/stringify_pretty/type_of/is_null/"
        "from_str/from_int/from_float/from_bool/null/object/array/put/"
        "items/get_int/get_str/get_float/get_bool; str: find/slice/copy/"
        "byte_at/intern/to_int/to_float/split/trim/contains/join/"
        "replace/lower/upper/starts_with/ends_with/split_whitespace/"
        "pad_left/pad_right/repeat/format/char_len/char_slice; "
        "list: push/sort/sort_by/slice/reverse/remove/contains/"
        "index_of/unique/sum/min/max; map: empty/put/put_in_place/"
        "keys/values/remove/bump/bump_in_place/keys_by_value; "
        "err: make; option: "
        "or/is_some/is_none/unwrap; result: is_ok/error; int: to_float/abs/"
        "min/max; float: to_int/format_fixed/format_signed/abs/min/"
        "max/floor/ceil/round/sqrt; time: "
        "format/parse/format_offset/parse_offset; re: "
        "find_all/is_match/replace/captures/find_captures; csv: "
        "parse/format_row; html: unescape/strip_tags; hash: "
        "sha256/sha1/md5/hmac_sha256/hmac_sha1; enc: "
        "base64_encode/base64_decode/base64_url_encode/"
        "base64_url_decode/hex_encode/hex_decode/url_encode/"
        "url_decode; glob: match",
        cand, NULL, "unknown function '%s.%s'", mod, m);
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
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Net") &&
        !strcmp(m, "request")) {
      Type *want[4] = {&ty_str, &ty_str, &ty_str,
                       ty_make(TY_LIST, "List", &ty_str, NULL)};
      check_args(n, 1, want, 4, "Net.request");
      require_effect("net", n, "Net.request");
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_NAMED, intern("Response"), NULL, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Net") &&
        !strcmp(m, "open_session")) {
      Type *want[5] = {&ty_int, &ty_int, &ty_int, &ty_int, &ty_int};
      check_args(n, 1, want, 5, "Net.open_session");
      require_effect("net", n, "Net.open_session");
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_NAMED, intern("NetSession"), NULL, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "NetSession") &&
        (!strcmp(m, "get") || !strcmp(m, "request") ||
         !strcmp(m, "close") || !strcmp(m, "open_cursor_pager") ||
         !strcmp(m, "open_page_pager"))) {
      char what[64];
      snprintf(what, sizeof what, "NetSession.%s", m ? m : "");
      if (!strcmp(m, "get")) {
        Type *want[1] = {&ty_str};
        check_args(n, 1, want, 1, what);
      } else if (!strcmp(m, "request")) {
        Type *want[4] = {&ty_str, &ty_str, &ty_str,
                         ty_make(TY_LIST, "List", &ty_str, NULL)};
        check_args(n, 1, want, 4, what);
      } else if (!strcmp(m, "close")) {
        check_args(n, 1, NULL, 0, what);
      } else if (!strcmp(m, "open_cursor_pager")) {
        Type *want[5] = {&ty_str, &ty_str, &ty_str, &ty_int, &ty_int};
        check_args(n, 1, want, 5, what);
      } else {
        Type *want[5] = {&ty_str, &ty_int, &ty_str, &ty_int, &ty_int};
        check_args(n, 1, want, 5, what);
      }
      require_effect("net", n, what);
      if (!strcmp(m, "close"))
        return ty_make(TY_RESULT, "Result", &ty_unit,
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      if (!strcmp(m, "open_cursor_pager") ||
          !strcmp(m, "open_page_pager"))
        return ty_make(TY_RESULT, "Result",
                       ty_make(TY_NAMED, intern("Pager"), NULL, NULL),
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_NAMED, intern("Response"), NULL, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Pager") &&
        (!strcmp(m, "next_page") || !strcmp(m, "close"))) {
      char what[64];
      snprintf(what, sizeof what, "Pager.%s", m ? m : "");
      check_args(n, 1, NULL, 0, what);
      require_effect("net", n, what);
      if (!strcmp(m, "close"))
        return ty_make(TY_RESULT, "Result", &ty_unit,
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_OPTION, "Option",
                             ty_make(TY_NAMED, intern("Response"),
                                     NULL, NULL), NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(m, "narrow") &&
        (!strcmp(bt->name, "Net") || !strcmp(bt->name, "IoRead") ||
         !strcmp(bt->name, "IoWrite") ||
         !strcmp(bt->name, "IoReadDir") ||
         !strcmp(bt->name, "IoWriteDir") ||
         !strcmp(bt->name, "Proc"))) {
      Type *want[1] = {&ty_str};
      char what[64];
      snprintf(what, sizeof what, "%s.narrow", bt->name);
      check_args(n, 1, want, 1, what);
      const char *eff = !strcmp(bt->name, "Net") ? "net" :
        (!strcmp(bt->name, "IoRead") ||
         !strcmp(bt->name, "IoReadDir")) ? "io.read" :
        !strcmp(bt->name, "Proc") ? "proc" : "io.write";
      require_effect(eff, n, what);
      return ty_make(TY_RESULT, "Result", bt,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoWrite") &&
        (!strcmp(m, "write") || !strcmp(m, "append"))) {
      Type *want[1] = {&ty_str};
      char what[64]; snprintf(what, sizeof what, "IoWrite.%s", m);
      check_args(n, 1, want, 1, what);
      require_effect("io.write", n, what);
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoWrite") &&
        !strcmp(m, "remove")) {
      check_args(n, 1, NULL, 0, "IoWrite.remove");
      require_effect("io.write", n, "IoWrite.remove");
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoRead") && !strcmp(m, "read")) {
      check_args(n, 1, NULL, 0, "IoRead.read");
      require_effect("io.read", n, "IoRead.read");
      return ty_make(TY_RESULT, "Result", &ty_str,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoReadDir") && !strcmp(m, "read")) {
      Type *want[1] = {&ty_str};
      check_args(n, 1, want, 1, "IoReadDir.read");
      require_effect("io.read", n, "IoReadDir.read");
      return ty_make(TY_RESULT, "Result", &ty_str,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoReadDir") &&
        !strcmp(m, "list_dir")) {
      Type *want[1] = {&ty_str};
      check_args(n, 1, want, 1, "IoReadDir.list_dir");
      require_effect("io.read", n, "IoReadDir.list_dir");
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_LIST, "List", &ty_str, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoReadDir") &&
        !strcmp(m, "walk")) {
      Type *want[3] = {&ty_str, &ty_int, &ty_int};
      check_args(n, 1, want, 3, "IoReadDir.walk");
      require_effect("io.read", n, "IoReadDir.walk");
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_LIST, "List", &ty_str, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoWriteDir") &&
        (!strcmp(m, "write") || !strcmp(m, "append") ||
         !strcmp(m, "rename"))) {
      Type *want[2] = {&ty_str, &ty_str};
      char what[64]; snprintf(what, sizeof what, "IoWriteDir.%s", m);
      check_args(n, 1, want, 2, what);
      require_effect("io.write", n, what);
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoWriteDir") &&
        !strcmp(m, "remove")) {
      Type *want[1] = {&ty_str};
      check_args(n, 1, want, 1, "IoWriteDir.remove");
      require_effect("io.write", n, "IoWriteDir.remove");
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoReadDir") &&
        (!strcmp(m, "realpath") || !strcmp(m, "stat") ||
         !strcmp(m, "stat_size") || !strcmp(m, "stat_mtime"))) {
      Type *want[1] = {&ty_str};
      char what[64]; snprintf(what, sizeof what, "IoReadDir.%s", m ? m : "");
      check_args(n, 1, want, 1, what);
      require_effect("io.read", n, what);
      return ty_make(TY_RESULT, "Result",
                     !strcmp(m, "realpath") ? &ty_str : &ty_int,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "IoWriteDir") &&
        !strcmp(m, "mkdir")) {
      Type *want[1] = {&ty_str};
      check_args(n, 1, want, 1, "IoWriteDir.mkdir");
      require_effect("io.write", n, "IoWriteDir.mkdir");
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    /* round 6 streaming handles / atomic write / lock */
    if (bt->kind == TY_NAMED &&
        ((!strcmp(bt->name, "IoRead") && !strcmp(m, "open_reader")) ||
         (!strcmp(bt->name, "IoReadDir") &&
          !strcmp(m, "open_reader")))) {
      char what[64];
      snprintf(what, sizeof what, "%s.open_reader", bt->name);
      if (!strcmp(bt->name, "IoReadDir")) {
        Type *want[1] = {&ty_str};
        check_args(n, 1, want, 1, what);
      } else {
        check_args(n, 1, NULL, 0, what);
      }
      require_effect("io.read", n, what);
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_NAMED, intern("Reader"), NULL, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Reader") &&
        (!strcmp(m, "next_line") || !strcmp(m, "read_chunk") ||
         !strcmp(m, "next_lines") || !strcmp(m, "close"))) {
      char what[64];
      snprintf(what, sizeof what, "Reader.%s", m);
      if (!strcmp(m, "read_chunk") || !strcmp(m, "next_lines")) {
        Type *want[1] = {&ty_int};
        check_args(n, 1, want, 1, what);
      } else {
        check_args(n, 1, NULL, 0, what);
      }
      require_effect("io.read", n, what);
      if (!strcmp(m, "close"))
        return ty_make(TY_RESULT, "Result", &ty_unit,
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      if (!strcmp(m, "next_lines"))
        return ty_make(TY_RESULT, "Result",
                       ty_make(TY_LIST, "List", &ty_str, NULL),
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_OPTION, "Option", &ty_str, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED &&
        (!strcmp(bt->name, "IoWrite") ||
         !strcmp(bt->name, "IoWriteDir")) &&
        (!strcmp(m, "open_writer") || !strcmp(m, "open_appender") ||
         !strcmp(m, "open_atomic") || !strcmp(m, "write_atomic") ||
         !strcmp(m, "lock") || !strcmp(m, "try_lock"))) {
      char what[64];
      snprintf(what, sizeof what, "%s.%s", bt->name, m);
      int dir = !strcmp(bt->name, "IoWriteDir");
      if (!strcmp(m, "write_atomic")) {
        if (dir) {
          Type *want[2] = {&ty_str, &ty_str};
          check_args(n, 1, want, 2, what);
        } else {
          Type *want[1] = {&ty_str};
          check_args(n, 1, want, 1, what);
        }
      } else if (dir) {
        Type *want[1] = {&ty_str};
        check_args(n, 1, want, 1, what);
      } else {
        check_args(n, 1, NULL, 0, what);
      }
      require_effect("io.write", n, what);
      if (!strcmp(m, "write_atomic"))
        return ty_make(TY_RESULT, "Result", &ty_unit,
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      if (!strcmp(m, "lock"))
        return ty_make(TY_RESULT, "Result",
                       ty_make(TY_NAMED, intern("Lock"), NULL, NULL),
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      if (!strcmp(m, "try_lock"))
        return ty_make(TY_RESULT, "Result",
                       ty_make(TY_OPTION, "Option",
                               ty_make(TY_NAMED, intern("Lock"),
                                       NULL, NULL), NULL),
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_NAMED,
                             intern(!strcmp(m, "open_atomic")
                                      ? "AtomicWriter" : "Writer"),
                             NULL, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED &&
        ((!strcmp(bt->name, "Writer") ||
          !strcmp(bt->name, "AtomicWriter")) &&
         (!strcmp(m, "write") || !strcmp(m, "write_lines")))) {
      char what[64];
      snprintf(what, sizeof what, "%s.%s", bt->name, m);
      Type *want[1] = {!strcmp(m, "write_lines")
                         ? ty_make(TY_LIST, "List", &ty_str, NULL)
                         : &ty_str};
      check_args(n, 1, want, 1, what);
      require_effect("io.write", n, what);
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED &&
        ((!strcmp(bt->name, "Writer") && !strcmp(m, "close")) ||
         (!strcmp(bt->name, "AtomicWriter") &&
          (!strcmp(m, "commit") || !strcmp(m, "abort"))) ||
         (!strcmp(bt->name, "Lock") && !strcmp(m, "release")))) {
      char what[64];
      snprintf(what, sizeof what, "%s.%s", bt->name, m);
      check_args(n, 1, NULL, 0, what);
      require_effect("io.write", n, what);
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Sys")) {
      if (!strcmp(m, "exit")) {
        Type *want[1] = {&ty_int};
        check_args(n, 1, want, 1, "Sys.exit");
        require_effect("sys", n, "Sys.exit");
        return &ty_unit;
      }
      if (!strcmp(m, "env")) {
        Type *want[1] = {&ty_str};
        check_args(n, 1, want, 1, "Sys.env");
        require_effect("sys", n, "Sys.env");
        return ty_make(TY_OPTION, "Option", &ty_str, NULL);
      }
      if (!strcmp(m, "prog")) {
        check_args(n, 1, NULL, 0, "Sys.prog");
        require_effect("sys", n, "Sys.prog");
        return &ty_str;
      }
      if (!strcmp(m, "cwd") || !strcmp(m, "exe_dir")) {
        char what[64]; snprintf(what, sizeof what, "Sys.%s", m);
        check_args(n, 1, NULL, 0, what);
        require_effect("sys", n, what);
        return ty_make(TY_RESULT, "Result", &ty_str,
                       ty_make(TY_NAMED, intern("Err"), NULL, NULL));
      }
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Clock") &&
        (!strcmp(m, "now") || !strcmp(m, "now_ms"))) {
      char what[64];
      snprintf(what, sizeof what, "Clock.%s", m ? m : "");
      check_args(n, 1, NULL, 0, what);
      require_effect("clock", n, what);
      return &ty_int;
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Clock") &&
        !strcmp(m, "sleep_ms")) {
      Type *want[1] = {&ty_int};
      check_args(n, 1, want, 1, "Clock.sleep_ms");
      require_effect("clock", n, "Clock.sleep_ms");
      return ty_make(TY_RESULT, "Result", &ty_unit,
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Rand") && !strcmp(m, "int")) {
      Type *want[1] = {&ty_int};
      check_args(n, 1, want, 1, "Rand.int");
      require_effect("rand", n, "Rand.int");
      return &ty_int;
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Proc") &&
        (!strcmp(m, "run") || !strcmp(m, "run_with"))) {
      Type *ls = ty_make(TY_LIST, "List", &ty_str, NULL);
      if (!strcmp(m, "run")) {
        Type *want[1] = {ls};
        check_args(n, 1, want, 1, "Proc.run");
      } else {
        Type *want[4] = {ls, &ty_str, ls, &ty_str};
        check_args(n, 1, want, 4, "Proc.run_with");
      }
      require_effect("proc", n,
                     !strcmp(m, "run") ? "Proc.run" : "Proc.run_with");
      return ty_make(TY_RESULT, "Result",
                     ty_make(TY_NAMED, intern("ProcResult"), NULL, NULL),
                     ty_make(TY_NAMED, intern("Err"), NULL, NULL));
    }
    if (bt->kind == TY_NAMED && !strcmp(bt->name, "Args") && !strcmp(m, "list")) {
      check_args(n, 1, NULL, 0, "Args.list");
      require_effect("args", n, "Args.list");
      return ty_make(TY_LIST, "List", &ty_str, NULL);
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

static Type *check_expr_inner(Node *n) {
  switch (n->kind) {
    case N_INT: return &ty_int;
    case N_FLOAT: return &ty_float;
    case N_STR: return &ty_str;
    case N_BOOL: return &ty_bool;
    case N_IDENT: {
      const char *name = intern(n->text);
      if (!strcmp(name, "unit")) return &ty_unit;
      Var *v = var_lookup(name);
      if (v) { n->uid = v->uid; return v->type; }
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
      int *seen = arena_alloc(sizeof(int) * (s->nfields ? s->nfields : 1));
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
      for (int j = 0; j < s->nfields; j++)
        if (!seen[j])
          sema_diag("error", "E_SEMA_006", n, "all struct fields",
            "provide every declared field; there are no defaults",
            NULL, NULL, "missing field '%s' in %s literal", s->fnames[j], name);
      return ty_make(TY_NAMED, name, NULL, NULL);
    }
    case N_RECORD_UPDATE: {
      Type *bt = check_expr(n->kids[0]);
      StructInfo *s = bt->kind == TY_NAMED ? find_struct(bt->name) : NULL;
      if (!s) {
        for (int i = 1; i < n->nkids; i++) check_expr(n->kids[i]->kids[0]);
        if (bt->kind != TY_UNKNOWN) {
          char bs[160]; type_str(bt, bs, sizeof bs);
          sema_diag("error", "E_SEMA_010", n, "struct value",
            "spread a struct value: { ..s, field: v }", NULL, NULL,
            "record update base must be a struct, found %s", bs);
        }
        return &ty_unknown;
      }
      const char *name = bt->name;
      int *seen = arena_alloc(sizeof(int) * (s->nfields ? s->nfields : 1));
      for (int i = 1; i < n->nkids; i++) {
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
              "duplicate field '%s' in record update", fname);
          seen[idx] = 1;
          char what[128];
          snprintf(what, sizeof what, "field %s.%s", name, fname);
          expect_type(f, s->ftypes[idx], got, what);
        }
      }
      return ty_make(TY_NAMED, name, NULL, NULL);
    }
    case N_MEMBER: return check_member(n);
    case N_CALL: return check_call(n);
    case N_INDEX: {
      Type *bt = check_expr(n->kids[0]);
      Type *it = check_expr(n->kids[1]);
      if (is_for_temp(n->kids[0]) && bt->kind != TY_LIST &&
          bt->kind != TY_UNKNOWN)
        return &ty_unknown; /* for-iter diag already reported */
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
      if (in_contract && !contract_diag_done) {
        contract_diag_done = 1;
        sema_diag("error", "E_SEMA_014", n, "pure contract expression",
          "contracts cannot use ?; check the Result value explicitly",
          NULL, NULL, "contract expression uses ?");
      }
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

static Type *check_expr(Node *n) {
  Type *t = check_expr_inner(n);
  n->ty = t;
  return t;
}

static int *block_marks; static int nblock_marks, capblock_marks;
static void block_mark_push(int mark) {
  if (nblock_marks == capblock_marks) {
    capblock_marks = capblock_marks ? capblock_marks * 2 : 32;
    block_marks = realloc(block_marks, capblock_marks * sizeof(int));
    if (!block_marks) exit(2);
  }
  block_marks[nblock_marks++] = mark;
}
static void check_block(Node *n) {
  int mark = nvars;
  block_mark_push(mark);
  for (int i = 0; i < n->nkids; i++) check_stmt(n->kids[i]);
  nblock_marks--;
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
      int scope_start = nblock_marks ? block_marks[nblock_marks - 1] : 0;
      for (int i = scope_start; i < nvars; i++)
        if (vars[i].name == name)
          sema_diag("error", "E_SEMA_008", n, "unique name in this scope",
            "rename one of them; shadowing is only allowed in a nested block",
            NULL, NULL, "redeclaration of '%s' in the same scope", name);
      n->uid = var_push(name, annot ? annot : got, ismut);
      n->ty = annot ? annot : got;
      return;
    }
    case N_RETURN: {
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
      int mark = nvars;
      if (n->kind == N_ENSURE && cur_fn)
        n->aux = var_push(intern("result"), cur_fn->ret, 0);
      in_contract = 1; contract_diag_done = 0;
      Type *t = check_expr(n->kids[0]);
      in_contract = 0;
      nvars = mark;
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
      loop_depth++;
      check_block(n->kids[1]);
      loop_depth--;
      return;
    }
    case N_BREAK: case N_CONTINUE:
      if (loop_depth == 0)
        sema_diag("error", "E_SEMA_007", n, "enclosing loop",
          "break/continue only work inside a while/for loop body",
          NULL, NULL, "%s outside a loop",
          n->kind == N_BREAK ? "break" : "continue");
      return;
    case N_ASSIGN: {
      Node *target = n->kids[0];
      Type *got = check_expr(n->kids[1]);
      if (target->kind == N_IDENT) {
        const char *name = intern(target->text);
        Var *v = var_lookup(name);
        if (v) target->uid = v->uid;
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
        else if (ok) {
          errno = 0;
          long long val = strtoll(f->kids[0]->text, NULL, 10);
          int *setp = !strcmp(f->text, "cpu_ms") ? &budget_cpu_set
                    : !strcmp(f->text, "mem_mb") ? &budget_mem_set
                    : &budget_net_set;
          if (errno == ERANGE || val < 0)
            sema_diag("error", "E_SEMA_013", f, "non-negative integer",
              "give a budget value that fits in 64 bits", NULL, NULL,
              "budget field '%s' value out of range", f->text);
          else if (*setp)
            sema_diag("error", "E_SEMA_013", f, "each budget field once",
              "remove the duplicate budget field", NULL, NULL,
              "duplicate budget field '%s'", f->text);
          else {
            *setp = 1;
            if (!strcmp(f->text, "cpu_ms")) budget_cpu_ms = val;
            else if (!strcmp(f->text, "mem_mb")) budget_mem_mb = val;
            else budget_net_bytes = val;
          }
        }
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
        Type *t = &ty_unknown; const char *eff = NULL; const char *kind = NULL;
        int ok = 0;
        if (v->kind == N_CALL && v->kids[0]->kind == N_MEMBER &&
            v->kids[0]->kids[0]->kind == N_IDENT) {
          const char *mod = v->kids[0]->kids[0]->text;
          const char *meth = v->kids[0]->text;
          struct { const char *mod, *meth, *type, *eff, *kind; int nargs; } ctors[] = {
            {"net","allow","Net","net","net",1},
            {"net","allow_via_proxy","Net","net","net.proxy",2},
            {"net","allow_via_env_proxy","Net","net","net.proxy_env",1},
            {"io","write","IoWrite","io.write","io.write",1},
            {"io","read","IoRead","io.read","io.read",1},
            {"io","write_dir","IoWriteDir","io.write","io.write_dir",1},
            {"io","read_dir","IoReadDir","io.read","io.read_dir",1},
            {"clock","system","Clock","clock","clock",0},
            {"rand","system","Rand","rand","rand",0},
            {"proc","allow","Proc","proc","proc",1},
            {"args","system","Args","args","args",0},
            {"sys","system","Sys","sys","sys",0},
            {NULL,NULL,NULL,NULL,NULL,0}
          };
          for (int k = 0; ctors[k].mod; k++)
            if (!strcmp(mod, ctors[k].mod) && !strcmp(meth, ctors[k].meth)) {
              ok = 1;
              t = ty_make(TY_NAMED, intern(ctors[k].type), NULL, NULL);
              eff = ctors[k].eff;
              kind = ctors[k].kind;
              if (v->nkids - 1 != ctors[k].nargs)
                sema_diag("error", "E_SEMA_003", v, "matching argument count",
                  "capability constructors take a scope string (or none for clock/rand/args/sys)",
                  NULL, NULL, "%s.%s takes %d argument(s)", mod, meth, ctors[k].nargs);
              else {
                int bad_lit = 0;
                for (int ai = 1; ai <= ctors[k].nargs; ai++)
                  if (v->kids[ai]->kind != N_STR) bad_lit = 1;
                if (bad_lit)
                  sema_diag("error", "E_SEMA_013", v, "string literal scope",
                    "capability scope is a string literal so it can be audited",
                    NULL, NULL, "capability scope must be a string literal");
              }
            }
        }
        if (!ok)
          sema_diag("error", "E_SEMA_013", f,
            "net.allow / net.allow_via_proxy / net.allow_via_env_proxy / io.write / io.read / io.write_dir / io.read_dir / clock.system / rand.system / proc.allow / args.system / sys.system",
            "capabilities are created only by these constructors with a literal scope",
            NULL, NULL, "invalid capability constructor for '%s'", name);
        if (ncaps == capcaps) {
          capcaps = capcaps ? capcaps * 2 : 16;
          caps_tab = realloc(caps_tab, capcaps * sizeof(CapInfo));
          if (!caps_tab) exit(2);
        }
        const char *scope = (ok && v->nkids > 1 && v->kids[1]->kind == N_STR)
          ? intern(v->kids[1]->text) : "";
        /* round 5: literal proxy packs into scope as "host\nproxy" */
        if (ok && kind && !strcmp(kind, "net.proxy") && scope[0] &&
            v->nkids > 2 && v->kids[2]->kind == N_STR) {
          size_t need = strlen(scope) + 1 + strlen(v->kids[2]->text) + 1;
          char *joined = malloc(need);
          if (!joined) exit(2);
          snprintf(joined, need, "%s\n%s", scope, v->kids[2]->text);
          scope = intern(joined);
          free(joined);
        }
        caps_tab[ncaps++] = (CapInfo){name, t, eff, kind, scope};
      }
    }
  }
}

/* full-path return coverage: return guarantees; a block guarantees if any
   statement does; if guarantees only with else and both branches; while never */
static int stmt_always_returns(Node *n) {
  if (!n) return 0;
  if (n->kind == N_RETURN) return 1;
  if (n->kind == N_EXPR_STMT && n->text && !strcmp(n->text, "block")) {
    for (int i = 0; i < n->nkids; i++)
      if (stmt_always_returns(n->kids[i])) return 1;
    return 0;
  }
  if (n->kind == N_IF && n->nkids > 2)
    return stmt_always_returns(n->kids[1]) && stmt_always_returns(n->kids[2]);
  return 0;
}

static void sema_check(Node *root) {
  /* pass 0: program + struct names (forward references allowed) */
  for (int i = 0; i < root->nkids; i++) {
    Node *n = root->kids[i];
    if (n->kind == N_PROGRAM_DECL) register_program(n);
    else if (n->kind == N_STRUCT) {
      const char *name = intern(n->text);
      StructInfo *prev_s = find_struct(name);
      if (prev_s) {
        sema_diag("error", "E_SEMA_008", n, "unique struct name",
          "rename one of them; module names are flat across files",
          NULL, NULL, "duplicate struct '%s' (first defined at %s:%d)",
          name, prev_s->node->file ? prev_s->node->file : "",
          prev_s->node->line);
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
    FnInfo *prev_f = find_fn(name);
    if (prev_f) {
      sema_diag("error", "E_SEMA_008", n, "unique function name",
        "rename one of them; there is no overloading and module names "
        "are flat across files", NULL, NULL,
        "duplicate function '%s' (first defined at %s:%d)", name,
        prev_f->node->file ? prev_f->node->file : "", prev_f->node->line);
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
    f->puids = arena_alloc(sizeof(int) * (maxp ? maxp : 1));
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
        long long limit = -1;
        if (k->nkids > 0) { /* @limit=N */
          errno = 0;
          limit = strtoll(k->kids[0]->text, NULL, 10);
          if (errno == ERANGE || limit < 0) {
            sema_diag("error", "E_SEMA_009", k, "non-negative @limit",
              "give a limit that fits in 64 bits", NULL, NULL,
              "@limit value out of range for effect '%s'", e);
            limit = -1;
          }
          if (!strcmp(e, "pure"))
            sema_diag("error", "E_SEMA_009", k, "pure without @limit",
              "pure performs no operations; remove the @limit", NULL, NULL,
              "pure cannot carry @limit");
        }
        if (!effect_known(e)) {
          char cand[512];
          candidates_json(e, KNOWN_EFFECTS, 9, cand, sizeof cand);
          sema_diag("error", "E_SEMA_009", k,
            "pure, io.read, io.write, net, clock, rand, proc, args, or sys",
            "use a known effect name", cand, NULL, "unknown effect '%s'", e);
        } else {
          int idx = -1;
          for (int q = 0; q < f->neffects; q++)
            if (!strcmp(f->effects[q], e)) idx = q;
          if (idx < 0) {
            if (f->neffects == f->capeffects) {
              f->capeffects = f->capeffects ? f->capeffects * 2 : 8;
              f->effects = realloc(f->effects, f->capeffects * sizeof(char *));
              f->limits = realloc(f->limits, f->capeffects * sizeof(long long));
              if (!f->effects || !f->limits) exit(2);
            }
            f->effects[f->neffects] = e;
            f->limits[f->neffects] = limit;
            f->neffects++;
          } else if (limit >= 0 && f->limits[idx] >= 0 &&
                     f->limits[idx] != limit) {
            sema_diag("error", "E_SEMA_009", k, "one @limit per effect",
              "declare the effect once with a single @limit", NULL, NULL,
              "conflicting @limit for effect '%s' in %s", e, name);
          } else if (limit >= 0) {
            f->limits[idx] = limit;
          }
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
    cur_fn = f;
    int mark = nvars;
    block_mark_push(mark);
    for (int j = 0; j < f->nparams; j++) f->puids[j] = var_push(f->pnames[j], f->ptypes[j], 0);
    Node *body = NULL;
    for (int j = 0; j < f->node->nkids; j++) {
      Node *k = f->node->kids[j];
      if (k->kind == N_REQUIRE || k->kind == N_ENSURE) {
        int m2 = nvars;
        if (k->kind == N_ENSURE) k->aux = var_push(intern("result"), f->ret, 0);
        in_contract = 1; contract_diag_done = 0;
        Type *t = check_expr(k->kids[0]);
        in_contract = 0;
        if (t->kind != TY_BOOL && t->kind != TY_UNKNOWN)
          sema_diag("error", "E_SEMA_011", k, "Bool",
            "contracts are Bool expressions; ensures may use result",
            NULL, NULL, "contract clause must be Bool");
        nvars = m2;
      } else if (k->kind == N_EXPR_STMT) body = k;
    }
    if (body) for (int j = 0; j < body->nkids; j++) check_stmt(body->kids[j]);
    if (body && !stmt_always_returns(body) &&
        f->ret->kind != TY_UNIT && f->ret->kind != TY_UNKNOWN) {
      char rs[160]; type_str(f->ret, rs, sizeof rs);
      sema_diag("error", "E_SEMA_012", f->node, rs,
        "return a value of the declared type on every path (if needs else; while does not count)",
        NULL, NULL, "%s declares return %s but some path falls off the end", f->name, rs);
    }
    int has_real_effect = 0;
    for (int j = 0; j < f->neffects; j++)
      if (strcmp(f->effects[j], "pure")) has_real_effect = 1;
    if (has_real_effect && !f->has_contract)
      sema_diag("warning", "W_LINT_001", f->node, "requires/ensures contract",
        "effectful functions should state a contract in the signature zone",
        NULL, NULL, "%s has effects but no contract", f->name);
    nblock_marks--;
    nvars = mark;
  }
  cur_fn = NULL;
}

/* ---------- main ---------- */
static char *read_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) diag("E_IO_001", 0, 0, "readable file", "check the path",
               "cannot open '%s'", path);
  struct stat st;
  if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode))
    diag("E_IO_001", 0, 0, "regular file", "pass a .mou source file",
         "'%s' is not a regular file", path);
  if (fseek(f, 0, SEEK_END) != 0)
    diag("E_IO_001", 0, 0, "seekable file", "check the path",
         "cannot seek in '%s'", path);
  long len = ftell(f);
  if (len < 0)
    diag("E_IO_001", 0, 0, "readable file", "check the path",
         "cannot determine size of '%s'", path);
  if (fseek(f, 0, SEEK_SET) != 0)
    diag("E_IO_001", 0, 0, "seekable file", "check the path",
         "cannot seek in '%s'", path);
  char *buf = arena_alloc(len + 1);
  if (len > 0 && fread(buf, 1, len, f) != (size_t)len)
    diag("E_IO_001", 0, 0, "readable file", "check the path", "cannot read '%s'", path);
  fclose(f);
  if (len > 0 && memchr(buf, '\0', (size_t)len))
    diag("E_LEX_004", 0, 0, "UTF-8 source without NUL bytes",
         "remove NUL bytes from the source file",
         "source '%s' contains a NUL byte", path);
  return buf;
}


/* ---------- modules (M5) ----------
   import "lexer.mou" at the top of a file pulls another file's
   top-level fn/struct declarations into one flat namespace (no
   module qualifier: one operation, one spelling, and the M6 compiler
   can keep a single symbol table). Trade-off: names must be unique
   across the whole program; duplicates are diagnosed with both file
   locations. program/budget/caps live only in the main file.
   Load order is deterministic depth-first pre-order: a file's own
   declarations come before its imports', imports in written order,
   each file included once (diamond imports deduplicate by canonical
   path). Import paths are relative to the importing file and must
   stay inside the main file's directory tree, lexically and after
   realpath resolution (symlinks cannot escape either). */
static char *normalize_path(const char *path) {
  int absolute = path[0] == '/';
  char *copy = arena_strndup(path, strlen(path));
  const char *comps[512];
  int ncomp = 0;
  char *save = NULL;
  for (char *tok = strtok_r(copy, "/", &save); tok;
       tok = strtok_r(NULL, "/", &save)) {
    if (!strcmp(tok, ".")) continue;
    if (!strcmp(tok, "..")) {
      if (ncomp > 0 && strcmp(comps[ncomp - 1], "..")) { ncomp--; continue; }
      if (absolute) continue;
      if (ncomp < 512) comps[ncomp++] = "..";
      continue;
    }
    if (ncomp < 512) comps[ncomp++] = tok;
  }
  size_t need = 2;
  for (int i = 0; i < ncomp; i++) need += strlen(comps[i]) + 1;
  char *out = arena_alloc(need);
  out[0] = 0;
  if (absolute) strcat(out, "/");
  for (int i = 0; i < ncomp; i++) {
    if (i) strcat(out, "/");
    strcat(out, comps[i]);
  }
  if (!out[0]) strcpy(out, ".");
  return out;
}
static char *dir_of(const char *path) {
  const char *slash = strrchr(path, '/');
  if (!slash) return arena_strndup(".", 1);
  if (slash == path) return arena_strndup("/", 1);
  return arena_strndup(path, (size_t)(slash - path));
}
static int path_within(const char *root, const char *path) {
  if (!strcmp(root, ".")) return path[0] != '/' &&
    strcmp(path, "..") != 0 && strncmp(path, "../", 3) != 0;
  if (!strcmp(root, "/")) return path[0] == '/';
  size_t rl = strlen(root);
  return !strcmp(path, root) ||
         (strncmp(path, root, rl) == 0 && path[rl] == '/');
}

typedef struct { char *canon; char *display; int state; } ModuleFile;
static ModuleFile *module_files;
static int nmodule_files, capmodule_files;
static Node *merged_root;
static char *main_dir_norm, *main_dir_canon, *main_display;
static const char *module_stack[128];
static int module_depth;

static void load_module(char *display, char *canon, int is_main,
                        Node *import_node) {
  for (int i = 0; i < nmodule_files; i++) {
    if (strcmp(module_files[i].canon, canon)) continue;
    if (module_files[i].state == 2) return; /* diamond: already merged */
    /* state 1: on the load stack -> import cycle */
    char chain[1024] = "";
    for (int j = 0; j < module_depth; j++) {
      if (j) strncat(chain, " -> ", sizeof chain - strlen(chain) - 1);
      strncat(chain, module_stack[j], sizeof chain - strlen(chain) - 1);
    }
    strncat(chain, " -> ", sizeof chain - strlen(chain) - 1);
    strncat(chain, display, sizeof chain - strlen(chain) - 1);
    cur_file = import_node ? import_node->file : display;
    diag("E_IMPORT_002", import_node ? import_node->line : 0,
         import_node ? import_node->col : 0, "acyclic imports",
         "break the cycle: move shared declarations into a third file "
         "that both sides import",
         "import cycle: %s", chain);
  }
  if (nmodule_files == capmodule_files) {
    capmodule_files = capmodule_files ? capmodule_files * 2 : 16;
    module_files = realloc(module_files,
                           capmodule_files * sizeof(ModuleFile));
    if (!module_files) exit(2);
  }
  int self = nmodule_files++;
  module_files[self] = (ModuleFile){canon, display, 1};
  if (module_depth < 128) module_stack[module_depth++] = display;

  cur_file = display;
  char *src = read_file(display);
  ntokens = 0;
  lex(src);
  pos = 0;
  Node *root = parse_file();
  if (!is_main)
    for (int i = 0; i < root->nkids; i++)
      if (root->kids[i]->kind == N_PROGRAM_DECL) {
        cur_file = display;
        diag("E_IMPORT_004", root->kids[i]->line, root->kids[i]->col,
             "program block only in the main file",
             "move program/budget/caps to the main file; imported files "
             "contain only fn/struct (and their own imports)",
             "program block in imported file '%s'", display);
      }
  for (int i = 0; i < root->nkids; i++)
    if (root->kids[i]->kind != N_IMPORT) add(merged_root, root->kids[i]);
  for (int i = 0; i < root->nkids; i++) {
    Node *imp = root->kids[i];
    if (imp->kind != N_IMPORT) continue;
    const char *rel = imp->text;
    size_t rl = strlen(rel);
    cur_file = imp->file;
    if (rl < 5 || strcmp(rel + rl - 4, ".mou") != 0 || rel[0] == '/' ||
        strchr(rel, '\\'))
      diag("E_IMPORT_003", imp->line, imp->col,
           "relative .mou path inside the main file's directory tree",
           "import paths look like import \"lexer.mou\" or "
           "import \"sub/parser.mou\"",
           "invalid import path '%s'", rel);
    char *joined = arena_alloc(strlen(display) + rl + 2);
    sprintf(joined, "%s/%s", dir_of(display), rel);
    char *disp2 = normalize_path(joined);
    if (!path_within(main_dir_norm, disp2))
      diag("E_IMPORT_003", imp->line, imp->col,
           "import inside the main file's directory tree",
           "imports cannot escape the main file's directory with ../; "
           "move the file inside or make the main file the tree root",
           "import '%s' escapes the program directory", rel);
    char canon_buf[PATH_MAX];
    if (!realpath(disp2, canon_buf))
      diag("E_IMPORT_001", imp->line, imp->col, "readable module file",
           "check the path; imports are relative to the importing file",
           "cannot open imported file '%s'", disp2);
    if (!path_within(main_dir_canon, canon_buf))
      diag("E_IMPORT_003", imp->line, imp->col,
           "import inside the main file's directory tree",
           "the import resolves (via symlink) outside the program "
           "directory; imports cannot escape it",
           "import '%s' resolves outside the program directory", rel);
    load_module(disp2, arena_strndup(canon_buf, strlen(canon_buf)), 0, imp);
  }
  module_files[self].state = 2;
  if (module_depth > 0) module_depth--;
}

static Node *load_program(const char *srcpath) {
  main_display = normalize_path(srcpath);
  main_dir_norm = dir_of(main_display);
  char canon_buf[PATH_MAX];
  main_dir_canon = realpath(main_dir_norm, canon_buf)
    ? arena_strndup(canon_buf, strlen(canon_buf)) : main_dir_norm;
  cur_file = main_display;
  merged_root = node(N_PROGRAM_DECL, "<file>", NULL);
  merged_root->text = arena_strndup("<file>", 6);
  if (!realpath(main_display, canon_buf))
    read_file(main_display); /* diagnoses E_IO_001 / E_LEX_004 */
  load_module(main_display, arena_strndup(canon_buf, strlen(canon_buf)),
              1, NULL);
  return merged_root;
}

/* ---------- C code generation (M3) ---------- */
/* Generates C11 (GNU statement expressions for `?`), links runtime/mou_rt.c.
   Backend is replaceable: M4 will emit x86-64 assembly from the same AST.
   Every return path (return, `?` propagation, fallthrough) goes through
   one epilogue per function: deferred ensures, signature ensures,
   @limit frame pop, depth decrement. */
static FILE *out;
static int tmp_counter;
static FnInfo *gen_fn;          /* function currently being generated */
static int subst_uid;           /* ident uid rendered as subst_name */
static const char *subst_name;  /* (signature ensures: result -> _mou_result) */

static void ctype_str(Type *t, char *buf, size_t cap) {
  if (!t) { snprintf(buf, cap, "int64_t"); return; }
  switch (t->kind) {
    case TY_INT: snprintf(buf, cap, "int64_t"); return;
    case TY_FLOAT: snprintf(buf, cap, "double"); return;
    case TY_BOOL: case TY_UNIT: snprintf(buf, cap, "int"); return;
    case TY_STR: case TY_BYTES: snprintf(buf, cap, "MouStr"); return;
    case TY_LIST: snprintf(buf, cap, "MouList"); return;
    case TY_MAP: snprintf(buf, cap, "MouMap"); return;
    case TY_OPTION: snprintf(buf, cap, "MouOption"); return;
    case TY_RESULT: snprintf(buf, cap, "MouResult"); return;
    case TY_NAMED:
      if (!strcmp(t->name, "Err")) snprintf(buf, cap, "MouErr");
      else if (!strcmp(t->name, "Response")) snprintf(buf, cap, "MouResponse");
      else if (!strcmp(t->name, "Caps")) snprintf(buf, cap, "MouCapsGen");
      else if (!strcmp(t->name, "ProcResult")) snprintf(buf, cap, "MouProcResult");
      else if (!strcmp(t->name, "Json")) snprintf(buf, cap, "MouJson");
      else if (!strcmp(t->name, "Net") || !strcmp(t->name, "IoRead") ||
               !strcmp(t->name, "IoWrite") || !strcmp(t->name, "IoReadDir") ||
               !strcmp(t->name, "IoWriteDir") || !strcmp(t->name, "Clock") ||
               !strcmp(t->name, "Rand") || !strcmp(t->name, "Proc") ||
               !strcmp(t->name, "Args") || !strcmp(t->name, "Sys") ||
               !strcmp(t->name, "Reader") || !strcmp(t->name, "Writer") ||
               !strcmp(t->name, "AtomicWriter") ||
               !strcmp(t->name, "Lock") ||
               !strcmp(t->name, "NetSession") ||
               !strcmp(t->name, "Pager"))
        snprintf(buf, cap, "MouCap");
      else snprintf(buf, cap, "Mou_%s", t->name);
      return;
    default: snprintf(buf, cap, "int64_t"); return;
  }
}
static int type_is_ptr_boxed(Type *t) {
  return t && (t->kind == TY_LIST || t->kind == TY_MAP ||
               t->kind == TY_OPTION || t->kind == TY_RESULT ||
               (t->kind == TY_NAMED &&
                (find_struct(t->name) || !strcmp(t->name, "Caps") ||
                 !strcmp(t->name, "ProcResult"))));
}
static void print_c_string(const char *s) {
  fputc('"', out);
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (*p == '"') fputs("\\\"", out);
    else if (*p == '\\') fputs("\\\\", out);
    else if (*p == '\n') fputs("\\n", out);
    else if (*p == '\t') fputs("\\t", out);
    else if (*p == '\r') fputs("\\r", out);
    else if (*p < 0x20 || *p == 0x7f) fprintf(out, "\\%03o", *p);
    else fputc(*p, out);
  }
  fputc('"', out);
}

static void gen_expr(Node *n);
static void gen_stmt(Node *n);

static void gen_box_var(const char *name, Type *t);
/* box expression node n (type from sema backfill) into MouVal.
   Ptr-boxed kinds carry distinct runtime tags (M5) so equality is
   deep; a struct boxes as an array of MouVal field slots, the same
   shape the asm backend uses, and gen_unbox_var reconstructs it. */
static void gen_box_expr(Node *n) {
  Type *t = n->ty;
  if (!t || t->kind == TY_UNKNOWN) {
    fputs("({ (void)(", out); gen_expr(n); fputs("); mou_box_unit(0); })", out);
    return;
  }
  if (type_is_ptr_boxed(t)) {
    char ct[128]; ctype_str(t, ct, sizeof ct);
    int id = tmp_counter++;
    fprintf(out, "({ %s _bt%d = ", ct, id);
    gen_expr(n);
    char var[64]; snprintf(var, sizeof var, "_bt%d", id);
    fputs("; ", out);
    gen_box_var(var, t);
    fputs("; })", out);
    return;
  }
  const char *fn = "mou_box_unit";
  switch (t->kind) {
    case TY_INT: fn = "mou_box_int"; break;
    case TY_FLOAT: fn = "mou_box_float"; break;
    case TY_BOOL: fn = "mou_box_bool"; break;
    case TY_STR: case TY_BYTES: fn = "mou_box_str"; break;
    case TY_NAMED:
      if (!strcmp(t->name, "Err")) fn = "mou_box_err";
      else if (!strcmp(t->name, "Response")) fn = "mou_box_response";
      else if (!strcmp(t->name, "Json")) fn = "mou_box_json";
      else fn = "mou_box_cap";
      break;
    default: break;
  }
  fprintf(out, "%s(", fn);
  gen_expr(n);
  fputc(')', out);
}
/* box a named C variable of known type into MouVal */
static void gen_box_var(const char *name, Type *t) {
  if (!t || t->kind == TY_UNKNOWN || t->kind == TY_UNIT) {
    fprintf(out, "((void)(%s), mou_box_unit(0))", name);
    return;
  }
  if (t->kind == TY_NAMED && find_struct(t->name)) {
    StructInfo *st = find_struct(t->name);
    int id = tmp_counter++;
    fprintf(out, "({ MouVal *_bs%d = mou_alloc(sizeof(MouVal) * %d); ",
            id, st->nfields ? st->nfields : 1);
    for (int j = 0; j < st->nfields; j++) {
      char field[512];
      snprintf(field, sizeof field, "(%s).mou_f_%s", name, st->fnames[j]);
      fprintf(out, "_bs%d[%d] = ", id, j);
      gen_box_var(field, st->ftypes[j]);
      fputs("; ", out);
    }
    fprintf(out, "mou_box_struct(_bs%d, sizeof(MouVal) * %d); })",
            id, st->nfields);
    return;
  }
  if (type_is_ptr_boxed(t)) {
    const char *fn = "mou_box_ptr";
    if (t->kind == TY_LIST) fn = "mou_box_list";
    else if (t->kind == TY_MAP) fn = "mou_box_map";
    else if (t->kind == TY_OPTION) fn = "mou_box_option";
    else if (t->kind == TY_RESULT) fn = "mou_box_result";
    else if (t->kind == TY_NAMED && !strcmp(t->name, "Caps"))
      fn = "mou_box_caps";
    else if (t->kind == TY_NAMED && !strcmp(t->name, "ProcResult"))
      fn = "mou_box_procresult";
    if (!strcmp(fn, "mou_box_caps"))
      fprintf(out, "mou_box_caps(&(%s), sizeof(%s))", name, name);
    else
      fprintf(out, "%s(%s)", fn, name);
    return;
  }
  const char *fn = "mou_box_unit";
  switch (t->kind) {
    case TY_INT: fn = "mou_box_int"; break;
    case TY_FLOAT: fn = "mou_box_float"; break;
    case TY_BOOL: fn = "mou_box_bool"; break;
    case TY_STR: case TY_BYTES: fn = "mou_box_str"; break;
    case TY_NAMED:
      if (!strcmp(t->name, "Err")) fn = "mou_box_err";
      else if (!strcmp(t->name, "Response")) fn = "mou_box_response";
      else if (!strcmp(t->name, "Json")) fn = "mou_box_json";
      else fn = "mou_box_cap";
      break;
    default: break;
  }
  fprintf(out, "%s(%s)", fn, name);
}
/* unbox a MouVal-valued C expression string */
static void gen_unbox_var(const char *val, Type *t) {
  char ct[128]; ctype_str(t, ct, sizeof ct);
  if (!t || t->kind == TY_UNKNOWN || t->kind == TY_UNIT) {
    fprintf(out, "((void)(%s), 0)", val);
    return;
  }
  if (t->kind == TY_NAMED && find_struct(t->name)) {
    StructInfo *st = find_struct(t->name);
    int id = tmp_counter++;
    fprintf(out, "({ MouVal *_us%d = (MouVal *)(%s).ptr; %s _ur%d; ",
            id, val, ct, id);
    if (st->nfields == 0)
      fprintf(out, "_ur%d.mou_dummy = 0; ", id);
    for (int j = 0; j < st->nfields; j++) {
      char slot[64];
      snprintf(slot, sizeof slot, "_us%d[%d]", id, j);
      fprintf(out, "_ur%d.mou_f_%s = ", id, st->fnames[j]);
      gen_unbox_var(slot, st->ftypes[j]);
      fputs("; ", out);
    }
    fprintf(out, "_ur%d; })", id);
    return;
  }
  if (type_is_ptr_boxed(t)) {
    fprintf(out, "(*(%s *)(%s).ptr)", ct, val);
    return;
  }
  if (t->kind == TY_NAMED && !strcmp(t->name, "Json")) {
    fprintf(out, "(%s)", val); /* Json already is a MouVal */
    return;
  }
  const char *field = "i";
  switch (t->kind) {
    case TY_FLOAT: field = "f"; break;
    case TY_STR: case TY_BYTES: field = "s"; break;
    case TY_NAMED:
      if (!strcmp(t->name, "Err")) field = "err";
      else if (!strcmp(t->name, "Response")) field = "resp";
      else field = "cap";
      break;
    default: field = "i"; break;
  }
  fprintf(out, "(%s).%s", val, field);
}
static void gen_eq_expr(Node *l, Node *r) {
  Type *t = l->ty;
  if (t && t->kind == TY_NAMED && find_struct(t->name)) {
    fprintf(out, "mou_eq_%s(", t->name);
    gen_expr(l); fputs(", ", out); gen_expr(r); fputc(')', out);
    return;
  }
  if (t && (t->kind == TY_STR || t->kind == TY_BYTES)) {
    fputs("mou_str_eq(", out); gen_expr(l); fputs(", ", out); gen_expr(r); fputc(')', out);
    return;
  }
  if (t && type_is_ptr_boxed(t)) {
    fputs("mou_val_eq(", out); gen_box_expr(l); fputs(", ", out); gen_box_expr(r); fputc(')', out);
    return;
  }
  if (t && t->kind == TY_NAMED) { /* Err / Response / capability values */
    fputs("mou_val_eq(", out); gen_box_expr(l); fputs(", ", out); gen_box_expr(r); fputc(')', out);
    return;
  }
  fputc('(', out); gen_expr(l); fputs(" == ", out); gen_expr(r); fputc(')', out);
}

/* M8: record the call site for runtime diagnostics */
static void gen_diag_site(Node *n) {
  fputs("mou_diag_file = ", out);
  print_c_string(n->file ? n->file : "");
  fprintf(out, "; mou_diag_line = %d; mou_diag_col = %d; ",
          n->line, n->col);
}
static void gen_call_inner(Node *n) {
  Node *callee = n->kids[0];
  if (callee->kind == N_MEMBER) {
    Node *base = callee->kids[0];
    const char *m = callee->text;
    if (base->kind == N_IDENT && !base->uid && is_module_name(base->text)) {
      const char *mod = base->text;
      if (!strcmp(mod, "json")) {
        fprintf(out, "mou_json_%s(", m);
        for (int i = 1; i < n->nkids; i++) {
          if (i > 1) fputs(", ", out);
          gen_expr(n->kids[i]);
        }
        fputc(')', out);
        return;
      }
      if (!strcmp(mod, "map") && !strcmp(m, "empty")) {
        fputs("mou_map_new()", out);
        return;
      }
      if (!strcmp(mod, "option") && !strcmp(m, "unwrap")) {
        int id = tmp_counter++;
        fprintf(out, "({ MouVal _or%d = mou_option_unwrap(", id);
        gen_expr(n->kids[1]);
        fprintf(out, "); ");
        char var[64]; snprintf(var, sizeof var, "_or%d", id);
        gen_unbox_var(var, n->ty);
        fputs("; })", out);
        return;
      }
      if (!strcmp(mod, "option") && !strcmp(m, "or")) { /* option.or */
        int id = tmp_counter++;
        fprintf(out, "({ MouVal _or%d = mou_option_or(", id);
        gen_expr(n->kids[1]);
        fputs(", ", out);
        gen_box_expr(n->kids[2]);
        fprintf(out, "); ");
        char var[64]; snprintf(var, sizeof var, "_or%d", id);
        gen_unbox_var(var, n->ty);
        fputs("; })", out);
        return;
      }
      /* str/list/map/err: runtime name is mou_<mod>_<fn>, except
         list.push/sort and map.put/keys take a boxed element/value;
         list.sum/min/max pick _int/_float by element type */
      if (!strcmp(mod, "list") &&
          (!strcmp(m, "sum") || !strcmp(m, "min") ||
           !strcmp(m, "max")))
        fprintf(out, "mou_list_%s_%s(", m,
                n->ty && n->ty->kind == TY_FLOAT ? "float" : "int");
      else
        fprintf(out, "mou_%s_%s(", mod, m);
      for (int i = 1; i < n->nkids; i++) {
        if (i > 1) fputs(", ", out);
        int boxed = (!strcmp(mod, "list") && i == 2 &&
                     (!strcmp(m, "push") || !strcmp(m, "contains") ||
                      !strcmp(m, "index_of"))) ||
                    (!strcmp(mod, "map") &&
                     (!strcmp(m, "put") ||
                      !strcmp(m, "put_in_place")) && i == 3);
        if (boxed) gen_box_expr(n->kids[i]);
        else gen_expr(n->kids[i]);
      }
      fputc(')', out);
      return;
    }
    Type *bt = base->ty;
    if (bt && bt->kind == TY_NAMED && !strcmp(m, "narrow") &&
        (!strcmp(bt->name, "Net") || !strcmp(bt->name, "IoRead") ||
         !strcmp(bt->name, "IoWrite") ||
         !strcmp(bt->name, "IoReadDir") ||
         !strcmp(bt->name, "IoWriteDir") ||
         !strcmp(bt->name, "Proc"))) {
      fputs("mou_cap_narrow(", out); gen_expr(base); fputs(", ", out);
      gen_expr(n->kids[1]); fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Net")) {
      if (!strcmp(m, "request") || !strcmp(m, "open_session")) {
        fprintf(out, "mou_cap_net_%s(", m); gen_expr(base);
        int na = !strcmp(m, "request") ? 4 : 5;
        for (int i = 1; i <= na; i++) {
          fputs(", ", out); gen_expr(n->kids[i]);
        }
        fputc(')', out); return;
      }
      fputs("mou_cap_net_get(", out); gen_expr(base); fputs(", ", out);
      gen_expr(n->kids[1]); fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "NetSession")) {
      fprintf(out, "mou_cap_net_session_%s(", m); gen_expr(base);
      int na = !strcmp(m, "get") ? 1 : !strcmp(m, "request") ? 4 :
               !strcmp(m, "close") ? 0 : 5;
      for (int i = 1; i <= na; i++) {
        fputs(", ", out); gen_expr(n->kids[i]);
      }
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Pager")) {
      fprintf(out, "mou_cap_pager_%s(", m); gen_expr(base);
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "IoWrite")) {
      if (!strcmp(m, "remove") || !strcmp(m, "open_writer") ||
          !strcmp(m, "open_appender") || !strcmp(m, "open_atomic") ||
          !strcmp(m, "lock") || !strcmp(m, "try_lock")) {
        fprintf(out, "mou_cap_io_%s(", m); gen_expr(base);
        fputc(')', out); return;
      }
      fprintf(out, "mou_cap_io_%s(", !strcmp(m, "append") ? "append" :
              !strcmp(m, "write_atomic") ? "write_atomic" : "write");
      gen_expr(base); fputs(", ", out);
      gen_expr(n->kids[1]); fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "IoRead")) {
      fprintf(out, "mou_cap_io_%s(",
              !strcmp(m, "open_reader") ? "open_reader" : "read");
      gen_expr(base); fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Reader")) {
      fprintf(out, "mou_cap_reader_%s(", m);
      gen_expr(base);
      if (!strcmp(m, "read_chunk") || !strcmp(m, "next_lines")) {
        fputs(", ", out); gen_expr(n->kids[1]);
      }
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED &&
        (!strcmp(bt->name, "Writer") ||
         !strcmp(bt->name, "AtomicWriter"))) {
      if (!strcmp(m, "write") || !strcmp(m, "write_lines")) {
        fprintf(out, "mou_cap_writer_%s(", m); gen_expr(base);
        fputs(", ", out); gen_expr(n->kids[1]); fputc(')', out);
        return;
      }
      if (!strcmp(m, "close"))
        fputs("mou_cap_writer_close(", out);
      else
        fprintf(out, "mou_cap_atomic_%s(", m);
      gen_expr(base); fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Lock")) {
      fputs("mou_cap_lock_release(", out); gen_expr(base);
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "IoReadDir")) {
      fprintf(out, "mou_cap_io_read_dir%s(", !strcmp(m, "read") ? "" :
              !strcmp(m, "realpath") ? "_realpath" :
              !strcmp(m, "list_dir") ? "_list_dir" :
              !strcmp(m, "walk") ? "_walk" :
              !strcmp(m, "open_reader") ? "_open_reader" :
              !strcmp(m, "stat_size") ? "_stat_size" :
              !strcmp(m, "stat_mtime") ? "_stat_mtime" : "_stat");
      gen_expr(base); fputs(", ", out);
      gen_expr(n->kids[1]);
      if (!strcmp(m, "walk")) {
        fputs(", ", out); gen_expr(n->kids[2]);
        fputs(", ", out); gen_expr(n->kids[3]);
      }
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "IoWriteDir")) {
      if (!strcmp(m, "mkdir") || !strcmp(m, "remove") ||
          !strcmp(m, "open_writer") || !strcmp(m, "open_appender") ||
          !strcmp(m, "open_atomic") || !strcmp(m, "lock") ||
          !strcmp(m, "try_lock")) {
        fprintf(out, "mou_cap_io_write_dir_%s(", m);
        gen_expr(base);
        fputs(", ", out); gen_expr(n->kids[1]); fputc(')', out); return;
      }
      fprintf(out, "mou_cap_io_write_dir%s(",
              !strcmp(m, "append") ? "_append" :
              !strcmp(m, "rename") ? "_rename" :
              !strcmp(m, "write_atomic") ? "_write_atomic" : "");
      gen_expr(base); fputs(", ", out);
      gen_expr(n->kids[1]); fputs(", ", out); gen_expr(n->kids[2]);
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Sys")) {
      fprintf(out, "mou_cap_sys_%s(", m);
      gen_expr(base);
      if (!strcmp(m, "exit") || !strcmp(m, "env")) {
        fputs(", ", out); gen_expr(n->kids[1]);
      }
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Clock")) {
      fprintf(out, "mou_cap_clock_%s(", m); gen_expr(base);
      if (!strcmp(m, "sleep_ms")) {
        fputs(", ", out); gen_expr(n->kids[1]);
      }
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Rand")) {
      fputs("mou_cap_rand_int(", out); gen_expr(base); fputs(", ", out);
      gen_expr(n->kids[1]); fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Proc")) {
      int with = !strcmp(m, "run_with");
      fputs(with ? "mou_cap_proc_run_with(" : "mou_cap_proc_run(", out);
      gen_expr(base);
      for (int i = 1; i <= (with ? 4 : 1); i++) {
        fputs(", ", out); gen_expr(n->kids[i]);
      }
      fputc(')', out); return;
    }
    if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Args")) {
      fputs("mou_cap_args_list(", out); gen_expr(base); fputc(')', out); return;
    }
    if (bt && bt->kind == TY_LIST) {
      fputs("mou_list_get(", out); gen_expr(base); fputs(", ", out);
      gen_expr(n->kids[1]); fputc(')', out); return;
    }
    if (bt && bt->kind == TY_MAP) {
      fputs("mou_map_get(", out); gen_expr(base); fputs(", ", out);
      gen_expr(n->kids[1]); fputc(')', out); return;
    }
    /* unknown method on an unknown-typed base (sema let it through):
       still evaluate base and arguments for their effects/panics */
    fputs("({ (void)(", out); gen_expr(base); fputs(");", out);
    for (int i = 1; i < n->nkids; i++) {
      fputs(" (void)(", out); gen_expr(n->kids[i]); fputs(");", out);
    }
    fputs(" 0; })", out);
    return;
  }
  if (callee->kind == N_IDENT) {
    const char *name = callee->text;
    if (!strcmp(name, "ok")) {
      fputs("mou_result_ok(", out); gen_box_expr(n->kids[1]); fputc(')', out); return;
    }
    if (!strcmp(name, "err")) {
      fputs("mou_result_err(", out); gen_box_expr(n->kids[1]); fputc(')', out); return;
    }
    if (!strcmp(name, "some")) {
      fputs("mou_some(", out); gen_box_expr(n->kids[1]); fputc(')', out); return;
    }
    if (!strcmp(name, "none")) { fputs("mou_none()", out); return; }
    fprintf(out, "mou_fn_%s(", name);
    for (int i = 1; i < n->nkids; i++) {
      if (i > 1) fputs(", ", out);
      gen_expr(n->kids[i]);
    }
    fputc(')', out);
    return;
  }
  fputs("({ (void)(", out); gen_expr(callee); fputs(");", out);
  for (int i = 1; i < n->nkids; i++) {
    fputs(" (void)(", out); gen_expr(n->kids[i]); fputs(");", out);
  }
  fputs(" 0; })", out);
}

static void gen_call(Node *n) {
  Node *callee = n->kids[0];
  if (callee->kind == N_MEMBER) {
    /* capability/module/list/map method: record site, then call */
    fputs("({ ", out);
    gen_diag_site(n);
    gen_call_inner(n);
    fputs("; })", out);
    return;
  }
  gen_call_inner(n);
}

static void gen_expr(Node *n) {
  switch (n->kind) {
    case N_INT: {
      for (const char *p = n->text; *p; p++) if (*p != '_') fputc(*p, out);
      fputs("LL", out);
      return;
    }
    case N_FLOAT: fputs(n->text, out); return;
    case N_STR:
      fputs("mou_str_lit(", out);
      print_c_string(n->text);
      fprintf(out, ", %dLL)", (int)strlen(n->text));
      return;
    case N_BOOL: fputs(!strcmp(n->text, "true") ? "1" : "0", out); return;
    case N_IDENT:
      if (!strcmp(n->text, "unit")) fputs("0", out);
      else if (subst_name && n->uid == subst_uid) fputs(subst_name, out);
      else fprintf(out, "mou_v%d", n->uid);
      return;
    case N_LIST:
      if (n->nkids == 0) { fputs("mou_list_new()", out); return; }
      fprintf(out, "mou_list_of(%d", n->nkids);
      for (int i = 0; i < n->nkids; i++) { fputs(", ", out); gen_box_expr(n->kids[i]); }
      fputc(')', out);
      return;
    case N_STRUCT_LIT: {
      StructInfo *s = find_struct(intern(n->text));
      fprintf(out, "(Mou_%s){", n->text);
      if (s) {
        for (int j = 0; j < s->nfields; j++) {
          if (j) fputs(", ", out);
          fprintf(out, ".mou_f_%s = ", s->fnames[j]);
          for (int i = 0; i < n->nkids; i++)
            if (!strcmp(n->kids[i]->text, s->fnames[j]))
              gen_expr(n->kids[i]->kids[0]);
        }
      }
      fputc('}', out);
      return;
    }
    case N_RECORD_UPDATE: {
      int id = tmp_counter++;
      fprintf(out, "({ Mou_%s _ru%d = ", n->ty->name, id);
      gen_expr(n->kids[0]);
      fputc(';', out);
      for (int i = 1; i < n->nkids; i++) {
        fprintf(out, " _ru%d.mou_f_%s = ", id, n->kids[i]->text);
        gen_expr(n->kids[i]->kids[0]);
        fputc(';', out);
      }
      fprintf(out, " _ru%d; })", id);
      return;
    }
    case N_MEMBER: {
      Node *base = n->kids[0];
      Type *bt = base->ty;
      if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Caps")) {
        fputc('(', out); gen_expr(base);
        fprintf(out, ").mou_cap_%s", n->text);
        return;
      }
      if (!strcmp(n->text, "len") && bt &&
          (bt->kind == TY_STR || bt->kind == TY_BYTES ||
           bt->kind == TY_LIST || bt->kind == TY_MAP)) {
        fputc('(', out); gen_expr(base); fputs(").len", out);
        return;
      }
      if (!strcmp(n->text, "str") && bt &&
          (bt->kind == TY_INT || bt->kind == TY_FLOAT ||
           bt->kind == TY_BOOL || bt->kind == TY_STR)) {
        if (bt->kind == TY_STR) {
          fputc('(', out); gen_expr(base); fputc(')', out);
          return;
        }
        if (bt->kind == TY_FLOAT) fputs("mou_float_str(", out);
        else if (bt->kind == TY_BOOL) fputs("mou_bool_str(", out);
        else fputs("mou_int_str(", out);
        gen_expr(base); fputc(')', out);
        return;
      }
      /* struct field / Response.body / Response.status */
      if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Response") &&
          !strcmp(n->text, "headers")) {
        fputs("mou_str_from_cstr((", out); gen_expr(base);
        fputs(").headers)", out);
        return;
      }
      fputc('(', out); gen_expr(base);
      if (bt && bt->kind == TY_NAMED &&
          (!strcmp(bt->name, "Response") || !strcmp(bt->name, "ProcResult") ||
           !strcmp(bt->name, "Err")))
        fprintf(out, ").%s", n->text);
      else
        fprintf(out, ").mou_f_%s", n->text);
      return;
    }
    case N_CALL: gen_call(n); return;
    case N_INDEX: {
      Type *bt = n->kids[0]->ty;
      int id = tmp_counter++;
      fputs("({ ", out);
      gen_diag_site(n);
      fprintf(out, "MouVal _ix%d = ", id);
      if (bt && bt->kind == TY_MAP) fputs("mou_map_get_val(", out);
      else fputs("mou_list_get_val(", out);
      gen_expr(n->kids[0]); fputs(", ", out); gen_expr(n->kids[1]);
      fprintf(out, "); ");
      char var[64]; snprintf(var, sizeof var, "_ix%d", id);
      gen_unbox_var(var, n->ty);
      fputs("; })", out);
      return;
    }
    case N_TRY: {
      int id = tmp_counter++;
      char val[64]; snprintf(val, sizeof val, "_tr%d.val", id);
      fprintf(out, "({ MouResult _tr%d = ", id);
      gen_expr(n->kids[0]);
      fprintf(out, "; if (!_tr%d.ok) { _mou_result = _tr%d; "
                   "goto _mou_epilogue; } ", id, id);
      gen_unbox_var(val, n->ty);
      fputs("; })", out);
      return;
    }
    case N_UNARY:
      fprintf(out, "(%s(", n->text);
      gen_expr(n->kids[0]);
      fputs("))", out);
      return;
    case N_BINARY: {
      const char *op = n->text;
      Type *lt = n->kids[0]->ty;
      if (!strcmp(op, "==")) { gen_eq_expr(n->kids[0], n->kids[1]); return; }
      if (!strcmp(op, "!=")) {
        fputs("(!", out); gen_eq_expr(n->kids[0], n->kids[1]); fputc(')', out);
        return;
      }
      if (!strcmp(op, "+") && lt && lt->kind == TY_STR) {
        fputs("mou_str_concat(", out);
        gen_expr(n->kids[0]); fputs(", ", out); gen_expr(n->kids[1]); fputc(')', out);
        return;
      }
      if ((!strcmp(op, "/") || !strcmp(op, "%")) && lt && lt->kind == TY_INT) {
        fputs("({ ", out);
        gen_diag_site(n);
        fprintf(out, "%s(", !strcmp(op, "/") ? "mou_idiv" : "mou_imod");
        gen_expr(n->kids[0]); fputs(", ", out); gen_expr(n->kids[1]);
        fputs("); })", out);
        return;
      }
      if (lt && lt->kind == TY_STR &&
          (!strcmp(op, "<") || !strcmp(op, "<=") ||
           !strcmp(op, ">") || !strcmp(op, ">="))) {
        fputs("(mou_str_cmp(", out);
        gen_expr(n->kids[0]); fputs(", ", out); gen_expr(n->kids[1]);
        fprintf(out, ") %s 0)", op);
        return;
      }
      fputc('(', out); gen_expr(n->kids[0]);
      fprintf(out, " %s ", op);
      gen_expr(n->kids[1]); fputc(')', out);
      return;
    }
    default: fputs("0", out); return;
  }
}

/* --- deferred body ensures (ensure mentioning `result`) ---
   Each such ensure site gets a generated check function taking the
   captured variables (by value, at the moment the ensure executes)
   plus the eventual result; registration pushes it on the runtime
   deferred stack, the epilogue runs them in registration order. */
typedef struct { Node *node; FnInfo *fn; int index; } DeferredSite;
static DeferredSite *deferred_sites;
static int ndeferred_sites, capdeferred_sites;

static int expr_mentions_uid(Node *n, int uid) {
  if (n->kind == N_IDENT && n->uid == uid) return 1;
  for (int i = 0; i < n->nkids; i++)
    if (expr_mentions_uid(n->kids[i], uid)) return 1;
  return 0;
}
static void collect_deferred(Node *n, FnInfo *fn, int *counter) {
  if (n->kind == N_ENSURE && n->aux &&
      expr_mentions_uid(n->kids[0], n->aux)) {
    if (ndeferred_sites == capdeferred_sites) {
      capdeferred_sites = capdeferred_sites ? capdeferred_sites * 2 : 16;
      deferred_sites = realloc(deferred_sites,
                               capdeferred_sites * sizeof(DeferredSite));
      if (!deferred_sites) exit(2);
    }
    deferred_sites[ndeferred_sites++] =
      (DeferredSite){n, fn, (*counter)++};
  }
  for (int i = 0; i < n->nkids; i++) collect_deferred(n->kids[i], fn, counter);
}
static DeferredSite *find_deferred_site(Node *n) {
  for (int i = 0; i < ndeferred_sites; i++)
    if (deferred_sites[i].node == n) return &deferred_sites[i];
  return NULL;
}
/* captured variables of a deferred ensure: idents other than result/unit */
static void collect_captures(Node *n, int result_uid,
                             Node **caps, int *ncaps, int maxcaps) {
  if (n->kind == N_IDENT && n->uid && n->uid != result_uid &&
      strcmp(n->text, "unit")) {
    for (int i = 0; i < *ncaps; i++)
      if (caps[i]->uid == n->uid) return;
    if (*ncaps < maxcaps) caps[(*ncaps)++] = n;
    return;
  }
  for (int i = 0; i < n->nkids; i++)
    collect_captures(n->kids[i], result_uid, caps, ncaps, maxcaps);
}
#define MAX_CAPTURES 64
static void collect_all_deferred(void) {
  for (int i = 0; i < nfns; i++) {
    FnInfo *f = &fns[i];
    int counter = 0;
    for (int j = 0; j < f->node->nkids; j++)
      if (f->node->kids[j]->kind == N_EXPR_STMT)
        collect_deferred(f->node->kids[j], f, &counter);
  }
  for (int i = 0; i < ndeferred_sites; i++) {
    Node *caps[MAX_CAPTURES]; int ncaps = 0;
    collect_captures(deferred_sites[i].node->kids[0],
                     deferred_sites[i].node->aux, caps, &ncaps, MAX_CAPTURES);
    if (ncaps >= MAX_CAPTURES)
      diag("E_SEMA_010", deferred_sites[i].node->line,
           deferred_sites[i].node->col, "fewer captured variables",
           "split the ensure clause; at most 63 variables can be captured",
           "ensure captures too many variables");
  }
}
static void gen_deferred_helpers(void) {
  collect_all_deferred();
  for (int i = 0; i < ndeferred_sites; i++) {
    DeferredSite *site = &deferred_sites[i];
    Node *n = site->node;
    Node *caps[MAX_CAPTURES]; int ncaps = 0;
    collect_captures(n->kids[0], n->aux, caps, &ncaps, MAX_CAPTURES);
    char rt[128]; ctype_str(site->fn->ret, rt, sizeof rt);
    fprintf(out, "static int mou_deferred_%s_%d(", site->fn->name, site->index);
    for (int j = 0; j < ncaps; j++) {
      char ct[128]; ctype_str(caps[j]->ty, ct, sizeof ct);
      fprintf(out, "%s%s mou_v%d", j ? ", " : "", ct, caps[j]->uid);
    }
    fprintf(out, "%s%s mou_v%d) {\n  return (", ncaps ? ", " : "", rt, n->aux);
    gen_expr(n->kids[0]);
    fputs(");\n}\n", out);
    fprintf(out, "static int mou_deferred_wrap_%s_%d(MouVal *_caps, "
                 "MouVal _result) {\n  return mou_deferred_%s_%d(",
            site->fn->name, site->index, site->fn->name, site->index);
    for (int j = 0; j < ncaps; j++) {
      char val[64]; snprintf(val, sizeof val, "_caps[%d]", j);
      if (j) fputs(", ", out);
      gen_unbox_var(val, caps[j]->ty);
    }
    if (ncaps) fputs(", ", out);
    gen_unbox_var("_result", site->fn->ret);
    fputs(");\n}\n", out);
  }
  if (ndeferred_sites) fputc('\n', out);
}

static void gen_block(Node *n) {
  fputs("{\n", out);
  for (int i = 0; i < n->nkids; i++) gen_stmt(n->kids[i]);
  fputs("}\n", out);
}
static void gen_stmt(Node *n) {
  switch (n->kind) {
    case N_LET: {
      int idx = 0;
      if (idx < n->nkids && n->kids[idx]->kind == N_IDENT &&
          n->kids[idx]->text && !strcmp(n->kids[idx]->text, "mut")) idx++;
      if (idx < n->nkids && n->kids[idx]->kind == N_TYPE) idx++;
      char ct[128]; ctype_str(n->ty, ct, sizeof ct);
      fprintf(out, "%s mou_v%d = ", ct, n->uid);
      gen_expr(n->kids[idx]);
      fprintf(out, ";\n(void)mou_v%d;\n", n->uid);
      return;
    }
    case N_RETURN:
      fputs("_mou_result = ", out);
      if (n->nkids) gen_expr(n->kids[0]); else fputs("0", out);
      fputs("; goto _mou_epilogue;\n", out);
      return;
    case N_REQUIRE: case N_ENSURE: {
      const char *kind = n->kind == N_REQUIRE ? "require" : "ensure";
      DeferredSite *site =
        n->kind == N_ENSURE ? find_deferred_site(n) : NULL;
      if (site) {
        Node *caps[MAX_CAPTURES]; int ncaps = 0;
        collect_captures(n->kids[0], n->aux, caps, &ncaps, MAX_CAPTURES);
        int id = tmp_counter++;
        fprintf(out, "{ MouVal *_dc%d = mou_alloc(sizeof(MouVal) * %d); ",
                id, ncaps ? ncaps : 1);
        for (int j = 0; j < ncaps; j++) {
          fprintf(out, "_dc%d[%d] = ", id, j);
          gen_box_expr(caps[j]);
          fputs("; ", out);
        }
        fprintf(out, "mou_deferred_push(mou_deferred_wrap_%s_%d, _dc%d, ",
                site->fn->name, site->index, id);
        print_c_string(gen_fn->name);
        fprintf(out, ", \"ensure\", %d, %d, ", n->line, n->col);
        print_c_string(n->file ? n->file : "");
        fputs("); }\n", out);
      } else {
        fprintf(out, "if (!(");
        gen_expr(n->kids[0]);
        fprintf(out, ")) mou_contract_panic(");
        print_c_string(gen_fn->name);
        fprintf(out, ", \"%s\", %d, %d, ", kind, n->line, n->col);
        print_c_string(n->file ? n->file : "");
        fputs(");\n", out);
      }
      return;
    }
    case N_IF:
      fputs("if (", out); gen_expr(n->kids[0]); fputs(") ", out);
      gen_block(n->kids[1]);
      if (n->nkids > 2) { fputs("else ", out); gen_block(n->kids[2]); }
      return;
    case N_WHILE:
      fputs("while (", out); gen_expr(n->kids[0]);
      fputs(") {\n", out);
      gen_diag_site(n);
      fputs("\nmou_budget_checkpoint();\n", out);
      for (int i = 0; i < n->kids[1]->nkids; i++)
        gen_stmt(n->kids[1]->kids[i]);
      fputs("}\n", out);
      return;
    case N_ASSIGN:
      fprintf(out, "mou_v%d = ", n->kids[0]->uid);
      gen_expr(n->kids[1]);
      fputs(";\n", out);
      return;
    case N_EXPR_STMT:
      if (n->text && !strcmp(n->text, "block")) { gen_block(n); return; }
      fputs("(void)(", out); gen_expr(n->kids[0]); fputs(");\n", out);
      return;
    case N_BREAK: fputs("break;\n", out); return;
    case N_CONTINUE: fputs("continue;\n", out); return;
    default: return;
  }
}

static void gen_default(Type *t) {
  char ct[128]; ctype_str(t, ct, sizeof ct);
  if (!t) { fputs("0", out); return; }
  switch (t->kind) {
    case TY_FLOAT: fputs("0.0", out); return;
    case TY_STR: case TY_BYTES: fputs("mou_str_lit(\"\", 0)", out); return;
    case TY_LIST: fputs("mou_list_new()", out); return;
    case TY_MAP: fputs("mou_map_new()", out); return;
    case TY_OPTION: fputs("mou_none()", out); return;
    case TY_RESULT: fputs("mou_result_ok(mou_box_unit(0))", out); return;
    case TY_NAMED: fprintf(out, "(%s){0}", ct); return;
    default: fputs("0", out); return;
  }
}

static int *struct_emit_state;
static void gen_struct_def(int i) {
  if (struct_emit_state[i]) return;
  struct_emit_state[i] = 1;
  StructInfo *s = &structs[i];
  for (int j = 0; j < s->nfields; j++) {
    Type *ft = s->ftypes[j];
    if (ft && ft->kind == TY_NAMED) {
      StructInfo *dep = find_struct(ft->name);
      if (dep) gen_struct_def((int)(dep - structs));
    }
  }
  fprintf(out, "struct Mou_%s {\n", s->name);
  for (int j = 0; j < s->nfields; j++) {
    char ct[128]; ctype_str(s->ftypes[j], ct, sizeof ct);
    fprintf(out, "  %s mou_f_%s;\n", ct, s->fnames[j]);
  }
  if (s->nfields == 0) fputs("  int mou_dummy;\n", out);
  fputs("};\n", out);
}
static void gen_eq_field(Type *t, const char *a, const char *b) {
  if (t && t->kind == TY_NAMED && find_struct(t->name)) {
    fprintf(out, "mou_eq_%s(%s, %s)", t->name, a, b);
    return;
  }
  if (t && (t->kind == TY_STR || t->kind == TY_BYTES)) {
    fprintf(out, "mou_str_eq(%s, %s)", a, b);
    return;
  }
  if (t && type_is_ptr_boxed(t)) {
    fputs("mou_val_eq(", out);
    gen_box_var(a, t);
    fputs(", ", out);
    gen_box_var(b, t);
    fputc(')', out);
    return;
  }
  if (t && t->kind == TY_NAMED && !strcmp(t->name, "Err")) {
    fprintf(out, "mou_val_eq(mou_box_err(%s), mou_box_err(%s))", a, b);
    return;
  }
  if (t && t->kind == TY_NAMED && !strcmp(t->name, "Response")) {
    fprintf(out, "mou_val_eq(mou_box_response(%s), mou_box_response(%s))", a, b);
    return;
  }
  if (t && t->kind == TY_NAMED && !strcmp(t->name, "Json")) {
    fprintf(out, "mou_val_eq(%s, %s)", a, b);
    return;
  }
  if (t && t->kind == TY_NAMED) {
    fprintf(out, "mou_val_eq(mou_box_cap(%s), mou_box_cap(%s))", a, b);
    return;
  }
  fprintf(out, "(%s == %s)", a, b);
}

static FnInfo *validate_main(const char *srcpath);
static void codegen(Node *root, const char *srcpath) {
  (void)root;
  FnInfo *main_fn = validate_main(srcpath);

  fprintf(out, "/* generated by mouc from %s; do not edit */\n", srcpath);
  fputs("#include \"mou_rt.h\"\n\n", out);

  /* caps struct */
  fputs("typedef struct {\n", out);
  if (ncaps == 0) fputs("  int mou_dummy;\n", out);
  for (int i = 0; i < ncaps; i++)
    fprintf(out, "  MouCap mou_cap_%s;\n", caps_tab[i].name);
  fputs("} MouCapsGen;\n\n", out);

  for (int i = 0; i < nstructs; i++)
    fprintf(out, "typedef struct Mou_%s Mou_%s;\n", structs[i].name, structs[i].name);
  struct_emit_state = arena_alloc(sizeof(int) * (nstructs ? nstructs : 1));
  for (int i = 0; i < nstructs; i++) gen_struct_def(i);
  fputc('\n', out);

  for (int i = 0; i < nstructs; i++)
    fprintf(out, "int mou_eq_%s(Mou_%s a, Mou_%s b);\n",
            structs[i].name, structs[i].name, structs[i].name);
  for (int i = 0; i < nstructs; i++) {
    StructInfo *s = &structs[i];
    fprintf(out, "int mou_eq_%s(Mou_%s a, Mou_%s b) {\n"
                 "  (void)a; (void)b;\n  return ",
            s->name, s->name, s->name);
    if (s->nfields == 0) fputs("1", out);
    for (int j = 0; j < s->nfields; j++) {
      char a[256], b[256];
      snprintf(a, sizeof a, "a.mou_f_%s", s->fnames[j]);
      snprintf(b, sizeof b, "b.mou_f_%s", s->fnames[j]);
      if (j) fputs(" && ", out);
      gen_eq_field(s->ftypes[j], a, b);
    }
    fputs(";\n}\n", out);
  }
  fputc('\n', out);

  /* prototypes */
  for (int i = 0; i < nfns; i++) {
    FnInfo *f = &fns[i];
    char rt[128]; ctype_str(f->ret, rt, sizeof rt);
    if (!strcmp(f->name, "main")) fprintf(out, "%s mou_user_main(", rt);
    else fprintf(out, "%s mou_fn_%s(", rt, f->name);
    if (f->nparams == 0) fputs("void", out);
    for (int j = 0; j < f->nparams; j++) {
      char ct[128]; ctype_str(f->ptypes[j], ct, sizeof ct);
      fprintf(out, "%s%s", j ? ", " : "", ct);
    }
    fputs(");\n", out);
  }
  fputc('\n', out);

  gen_deferred_helpers();

  /* definitions */
  for (int i = 0; i < nfns; i++) {
    FnInfo *f = &fns[i];
    char rt[128]; ctype_str(f->ret, rt, sizeof rt);
    if (!strcmp(f->name, "main")) fprintf(out, "%s mou_user_main(", rt);
    else fprintf(out, "%s mou_fn_%s(", rt, f->name);
    if (f->nparams == 0) fputs("void", out);
    for (int j = 0; j < f->nparams; j++) {
      char ct[128]; ctype_str(f->ptypes[j], ct, sizeof ct);
      fprintf(out, "%s%s mou_v%d", j ? ", " : "", ct, f->puids[j]);
    }
    fputs(") {\n", out);
    gen_fn = f;
    for (int j = 0; j < f->nparams; j++)
      fprintf(out, "(void)mou_v%d;\n", f->puids[j]);
    fprintf(out, "%s _mou_result = ", rt);
    gen_default(f->ret);
    fputs(";\n", out);
    gen_diag_site(f->node);
    fputs("\n", out);
    fprintf(out, "mou_depth_enter(");
    print_c_string(f->name);
    fputs(");\n", out);
    int nlimits = 0;
    for (int j = 0; j < f->neffects; j++) {
      if (f->limits[j] < 0) continue;
      nlimits++;
      fputs("mou_limit_push(", out);
      print_c_string(f->name);
      fputs(", ", out);
      print_c_string(f->effects[j]);
      fprintf(out, ", %lldLL);\n", f->limits[j]);
    }
    fputs("int _mou_deferred_mark = mou_deferred_mark();\n", out);
    /* signature requires, in declaration order */
    for (int j = 0; j < f->node->nkids; j++) {
      Node *k = f->node->kids[j];
      if (k->kind != N_REQUIRE) continue;
      fputs("if (!(", out);
      gen_expr(k->kids[0]);
      fputs(")) mou_contract_panic(", out);
      print_c_string(f->name);
      fprintf(out, ", \"requires\", %d, %d, ", k->line, k->col);
      print_c_string(k->file ? k->file : "");
      fputs(");\n", out);
    }
    Node *body = NULL;
    for (int j = 0; j < f->node->nkids; j++)
      if (f->node->kids[j]->kind == N_EXPR_STMT) body = f->node->kids[j];
    if (body) for (int j = 0; j < body->nkids; j++) gen_stmt(body->kids[j]);
    fputs("goto _mou_epilogue;\n_mou_epilogue:\n", out);
    fputs("mou_deferred_run(_mou_deferred_mark, ", out);
    gen_box_var("_mou_result", f->ret);
    fputs(");\n", out);
    /* signature ensures, in declaration order, result bound */
    for (int j = 0; j < f->node->nkids; j++) {
      Node *k = f->node->kids[j];
      if (k->kind != N_ENSURE) continue;
      fputs("if (!(", out);
      subst_uid = k->aux; subst_name = "_mou_result";
      gen_expr(k->kids[0]);
      subst_name = NULL;
      fputs(")) mou_contract_panic(", out);
      print_c_string(f->name);
      fprintf(out, ", \"ensures\", %d, %d, ", k->line, k->col);
      print_c_string(k->file ? k->file : "");
      fputs(");\n", out);
    }
    if (nlimits) fprintf(out, "mou_limit_pop(%d);\n", nlimits);
    fputs("mou_depth_exit();\nreturn _mou_result;\n}\n\n", out);
    gen_fn = NULL;
  }

  /* C entry: build caps + budget from program block */
  fputs("int main(int argc, char **argv) {\n", out);
  fprintf(out, "  mou_budget_init(%lldLL, %lldLL, %lldLL);\n",
          budget_cpu_set ? budget_cpu_ms : -1LL,
          budget_mem_set ? budget_mem_mb : -1LL,
          budget_net_set ? budget_net_bytes : -1LL);
  fputs("  mou_args_init(argc, argv);\n", out);
  fputs("  MouCapsGen mou_caps = {0};\n  (void)mou_caps;\n", out);
  for (int i = 0; i < ncaps; i++) {
    fprintf(out, "  mou_caps.mou_cap_%s = (MouCap){", caps_tab[i].name);
    print_c_string(caps_tab[i].kind ? caps_tab[i].kind : "");
    fputs(", ", out);
    print_c_string(caps_tab[i].scope ? caps_tab[i].scope : "");
    fputs("};\n", out);
  }
  const char *arg = main_fn->nparams == 1 ? "mou_caps" : "";
  if (main_fn->ret->kind == TY_RESULT)
    fprintf(out, "  return mou_main_result(mou_user_main(%s));\n", arg);
  else
    fprintf(out, "  (void)mou_user_main(%s);\n  return 0;\n", arg);
  fputs("}\n", out);
}


/* ---------- x86-64 assembly code generation (M4) ---------- */
/* Emits GNU-as Intel-free (AT&T) x86-64 assembly, assembled and linked
   with the system as/ld only: `mouc build --backend=asm` never runs cc.
   The runtime is linked as the prebuilt object runtime/mou_rt.o (built
   once from runtime/mou_rt.c by `make runtime`, the bootstrap archive);
   generated code itself has no cc dependency. Linking uses the system
   crt1.o/crti.o/crtn.o + libc.so and the dynamic linker, all located by
   searching the standard library directories (no cc query).
 *
 * Value representation: every Moulang value is a MouVal (40 bytes, the
 * runtime's boxing model) in a 48-byte stack slot; Int/Float/Bool
 * locals and parameters are unboxed 8-byte slots. Generated functions use
 * a pointer ABI: void mou_fn_<name>(MouVal *out, MouVal *arg0, ...)
 * (System V AMD64: out/arg0..arg4 in rdi,rsi,rdx,rcx,r8,r9, further
 * args on the stack; rsp is 16-byte aligned at every call). Int/Float/
 * Bool arithmetic, comparisons, short-circuit logic and control flow are
 * emitted directly (Float in xmm registers, stored in MouVal.f);
 * complex operations call the mou_asm_* runtime helpers, which adapt
 * the pointer ABI to the native runtime. User structs are compact
 * field-packed boxes with a rodata descriptor (see mou_rt.h);
 * List/Map/Option/Result/Caps/ProcResult use the same heap boxing as
 * the C backend. Stores write tag + payload only; deep equality reads
 * tag + payload, so it behaves as in the C backend. Each function is
 * emitted in its own .text section for --gc-sections. Argument/operand
 * evaluation order is left-to-right.
 *
 * Output is deterministic: no timestamps, paths, addresses or random
 * labels; string/float constants are interned in first-use order and
 * labels are sequential, so the same source always yields byte-identical
 * assembly (the self-hosting A/B comparison premise). */

/* MouVal layout (runtime/mou_rt.h): tag@0, payload union@8 (i/f/s/err/
   resp/cap/ptr+size), sizeof 40; complex slots are 48 bytes */
#define ASM_VAL_SIZE 40
#define ASM_SLOT_SIZE 48
#define ASM_F_TAG 0
#define ASM_F_I 8
#define ASM_F_F 8
#define ASM_F_S_DATA 8
#define ASM_F_S_LEN 16
#define ASM_F_RESP_BODY_DATA 8
#define ASM_F_RESP_BODY_LEN 16
#define ASM_F_RESP_STATUS 24
#define ASM_F_RESP_HEADERS 32
#define ASM_F_ERR_CODE_DATA 8
#define ASM_F_ERR_CODE_LEN 16
#define ASM_F_ERR_MSG_DATA 24
#define ASM_F_ERR_MSG_LEN 32
#define ASM_F_CAP_KIND 8
#define ASM_F_CAP_SCOPE 16
#define ASM_F_PTR 8
#define ASM_F_SIZE 16
enum { ASM_TAG_UNIT, ASM_TAG_INT, ASM_TAG_FLOAT, ASM_TAG_BOOL, ASM_TAG_STR,
       ASM_TAG_ERR, ASM_TAG_RESPONSE, ASM_TAG_CAP, ASM_TAG_PTR,
       ASM_TAG_LIST, ASM_TAG_MAP, ASM_TAG_OPTION, ASM_TAG_RESULT,
       ASM_TAG_STRUCT, ASM_TAG_CAPS, ASM_TAG_PROCRESULT }; /* = runtime tags */

/* interned rodata constants, in first-use order */
typedef struct { char *data; int len; } AsmStr;
static AsmStr *asm_strs; static int asm_nstrs, asm_capstrs;
static int asm_intern_str(const char *data, int len) {
  for (int i = 0; i < asm_nstrs; i++)
    if (asm_strs[i].len == len && !memcmp(asm_strs[i].data, data, len))
      return i;
  if (asm_nstrs == asm_capstrs) {
    asm_capstrs = asm_capstrs ? asm_capstrs * 2 : 64;
    asm_strs = realloc(asm_strs, asm_capstrs * sizeof(AsmStr));
    if (!asm_strs) exit(2);
  }
  asm_strs[asm_nstrs].data = arena_strndup(data, len);
  asm_strs[asm_nstrs].len = len;
  return asm_nstrs++;
}
static int asm_intern_cstr(const char *s) {
  return asm_intern_str(s, (int)strlen(s));
}
static uint64_t *asm_floats; static int asm_nfloats, asm_capfloats;
static int asm_intern_float(uint64_t bits) {
  for (int i = 0; i < asm_nfloats; i++)
    if (asm_floats[i] == bits) return i;
  if (asm_nfloats == asm_capfloats) {
    asm_capfloats = asm_capfloats ? asm_capfloats * 2 : 32;
    asm_floats = realloc(asm_floats, asm_capfloats * sizeof(uint64_t));
    if (!asm_floats) exit(2);
  }
  asm_floats[asm_nfloats] = bits;
  return asm_nfloats++;
}

/* per-function frame state. A slot is identified by its offset: the
   distance from %rbp down to the slot's first byte, so the slot lives
   at -off(%rbp) and field f at -(off-f)(%rbp). */
typedef struct { int uid; int off; int kind; } AsmSlot; /* kind: 0 boxed, 1 Int, 2 Float, 3 Bool */
static AsmSlot *asm_slots; static int asm_nslots, asm_capslots;
static int asm_result_off, asm_epilogue_label, asm_label_counter;
static int asm_loop_break[256], asm_loop_cont[256], asm_loop_depth;
static int asm_temp_cursor; /* frame offset where temp slots start */
static int asm_temp_top, asm_temp_max;
static FnInfo *asm_fn;

static void asm_emit(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt);
  vfprintf(out, fmt, ap);
  va_end(ap);
}
static int asm_new_label(void) { return asm_label_counter++; }
static void asm_slot_add(int uid, int off, int kind) {
  if (asm_nslots == asm_capslots) {
    asm_capslots = asm_capslots ? asm_capslots * 2 : 64;
    asm_slots = realloc(asm_slots, asm_capslots * sizeof(AsmSlot));
    if (!asm_slots) exit(2);
  }
  asm_slots[asm_nslots++] = (AsmSlot){uid, off, kind};
}
static int asm_slot_off(int uid) {
  for (int i = asm_nslots - 1; i >= 0; i--)
    if (asm_slots[i].uid == uid) return asm_slots[i].off;
  return 0; /* unreachable in a sema-clean program */
}
static int asm_slot_kind(int uid) {
  for (int i = asm_nslots - 1; i >= 0; i--)
    if (asm_slots[i].uid == uid) return asm_slots[i].kind;
  return 0;
}
static int asm_scalar_kind(Type *t) {
  if (t && (t->kind == TY_INT || t->kind == TY_FLOAT ||
            t->kind == TY_BOOL))
    return (int)t->kind;
  return 0;
}
/* compact struct field kinds (runtime/mou_rt.h descriptor) */
static int asm_field_kind(Type *t) {
  if (!t) return 0;
  switch (t->kind) {
    case TY_INT: return 0;
    case TY_FLOAT: return 1;
    case TY_BOOL: return 2;
    case TY_UNIT: return 3;
    case TY_STR: return 4;
    case TY_BYTES: return 16;
    case TY_LIST: return 8;
    case TY_MAP: return 9;
    case TY_OPTION: return 10;
    case TY_RESULT: return 11;
    case TY_NAMED:
      if (!strcmp(t->name, "Err")) return 5;
      if (!strcmp(t->name, "Response")) return 6;
      if (!strcmp(t->name, "Caps")) return 13;
      if (!strcmp(t->name, "ProcResult")) return 14;
      if (!strcmp(t->name, "Json")) return 15;
      if (find_struct(t->name)) return 12;
      return 7;
    default: return 0;
  }
}
static int asm_field_size(int kind) {
  static const int sizes[] = {8, 8, 8, 8, 16, 32, 32, 16, 16, 16, 16,
                              16, 16, 16, 16, 40, 16};
  return sizes[kind];
}
static int asm_field_tag(int kind) {
  static const int tags[] = {1, 2, 3, 0, 4, 5, 6, 7, 9, 10, 11, 12,
                             13, 14, 15, 0, 4};
  return tags[kind];
}
static int asm_struct_field_off(StructInfo *s, int fidx) {
  int off = 0;
  for (int j = 0; j < fidx; j++)
    off += asm_field_size(asm_field_kind(s->ftypes[j]));
  return off;
}
static void asm_diag_site(Node *n) {
  asm_emit("    leaq .Lstr%d(%%rip), %%rax\n",
           asm_intern_cstr(n->file ? n->file : ""));
  asm_emit("    movq %%rax, mou_diag_file(%%rip)\n");
  asm_emit("    movq $%d, mou_diag_line(%%rip)\n", n->line);
  asm_emit("    movq $%d, mou_diag_col(%%rip)\n", n->col);
}
static int asm_temp_claim(int n) {
  int base = asm_temp_top;
  asm_temp_top += n;
  if (asm_temp_top > asm_temp_max) asm_temp_max = asm_temp_top;
  return base;
}
static void asm_temp_release(int n) { asm_temp_top -= n; }
static int asm_temp_off(int idx) {
  return asm_temp_cursor + (idx + 1) * ASM_SLOT_SIZE;
}
/* displacement of field f of the slot at offset off */
static int asm_disp(int off, int f) { return -(off - f); }

static void asm_zero_slot(int off) {
  asm_emit("    leaq %d(%%rbp), %%rdi\n", -off);
  asm_emit("    xorl %%eax, %%eax\n");
  asm_emit("    movl $5, %%ecx\n");
  asm_emit("    rep stosq\n");
}
static void asm_copy_slot(int dst, int src) {
  if (dst == src) return;
  asm_emit("    leaq %d(%%rbp), %%rsi\n", -src);
  asm_emit("    leaq %d(%%rbp), %%rdi\n", -dst);
  asm_emit("    movl $5, %%ecx\n");
  asm_emit("    rep movsq\n");
}
/* store tag + int64 payload held in %r10 into a fresh slot */
static void asm_store_int(int dest, int tag) {
  asm_emit("    movq $%d, %d(%%rbp)\n", tag, asm_disp(dest, ASM_F_TAG));
  asm_emit("    movq %%r10, %d(%%rbp)\n", asm_disp(dest, ASM_F_I));
}
static void asm_store_bool_r10(int dest) { asm_store_int(dest, ASM_TAG_BOOL); }
/* store tag STR + data/len held in %r10/%r11 */
static void asm_store_str(int dest) {
  asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_STR, asm_disp(dest, ASM_F_TAG));
  asm_emit("    movq %%r10, %d(%%rbp)\n", asm_disp(dest, ASM_F_S_DATA));
  asm_emit("    movq %%r11, %d(%%rbp)\n", asm_disp(dest, ASM_F_S_LEN));
}
static void asm_call(const char *sym) { asm_emit("    call %s\n", sym); }
static void asm_lea_slot(const char *reg, int off) {
  asm_emit("    leaq %d(%%rbp), %s\n", -off, reg);
}
static void asm_contract_panic_call(const char *kind, Node *n) {
  asm_emit("    leaq .Lstr%d(%%rip), %%rdi\n", asm_intern_cstr(asm_fn->name));
  asm_emit("    leaq .Lstr%d(%%rip), %%rsi\n", asm_intern_cstr(kind));
  asm_emit("    movl $%d, %%edx\n", n->line);
  asm_emit("    movl $%d, %%ecx\n", n->col);
  asm_emit("    leaq .Lstr%d(%%rip), %%r8\n",
           asm_intern_cstr(n->file ? n->file : ""));
  asm_call("mou_contract_panic");
}

static void asm_gen_expr(Node *n, int dest);
static void asm_gen_stmt(Node *n);

static void asm_gen_call(Node *n, int dest) {
  Node *callee = n->kids[0];
  int nargs = n->nkids - 1;
  if (callee->kind == N_MEMBER) {
    asm_diag_site(n);
    Node *base = callee->kids[0];
    const char *m = callee->text;
    if (base->kind == N_IDENT && !base->uid && is_module_name(base->text)) {
      /* every stdlib helper has shape (out, arg0, arg1, arg2) */
      if (!strcmp(base->text, "map") && !strcmp(m, "empty")) {
        asm_lea_slot("%rdi", dest);
        asm_call("mou_asm_map_new");
        return;
      }
      int t = asm_temp_claim(nargs);
      for (int i = 0; i < nargs; i++)
        asm_gen_expr(n->kids[1 + i], asm_temp_off(t + i));
      static const char *regs[] = {"%rsi", "%rdx", "%rcx"};
      asm_lea_slot("%rdi", dest);
      for (int i = 0; i < nargs && i < 3; i++)
        asm_lea_slot(regs[i], asm_temp_off(t + i));
      if (!strcmp(base->text, "list") &&
          (!strcmp(m, "sum") || !strcmp(m, "min") ||
           !strcmp(m, "max")))
        asm_emit("    call mou_asm_list_%s_%s\n", m,
                 n->ty && n->ty->kind == TY_FLOAT ? "float" : "int");
      else
        asm_emit("    call mou_asm_%s_%s\n", base->text, m);
      asm_temp_release(nargs);
      return;
    }
    Type *bt = base->ty;
    const char *helper = NULL;
    int helper_args = 0; /* value args after the capability/base */
    if (bt && bt->kind == TY_NAMED && !strcmp(m, "narrow") &&
        (!strcmp(bt->name, "Net") || !strcmp(bt->name, "IoRead") ||
         !strcmp(bt->name, "IoWrite") ||
         !strcmp(bt->name, "IoReadDir") ||
         !strcmp(bt->name, "IoWriteDir") ||
         !strcmp(bt->name, "Proc")))
      { helper = "mou_asm_cap_narrow"; helper_args = 1; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Net"))
      { helper = !strcmp(m, "request") ? "mou_asm_cap_net_request"
                 : !strcmp(m, "open_session")
                     ? "mou_asm_cap_net_open_session"
                     : "mou_asm_cap_net_get";
        helper_args = !strcmp(m, "request") ? 4
                      : !strcmp(m, "open_session") ? 5 : 1; }
    else if (bt && bt->kind == TY_NAMED &&
             !strcmp(bt->name, "NetSession"))
      { static char hbuf[128];
        snprintf(hbuf, sizeof hbuf, "mou_asm_cap_net_session_%s", m);
        helper = hbuf;
        helper_args = !strcmp(m, "get") ? 1
                      : !strcmp(m, "request") ? 4
                      : !strcmp(m, "close") ? 0 : 5; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Pager"))
      { static char hbuf[128];
        snprintf(hbuf, sizeof hbuf, "mou_asm_cap_pager_%s", m);
        helper = hbuf;
        helper_args = 0; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Clock") &&
             !strcmp(m, "sleep_ms"))
      { helper = "mou_asm_cap_clock_sleep_ms"; helper_args = 1; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "IoWrite"))
      { static char hbuf[128];
        snprintf(hbuf, sizeof hbuf, "mou_asm_cap_io_%s", m);
        helper = hbuf;
        helper_args = (!strcmp(m, "remove") ||
                       !strcmp(m, "open_writer") ||
                       !strcmp(m, "open_appender") ||
                       !strcmp(m, "open_atomic") ||
                       !strcmp(m, "lock") ||
                       !strcmp(m, "try_lock")) ? 0 : 1; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "IoRead"))
      { helper = !strcmp(m, "open_reader")
                   ? "mou_asm_cap_io_open_reader" : "mou_asm_cap_io_read";
        helper_args = 0; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Reader"))
      { static char hbuf[128];
        snprintf(hbuf, sizeof hbuf, "mou_asm_cap_reader_%s", m);
        helper = hbuf;
        helper_args = (!strcmp(m, "read_chunk") ||
                       !strcmp(m, "next_lines")) ? 1 : 0; }
    else if (bt && bt->kind == TY_NAMED &&
             (!strcmp(bt->name, "Writer") ||
              !strcmp(bt->name, "AtomicWriter")))
      { static char hbuf[128];
        if (!strcmp(m, "write") || !strcmp(m, "write_lines")) {
          snprintf(hbuf, sizeof hbuf, "mou_asm_cap_writer_%s", m);
          helper = hbuf;
        }
        else if (!strcmp(m, "close"))
          helper = "mou_asm_cap_writer_close";
        else {
          snprintf(hbuf, sizeof hbuf, "mou_asm_cap_atomic_%s", m);
          helper = hbuf;
        }
        helper_args = (!strcmp(m, "write") ||
                       !strcmp(m, "write_lines")) ? 1 : 0; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Lock"))
      { helper = "mou_asm_cap_lock_release"; helper_args = 0; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Proc"))
      { helper = !strcmp(m, "run_with") ? "mou_asm_cap_proc_run_with"
                                        : "mou_asm_cap_proc_run";
        helper_args = !strcmp(m, "run_with") ? 4 : 1; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Args"))
      { helper = "mou_asm_cap_args_list"; helper_args = 0; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "IoReadDir"))
      { helper = !strcmp(m, "read") ? "mou_asm_cap_io_read_dir" :
                 !strcmp(m, "realpath") ? "mou_asm_cap_io_read_dir_realpath" :
                 !strcmp(m, "list_dir") ? "mou_asm_cap_io_read_dir_list_dir" :
                 !strcmp(m, "walk") ? "mou_asm_cap_io_read_dir_walk" :
                 !strcmp(m, "open_reader") ? "mou_asm_cap_io_read_dir_open_reader" :
                 !strcmp(m, "stat_size") ? "mou_asm_cap_io_read_dir_stat_size" :
                 !strcmp(m, "stat_mtime") ? "mou_asm_cap_io_read_dir_stat_mtime"
                                        : "mou_asm_cap_io_read_dir_stat";
        helper_args = !strcmp(m, "walk") ? 3 : 1; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "IoWriteDir"))
      { static char hbuf[128];
        if (!strcmp(m, "write")) helper = "mou_asm_cap_io_write_dir";
        else {
          snprintf(hbuf, sizeof hbuf, "mou_asm_cap_io_write_dir_%s", m);
          helper = hbuf;
        }
        helper_args = (!strcmp(m, "mkdir") || !strcmp(m, "remove") ||
                       !strcmp(m, "open_writer") ||
                       !strcmp(m, "open_appender") ||
                       !strcmp(m, "open_atomic") ||
                       !strcmp(m, "lock") ||
                       !strcmp(m, "try_lock")) ? 1 : 2; }
    else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Sys"))
      { helper = !strcmp(m, "exit") ? "mou_asm_cap_sys_exit" :
                 !strcmp(m, "env") ? "mou_asm_cap_sys_env" :
                 !strcmp(m, "cwd") ? "mou_asm_cap_sys_cwd" :
                 !strcmp(m, "prog") ? "mou_asm_cap_sys_prog"
                                   : "mou_asm_cap_sys_exe_dir";
        helper_args = (!strcmp(m, "exit") || !strcmp(m, "env")) ? 1 : 0; }
    else if (bt && bt->kind == TY_MAP)
      { helper = "mou_asm_map_get"; helper_args = 1; }
    if (helper) {
      int t = asm_temp_claim(1 + helper_args);
      asm_gen_expr(base, asm_temp_off(t));
      for (int i = 0; i < helper_args; i++)
        asm_gen_expr(n->kids[1 + i], asm_temp_off(t + 1 + i));
      asm_lea_slot("%rdi", dest);
      asm_lea_slot("%rsi", asm_temp_off(t));
      if (helper_args > 0) asm_lea_slot("%rdx", asm_temp_off(t + 1));
      if (helper_args > 1) asm_lea_slot("%rcx", asm_temp_off(t + 2));
      if (helper_args > 2) asm_lea_slot("%r8", asm_temp_off(t + 3));
      if (helper_args > 3) asm_lea_slot("%r9", asm_temp_off(t + 4));
      if (helper_args > 4) {
        asm_emit("    pushq $0\n");
        asm_lea_slot("%rax", asm_temp_off(t + 5));
        asm_emit("    pushq %rax\n");
      }
      asm_call(helper);
      if (helper_args > 4) asm_emit("    addq $16, %rsp\n");
      asm_temp_release(1 + helper_args);
      return;
    }
    if (bt && bt->kind == TY_LIST) { /* list.get(idx) */
      int t = asm_temp_claim(2);
      asm_gen_expr(base, asm_temp_off(t));
      asm_gen_expr(n->kids[1], asm_temp_off(t + 1));
      asm_lea_slot("%rdi", dest);
      asm_lea_slot("%rsi", asm_temp_off(t));
      asm_emit("    movq %d(%%rbp), %%rdx\n",
               asm_disp(asm_temp_off(t + 1), ASM_F_I));
      asm_call("mou_asm_list_get");
      asm_temp_release(2);
      return;
    }
    if (bt && bt->kind == TY_NAMED &&
        (!strcmp(bt->name, "Clock") || !strcmp(bt->name, "Rand"))) {
      int is_rand = !strcmp(bt->name, "Rand");
      int t = asm_temp_claim(1 + is_rand);
      asm_gen_expr(base, asm_temp_off(t));
      if (is_rand) asm_gen_expr(n->kids[1], asm_temp_off(t + 1));
      asm_emit("    movq %d(%%rbp), %%rdi\n",
               asm_disp(asm_temp_off(t), ASM_F_CAP_KIND));
      asm_emit("    movq %d(%%rbp), %%rsi\n",
               asm_disp(asm_temp_off(t), ASM_F_CAP_SCOPE));
      if (is_rand)
        asm_emit("    movq %d(%%rbp), %%rdx\n",
                 asm_disp(asm_temp_off(t + 1), ASM_F_I));
      asm_call(is_rand ? "mou_cap_rand_int"
               : !strcmp(m, "now_ms") ? "mou_cap_clock_now_ms"
                                      : "mou_cap_clock_now");
      asm_emit("    movq %%rax, %%r10\n");
      asm_store_int(dest, ASM_TAG_INT);
      asm_temp_release(1 + is_rand);
      return;
    }
    /* unknown method on an unknown-typed base (sema let it through):
       evaluate base and arguments, yield unit (mirrors the C backend) */
    int t = asm_temp_claim(1 + nargs);
    asm_gen_expr(base, asm_temp_off(t));
    for (int i = 0; i < nargs; i++)
      asm_gen_expr(n->kids[1 + i], asm_temp_off(t + 1 + i));
    asm_zero_slot(dest);
    asm_temp_release(1 + nargs);
    return;
  }
  if (callee->kind == N_IDENT) {
    const char *name = callee->text;
    const char *helper = NULL;
    if (!strcmp(name, "ok")) helper = "mou_asm_result_ok";
    else if (!strcmp(name, "err")) helper = "mou_asm_result_err";
    else if (!strcmp(name, "some")) helper = "mou_asm_some";
    if (helper) {
      int t = asm_temp_claim(1);
      asm_gen_expr(n->kids[1], asm_temp_off(t));
      asm_lea_slot("%rdi", dest);
      asm_lea_slot("%rsi", asm_temp_off(t));
      asm_call(helper);
      asm_temp_release(1);
      return;
    }
    if (!strcmp(name, "none")) {
      asm_lea_slot("%rdi", dest);
      asm_call("mou_asm_none");
      return;
    }
    FnInfo *f = find_fn(intern(name));
    if (f) {
      int t = asm_temp_claim(nargs);
      for (int i = 0; i < nargs; i++)
        asm_gen_expr(n->kids[1 + i], asm_temp_off(t + i));
      /* stack args: params 5.. (out + params 0..4 travel in registers);
         pad with one dummy push when needed to keep rsp 16-aligned */
      int nstack = nargs > 5 ? nargs - 5 : 0;
      int pad = nstack % 2;
      if (pad) asm_emit("    pushq $0\n");
      for (int i = nargs - 1; i >= 5; i--) {
        asm_lea_slot("%rax", asm_temp_off(t + i));
        asm_emit("    pushq %%rax\n");
      }
      static const char *argregs[] = {"%rsi", "%rdx", "%rcx", "%r8", "%r9"};
      asm_lea_slot("%rdi", dest);
      for (int i = 0; i < nargs && i < 5; i++)
        asm_lea_slot(argregs[i], asm_temp_off(t + i));
      if (!strcmp(name, "main")) asm_call("mou_user_main");
      else asm_emit("    call mou_fn_%s\n", name);
      if (nstack + pad)
        asm_emit("    addq $%d, %%rsp\n", 8 * (nstack + pad));
      asm_temp_release(nargs);
      return;
    }
    int t = asm_temp_claim(nargs); /* unreachable: sema error */
    for (int i = 0; i < nargs; i++)
      asm_gen_expr(n->kids[1 + i], asm_temp_off(t + i));
    asm_zero_slot(dest);
    asm_temp_release(nargs);
    return;
  }
  int t = asm_temp_claim(1 + nargs); /* unreachable: sema error */
  asm_gen_expr(callee, asm_temp_off(t));
  for (int i = 0; i < nargs; i++)
    asm_gen_expr(n->kids[1 + i], asm_temp_off(t + 1 + i));
  asm_zero_slot(dest);
  asm_temp_release(1 + nargs);
}

static void asm_gen_member(Node *n, int dest) {
  Node *base = n->kids[0];
  Type *bt = base->ty;
  int t = asm_temp_claim(1);
  int boff = asm_temp_off(t);
  asm_gen_expr(base, boff);
  if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Caps")) {
    int idx = -1;
    for (int i = 0; i < ncaps; i++)
      if (!strcmp(caps_tab[i].name, n->text)) idx = i;
    asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(boff, ASM_F_PTR));
    asm_emit("    movq %d(%%rax), %%r10\n", idx * 16);
    asm_emit("    movq %d(%%rax), %%r11\n", idx * 16 + 8);
    asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_CAP,
             asm_disp(dest, ASM_F_TAG));
    asm_emit("    movq %%r10, %d(%%rbp)\n", asm_disp(dest, ASM_F_CAP_KIND));
    asm_emit("    movq %%r11, %d(%%rbp)\n", asm_disp(dest, ASM_F_CAP_SCOPE));
  } else if (!strcmp(n->text, "len") && bt &&
             (bt->kind == TY_STR || bt->kind == TY_BYTES)) {
    asm_emit("    movq %d(%%rbp), %%r10\n", asm_disp(boff, ASM_F_S_LEN));
    asm_store_int(dest, ASM_TAG_INT);
  } else if (!strcmp(n->text, "len") && bt &&
             (bt->kind == TY_LIST || bt->kind == TY_MAP)) {
    asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(boff, ASM_F_PTR));
    asm_emit("    movq %d(%%rax), %%r10\n", 8);
    asm_store_int(dest, ASM_TAG_INT);
  } else if (!strcmp(n->text, "str") && bt &&
             (bt->kind == TY_INT || bt->kind == TY_FLOAT ||
              bt->kind == TY_BOOL || bt->kind == TY_STR)) {
    if (bt->kind == TY_STR) {
      asm_emit("    movq %d(%%rbp), %%r10\n", asm_disp(boff, ASM_F_S_DATA));
      asm_emit("    movq %d(%%rbp), %%r11\n", asm_disp(boff, ASM_F_S_LEN));
      asm_store_str(dest);
    } else {
      if (bt->kind == TY_FLOAT) {
        asm_emit("    movsd %d(%%rbp), %%xmm0\n", asm_disp(boff, ASM_F_F));
        asm_call("mou_float_str");
      } else {
        asm_emit("    movq %d(%%rbp), %%rdi\n", asm_disp(boff, ASM_F_I));
        asm_call(bt->kind == TY_BOOL ? "mou_bool_str" : "mou_int_str");
      }
      asm_emit("    movq %%rax, %%r10\n");
      asm_emit("    movq %%rdx, %%r11\n");
      asm_store_str(dest);
    }
  } else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Response")) {
    if (!strcmp(n->text, "status")) {
      asm_emit("    movq %d(%%rbp), %%r10\n",
               asm_disp(boff, ASM_F_RESP_STATUS));
      asm_store_int(dest, ASM_TAG_INT);
    } else if (!strcmp(n->text, "headers")) {
      asm_emit("    movq %d(%%rbp), %%rdi\n",
               asm_disp(boff, ASM_F_RESP_HEADERS));
      asm_call("mou_str_from_cstr");
      asm_emit("    movq %%rax, %%r10\n");
      asm_emit("    movq %%rdx, %%r11\n");
      asm_store_str(dest);
    } else { /* body */
      asm_emit("    movq %d(%%rbp), %%r10\n",
               asm_disp(boff, ASM_F_RESP_BODY_DATA));
      asm_emit("    movq %d(%%rbp), %%r11\n",
               asm_disp(boff, ASM_F_RESP_BODY_LEN));
      asm_store_str(dest);
    }
  } else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "Err")) {
    int foff = !strcmp(n->text, "code") ? ASM_F_ERR_CODE_DATA
                                        : ASM_F_ERR_MSG_DATA;
    asm_emit("    movq %d(%%rbp), %%r10\n", asm_disp(boff, foff));
    asm_emit("    movq %d(%%rbp), %%r11\n", asm_disp(boff, foff + 8));
    asm_store_str(dest);
  } else if (bt && bt->kind == TY_NAMED && !strcmp(bt->name, "ProcResult")) {
    asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(boff, ASM_F_PTR));
    if (!strcmp(n->text, "exit_code")) {
      asm_emit("    movq 0(%%rax), %%r10\n");
      asm_store_int(dest, ASM_TAG_INT);
    } else {
      int foff = !strcmp(n->text, "stdout") ? 8 : 24;
      asm_emit("    movq %d(%%rax), %%r10\n", foff);
      asm_emit("    movq %d(%%rax), %%r11\n", foff + 8);
      asm_store_str(dest);
    }
  } else if (bt && bt->kind == TY_NAMED && find_struct(bt->name)) {
    StructInfo *s = find_struct(bt->name);
    int idx = -1;
    for (int i = 0; i < s->nfields; i++)
      if (!strcmp(s->fnames[i], n->text)) idx = i;
    int fkind = asm_field_kind(s->ftypes[idx]);
    int foff = asm_struct_field_off(s, idx);
    asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(boff, ASM_F_PTR));
    if (fkind == 15) { /* Json field: whole MouVal */
      asm_emit("    leaq %d(%%rax), %%rsi\n", foff);
      asm_lea_slot("%rdi", dest);
      asm_emit("    movl $5, %%ecx\n");
      asm_emit("    rep movsq\n");
    } else {
      asm_emit("    movq $%d, %d(%%rbp)\n", asm_field_tag(fkind),
               asm_disp(dest, ASM_F_TAG));
      for (int q = 0; q * 8 < asm_field_size(fkind); q++) {
        asm_emit("    movq %d(%%rax), %%rcx\n", foff + q * 8);
        asm_emit("    movq %%rcx, %d(%%rbp)\n",
                 asm_disp(dest, 8 + q * 8));
      }
    }
  } else {
    asm_zero_slot(dest); /* unreachable: sema error */
  }
  asm_temp_release(1);
}

static void asm_gen_binary(Node *n, int dest) {
  const char *op = n->text;
  Type *lt = n->kids[0]->ty;
  if (!strcmp(op, "&&") || !strcmp(op, "||")) {
    int is_and = !strcmp(op, "&&");
    int lfalse = asm_new_label(), ldone = asm_new_label();
    int t = asm_temp_claim(1);
    asm_gen_expr(n->kids[0], asm_temp_off(t));
    asm_emit("    cmpq $0, %d(%%rbp)\n",
             asm_disp(asm_temp_off(t), ASM_F_I));
    asm_emit("    %s .L%d\n", is_and ? "je" : "jne", lfalse);
    asm_gen_expr(n->kids[1], asm_temp_off(t));
    asm_emit("    cmpq $0, %d(%%rbp)\n",
             asm_disp(asm_temp_off(t), ASM_F_I));
    asm_emit("    %s .L%d\n", is_and ? "je" : "jne", lfalse);
    asm_emit("    movl $%d, %%r10d\n", is_and ? 1 : 0);
    asm_emit("    jmp .L%d\n", ldone);
    asm_emit(".L%d:\n", lfalse);
    asm_emit("    movl $%d, %%r10d\n", is_and ? 0 : 1);
    asm_emit(".L%d:\n", ldone);
    asm_store_bool_r10(dest);
    asm_temp_release(1);
    return;
  }
  int t = asm_temp_claim(2);
  int loff = asm_temp_off(t), roff = asm_temp_off(t + 1);
  asm_gen_expr(n->kids[0], loff);
  asm_gen_expr(n->kids[1], roff);
  if (!strcmp(op, "==") || !strcmp(op, "!=")) {
    if (lt && (lt->kind == TY_INT || lt->kind == TY_BOOL)) {
      asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(loff, ASM_F_I));
      asm_emit("    cmpq %d(%%rbp), %%rax\n", asm_disp(roff, ASM_F_I));
      asm_emit("    sete %%al\n");
      asm_emit("    movzbl %%al, %%eax\n");
    } else if (lt && lt->kind == TY_FLOAT) {
      int lfalse = asm_new_label(), ldone = asm_new_label();
      asm_emit("    movsd %d(%%rbp), %%xmm0\n", asm_disp(loff, ASM_F_F));
      asm_emit("    movsd %d(%%rbp), %%xmm1\n", asm_disp(roff, ASM_F_F));
      asm_emit("    ucomisd %%xmm1, %%xmm0\n");
      asm_emit("    jp .L%d\n", lfalse);
      asm_emit("    jne .L%d\n", lfalse);
      asm_emit("    movl $1, %%eax\n");
      asm_emit("    jmp .L%d\n", ldone);
      asm_emit(".L%d:\n", lfalse);
      asm_emit("    xorl %%eax, %%eax\n");
      asm_emit(".L%d:\n", ldone);
    } else if (lt && (lt->kind == TY_STR || lt->kind == TY_BYTES)) {
      asm_emit("    movq %d(%%rbp), %%rdi\n", asm_disp(loff, ASM_F_S_DATA));
      asm_emit("    movq %d(%%rbp), %%rsi\n", asm_disp(loff, ASM_F_S_LEN));
      asm_emit("    movq %d(%%rbp), %%rdx\n", asm_disp(roff, ASM_F_S_DATA));
      asm_emit("    movq %d(%%rbp), %%rcx\n", asm_disp(roff, ASM_F_S_LEN));
      asm_call("mou_str_eq");
    } else {
      asm_lea_slot("%rdi", loff);
      asm_lea_slot("%rsi", roff);
      if (lt && lt->kind == TY_NAMED && find_struct(lt->name))
        asm_call("mou_asm_struct_eq");
      else
        asm_call("mou_asm_val_eq_i");
    }
    if (!strcmp(op, "!=")) asm_emit("    xorl $1, %%eax\n");
    asm_emit("    movl %%eax, %%r10d\n");
    asm_store_bool_r10(dest);
  } else if (!strcmp(op, "+") && lt && lt->kind == TY_STR) {
    asm_lea_slot("%rdi", dest);
    asm_lea_slot("%rsi", loff);
    asm_lea_slot("%rdx", roff);
    asm_call("mou_asm_str_concat");
  } else if (lt && lt->kind == TY_STR) { /* Str ordering */
    asm_emit("    movq %d(%%rbp), %%rdi\n", asm_disp(loff, ASM_F_S_DATA));
    asm_emit("    movq %d(%%rbp), %%rsi\n", asm_disp(loff, ASM_F_S_LEN));
    asm_emit("    movq %d(%%rbp), %%rdx\n", asm_disp(roff, ASM_F_S_DATA));
    asm_emit("    movq %d(%%rbp), %%rcx\n", asm_disp(roff, ASM_F_S_LEN));
    asm_call("mou_str_cmp");
    asm_emit("    cmpl $0, %%eax\n");
    const char *cc = !strcmp(op, "<") ? "setl" : !strcmp(op, "<=") ? "setle"
                     : !strcmp(op, ">") ? "setg" : "setge";
    asm_emit("    %s %%al\n", cc);
    asm_emit("    movzbl %%al, %%r10d\n");
    asm_store_bool_r10(dest);
  } else if (lt && lt->kind == TY_FLOAT) {
    asm_emit("    movsd %d(%%rbp), %%xmm0\n", asm_disp(loff, ASM_F_F));
    asm_emit("    movsd %d(%%rbp), %%xmm1\n", asm_disp(roff, ASM_F_F));
    if (!strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, "*") ||
        !strcmp(op, "/")) {
      const char *ins = !strcmp(op, "+") ? "addsd" : !strcmp(op, "-")
                        ? "subsd" : !strcmp(op, "*") ? "mulsd" : "divsd";
      asm_emit("    %s %%xmm1, %%xmm0\n", ins);
      asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_FLOAT,
               asm_disp(dest, ASM_F_TAG));
      asm_emit("    movsd %%xmm0, %d(%%rbp)\n", asm_disp(dest, ASM_F_F));
    } else { /* ordering; NaN makes every comparison false, as in C */
      int lfalse = asm_new_label(), ldone = asm_new_label();
      asm_emit("    ucomisd %%xmm1, %%xmm0\n");
      if (!strcmp(op, "<")) {
        asm_emit("    jp .L%d\n", lfalse);
        asm_emit("    jnc .L%d\n", lfalse);
      } else if (!strcmp(op, "<=")) {
        asm_emit("    jp .L%d\n", lfalse);
        asm_emit("    ja .L%d\n", lfalse);
      } else if (!strcmp(op, ">")) {
        asm_emit("    jbe .L%d\n", lfalse);
      } else { /* >= */
        asm_emit("    jb .L%d\n", lfalse);
      }
      asm_emit("    movl $1, %%r10d\n");
      asm_emit("    jmp .L%d\n", ldone);
      asm_emit(".L%d:\n", lfalse);
      asm_emit("    xorl %%r10d, %%r10d\n");
      asm_emit(".L%d:\n", ldone);
      asm_store_bool_r10(dest);
    }
  } else { /* Int (and unknown-typed fallback, mirroring the C backend) */
    if (!strcmp(op, "/") || !strcmp(op, "%")) {
      asm_diag_site(n);
      int lpanic = asm_new_label(), lneg = asm_new_label(),
          ldone = asm_new_label();
      asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(loff, ASM_F_I));
      asm_emit("    cmpq $0, %d(%%rbp)\n", asm_disp(roff, ASM_F_I));
      asm_emit("    je .L%d\n", lpanic);
      asm_emit("    cmpq $-1, %d(%%rbp)\n", asm_disp(roff, ASM_F_I));
      asm_emit("    je .L%d\n", lneg);
      asm_emit("    cqto\n");
      asm_emit("    idivq %d(%%rbp)\n", asm_disp(roff, ASM_F_I));
      if (!strcmp(op, "%")) asm_emit("    movq %%rdx, %%rax\n");
      asm_emit("    jmp .L%d\n", ldone);
      asm_emit(".L%d:\n", lneg);
      if (!strcmp(op, "/")) asm_emit("    negq %%rax\n");
      else asm_emit("    xorl %%eax, %%eax\n");
      asm_emit("    jmp .L%d\n", ldone);
      asm_emit(".L%d:\n", lpanic);
      asm_emit("    leaq .Lstr%d(%%rip), %%rdi\n",
               asm_intern_cstr("E_ARITH_001"));
      asm_emit("    leaq .Lstr%d(%%rip), %%rsi\n",
               asm_intern_cstr(!strcmp(op, "/")
                                 ? "integer division by zero"
                                 : "integer remainder by zero"));
      asm_call("mou_panic");
      asm_emit(".L%d:\n", ldone);
      asm_emit("    movq %%rax, %%r10\n");
      asm_store_int(dest, ASM_TAG_INT);
    } else if (!strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, "*")) {
      asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(loff, ASM_F_I));
      const char *ins = !strcmp(op, "+") ? "addq" : !strcmp(op, "-")
                        ? "subq" : "imulq";
      asm_emit("    %s %d(%%rbp), %%rax\n", ins, asm_disp(roff, ASM_F_I));
      asm_emit("    movq %%rax, %%r10\n");
      asm_store_int(dest, ASM_TAG_INT);
    } else { /* Int ordering */
      asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(loff, ASM_F_I));
      asm_emit("    cmpq %d(%%rbp), %%rax\n", asm_disp(roff, ASM_F_I));
      const char *cc = !strcmp(op, "<") ? "setl" : !strcmp(op, "<=") ? "setle"
                       : !strcmp(op, ">") ? "setg" : "setge";
      asm_emit("    %s %%al\n", cc);
      asm_emit("    movzbl %%al, %%r10d\n");
      asm_store_bool_r10(dest);
    }
  }
  asm_temp_release(2);
}

static void asm_gen_expr(Node *n, int dest) {
  switch (n->kind) {
    case N_INT: {
      uint64_t v = 0; /* wraps modulo 2^64, like C truncation to int64 */
      for (const char *p = n->text; *p; p++)
        if (*p >= '0' && *p <= '9') v = v * 10 + (uint64_t)(*p - '0');
      asm_emit("    movabsq $0x%llx, %%r10\n", (unsigned long long)v);
      asm_store_int(dest, ASM_TAG_INT);
      return;
    }
    case N_FLOAT: {
      double d = strtod(n->text, NULL);
      uint64_t bits; memcpy(&bits, &d, sizeof bits);
      asm_emit("    movsd .Lf%d(%%rip), %%xmm0\n", asm_intern_float(bits));
      asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_FLOAT,
               asm_disp(dest, ASM_F_TAG));
      asm_emit("    movsd %%xmm0, %d(%%rbp)\n", asm_disp(dest, ASM_F_F));
      return;
    }
    case N_STR: {
      int len = (int)strlen(n->text);
      int id = asm_intern_str(n->text, len);
      asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_STR,
               asm_disp(dest, ASM_F_TAG));
      asm_emit("    leaq .Lstr%d(%%rip), %%rax\n", id);
      asm_emit("    movq %%rax, %d(%%rbp)\n", asm_disp(dest, ASM_F_S_DATA));
      asm_emit("    movq $%d, %d(%%rbp)\n", len, asm_disp(dest, ASM_F_S_LEN));
      return;
    }
    case N_BOOL:
      asm_emit("    movl $%d, %%r10d\n", !strcmp(n->text, "true") ? 1 : 0);
      asm_store_bool_r10(dest);
      return;
    case N_IDENT: {
      if (!strcmp(n->text, "unit")) { asm_zero_slot(dest); return; }
      int kind = asm_slot_kind(n->uid);
      int off = asm_slot_off(n->uid);
      if (kind == 2) {
        asm_emit("    movsd %d(%%rbp), %%xmm0\n", -off);
        asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_FLOAT,
                 asm_disp(dest, ASM_F_TAG));
        asm_emit("    movsd %%xmm0, %d(%%rbp)\n", asm_disp(dest, ASM_F_F));
      } else if (kind != 0) {
        asm_emit("    movq %d(%%rbp), %%r10\n", -off);
        asm_store_int(dest, kind);
      } else {
        asm_copy_slot(dest, off);
      }
      return;
    }
    case N_LIST:
      if (n->nkids == 0) {
        asm_lea_slot("%rdi", dest);
        asm_call("mou_asm_list_new");
        return;
      }
      {
        int t = asm_temp_claim(n->nkids);
        for (int i = 0; i < n->nkids; i++)
          asm_gen_expr(n->kids[i], asm_temp_off(t + i));
        asm_lea_slot("%rdi", dest);
        asm_lea_slot("%rsi", asm_temp_off(t));
        asm_emit("    movq $%d, %%rdx\n", n->nkids);
        asm_call("mou_asm_list_of_slots");
        asm_temp_release(n->nkids);
      }
      return;
    case N_STRUCT_LIT: {
      StructInfo *s = find_struct(intern(n->text));
      int nfields = s ? s->nfields : 0;
      int t = asm_temp_claim(nfields);
      for (int j = 0; j < nfields; j++)
        for (int i = 0; i < n->nkids; i++)
          if (!strcmp(n->kids[i]->text, s->fnames[j]))
            asm_gen_expr(n->kids[i]->kids[0], asm_temp_off(t + j));
      int csize = s ? asm_struct_field_off(s, nfields) : 0;
      asm_emit("    movq $%d, %%rdi\n", 16 + csize);
      asm_call("mou_alloc");
      asm_emit("    movq %%rax, %%r10\n");
      asm_emit("    leaq .Lstructdesc_%s(%%rip), %%rax\n", n->text);
      asm_emit("    movq %%rax, 0(%%r10)\n");
      asm_emit("    leaq 16(%%r10), %%r10\n");
      for (int j = 0; j < nfields; j++) {
        int fkind = asm_field_kind(s->ftypes[j]);
        int foff = asm_struct_field_off(s, j);
        int toff = asm_temp_off(t + j);
        for (int q = 0; q * 8 < asm_field_size(fkind); q++) {
          int srcoff = fkind == 15 ? q * 8 : 8 + q * 8;
          asm_emit("    movq %d(%%rbp), %%rax\n",
                   asm_disp(toff, srcoff));
          asm_emit("    movq %%rax, %d(%%r10)\n", foff + q * 8);
        }
      }
      asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_STRUCT,
               asm_disp(dest, ASM_F_TAG));
      asm_emit("    movq %%r10, %d(%%rbp)\n", asm_disp(dest, ASM_F_PTR));
      asm_emit("    movq $%d, %d(%%rbp)\n", csize,
               asm_disp(dest, ASM_F_SIZE));
      asm_emit("    movabsq $0x8000000000000000, %%rax\n");
      asm_emit("    orq %%rax, %d(%%rbp)\n", asm_disp(dest, ASM_F_SIZE));
      asm_temp_release(nfields);
      return;
    }
    case N_RECORD_UPDATE: {
      StructInfo *s = find_struct(intern(n->ty->name));
      int nover = n->nkids - 1;
      int t = asm_temp_claim(1 + nover);
      asm_gen_expr(n->kids[0], asm_temp_off(t));
      for (int i = 0; i < nover; i++)
        asm_gen_expr(n->kids[1 + i]->kids[0], asm_temp_off(t + 1 + i));
      int csize = s ? asm_struct_field_off(s, s->nfields) : 0;
      asm_emit("    movq $%d, %%rdi\n", 16 + csize);
      asm_call("mou_alloc");
      asm_emit("    movq %%rax, %%r10\n");
      asm_emit("    leaq .Lstructdesc_%s(%%rip), %%rax\n", n->ty->name);
      asm_emit("    movq %%rax, 0(%%r10)\n");
      asm_emit("    leaq 16(%%r10), %%r10\n");
      asm_emit("    movq %d(%%rbp), %%r11\n",
               asm_disp(asm_temp_off(t), ASM_F_PTR));
      for (int q = 0; q * 8 < csize; q++) {
        asm_emit("    movq %d(%%r11), %%rax\n", q * 8);
        asm_emit("    movq %%rax, %d(%%r10)\n", q * 8);
      }
      for (int i = 0; i < nover; i++) {
        int idx = -1;
        for (int j = 0; s && j < s->nfields; j++)
          if (!strcmp(s->fnames[j], n->kids[1 + i]->text)) idx = j;
        int fkind = asm_field_kind(s->ftypes[idx]);
        int foff = asm_struct_field_off(s, idx);
        int toff = asm_temp_off(t + 1 + i);
        for (int q = 0; q * 8 < asm_field_size(fkind); q++) {
          int srcoff = fkind == 15 ? q * 8 : 8 + q * 8;
          asm_emit("    movq %d(%%rbp), %%rax\n",
                   asm_disp(toff, srcoff));
          asm_emit("    movq %%rax, %d(%%r10)\n", foff + q * 8);
        }
      }
      asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_STRUCT,
               asm_disp(dest, ASM_F_TAG));
      asm_emit("    movq %%r10, %d(%%rbp)\n", asm_disp(dest, ASM_F_PTR));
      asm_emit("    movq $%d, %d(%%rbp)\n", csize,
               asm_disp(dest, ASM_F_SIZE));
      asm_emit("    movabsq $0x8000000000000000, %%rax\n");
      asm_emit("    orq %%rax, %d(%%rbp)\n", asm_disp(dest, ASM_F_SIZE));
      asm_temp_release(1 + nover);
      return;
    }
    case N_MEMBER: asm_gen_member(n, dest); return;
    case N_CALL: asm_gen_call(n, dest); return;
    case N_INDEX: {
      Type *bt = n->kids[0]->ty;
      asm_diag_site(n);
      int t = asm_temp_claim(2);
      asm_gen_expr(n->kids[0], asm_temp_off(t));
      asm_gen_expr(n->kids[1], asm_temp_off(t + 1));
      asm_lea_slot("%rdi", dest);
      asm_lea_slot("%rsi", asm_temp_off(t));
      if (bt && bt->kind == TY_MAP) {
        asm_lea_slot("%rdx", asm_temp_off(t + 1));
        asm_call("mou_asm_map_get_val");
      } else {
        asm_emit("    movq %d(%%rbp), %%rdx\n",
                 asm_disp(asm_temp_off(t + 1), ASM_F_I));
        asm_call("mou_asm_list_get_val");
      }
      asm_temp_release(2);
      return;
    }
    case N_TRY: {
      int t = asm_temp_claim(1);
      int toff = asm_temp_off(t);
      asm_gen_expr(n->kids[0], toff);
      int lok = asm_new_label();
      asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(toff, ASM_F_PTR));
      asm_emit("    cmpl $0, 0(%%rax)\n"); /* MouResult.ok */
      asm_emit("    jne .L%d\n", lok);
      asm_copy_slot(asm_result_off, toff);
      asm_emit("    jmp .L%d\n", asm_epilogue_label);
      asm_emit(".L%d:\n", lok);
      asm_emit("    leaq 8(%%rax), %%rsi\n"); /* MouResult.val */
      asm_lea_slot("%rdi", dest);
      asm_emit("    movl $5, %%ecx\n");
      asm_emit("    rep movsq\n");
      asm_temp_release(1);
      return;
    }
    case N_UNARY: {
      int t = asm_temp_claim(1);
      int toff = asm_temp_off(t);
      asm_gen_expr(n->kids[0], toff);
      if (!strcmp(n->text, "!")) {
        asm_emit("    cmpq $0, %d(%%rbp)\n", asm_disp(toff, ASM_F_I));
        asm_emit("    sete %%al\n");
        asm_emit("    movzbl %%al, %%r10d\n");
        asm_store_bool_r10(dest);
      } else if (n->kids[0]->ty && n->kids[0]->ty->kind == TY_FLOAT) {
        asm_emit("    movsd %d(%%rbp), %%xmm0\n", asm_disp(toff, ASM_F_F));
        asm_emit("    xorpd .Lf%d(%%rip), %%xmm0\n",
                 asm_intern_float(0x8000000000000000ULL));
        asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_FLOAT,
                 asm_disp(dest, ASM_F_TAG));
        asm_emit("    movsd %%xmm0, %d(%%rbp)\n", asm_disp(dest, ASM_F_F));
      } else {
        asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(toff, ASM_F_I));
        asm_emit("    negq %%rax\n");
        asm_emit("    movq %%rax, %%r10\n");
        asm_store_int(dest, ASM_TAG_INT);
      }
      asm_temp_release(1);
      return;
    }
    case N_BINARY: asm_gen_binary(n, dest); return;
    default: asm_zero_slot(dest); return;
  }
}

/* immediate require/ensure/requires/ensures check */
static void asm_gen_contract_check(Node *n, const char *kind) {
  int t = asm_temp_claim(1);
  asm_gen_expr(n->kids[0], asm_temp_off(t));
  int lok = asm_new_label();
  asm_emit("    cmpq $0, %d(%%rbp)\n", asm_disp(asm_temp_off(t), ASM_F_I));
  asm_emit("    jne .L%d\n", lok);
  asm_contract_panic_call(kind, n);
  asm_emit(".L%d:\n", lok);
  asm_temp_release(1);
}

static void asm_collect_locals(Node *n) {
  if (n->kind == N_LET) {
    Node *init = n->kids[n->nkids - 1];
    asm_slot_add(n->uid, 0, asm_scalar_kind(init->ty));
  }
  for (int i = 0; i < n->nkids; i++) asm_collect_locals(n->kids[i]);
}
static void asm_collect_ensure_aux(Node *n) {
  if (n->kind == N_ENSURE && n->aux)
    asm_slot_add(n->aux, asm_result_off, 0);
  for (int i = 0; i < n->nkids; i++) asm_collect_ensure_aux(n->kids[i]);
}

static void asm_gen_assign(Node *expr, int uid) {
  int off = asm_slot_off(uid);
  int kind = asm_slot_kind(uid);
  if (kind == 0) { asm_gen_expr(expr, off); return; }
  int t = asm_temp_claim(1);
  int toff = asm_temp_off(t);
  asm_gen_expr(expr, toff);
  if (kind == 2) {
    asm_emit("    movsd %d(%%rbp), %%xmm0\n", asm_disp(toff, 8));
    asm_emit("    movsd %%xmm0, %d(%%rbp)\n", -off);
  } else {
    asm_emit("    movq %d(%%rbp), %%rax\n", asm_disp(toff, 8));
    asm_emit("    movq %%rax, %d(%%rbp)\n", -off);
  }
  asm_temp_release(1);
}
static void asm_gen_stmt(Node *n) {
  switch (n->kind) {
    case N_LET: {
      int idx = 0;
      if (idx < n->nkids && n->kids[idx]->kind == N_IDENT &&
          n->kids[idx]->text && !strcmp(n->kids[idx]->text, "mut")) idx++;
      if (idx < n->nkids && n->kids[idx]->kind == N_TYPE) idx++;
      asm_gen_assign(n->kids[idx], n->uid);
      return;
    }
    case N_RETURN:
      if (n->nkids) asm_gen_expr(n->kids[0], asm_result_off);
      else asm_zero_slot(asm_result_off);
      asm_emit("    jmp .L%d\n", asm_epilogue_label);
      return;
    case N_REQUIRE: case N_ENSURE: {
      DeferredSite *site =
        n->kind == N_ENSURE ? find_deferred_site(n) : NULL;
      if (site) {
        Node *caps[MAX_CAPTURES]; int ncaps = 0;
        collect_captures(n->kids[0], n->aux, caps, &ncaps, MAX_CAPTURES);
        asm_emit("    movq $%d, %%rdi\n",
                 (ncaps ? ncaps : 1) * ASM_VAL_SIZE);
        asm_call("mou_alloc");
        asm_emit("    movq %%rax, %%r10\n");
        for (int j = 0; j < ncaps; j++) {
          int ckind = asm_slot_kind(caps[j]->uid);
          if (ckind != 0) {
            asm_emit("    movq $%d, %d(%%r10)\n", ckind,
                     j * ASM_VAL_SIZE);
            asm_emit("    movq %d(%%rbp), %%rax\n",
                     -asm_slot_off(caps[j]->uid));
            asm_emit("    movq %%rax, %d(%%r10)\n",
                     j * ASM_VAL_SIZE + 8);
          } else {
            asm_lea_slot("%rsi", asm_slot_off(caps[j]->uid));
            asm_emit("    leaq %d(%%r10), %%rdi\n", j * ASM_VAL_SIZE);
            asm_emit("    movl $5, %%ecx\n");
            asm_emit("    rep movsq\n");
          }
        }
        asm_emit("    leaq mou_asm_deferred_%s_%d(%%rip), %%rdi\n",
                 site->fn->name, site->index);
        asm_emit("    movq %%r10, %%rsi\n");
        asm_emit("    leaq .Lstr%d(%%rip), %%rdx\n",
                 asm_intern_cstr(asm_fn->name));
        asm_emit("    leaq .Lstr%d(%%rip), %%rcx\n",
                 asm_intern_cstr("ensure"));
        asm_emit("    movl $%d, %%r8d\n", n->line);
        asm_emit("    movl $%d, %%r9d\n", n->col);
        asm_emit("    pushq $0\n"); /* alignment pad above stack arg */
        asm_emit("    leaq .Lstr%d(%%rip), %%rax\n",
                 asm_intern_cstr(n->file ? n->file : ""));
        asm_emit("    pushq %%rax\n");
        asm_call("mou_deferred_push");
        asm_emit("    addq $16, %%rsp\n");
      } else {
        asm_gen_contract_check(n,
                               n->kind == N_REQUIRE ? "require" : "ensure");
      }
      return;
    }
    case N_IF: {
      int lelse = asm_new_label(), lend = asm_new_label();
      int t = asm_temp_claim(1);
      asm_gen_expr(n->kids[0], asm_temp_off(t));
      asm_emit("    cmpq $0, %d(%%rbp)\n",
               asm_disp(asm_temp_off(t), ASM_F_I));
      asm_temp_release(1);
      asm_emit("    je .L%d\n", lelse);
      for (int i = 0; i < n->kids[1]->nkids; i++)
        asm_gen_stmt(n->kids[1]->kids[i]);
      asm_emit("    jmp .L%d\n", lend);
      asm_emit(".L%d:\n", lelse);
      if (n->nkids > 2)
        for (int i = 0; i < n->kids[2]->nkids; i++)
          asm_gen_stmt(n->kids[2]->kids[i]);
      asm_emit(".L%d:\n", lend);
      return;
    }
    case N_WHILE: {
      int lcond = asm_new_label(), lend = asm_new_label();
      asm_emit(".L%d:\n", lcond);
      int t = asm_temp_claim(1);
      asm_gen_expr(n->kids[0], asm_temp_off(t));
      asm_emit("    cmpq $0, %d(%%rbp)\n",
               asm_disp(asm_temp_off(t), ASM_F_I));
      asm_temp_release(1);
      asm_emit("    je .L%d\n", lend);
      asm_diag_site(n);
      asm_call("mou_budget_checkpoint");
      asm_loop_break[asm_loop_depth] = lend;
      asm_loop_cont[asm_loop_depth] = lcond;
      asm_loop_depth++;
      for (int i = 0; i < n->kids[1]->nkids; i++)
        asm_gen_stmt(n->kids[1]->kids[i]);
      asm_loop_depth--;
      asm_emit("    jmp .L%d\n", lcond);
      asm_emit(".L%d:\n", lend);
      return;
    }
    case N_ASSIGN:
      asm_gen_assign(n->kids[1], n->kids[0]->uid);
      return;
    case N_BREAK:
      asm_emit("    jmp .L%d\n", asm_loop_break[asm_loop_depth - 1]);
      return;
    case N_CONTINUE:
      asm_emit("    jmp .L%d\n", asm_loop_cont[asm_loop_depth - 1]);
      return;
    case N_EXPR_STMT:
      if (n->text && !strcmp(n->text, "block")) {
        for (int i = 0; i < n->nkids; i++) asm_gen_stmt(n->kids[i]);
        return;
      }
      {
        int t = asm_temp_claim(1);
        asm_gen_expr(n->kids[0], asm_temp_off(t));
        asm_temp_release(1);
      }
      return;
    default: return;
  }
}

static int asm_align16(int x) { return (x + 15) & ~15; }

/* generate one user function; body goes to a memory buffer first so the
   frame size (which depends on the maximum temp depth) is known when
   the prologue is emitted */
static void asm_gen_fn(FnInfo *f) {
  asm_fn = f;
  asm_nslots = 0;
  asm_temp_top = asm_temp_max = 0;
  asm_epilogue_label = asm_new_label();
  int cursor = 0;
  cursor += 8; int out_off = cursor;
  int *argptr_off = arena_alloc(sizeof(int) * (f->nparams ? f->nparams : 1));
  for (int j = 0; j < f->nparams; j++) { cursor += 8; argptr_off[j] = cursor; }
  cursor += 8; int mark_off = cursor;
  cursor = asm_align16(cursor);
  cursor += ASM_SLOT_SIZE; asm_result_off = cursor;
  int *param_off = arena_alloc(sizeof(int) * (f->nparams ? f->nparams : 1));
  for (int j = 0; j < f->nparams; j++) {
    int sk = asm_scalar_kind(f->ptypes[j]);
    cursor += sk ? 8 : ASM_SLOT_SIZE; param_off[j] = cursor;
    asm_slot_add(f->puids[j], cursor, sk);
  }
  Node *body = NULL;
  for (int j = 0; j < f->node->nkids; j++)
    if (f->node->kids[j]->kind == N_EXPR_STMT) body = f->node->kids[j];
  int locals_start = asm_nslots;
  if (body) asm_collect_locals(body);
  for (int i = locals_start; i < asm_nslots; i++) {
    cursor += asm_slots[i].kind ? 8 : ASM_SLOT_SIZE;
    asm_slots[i].off = cursor;
  }
  /* signature ensures and body ensures see `result` as the result slot */
  for (int j = 0; j < f->node->nkids; j++) {
    Node *k = f->node->kids[j];
    if (k->kind == N_ENSURE && k->aux)
      asm_slot_add(k->aux, asm_result_off, 0);
  }
  if (body) asm_collect_ensure_aux(body);
  cursor = asm_align16(cursor);
  asm_temp_cursor = cursor;

  char *buf = NULL; size_t buflen = 0;
  FILE *real_out = out;
  out = open_memstream(&buf, &buflen);
  if (!out) exit(2);
  asm_diag_site(f->node);
  asm_emit("    leaq .Lstr%d(%%rip), %%rdi\n", asm_intern_cstr(f->name));
  asm_call("mou_depth_enter");
  int nlimits = 0;
  for (int j = 0; j < f->neffects; j++) {
    if (f->limits[j] < 0) continue;
    nlimits++;
    asm_emit("    leaq .Lstr%d(%%rip), %%rdi\n", asm_intern_cstr(f->name));
    asm_emit("    leaq .Lstr%d(%%rip), %%rsi\n",
             asm_intern_cstr(f->effects[j]));
    asm_emit("    movabsq $%lld, %%rdx\n", f->limits[j]);
    asm_call("mou_limit_push");
  }
  asm_call("mou_deferred_mark");
  asm_emit("    movl %%eax, %d(%%rbp)\n", -mark_off);
  for (int j = 0; j < f->node->nkids; j++) {
    Node *k = f->node->kids[j];
    if (k->kind == N_REQUIRE) asm_gen_contract_check(k, "requires");
  }
  if (body) for (int j = 0; j < body->nkids; j++) asm_gen_stmt(body->kids[j]);
  asm_emit("    jmp .L%d\n", asm_epilogue_label);
  asm_emit(".L%d:\n", asm_epilogue_label);
  asm_emit("    movl %d(%%rbp), %%edi\n", -mark_off);
  asm_lea_slot("%rsi", asm_result_off);
  asm_call("mou_asm_deferred_run");
  for (int j = 0; j < f->node->nkids; j++) {
    Node *k = f->node->kids[j];
    if (k->kind == N_ENSURE) asm_gen_contract_check(k, "ensures");
  }
  if (nlimits) {
    asm_emit("    movl $%d, %%edi\n", nlimits);
    asm_call("mou_limit_pop");
  }
  asm_call("mou_depth_exit");
  asm_lea_slot("%rsi", asm_result_off);
  asm_emit("    movq %d(%%rbp), %%rdi\n", -out_off);
  asm_emit("    movl $5, %%ecx\n");
  asm_emit("    rep movsq\n");
  fclose(out);
  out = real_out;

  int frame = asm_align16(asm_temp_cursor + asm_temp_max * ASM_SLOT_SIZE);
  const char *sym = !strcmp(f->name, "main") ? "mou_user_main" : NULL;
  char symbuf[512];
  if (!sym) {
    snprintf(symbuf, sizeof symbuf, "mou_fn_%s", f->name);
    sym = symbuf;
  }
  asm_emit("    .section .text.%s,\"ax\",@progbits\n", sym);
  asm_emit("    .globl %s\n", sym);
  asm_emit("    .type %s, @function\n", sym);
  asm_emit("%s:\n", sym);
  asm_emit("    pushq %%rbp\n");
  asm_emit("    movq %%rsp, %%rbp\n");
  if (frame) asm_emit("    subq $%d, %%rsp\n", frame);
  asm_emit("    movq %%rdi, %d(%%rbp)\n", -out_off);
  static const char *argregs[] = {"%rsi", "%rdx", "%rcx", "%r8", "%r9"};
  for (int j = 0; j < f->nparams && j < 5; j++)
    asm_emit("    movq %s, %d(%%rbp)\n", argregs[j], -argptr_off[j]);
  for (int j = 5; j < f->nparams; j++) {
    asm_emit("    movq %d(%%rbp), %%rax\n", 16 + (j - 5) * 8);
    asm_emit("    movq %%rax, %d(%%rbp)\n", -argptr_off[j]);
  }
  for (int j = 0; j < f->nparams; j++) {
    if (asm_scalar_kind(f->ptypes[j])) {
      asm_emit("    movq %d(%%rbp), %%rax\n", -argptr_off[j]);
      asm_emit("    movq 8(%%rax), %%rax\n");
      asm_emit("    movq %%rax, %d(%%rbp)\n", -param_off[j]);
    } else {
      asm_emit("    movq %d(%%rbp), %%rsi\n", -argptr_off[j]);
      asm_lea_slot("%rdi", param_off[j]);
      asm_emit("    movl $5, %%ecx\n");
      asm_emit("    rep movsq\n");
    }
  }
  asm_zero_slot(asm_result_off);
  fwrite(buf, 1, buflen, out);
  free(buf);
  asm_emit("    leave\n");
  asm_emit("    ret\n");
  asm_emit("    .size %s, .-%s\n\n", sym, sym);
  asm_fn = NULL;
}

/* deferred body-ensure check: int check(MouVal *caps, MouVal result),
   result arrives by value on the stack at 16(%rbp) */
static void asm_gen_deferred_helper(DeferredSite *site) {
  Node *n = site->node;
  Node *caps[MAX_CAPTURES]; int ncaps = 0;
  collect_captures(n->kids[0], n->aux, caps, &ncaps, MAX_CAPTURES);
  asm_fn = site->fn;
  asm_nslots = 0;
  asm_temp_top = asm_temp_max = 0;
  asm_epilogue_label = -1; /* contracts cannot use ? (E_SEMA_014) */
  int cursor = 8; int caps_off = cursor;
  cursor = asm_align16(cursor);
  cursor += ASM_SLOT_SIZE; asm_result_off = cursor;
  asm_slot_add(n->aux, asm_result_off, 0);
  int *cap_off = arena_alloc(sizeof(int) * (ncaps ? ncaps : 1));
  for (int j = 0; j < ncaps; j++) {
    int sk = asm_scalar_kind(caps[j]->ty);
    cursor += sk ? 8 : ASM_SLOT_SIZE; cap_off[j] = cursor;
    asm_slot_add(caps[j]->uid, cursor, sk);
  }
  cursor = asm_align16(cursor);
  asm_temp_cursor = cursor;

  char *buf = NULL; size_t buflen = 0;
  FILE *real_out = out;
  out = open_memstream(&buf, &buflen);
  if (!out) exit(2);
  int t = asm_temp_claim(1);
  asm_gen_expr(n->kids[0], asm_temp_off(t));
  asm_emit("    movq %d(%%rbp), %%rax\n",
           asm_disp(asm_temp_off(t), ASM_F_I));
  asm_temp_release(1);
  fclose(out);
  out = real_out;

  int frame = asm_align16(asm_temp_cursor + asm_temp_max * ASM_SLOT_SIZE);
  char sym[512];
  snprintf(sym, sizeof sym, "mou_asm_deferred_%s_%d",
           site->fn->name, site->index);
  asm_emit("    .section .text.%s,\"ax\",@progbits\n", sym);
  asm_emit("    .type %s, @function\n", sym);
  asm_emit("%s:\n", sym);
  asm_emit("    pushq %%rbp\n");
  asm_emit("    movq %%rsp, %%rbp\n");
  if (frame) asm_emit("    subq $%d, %%rsp\n", frame);
  asm_emit("    movq %%rdi, %d(%%rbp)\n", -caps_off);
  asm_emit("    leaq 16(%%rbp), %%rsi\n");
  asm_lea_slot("%rdi", asm_result_off);
  asm_emit("    movl $5, %%ecx\n");
  asm_emit("    rep movsq\n");
  for (int j = 0; j < ncaps; j++) {
    asm_emit("    movq %d(%%rbp), %%rax\n", -caps_off);
    if (asm_scalar_kind(caps[j]->ty)) {
      asm_emit("    movq %d(%%rax), %%rax\n", j * ASM_VAL_SIZE + 8);
      asm_emit("    movq %%rax, %d(%%rbp)\n", -cap_off[j]);
    } else {
      asm_emit("    leaq %d(%%rax), %%rsi\n", j * ASM_VAL_SIZE);
      asm_lea_slot("%rdi", cap_off[j]);
      asm_emit("    movl $5, %%ecx\n");
      asm_emit("    rep movsq\n");
    }
  }
  fwrite(buf, 1, buflen, out);
  free(buf);
  asm_emit("    leave\n");
  asm_emit("    ret\n");
  asm_emit("    .size %s, .-%s\n\n", sym, sym);
  asm_fn = NULL;
}

/* compact struct descriptor in rodata (runtime/mou_rt.h) */
static void asm_gen_struct_desc(StructInfo *s) {
  asm_emit("    .align 8\n");
  asm_emit(".Lstructdesc_%s:\n", s->name);
  asm_emit("    .quad %d\n", s->nfields);
  for (int j = 0; j < s->nfields; j++)
    asm_emit("    .quad %d, %d\n", asm_field_kind(s->ftypes[j]),
             asm_struct_field_off(s, j));
}

/* C entry: budget + args + caps from the program block, then user main.
   Frame: result slot -128, caps slot -256, argc -264, argv -272. */
static void asm_gen_entry(FnInfo *main_fn) {
  asm_emit("    .section .text.main,\"ax\",@progbits\n");
  asm_emit("    .globl main\n");
  asm_emit("    .type main, @function\n");
  asm_emit("main:\n");
  asm_emit("    pushq %%rbp\n");
  asm_emit("    movq %%rsp, %%rbp\n");
  asm_emit("    subq $288, %%rsp\n");
  asm_emit("    movl %%edi, -264(%%rbp)\n");
  asm_emit("    movq %%rsi, -272(%%rbp)\n");
  asm_emit("    movabsq $%lld, %%rdi\n",
           budget_cpu_set ? budget_cpu_ms : -1LL);
  asm_emit("    movabsq $%lld, %%rsi\n",
           budget_mem_set ? budget_mem_mb : -1LL);
  asm_emit("    movabsq $%lld, %%rdx\n",
           budget_net_set ? budget_net_bytes : -1LL);
  asm_call("mou_budget_init");
  asm_emit("    movl -264(%%rbp), %%edi\n");
  asm_emit("    movq -272(%%rbp), %%rsi\n");
  asm_call("mou_args_init");
  if (main_fn->nparams == 1) {
    int size = ncaps ? ncaps * 16 : 4;
    asm_emit("    movq $%d, %%rdi\n", size);
    asm_call("mou_alloc");
    asm_emit("    movq %%rax, %%r10\n");
    for (int i = 0; i < ncaps; i++) {
      asm_emit("    leaq .Lstr%d(%%rip), %%rax\n",
               asm_intern_cstr(caps_tab[i].kind ? caps_tab[i].kind : ""));
      asm_emit("    movq %%rax, %d(%%r10)\n", i * 16);
      asm_emit("    leaq .Lstr%d(%%rip), %%rax\n",
               asm_intern_cstr(caps_tab[i].scope ? caps_tab[i].scope : ""));
      asm_emit("    movq %%rax, %d(%%r10)\n", i * 16 + 8);
    }
    asm_zero_slot(256);
    asm_emit("    movq $%d, %d(%%rbp)\n", ASM_TAG_CAPS,
             asm_disp(256, ASM_F_TAG));
    asm_emit("    movq %%r10, %d(%%rbp)\n", asm_disp(256, ASM_F_PTR));
    asm_emit("    movq $%d, %d(%%rbp)\n", size, asm_disp(256, ASM_F_SIZE));
  }
  asm_lea_slot("%rdi", 128);
  if (main_fn->nparams == 1) asm_lea_slot("%rsi", 256);
  asm_call("mou_user_main");
  if (main_fn->ret->kind == TY_RESULT) {
    asm_lea_slot("%rdi", 128);
    asm_call("mou_asm_main_result");
  } else {
    asm_emit("    xorl %%eax, %%eax\n");
  }
  asm_emit("    leave\n");
  asm_emit("    ret\n");
  asm_emit("    .size main, .-main\n\n");
}

static FnInfo *validate_main(const char *srcpath) {
  FnInfo *main_fn = find_fn(intern("main"));
  if (!main_fn)
    diag("E_BUILD_001", 0, 0, "fn main",
         "define fn main(caps: Caps) -> Result<Unit, Err>",
         "no main function in '%s'", srcpath);
  if (main_fn->nparams > 1 ||
      (main_fn->nparams == 1 &&
       !(main_fn->ptypes[0]->kind == TY_NAMED &&
         !strcmp(main_fn->ptypes[0]->name, "Caps"))))
    diag("E_BUILD_001", main_fn->node->line, main_fn->node->col,
         "main() or main(caps: Caps)",
         "main takes no parameter or one Caps parameter",
         "invalid main signature");
  return main_fn;
}

static void codegen_asm(Node *root, const char *srcpath) {
  (void)root;
  FnInfo *main_fn = validate_main(srcpath);
  asm_nstrs = asm_nfloats = asm_label_counter = 0;
  collect_all_deferred();
  asm_emit("# generated by mouc (x86-64 asm backend); do not edit\n");
  asm_emit("    .text\n");
  for (int i = 0; i < nfns; i++) asm_gen_fn(&fns[i]);
  for (int i = 0; i < ndeferred_sites; i++)
    asm_gen_deferred_helper(&deferred_sites[i]);
  asm_gen_entry(main_fn);
  asm_emit("    .section .rodata\n");
  for (int i = 0; i < asm_nstrs; i++) {
    asm_emit(".Lstr%d:\n", i);
    /* bytes plus a NUL terminator (capability scopes and names are
       passed to the runtime as C strings; Str literals use the length) */
    int len = asm_strs[i].len;
    for (int j = 0; j <= len; j += 16) {
      asm_emit("    .byte ");
      for (int k = j; k < j + 16 && k <= len; k++)
        asm_emit("%s%d", k > j ? "," : "",
                 k < len ? (unsigned char)asm_strs[i].data[k] : 0);
      asm_emit("\n");
    }
  }
  for (int i = 0; i < asm_nfloats; i++) {
    /* align 16: xorpd (float negation) faults on unaligned operands;
       align 8 was a latent crash depending on rodata layout parity */
    asm_emit("    .align 16\n");
    asm_emit(".Lf%d:\n", i);
    asm_emit("    .quad 0x%llx\n", (unsigned long long)asm_floats[i]);
  }
  for (int i = 0; i < nstructs; i++) asm_gen_struct_desc(&structs[i]);
  asm_emit("    .section .note.GNU-stack,\"\",@progbits\n");
}

/* ---------- build driver ---------- */
/* Locate the runtime directory: next to the mouc binary, else ./runtime.
   `file` is the marker that must exist there (mou_rt.c or mou_rt.o). */
static int locate_runtime_dir(const char *file, char *dir, size_t cap) {
  char exe[1024];
  ssize_t elen = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (elen > 0) {
    exe[elen] = 0;
    char *slash = strrchr(exe, '/');
    if (slash) {
      *slash = 0;
      char cand[1400];
      snprintf(cand, sizeof cand, "%s/runtime/%s", exe, file);
      if (access(cand, F_OK) == 0) {
        snprintf(dir, cap, "%s/runtime", exe);
        return 1;
      }
    }
  }
  char cand[1400];
  snprintf(cand, sizeof cand, "runtime/%s", file);
  if (access(cand, F_OK) == 0) {
    snprintf(dir, cap, "runtime");
    return 1;
  }
  return 0;
}

/* run a tool, return its exit status or -1 */
static int run_tool(char *const argv[]) {
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    execvp(argv[0], argv);
    _exit(127);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  if (!WIFEXITED(status)) return -1;
  return WEXITSTATUS(status);
}

static void build_program(Node *root, const char *srcpath, const char *outpath,
                          int backend_asm) {
  /* generated code goes to build/<stem>.c (C backend) or .s (asm) */
  const char *base = strrchr(srcpath, '/');
  base = base ? base + 1 : srcpath;
  char stem[256];
  snprintf(stem, sizeof stem, "%s", base);
  char *dot = strrchr(stem, '.');
  if (dot) *dot = 0;
  for (char *p = stem; *p; p++)
    if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') *p = '_';
  mkdir("build", 0777);
  char genpath[512];
  snprintf(genpath, sizeof genpath, "build/%s.%s", stem,
           backend_asm ? "s" : "c");
  validate_main(srcpath); /* fail before writing a partial generated file */
  out = fopen(genpath, "w");
  if (!out)
    diag("E_BUILD_001", 0, 0, "writable build/ directory",
         "run from a writable directory", "cannot write '%s'", genpath);
  if (backend_asm) codegen_asm(root, srcpath);
  else codegen(root, srcpath);
  fclose(out);

  if (!backend_asm) {
    char rt_dir[1200];
    if (!locate_runtime_dir("mou_rt.o", rt_dir, sizeof rt_dir))
      diag("E_BUILD_001", 0, 0, "runtime/mou_rt.o",
           "build the runtime object once with `make runtime` and keep "
           "runtime/ (mou_rt.h + mou_rt.o) next to mouc or run from the "
           "repository root",
           "prebuilt runtime object not found (looked for runtime/mou_rt.o)");
    char rt_o[1400], rt_inc[1400];
    snprintf(rt_o, sizeof rt_o, "%s/mou_rt.o", rt_dir);
    snprintf(rt_inc, sizeof rt_inc, "-I%s", rt_dir);
    const char *cc = getenv("CC");
    if (!cc || !*cc) cc = "cc";
    char *argv[] = {(char *)cc, "-std=gnu11", "-Wall", "-Wextra", "-O2",
                    "-ffunction-sections", "-fdata-sections",
                    rt_inc, genpath, rt_o, "-Wl,--gc-sections", "-s",
                    "-lm",
                    "-o", (char *)outpath, NULL};
    if (run_tool(argv) != 0)
      diag("E_BUILD_002", 0, 0, "cc success",
           "inspect the generated C file named in the message",
           "C compiler failed for '%s' (generated %s)", srcpath, genpath);
    return;
  }

  /* asm backend: assemble + link with as/ld only, never cc. The runtime
     is the prebuilt object (bootstrap archive, `make runtime`); the
     system crt objects, libc and dynamic linker are found by searching
     the standard library directories directly. */
  char rt_dir[1200];
  if (!locate_runtime_dir("mou_rt.o", rt_dir, sizeof rt_dir))
    diag("E_BUILD_001", 0, 0, "runtime/mou_rt.o",
         "build the runtime object once with `make runtime` (cc compiles "
         "the runtime bootstrap archive; mouc build --backend=asm itself "
         "only runs as/ld)",
         "prebuilt runtime object not found (looked for runtime/mou_rt.o)");
  char rt_o[1400];
  snprintf(rt_o, sizeof rt_o, "%s/mou_rt.o", rt_dir);

  static const char *libdirs[] = {
    "/usr/lib/x86_64-linux-gnu", "/lib/x86_64-linux-gnu",
    "/usr/lib64", "/lib64", "/usr/lib", "/lib", NULL
  };
  char crt1[512] = "", crti[512] = "", crtn[512] = "", dynlinker[512] = "";
  struct { const char *name; char *dst; } crts[] = {
    {"crt1.o", crt1}, {"crti.o", crti}, {"crtn.o", crtn}, {NULL, NULL}
  };
  for (int i = 0; crts[i].name; i++)
    for (int j = 0; libdirs[j] && !crts[i].dst[0]; j++) {
      char cand[512];
      snprintf(cand, sizeof cand, "%s/%s", libdirs[j], crts[i].name);
      if (access(cand, F_OK) == 0) snprintf(crts[i].dst, 512, "%s", cand);
    }
  static const char *dynlinkers[] = {
    "/lib64/ld-linux-x86-64.so.2",
    "/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2",
    "/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2",
    "/lib/ld-linux-x86-64.so.2", NULL
  };
  for (int i = 0; dynlinkers[i] && !dynlinker[0]; i++)
    if (access(dynlinkers[i], F_OK) == 0)
      snprintf(dynlinker, sizeof dynlinker, "%s", dynlinkers[i]);
  if (!crt1[0] || !crti[0] || !crtn[0] || !dynlinker[0])
    diag("E_BUILD_001", 0, 0, "system crt objects and dynamic linker",
         "install the glibc development files (crt1.o/crti.o/crtn.o) "
         "for x86-64 Linux",
         "could not locate crt1.o/crti.o/crtn.o/ld-linux-x86-64.so.2");

  const char *as = getenv("AS");
  if (!as || !*as) as = "as";
  const char *ld = getenv("LD");
  if (!ld || !*ld) ld = "ld";
  char objpath[512];
  snprintf(objpath, sizeof objpath, "build/%s.o", stem);
  {
    char *argv[] = {(char *)as, "-o", objpath, genpath, NULL};
    if (run_tool(argv) != 0)
      diag("E_BUILD_003", 0, 0, "as success",
           "inspect the generated assembly file named in the message",
           "assembler failed for '%s' (generated %s)", srcpath, genpath);
  }
  {
    char *argv[] = {(char *)ld, "-no-pie", "--gc-sections", "-s",
                    "-o", (char *)outpath,
                    "--dynamic-linker", dynlinker,
                    crt1, crti, objpath, rt_o, "-lc", "-lm", crtn,
                    NULL};
    if (run_tool(argv) != 0)
      diag("E_BUILD_003", 0, 0, "ld success",
           "inspect the generated assembly file named in the message",
           "linker failed for '%s' (generated %s)", srcpath, genpath);
  }
}

int main(int argc, char **argv) {
  const char *srcpath = NULL, *outpath = NULL;
  int build = 0, backend_asm = 0;
  if (argc >= 2 && !strcmp(argv[1], "build")) {
    build = 1;
    for (int i = 2; i < argc; i++) {
      if (!strcmp(argv[i], "-o") && i + 1 < argc) outpath = argv[++i];
      else if (!strcmp(argv[i], "--asm")) backend_asm = 1;
      else if (!strncmp(argv[i], "--backend=", 10)) {
        const char *b = argv[i] + 10;
        if (!strcmp(b, "asm")) backend_asm = 1;
        else if (!strcmp(b, "c")) backend_asm = 0;
        else {
          fprintf(stderr, "usage: %s build [--backend=c|asm] <file.mou> "
                          "[-o prog]\n", argv[0]);
          return 2;
        }
      }
      else if (!srcpath) srcpath = argv[i];
      else {
        fprintf(stderr, "usage: %s build [--backend=c|asm] <file.mou> "
                        "[-o prog]\n", argv[0]);
        return 2;
      }
    }
    if (!srcpath) {
      fprintf(stderr, "usage: %s build [--backend=c|asm] <file.mou> "
                      "[-o prog]\n", argv[0]);
      return 2;
    }
  } else if (argc == 2) {
    srcpath = argv[1];
  } else {
    fprintf(stderr, "usage: %s <file.mou> | %s build [--backend=c|asm] "
                    "<file.mou> [-o prog]\n", argv[0], argv[0]);
    return 2;
  }
  Node *root = load_program(srcpath);
  srcpath = main_display; /* normalized spelling: deterministic output */
  sema_check(root);
  if (sema_errors > 0) return 1;
  if (!build) { dump(root, 0); return 0; }
  char defout[512];
  if (!outpath) {
    const char *base = strrchr(srcpath, '/');
    base = base ? base + 1 : srcpath;
    char stem[256]; snprintf(stem, sizeof stem, "%s", base);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = 0;
    snprintf(defout, sizeof defout, "build/%s", stem);
    outpath = defout;
  }
  build_program(root, srcpath, outpath, backend_asm);
  return 0;
}
