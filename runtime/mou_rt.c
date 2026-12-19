/* Moulang runtime implementation (M6). See mou_rt.h.
   Network goes through the system curl binary (fork/exec, no shell),
   after the capability scope (host allowlist) has been checked.
   proc.run fork/execvp's the single command named by its capability. */
#define _GNU_SOURCE /* pipe2(O_CLOEXEC) */
#include "mou_rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <limits.h>

MouBudget mou_budget;
static int mou_argc;
static char **mou_argv;

static int64_t now_ms(void) { /* wall clock, for timeouts */
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int64_t cpu_now_ms(void) { /* this process's CPU time */
  struct timespec ts;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
void mou_budget_init(int64_t cpu_ms, int64_t mem_mb, int64_t net_bytes) {
  mou_budget.cpu_ms_limit = cpu_ms;
  mou_budget.mem_mb_limit = mem_mb;
  mou_budget.net_bytes_limit = net_bytes;
  mou_budget.net_bytes_used = 0;
  mou_budget.mem_bytes_used = 0;
  mou_budget.start_cpu_ms = cpu_now_ms();
}
void mou_budget_checkpoint(void) {
  if (mou_budget.cpu_ms_limit < 0) return;
  int64_t used = cpu_now_ms() - mou_budget.start_cpu_ms;
  if (used > mou_budget.cpu_ms_limit) {
    char msg[256];
    snprintf(msg, sizeof msg,
             "cpu budget exceeded: cpu_ms limit %lld, used %lld",
             (long long)mou_budget.cpu_ms_limit, (long long)used);
    mou_panic("E_BUDGET", msg);
  }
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
/* runtime diagnostics share the compiler's JSON field shape */
_Noreturn void mou_panic(const char *code, const char *message) {
  fputs("{\"code\":\"", stderr); fputs(code, stderr);
  fputs("\",\"level\":\"error\",\"file\":\"\",\"line\":0,\"col\":0,"
        "\"message\":\"", stderr);
  json_escape_out(message, (int64_t)strlen(message));
  fputs("\",\"expected\":\"\",\"fix_hint\":\"\",\"candidates\":[],"
        "\"retry\":false}\n", stderr);
  exit(3);
}
_Noreturn void mou_contract_panic(const char *fn, const char *contract,
                                  int line, int col, const char *file) {
  fputs("{\"code\":\"E_CONTRACT_001\",\"level\":\"error\",\"file\":\"",
        stderr);
  json_escape_out(file ? file : "", (int64_t)strlen(file ? file : ""));
  fprintf(stderr,
          "\",\"line\":%d,\"col\":%d,\"message\":\"contract violated: %s in fn ",
          line, col, contract);
  json_escape_out(fn, (int64_t)strlen(fn));
  fputs("\",\"expected\":\"", stderr); fputs(contract, stderr);
  fputs(" holds\",\"fix_hint\":\"fix the caller (requires/require) or the "
        "function body (ensures/ensure)\",\"candidates\":[],\"function\":\"",
        stderr);
  json_escape_out(fn, (int64_t)strlen(fn));
  fputs("\",\"contract\":\"", stderr); fputs(contract, stderr);
  fputs("\",\"retry\":false}\n", stderr);
  exit(3);
}

/* ---------- recursion depth + @limit frames ---------- */
static int mou_depth;
void mou_depth_enter(const char *fn) {
  mou_budget_checkpoint();
  if (++mou_depth > MOU_MAX_DEPTH) {
    char msg[256];
    snprintf(msg, sizeof msg,
             "recursion depth limit %d exceeded entering fn %s",
             MOU_MAX_DEPTH, fn);
    mou_panic("E_STACK_001", msg);
  }
}
void mou_depth_exit(void) { mou_depth--; }

typedef struct {
  const char *fn, *effect;
  int64_t limit, used;
} LimitFrame;
static LimitFrame *limit_frames;
static int nlimit_frames, caplimit_frames;
void mou_limit_push(const char *fn, const char *effect, int64_t limit) {
  if (nlimit_frames == caplimit_frames) {
    caplimit_frames = caplimit_frames ? caplimit_frames * 2 : 32;
    limit_frames = realloc(limit_frames,
                           (size_t)caplimit_frames * sizeof(LimitFrame));
    if (!limit_frames) mou_panic("E_BUDGET", "out of memory");
  }
  limit_frames[nlimit_frames++] = (LimitFrame){fn, effect, limit, 0};
}
void mou_limit_pop(int count) { nlimit_frames -= count; }
/* Charge one primitive effect operation against every active frame for
   that effect. Returns NULL if within all limits, else a message naming
   the exceeded frame; the operation must not be performed. Attempted
   operations count even if they later fail for another reason. */
static char limit_msg[256];
static const char *effect_charge(const char *effect) {
  for (int i = 0; i < nlimit_frames; i++) {
    LimitFrame *fr = &limit_frames[i];
    if (strcmp(fr->effect, effect)) continue;
    if (fr->used >= fr->limit) {
      snprintf(limit_msg, sizeof limit_msg,
               "effect limit exceeded: %s @limit=%lld in fn %s",
               effect, (long long)fr->limit, fr->fn);
      return limit_msg;
    }
  }
  for (int i = 0; i < nlimit_frames; i++)
    if (!strcmp(limit_frames[i].effect, effect)) limit_frames[i].used++;
  return NULL;
}
static void effect_charge_or_panic(const char *effect) {
  const char *msg = effect_charge(effect);
  if (msg) mou_panic("E_BUDGET", msg);
}

/* ---------- deferred body-ensure checks ---------- */
typedef struct {
  MouDeferredCheck check;
  MouVal *caps;
  const char *fn, *contract, *file;
  int line, col;
} Deferred;
static Deferred *deferred;
static int ndeferred, capdeferred;
void mou_deferred_push(MouDeferredCheck check, MouVal *caps,
                       const char *fn, const char *contract,
                       int line, int col, const char *file) {
  if (ndeferred == capdeferred) {
    capdeferred = capdeferred ? capdeferred * 2 : 32;
    deferred = realloc(deferred, (size_t)capdeferred * sizeof(Deferred));
    if (!deferred) mou_panic("E_BUDGET", "out of memory");
  }
  deferred[ndeferred++] = (Deferred){check, caps, fn, contract, file, line, col};
}
int mou_deferred_mark(void) { return ndeferred; }
void mou_deferred_run(int mark, MouVal result) {
  int count = ndeferred - mark;
  if (count <= 0) return;
  /* take the entries off the stack first: a check may call pure
     functions, which push and run their own deferred checks */
  Deferred *entries = malloc((size_t)count * sizeof(Deferred));
  if (!entries) mou_panic("E_BUDGET", "out of memory");
  memcpy(entries, deferred + mark, (size_t)count * sizeof(Deferred));
  ndeferred = mark;
  for (int i = 0; i < count; i++)
    if (!entries[i].check(entries[i].caps, result))
      mou_contract_panic(entries[i].fn, entries[i].contract,
                         entries[i].line, entries[i].col, entries[i].file);
  free(entries);
}

void *mou_alloc(size_t n) {
  if (mou_budget.mem_mb_limit >= 0) {
    int64_t limit_bytes = mou_budget.mem_mb_limit > INT64_MAX / 1048576
      ? INT64_MAX : mou_budget.mem_mb_limit * 1048576;
    if (n > (size_t)(limit_bytes - mou_budget.mem_bytes_used)) {
      char msg[256];
      snprintf(msg, sizeof msg,
               "mem budget exceeded: mem_mb limit %lld, used %lld bytes, "
               "requested %zu bytes",
               (long long)mou_budget.mem_mb_limit,
               (long long)mou_budget.mem_bytes_used, n);
      mou_panic("E_BUDGET", msg);
    }
  }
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

/* M5 string stdlib. Indices are byte offsets (Str is UTF-8 bytes);
   slice clamps both ends into [0, len] and yields "" when start > end,
   so it is total: lexer/parser code never panics on a slice. */
MouStr mou_str_slice(MouStr s, int64_t start, int64_t end) {
  if (start < 0) start = 0;
  if (end > s.len) end = s.len;
  if (start > s.len) start = s.len;
  if (end < start) end = start;
  int64_t n = end - start;
  char *buf = mou_alloc((size_t)n + 1);
  memcpy(buf, s.data + start, (size_t)n);
  MouStr r = {buf, n};
  return r;
}
/* first index >= start where needle occurs, else -1; empty needle
   matches at clamp(start). The start parameter is what makes repeated
   scanning (HTML tables, lexer) one entry instead of slice-and-search. */
int64_t mou_str_find(MouStr hay, MouStr needle, int64_t start) {
  if (start < 0) start = 0;
  if (needle.len == 0) return start <= hay.len ? start : -1;
  for (int64_t i = start; i + needle.len <= hay.len; i++) {
    mou_budget_checkpoint();
    if (!memcmp(hay.data + i, needle.data, (size_t)needle.len)) return i;
  }
  return -1;
}
int64_t mou_str_byte_at(MouStr s, int64_t idx) {
  if (idx < 0 || idx >= s.len) return -1;
  return (unsigned char)s.data[idx];
}
/* interned strings: equal contents share one canonical copy, so a
   symbol table can store/compare Str values without duplicating bytes.
   Value semantics are unchanged (== was already by content). */
typedef struct Interned { MouStr s; struct Interned *next; } Interned;
static Interned *interned_tab[1024];
MouStr mou_str_intern(MouStr s) {
  unsigned h = 5381;
  for (int64_t i = 0; i < s.len; i++)
    h = h * 33 + (unsigned char)s.data[i];
  for (Interned *e = interned_tab[h % 1024]; e; e = e->next)
    if (mou_str_eq(e->s, s)) return e->s;
  char *copy = mou_alloc((size_t)s.len + 1);
  memcpy(copy, s.data, (size_t)s.len);
  Interned *e = mou_alloc(sizeof(Interned));
  e->s = (MouStr){copy, s.len};
  e->next = interned_tab[h % 1024];
  interned_tab[h % 1024] = e;
  return e->s;
}
/* strict integer parse: optional '-', digits only, whole string,
   no whitespace/plus/underscores; overflow is Err, never wraparound */
MouResult mou_str_to_int(MouStr s); /* fwd: mou_err_result defined below */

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
static MouVal box_tagged(int tag, const void *p, size_t n) {
  MouVal x = val_tag(tag); x.ptr = mou_dup(p, n); x.size = n; return x;
}
MouVal mou_box_list(MouList v) { return box_tagged(MOU_TAG_LIST, &v, sizeof v); }
MouVal mou_box_map(MouMap v) { return box_tagged(MOU_TAG_MAP, &v, sizeof v); }
MouVal mou_box_option(MouOption v) { return box_tagged(MOU_TAG_OPTION, &v, sizeof v); }
MouVal mou_box_result(MouResult v) { return box_tagged(MOU_TAG_RESULT, &v, sizeof v); }
MouVal mou_box_struct(const void *p, size_t n) { return box_tagged(MOU_TAG_STRUCT, p, n); }
MouVal mou_box_caps(const void *p, size_t n) { return box_tagged(MOU_TAG_CAPS, p, n); }
MouVal mou_box_procresult(MouProcResult v) {
  return box_tagged(MOU_TAG_PROCRESULT, &v, sizeof v);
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
    case MOU_TAG_LIST: {
      MouList x = *(MouList *)a.ptr, y = *(MouList *)b.ptr;
      if (x.len != y.len) return 0;
      for (int64_t i = 0; i < x.len; i++)
        if (!mou_val_eq(x.items[i], y.items[i])) return 0;
      return 1;
    }
    case MOU_TAG_MAP: {
      /* order-insensitive: insertion order is not part of the value */
      MouMap x = *(MouMap *)a.ptr, y = *(MouMap *)b.ptr;
      if (x.len != y.len) return 0;
      for (int64_t i = 0; i < x.len; i++) {
        int found = 0;
        for (int64_t j = 0; j < y.len; j++)
          if (mou_str_eq(x.keys[i], y.keys[j])) {
            if (!mou_val_eq(x.vals[i], y.vals[j])) return 0;
            found = 1;
            break;
          }
        if (!found) return 0;
      }
      return 1;
    }
    case MOU_TAG_OPTION: {
      MouOption x = *(MouOption *)a.ptr, y = *(MouOption *)b.ptr;
      if (!x.has || !y.has) return x.has == y.has;
      return mou_val_eq(x.val, y.val);
    }
    case MOU_TAG_RESULT: {
      MouResult x = *(MouResult *)a.ptr, y = *(MouResult *)b.ptr;
      if (x.ok != y.ok) return 0;
      return mou_val_eq(x.ok ? x.val : x.errv, y.ok ? y.val : y.errv);
    }
    case MOU_TAG_STRUCT: {
      /* field slots are consecutive MouVals (asm representation); the
         C backend boxes a native struct instead, whose layout is not
         MouVal slots, so C-backend struct equality never routes here
         (it uses generated mou_eq_<S>); boxed struct values reaching
         this path are asm-shaped. Sizes must match either way. */
      if (a.size != b.size) return 0;
      if (a.size % sizeof(MouVal) != 0)
        return !memcmp(a.ptr, b.ptr, a.size);
      MouVal *x = a.ptr, *y = b.ptr;
      for (size_t i = 0; i < a.size / sizeof(MouVal); i++)
        if (!mou_val_eq(x[i], y[i])) return 0;
      return 1;
    }
    case MOU_TAG_CAPS: {
      if (a.size != b.size) return 0;
      MouCap *x = a.ptr, *y = b.ptr;
      for (size_t i = 0; i < a.size / sizeof(MouCap); i++)
        if (strcmp(x[i].kind, y[i].kind) || strcmp(x[i].scope, y[i].scope))
          return 0;
      return 1;
    }
    case MOU_TAG_PROCRESULT: {
      MouProcResult x = *(MouProcResult *)a.ptr, y = *(MouProcResult *)b.ptr;
      return x.exit_code == y.exit_code &&
             mou_str_eq(x.stdout, y.stdout) &&
             mou_str_eq(x.stderr, y.stderr);
    }
    case MOU_TAG_PTR:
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
/* M5: list.push / map.put return the updated header; thread it back
   with assignment (xs = list.push(xs, v)). Append/insert may reuse the
   backing array when capacity allows (amortized O(1) building, which
   a compiler's token/AST lists need); an older header keeps its own
   len, so it never observes appended elements. map.put on an existing
   key copies the arrays first, so older headers never observe the
   update either. Values stay observationally immutable. */
MouList mou_list_push(MouList xs, MouVal v) {
  if (xs.len == xs.cap) {
    int64_t ncap = xs.cap ? xs.cap * 2 : 8;
    MouVal *items = mou_alloc(sizeof(MouVal) * (size_t)ncap);
    if (xs.len) memcpy(items, xs.items, sizeof(MouVal) * (size_t)xs.len);
    xs.items = items;
    xs.cap = ncap;
  }
  xs.items[xs.len++] = v;
  return xs;
}
static int val_cmp(MouVal a, MouVal b) {
  if (a.tag == MOU_TAG_STR && b.tag == MOU_TAG_STR)
    return mou_str_cmp(a.s, b.s);
  if (a.i < b.i) return -1;
  if (a.i > b.i) return 1;
  return 0;
}
/* stable merge sort of a copy; element type is Int or Str (sema) */
static void sort_rec(MouVal *a, MouVal *tmp, int64_t lo, int64_t hi) {
  if (hi - lo < 2) return;
  int64_t mid = lo + (hi - lo) / 2;
  sort_rec(a, tmp, lo, mid);
  sort_rec(a, tmp, mid, hi);
  int64_t i = lo, j = mid, k = lo;
  while (i < mid && j < hi)
    tmp[k++] = val_cmp(a[i], a[j]) <= 0 ? a[i++] : a[j++];
  while (i < mid) tmp[k++] = a[i++];
  while (j < hi) tmp[k++] = a[j++];
  for (i = lo; i < hi; i++) a[i] = tmp[i];
  mou_budget_checkpoint();
}
MouList mou_list_sort(MouList xs) {
  MouList r = mou_list_new();
  if (xs.len == 0) return r;
  r.items = mou_alloc(sizeof(MouVal) * (size_t)xs.len);
  memcpy(r.items, xs.items, sizeof(MouVal) * (size_t)xs.len);
  r.len = r.cap = xs.len;
  MouVal *tmp = mou_alloc(sizeof(MouVal) * (size_t)xs.len);
  sort_rec(r.items, tmp, 0, r.len);
  return r;
}
MouMap mou_map_put(MouMap m, MouStr key, MouVal v) {
  for (int64_t i = 0; i < m.len; i++) {
    if (!mou_str_eq(m.keys[i], key)) continue;
    MouMap r = m;
    r.keys = mou_alloc(sizeof(MouStr) * (size_t)(m.cap ? m.cap : 1));
    r.vals = mou_alloc(sizeof(MouVal) * (size_t)(m.cap ? m.cap : 1));
    memcpy(r.keys, m.keys, sizeof(MouStr) * (size_t)m.len);
    memcpy(r.vals, m.vals, sizeof(MouVal) * (size_t)m.len);
    r.vals[i] = v;
    return r;
  }
  if (m.len == m.cap) {
    int64_t ncap = m.cap ? m.cap * 2 : 8;
    MouStr *keys = mou_alloc(sizeof(MouStr) * (size_t)ncap);
    MouVal *vals = mou_alloc(sizeof(MouVal) * (size_t)ncap);
    if (m.len) {
      memcpy(keys, m.keys, sizeof(MouStr) * (size_t)m.len);
      memcpy(vals, m.vals, sizeof(MouVal) * (size_t)m.len);
    }
    m.keys = keys;
    m.vals = vals;
    m.cap = ncap;
  }
  m.keys[m.len] = key;
  m.vals[m.len] = v;
  m.len++;
  return m;
}
/* keys in ascending order: the one deterministic iteration order */
MouList mou_map_keys(MouMap m) {
  MouList r = mou_list_new();
  if (m.len == 0) return r;
  r.items = mou_alloc(sizeof(MouVal) * (size_t)m.len);
  for (int64_t i = 0; i < m.len; i++) r.items[i] = mou_box_str(m.keys[i]);
  r.len = r.cap = m.len;
  return mou_list_sort(r);
}
MouErr mou_err_make(MouStr code, MouStr message) {
  MouErr e = {code, message};
  return e;
}
MouVal mou_option_or(MouOption o, MouVal fallback) {
  return o.has ? o.val : fallback;
}
/* M6: branch on a Result without propagating it (the compiler must
   map io/proc failures to its own diagnostics). Symmetric to
   option.or; the value itself is still taken with ? after the test. */
int mou_result_is_ok(MouResult r) { return r.ok; }

/* ---------- Option / Result ---------- */
/* memset first: padding bytes are part of the boxed copy and take part
   in byte-compare equality, so they must be deterministic zero */
MouOption mou_some(MouVal v) {
  MouOption o; memset(&o, 0, sizeof o); o.has = 1; o.val = v; return o;
}
MouOption mou_none(void) {
  MouOption o; memset(&o, 0, sizeof o); o.has = 0; o.val = mou_box_unit(0);
  return o;
}
MouResult mou_result_ok(MouVal v) {
  MouResult r; memset(&r, 0, sizeof r);
  r.ok = 1; r.val = v; r.errv = mou_box_unit(0); return r;
}
MouResult mou_result_err(MouVal errv) {
  MouResult r; memset(&r, 0, sizeof r);
  r.ok = 0; r.val = mou_box_unit(0); r.errv = errv; return r;
}
MouResult mou_err_result(const char *code, const char *message) {
  MouErr e = {str_from_buf(code), str_from_buf(message)};
  return mou_result_err(mou_box_err(e));
}
MouResult mou_str_to_int(MouStr s) {
  int64_t i = 0;
  int neg = 0;
  if (i < s.len && s.data[i] == '-') { neg = 1; i++; }
  if (i >= s.len)
    return mou_err_result("E_STR_001", "str.to_int: no digits");
  uint64_t acc = 0;
  uint64_t limit = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
  for (; i < s.len; i++) {
    unsigned char c = (unsigned char)s.data[i];
    if (c < '0' || c > '9')
      return mou_err_result("E_STR_001",
                            "str.to_int: not a plain integer");
    unsigned d = c - '0';
    if (acc > (limit - d) / 10)
      return mou_err_result("E_STR_001", "str.to_int: overflow");
    acc = acc * 10 + d;
  }
  int64_t v = neg ? (acc == (uint64_t)INT64_MAX + 1 ? INT64_MIN
                                                     : -(int64_t)acc)
                  : (int64_t)acc;
  return mou_result_ok(mou_box_int(v));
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
static MouResult io_write_path(const char *path, MouStr text) {
  int seen = 0;
  for (int i = 0; i < nwritten_paths; i++)
    if (!strcmp(written_paths[i], path)) seen = 1;
  FILE *f = fopen(path, seen ? "ab" : "wb");
  if (!f) {
    char msg[512]; snprintf(msg, sizeof msg, "cannot open '%s' for writing", path);
    return mou_err_result("E_IO_002", msg);
  }
  if (!seen && nwritten_paths < 256) {
    size_t n = strlen(path) + 1;
    char *copy = mou_alloc(n);
    memcpy(copy, path, n);
    written_paths[nwritten_paths++] = copy;
  }
  if (text.len > 0 && fwrite(text.data, 1, (size_t)text.len, f) != (size_t)text.len) {
    fclose(f);
    return mou_err_result("E_IO_002", "write failed");
  }
  fclose(f);
  return mou_result_ok(mou_box_unit(0));
}
MouResult mou_cap_io_write(MouCap cap, MouStr text) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "io.write"))
    return mou_err_result("E_CAP_001", "capability is not io.write");
  return io_write_path(cap.scope, text);
}
static MouResult io_read_path(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    char msg[512]; snprintf(msg, sizeof msg, "cannot open '%s' for reading", path);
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
    mou_budget_checkpoint();
    if (got < 4096) break;
  }
  fclose(f);
  buf[len] = 0;
  MouStr s = {buf, (int64_t)len};
  return mou_result_ok(mou_box_str(s));
}
MouResult mou_cap_io_read(MouCap cap) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "io.read"))
    return mou_err_result("E_CAP_001", "capability is not io.read");
  return io_read_path(cap.scope);
}

/* M5 directory-scoped io. The capability scope is a directory declared
   in the program block; each call passes a relative path. The runtime
   re-checks containment on every call: absolute paths, NUL bytes and
   ".." components that would escape the directory are E_CAP_001 and
   nothing is opened. When the target (read) or its parent (write)
   exists, realpath containment is checked too, so a symlink inside
   the directory cannot redirect access outside it. */
static char *io_dir_join(const char *dir, MouStr path, int for_write) {
  if (path.len == 0 || path.data[0] == '/' ||
      (path.len > 0 && memchr(path.data, '\0', (size_t)path.len)))
    return NULL;
  /* lexical normalization of the relative path */
  char *rel = mou_alloc((size_t)path.len + 1);
  memcpy(rel, path.data, (size_t)path.len);
  const char *comps[256];
  int ncomp = 0;
  char *save = NULL;
  for (char *tok = strtok_r(rel, "/", &save); tok;
       tok = strtok_r(NULL, "/", &save)) {
    if (!strcmp(tok, ".")) continue;
    if (!strcmp(tok, "..")) {
      if (ncomp == 0) return NULL; /* escapes the directory */
      ncomp--;
      continue;
    }
    if (ncomp >= 256) return NULL;
    comps[ncomp++] = tok;
  }
  if (ncomp == 0) return NULL; /* the directory itself is not a file */
  size_t need = strlen(dir) + 2;
  for (int i = 0; i < ncomp; i++) need += strlen(comps[i]) + 1;
  char *joined = mou_alloc(need);
  strcpy(joined, dir);
  size_t dlen = strlen(joined);
  if (dlen == 0 || joined[dlen - 1] != '/') strcat(joined, "/");
  for (int i = 0; i < ncomp; i++) {
    if (i) strcat(joined, "/");
    strcat(joined, comps[i]);
  }
  /* symlink containment when resolvable */
  char dir_real[PATH_MAX], tgt_real[PATH_MAX];
  if (realpath(dir, dir_real)) {
    const char *check = joined;
    char parent[PATH_MAX];
    if (for_write) {
      snprintf(parent, sizeof parent, "%s", joined);
      char *slash = strrchr(parent, '/');
      if (slash && slash != parent) *slash = 0;
      else if (slash) slash[1] = 0;
      check = parent;
    }
    if (realpath(check, tgt_real)) {
      size_t dl = strlen(dir_real);
      int inside = !strcmp(tgt_real, dir_real) ||
        (strncmp(tgt_real, dir_real, dl) == 0 &&
         (dl == 1 || tgt_real[dl] == '/'));
      if (!inside) return NULL;
    }
    /* unresolvable target/parent: fopen will fail with E_IO_002;
       the lexical check above already confined the path */
  }
  return joined;
}
MouResult mou_cap_io_read_dir(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return mou_err_result("E_CAP_001", "capability is not io.read_dir");
  char *joined = io_dir_join(cap.scope, path, 0);
  if (!joined)
    return mou_err_result("E_CAP_001",
                          "path escapes the io.read_dir directory scope");
  return io_read_path(joined);
}
MouResult mou_cap_io_write_dir(MouCap cap, MouStr path, MouStr text) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return mou_err_result("E_CAP_001", "capability is not io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined)
    return mou_err_result("E_CAP_001",
                          "path escapes the io.write_dir directory scope");
  return io_write_path(joined, text);
}
/* M6: metadata relative to a directory scope. Unlike read/write, the
   relative path may contain ".." and the canonical result may lie
   outside the scope: realpath/stat expose existence and canonical
   spelling only, never file contents, and a compiler needs exactly
   that to diagnose import escapes itself (E_IMPORT_003). Absolute
   paths and NUL bytes are still rejected. */
static char *io_dir_meta_join(const char *dir, MouStr path) {
  if (path.len == 0 || path.data[0] == '/' ||
      memchr(path.data, '\0', (size_t)path.len))
    return NULL;
  size_t need = strlen(dir) + (size_t)path.len + 2;
  char *joined = mou_alloc(need);
  strcpy(joined, dir);
  size_t dlen = strlen(joined);
  if (dlen == 0 || joined[dlen - 1] != '/') strcat(joined, "/");
  strncat(joined, path.data, (size_t)path.len);
  return joined;
}
MouResult mou_cap_io_read_dir_realpath(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return mou_err_result("E_CAP_001", "capability is not io.read_dir");
  char *joined = io_dir_meta_join(cap.scope, path);
  if (!joined)
    return mou_err_result("E_CAP_001",
                          "path escapes the io.read_dir directory scope");
  char canon[PATH_MAX];
  if (!realpath(joined, canon)) {
    char msg[512];
    snprintf(msg, sizeof msg, "cannot resolve '%s'", joined);
    return mou_err_result("E_IO_002", msg);
  }
  MouStr s = str_from_buf(canon);
  return mou_result_ok(mou_box_str(s));
}
/* stat kind codes: 1 regular file, 2 directory, 3 other; missing or
   unstatable paths are Err E_IO_002. */
MouResult mou_cap_io_read_dir_stat(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return mou_err_result("E_CAP_001", "capability is not io.read_dir");
  char *joined = io_dir_meta_join(cap.scope, path);
  if (!joined)
    return mou_err_result("E_CAP_001",
                          "path escapes the io.read_dir directory scope");
  struct stat st;
  if (stat(joined, &st) != 0) {
    char msg[512];
    snprintf(msg, sizeof msg, "cannot stat '%s'", joined);
    return mou_err_result("E_IO_002", msg);
  }
  int64_t kind = S_ISREG(st.st_mode) ? 1 : S_ISDIR(st.st_mode) ? 2 : 3;
  return mou_result_ok(mou_box_int(kind));
}
/* mkdir one directory inside the write scope (containment re-checked
   like write); an existing directory is Ok (ensure-dir semantics). */
MouResult mou_cap_io_write_dir_mkdir(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return mou_err_result("E_CAP_001", "capability is not io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined)
    return mou_err_result("E_CAP_001",
                          "path escapes the io.write_dir directory scope");
  if (mkdir(joined, 0777) == 0)
    return mou_result_ok(mou_box_unit(0));
  struct stat st;
  if (errno == EEXIST && stat(joined, &st) == 0 && S_ISDIR(st.st_mode))
    return mou_result_ok(mou_box_unit(0));
  char msg[512];
  snprintf(msg, sizeof msg, "cannot create directory '%s'", joined);
  return mou_err_result("E_IO_002", msg);
}

/* M6 sys capability: exit/env/cwd/exe_dir under one declared cap and
   the sys effect. exit never returns (a CLI tool must be able to exit
   1/2 silently after printing its own diagnostics; returning Err
   prints JSON and panics exit 3, neither fits). */
static void sys_cap_check(MouCap cap) {
  effect_charge_or_panic("sys");
  if (!cap_kind_ok(cap, "sys")) mou_panic("E_CAP_001", "capability is not sys");
}
int mou_cap_sys_exit(MouCap cap, int64_t code) {
  sys_cap_check(cap);
  exit((int)code);
}
MouOption mou_cap_sys_env(MouCap cap, MouStr name) {
  sys_cap_check(cap);
  char *buf = mou_alloc((size_t)name.len + 1);
  memcpy(buf, name.data, (size_t)name.len);
  const char *v = getenv(buf);
  if (!v) return mou_none();
  return mou_some(mou_box_str(str_from_buf(v)));
}
MouResult mou_cap_sys_cwd(MouCap cap) {
  const char *lim = effect_charge("sys");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "sys"))
    return mou_err_result("E_CAP_001", "capability is not sys");
  char buf[PATH_MAX];
  if (!getcwd(buf, sizeof buf))
    return mou_err_result("E_IO_002", "cannot determine working directory");
  return mou_result_ok(mou_box_str(str_from_buf(buf)));
}
MouResult mou_cap_sys_exe_dir(MouCap cap) {
  const char *lim = effect_charge("sys");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "sys"))
    return mou_err_result("E_CAP_001", "capability is not sys");
  char buf[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n <= 0)
    return mou_err_result("E_IO_002", "cannot determine executable path");
  buf[n] = 0;
  char *slash = strrchr(buf, '/');
  if (!slash) return mou_result_ok(mou_box_str(str_from_buf(".")));
  if (slash == buf) slash[1] = 0;
  else *slash = 0;
  return mou_result_ok(mou_box_str(str_from_buf(buf)));
}
MouStr mou_cap_sys_prog(MouCap cap) {
  sys_cap_check(cap);
  if (mou_argc > 0 && mou_argv && mou_argv[0])
    return str_from_buf(mou_argv[0]);
  return str_from_buf("");
}
int64_t mou_cap_clock_now(MouCap cap) {
  effect_charge_or_panic("clock");
  if (!cap_kind_ok(cap, "clock")) mou_panic("E_CAP_001", "capability is not clock");
  return (int64_t)time(NULL);
}
int64_t mou_cap_rand_int(MouCap cap, int64_t max) {
  effect_charge_or_panic("rand");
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
  /* scheme allowlist: http/https only (file:// etc. must never reach curl) */
  size_t slen = (size_t)(p - buf);
  if (!((slen == 4 && !strncmp(buf, "http", 4)) ||
        (slen == 5 && !strncmp(buf, "https", 5)))) return 0;
  p += 3;
  const char *end = p;
  while (*end && *end != '/' && *end != ':' && *end != '?' && *end != '#') {
    if (*end == '@') return 0; /* userinfo in authority: reject explicitly */
    end++;
  }
  size_t hlen = (size_t)(end - p);
  return strlen(scope) == hlen && !strncmp(scope, p, hlen);
}
MouResult mou_cap_net_get(MouCap cap, MouStr url) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result("E_BUDGET", lim);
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
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, STDERR_FILENO);
    close(pipefd[0]); close(pipefd[1]);
    execlp("curl", "curl", "-q", "-sS", "--max-time", "10",
           "--proto", "=http,https", "--proto-redir", "=http,https",
           "-w", "\n%{http_code}", "--", urlbuf, (char *)NULL);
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
    mou_budget_checkpoint();
    /* bound the download itself: body is len minus curl's status line
       (at most 32 bytes), so past limit+32 the budget is certainly blown */
    if (mou_budget.net_bytes_limit >= 0 &&
        mou_budget.net_bytes_used + (int64_t)len >
          mou_budget.net_bytes_limit + 32) {
      kill(pid, SIGKILL);
      close(pipefd[0]);
      int st = 0;
      waitpid(pid, &st, 0);
      char msg[256];
      snprintf(msg, sizeof msg,
               "net budget exceeded: net_bytes limit %lld, used %lld",
               (long long)mou_budget.net_bytes_limit,
               (long long)(mou_budget.net_bytes_used + (int64_t)len));
      return mou_err_result("E_BUDGET", msg);
    }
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
  if (mou_budget.net_bytes_limit >= 0 &&
      mou_budget.net_bytes_used > mou_budget.net_bytes_limit) {
    char msg[256];
    snprintf(msg, sizeof msg,
             "net budget exceeded: net_bytes limit %lld, used %lld",
             (long long)mou_budget.net_bytes_limit,
             (long long)mou_budget.net_bytes_used);
    return mou_err_result("E_BUDGET", msg); /* body discarded, not truncated */
  }
  MouResponse resp;
  resp.body.data = buf;
  resp.body.len = (int64_t)body_len;
  resp.status = http_status;
  return mou_result_ok(mou_box_response(resp));
}

/* ---------- args capability ---------- */
void mou_args_init(int argc, char **argv) {
  mou_argc = argc;
  mou_argv = argv;
}
MouList mou_cap_args_list(MouCap cap) {
  effect_charge_or_panic("args");
  if (!cap_kind_ok(cap, "args"))
    mou_panic("E_CAP_001", "capability is not args");
  MouList xs = mou_list_new();
  int n = mou_argc > 1 ? mou_argc - 1 : 0; /* argv[0] excluded */
  if (n > 0) {
    xs.items = mou_alloc(sizeof(MouVal) * (size_t)n);
    xs.cap = n;
    for (int i = 0; i < n; i++) {
      MouStr s = {mou_argv[i + 1], (int64_t)strlen(mou_argv[i + 1])};
      xs.items[xs.len++] = mou_box_str(s);
    }
  }
  return xs;
}

/* ---------- proc capability ---------- */
/* Scope is the one allowed command, executed directly (no shell):
   either a bare name ([A-Za-z0-9._-]+, not "." or "..", resolved via
   PATH by execvp) or an absolute path with the same component charset
   and no ".." component. Relative paths, whitespace, and shell
   metacharacters are rejected with E_CAP_001 before any fork. */
static int proc_scope_ok(const char *scope) {
  if (!scope || !*scope) return 0;
  if (!strcmp(scope, ".") || !strcmp(scope, "..")) return 0;
  int absolute = scope[0] == '/';
  const char *comp = scope + (absolute ? 1 : 0);
  if (!*comp) return 0;
  for (const char *p = comp;; p++) {
    if (*p == '/' || *p == 0) {
      size_t clen = (size_t)(p - comp);
      if (clen == 0) return 0; /* empty component: "//" or trailing "/" */
      if (clen == 2 && comp[0] == '.' && comp[1] == '.') return 0;
      if (*p == 0) return 1;
      if (!absolute) return 0; /* relative path with slash */
      comp = p + 1;
      continue;
    }
    if (!isalnum((unsigned char)*p) && *p != '.' && *p != '_' && *p != '-')
      return 0;
  }
}

#define MOU_PROC_TIMEOUT_MS 120000 /* M6: a self-hosted compiler
   invoking cc on its own generated C needs more than 10 s */
#define MOU_PROC_OUTPUT_LIMIT (16 * 1024 * 1024)

typedef struct { char *buf; size_t len, cap; } OutBuf;
static int outbuf_append(OutBuf *b, const char *data, size_t n) {
  if (b->len + n > MOU_PROC_OUTPUT_LIMIT) return 0;
  if (b->len + n + 1 > b->cap) {
    size_t ncap = b->cap ? b->cap : 8192;
    while (b->len + n + 1 > ncap) ncap *= 2;
    char *nb = mou_alloc(ncap);
    if (b->len) memcpy(nb, b->buf, b->len);
    b->buf = nb;
    b->cap = ncap;
  }
  memcpy(b->buf + b->len, data, n);
  b->len += n;
  b->buf[b->len] = 0;
  return 1;
}

MouResult mou_cap_proc_run(MouCap cap, MouList args) {
  const char *lim = effect_charge("proc");
  if (lim) return mou_err_result("E_BUDGET", lim);
  if (!cap_kind_ok(cap, "proc"))
    return mou_err_result("E_CAP_001", "capability is not proc");
  if (!proc_scope_ok(cap.scope)) {
    char msg[512];
    snprintf(msg, sizeof msg,
             "command '%s' is not an allowed proc scope "
             "(bare name or absolute path, no shell syntax)", cap.scope);
    return mou_err_result("E_CAP_001", msg);
  }
  /* build argv before fork: scope + copied NUL-terminated arguments */
  char **argv = mou_alloc(sizeof(char *) * (size_t)(args.len + 2));
  argv[0] = (char *)cap.scope;
  for (int64_t i = 0; i < args.len; i++) {
    MouVal v = args.items[i];
    if (v.tag != MOU_TAG_STR)
      return mou_err_result("E_PROC_001", "proc argument is not a Str");
    if (v.s.len > 0 && memchr(v.s.data, '\0', (size_t)v.s.len))
      return mou_err_result("E_PROC_001", "proc argument contains a NUL byte");
    char *copy = mou_alloc((size_t)v.s.len + 1);
    memcpy(copy, v.s.data, (size_t)v.s.len);
    argv[i + 1] = copy;
  }
  argv[args.len + 1] = NULL;

  int out_pipe[2], err_pipe[2], exec_pipe[2];
  if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0 ||
      pipe2(exec_pipe, O_CLOEXEC) != 0)
    return mou_err_result("E_PROC_001", "pipe failed");
  pid_t pid = fork();
  if (pid < 0) return mou_err_result("E_PROC_001", "fork failed");
  if (pid == 0) {
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[0]); close(out_pipe[1]);
    close(err_pipe[0]); close(err_pipe[1]);
    close(exec_pipe[0]);
    execvp(cap.scope, argv);
    int e = errno;
    ssize_t w = write(exec_pipe[1], &e, sizeof e);
    (void)w;
    _exit(127);
  }
  close(out_pipe[1]); close(err_pipe[1]); close(exec_pipe[1]);
  OutBuf outb = {NULL, 0, 0}, errb = {NULL, 0, 0};
  int fds[3] = {out_pipe[0], err_pipe[0], exec_pipe[0]};
  int exec_errno = 0, status = 0, reaped = 0, failure = 0;
  const char *failure_msg = NULL;
  int64_t deadline = now_ms() + MOU_PROC_TIMEOUT_MS;
  while (!reaped || fds[0] >= 0 || fds[1] >= 0 || fds[2] >= 0) {
    if (!reaped) {
      pid_t w = waitpid(pid, &status, WNOHANG);
      if (w == pid) reaped = 1;
    }
    int64_t remain = deadline - now_ms();
    if (remain <= 0 && !failure) {
      failure = 1;
      failure_msg = "proc timed out after 120000 ms";
      kill(pid, SIGKILL);
    }
    struct pollfd pf[3];
    for (int i = 0; i < 3; i++) {
      pf[i].fd = fds[i];
      pf[i].events = POLLIN;
      pf[i].revents = 0;
    }
    int timeout = remain > 50 ? 50 : (remain > 0 ? (int)remain : 0);
    if (poll(pf, 3, timeout) < 0 && errno != EINTR) break;
    for (int i = 0; i < 3; i++) {
      if (fds[i] < 0 || !(pf[i].revents & (POLLIN | POLLHUP | POLLERR)))
        continue;
      char chunk[4096];
      ssize_t got = read(fds[i], chunk, sizeof chunk);
      if (got <= 0) {
        close(fds[i]);
        fds[i] = -1;
        continue;
      }
      if (i == 2) {
        if (got == (ssize_t)sizeof(int)) memcpy(&exec_errno, chunk, sizeof(int));
      } else if (!failure &&
                 !outbuf_append(i == 0 ? &outb : &errb, chunk, (size_t)got)) {
        failure = 1;
        failure_msg = "proc output exceeds 16 MiB limit";
        kill(pid, SIGKILL);
      }
    }
    mou_budget_checkpoint();
  }
  if (!reaped) waitpid(pid, &status, 0);
  if (failure) return mou_err_result("E_PROC_001", failure_msg);
  if (exec_errno) {
    char msg[512];
    snprintf(msg, sizeof msg, "cannot execute '%s': %s",
             cap.scope, strerror(exec_errno));
    return mou_err_result("E_PROC_001", msg);
  }
  if (WIFSIGNALED(status)) {
    char msg[256];
    snprintf(msg, sizeof msg, "proc '%s' killed by signal %d",
             cap.scope, WTERMSIG(status));
    return mou_err_result("E_PROC_001", msg);
  }
  MouProcResult res;
  res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  res.stdout.data = outb.buf ? outb.buf : "";
  res.stdout.len = (int64_t)outb.len;
  res.stderr.data = errb.buf ? errb.buf : "";
  res.stderr.len = (int64_t)errb.len;
  return mou_result_ok(mou_box_procresult(res));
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
    fputs("\",\"level\":\"error\",\"file\":\"\",\"line\":0,\"col\":0,"
          "\"message\":\"", stderr);
    json_escape_out(r.errv.err.message.data, r.errv.err.message.len);
    fputs("\",\"expected\":\"\",\"fix_hint\":\"\",\"candidates\":[],"
          "\"retry\":false}\n", stderr);
  } else {
    fputs("{\"code\":\"E_MAIN_001\",\"level\":\"error\",\"file\":\"\",\"line\":0,"
          "\"col\":0,\"message\":\"main returned Err\",\"expected\":\"\","
          "\"fix_hint\":\"\",\"candidates\":[],\"retry\":false}\n", stderr);
  }
  return 1;
}

/* ---------- asm backend ABI (M4): pointer adapters, see mou_rt.h ---------- */
int mou_asm_val_eq_i(MouVal *a, MouVal *b) {
  MouVal x = *a, y = *b;
  return mou_val_eq(x, y);
}
void mou_asm_list_new(MouVal *out) { *out = mou_box_list(mou_list_new()); }
void mou_asm_list_of(MouVal *out, MouVal *elems, int64_t n) {
  MouList xs = mou_list_new();
  if (n > 0) {
    xs.items = mou_alloc(sizeof(MouVal) * (size_t)n);
    memcpy(xs.items, elems, sizeof(MouVal) * (size_t)n);
    xs.len = n;
    xs.cap = n;
  }
  *out = mou_box_list(xs);
}
void mou_asm_list_get_val(MouVal *out, MouVal *xs, int64_t idx) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_list_get_val(list, idx);
}
void mou_asm_list_get(MouVal *out, MouVal *xs, int64_t idx) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_option(mou_list_get(list, idx));
}
void mou_asm_map_new(MouVal *out) { *out = mou_box_map(mou_map_new()); }
void mou_asm_map_get_val(MouVal *out, MouVal *m, MouVal *key) {
  MouMap map = *(MouMap *)m->ptr;
  MouStr k = key->s;
  *out = mou_map_get_val(map, k);
}
void mou_asm_map_get(MouVal *out, MouVal *m, MouVal *key) {
  MouMap map = *(MouMap *)m->ptr;
  MouStr k = key->s;
  *out = mou_box_option(mou_map_get(map, k));
}
void mou_asm_some(MouVal *out, MouVal *v) {
  MouVal x = *v;
  *out = mou_box_option(mou_some(x));
}
void mou_asm_none(MouVal *out) { *out = mou_box_option(mou_none()); }
void mou_asm_result_ok(MouVal *out, MouVal *v) {
  MouVal x = *v;
  *out = mou_box_result(mou_result_ok(x));
}
void mou_asm_result_err(MouVal *out, MouVal *v) {
  MouVal x = *v;
  *out = mou_box_result(mou_result_err(x));
}
void mou_asm_str_concat(MouVal *out, MouVal *a, MouVal *b) {
  MouStr x = a->s, y = b->s;
  *out = mou_box_str(mou_str_concat(x, y));
}
void mou_asm_cap_net_get(MouVal *out, MouVal *cap, MouVal *url) {
  MouCap c = cap->cap;
  MouStr u = url->s;
  MouResult r = mou_cap_net_get(c, u);
  *out = mou_box_result(r);
}
void mou_asm_cap_io_write(MouVal *out, MouVal *cap, MouVal *text) {
  MouCap c = cap->cap;
  MouStr t = text->s;
  MouResult r = mou_cap_io_write(c, t);
  *out = mou_box_result(r);
}
void mou_asm_cap_io_read(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  MouResult r = mou_cap_io_read(c);
  *out = mou_box_result(r);
}
void mou_asm_cap_args_list(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_list(mou_cap_args_list(c));
}
void mou_asm_cap_proc_run(MouVal *out, MouVal *cap, MouVal *args) {
  MouCap c = cap->cap;
  MouList xs = *(MouList *)args->ptr;
  MouResult r = mou_cap_proc_run(c, xs);
  *out = mou_box_result(r);
}
void mou_asm_json_int(MouVal *out, MouVal *body, MouVal *key) {
  MouStr b = body->s, k = key->s;
  MouResult r = mou_json_int(b, k);
  *out = mou_box_result(r);
}
void mou_asm_json_str(MouVal *out, MouVal *body, MouVal *key) {
  MouStr b = body->s, k = key->s;
  MouResult r = mou_json_str(b, k);
  *out = mou_box_result(r);
}
void mou_asm_json_float(MouVal *out, MouVal *body, MouVal *key) {
  MouStr b = body->s, k = key->s;
  MouResult r = mou_json_float(b, k);
  *out = mou_box_result(r);
}
void mou_asm_json_bool(MouVal *out, MouVal *body, MouVal *key) {
  MouStr b = body->s, k = key->s;
  MouResult r = mou_json_bool(b, k);
  *out = mou_box_result(r);
}
void mou_asm_str_slice(MouVal *out, MouVal *s, MouVal *a, MouVal *b) {
  MouStr x = s->s;
  int64_t lo = a->i, hi = b->i;
  *out = mou_box_str(mou_str_slice(x, lo, hi));
}
void mou_asm_str_find(MouVal *out, MouVal *hay, MouVal *needle, MouVal *start) {
  MouStr h = hay->s, n = needle->s;
  int64_t st = start->i;
  *out = mou_box_int(mou_str_find(h, n, st));
}
void mou_asm_str_byte_at(MouVal *out, MouVal *s, MouVal *idx) {
  MouStr x = s->s;
  int64_t i = idx->i;
  *out = mou_box_int(mou_str_byte_at(x, i));
}
void mou_asm_str_intern(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_str_intern(x));
}
void mou_asm_str_to_int(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_result(mou_str_to_int(x));
}
void mou_asm_list_push(MouVal *out, MouVal *xs, MouVal *v) {
  MouList list = *(MouList *)xs->ptr;
  MouVal x = *v;
  *out = mou_box_list(mou_list_push(list, x));
}
void mou_asm_list_sort(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_list(mou_list_sort(list));
}
void mou_asm_map_put(MouVal *out, MouVal *m, MouVal *key, MouVal *v) {
  MouMap map = *(MouMap *)m->ptr;
  MouStr k = key->s;
  MouVal x = *v;
  *out = mou_box_map(mou_map_put(map, k, x));
}
void mou_asm_map_keys(MouVal *out, MouVal *m) {
  MouMap map = *(MouMap *)m->ptr;
  *out = mou_box_list(mou_map_keys(map));
}
void mou_asm_err_make(MouVal *out, MouVal *code, MouVal *message) {
  MouStr c = code->s, msg = message->s;
  *out = mou_box_err(mou_err_make(c, msg));
}
void mou_asm_option_or(MouVal *out, MouVal *o, MouVal *fallback) {
  MouOption opt = *(MouOption *)o->ptr;
  MouVal fb = *fallback;
  *out = mou_option_or(opt, fb);
}
void mou_asm_cap_io_read_dir(MouVal *out, MouVal *cap, MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_read_dir(c, p));
}
void mou_asm_cap_io_write_dir(MouVal *out, MouVal *cap, MouVal *path,
                              MouVal *text) {
  MouCap c = cap->cap;
  MouStr p = path->s, t = text->s;
  *out = mou_box_result(mou_cap_io_write_dir(c, p, t));
}
void mou_asm_cap_io_read_dir_realpath(MouVal *out, MouVal *cap, MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_read_dir_realpath(c, p));
}
void mou_asm_cap_io_read_dir_stat(MouVal *out, MouVal *cap, MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_read_dir_stat(c, p));
}
void mou_asm_cap_io_write_dir_mkdir(MouVal *out, MouVal *cap, MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_write_dir_mkdir(c, p));
}
void mou_asm_cap_sys_exit(MouVal *out, MouVal *cap, MouVal *code) {
  MouCap c = cap->cap;
  int64_t v = code->i;
  mou_cap_sys_exit(c, v);
  *out = mou_box_unit(0);
}
void mou_asm_cap_sys_env(MouVal *out, MouVal *cap, MouVal *name) {
  MouCap c = cap->cap;
  MouStr n = name->s;
  *out = mou_box_option(mou_cap_sys_env(c, n));
}
void mou_asm_cap_sys_cwd(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_sys_cwd(c));
}
void mou_asm_cap_sys_exe_dir(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_sys_exe_dir(c));
}
void mou_asm_cap_sys_prog(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_str(mou_cap_sys_prog(c));
}
void mou_asm_result_is_ok(MouVal *out, MouVal *r) {
  MouResult v = *(MouResult *)r->ptr;
  *out = mou_box_bool(mou_result_is_ok(v));
}
void mou_asm_deferred_run(int mark, MouVal *result) {
  MouVal r = *result;
  mou_deferred_run(mark, r);
}
int mou_asm_main_result(MouVal *result) {
  MouResult r = *(MouResult *)result->ptr;
  return mou_main_result(r);
}
