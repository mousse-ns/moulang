/* Moulang runtime implementation (M2). See mou_rt.h.
   Network goes through the system curl binary (fork/exec, no shell),
   after the capability scope (host allowlist) has been checked. */
#define _POSIX_C_SOURCE 200809L
#include "mou_rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

MouBudget mou_budget;

static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
void mou_budget_init(int64_t cpu_ms, int64_t mem_mb, int64_t net_bytes) {
  mou_budget.cpu_ms_limit = cpu_ms;
  mou_budget.mem_mb_limit = mem_mb;
  mou_budget.net_bytes_limit = net_bytes;
  mou_budget.net_bytes_used = 0;
  mou_budget.mem_bytes_used = 0;
  mou_budget.start_ms = now_ms();
}

static void json_escape_out(const char *s, int64_t len) {
  for (int64_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"') fputs("\\\"", stderr);
    else if (c == '\\') fputs("\\\\", stderr);
    else if (c == '\n') fputs("\\n", stderr);
    else if (c < 0x20) fprintf(stderr, "\\u%04x", c);
    else fputc(c, stderr);
  }
}
_Noreturn void mou_panic(const char *code, const char *message) {
  fputs("{\"code\":\"", stderr); fputs(code, stderr);
  fputs("\",\"level\":\"error\",\"message\":\"", stderr);
  json_escape_out(message, (int64_t)strlen(message));
  fputs("\",\"retry\":false}\n", stderr);
  exit(3);
}

void *mou_alloc(size_t n) {
  void *p = calloc(1, n ? n : 1);
  if (!p) mou_panic("E_BUDGET", "out of memory");
  mou_budget.mem_bytes_used += (int64_t)n;
  return p;
}
void *mou_dup(const void *p, size_t n) {
  void *q = mou_alloc(n);
  memcpy(q, p, n);
  return q;
}

/* ---------- Str ---------- */
MouStr mou_str_lit(const char *data, int64_t len) {
  MouStr s = {data, len};
  return s;
}
MouStr mou_str_concat(MouStr a, MouStr b) {
  char *buf = mou_alloc((size_t)(a.len + b.len) + 1);
  memcpy(buf, a.data, (size_t)a.len);
  memcpy(buf + a.len, b.data, (size_t)b.len);
  MouStr s = {buf, a.len + b.len};
  return s;
}
int mou_str_cmp(MouStr a, MouStr b) {
  int64_t n = a.len < b.len ? a.len : b.len;
  int c = n ? memcmp(a.data, b.data, (size_t)n) : 0;
  if (c) return c;
  if (a.len < b.len) return -1;
  if (a.len > b.len) return 1;
  return 0;
}
int mou_str_eq(MouStr a, MouStr b) { return mou_str_cmp(a, b) == 0; }

static MouStr str_from_buf(const char *buf) {
  int64_t len = (int64_t)strlen(buf);
  char *copy = mou_alloc((size_t)len + 1);
  memcpy(copy, buf, (size_t)len + 1);
  MouStr s = {copy, len};
  return s;
}
MouStr mou_int_str(int64_t v) {
  char buf[32]; snprintf(buf, sizeof buf, "%lld", (long long)v);
  return str_from_buf(buf);
}
MouStr mou_float_str(double v) {
  char buf[64]; snprintf(buf, sizeof buf, "%g", v);
  return str_from_buf(buf);
}
MouStr mou_bool_str(int v) { return mou_str_lit(v ? "true" : "false", v ? 4 : 5); }

/* ---------- boxing ---------- */
static MouVal val_tag(int tag) { MouVal v; memset(&v, 0, sizeof v); v.tag = tag; return v; }
MouVal mou_box_unit(int v) { (void)v; return val_tag(MOU_TAG_UNIT); }
MouVal mou_box_int(int64_t v) { MouVal x = val_tag(MOU_TAG_INT); x.i = v; return x; }
MouVal mou_box_float(double v) { MouVal x = val_tag(MOU_TAG_FLOAT); x.f = v; return x; }
MouVal mou_box_bool(int v) { MouVal x = val_tag(MOU_TAG_BOOL); x.i = !!v; return x; }
MouVal mou_box_str(MouStr v) { MouVal x = val_tag(MOU_TAG_STR); x.s = v; return x; }
MouVal mou_box_err(MouErr v) { MouVal x = val_tag(MOU_TAG_ERR); x.err = v; return x; }
MouVal mou_box_response(MouResponse v) { MouVal x = val_tag(MOU_TAG_RESPONSE); x.resp = v; return x; }
MouVal mou_box_cap(MouCap v) { MouVal x = val_tag(MOU_TAG_CAP); x.cap = v; return x; }
MouVal mou_box_ptr(const void *p, size_t n) {
  MouVal x = val_tag(MOU_TAG_PTR); x.ptr = mou_dup(p, n); x.size = n; return x;
}
int mou_val_eq(MouVal a, MouVal b) {
  if (a.tag != b.tag) return 0;
  switch (a.tag) {
    case MOU_TAG_UNIT: return 1;
    case MOU_TAG_INT: case MOU_TAG_BOOL: return a.i == b.i;
    case MOU_TAG_FLOAT: return a.f == b.f;
    case MOU_TAG_STR: return mou_str_eq(a.s, b.s);
    case MOU_TAG_ERR:
      return mou_str_eq(a.err.code, b.err.code) &&
             mou_str_eq(a.err.message, b.err.message);
    case MOU_TAG_RESPONSE:
      return a.resp.status == b.resp.status && mou_str_eq(a.resp.body, b.resp.body);
    case MOU_TAG_CAP:
      return !strcmp(a.cap.kind, b.cap.kind) && !strcmp(a.cap.scope, b.cap.scope);
    case MOU_TAG_PTR:
      /* struct/list/map/option/result copies: byte compare (generated
         structs are zero-initialized; deep equality is an M3 refinement) */
      return a.size == b.size && !memcmp(a.ptr, b.ptr, a.size);
    default: return 0;
  }
}

/* ---------- containers ---------- */
MouList mou_list_new(void) { MouList xs = {NULL, 0, 0}; return xs; }
MouList mou_list_of(int n, ...) {
  MouList xs = mou_list_new();
  if (n > 0) {
    xs.items = mou_alloc(sizeof(MouVal) * (size_t)n);
    xs.cap = n;
    va_list ap; va_start(ap, n);
    for (int i = 0; i < n; i++) xs.items[xs.len++] = va_arg(ap, MouVal);
    va_end(ap);
  }
  return xs;
}
MouVal mou_list_get_val(MouList xs, int64_t idx) {
  if (idx < 0 || idx >= xs.len) mou_panic("E_INDEX_001", "list index out of bounds");
  return xs.items[idx];
}
MouOption mou_list_get(MouList xs, int64_t idx) {
  if (idx < 0 || idx >= xs.len) return mou_none();
  return mou_some(xs.items[idx]);
}
MouMap mou_map_new(void) { MouMap m = {NULL, NULL, 0, 0}; return m; }
MouOption mou_map_get(MouMap m, MouStr key) {
  for (int64_t i = 0; i < m.len; i++)
    if (mou_str_eq(m.keys[i], key)) return mou_some(m.vals[i]);
  return mou_none();
}
MouVal mou_map_get_val(MouMap m, MouStr key) {
  MouOption o = mou_map_get(m, key);
  if (!o.has) mou_panic("E_INDEX_001", "map key not present");
  return o.val;
}

/* ---------- Option / Result ---------- */
MouOption mou_some(MouVal v) { MouOption o = {1, v}; return o; }
MouOption mou_none(void) { MouOption o; o.has = 0; o.val = mou_box_unit(0); return o; }
MouResult mou_result_ok(MouVal v) {
  MouResult r; r.ok = 1; r.val = v; r.errv = mou_box_unit(0); return r;
}
MouResult mou_result_err(MouVal errv) {
  MouResult r; r.ok = 0; r.val = mou_box_unit(0); r.errv = errv; return r;
}
MouResult mou_err_result(const char *code, const char *message) {
  MouErr e = {str_from_buf(code), str_from_buf(message)};
  return mou_result_err(mou_box_err(e));
}

int64_t mou_idiv(int64_t a, int64_t b) {
  if (b == 0) mou_panic("E_ARITH_001", "integer division by zero");
  return a / b;
}
int64_t mou_imod(int64_t a, int64_t b) {
  if (b == 0) mou_panic("E_ARITH_001", "integer remainder by zero");
  return a % b;
}

/* ---------- capabilities ---------- */
static int cap_kind_ok(MouCap cap, const char *kind) {
  return cap.kind && !strcmp(cap.kind, kind);
}

/* io.write: first write to a path in this process truncates, later writes append */
static const char *written_paths[256];
static int nwritten_paths;
MouResult mou_cap_io_write(MouCap cap, MouStr text) {
  if (!cap_kind_ok(cap, "io.write"))
    return mou_err_result("E_CAP_001", "capability is not io.write");
  int seen = 0;
  for (int i = 0; i < nwritten_paths; i++)
    if (!strcmp(written_paths[i], cap.scope)) seen = 1;
  FILE *f = fopen(cap.scope, seen ? "ab" : "wb");
  if (!f) {
    char msg[512]; snprintf(msg, sizeof msg, "cannot open '%s' for writing", cap.scope);
    return mou_err_result("E_IO_002", msg);
  }
  if (!seen && nwritten_paths < 256) written_paths[nwritten_paths++] = cap.scope;
  if (text.len > 0 && fwrite(text.data, 1, (size_t)text.len, f) != (size_t)text.len) {
    fclose(f);
    return mou_err_result("E_IO_002", "write failed");
  }
  fclose(f);
  return mou_result_ok(mou_box_unit(0));
}
MouResult mou_cap_io_read(MouCap cap) {
  if (!cap_kind_ok(cap, "io.read"))
    return mou_err_result("E_CAP_001", "capability is not io.read");
  FILE *f = fopen(cap.scope, "rb");
  if (!f) {
    char msg[512]; snprintf(msg, sizeof msg, "cannot open '%s' for reading", cap.scope);
    return mou_err_result("E_IO_002", msg);
  }
  size_t capb = 8192, len = 0;
  char *buf = mou_alloc(capb);
  for (;;) {
    if (len + 4096 + 1 > capb) {
      capb *= 2;
      char *nb = mou_alloc(capb);
      memcpy(nb, buf, len);
      buf = nb;
    }
    size_t got = fread(buf + len, 1, 4096, f);
    len += got;
    if (got < 4096) break;
  }
  fclose(f);
  buf[len] = 0;
  MouStr s = {buf, (int64_t)len};
  return mou_result_ok(mou_box_str(s));
}
int64_t mou_cap_clock_now(MouCap cap) {
  if (!cap_kind_ok(cap, "clock")) mou_panic("E_CAP_001", "capability is not clock");
  return (int64_t)time(NULL);
}
int64_t mou_cap_rand_int(MouCap cap, int64_t max) {
  if (!cap_kind_ok(cap, "rand")) mou_panic("E_CAP_001", "capability is not rand");
  if (max <= 0) return 0;
  static int seeded;
  if (!seeded) { srand((unsigned)(now_ms() ^ getpid())); seeded = 1; }
  return rand() % max;
}

/* net.get via system curl; scope is the single allowed host */
static int url_host_allowed(const char *scope, MouStr url) {
  char buf[2048];
  if (url.len >= (int64_t)sizeof buf) return 0;
  memcpy(buf, url.data, (size_t)url.len); buf[url.len] = 0;
  const char *p = strstr(buf, "://");
  if (!p) return 0;
  p += 3;
  const char *end = p;
  while (*end && *end != '/' && *end != ':' && *end != '?' && *end != '#') end++;
  size_t hlen = (size_t)(end - p);
  return strlen(scope) == hlen && !strncmp(scope, p, hlen);
}
MouResult mou_cap_net_get(MouCap cap, MouStr url) {
  if (!cap_kind_ok(cap, "net"))
    return mou_err_result("E_CAP_001", "capability is not net");
  if (!url_host_allowed(cap.scope, url)) {
    char msg[512];
    snprintf(msg, sizeof msg, "host not in capability scope '%s'", cap.scope);
    return mou_err_result("E_CAP_001", msg);
  }
  char urlbuf[2048];
  memcpy(urlbuf, url.data, (size_t)url.len); urlbuf[url.len] = 0;
  int pipefd[2];
  if (pipe(pipefd) != 0) return mou_err_result("E_NET_001", "pipe failed");
  pid_t pid = fork();
  if (pid < 0) return mou_err_result("E_NET_001", "fork failed");
  if (pid == 0) {
    dup2(pipefd[1], STDOUT_FILENO);
    close(pipefd[0]); close(pipefd[1]);
    execlp("curl", "curl", "-sS", "--max-time", "10",
           "-w", "\n%{http_code}", urlbuf, (char *)NULL);
    _exit(127);
  }
  close(pipefd[1]);
  size_t capb = 16384, len = 0;
  char *buf = mou_alloc(capb);
  for (;;) {
    if (len + 4096 + 1 > capb) {
      capb *= 2;
      char *nb = mou_alloc(capb);
      memcpy(nb, buf, len);
      buf = nb;
    }
    ssize_t got = read(pipefd[0], buf + len, 4096);
    if (got <= 0) break;
    len += (size_t)got;
  }
  close(pipefd[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  buf[len] = 0;
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    char msg[256];
    snprintf(msg, sizeof msg, "curl failed (exit %d); is curl installed?",
             WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return mou_err_result("E_NET_001", msg);
  }
  /* last line is the http status code appended by -w */
  int64_t http_status = 0;
  size_t body_len = len;
  if (len > 0) {
    size_t i = len;
    while (i > 0 && buf[i - 1] != '\n') i--;
    if (i > 0) {
      http_status = strtoll(buf + i, NULL, 10);
      body_len = i - 1;
    }
  }
  mou_budget.net_bytes_used += (int64_t)body_len;
  MouResponse resp;
  resp.body.data = buf;
  resp.body.len = (int64_t)body_len;
  resp.status = http_status;
  return mou_result_ok(mou_box_response(resp));
}

/* ---------- json (minimal key lookup) ---------- */
/* find `"key" :` and return pointer to value start, or NULL */
static const char *json_find(MouStr body, MouStr key) {
  for (int64_t i = 0; i + key.len + 2 <= body.len; i++) {
    if (body.data[i] != '"') continue;
    if (memcmp(body.data + i + 1, key.data, (size_t)key.len) != 0) continue;
    if (body.data[i + 1 + key.len] != '"') continue;
    int64_t j = i + 2 + key.len;
    while (j < body.len && isspace((unsigned char)body.data[j])) j++;
    if (j >= body.len || body.data[j] != ':') continue;
    j++;
    while (j < body.len && isspace((unsigned char)body.data[j])) j++;
    if (j < body.len) return body.data + j;
  }
  return NULL;
}
static MouResult json_missing(MouStr key) {
  char msg[256];
  snprintf(msg, sizeof msg, "key '%.*s' not found in JSON body",
           (int)(key.len < 100 ? key.len : 100), key.data);
  return mou_err_result("E_JSON_001", msg);
}
static MouResult json_type_err(MouStr key, const char *want) {
  char msg[256];
  snprintf(msg, sizeof msg, "key '%.*s' is not a JSON %s",
           (int)(key.len < 100 ? key.len : 100), key.data, want);
  return mou_err_result("E_JSON_002", msg);
}
MouResult mou_json_int(MouStr body, MouStr key) {
  const char *v = json_find(body, key);
  if (!v) return json_missing(key);
  char *end = NULL;
  long long x = strtoll(v, &end, 10);
  if (end == v) return json_type_err(key, "integer");
  return mou_result_ok(mou_box_int((int64_t)x));
}
MouResult mou_json_float(MouStr body, MouStr key) {
  const char *v = json_find(body, key);
  if (!v) return json_missing(key);
  char *end = NULL;
  double x = strtod(v, &end);
  if (end == v) return json_type_err(key, "number");
  return mou_result_ok(mou_box_float(x));
}
MouResult mou_json_bool(MouStr body, MouStr key) {
  const char *v = json_find(body, key);
  if (!v) return json_missing(key);
  if (!strncmp(v, "true", 4)) return mou_result_ok(mou_box_bool(1));
  if (!strncmp(v, "false", 5)) return mou_result_ok(mou_box_bool(0));
  return json_type_err(key, "bool");
}
MouResult mou_json_str(MouStr body, MouStr key) {
  const char *v = json_find(body, key);
  if (!v) return json_missing(key);
  if (*v != '"') return json_type_err(key, "string");
  v++;
  size_t capb = 256, len = 0;
  char *buf = mou_alloc(capb);
  while (*v && *v != '"') {
    char c = *v++;
    if (c == '\\' && *v) {
      char e = *v++;
      switch (e) {
        case 'n': c = '\n'; break;
        case 't': c = '\t'; break;
        case 'r': c = '\r'; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case '/': c = '/'; break;
        case '\\': c = '\\'; break;
        case '"': c = '"'; break;
        case 'u': {
          unsigned cp = 0;
          for (int i = 0; i < 4 && isxdigit((unsigned char)*v); i++, v++) {
            cp *= 16;
            cp += isdigit((unsigned char)*v) ? (unsigned)(*v - '0')
                  : (unsigned)(tolower((unsigned char)*v) - 'a' + 10);
          }
          char tmp[4]; int tn = 0;
          if (cp < 0x80) tmp[tn++] = (char)cp;
          else if (cp < 0x800) {
            tmp[tn++] = (char)(0xC0 | (cp >> 6));
            tmp[tn++] = (char)(0x80 | (cp & 0x3F));
          } else {
            tmp[tn++] = (char)(0xE0 | (cp >> 12));
            tmp[tn++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[tn++] = (char)(0x80 | (cp & 0x3F));
          }
          for (int i = 0; i < tn; i++) {
            if (len + 2 > capb) { capb *= 2; char *nb = mou_alloc(capb); memcpy(nb, buf, len); buf = nb; }
            buf[len++] = tmp[i];
          }
          continue;
        }
        default: c = e; break;
      }
    }
    if (len + 2 > capb) { capb *= 2; char *nb = mou_alloc(capb); memcpy(nb, buf, len); buf = nb; }
    buf[len++] = c;
  }
  if (*v != '"') return json_type_err(key, "string (unterminated)");
  buf[len] = 0;
  MouStr s = {buf, (int64_t)len};
  return mou_result_ok(mou_box_str(s));
}

/* ---------- entry ---------- */
int mou_main_result(MouResult r) {
  if (r.ok) return 0;
  if (r.errv.tag == MOU_TAG_ERR) {
    fputs("{\"code\":\"", stderr);
    json_escape_out(r.errv.err.code.data, r.errv.err.code.len);
    fputs("\",\"level\":\"error\",\"message\":\"", stderr);
    json_escape_out(r.errv.err.message.data, r.errv.err.message.len);
    fputs("\",\"retry\":false}\n", stderr);
  } else {
    fputs("{\"code\":\"E_MAIN_001\",\"level\":\"error\","
          "\"message\":\"main returned Err\",\"retry\":false}\n", stderr);
  }
  return 1;
}
