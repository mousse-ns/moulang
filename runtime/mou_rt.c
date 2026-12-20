/* Moulang runtime implementation (v1.0). See mou_rt.h.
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
#include <dirent.h>
#include <math.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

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
/* M8: amortized cpu checks. clock_gettime(CLOCK_PROCESS_CPUTIME_ID)
   is not on the vDSO fast path (~0.85us), and checkpoints sit on
   function entry, every while iteration and inside str.find/sort;
   reading the clock at every one made text processing 68x slower
   than Python (BENCH.md). Only every 1024th checkpoint reads the
   clock: overrun detection lags by at most 1023 checkpoints. The
   first checkpoint always checks, so cpu_ms: 0 still fails fast. */
static uint64_t mou_checkpoint_count;
void mou_budget_checkpoint(void) {
  if (mou_budget.cpu_ms_limit < 0) return;
  if ((mou_checkpoint_count++ & 1023) != 0) return;
  int64_t used = cpu_now_ms() - mou_budget.start_cpu_ms;
  if (used > mou_budget.cpu_ms_limit) {
    char msg[256], exp[64];
    snprintf(msg, sizeof msg,
             "cpu budget exceeded: cpu_ms limit %lld, used %lld",
             (long long)mou_budget.cpu_ms_limit, (long long)used);
    snprintf(exp, sizeof exp, "cpu_ms <= %lld",
             (long long)mou_budget.cpu_ms_limit);
    mou_panic_expected("E_BUDGET", msg, exp);
  }
}

/* M8 runtime diagnostics: generated code stores the current call
   site (capability/module/loop/function entry) into these globals
   before the operation, so panics and propagated Err values carry
   file/line/col like compile-time diagnostics do. */
const char *mou_diag_file = "";
int64_t mou_diag_line, mou_diag_col;
/* site captured when the most recent runtime Err was created */
static const char *mou_err_file = "";
static int64_t mou_err_line, mou_err_col;
static char mou_err_code[64];
/* M10: expected captured with the Err (declared cap scope for
   E_CAP_001, limit description for E_BUDGET; "" when neither) */
static char mou_err_expected[512];
static const char *mou_fix_hint(const char *code) {
  if (!strcmp(code, "E_CAP_001"))
    return "declare the attempted host/path/command in the program "
           "caps block, or change the call to stay inside the "
           "declared scope";
  if (!strcmp(code, "E_BUDGET"))
    return "raise the budget/@limit in the program block, or reduce "
           "the work (cpu/mem/net_bytes are enforced as declared)";
  if (!strcmp(code, "E_IO_002"))
    return "check the path exists and is readable/writable inside "
           "the declared io scope";
  if (!strcmp(code, "E_NET_001"))
    return "check curl is installed and the host is reachable; the "
           "request itself was inside the declared net scope";
  if (!strcmp(code, "E_PROC_001"))
    return "check the declared proc command exists and stays within "
           "the 120s / 16MiB output limits";
  if (!strcmp(code, "E_INDEX_001"))
    return "guard the index/key with .len or use .get with option.or";
  if (!strcmp(code, "E_ARITH_001"))
    return "guard the divisor against zero before / or %";
  if (!strcmp(code, "E_STACK_001"))
    return "turn the recursion into a while loop or bound its depth";
  if (!strcmp(code, "E_JSON_001") || !strcmp(code, "E_JSON_002"))
    return "check the key exists and has the expected JSON type, or "
           "use json.parse + json.get to inspect the tree";
  if (!strcmp(code, "E_RE_001"))
    return "check the pattern against the regex subset in "
           "SPEC_FOR_AI.md (no backreferences or lookaround)";
  if (!strcmp(code, "E_TIME_001"))
    return "pass a date/time matching the format tokens "
           "%Y %m %d %H %M %S with in-range fields (UTC)";
  if (!strcmp(code, "E_STR_001"))
    return "pass a plain number string (optional '-', digits, "
           "optional fraction for to_float); trim/split first";
  if (!strcmp(code, "E_MAIN_001"))
    return "return err(err.make(code, message)) from main";
  return "";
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
/* runtime diagnostics share the compiler's JSON field shape.
   M10: expected is filled where a declared bound exists --
   E_CAP_001 carries the declared capability scope verbatim,
   E_BUDGET carries the limit description ("cpu_ms <= 5000",
   "mem_mb <= 64", "net_bytes <= 1048576",
   "io.write @limit <= 1 in fn write_twice"); other codes pass "". */
_Noreturn void mou_panic_expected(const char *code, const char *message,
                                  const char *expected) {
  fputs("{\"code\":\"", stderr); fputs(code, stderr);
  fputs("\",\"level\":\"error\",\"file\":\"", stderr);
  json_escape_out(mou_diag_file, (int64_t)strlen(mou_diag_file));
  fprintf(stderr, "\",\"line\":%lld,\"col\":%lld,\"message\":\"",
          (long long)mou_diag_line, (long long)mou_diag_col);
  json_escape_out(message, (int64_t)strlen(message));
  fputs("\",\"expected\":\"", stderr);
  json_escape_out(expected ? expected : "",
                  (int64_t)strlen(expected ? expected : ""));
  fputs("\",\"fix_hint\":\"", stderr);
  json_escape_out(mou_fix_hint(code), (int64_t)strlen(mou_fix_hint(code)));
  fputs("\",\"candidates\":[],\"retry\":false}\n", stderr);
  exit(3);
}
_Noreturn void mou_panic(const char *code, const char *message) {
  mou_panic_expected(code, message, "");
}
/* host OOM is E_BUDGET too; expected names the declared mem limit
   when there is one, "" when mem was undeclared (unlimited) */
static const char *oom_expected(void) {
  static char buf[64];
  if (mou_budget.mem_mb_limit < 0) return "";
  snprintf(buf, sizeof buf, "mem_mb <= %lld",
           (long long)mou_budget.mem_mb_limit);
  return buf;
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
    if (!limit_frames) mou_panic_expected("E_BUDGET", "out of memory", oom_expected());
  }
  limit_frames[nlimit_frames++] = (LimitFrame){fn, effect, limit, 0};
}
void mou_limit_pop(int count) { nlimit_frames -= count; }
/* Charge one primitive effect operation against every active frame for
   that effect. Returns NULL if within all limits, else a message naming
   the exceeded frame; the operation must not be performed. Attempted
   operations count even if they later fail for another reason. */
static char limit_msg[256];
static char limit_expected[256];
static const char *effect_charge(const char *effect) {
  for (int i = 0; i < nlimit_frames; i++) {
    LimitFrame *fr = &limit_frames[i];
    if (strcmp(fr->effect, effect)) continue;
    if (fr->used >= fr->limit) {
      snprintf(limit_msg, sizeof limit_msg,
               "effect limit exceeded: %s @limit=%lld in fn %s",
               effect, (long long)fr->limit, fr->fn);
      snprintf(limit_expected, sizeof limit_expected,
               "%s @limit <= %lld in fn %s",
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
  if (msg) mou_panic_expected("E_BUDGET", msg, limit_expected);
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
    if (!deferred) mou_panic_expected("E_BUDGET", "out of memory", oom_expected());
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
  if (!entries) mou_panic_expected("E_BUDGET", "out of memory", oom_expected());
  memcpy(entries, deferred + mark, (size_t)count * sizeof(Deferred));
  ndeferred = mark;
  for (int i = 0; i < count; i++)
    if (!entries[i].check(entries[i].caps, result))
      mou_contract_panic(entries[i].fn, entries[i].contract,
                         entries[i].line, entries[i].col, entries[i].file);
  free(entries);
}

/* M8 block arena: bump-allocate from 4MiB blocks instead of a
   calloc per allocation (2.7M callocs when the compiler compiles
   itself). Allocations are 16-byte aligned and zero-filled, as
   calloc guaranteed. Values are never freed (arena semantics:
   older headers may still reference any allocation), except
   internal scratch buffers no value can reference (sort temp,
   growing read/proc buffers), which go through mou_scratch_free
   into a size-classed free list for reuse. mem budget counts
   requested bytes cumulatively, as before; scratch reuse still
   counts each request, so budget behavior is unchanged. */
#define MOU_ARENA_BLOCK (4u * 1024u * 1024u)
static char *arena_cur, *arena_end;
static void *scratch_free_list[24]; /* by log2 size class */
static int scratch_class(size_t n) {
  int c = 0;
  size_t m = 16;
  while (m < n && c < 23) { m <<= 1; c++; }
  return c;
}
static void *arena_bump(size_t n) {
  size_t want = (n + 15) & ~(size_t)15;
  if (want > (size_t)(arena_end - arena_cur)) {
    size_t block = want > MOU_ARENA_BLOCK ? want : MOU_ARENA_BLOCK;
    char *b = malloc(block);
    if (!b) return NULL;
    arena_cur = b;
    arena_end = b + block;
  }
  void *p = arena_cur;
  arena_cur += want;
  return p;
}
void *mou_alloc(size_t n) {
  if (mou_budget.mem_mb_limit >= 0) {
    int64_t limit_bytes = mou_budget.mem_mb_limit > INT64_MAX / 1048576
      ? INT64_MAX : mou_budget.mem_mb_limit * 1048576;
    if (n > (size_t)(limit_bytes - mou_budget.mem_bytes_used)) {
      char msg[256], exp[64];
      snprintf(msg, sizeof msg,
               "mem budget exceeded: mem_mb limit %lld, used %lld bytes, "
               "requested %zu bytes",
               (long long)mou_budget.mem_mb_limit,
               (long long)mou_budget.mem_bytes_used, n);
      snprintf(exp, sizeof exp, "mem_mb <= %lld",
               (long long)mou_budget.mem_mb_limit);
      mou_panic_expected("E_BUDGET", msg, exp);
    }
  }
  /* every allocation carries its capacity in the 16 bytes before
     the returned pointer, so a scratch block is only reused when
     it actually fits (size classes alone would let a 520-byte
     block serve a 1000-byte request and corrupt the next arena
     allocation) */
  size_t want = n ? n : 1;
  void *p = NULL;
  if (want <= (size_t)1 << 20) {
    int c = scratch_class(want);
    void **link = &scratch_free_list[c];
    while (*link) {
      size_t cap = *(size_t *)((char *)*link - 16);
      if (cap >= want) {
        p = *link;
        *link = *(void **)p;
        break;
      }
      link = (void **)*link;
    }
  }
  if (!p) {
    char *base = arena_bump(want + 16);
    if (!base) mou_panic_expected("E_BUDGET", "out of memory", oom_expected());
    *(size_t *)base = want;
    p = base + 16;
  }
  memset(p, 0, want);
  mou_budget.mem_bytes_used += (int64_t)n;
  return p;
}
/* return internal scratch to the free list; p must come from
   mou_alloc and must not be reachable from any Moulang value */
static void mou_scratch_free(void *p, size_t n) {
  (void)n;
  if (!p) return;
  size_t cap = *(size_t *)((char *)p - 16);
  if (cap > (size_t)1 << 20) return;
  int c = scratch_class(cap);
  *(void **)p = scratch_free_list[c];
  scratch_free_list[c] = p;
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
  /* normalize NaN sign: printf %g prints "-nan" for the usual
     0.0/0.0 result; reports want Python-style "nan"/"inf" */
  if (isnan(v)) return str_from_buf("nan");
  if (isinf(v)) return str_from_buf(v < 0 ? "-inf" : "inf");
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
  int64_t last = hay.len - needle.len;
  int64_t i = start;
  while (i <= last) {
    /* memchr skips non-matching bytes at libc speed; the budget
       checkpoint fires once per 4096 candidate positions scanned */
    const char *hit = memchr(hay.data + i, (unsigned char)needle.data[0],
                             (size_t)(last - i + 1));
    if (!hit) return -1;
    i = hit - hay.data;
    if ((i & 4095) == 0) mou_budget_checkpoint();
    if (needle.len == 1 ||
        !memcmp(hay.data + i, needle.data, (size_t)needle.len))
      return i;
    i++;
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
MouResult mou_str_to_float(MouStr s); /* defined with to_int below */

/* M8 string stdlib. split: empty separator yields [s]; a trailing
   separator yields a trailing "" (Python semantics); "" split by a
   non-empty separator yields [""]. trim removes space/tab/CR/LF.
   join takes List<Str> (sema-checked). */
MouList mou_str_split(MouStr s, MouStr sep); /* needs MouList helpers */
static int mou_is_space_byte(unsigned char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
MouStr mou_str_trim(MouStr s) {
  int64_t lo = 0, hi = s.len;
  while (lo < hi && mou_is_space_byte((unsigned char)s.data[lo])) lo++;
  while (hi > lo && mou_is_space_byte((unsigned char)s.data[hi - 1])) hi--;
  return mou_str_slice(s, lo, hi);
}
int mou_str_contains(MouStr s, MouStr sub) {
  return mou_str_find(s, sub, 0) >= 0;
}

/* generality round 2 string basics. Byte-oriented like the rest of
   str: lower/upper fold ASCII only and pass other bytes through
   (UTF-8 multibyte sequences are untouched, since their bytes are
   all >= 0x80). replace is non-overlapping left-to-right; an empty
   `from` inserts `to` at every byte boundary (Python/Go/Rust). */
MouStr mou_str_replace(MouStr s, MouStr from, MouStr to) {
  if (from.len == 0) {
    int64_t total = s.len + to.len * (s.len + 1);
    char *buf = mou_alloc((size_t)total + 1);
    int64_t at = 0;
    for (int64_t i = 0; i <= s.len; i++) {
      memcpy(buf + at, to.data, (size_t)to.len);
      at += to.len;
      if (i < s.len) buf[at++] = s.data[i];
    }
    MouStr r = {buf, total};
    return r;
  }
  int64_t count = 0, pos = 0;
  for (;;) {
    int64_t at = mou_str_find(s, from, pos);
    if (at < 0) break;
    count++;
    pos = at + from.len;
  }
  if (count == 0) return s;
  int64_t total = s.len + count * (to.len - from.len);
  char *buf = mou_alloc((size_t)total + 1);
  int64_t at = 0;
  pos = 0;
  for (;;) {
    int64_t hit = mou_str_find(s, from, pos);
    if (hit < 0) break;
    memcpy(buf + at, s.data + pos, (size_t)(hit - pos));
    at += hit - pos;
    memcpy(buf + at, to.data, (size_t)to.len);
    at += to.len;
    pos = hit + from.len;
  }
  memcpy(buf + at, s.data + pos, (size_t)(s.len - pos));
  MouStr r = {buf, total};
  return r;
}
static MouStr str_case_fold(MouStr s, int upper) {
  char *buf = mou_alloc((size_t)s.len + 1);
  for (int64_t i = 0; i < s.len; i++) {
    unsigned char c = (unsigned char)s.data[i];
    if (upper && c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
    if (!upper && c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
    buf[i] = (char)c;
  }
  MouStr r = {buf, s.len};
  return r;
}
MouStr mou_str_lower(MouStr s) { return str_case_fold(s, 0); }
MouStr mou_str_upper(MouStr s) { return str_case_fold(s, 1); }
int mou_str_starts_with(MouStr s, MouStr prefix) {
  return prefix.len <= s.len &&
         !memcmp(s.data, prefix.data, (size_t)prefix.len);
}
int mou_str_ends_with(MouStr s, MouStr suffix) {
  return suffix.len <= s.len &&
         !memcmp(s.data + s.len - suffix.len, suffix.data,
                 (size_t)suffix.len);
}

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
MouVal mou_box_json(MouJson v) { return v; }

/* M8 asm struct layout: fields are compact (scalar 8, Str 16,
   Err 32, Response 32, Cap 16, Json 40, ptr-boxed kinds ptr+size
   16) instead of one MouVal slot per field. The allocation carries
   a descriptor pointer 16 bytes before the field area and the
   MouVal size has the high bit set, so mou_val_eq can compare
   asm-shaped structs field by field. Descriptor: nfields, then
   (field_kind, offset) pairs; field kinds are the M8 codes the
   asm codegen emits (see SPEC_FOR_AI.md runtime section). The C
   backend boxes structs as MouVal field arrays (no high bit). */
#define MOU_STRUCT_COMPACT_BIT ((size_t)1 << 63)
static const int mou_field_tag[] = {
  MOU_TAG_INT, MOU_TAG_FLOAT, MOU_TAG_BOOL, MOU_TAG_UNIT, MOU_TAG_STR,
  MOU_TAG_ERR, MOU_TAG_RESPONSE, MOU_TAG_CAP, MOU_TAG_LIST,
  MOU_TAG_MAP, MOU_TAG_OPTION, MOU_TAG_RESULT, MOU_TAG_STRUCT,
  MOU_TAG_CAPS, MOU_TAG_PROCRESULT, -1 /* Json: whole MouVal */,
  MOU_TAG_STR /* Bytes */
};
static const int mou_field_size[] = {
  8, 8, 8, 8, 16, 32, 32, 16, 16, 16, 16, 16, 16, 16, 16, 40, 16
};
static MouVal mou_field_val(const char *base, int64_t kind, int64_t off) {
  MouVal v;
  if (kind == 15) { memcpy(&v, base + off, sizeof v); return v; }
  memset(&v, 0, sizeof v);
  v.tag = mou_field_tag[kind];
  memcpy((char *)&v + 8, base + off, (size_t)mou_field_size[kind]);
  return v;
}
static int mou_compact_struct_eq(MouVal a, MouVal b) {
  const int64_t *da = *(const int64_t *const *)((const char *)a.ptr - 16);
  const int64_t *db = *(const int64_t *const *)((const char *)b.ptr - 16);
  if (da[0] != db[0]) return 0;
  for (int64_t i = 0; i < da[0]; i++) {
    MouVal x = mou_field_val(a.ptr, da[1 + 2 * i], da[2 + 2 * i]);
    MouVal y = mou_field_val(b.ptr, db[1 + 2 * i], db[2 + 2 * i]);
    if (!mou_val_eq(x, y)) return 0;
  }
  return 1;
}
/* asm backend struct equality entry: MouVal pointers, returns int */
int mou_asm_struct_eq(MouVal *a, MouVal *b) {
  MouVal x = *a, y = *b;
  return mou_val_eq(x, y);
}
MouOption mou_map_get(MouMap m, MouStr key); /* treap, below */
typedef struct MouMapNode MouMapNode;
static void mou_map_foreach(MouMapNode *n,
                            int (*fn)(MouStr, MouVal, void *), void *ctx);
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
      return a.resp.status == b.resp.status &&
             mou_str_eq(a.resp.body, b.resp.body) &&
             !strcmp(a.resp.headers ? a.resp.headers : "",
                     b.resp.headers ? b.resp.headers : "");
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
      /* walk x's treap, look each key up in y */
      struct EqCtx { MouMap y; int ok; } ctx = {y, 1};
      /* local function via nested struct + callback below */
      extern int mou_map_eq_cb(MouStr, MouVal, void *);
      mou_map_foreach((MouMapNode *)x.root, mou_map_eq_cb, &ctx);
      return ctx.ok;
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
      /* asm-shaped structs are compact with a descriptor (high size
         bit); C-backend boxed structs are MouVal field arrays. The
         two shapes never meet in one process. */
      if ((a.size & MOU_STRUCT_COMPACT_BIT) &&
          (b.size & MOU_STRUCT_COMPACT_BIT))
        return mou_compact_struct_eq(a, b);
      if (a.size != b.size) return 0;
      if (a.size % sizeof(MouVal) != 0)
        return !memcmp(a.ptr, b.ptr, a.size);
      MouVal *x = a.ptr, *y = b.ptr;
      for (size_t i = 0; i < a.size / sizeof(MouVal); i++)
        if (!mou_val_eq(x[i], y[i])) return 0;
      return 1;
    }
    case MOU_TAG_JSON: {
      /* object/array node: kind, then entries (see json tree below);
         compare through the public navigation helpers */
      extern int mou_json_node_eq(MouVal, MouVal);
      return mou_json_node_eq(a, b);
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
/* M8 Map: persistent treap (BST by key, heap by key-hash priority).
   get is expected O(log n); put path-copies O(log n) nodes, so an
   older header never observes an update and branching headers stay
   independent -- the value semantics the old whole-table copy gave,
   without the O(n) copy per put that made aggregation quadratic
   (BENCH.md task C) or the O(n) linear-scan get. Keys iterate in
   ascending order by inorder traversal: deterministic. */
struct MouMapNode {
  MouStr key;
  MouVal val;
  uint64_t prio;
  struct MouMapNode *l, *r;
};
static uint64_t mou_key_hash(MouStr key) {
  uint64_t h = 1469598103934665603ULL; /* FNV-1a 64 */
  for (int64_t i = 0; i < key.len; i++) {
    h ^= (unsigned char)key.data[i];
    h *= 1099511628211ULL;
  }
  h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; /* splitmix finalizer */
  h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL;
  h ^= h >> 33;
  return h;
}
MouMap mou_map_new(void) { MouMap m = {NULL, 0}; return m; }
static MouMapNode *map_find(MouMapNode *n, MouStr key) {
  while (n) {
    int c = mou_str_cmp(key, n->key);
    if (c == 0) return n;
    n = c < 0 ? n->l : n->r;
  }
  return NULL;
}
MouOption mou_map_get(MouMap m, MouStr key) {
  MouMapNode *n = map_find((MouMapNode *)m.root, key);
  return n ? mou_some(n->val) : mou_none();
}
static MouMapNode *map_node_copy(MouMapNode *n) {
  MouMapNode *c = mou_alloc(sizeof(MouMapNode));
  *c = *n;
  return c;
}
static MouMapNode *map_rotate_r(MouMapNode *n) {
  MouMapNode *l = n->l;
  n->l = l->r;
  l->r = n;
  return l;
}
static MouMapNode *map_rotate_l(MouMapNode *n) {
  MouMapNode *r = n->r;
  n->r = r->l;
  r->l = n;
  return r;
}
/* persistent insert/update; *added set when the key is new */
static MouMapNode *map_put_rec(MouMapNode *n, MouStr key, MouVal v,
                               uint64_t prio, int *added) {
  if (!n) {
    MouMapNode *c = mou_alloc(sizeof(MouMapNode));
    c->key = key;
    c->val = v;
    c->prio = prio;
    *added = 1;
    return c;
  }
  int cmp = mou_str_cmp(key, n->key);
  if (cmp == 0) {
    MouMapNode *c = map_node_copy(n);
    c->val = v;
    return c;
  }
  MouMapNode *c = map_node_copy(n);
  if (cmp < 0) {
    c->l = map_put_rec(n->l, key, v, prio, added);
    if (c->l->prio > c->prio) return map_rotate_r(c);
  } else {
    c->r = map_put_rec(n->r, key, v, prio, added);
    if (c->r->prio > c->prio) return map_rotate_l(c);
  }
  return c;
}
static void mou_map_foreach(MouMapNode *n,
                            int (*fn)(MouStr, MouVal, void *), void *ctx) {
  if (!n) return;
  mou_map_foreach(n->l, fn, ctx);
  if (fn(n->key, n->val, ctx)) mou_map_foreach(n->r, fn, ctx);
}
int mou_map_eq_cb(MouStr key, MouVal v, void *ctx_) {
  struct EqCtx { MouMap y; int ok; } *ctx = ctx_;
  if (!ctx->ok) return 0;
  MouOption o = mou_map_get(ctx->y, key);
  if (!o.has || !mou_val_eq(v, o.val)) ctx->ok = 0;
  return ctx->ok;
}
MouVal mou_map_get_val(MouMap m, MouStr key) {
  MouOption o = mou_map_get(m, key);
  if (!o.has) mou_panic("E_INDEX_001", "map key not present");
  return o.val;
}
/* list.push / map.put return the updated header; thread it back
   with assignment (xs = list.push(xs, v)). list.push may reuse the
   backing array when capacity allows (amortized O(1) building); an
   older header keeps its own len, so it never observes appended
   elements. map.put path-copies its treap. Values stay
   observationally immutable. */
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
  mou_scratch_free(tmp, sizeof(MouVal) * (size_t)xs.len);
  return r;
}
/* M8 list.sort_by(xs, keys): stable sort of xs by parallel Int/Str
   keys of the same length (Top-N ranking without a selection loop;
   negate Int keys for descending). Length mismatch is a structured
   panic, never silent truncation. */
static void sort_by_rec(MouVal *a, MouVal *keys, MouVal *tmp,
                        MouVal *ktmp, int64_t lo, int64_t hi) {
  if (hi - lo < 2) return;
  int64_t mid = lo + (hi - lo) / 2;
  sort_by_rec(a, keys, tmp, ktmp, lo, mid);
  sort_by_rec(a, keys, tmp, ktmp, mid, hi);
  int64_t i = lo, j = mid, k = lo;
  while (i < mid && j < hi) {
    if (val_cmp(keys[i], keys[j]) <= 0) {
      tmp[k] = a[i]; ktmp[k] = keys[i]; i++;
    } else {
      tmp[k] = a[j]; ktmp[k] = keys[j]; j++;
    }
    k++;
  }
  while (i < mid) { tmp[k] = a[i]; ktmp[k] = keys[i]; i++; k++; }
  while (j < hi) { tmp[k] = a[j]; ktmp[k] = keys[j]; j++; k++; }
  for (i = lo; i < hi; i++) { a[i] = tmp[i]; keys[i] = ktmp[i]; }
  mou_budget_checkpoint();
}
MouList mou_list_sort_by(MouList xs, MouList keys) {
  if (xs.len != keys.len)
    mou_panic("E_INDEX_001",
              "list.sort_by: keys length does not match list length");
  MouList r = mou_list_new();
  if (xs.len == 0) return r;
  r.items = mou_alloc(sizeof(MouVal) * (size_t)xs.len);
  memcpy(r.items, xs.items, sizeof(MouVal) * (size_t)xs.len);
  r.len = r.cap = xs.len;
  MouVal *kcopy = mou_alloc(sizeof(MouVal) * (size_t)xs.len);
  memcpy(kcopy, keys.items, sizeof(MouVal) * (size_t)xs.len);
  MouVal *tmp = mou_alloc(sizeof(MouVal) * (size_t)xs.len);
  MouVal *ktmp = mou_alloc(sizeof(MouVal) * (size_t)xs.len);
  sort_by_rec(r.items, kcopy, tmp, ktmp, 0, r.len);
  mou_scratch_free(kcopy, sizeof(MouVal) * (size_t)xs.len);
  mou_scratch_free(tmp, sizeof(MouVal) * (size_t)xs.len);
  mou_scratch_free(ktmp, sizeof(MouVal) * (size_t)xs.len);
  return r;
}

/* generality round 2 list basics: new lists, input untouched.
   slice clamps both ends like str.slice (total, never panics);
   remove follows indexing (out of range is E_INDEX_001) because a
   silently-unchanged list would hide an off-by-one. */
MouList mou_list_slice(MouList xs, int64_t start, int64_t end) {
  if (start < 0) start = 0;
  if (end > xs.len) end = xs.len;
  if (start > xs.len) start = xs.len;
  if (end < start) end = start;
  MouList r = mou_list_new();
  if (end > start) {
    r.items = mou_alloc(sizeof(MouVal) * (size_t)(end - start));
    memcpy(r.items, xs.items + start,
           sizeof(MouVal) * (size_t)(end - start));
    r.len = r.cap = end - start;
  }
  return r;
}
MouList mou_list_reverse(MouList xs) {
  MouList r = mou_list_new();
  if (xs.len > 0) {
    r.items = mou_alloc(sizeof(MouVal) * (size_t)xs.len);
    for (int64_t i = 0; i < xs.len; i++)
      r.items[i] = xs.items[xs.len - 1 - i];
    r.len = r.cap = xs.len;
  }
  return r;
}
MouList mou_list_remove(MouList xs, int64_t idx) {
  if (idx < 0 || idx >= xs.len)
    mou_panic("E_INDEX_001", "list.remove index out of bounds");
  MouList r = mou_list_new();
  if (xs.len > 1) {
    r.items = mou_alloc(sizeof(MouVal) * (size_t)(xs.len - 1));
    memcpy(r.items, xs.items, sizeof(MouVal) * (size_t)idx);
    memcpy(r.items + idx, xs.items + idx + 1,
           sizeof(MouVal) * (size_t)(xs.len - idx - 1));
    r.len = r.cap = xs.len - 1;
  }
  return r;
}
int64_t mou_list_index_of(MouList xs, MouVal v) {
  for (int64_t i = 0; i < xs.len; i++)
    if (mou_val_eq(xs.items[i], v)) return i;
  return -1;
}
int mou_list_contains(MouList xs, MouVal v) {
  return mou_list_index_of(xs, v) >= 0;
}
/* whitespace split (space/tab/CR/LF runs): no empty fields, leading
   and trailing whitespace ignored -- the log/token semantics that
   str.split(s, " ") cannot express */
MouList mou_str_split_whitespace(MouStr s) {
  MouList r = mou_list_new();
  int64_t i = 0;
  while (i < s.len) {
    while (i < s.len && mou_is_space_byte((unsigned char)s.data[i])) i++;
    if (i >= s.len) break;
    int64_t start = i;
    while (i < s.len && !mou_is_space_byte((unsigned char)s.data[i])) i++;
    r = mou_list_push(r, mou_box_str(mou_str_slice(s, start, i)));
  }
  return r;
}
MouMap mou_map_put(MouMap m, MouStr key, MouVal v) {
  int added = 0;
  MouMap r;
  r.root = map_put_rec((MouMapNode *)m.root, key, v,
                       mou_key_hash(key), &added);
  r.len = m.len + added;
  return r;
}
/* keys in ascending order: the one deterministic iteration order */
static int map_keys_cb(MouStr key, MouVal v, void *ctx) {
  (void)v;
  MouList *r = ctx;
  r->items[r->len++] = mou_box_str(key);
  return 1;
}
MouList mou_map_keys(MouMap m) {
  MouList r = mou_list_new();
  if (m.len == 0) return r;
  r.items = mou_alloc(sizeof(MouVal) * (size_t)m.len);
  r.cap = m.len;
  mou_map_foreach((MouMapNode *)m.root, map_keys_cb, &r);
  return r; /* inorder: already ascending, no sort pass */
}
/* M8 str.split / str.join (List<Str>) */
MouList mou_str_split(MouStr s, MouStr sep) {
  MouList r = mou_list_new();
  if (sep.len == 0) {
    r = mou_list_push(r, mou_box_str(s));
    return r;
  }
  int64_t pos = 0;
  for (;;) {
    int64_t at = mou_str_find(s, sep, pos);
    if (at < 0) {
      r = mou_list_push(r, mou_box_str(mou_str_slice(s, pos, s.len)));
      return r;
    }
    r = mou_list_push(r, mou_box_str(mou_str_slice(s, pos, at)));
    pos = at + sep.len;
  }
}
MouStr mou_str_join(MouList xs, MouStr sep) {
  int64_t total = 0;
  for (int64_t i = 0; i < xs.len; i++) {
    total += xs.items[i].s.len;
    if (i) total += sep.len;
  }
  char *buf = mou_alloc((size_t)total + 1);
  int64_t at = 0;
  for (int64_t i = 0; i < xs.len; i++) {
    if (i) {
      memcpy(buf + at, sep.data, (size_t)sep.len);
      at += sep.len;
    }
    memcpy(buf + at, xs.items[i].s.data, (size_t)xs.items[i].s.len);
    at += xs.items[i].s.len;
  }
  MouStr r = {buf, total};
  return r;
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
/* generality round 2: log-and-continue. result.error yields the Err
   as an Option (None on Ok); option.is_some/is_none name the
   existence test that previously needed probing `!= none()`. */
MouOption mou_result_error(MouResult r) {
  return r.ok ? mou_none() : mou_some(r.errv);
}
int mou_option_is_some(MouOption o) { return o.has; }
int mou_option_is_none(MouOption o) { return !o.has; }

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
  r.ok = 1; r.val = v; return r;
}
MouResult mou_result_err(MouVal errv) {
  MouResult r; memset(&r, 0, sizeof r);
  r.ok = 0; r.errv = errv; return r;
}
MouResult mou_err_result_expected(const char *code, const char *message,
                                  const char *expected) {
  /* capture the call site so main's JSON diagnostic can point at the
     operation that failed (M8); matched by code in mou_main_result.
     M10: expected (declared scope / limit description) rides along
     the same channel; it is diagnostic metadata, not part of the
     Err value programs can inspect. */
  mou_err_file = mou_diag_file;
  mou_err_line = mou_diag_line;
  mou_err_col = mou_diag_col;
  snprintf(mou_err_code, sizeof mou_err_code, "%s", code);
  snprintf(mou_err_expected, sizeof mou_err_expected, "%s",
           expected ? expected : "");
  MouErr e = {str_from_buf(code), str_from_buf(message)};
  return mou_result_err(mou_box_err(e));
}
MouResult mou_err_result(const char *code, const char *message) {
  return mou_err_result_expected(code, message, "");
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

/* strict float parse: optional '-', digits with optional fraction
   and exponent, whole string; no spaces/plus/inf/nan/hex. Overflow
   to infinity is Err E_STR_001, never a silent inf. */
MouResult mou_str_to_float(MouStr s) {
  int64_t i = 0;
  if (i < s.len && s.data[i] == '-') i++;
  int64_t digits = 0;
  while (i < s.len && isdigit((unsigned char)s.data[i])) { i++; digits++; }
  if (i < s.len && s.data[i] == '.') {
    i++;
    while (i < s.len && isdigit((unsigned char)s.data[i])) { i++; digits++; }
  }
  if (digits == 0)
    return mou_err_result("E_STR_001", "str.to_float: no digits");
  if (i < s.len && (s.data[i] == 'e' || s.data[i] == 'E')) {
    i++;
    if (i < s.len && (s.data[i] == '-' || s.data[i] == '+')) i++;
    int64_t edigits = 0;
    while (i < s.len && isdigit((unsigned char)s.data[i])) { i++; edigits++; }
    if (edigits == 0)
      return mou_err_result("E_STR_001", "str.to_float: bad exponent");
  }
  if (i != s.len)
    return mou_err_result("E_STR_001", "str.to_float: not a plain number");
  char *buf = mou_alloc((size_t)s.len + 1);
  memcpy(buf, s.data, (size_t)s.len);
  double v = strtod(buf, NULL);
  mou_scratch_free(buf, (size_t)s.len + 1);
  if (isinf(v))
    return mou_err_result("E_STR_001", "str.to_float: overflow");
  return mou_result_ok(mou_box_float(v));
}
/* explicit Int<->Float conversion (M8): no implicit conversions
   anywhere else. float.to_int truncates toward zero, saturates at
   the Int range, and maps NaN to 0 -- defined, never UB. */
double mou_int_to_float(int64_t v) { return (double)v; }
int64_t mou_float_to_int(double v) {
  if (isnan(v)) return 0;
  if (v >= 9223372036854775808.0) return INT64_MAX;
  if (v <= -9223372036854775809.0) return INT64_MIN;
  return (int64_t)v;
}
/* fixed-point formatting: digits clamped to [0, 17] */
MouStr mou_float_format_fixed(double v, int64_t digits) {
  if (isnan(v)) return str_from_buf("nan");
  if (isinf(v)) return str_from_buf(v < 0 ? "-inf" : "inf");
  if (digits < 0) digits = 0;
  if (digits > 17) digits = 17;
  char buf[512];
  snprintf(buf, sizeof buf, "%.*f", (int)digits, v);
  return str_from_buf(buf);
}

int64_t mou_idiv(int64_t a, int64_t b) {
  if (b == 0) mou_panic("E_ARITH_001", "integer division by zero");
  if (a == INT64_MIN && b == -1) return INT64_MIN; /* defined wrap */
  return a / b;
}
int64_t mou_imod(int64_t a, int64_t b) {
  if (b == 0) mou_panic("E_ARITH_001", "integer remainder by zero");
  if (a == INT64_MIN && b == -1) return 0;
  return a % b;
}

/* ---------- capabilities ---------- */
static int cap_kind_ok(MouCap cap, const char *kind) {
  return cap.kind && !strcmp(cap.kind, kind);
}
/* M8: capability diagnostics name the attempted value and the
   declared scope, not just the scope (BENCH.md diag输项) */
static MouResult cap_kind_err(MouCap cap, const char *want) {
  char msg[512];
  snprintf(msg, sizeof msg,
           "capability kind mismatch: attempted %s operation on a "
           "'%s' capability (scope '%s')",
           want, cap.kind ? cap.kind : "?", cap.scope ? cap.scope : "?");
  return mou_err_result_expected("E_CAP_001", msg,
                                 cap.scope ? cap.scope : "");
}
static MouResult cap_path_escape_err(const char *kind, const char *scope,
                                     MouStr path) {
  char msg[1024];
  snprintf(msg, sizeof msg,
           "path '%.*s' escapes the %s directory scope '%s'",
           (int)(path.len < 200 ? path.len : 200), path.data, kind, scope);
  return mou_err_result_expected("E_CAP_001", msg, scope);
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
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write"))
    return cap_kind_err(cap, "io.write");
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
      size_t oldcap = capb;
      capb *= 2;
      char *nb = mou_alloc(capb);
      memcpy(nb, buf, len);
      mou_scratch_free(buf, oldcap);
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
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read"))
    return cap_kind_err(cap, "io.read");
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
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return cap_kind_err(cap, "io.read_dir");
  char *joined = io_dir_join(cap.scope, path, 0);
  if (!joined)
    return cap_path_escape_err("io.read_dir", cap.scope, path);
  return io_read_path(joined);
}
MouResult mou_cap_io_write_dir(MouCap cap, MouStr path, MouStr text) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined)
    return cap_path_escape_err("io.write_dir", cap.scope, path);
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
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return cap_kind_err(cap, "io.read_dir");
  char *joined = io_dir_meta_join(cap.scope, path);
  if (!joined)
    return cap_path_escape_err("io.read_dir", cap.scope, path);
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
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return cap_kind_err(cap, "io.read_dir");
  char *joined = io_dir_meta_join(cap.scope, path);
  if (!joined)
    return cap_path_escape_err("io.read_dir", cap.scope, path);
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
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined)
    return cap_path_escape_err("io.write_dir", cap.scope, path);
  if (mkdir(joined, 0777) == 0)
    return mou_result_ok(mou_box_unit(0));
  struct stat st;
  if (errno == EEXIST && stat(joined, &st) == 0 && S_ISDIR(st.st_mode))
    return mou_result_ok(mou_box_unit(0));
  char msg[512];
  snprintf(msg, sizeof msg, "cannot create directory '%s'", joined);
  return mou_err_result("E_IO_002", msg);
}

/* M8 io.list_dir: names inside an io.read_dir scope, sorted
   ascending (deterministic), "." and ".." excluded. The argument
   is a relative directory path inside the scope, or "." for the
   scope root; containment is re-checked like read (lexical +
   realpath), so a symlinked subdir cannot list outside. */
MouResult mou_cap_io_read_dir_list_dir(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return cap_kind_err(cap, "io.read_dir");
  const char *dir = cap.scope;
  char *joined = NULL;
  if (!(path.len == 1 && path.data[0] == '.')) {
    joined = io_dir_join(cap.scope, path, 0);
    if (!joined)
      return cap_path_escape_err("io.read_dir", cap.scope, path);
    dir = joined;
  }
  DIR *d = opendir(dir);
  if (!d) {
    char msg[512];
    snprintf(msg, sizeof msg, "cannot list directory '%s'", dir);
    return mou_err_result("E_IO_002", msg);
  }
  MouList names = mou_list_new();
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
    names = mou_list_push(names,
                          mou_box_str(str_from_buf(ent->d_name)));
  }
  closedir(d);
  return mou_result_ok(mou_box_list(mou_list_sort(names)));
}


/* generality round 2 io: append / rename / remove / stat size+mtime.
   append always opens in append mode (cross-run history logs: the
   first write in a new process no longer truncates), and marks the
   path written so a later write() in the same process appends too
   instead of truncating what append just wrote. rename/remove
   forget the path's written mark, so recreating it with write()
   truncates afresh. Containment is re-checked exactly like write:
   lexical normalization plus realpath of the parent directory, so
   a symlinked directory component cannot redirect the operation
   outside the scope. Renaming/removing a symlink itself acts on
   the link inside the scope, never its target. remove is
   non-recursive: files/symlinks unlink, empty directories rmdir,
   anything else is E_IO_002. */
static void io_forget_written(const char *path) {
  for (int i = 0; i < nwritten_paths; i++) {
    if (!strcmp(written_paths[i], path)) {
      written_paths[i] = written_paths[--nwritten_paths];
      return;
    }
  }
}
static void io_mark_written(const char *path) {
  for (int i = 0; i < nwritten_paths; i++)
    if (!strcmp(written_paths[i], path)) return;
  if (nwritten_paths < 256) {
    size_t n = strlen(path) + 1;
    char *copy = mou_alloc(n);
    memcpy(copy, path, n);
    written_paths[nwritten_paths++] = copy;
  }
}
static MouResult io_append_path(const char *path, MouStr text) {
  FILE *f = fopen(path, "ab");
  if (!f) {
    char msg[512];
    snprintf(msg, sizeof msg, "cannot open '%s' for appending", path);
    return mou_err_result("E_IO_002", msg);
  }
  io_mark_written(path);
  if (text.len > 0 &&
      fwrite(text.data, 1, (size_t)text.len, f) != (size_t)text.len) {
    fclose(f);
    return mou_err_result("E_IO_002", "append failed");
  }
  fclose(f);
  return mou_result_ok(mou_box_unit(0));
}
MouResult mou_cap_io_append(MouCap cap, MouStr text) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write"))
    return cap_kind_err(cap, "io.write");
  return io_append_path(cap.scope, text);
}
MouResult mou_cap_io_remove(MouCap cap) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write"))
    return cap_kind_err(cap, "io.write");
  if (unlink(cap.scope) != 0 && rmdir(cap.scope) != 0) {
    char msg[512];
    snprintf(msg, sizeof msg, "cannot remove '%s': %s", cap.scope,
             strerror(errno));
    return mou_err_result("E_IO_002", msg);
  }
  io_forget_written(cap.scope);
  return mou_result_ok(mou_box_unit(0));
}
MouResult mou_cap_io_write_dir_append(MouCap cap, MouStr path,
                                      MouStr text) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined)
    return cap_path_escape_err("io.write_dir", cap.scope, path);
  return io_append_path(joined, text);
}
MouResult mou_cap_io_write_dir_rename(MouCap cap, MouStr from,
                                      MouStr to) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char *src = io_dir_join(cap.scope, from, 1);
  if (!src)
    return cap_path_escape_err("io.write_dir", cap.scope, from);
  char *dst = io_dir_join(cap.scope, to, 1);
  if (!dst)
    return cap_path_escape_err("io.write_dir", cap.scope, to);
  if (rename(src, dst) != 0) {
    char msg[1024];
    snprintf(msg, sizeof msg, "cannot rename '%s' to '%s': %s", src,
             dst, strerror(errno));
    return mou_err_result("E_IO_002", msg);
  }
  io_forget_written(src);
  io_forget_written(dst);
  return mou_result_ok(mou_box_unit(0));
}
MouResult mou_cap_io_write_dir_remove(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined)
    return cap_path_escape_err("io.write_dir", cap.scope, path);
  if (unlink(joined) != 0 && rmdir(joined) != 0) {
    char msg[1024];
    snprintf(msg, sizeof msg, "cannot remove '%s': %s", joined,
             strerror(errno));
    return mou_err_result("E_IO_002", msg);
  }
  io_forget_written(joined);
  return mou_result_ok(mou_box_unit(0));
}
/* stat size (bytes) and mtime (epoch seconds): same metadata class
   as stat kind -- existence/size/time only, never contents */
static MouResult io_stat_field(MouCap cap, MouStr path, int which) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return cap_kind_err(cap, "io.read_dir");
  char *joined = io_dir_meta_join(cap.scope, path);
  if (!joined)
    return cap_path_escape_err("io.read_dir", cap.scope, path);
  struct stat st;
  if (stat(joined, &st) != 0) {
    char msg[512];
    snprintf(msg, sizeof msg, "cannot stat '%s'", joined);
    return mou_err_result("E_IO_002", msg);
  }
  int64_t v = which == 0 ? (int64_t)st.st_size
                         : (int64_t)st.st_mtime;
  return mou_result_ok(mou_box_int(v));
}
MouResult mou_cap_io_read_dir_stat_size(MouCap cap, MouStr path) {
  return io_stat_field(cap, path, 0);
}
MouResult mou_cap_io_read_dir_stat_mtime(MouCap cap, MouStr path) {
  return io_stat_field(cap, path, 1);
}

/* M6 sys capability: exit/env/cwd/exe_dir under one declared cap and
   the sys effect. exit never returns (a CLI tool must be able to exit
   1/2 silently after printing its own diagnostics; returning Err
   prints JSON and panics exit 3, neither fits). */
static void sys_cap_check(MouCap cap) {
  effect_charge_or_panic("sys");
  if (!cap_kind_ok(cap, "sys")) mou_panic_expected("E_CAP_001", "capability kind mismatch: attempted sys operation on a different capability kind", cap.scope ? cap.scope : "");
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
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "sys"))
    return cap_kind_err(cap, "sys");
  char buf[PATH_MAX];
  if (!getcwd(buf, sizeof buf))
    return mou_err_result("E_IO_002", "cannot determine working directory");
  return mou_result_ok(mou_box_str(str_from_buf(buf)));
}
MouResult mou_cap_sys_exe_dir(MouCap cap) {
  const char *lim = effect_charge("sys");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "sys"))
    return cap_kind_err(cap, "sys");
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
  if (!cap_kind_ok(cap, "clock")) mou_panic_expected("E_CAP_001", "capability kind mismatch: attempted clock operation on a different capability kind", cap.scope ? cap.scope : "");
  return (int64_t)time(NULL);
}
int64_t mou_cap_rand_int(MouCap cap, int64_t max) {
  effect_charge_or_panic("rand");
  if (!cap_kind_ok(cap, "rand")) mou_panic_expected("E_CAP_001", "capability kind mismatch: attempted rand operation on a different capability kind", cap.scope ? cap.scope : "");
  if (max <= 0) return 0;
  static int seeded;
  if (!seeded) { srand((unsigned)(now_ms() ^ getpid())); seeded = 1; }
  return rand() % max;
}

/* net.get via system curl; scope is the single allowed host.
   M8 DNS-rebinding hardening: a hostname scope is resolved here,
   every returned address is checked against private/loopback/
   link-local/reserved ranges, and curl is pinned to one validated
   address with --resolve (so curl never re-resolves: no TOCTOU
   window). An IP-literal scope is explicit -- including a private
   or loopback literal for local testing -- and connects directly.
   --noproxy "*" keeps proxy environment variables from bypassing
   the pin. Redirects are not followed. Remaining boundary: only
   the first validated address is pinned (no happy-eyeballs
   fallback), and TLS still validates against the hostname. */
static int ip_is_private(const struct sockaddr *sa) {
  if (sa->sa_family == AF_INET) {
    uint32_t a = ntohl(((const struct sockaddr_in *)sa)->sin_addr.s_addr);
    uint32_t o1 = a >> 24, o2 = (a >> 16) & 255;
    if (o1 == 0 || o1 == 10 || o1 == 127) return 1;
    if (o1 == 172 && o2 >= 16 && o2 <= 31) return 1;
    if (o1 == 192 && o2 == 168) return 1;
    if (o1 == 169 && o2 == 254) return 1;      /* link-local */
    if (o1 == 100 && o2 >= 64 && o2 <= 127) return 1; /* CGNAT */
    if (o1 == 192 && o2 == 0) return 1;        /* IETF special */
    if (o1 == 198 && (o2 == 18 || o2 == 19)) return 1; /* benchmarking */
    if (o1 >= 224) return 1;                   /* multicast/reserved */
    return 0;
  }
  if (sa->sa_family == AF_INET6) {
    const unsigned char *b =
      ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
    static const unsigned char loopback[16] =
      {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
    static const unsigned char unspecified[16] = {0};
    if (!memcmp(b, loopback, 16) || !memcmp(b, unspecified, 16)) return 1;
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return 1; /* fe80::/10 */
    if ((b[0] & 0xfe) == 0xfc) return 1;                 /* fc00::/7 */
    if (b[0] == 0xff) return 1;                          /* multicast */
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8)
      return 1;                                          /* documentation */
    /* IPv4-mapped ::ffff:a.b.c.d: judge by the embedded IPv4 */
    static const unsigned char mapped[12] =
      {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
    if (!memcmp(b, mapped, 12)) {
      struct sockaddr_in v4;
      memset(&v4, 0, sizeof v4);
      v4.sin_family = AF_INET;
      memcpy(&v4.sin_addr, b + 12, 4);
      return ip_is_private((const struct sockaddr *)&v4);
    }
    return 0;
  }
  return 1; /* unknown family: refuse */
}
/* parse scheme://host[:port]/... ; host_out/port_out filled.
   Returns 1 on a well-formed http/https URL. */
static int url_parse_host(MouStr url, char *host_out, size_t host_cap,
                          int *port_out, int *is_https) {
  char buf[2048];
  if (url.len >= (int64_t)sizeof buf) return 0;
  memcpy(buf, url.data, (size_t)url.len); buf[url.len] = 0;
  const char *p = strstr(buf, "://");
  if (!p) return 0;
  size_t slen = (size_t)(p - buf);
  if (slen == 4 && !strncmp(buf, "http", 4)) *is_https = 0;
  else if (slen == 5 && !strncmp(buf, "https", 5)) *is_https = 1;
  else return 0;
  p += 3;
  const char *auth_end = p;
  while (*auth_end && *auth_end != '/' && *auth_end != '?' &&
         *auth_end != '#') {
    if (*auth_end == '@') return 0; /* userinfo: reject explicitly */
    auth_end++;
  }
  *port_out = *is_https ? 443 : 80;
  const char *host_end;
  if (p[0] == '[') { /* IPv6 literal */
    const char *close = strchr(p, ']');
    if (!close || close > auth_end) return 0;
    host_end = close;
    p++;
    if (close + 1 < auth_end) {
      if (close[1] != ':') return 0;
      char *endp = NULL;
      long port = strtol(close + 2, &endp, 10);
      if (endp != auth_end || port < 1 || port > 65535) return 0;
      *port_out = (int)port;
    }
  } else {
    host_end = p;
    while (host_end < auth_end && *host_end != ':') host_end++;
    if (host_end < auth_end) {
      char *endp = NULL;
      long port = strtol(host_end + 1, &endp, 10);
      if (endp != auth_end || port < 1 || port > 65535) return 0;
      *port_out = (int)port;
    }
  }
  size_t hlen = (size_t)(host_end - p);
  if (hlen == 0 || hlen >= host_cap) return 0;
  memcpy(host_out, p, hlen);
  host_out[hlen] = 0;
  return 1;
}

/* generality round 2 net: request(method, url, body, headers) with
   POST/PUT/... bodies, request headers, redirect following (max 5)
   and response headers visible as Response.headers (raw header
   block text). net.get keeps its original no-redirect semantics.
   Hardening is unchanged and re-applied on every redirect hop:
   scheme http/https only, userinfo rejected, host must be inside
   the declared scope (exact host, or a "*.example.com" wildcard
   scope matching subdomains only -- never the bare suffix),
   hostname scopes are DNS-checked against private/reserved ranges
   and pinned with curl --resolve, --noproxy "*" always. A redirect
   to a host outside the scope is E_CAP_001 and is not followed.
   Request headers are validated: "Name: value" lines, no CR/LF/NUL
   injection, and Host/Content-Length/Transfer-Encoding are refused
   (they would let a caller lie about the pinned connection).
   301/302/303 rewrite to GET with no body (except HEAD stays
   HEAD); 307/308 preserve method and body. net_bytes counts every
   hop's body; @limit charges once per request call. */
static int net_host_in_scope(const char *scope, const char *host) {
  if (!strcmp(scope, host)) return 1;
  if (scope[0] == '*' && scope[1] == '.' && scope[2]) {
    const char *suffix = scope + 1; /* ".example.com" */
    size_t hl = strlen(host), sl = strlen(suffix);
    if (hl <= sl) return 0;
    if (strcmp(host + hl - sl, suffix)) return 0;
    /* subdomain part: nonempty labels, no leading/trailing dot */
    size_t sub = hl - sl;
    if (host[0] == '.' || host[sub - 1] == '.') return 0;
    for (size_t i = 0; i < sub; i++) {
      unsigned char c = (unsigned char)host[i];
      if (!isalnum(c) && c != '-' && c != '.') return 0;
      if (c == '.' && host[i + 1] == '.') return 0;
    }
    return 1;
  }
  return 0;
}
static int net_token_ok(MouStr s, int64_t max_len) {
  if (s.len == 0 || s.len > max_len) return 0;
  for (int64_t i = 0; i < s.len; i++) {
    unsigned char c = (unsigned char)s.data[i];
    if (!isalnum(c) && !strchr("!#$%&'*+-.^_`|~", c)) return 0;
  }
  return 1;
}
static MouResult net_validate_request(MouStr method, MouList headers) {
  if (!net_token_ok(method, 16))
    return mou_err_result("E_NET_001",
                          "net.request: invalid HTTP method token");
  if (headers.len > 64)
    return mou_err_result("E_NET_001",
                          "net.request: more than 64 request headers");
  for (int64_t i = 0; i < headers.len; i++) {
    MouVal v = headers.items[i];
    if (v.tag != MOU_TAG_STR)
      return mou_err_result("E_NET_001",
                            "net.request: header is not a Str");
    MouStr h = v.s;
    int64_t colon = mou_str_find(h, mou_str_lit(":", 1), 0);
    if (colon <= 0 || h.len > 8192)
      return mou_err_result(
          "E_NET_001",
          "net.request: header must be 'Name: value' (max 8KiB)");
    MouStr name = mou_str_slice(h, 0, colon);
    if (!net_token_ok(name, 128))
      return mou_err_result("E_NET_001",
                            "net.request: invalid header name");
    for (int64_t j = 0; j < h.len; j++) {
      unsigned char c = (unsigned char)h.data[j];
      if (c == '\r' || c == '\n' || c == 0)
        return mou_err_result(
            "E_NET_001",
            "net.request: header contains CR/LF/NUL (injection)");
    }
    MouStr lname = mou_str_lower(name);
    if (mou_str_eq(lname, mou_str_lit("host", 4)) ||
        mou_str_eq(lname, mou_str_lit("content-length", 14)) ||
        mou_str_eq(lname, mou_str_lit("transfer-encoding", 17)))
      return mou_err_result(
          "E_NET_001",
          "net.request: Host/Content-Length/Transfer-Encoding "
          "headers are managed by the runtime and cannot be set");
  }
  return mou_result_ok(mou_box_unit(0));
}
/* resolve a redirect Location against the current URL into buf;
   returns 1 on success (http/https absolute result), 0 when the
   Location is unresolvable, -1 when it carries a non-http(s)
   scheme (file:, ftp:, ...) -- that is a scope escape attempt,
   refused as E_CAP_001 by the caller, never mangled into a
   relative path on the current host (round-3 probe finding) */
static int net_resolve_redirect(const char *cur_url, MouStr loc,
                                char *buf, size_t buf_cap) {
  if (loc.len == 0 || loc.len >= 2048) return 0;
  char locbuf[2048];
  memcpy(locbuf, loc.data, (size_t)loc.len);
  locbuf[loc.len] = 0;
  for (int64_t i = 0; i < loc.len; i++) {
    unsigned char c = (unsigned char)locbuf[i];
    if (c <= ' ' || c == 0x7f) return 0;
  }
  if (!strncmp(locbuf, "http://", 7) || !strncmp(locbuf, "https://", 8)) {
    if (strlen(locbuf) >= buf_cap) return 0;
    strcpy(buf, locbuf);
    return 1;
  }
  /* any other scheme (ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":")
     before any '/', '?' or '#' is a non-http(s) redirect target */
  if (isalpha((unsigned char)locbuf[0])) {
    for (int64_t i = 1; i < loc.len; i++) {
      unsigned char c = (unsigned char)locbuf[i];
      if (c == ':') return -1;
      if (!isalnum(c) && c != '+' && c != '-' && c != '.') break;
    }
  }
  const char *scheme_end = strstr(cur_url, "://");
  if (!scheme_end) return 0;
  size_t scheme_len = (size_t)(scheme_end - cur_url);
  const char *auth = scheme_end + 3;
  const char *path = strchr(auth, '/');
  size_t auth_len = path ? (size_t)(path - auth) : strlen(auth);
  if (locbuf[0] == '/' && locbuf[1] == '/') {
    /* scheme-relative: new authority, scope re-checked by caller */
    if (scheme_len + 1 + strlen(locbuf) >= buf_cap) return 0;
    memcpy(buf, cur_url, scheme_len);
    buf[scheme_len] = ':';
    strcpy(buf + scheme_len + 1, locbuf);
    return 1;
  }
  if (locbuf[0] == '/') {
    if (scheme_len + 3 + auth_len + strlen(locbuf) >= buf_cap) return 0;
    memcpy(buf, cur_url, scheme_len + 3 + auth_len);
    strcpy(buf + scheme_len + 3 + auth_len, locbuf);
    return 1;
  }
  /* relative to the current path's directory */
  const char *last_slash = path ? strrchr(path, '/') : NULL;
  size_t dir_len = last_slash ? (size_t)(last_slash - cur_url) + 1
                              : strlen(cur_url) + 1;
  if (dir_len + strlen(locbuf) >= buf_cap) return 0;
  if (last_slash) {
    memcpy(buf, cur_url, dir_len);
    strcpy(buf + dir_len, locbuf);
  } else {
    size_t cl = strlen(cur_url);
    if (cl + 1 + strlen(locbuf) >= buf_cap) return 0;
    memcpy(buf, cur_url, cl);
    buf[cl] = '/';
    strcpy(buf + cl + 1, locbuf);
  }
  return 1;
}
/* one HTTP exchange; fills resp (body/status/headers). Scope, DNS
   and budget checks happen here, per hop. */
static MouResult net_exchange(MouCap cap, MouStr method, const char *url,
                              MouStr body, MouList headers,
                              MouResponse *resp) {
  MouStr url_str = {url, (int64_t)strlen(url)};
  char host[512];
  int port = 80, is_https = 0;
  if (!url_parse_host(url_str, host, sizeof host, &port, &is_https)) {
    char msg[1024];
    snprintf(msg, sizeof msg,
             "url '%s' is not an allowed http/https URL for net "
             "scope '%s' (scheme, userinfo, host or port invalid)",
             url, cap.scope);
    return mou_err_result_expected("E_CAP_001", msg, cap.scope);
  }
  if (!net_host_in_scope(cap.scope, host)) {
    char msg[1024];
    snprintf(msg, sizeof msg,
             "host '%s' is not in capability scope '%s' "
             "(attempted url '%s')",
             host, cap.scope, url);
    return mou_err_result_expected("E_CAP_001", msg, cap.scope);
  }
  char resolve_arg[1024];
  resolve_arg[0] = 0;
  unsigned char ipbuf[16];
  int is_ip_literal = inet_pton(AF_INET, host, ipbuf) == 1 ||
                      inet_pton(AF_INET6, host, ipbuf) == 1;
  if (!is_ip_literal) {
    char portstr[16];
    snprintf(portstr, sizeof portstr, "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res) {
      char msg[640];
      snprintf(msg, sizeof msg, "cannot resolve host '%s'", host);
      if (res) freeaddrinfo(res);
      return mou_err_result("E_NET_001", msg);
    }
    char pinned[INET6_ADDRSTRLEN] = "";
    int pinned_v6 = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
      char ipstr[INET6_ADDRSTRLEN] = "?";
      if (ai->ai_family == AF_INET)
        inet_ntop(AF_INET,
                  &((struct sockaddr_in *)ai->ai_addr)->sin_addr,
                  ipstr, sizeof ipstr);
      else if (ai->ai_family == AF_INET6)
        inet_ntop(AF_INET6,
                  &((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr,
                  ipstr, sizeof ipstr);
      if (ip_is_private(ai->ai_addr)) {
        char msg[1024];
        snprintf(msg, sizeof msg,
                 "host '%s' resolves to private/reserved address "
                 "%s; refusing (DNS rebinding guard; declare the IP "
                 "literal itself in caps to allow a local service)",
                 host, ipstr);
        freeaddrinfo(res);
        return mou_err_result_expected("E_CAP_001", msg, cap.scope);
      }
      if (!pinned[0]) {
        snprintf(pinned, sizeof pinned, "%s", ipstr);
        pinned_v6 = ai->ai_family == AF_INET6;
      }
    }
    freeaddrinfo(res);
    if (pinned_v6)
      snprintf(resolve_arg, sizeof resolve_arg, "%s:%d:[%s]",
               host, port, pinned);
    else
      snprintf(resolve_arg, sizeof resolve_arg, "%s:%d:%s",
               host, port, pinned);
  }
  /* build curl argv: headers as -H args (validated, no shell),
     body on stdin via --data-binary @- */
  char method_buf[32];
  snprintf(method_buf, sizeof method_buf, "%.*s", (int)method.len,
           method.data);
  int is_head = !strcmp(method_buf, "HEAD");
  char *header_args[64];
  for (int64_t i = 0; i < headers.len; i++) {
    MouStr h = headers.items[i].s;
    header_args[i] = mou_alloc((size_t)h.len + 1);
    memcpy(header_args[i], h.data, (size_t)h.len);
  }
  signal(SIGPIPE, SIG_IGN); /* body write to a closed pipe is EPIPE */
  int out_pipe[2], in_pipe[2];
  if (pipe(out_pipe) != 0 || pipe(in_pipe) != 0)
    return mou_err_result("E_NET_001", "pipe failed");
  pid_t pid = fork();
  if (pid < 0) return mou_err_result("E_NET_001", "fork failed");
  if (pid == 0) {
    dup2(in_pipe[0], STDIN_FILENO);
    dup2(out_pipe[1], STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, STDERR_FILENO);
    close(out_pipe[0]); close(out_pipe[1]);
    close(in_pipe[0]); close(in_pipe[1]);
    char *argv[160];
    int ai = 0;
    argv[ai++] = "curl";
    argv[ai++] = "-q";
    argv[ai++] = "-sS";
    argv[ai++] = "--max-time";
    argv[ai++] = "10";
    argv[ai++] = "--proto";
    argv[ai++] = "=http,https";
    argv[ai++] = "--proto-redir";
    argv[ai++] = "=http,https";
    argv[ai++] = "--noproxy";
    argv[ai++] = "*";
    if (!is_head) {
      argv[ai++] = "-D";
      argv[ai++] = "-";
    }
    argv[ai++] = "-H";
    argv[ai++] = "Expect:";
    if (resolve_arg[0]) {
      argv[ai++] = "--resolve";
      argv[ai++] = resolve_arg;
    }
    for (int64_t i = 0; i < headers.len; i++) {
      argv[ai++] = "-H";
      argv[ai++] = header_args[i];
    }
    if (is_head) {
      argv[ai++] = "--head";
    } else {
      argv[ai++] = "--request";
      argv[ai++] = method_buf;
      if (body.len > 0 || strcmp(method_buf, "GET")) {
        argv[ai++] = "--data-binary";
        argv[ai++] = "@-";
      }
    }
    argv[ai++] = "--";
    argv[ai++] = (char *)url;
    argv[ai] = NULL;
    execvp("curl", argv);
    _exit(127);
  }
  close(out_pipe[1]);
  close(in_pipe[0]);
  /* interleave body write and response read with poll so a large
     body cannot deadlock against a large response */
  size_t capb = 16384, len = 0;
  char *buf = mou_alloc(capb);
  int64_t body_sent = 0;
  int write_open = 1, read_open = 1;
  if (is_head || (body.len == 0 && !strcmp(method_buf, "GET"))) {
    close(in_pipe[1]);
    write_open = 0;
  }
  fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
  fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
  int budget_blown = 0;
  while (read_open || write_open) {
    struct pollfd pf[2];
    pf[0].fd = read_open ? out_pipe[0] : -1;
    pf[0].events = POLLIN;
    pf[0].revents = 0;
    pf[1].fd = write_open ? in_pipe[1] : -1;
    pf[1].events = POLLOUT;
    pf[1].revents = 0;
    if (poll(pf, 2, 1000) < 0 && errno != EINTR) break;
    if (write_open && (pf[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
      ssize_t put = write(in_pipe[1], body.data + body_sent,
                          (size_t)(body.len - body_sent));
      if (put > 0) body_sent += put;
      if (put < 0 && errno != EAGAIN && errno != EINTR) {
        close(in_pipe[1]);
        write_open = 0;
      } else if (body_sent >= body.len) {
        close(in_pipe[1]);
        write_open = 0;
      }
    }
    if (read_open && (pf[0].revents & (POLLIN | POLLERR | POLLHUP))) {
      if (len + 4096 + 1 > capb) {
        size_t oldcap = capb;
        capb *= 2;
        char *nb = mou_alloc(capb);
        memcpy(nb, buf, len);
        mou_scratch_free(buf, oldcap);
        buf = nb;
      }
      ssize_t got = read(out_pipe[0], buf + len, 4096);
      if (got > 0) {
        len += (size_t)got;
        mou_budget_checkpoint();
        /* headers ride in the same stream; allow 64KiB of slack
           before the body certainly exceeds the budget */
        if (mou_budget.net_bytes_limit >= 0 &&
            mou_budget.net_bytes_used + (int64_t)len >
              mou_budget.net_bytes_limit + 65536) {
          budget_blown = 1;
          kill(pid, SIGKILL);
          break;
        }
      } else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
        read_open = 0;
      }
    }
  }
  if (write_open) close(in_pipe[1]);
  close(out_pipe[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  buf[len] = 0;
  if (budget_blown) {
    char msg[256], exp[64];
    snprintf(msg, sizeof msg,
             "net budget exceeded: net_bytes limit %lld, used %lld",
             (long long)mou_budget.net_bytes_limit,
             (long long)(mou_budget.net_bytes_used + (int64_t)len));
    snprintf(exp, sizeof exp, "net_bytes <= %lld",
             (long long)mou_budget.net_bytes_limit);
    return mou_err_result_expected("E_BUDGET", msg, exp);
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    char msg[256];
    snprintf(msg, sizeof msg, "curl failed (exit %d); is curl installed?",
             WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return mou_err_result("E_NET_001", msg);
  }
  /* split header block(s) from body: -D - emits one block per
     response, 1xx blocks precede the final one */
  size_t pos = 0;
  int64_t http_status = 0;
  size_t hdr_start = 0, hdr_end = 0;
  for (;;) {
    size_t block_end = pos;
    int found = 0;
    while (block_end + 1 < len) {
      if (buf[block_end] == '\n' &&
          (buf[block_end + 1] == '\n' ||
           (buf[block_end + 1] == '\r' && block_end + 2 < len &&
            buf[block_end + 2] == '\n'))) {
        found = 1;
        break;
      }
      block_end++;
    }
    if (!found)
      return mou_err_result("E_NET_001",
                            "malformed HTTP response (no header block)");
    /* status line: HTTP/x.y NNN ... */
    const char *sp = strchr(buf + pos, ' ');
    http_status = sp ? strtoll(sp + 1, NULL, 10) : 0;
    hdr_start = pos;
    hdr_end = block_end;
    size_t next = block_end + (buf[block_end + 1] == '\r' ? 3 : 2);
    if (http_status >= 100 && http_status < 200 && http_status != 101) {
      pos = next;
      continue;
    }
    pos = next;
    break;
  }
  size_t body_len = len - pos;
  mou_budget.net_bytes_used += (int64_t)body_len;
  if (mou_budget.net_bytes_limit >= 0 &&
      mou_budget.net_bytes_used > mou_budget.net_bytes_limit) {
    char msg[256], exp[64];
    snprintf(msg, sizeof msg,
             "net budget exceeded: net_bytes limit %lld, used %lld",
             (long long)mou_budget.net_bytes_limit,
             (long long)mou_budget.net_bytes_used);
    snprintf(exp, sizeof exp, "net_bytes <= %lld",
             (long long)mou_budget.net_bytes_limit);
    return mou_err_result_expected("E_BUDGET", msg, exp);
  }
  char *headers_copy = mou_alloc(hdr_end - hdr_start + 1);
  memcpy(headers_copy, buf + hdr_start, hdr_end - hdr_start);
  resp->body.data = buf + pos;
  resp->body.len = (int64_t)body_len;
  resp->status = http_status;
  resp->headers = headers_copy;
  return mou_result_ok(mou_box_unit(0));
}
static MouStr net_header_value(const char *headers, const char *name) {
  size_t name_len = strlen(name);
  const char *p = headers;
  while (*p) {
    const char *eol = strchr(p, '\n');
    size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
    if (line_len > name_len && p[name_len] == ':' &&
        !strncasecmp(p, name, name_len)) {
      const char *v = p + name_len + 1;
      size_t vlen = line_len - name_len - 1;
      while (vlen && (*v == ' ' || *v == '\t')) { v++; vlen--; }
      while (vlen && (v[vlen - 1] == '\r' || v[vlen - 1] == ' ' ||
                      v[vlen - 1] == '\t'))
        vlen--;
      MouStr r = {v, (int64_t)vlen};
      return r;
    }
    if (!eol) break;
    p = eol + 1;
  }
  MouStr empty = {"", 0};
  return empty;
}
MouResult mou_cap_net_request(MouCap cap, MouStr method, MouStr url,
                              MouStr body, MouList headers) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "net"))
    return cap_kind_err(cap, "net");
  MouResult valid = net_validate_request(method, headers);
  if (!valid.ok) return valid;
  if (url.len >= 2048)
    return mou_err_result_expected(
        "E_CAP_001", "url too long for net scope", cap.scope);
  char cur_url[2048];
  memcpy(cur_url, url.data, (size_t)url.len);
  cur_url[url.len] = 0;
  MouStr cur_method = method;
  MouStr cur_body = body;
  for (int hop = 0; hop <= 5; hop++) {
    MouResponse resp;
    memset(&resp, 0, sizeof resp);
    MouResult r = net_exchange(cap, cur_method, cur_url, cur_body,
                               headers, &resp);
    if (!r.ok) return r;
    int is_redirect = resp.status == 301 || resp.status == 302 ||
                      resp.status == 303 || resp.status == 307 ||
                      resp.status == 308;
    if (!is_redirect)
      return mou_result_ok(mou_box_response(resp));
    MouStr loc = net_header_value(resp.headers, "location");
    if (loc.len == 0)
      return mou_result_ok(mou_box_response(resp));
    if (hop == 5)
      return mou_err_result("E_NET_001",
                            "net.request: too many redirects "
                            "(more than 5)");
    char next_url[2048];
    int resolved = net_resolve_redirect(cur_url, loc, next_url,
                                        sizeof next_url);
    if (resolved < 0) {
      char msg[1024];
      snprintf(msg, sizeof msg,
               "redirect Location '%.*s' is not an http/https URL; "
               "refusing to follow it out of net scope '%s'",
               (int)(loc.len < 200 ? loc.len : 200), loc.data,
               cap.scope);
      return mou_err_result_expected("E_CAP_001", msg, cap.scope);
    }
    if (!resolved)
      return mou_err_result("E_NET_001",
                            "net.request: unresolvable redirect Location");
    strcpy(cur_url, next_url);
    if (resp.status == 301 || resp.status == 302 ||
        resp.status == 303) {
      if (!(cur_method.len == 4 && !memcmp(cur_method.data, "HEAD", 4))) {
        cur_method = mou_str_lit("GET", 3);
        cur_body = mou_str_lit("", 0);
      }
    }
  }
  return mou_err_result("E_NET_001", "net.request: too many redirects");
}
MouResult mou_cap_net_get(MouCap cap, MouStr url) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "net"))
    return cap_kind_err(cap, "net");
  if (url.len >= 2048)
    return mou_err_result_expected(
        "E_CAP_001", "url too long for net scope", cap.scope);
  char urlbuf[2048];
  memcpy(urlbuf, url.data, (size_t)url.len);
  urlbuf[url.len] = 0;
  MouResponse resp;
  memset(&resp, 0, sizeof resp);
  MouResult r = net_exchange(cap, mou_str_lit("GET", 3), urlbuf,
                             mou_str_lit("", 0), mou_list_new(), &resp);
  if (!r.ok) return r;
  return mou_result_ok(mou_box_response(resp));
}

/* generality round 2: capability narrowing. A declared scope is
   the audit ceiling; narrow(value) -- typically fed from args/env --
   returns a capability confined to a sub-scope, or E_CAP_001 if
   the value would widen it. The narrowed scope is computed by the
   runtime (normalized join for io dirs, validated host for net),
   never the raw caller string, and every later operation still
   re-checks containment against the narrowed scope. Narrowing
   charges the capability's effect like any other operation.
   io dirs narrow to a subdirectory ("." keeps the scope);
   net narrows an exact or "*.example.com" wildcard scope to one
   host inside it; single-file io and proc scopes have no
   substructure, so only the identical value narrows. */
static MouResult narrow_err(MouCap cap, MouStr value) {
  char msg[1024];
  snprintf(msg, sizeof msg,
           "cannot narrow %s scope '%s' to '%.*s': not inside the "
           "declared scope (narrowing can only shrink a capability)",
           cap.kind, cap.scope,
           (int)(value.len < 200 ? value.len : 200), value.data);
  return mou_err_result_expected("E_CAP_001", msg, cap.scope);
}
MouResult mou_cap_narrow(MouCap cap, MouStr value) {
  const char *effect = NULL;
  if (!strcmp(cap.kind, "net")) effect = "net";
  else if (!strcmp(cap.kind, "io.read") ||
           !strcmp(cap.kind, "io.read_dir")) effect = "io.read";
  else if (!strcmp(cap.kind, "io.write") ||
           !strcmp(cap.kind, "io.write_dir")) effect = "io.write";
  else if (!strcmp(cap.kind, "proc")) effect = "proc";
  if (!effect) {
    char msg[512];
    snprintf(msg, sizeof msg,
             "capability kind '%s' has no scope to narrow", cap.kind);
    return mou_err_result_expected("E_CAP_001", msg,
                                   cap.scope ? cap.scope : "");
  }
  const char *lim = effect_charge(effect);
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!strcmp(cap.kind, "io.read_dir") ||
      !strcmp(cap.kind, "io.write_dir")) {
    if (value.len == 1 && value.data[0] == '.')
      return mou_result_ok(mou_box_cap(cap));
    int for_write = !strcmp(cap.kind, "io.write_dir");
    char *joined = io_dir_join(cap.scope, value, for_write);
    if (!joined) return narrow_err(cap, value);
    /* a symlinked subdirectory must not smuggle the narrowed scope
       outside the declared one (write joins only check parents) */
    char scope_real[PATH_MAX], joined_real[PATH_MAX];
    if (realpath(cap.scope, scope_real) &&
        realpath(joined, joined_real)) {
      size_t dl = strlen(scope_real);
      int inside = !strcmp(joined_real, scope_real) ||
        (strncmp(joined_real, scope_real, dl) == 0 &&
         (dl == 1 || joined_real[dl] == '/'));
      if (!inside) return narrow_err(cap, value);
    }
    MouCap narrowed = {cap.kind, joined};
    return mou_result_ok(mou_box_cap(narrowed));
  }
  if (!strcmp(cap.kind, "net")) {
    if (value.len == 0 || value.len >= 512) return narrow_err(cap, value);
    char host[512];
    memcpy(host, value.data, (size_t)value.len);
    host[value.len] = 0;
    for (int64_t i = 0; i < value.len; i++) {
      unsigned char c = (unsigned char)host[i];
      if (!isalnum(c) && c != '-' && c != '.' && c != ':' &&
          c != '[' && c != ']')
        return narrow_err(cap, value);
    }
    if (!net_host_in_scope(cap.scope, host))
      return narrow_err(cap, value);
    char *copy = mou_alloc((size_t)value.len + 1);
    memcpy(copy, host, (size_t)value.len + 1);
    MouCap narrowed = {cap.kind, copy};
    return mou_result_ok(mou_box_cap(narrowed));
  }
  /* io.read / io.write / proc: identical value only */
  if ((int64_t)strlen(cap.scope) != value.len ||
      memcmp(cap.scope, value.data, (size_t)value.len))
    return narrow_err(cap, value);
  return mou_result_ok(mou_box_cap(cap));
}
MouStr mou_str_from_cstr(const char *s) {
  if (!s) return mou_str_lit("", 0);
  MouStr r = {s, (int64_t)strlen(s)};
  return r;
}

/* ---------- args capability ---------- */
void mou_args_init(int argc, char **argv) {
  mou_argc = argc;
  mou_argv = argv;
}
MouList mou_cap_args_list(MouCap cap) {
  effect_charge_or_panic("args");
  if (!cap_kind_ok(cap, "args"))
    mou_panic_expected("E_CAP_001", "capability kind mismatch: attempted args operation on a different capability kind", cap.scope ? cap.scope : "");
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
    mou_scratch_free(b->buf, b->cap);
    b->buf = nb;
    b->cap = ncap;
  }
  memcpy(b->buf + b->len, data, n);
  b->len += n;
  b->buf[b->len] = 0;
  return 1;
}

/* SIGCHLD self-pipe (round 3): the proc poll loop must wake the
   moment the child exits, not on a timer slice -- a fixed 50 ms
   slice cost ~100 ms per proc.run (and per mouc build, which runs
   as/ld through proc). The handler only writes a byte; it never
   reaps, so blocking waitpid users (net curl) are unaffected.
   Installed lazily on first proc.run; exec resets it in children. */
static int proc_sigchld_pipe[2] = {-1, -1};
static void proc_sigchld_handler(int sig) {
  (void)sig;
  if (proc_sigchld_pipe[1] >= 0) {
    ssize_t w = write(proc_sigchld_pipe[1], "x", 1);
    (void)w;
  }
}
static int proc_sigchld_fd(void) {
  if (proc_sigchld_pipe[0] < 0) {
    if (pipe2(proc_sigchld_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
      proc_sigchld_pipe[0] = proc_sigchld_pipe[1] = -1;
      return -1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = proc_sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
  }
  /* drain stale notifications from earlier children */
  char buf[64];
  while (read(proc_sigchld_pipe[0], buf, sizeof buf) > 0) { }
  return proc_sigchld_pipe[0];
}

MouResult mou_cap_proc_run(MouCap cap, MouList args) {
  const char *lim = effect_charge("proc");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "proc"))
    return cap_kind_err(cap, "proc");
  if (!proc_scope_ok(cap.scope)) {
    char msg[512];
    snprintf(msg, sizeof msg,
             "command '%s' is not an allowed proc scope "
             "(bare name or absolute path, no shell syntax)", cap.scope);
    return mou_err_result_expected("E_CAP_001", msg, cap.scope);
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

  int sigchld_fd = proc_sigchld_fd(); /* before fork: no lost wakeup */
  int out_pipe[2], err_pipe[2], exec_pipe[2];
  if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0 ||
      pipe2(exec_pipe, O_CLOEXEC) != 0)
    return mou_err_result("E_PROC_001", "pipe failed");
  pid_t pid = fork();
  if (pid < 0) return mou_err_result("E_PROC_001", "fork failed");
  if (pid == 0) {
    /* stdin is /dev/null, never the parent's stdin: inheriting it
       would hand the child ambient input authority (a terminal or
       pipe the capability never declared) and hang batch runs.
       Feeding data is proc.run_with's explicit stdin argument. */
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) dup2(devnull, STDIN_FILENO);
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
    /* reaped with every pipe at EOF: done -- do not poll once more
       on all -1 fds (that idle slice was the ~50 ms/call tax) */
    if (reaped && fds[0] < 0 && fds[1] < 0 && fds[2] < 0) break;
    struct pollfd pf[4];
    for (int i = 0; i < 3; i++) {
      pf[i].fd = fds[i];
      pf[i].events = POLLIN;
      pf[i].revents = 0;
    }
    pf[3].fd = reaped ? -1 : sigchld_fd;
    pf[3].events = POLLIN;
    pf[3].revents = 0;
    /* Wake on pipe data, child exit (SIGCHLD self-pipe), or the
       deadline; the 50 ms cap only bounds deadline-kill latency
       for a child that closed its stdio and keeps running. */
    int timeout = remain > 50 ? 50 : (remain > 0 ? (int)remain : 0);
    if (poll(pf, 4, timeout) < 0 && errno != EINTR) break;
    if (pf[3].revents & POLLIN) {
      char buf[64];
      while (read(sigchld_fd, buf, sizeof buf) > 0) { }
    }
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
            if (len + 2 > capb) { size_t oc = capb; capb *= 2; char *nb = mou_alloc(capb); memcpy(nb, buf, len); mou_scratch_free(buf, oc); buf = nb; }
            buf[len++] = tmp[i];
          }
          continue;
        }
        default: c = e; break;
      }
    }
    if (len + 2 > capb) { size_t oc = capb; capb *= 2; char *nb = mou_alloc(capb); memcpy(nb, buf, len); mou_scratch_free(buf, oc); buf = nb; }
    buf[len++] = c;
  }
  if (*v != '"') return json_type_err(key, "string (unterminated)");
  buf[len] = 0;
  MouStr s = {buf, (int64_t)len};
  return mou_result_ok(mou_box_str(s));
}


/* ---------- M8 JSON tree ----------
   json.parse(body) -> Result<Json, Err>: a real recursive-descent
   parser (objects, arrays, strings with \u escapes incl. surrogate
   pairs, numbers, true/false/null). Scalar Json values are plain
   MouVals (Int/Float/Bool/Str/Unit for null); object/array nodes
   are MOU_TAG_JSON pointing at MouJsonNode. Duplicate object keys:
   last wins (Python json semantics). Nesting deeper than 512 is
   Err E_JSON_002, never a stack overflow or silent truncation.
   The flat json.int/str/float/bool key lookups above are retained. */
typedef struct {
  int64_t kind; /* 1 object, 2 array */
  int64_t len;
  MouStr *keys; /* object only, insertion order */
  MouVal *vals;
} MouJsonNode;
typedef struct { MouStr body; int64_t pos; int depth; } JsonParser;
static void json_ws(JsonParser *p) {
  while (p->pos < p->body.len &&
         isspace((unsigned char)p->body.data[p->pos]))
    p->pos++;
}
static MouResult json_parse_value(JsonParser *p);
static int json_hex4(JsonParser *p, unsigned *out) {
  if (p->pos + 4 > p->body.len) return 0;
  unsigned cp = 0;
  for (int i = 0; i < 4; i++) {
    unsigned char c = (unsigned char)p->body.data[p->pos++];
    cp *= 16;
    if (c >= '0' && c <= '9') cp += (unsigned)(c - '0');
    else if (c >= 'a' && c <= 'f') cp += (unsigned)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') cp += (unsigned)(c - 'A' + 10);
    else return 0;
  }
  *out = cp;
  return 1;
}
static MouResult json_parse_string_raw(JsonParser *p, MouStr *out) {
  /* p at opening quote */
  p->pos++;
  size_t capb = 64, len = 0;
  char *buf = mou_alloc(capb);
  for (;;) {
    if (p->pos >= p->body.len)
      return mou_err_result("E_JSON_001", "json.parse: unterminated string");
    unsigned char c = (unsigned char)p->body.data[p->pos++];
    if (c == '"') break;
    char tmp[4];
    int tn = 0;
    if (c == '\\') {
      if (p->pos >= p->body.len)
        return mou_err_result("E_JSON_001", "json.parse: bad escape");
      char e = p->body.data[p->pos++];
      switch (e) {
        case '"': tmp[tn++] = '"'; break;
        case '\\': tmp[tn++] = '\\'; break;
        case '/': tmp[tn++] = '/'; break;
        case 'b': tmp[tn++] = '\b'; break;
        case 'f': tmp[tn++] = '\f'; break;
        case 'n': tmp[tn++] = '\n'; break;
        case 'r': tmp[tn++] = '\r'; break;
        case 't': tmp[tn++] = '\t'; break;
        case 'u': {
          unsigned cp;
          if (!json_hex4(p, &cp))
            return mou_err_result("E_JSON_001", "json.parse: bad \\u escape");
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            unsigned lo;
            if (p->pos + 2 <= p->body.len &&
                p->body.data[p->pos] == '\\' &&
                p->body.data[p->pos + 1] == 'u') {
              p->pos += 2;
              if (!json_hex4(p, &lo) || lo < 0xDC00 || lo > 0xDFFF)
                return mou_err_result("E_JSON_001",
                                      "json.parse: bad surrogate pair");
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else {
              return mou_err_result("E_JSON_001",
                                    "json.parse: lone surrogate");
            }
          }
          if (cp < 0x80) tmp[tn++] = (char)cp;
          else if (cp < 0x800) {
            tmp[tn++] = (char)(0xC0 | (cp >> 6));
            tmp[tn++] = (char)(0x80 | (cp & 0x3F));
          } else if (cp < 0x10000) {
            tmp[tn++] = (char)(0xE0 | (cp >> 12));
            tmp[tn++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[tn++] = (char)(0x80 | (cp & 0x3F));
          } else {
            tmp[tn++] = (char)(0xF0 | (cp >> 18));
            tmp[tn++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            tmp[tn++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[tn++] = (char)(0x80 | (cp & 0x3F));
          }
          break;
        }
        default:
          return mou_err_result("E_JSON_001", "json.parse: bad escape");
      }
    } else {
      if (c < 0x20)
        return mou_err_result("E_JSON_001",
                              "json.parse: control character in string");
      tmp[tn++] = (char)c;
    }
    if (len + (size_t)tn + 1 > capb) {
      size_t oc = capb;
      capb *= 2;
      char *nb = mou_alloc(capb);
      memcpy(nb, buf, len);
      mou_scratch_free(buf, oc);
      buf = nb;
    }
    memcpy(buf + len, tmp, (size_t)tn);
    len += (size_t)tn;
  }
  buf[len] = 0;
  out->data = buf;
  out->len = (int64_t)len;
  return mou_result_ok(mou_box_unit(0));
}
static MouResult json_parse_number(JsonParser *p) {
  int64_t start = p->pos;
  if (p->pos < p->body.len && p->body.data[p->pos] == '-') p->pos++;
  int64_t digits = 0;
  while (p->pos < p->body.len &&
         isdigit((unsigned char)p->body.data[p->pos])) {
    p->pos++; digits++;
  }
  int is_float = 0;
  if (p->pos < p->body.len && p->body.data[p->pos] == '.') {
    is_float = 1;
    p->pos++;
    int64_t fd = 0;
    while (p->pos < p->body.len &&
           isdigit((unsigned char)p->body.data[p->pos])) {
      p->pos++; fd++;
    }
    if (fd == 0)
      return mou_err_result("E_JSON_001", "json.parse: bad number");
  }
  if (p->pos < p->body.len &&
      (p->body.data[p->pos] == 'e' || p->body.data[p->pos] == 'E')) {
    is_float = 1;
    p->pos++;
    if (p->pos < p->body.len &&
        (p->body.data[p->pos] == '-' || p->body.data[p->pos] == '+'))
      p->pos++;
    int64_t ed = 0;
    while (p->pos < p->body.len &&
           isdigit((unsigned char)p->body.data[p->pos])) {
      p->pos++; ed++;
    }
    if (ed == 0)
      return mou_err_result("E_JSON_001", "json.parse: bad number");
  }
  if (digits == 0)
    return mou_err_result("E_JSON_001", "json.parse: bad number");
  MouStr text = mou_str_slice(p->body, start, p->pos);
  if (!is_float) {
    MouResult r = mou_str_to_int(text);
    if (r.ok) return r;
    /* integer overflow: fall through to Float (JSON numbers are
       not bounded by Int; this is representation, not truncation) */
  }
  MouResult r = mou_str_to_float(text);
  if (!r.ok)
    return mou_err_result("E_JSON_001", "json.parse: number out of range");
  return r;
}
static MouResult json_parse_value(JsonParser *p) {
  json_ws(p);
  if (p->pos >= p->body.len)
    return mou_err_result("E_JSON_001", "json.parse: unexpected end");
  char c = p->body.data[p->pos];
  if (c == '{' || c == '[') {
    if (++p->depth > 512)
      return mou_err_result("E_JSON_002",
                            "json.parse: nesting deeper than 512");
    int is_obj = c == '{';
    p->pos++;
    MouJsonNode *node = mou_alloc(sizeof(MouJsonNode));
    node->kind = is_obj ? 1 : 2;
    int64_t capn = 0;
    json_ws(p);
    char close = is_obj ? '}' : ']';
    if (p->pos < p->body.len && p->body.data[p->pos] == close) {
      p->pos++;
      p->depth--;
      MouVal v;
      memset(&v, 0, sizeof v);
      v.tag = MOU_TAG_JSON;
      v.ptr = node;
      v.size = sizeof(MouJsonNode);
      return mou_result_ok(v);
    }
    for (;;) {
      MouStr key = {NULL, 0};
      if (is_obj) {
        json_ws(p);
        if (p->pos >= p->body.len || p->body.data[p->pos] != '"')
          return mou_err_result("E_JSON_001",
                                "json.parse: object key must be a string");
        MouResult kr = json_parse_string_raw(p, &key);
        if (!kr.ok) return kr;
        json_ws(p);
        if (p->pos >= p->body.len || p->body.data[p->pos] != ':')
          return mou_err_result("E_JSON_001", "json.parse: expected ':'");
        p->pos++;
      }
      MouResult vr = json_parse_value(p);
      if (!vr.ok) return vr;
      if (is_obj) {
        int64_t found = -1;
        for (int64_t i = 0; i < node->len; i++)
          if (mou_str_eq(node->keys[i], key)) found = i;
        if (found >= 0) {
          node->vals[found] = vr.val; /* duplicate key: last wins */
        } else {
          if (node->len == capn) {
            int64_t ncap = capn ? capn * 2 : 8;
            MouStr *keys = mou_alloc(sizeof(MouStr) * (size_t)ncap);
            MouVal *vals = mou_alloc(sizeof(MouVal) * (size_t)ncap);
            if (node->len) {
              memcpy(keys, node->keys, sizeof(MouStr) * (size_t)node->len);
              memcpy(vals, node->vals, sizeof(MouVal) * (size_t)node->len);
            }
            node->keys = keys;
            node->vals = vals;
            capn = ncap;
          }
          node->keys[node->len] = key;
          node->vals[node->len] = vr.val;
          node->len++;
        }
      } else {
        if (node->len == capn) {
          int64_t ncap = capn ? capn * 2 : 8;
          MouVal *vals = mou_alloc(sizeof(MouVal) * (size_t)ncap);
          if (node->len)
            memcpy(vals, node->vals, sizeof(MouVal) * (size_t)node->len);
          node->vals = vals;
          capn = ncap;
        }
        node->vals[node->len++] = vr.val;
      }
      json_ws(p);
      if (p->pos < p->body.len && p->body.data[p->pos] == ',') {
        p->pos++;
        continue;
      }
      if (p->pos < p->body.len && p->body.data[p->pos] == close) {
        p->pos++;
        break;
      }
      return mou_err_result("E_JSON_001",
                            is_obj ? "json.parse: expected ',' or '}'"
                                   : "json.parse: expected ',' or ']'");
    }
    p->depth--;
    MouVal v;
    memset(&v, 0, sizeof v);
    v.tag = MOU_TAG_JSON;
    v.ptr = node;
    v.size = sizeof(MouJsonNode);
    return mou_result_ok(v);
  }
  if (c == '"') {
    MouStr str;
    MouResult r = json_parse_string_raw(p, &str);
    if (!r.ok) return r;
    return mou_result_ok(mou_box_str(str));
  }
  if (p->pos + 4 <= p->body.len &&
      !strncmp(p->body.data + p->pos, "true", 4)) {
    p->pos += 4;
    return mou_result_ok(mou_box_bool(1));
  }
  if (p->pos + 5 <= p->body.len &&
      !strncmp(p->body.data + p->pos, "false", 5)) {
    p->pos += 5;
    return mou_result_ok(mou_box_bool(0));
  }
  if (p->pos + 4 <= p->body.len &&
      !strncmp(p->body.data + p->pos, "null", 4)) {
    p->pos += 4;
    return mou_result_ok(mou_box_unit(0));
  }
  return json_parse_number(p);
}
MouResult mou_json_parse(MouStr body) {
  JsonParser p = {body, 0, 0};
  MouResult r = json_parse_value(&p);
  if (!r.ok) return r;
  json_ws(&p);
  if (p.pos != body.len)
    return mou_err_result("E_JSON_001",
                          "json.parse: trailing characters after value");
  return r;
}
MouResult mou_json_get(MouJson j, MouStr key) {
  if (j.tag != MOU_TAG_JSON)
    return mou_err_result("E_JSON_002",
                          "json.get: value is not an object or array");
  MouJsonNode *node = (MouJsonNode *)j.ptr;
  if (node->kind == 1) {
    for (int64_t i = 0; i < node->len; i++)
      if (mou_str_eq(node->keys[i], key))
        return mou_result_ok(node->vals[i]);
    return json_missing(key);
  }
  MouResult idx = mou_str_to_int(key);
  if (!idx.ok || idx.val.i < 0 || idx.val.i >= node->len)
    return json_missing(key);
  return mou_result_ok(node->vals[idx.val.i]);
}
MouList mou_json_keys(MouJson j) {
  MouList r = mou_list_new();
  if (j.tag != MOU_TAG_JSON) return r;
  MouJsonNode *node = (MouJsonNode *)j.ptr;
  if (node->kind != 1) return r;
  for (int64_t i = 0; i < node->len; i++)
    r = mou_list_push(r, mou_box_str(node->keys[i]));
  return mou_list_sort(r);
}
int64_t mou_json_len(MouJson j) {
  if (j.tag == MOU_TAG_JSON) return ((MouJsonNode *)j.ptr)->len;
  if (j.tag == MOU_TAG_STR) return j.s.len;
  return 0;
}
static MouResult json_as_type_err(const char *want) {
  char msg[128];
  snprintf(msg, sizeof msg, "json value is not a %s", want);
  return mou_err_result("E_JSON_002", msg);
}
MouResult mou_json_as_int(MouJson j) {
  if (j.tag == MOU_TAG_INT) return mou_result_ok(j);
  return json_as_type_err("integer");
}
MouResult mou_json_as_str(MouJson j) {
  if (j.tag == MOU_TAG_STR) return mou_result_ok(j);
  return json_as_type_err("string");
}
MouResult mou_json_as_float(MouJson j) {
  if (j.tag == MOU_TAG_FLOAT) return mou_result_ok(j);
  if (j.tag == MOU_TAG_INT)
    return mou_result_ok(mou_box_float((double)j.i));
  return json_as_type_err("number");
}
MouResult mou_json_as_bool(MouJson j) {
  if (j.tag == MOU_TAG_BOOL) return mou_result_ok(j);
  return json_as_type_err("bool");
}
int mou_json_node_eq(MouVal a, MouVal b) {
  MouJsonNode *x = (MouJsonNode *)a.ptr, *y = (MouJsonNode *)b.ptr;
  if (x->kind != y->kind || x->len != y->len) return 0;
  if (x->kind == 2) {
    for (int64_t i = 0; i < x->len; i++)
      if (!mou_val_eq(x->vals[i], y->vals[i])) return 0;
    return 1;
  }
  for (int64_t i = 0; i < x->len; i++) {
    int found = 0;
    for (int64_t j = 0; j < y->len; j++)
      if (mou_str_eq(x->keys[i], y->keys[j])) {
        if (!mou_val_eq(x->vals[i], y->vals[j])) return 0;
        found = 1;
        break;
      }
    if (!found) return 0;
  }
  return 1;
}


/* generality round 2: json type query / serialization / builders.
   stringify is compact and deterministic: object keys ascending
   (insertion order is not preserved on output; parse keeps it for
   json.get, equality is order-insensitive already). Strings escape
   quote/backslash/control bytes (\\u00XX below 0x20 except the short
   forms); other bytes, including UTF-8, pass through. Floats use
   %.17g trimmed by %g round-trip check and always carry '.' or an
   exponent so 80.0 stays a JSON float; NaN/inf have no JSON form
   and serialize as null (documented, like JSON.stringify). */
MouStr mou_json_type_of(MouJson j) {
  const char *t = "null";
  switch (j.tag) {
    case MOU_TAG_JSON:
      t = ((MouJsonNode *)j.ptr)->kind == 1 ? "object" : "array";
      break;
    case MOU_TAG_STR: t = "string"; break;
    case MOU_TAG_INT: t = "int"; break;
    case MOU_TAG_FLOAT: t = "float"; break;
    case MOU_TAG_BOOL: t = "bool"; break;
    default: t = "null"; break;
  }
  return str_from_buf(t);
}
int mou_json_is_null(MouJson j) { return j.tag == MOU_TAG_UNIT; }
typedef struct { char *buf; size_t len, cap; } StrBuf;
static void sb_put(StrBuf *b, const char *data, size_t n) {
  if (b->len + n + 1 > b->cap) {
    size_t ncap = b->cap ? b->cap : 256;
    while (b->len + n + 1 > ncap) ncap *= 2;
    char *nb = mou_alloc(ncap);
    if (b->len) memcpy(nb, b->buf, b->len);
    if (b->buf) mou_scratch_free(b->buf, b->cap);
    b->buf = nb;
    b->cap = ncap;
  }
  memcpy(b->buf + b->len, data, n);
  b->len += n;
  b->buf[b->len] = 0;
}
static void sb_puts(StrBuf *b, const char *s) { sb_put(b, s, strlen(s)); }
static void json_write_str(StrBuf *b, MouStr s) {
  sb_puts(b, "\"");
  for (int64_t i = 0; i < s.len; i++) {
    unsigned char c = (unsigned char)s.data[i];
    switch (c) {
      case '"': sb_puts(b, "\\\""); break;
      case '\\': sb_puts(b, "\\\\"); break;
      case '\b': sb_puts(b, "\\b"); break;
      case '\f': sb_puts(b, "\\f"); break;
      case '\n': sb_puts(b, "\\n"); break;
      case '\r': sb_puts(b, "\\r"); break;
      case '\t': sb_puts(b, "\\t"); break;
      default:
        if (c < 0x20) {
          char tmp[8];
          snprintf(tmp, sizeof tmp, "\\u%04x", c);
          sb_puts(b, tmp);
        } else {
          sb_put(b, s.data + i, 1);
        }
    }
  }
  sb_puts(b, "\"");
}
static void json_write(StrBuf *b, MouJson j, int depth) {
  if (depth > 512) { sb_puts(b, "null"); return; }
  switch (j.tag) {
    case MOU_TAG_JSON: {
      MouJsonNode *node = (MouJsonNode *)j.ptr;
      if (node->kind == 2) {
        sb_puts(b, "[");
        for (int64_t i = 0; i < node->len; i++) {
          if (i) sb_puts(b, ",");
          json_write(b, node->vals[i], depth + 1);
        }
        sb_puts(b, "]");
      } else {
        /* keys ascending: sort an index copy (stable, deterministic) */
        int64_t *idx = NULL;
        if (node->len > 0) {
          idx = mou_alloc(sizeof(int64_t) * (size_t)node->len);
          for (int64_t i = 0; i < node->len; i++) idx[i] = i;
          for (int64_t i = 1; i < node->len; i++) {
            int64_t v = idx[i], k = i - 1;
            while (k >= 0 &&
                   mou_str_cmp(node->keys[idx[k]], node->keys[v]) > 0) {
              idx[k + 1] = idx[k];
              k--;
            }
            idx[k + 1] = v;
          }
        }
        sb_puts(b, "{");
        for (int64_t i = 0; i < node->len; i++) {
          if (i) sb_puts(b, ",");
          json_write_str(b, node->keys[idx[i]]);
          sb_puts(b, ":");
          json_write(b, node->vals[idx[i]], depth + 1);
        }
        sb_puts(b, "}");
        if (idx) mou_scratch_free(idx, sizeof(int64_t) * (size_t)node->len);
      }
      break;
    }
    case MOU_TAG_STR: json_write_str(b, j.s); break;
    case MOU_TAG_INT: {
      char tmp[32];
      snprintf(tmp, sizeof tmp, "%lld", (long long)j.i);
      sb_puts(b, tmp);
      break;
    }
    case MOU_TAG_FLOAT: {
      if (isnan(j.f) || isinf(j.f)) { sb_puts(b, "null"); break; }
      char tmp[64];
      snprintf(tmp, sizeof tmp, "%.17g", j.f);
      /* %.17g exposes binary noise (0.10000000000000001); prefer a
         short %.*g that round-trips, penalizing exponent form so
         80.0 prints as 80.0 (not 8e+01), like Python repr */
      int best_score = 1000;
      for (int prec = 1; prec <= 17; prec++) {
        char cand[64];
        snprintf(cand, sizeof cand, "%.*g", prec, j.f);
        if (strtod(cand, NULL) != j.f) continue;
        int score = (int)strlen(cand) +
                    (strchr(cand, 'e') || strchr(cand, 'E') ? 10 : 0);
        if (score < best_score) {
          best_score = score;
          snprintf(tmp, sizeof tmp, "%s", cand);
        }
      }
      sb_puts(b, tmp);
      if (!strchr(tmp, '.') && !strchr(tmp, 'e') && !strchr(tmp, 'E'))
        sb_puts(b, ".0");
      break;
    }
    case MOU_TAG_BOOL: sb_puts(b, j.i ? "true" : "false"); break;
    default: sb_puts(b, "null"); break;
  }
}
MouStr mou_json_stringify(MouJson j) {
  StrBuf b = {NULL, 0, 0};
  json_write(&b, j, 0);
  MouStr r = {b.buf ? b.buf : "", (int64_t)b.len};
  return r;
}
MouJson mou_json_from_str(MouStr s) { return mou_box_str(s); }
MouJson mou_json_from_int(int64_t v) { return mou_box_int(v); }
MouJson mou_json_from_float(double v) { return mou_box_float(v); }
MouJson mou_json_from_bool(int v) { return mou_box_bool(v); }
MouJson mou_json_null(void) { return mou_box_unit(0); }
static MouJson json_node_val(MouJsonNode *node) {
  MouVal v;
  memset(&v, 0, sizeof v);
  v.tag = MOU_TAG_JSON;
  v.ptr = node;
  v.size = sizeof(MouJsonNode);
  return v;
}
MouJson mou_json_object(void) {
  MouJsonNode *node = mou_alloc(sizeof(MouJsonNode));
  node->kind = 1;
  return json_node_val(node);
}
MouJson mou_json_array(MouList xs) {
  MouJsonNode *node = mou_alloc(sizeof(MouJsonNode));
  node->kind = 2;
  node->len = xs.len;
  if (xs.len > 0) {
    node->vals = mou_alloc(sizeof(MouVal) * (size_t)xs.len);
    memcpy(node->vals, xs.items, sizeof(MouVal) * (size_t)xs.len);
  }
  return json_node_val(node);
}
/* returns a new object; the input tree is never mutated (value
   semantics, like map.put). Duplicate key: last wins. */
MouResult mou_json_put(MouJson j, MouStr key, MouJson v) {
  if (j.tag != MOU_TAG_JSON || ((MouJsonNode *)j.ptr)->kind != 1)
    return mou_err_result("E_JSON_002",
                          "json.put: value is not an object");
  MouJsonNode *old = (MouJsonNode *)j.ptr;
  int64_t found = -1;
  for (int64_t i = 0; i < old->len; i++)
    if (mou_str_eq(old->keys[i], key)) found = i;
  MouJsonNode *node = mou_alloc(sizeof(MouJsonNode));
  node->kind = 1;
  node->len = old->len + (found < 0 ? 1 : 0);
  if (node->len > 0) {
    node->keys = mou_alloc(sizeof(MouStr) * (size_t)node->len);
    node->vals = mou_alloc(sizeof(MouVal) * (size_t)node->len);
    if (old->len > 0) {
      memcpy(node->keys, old->keys, sizeof(MouStr) * (size_t)old->len);
      memcpy(node->vals, old->vals, sizeof(MouVal) * (size_t)old->len);
    }
  }
  if (found >= 0) {
    node->vals[found] = v;
  } else {
    node->keys[old->len] = key;
    node->vals[old->len] = v;
  }
  return mou_result_ok(json_node_val(node));
}

/* ---------- time (generality round 2) ----------
   UTC only, proleptic Gregorian calendar, epoch seconds. Tokens:
   %Y (4-digit year, zero-padded; years outside 0000..9999 print
   unpadded with sign as needed) %m %d %H %M %S (2-digit) %%.
   Any other %x in a format is copied literally by format and is a
   parse error. Civil <-> days uses the well-known era arithmetic
   (Howard Hinnant's algorithms), exact for all Int64 epochs whose
   year fits the format; no timezone database is consulted, so
   results are deterministic across hosts. */
static int64_t floor_div(int64_t a, int64_t b) {
  int64_t q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0))) q--;
  return q;
}
typedef struct { int64_t year; int mon, day, hour, min, sec; } Civil;
static Civil civil_from_epoch(int64_t epoch) {
  int64_t days = floor_div(epoch, 86400);
  int64_t secs = epoch - days * 86400;
  Civil c;
  c.hour = (int)(secs / 3600);
  c.min = (int)((secs % 3600) / 60);
  c.sec = (int)(secs % 60);
  int64_t z = days + 719468;
  int64_t era = floor_div(z, 146097);
  int64_t doe = z - era * 146097;
  int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = yoe + era * 400;
  int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  int64_t mp = (5 * doy + 2) / 153;
  c.day = (int)(doy - (153 * mp + 2) / 5 + 1);
  c.mon = (int)(mp < 10 ? mp + 3 : mp - 9);
  c.year = y + (c.mon <= 2 ? 1 : 0);
  return c;
}
static int is_leap(int64_t y) {
  return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}
static int days_in_month(int64_t y, int m) {
  static const int dm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if (m == 2 && is_leap(y)) return 29;
  return dm[m - 1];
}
static int64_t epoch_from_civil(Civil c) {
  int64_t y = c.year - (c.mon <= 2 ? 1 : 0);
  int64_t era = floor_div(y, 400);
  int64_t yoe = y - era * 400;
  int64_t mp = c.mon > 2 ? c.mon - 3 : c.mon + 9;
  int64_t doy = (153 * mp + 2) / 5 + c.day - 1;
  int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  int64_t days = era * 146097 + doe - 719468;
  return days * 86400 + c.hour * 3600 + c.min * 60 + c.sec;
}
MouStr mou_time_format(int64_t epoch, MouStr fmt) {
  Civil c = civil_from_epoch(epoch);
  StrBuf b = {NULL, 0, 0};
  for (int64_t i = 0; i < fmt.len; i++) {
    if (fmt.data[i] == '%' && i + 1 < fmt.len) {
      char t = fmt.data[++i];
      char tmp[40];
      int known = 1;
      switch (t) {
        case 'Y':
          if (c.year >= 0 && c.year <= 9999)
            snprintf(tmp, sizeof tmp, "%04lld", (long long)c.year);
          else
            snprintf(tmp, sizeof tmp, "%lld", (long long)c.year);
          break;
        case 'm': snprintf(tmp, sizeof tmp, "%02d", c.mon); break;
        case 'd': snprintf(tmp, sizeof tmp, "%02d", c.day); break;
        case 'H': snprintf(tmp, sizeof tmp, "%02d", c.hour); break;
        case 'M': snprintf(tmp, sizeof tmp, "%02d", c.min); break;
        case 'S': snprintf(tmp, sizeof tmp, "%02d", c.sec); break;
        case '%': snprintf(tmp, sizeof tmp, "%%"); break;
        default: known = 0; break;
      }
      if (known) { sb_puts(&b, tmp); continue; }
      sb_put(&b, fmt.data + i - 1, 2);
      continue;
    }
    sb_put(&b, fmt.data + i, 1);
  }
  MouStr r = {b.buf ? b.buf : "", (int64_t)b.len};
  return r;
}
static MouResult time_err(const char *msg) {
  return mou_err_result("E_TIME_001", msg);
}
MouResult mou_time_parse(MouStr s, MouStr fmt) {
  Civil c = {1970, 1, 1, 0, 0, 0};
  int64_t si = 0;
  for (int64_t i = 0; i < fmt.len; i++) {
    if (fmt.data[i] == '%' && i + 1 < fmt.len) {
      char t = fmt.data[++i];
      if (t == '%') {
        if (si >= s.len || s.data[si] != '%')
          return time_err("time.parse: expected '%'");
        si++;
        continue;
      }
      int width = t == 'Y' ? 4 : 2;
      if (t != 'Y' && t != 'm' && t != 'd' && t != 'H' && t != 'M' &&
          t != 'S')
        return time_err("time.parse: unknown format token");
      if (si + width > s.len)
        return time_err("time.parse: input too short for format");
      int64_t v = 0;
      for (int k = 0; k < width; k++) {
        unsigned char ch = (unsigned char)s.data[si + k];
        if (ch < '0' || ch > '9')
          return time_err("time.parse: expected digits");
        v = v * 10 + (ch - '0');
      }
      si += width;
      switch (t) {
        case 'Y': c.year = v; break;
        case 'm': c.mon = (int)v; break;
        case 'd': c.day = (int)v; break;
        case 'H': c.hour = (int)v; break;
        case 'M': c.min = (int)v; break;
        case 'S': c.sec = (int)v; break;
      }
      continue;
    }
    if (si >= s.len || s.data[si] != fmt.data[i])
      return time_err("time.parse: literal mismatch");
    si++;
  }
  if (si != s.len) return time_err("time.parse: trailing characters");
  if (c.mon < 1 || c.mon > 12)
    return time_err("time.parse: month out of range");
  if (c.day < 1 || c.day > days_in_month(c.year, c.mon))
    return time_err("time.parse: day out of range");
  if (c.hour > 23 || c.min > 59 || c.sec > 59)
    return time_err("time.parse: time of day out of range");
  return mou_result_ok(mou_box_int(epoch_from_civil(c)));
}

/* ---------- regex subset (generality round 2) ----------
   Thompson NFA simulation, no backtracking: for a fixed pattern the
   scan is O(input_bytes * states), so there is no ReDoS class of
   pattern (no exponential or quadratic blowup from nested
   quantifiers). Matches are leftmost-longest (POSIX-like), not
   Python's leftmost-first; greedy/lazy suffixes are accepted and
   ignored because longest already wins. Byte-oriented: '.' is any
   byte except '\n', classes are byte sets, \d\w\s are ASCII
   ([0-9], [A-Za-z0-9_], [ \t\r\n\f\v]). Supported: literals, '.',
   classes [a-z] [^...] with escapes inside, \d\w\s\D\W\S, \n\t\r,
   escaped punctuation as literal, ^ $ (start/end of text; $ also
   before a final newline, like Python), \b \B, groups (...),
   non-capturing (?:...), alternation |, quantifiers * + ? {m}
   {m,} {m,n} with m,n <= 1000. Not supported (Err E_RE_001 or
   literal where Python also treats it so): backreferences,
   lookaround, named groups, flags, capture extraction (find_all
   returns whole matches). Compiled size is capped at 8192 states;
   a pattern that expands past it is E_RE_001, never a hang. The
   cpu budget checkpoint fires during long scans. */
#define RE_MAX_STATES 8192
#define RE_MAX_REPEAT 1000
enum { RE_CHAR, RE_SPLIT, RE_ASSERT, RE_MATCH };
enum { RE_A_BOL, RE_A_EOL, RE_A_WB, RE_A_NWB };
typedef struct {
  int kind;
  int out, out2;        /* SPLIT: both; CHAR/ASSERT: out */
  int assert_kind;
  unsigned char set[32]; /* CHAR: byte bitmap */
} ReState;
typedef struct {
  ReState *st;
  int n, cap;
  int start;
} ReProg;
enum { RA_CHAR, RA_ASSERT, RA_CAT, RA_ALT, RA_STAR, RA_PLUS, RA_QUEST,
       RA_REPEAT, RA_EMPTY };
typedef struct ReAst {
  int kind;
  int assert_kind;
  int rep_min, rep_max; /* REPEAT: max -1 = unbounded */
  unsigned char set[32];
  struct ReAst *l, *r;
} ReAst;
typedef struct {
  MouStr pat;
  int64_t pos;
  const char *err;
} ReParser;
static void re_set_bit(unsigned char *set, int c) {
  set[(c & 255) >> 3] |= (unsigned char)(1u << (c & 7));
}
static int re_get_bit(const unsigned char *set, int c) {
  return (set[(c & 255) >> 3] >> (c & 7)) & 1;
}
static void re_set_range(unsigned char *set, int lo, int hi) {
  for (int c = lo; c <= hi; c++) re_set_bit(set, c);
}
static void re_set_class(unsigned char *set, int cls) {
  /* cls: d w s D W S */
  unsigned char base[32];
  memset(base, 0, sizeof base);
  if (cls == 'd' || cls == 'D') re_set_range(base, '0', '9');
  if (cls == 'w' || cls == 'W') {
    re_set_range(base, '0', '9');
    re_set_range(base, 'a', 'z');
    re_set_range(base, 'A', 'Z');
    re_set_bit(base, '_');
  }
  if (cls == 's' || cls == 'S') {
    const char *ws = " \t\r\n\f\v";
    for (int i = 0; ws[i]; i++) re_set_bit(base, (unsigned char)ws[i]);
  }
  int neg = cls == 'D' || cls == 'W' || cls == 'S';
  for (int i = 0; i < 32; i++)
    set[i] |= neg ? (unsigned char)~base[i] : base[i];
}
static ReAst *re_ast_new(ReParser *p, int kind) {
  (void)p;
  ReAst *a = mou_alloc(sizeof(ReAst));
  a->kind = kind;
  a->rep_max = -1;
  return a;
}
static int re_peek(ReParser *p) {
  return p->pos < p->pat.len ? (unsigned char)p->pat.data[p->pos] : -1;
}
/* parse a class body after '['; fills set. Returns 0 on error. */
static int re_parse_class(ReParser *p, unsigned char *set) {
  int negate = 0;
  if (re_peek(p) == '^') { negate = 1; p->pos++; }
  int first = 1;
  int prev = -1; /* pending literal byte that may start a range */
  for (;;) {
    int c = re_peek(p);
    if (c < 0) { p->err = "unterminated character class"; return 0; }
    if (c == ']' && !first) { p->pos++; break; }
    first = 0;
    p->pos++;
    if (c == '\\') {
      int e = re_peek(p);
      if (e < 0) { p->err = "trailing backslash in class"; return 0; }
      p->pos++;
      if (e == 'd' || e == 'w' || e == 's' || e == 'D' || e == 'W' ||
          e == 'S') {
        if (prev >= 0) { re_set_bit(set, prev); prev = -1; }
        re_set_class(set, e);
        continue;
      }
      if (e == 'n') c = '\n';
      else if (e == 't') c = '\t';
      else if (e == 'r') c = '\r';
      else c = e;
    }
    if (c == '-' && prev >= 0) {
      int hi = re_peek(p);
      if (hi == ']' || hi < 0) {
        re_set_bit(set, prev);
        re_set_bit(set, '-');
        prev = -1;
        continue;
      }
      p->pos++;
      if (hi == '\\') {
        int e = re_peek(p);
        if (e < 0) { p->err = "trailing backslash in class"; return 0; }
        p->pos++;
        if (e == 'n') hi = '\n';
        else if (e == 't') hi = '\t';
        else if (e == 'r') hi = '\r';
        else hi = e;
      }
      if (hi < prev) { p->err = "bad character range"; return 0; }
      re_set_range(set, prev, hi);
      prev = -1;
      continue;
    }
    if (prev >= 0) re_set_bit(set, prev);
    prev = c;
  }
  if (prev >= 0) re_set_bit(set, prev);
  if (negate)
    for (int i = 0; i < 32; i++) set[i] = (unsigned char)~set[i];
  return 1;
}
static ReAst *re_parse_alt(ReParser *p);
static ReAst *re_parse_atom(ReParser *p) {
  int c = re_peek(p);
  if (c < 0) { p->err = "unexpected end of pattern"; return NULL; }
  if (c == '(') {
    p->pos++;
    if (re_peek(p) == '?') {
      p->pos++;
      if (re_peek(p) != ':') {
        p->err = "only (?:...) group extension is supported";
        return NULL;
      }
      p->pos++;
    }
    ReAst *inner = re_parse_alt(p);
    if (!inner) return NULL;
    if (re_peek(p) != ')') { p->err = "missing closing )"; return NULL; }
    p->pos++;
    return inner;
  }
  if (c == '[') {
    p->pos++;
    ReAst *a = re_ast_new(p, RA_CHAR);
    if (!re_parse_class(p, a->set)) return NULL;
    return a;
  }
  if (c == '.' ) {
    p->pos++;
    ReAst *a = re_ast_new(p, RA_CHAR);
    memset(a->set, 0xff, 32);
    a->set['\n' >> 3] &= (unsigned char)~(1u << ('\n' & 7));
    return a;
  }
  if (c == '^' || c == '$') {
    p->pos++;
    ReAst *a = re_ast_new(p, RA_ASSERT);
    a->assert_kind = c == '^' ? RE_A_BOL : RE_A_EOL;
    return a;
  }
  if (c == '\\') {
    p->pos++;
    int e = re_peek(p);
    if (e < 0) { p->err = "trailing backslash"; return NULL; }
    p->pos++;
    if (e == 'd' || e == 'w' || e == 's' || e == 'D' || e == 'W' ||
        e == 'S') {
      ReAst *a = re_ast_new(p, RA_CHAR);
      re_set_class(a->set, e);
      return a;
    }
    if (e == 'b' || e == 'B') {
      ReAst *a = re_ast_new(p, RA_ASSERT);
      a->assert_kind = e == 'b' ? RE_A_WB : RE_A_NWB;
      return a;
    }
    if (e >= '1' && e <= '9') {
      p->err = "backreferences are not supported";
      return NULL;
    }
    ReAst *a = re_ast_new(p, RA_CHAR);
    int lit = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e;
    re_set_bit(a->set, lit);
    return a;
  }
  if (c == '*' || c == '+' || c == '?') {
    p->err = "nothing to repeat";
    return NULL;
  }
  p->pos++;
  ReAst *a = re_ast_new(p, RA_CHAR);
  re_set_bit(a->set, c);
  return a;
}
/* try {m} {m,} {m,n} at pos; on success consume and return 1,
   on non-repeat syntax return 0 consuming nothing, error -1 */
static int re_parse_brace(ReParser *p, int *mn, int *mx) {
  int64_t save = p->pos;
  p->pos++; /* { */
  int64_t v = 0;
  int digits = 0;
  while (re_peek(p) >= '0' && re_peek(p) <= '9') {
    v = v * 10 + (re_peek(p) - '0');
    if (v > RE_MAX_REPEAT) { p->err = "repeat count too large"; return -1; }
    p->pos++;
    digits++;
  }
  if (!digits) { p->pos = save; return 0; }
  *mn = (int)v;
  if (re_peek(p) == '}') { p->pos++; *mx = *mn; return 1; }
  if (re_peek(p) != ',') { p->pos = save; return 0; }
  p->pos++;
  if (re_peek(p) == '}') { p->pos++; *mx = -1; return 1; }
  v = 0;
  digits = 0;
  while (re_peek(p) >= '0' && re_peek(p) <= '9') {
    v = v * 10 + (re_peek(p) - '0');
    if (v > RE_MAX_REPEAT) { p->err = "repeat count too large"; return -1; }
    p->pos++;
    digits++;
  }
  if (!digits || re_peek(p) != '}') { p->pos = save; return 0; }
  p->pos++;
  *mx = (int)v;
  if (*mx < *mn) { p->err = "repeat min greater than max"; return -1; }
  return 1;
}
static ReAst *re_parse_repeat(ReParser *p) {
  ReAst *atom = re_parse_atom(p);
  if (!atom) return NULL;
  int c = re_peek(p);
  int kind = -1, mn = 0, mx = -1;
  if (c == '*') { kind = RA_STAR; p->pos++; }
  else if (c == '+') { kind = RA_PLUS; p->pos++; }
  else if (c == '?') { kind = RA_QUEST; p->pos++; }
  else if (c == '{') {
    int r = re_parse_brace(p, &mn, &mx);
    if (r < 0) return NULL;
    if (r > 0) kind = RA_REPEAT;
  }
  if (kind < 0) return atom;
  if (re_peek(p) == '?') p->pos++; /* lazy suffix: longest wins anyway */
  ReAst *a = re_ast_new(p, kind);
  a->l = atom;
  a->rep_min = mn;
  a->rep_max = mx;
  return a;
}
static ReAst *re_parse_concat(ReParser *p) {
  ReAst *acc = NULL;
  for (;;) {
    int c = re_peek(p);
    if (c < 0 || c == '|' || c == ')') break;
    ReAst *piece = re_parse_repeat(p);
    if (!piece) return NULL;
    if (!acc) {
      acc = piece;
    } else {
      ReAst *cat = re_ast_new(p, RA_CAT);
      cat->l = acc;
      cat->r = piece;
      acc = cat;
    }
  }
  if (!acc) acc = re_ast_new(p, RA_EMPTY);
  return acc;
}
static ReAst *re_parse_alt(ReParser *p) {
  ReAst *left = re_parse_concat(p);
  if (!left) return NULL;
  while (re_peek(p) == '|') {
    p->pos++;
    ReAst *right = re_parse_concat(p);
    if (!right) return NULL;
    ReAst *alt = re_ast_new(p, RA_ALT);
    alt->l = left;
    alt->r = right;
    left = alt;
  }
  return left;
}
static int re_emit(ReProg *prog, int kind) {
  if (prog->n >= RE_MAX_STATES) return -1;
  if (prog->n == prog->cap) {
    int ncap = prog->cap ? prog->cap * 2 : 64;
    ReState *ns = mou_alloc(sizeof(ReState) * (size_t)ncap);
    if (prog->n) memcpy(ns, prog->st, sizeof(ReState) * (size_t)prog->n);
    if (prog->st)
      mou_scratch_free(prog->st, sizeof(ReState) * (size_t)prog->cap);
    prog->st = ns;
    prog->cap = ncap;
  }
  int id = prog->n++;
  memset(&prog->st[id], 0, sizeof(ReState));
  prog->st[id].kind = kind;
  prog->st[id].out = prog->st[id].out2 = -1;
  return id;
}
/* compile ast with continuation `next`; returns start state or -1 */
static int re_compile(ReProg *prog, ReAst *a, int next) {
  switch (a->kind) {
    case RA_EMPTY: return next;
    case RA_CHAR: {
      int id = re_emit(prog, RE_CHAR);
      if (id < 0) return -1;
      memcpy(prog->st[id].set, a->set, 32);
      prog->st[id].out = next;
      return id;
    }
    case RA_ASSERT: {
      int id = re_emit(prog, RE_ASSERT);
      if (id < 0) return -1;
      prog->st[id].assert_kind = a->assert_kind;
      prog->st[id].out = next;
      return id;
    }
    case RA_CAT: {
      int r = re_compile(prog, a->r, next);
      if (r < 0) return -1;
      return re_compile(prog, a->l, r);
    }
    case RA_ALT: {
      int l = re_compile(prog, a->l, next);
      if (l < 0) return -1;
      int r = re_compile(prog, a->r, next);
      if (r < 0) return -1;
      int id = re_emit(prog, RE_SPLIT);
      if (id < 0) return -1;
      prog->st[id].out = l;
      prog->st[id].out2 = r;
      return id;
    }
    case RA_STAR: {
      int id = re_emit(prog, RE_SPLIT);
      if (id < 0) return -1;
      int body = re_compile(prog, a->l, id);
      if (body < 0) return -1;
      prog->st[id].out = body;
      prog->st[id].out2 = next;
      return id;
    }
    case RA_PLUS: {
      int id = re_emit(prog, RE_SPLIT);
      if (id < 0) return -1;
      int body = re_compile(prog, a->l, id);
      if (body < 0) return -1;
      prog->st[id].out = body;
      prog->st[id].out2 = next;
      return body;
    }
    case RA_QUEST: {
      int body = re_compile(prog, a->l, next);
      if (body < 0) return -1;
      int id = re_emit(prog, RE_SPLIT);
      if (id < 0) return -1;
      prog->st[id].out = body;
      prog->st[id].out2 = next;
      return id;
    }
    case RA_REPEAT: {
      /* expand: min copies, then (max-min) optional copies or a star */
      int cur = next;
      if (a->rep_max < 0) {
        int id = re_emit(prog, RE_SPLIT);
        if (id < 0) return -1;
        int body = re_compile(prog, a->l, id);
        if (body < 0) return -1;
        prog->st[id].out = body;
        prog->st[id].out2 = next;
        cur = id;
      } else {
        for (int i = 0; i < a->rep_max - a->rep_min; i++) {
          int body = re_compile(prog, a->l, cur);
          if (body < 0) return -1;
          int id = re_emit(prog, RE_SPLIT);
          if (id < 0) return -1;
          prog->st[id].out = body;
          prog->st[id].out2 = cur;
          cur = id;
        }
      }
      for (int i = 0; i < a->rep_min; i++) {
        cur = re_compile(prog, a->l, cur);
        if (cur < 0) return -1;
      }
      return cur;
    }
  }
  return -1;
}
/* Compiled-pattern cache (round 3): re.* recompiled the pattern on
   every call, so a per-line re.replace in a batch paid full NFA
   construction per line (100k calls ~= 0.4 s of pure recompiles in
   the long-batch probe, plus the cumulative-allocation charge).
   The cache is a small fixed table keyed by pattern bytes; a
   cached ReProg is read-only during search. Invalid patterns are
   not cached. Replacement is round-robin. */
#define RE_CACHE_SIZE 16
static struct { char *pat; int64_t len; ReProg prog; } re_cache[RE_CACHE_SIZE];
static int re_cache_next;
static MouResult re_build(MouStr pattern, ReProg *prog) {
  for (int i = 0; i < RE_CACHE_SIZE; i++) {
    if (re_cache[i].pat && re_cache[i].len == pattern.len &&
        !memcmp(re_cache[i].pat, pattern.data, (size_t)pattern.len)) {
      *prog = re_cache[i].prog;
      return mou_result_ok(mou_box_unit(0));
    }
  }
  ReParser p = {pattern, 0, NULL};
  ReAst *ast = re_parse_alt(&p);
  if (!ast || p.pos != pattern.len) {
    char msg[256];
    snprintf(msg, sizeof msg, "re: invalid pattern at byte %lld: %s",
             (long long)p.pos,
             p.err ? p.err : "unexpected trailing characters");
    return mou_err_result("E_RE_001", msg);
  }
  prog->st = NULL;
  prog->n = prog->cap = 0;
  int match = re_emit(prog, RE_MATCH);
  int start = match < 0 ? -1 : re_compile(prog, ast, match);
  if (start < 0)
    return mou_err_result("E_RE_001",
                          "re: pattern expands past 8192 NFA states");
  prog->start = start;
  {
    int slot = re_cache_next;
    re_cache_next = (re_cache_next + 1) % RE_CACHE_SIZE;
    char *copy = mou_alloc((size_t)pattern.len + 1);
    memcpy(copy, pattern.data, (size_t)pattern.len);
    re_cache[slot].pat = copy;
    re_cache[slot].len = pattern.len;
    re_cache[slot].prog = *prog;
  }
  return mou_result_ok(mou_box_unit(0));
}
static int re_is_word(int c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}
static int re_assert_ok(int kind, MouStr text, int64_t pos) {
  switch (kind) {
    case RE_A_BOL: return pos == 0;
    case RE_A_EOL:
      return pos == text.len ||
             (pos == text.len - 1 && text.data[pos] == '\n');
    case RE_A_WB: case RE_A_NWB: {
      int before = pos > 0 && re_is_word((unsigned char)text.data[pos - 1]);
      int after = pos < text.len &&
                  re_is_word((unsigned char)text.data[pos]);
      return kind == RE_A_WB ? before != after : before == after;
    }
  }
  return 0;
}
/* Epsilon closure with earliest-start tags. Seeds are (state,start)
   pairs; a min-heap by start (Dijkstra over zero-weight epsilon
   edges, which preserve the tag) finalizes each state once with
   its earliest start, so closure work is O(states log states) per
   input position regardless of pattern shape. Workspace arrays are
   allocated once by re_search (mem budget counts cumulative
   allocation, so per-position allocation would be a leak). */
typedef struct {
  int *heap_state, *heap_start, *done_stamp;
  int done_gen;
} ReWork;
static void re_closure(ReProg *prog, int *starts, ReWork *w,
                       const int *seed_state, const int *seed_start,
                       int nseeds, MouStr text, int64_t pos) {
  int hn = 0;
  if (++w->done_gen == INT_MAX) {
    memset(w->done_stamp, 0, sizeof(int) * (size_t)prog->n);
    w->done_gen = 1;
  }
  for (int i = 0; i < nseeds; i++) {
    int id = seed_state[i], st = seed_start[i];
    if (starts[id] >= 0 && starts[id] <= st) continue;
    starts[id] = st;
    int at = hn++;
    w->heap_state[at] = id;
    w->heap_start[at] = st;
    while (at > 0) {
      int parent = (at - 1) / 2;
      if (w->heap_start[parent] <= w->heap_start[at]) break;
      int ts = w->heap_state[parent]; w->heap_state[parent] = w->heap_state[at]; w->heap_state[at] = ts;
      int tv = w->heap_start[parent]; w->heap_start[parent] = w->heap_start[at]; w->heap_start[at] = tv;
      at = parent;
    }
  }
  while (hn > 0) {
    int s = w->heap_state[0], start = w->heap_start[0];
    hn--;
    if (hn > 0) {
      w->heap_state[0] = w->heap_state[hn];
      w->heap_start[0] = w->heap_start[hn];
      int at = 0;
      for (;;) {
        int l = at * 2 + 1, r = l + 1, m = at;
        if (l < hn && w->heap_start[l] < w->heap_start[m]) m = l;
        if (r < hn && w->heap_start[r] < w->heap_start[m]) m = r;
        if (m == at) break;
        int ts = w->heap_state[m]; w->heap_state[m] = w->heap_state[at]; w->heap_state[at] = ts;
        int tv = w->heap_start[m]; w->heap_start[m] = w->heap_start[at]; w->heap_start[at] = tv;
        at = m;
      }
    }
    if (w->done_stamp[s] == w->done_gen) continue;
    if (starts[s] < start) continue; /* stale heap entry */
    w->done_stamp[s] = w->done_gen;
    ReState *st = &prog->st[s];
    int succ[2] = {-1, -1};
    if (st->kind == RE_SPLIT) {
      succ[0] = st->out;
      succ[1] = st->out2;
    } else if (st->kind == RE_ASSERT &&
               re_assert_ok(st->assert_kind, text, pos)) {
      succ[0] = st->out;
    }
    for (int k = 0; k < 2; k++) {
      int t = succ[k];
      if (t < 0 || w->done_stamp[t] == w->done_gen) continue;
      if (starts[t] >= 0 && starts[t] <= start) continue;
      starts[t] = start;
      int at = hn++;
      w->heap_state[at] = t;
      w->heap_start[at] = start;
      while (at > 0) {
        int parent = (at - 1) / 2;
        if (w->heap_start[parent] <= w->heap_start[at]) break;
        int ts = w->heap_state[parent]; w->heap_state[parent] = w->heap_state[at]; w->heap_state[at] = ts;
        int tv = w->heap_start[parent]; w->heap_start[parent] = w->heap_start[at]; w->heap_start[at] = tv;
        at = parent;
      }
    }
  }
}
/* leftmost-longest search at or after `from`. New start threads are
   injected at each position until the first match is seen; after
   that only earlier-or-equal starts can win, and existing threads
   run to exhaustion to find the longest end for the leftmost
   start. Returns 1 and sets mstart/mend on match. */
static int re_search(ReProg *prog, MouStr text, int64_t from,
                     int64_t *mstart, int64_t *mend) {
  int n = prog->n;
  int *cur = mou_alloc(sizeof(int) * (size_t)n);
  int *nxt = mou_alloc(sizeof(int) * (size_t)n);
  int *seed_state = mou_alloc(sizeof(int) * (size_t)(n + 1));
  int *seed_start = mou_alloc(sizeof(int) * (size_t)(n + 1));
  ReWork w;
  w.heap_state = mou_alloc(sizeof(int) * (size_t)(3 * n + 16));
  w.heap_start = mou_alloc(sizeof(int) * (size_t)(3 * n + 16));
  w.done_stamp = mou_alloc(sizeof(int) * (size_t)n);
  w.done_gen = 0;
  for (int i = 0; i < n; i++) cur[i] = -1;
  int64_t best_start = -1, best_end = -1;
  int nseeds = 0;
  seed_state[nseeds] = prog->start;
  seed_start[nseeds] = (int)from;
  nseeds++;
  re_closure(prog, cur, &w, seed_state, seed_start, nseeds, text, from);
  for (int64_t pos = from; pos <= text.len; pos++) {
    if ((pos & 4095) == 0) mou_budget_checkpoint();
    for (int i = 0; i < n; i++) {
      if (cur[i] >= 0 && prog->st[i].kind == RE_MATCH) {
        if (best_start < 0 || cur[i] < best_start) {
          best_start = cur[i];
          best_end = pos;
        } else if (cur[i] == best_start && pos > best_end) {
          best_end = pos;
        }
      }
    }
    if (pos == text.len) break;
    for (int i = 0; i < n; i++) nxt[i] = -1;
    nseeds = 0;
    unsigned char c = (unsigned char)text.data[pos];
    for (int i = 0; i < n; i++) {
      if (cur[i] >= 0 && prog->st[i].kind == RE_CHAR &&
          re_get_bit(prog->st[i].set, c)) {
        seed_state[nseeds] = prog->st[i].out;
        seed_start[nseeds] = cur[i];
        nseeds++;
      }
    }
    if (best_start < 0) {
      seed_state[nseeds] = prog->start;
      seed_start[nseeds] = (int)(pos + 1);
      nseeds++;
    }
    if (nseeds == 0) break;
    re_closure(prog, nxt, &w, seed_state, seed_start, nseeds, text,
               pos + 1);
    int *tmp = cur; cur = nxt; nxt = tmp;
  }
  mou_scratch_free(cur, sizeof(int) * (size_t)n);
  mou_scratch_free(nxt, sizeof(int) * (size_t)n);
  mou_scratch_free(seed_state, sizeof(int) * (size_t)(n + 1));
  mou_scratch_free(seed_start, sizeof(int) * (size_t)(n + 1));
  mou_scratch_free(w.heap_state, sizeof(int) * (size_t)(3 * n + 16));
  mou_scratch_free(w.heap_start, sizeof(int) * (size_t)(3 * n + 16));
  mou_scratch_free(w.done_stamp, sizeof(int) * (size_t)n);
  if (best_start < 0) return 0;
  *mstart = best_start;
  *mend = best_end;
  return 1;
}
MouResult mou_re_find_all(MouStr text, MouStr pattern) {
  ReProg prog;
  MouResult r = re_build(pattern, &prog);
  if (!r.ok) return r;
  MouList out = mou_list_new();
  int64_t pos = 0;
  while (pos <= text.len) {
    int64_t ms, me;
    if (!re_search(&prog, text, pos, &ms, &me)) break;
    out = mou_list_push(out,
                        mou_box_str(mou_str_slice(text, ms, me)));
    pos = me > ms ? me : me + 1;
    if (me == text.len && me == ms) break;
  }
  return mou_result_ok(mou_box_list(out));
}
MouResult mou_re_is_match(MouStr text, MouStr pattern) {
  ReProg prog;
  MouResult r = re_build(pattern, &prog);
  if (!r.ok) return r;
  int64_t ms, me;
  int found = re_search(&prog, text, 0, &ms, &me);
  return mou_result_ok(mou_box_bool(found));
}
MouResult mou_re_replace(MouStr text, MouStr pattern, MouStr repl) {
  ReProg prog;
  MouResult r = re_build(pattern, &prog);
  if (!r.ok) return r;
  StrBuf b = {NULL, 0, 0};
  int64_t pos = 0;
  while (pos <= text.len) {
    int64_t ms, me;
    if (!re_search(&prog, text, pos, &ms, &me)) break;
    sb_put(&b, text.data + pos, (size_t)(ms - pos));
    sb_put(&b, repl.data, (size_t)repl.len);
    if (me == ms) {
      if (me < text.len) sb_put(&b, text.data + me, 1);
      pos = me + 1;
      if (me == text.len) break;
    } else {
      pos = me;
    }
  }
  if (pos < text.len) sb_put(&b, text.data + pos, (size_t)(text.len - pos));
  MouStr out = {b.buf ? b.buf : "", (int64_t)b.len};
  return mou_result_ok(mou_box_str(out));
}

/* ---------- entry ---------- */
int mou_main_result(MouResult r) {
  if (r.ok) return 0;
  if (r.errv.tag == MOU_TAG_ERR) {
    MouStr code = r.errv.err.code;
    /* site captured when this Err was created (matched by code);
       user-made Err values have no captured site */
    int have_site = mou_err_code[0] &&
      (int64_t)strlen(mou_err_code) == code.len &&
      !strncmp(mou_err_code, code.data, (size_t)code.len);
    fputs("{\"code\":\"", stderr);
    json_escape_out(code.data, code.len);
    fputs("\",\"level\":\"error\",\"file\":\"", stderr);
    if (have_site)
      json_escape_out(mou_err_file, (int64_t)strlen(mou_err_file));
    fprintf(stderr, "\",\"line\":%lld,\"col\":%lld,\"message\":\"",
            (long long)(have_site ? mou_err_line : 0),
            (long long)(have_site ? mou_err_col : 0));
    json_escape_out(r.errv.err.message.data, r.errv.err.message.len);
    fputs("\",\"expected\":\"", stderr);
    if (have_site)
      json_escape_out(mou_err_expected,
                      (int64_t)strlen(mou_err_expected));
    fputs("\",\"fix_hint\":\"", stderr);
    char codebuf[64];
    snprintf(codebuf, sizeof codebuf, "%.*s",
             (int)(code.len < 63 ? code.len : 63), code.data);
    const char *hint = mou_fix_hint(codebuf);
    json_escape_out(hint, (int64_t)strlen(hint));
    fputs("\",\"candidates\":[],\"retry\":false}\n", stderr);
  } else {
    fputs("{\"code\":\"E_MAIN_001\",\"level\":\"error\",\"file\":\"\","
          "\"line\":0,\"col\":0,\"message\":\"main returned Err\","
          "\"expected\":\"\",\"fix_hint\":\"", stderr);
    const char *hint = mou_fix_hint("E_MAIN_001");
    json_escape_out(hint, (int64_t)strlen(hint));
    fputs("\",\"candidates\":[],\"retry\":false}\n", stderr);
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
/* M8 asm adapters. list_of_slots gathers elements from 48-byte
   stack slots: element i lives at first - i*48 (slots grow down). */
void mou_asm_list_of_slots(MouVal *out, MouVal *first, int64_t n) {
  MouList xs = mou_list_new();
  if (n > 0) {
    xs.items = mou_alloc(sizeof(MouVal) * (size_t)n);
    for (int64_t i = 0; i < n; i++)
      xs.items[i] = *(MouVal *)((char *)first - i * 48);
    xs.len = n;
    xs.cap = n;
  }
  *out = mou_box_list(xs);
}
void mou_asm_str_split(MouVal *out, MouVal *s, MouVal *sep) {
  MouStr x = s->s, y = sep->s;
  *out = mou_box_list(mou_str_split(x, y));
}
void mou_asm_str_trim(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_str_trim(x));
}
void mou_asm_str_contains(MouVal *out, MouVal *s, MouVal *sub) {
  MouStr x = s->s, y = sub->s;
  *out = mou_box_bool(mou_str_contains(x, y));
}
void mou_asm_str_join(MouVal *out, MouVal *xs, MouVal *sep) {
  MouList list = *(MouList *)xs->ptr;
  MouStr y = sep->s;
  *out = mou_box_str(mou_str_join(list, y));
}
void mou_asm_str_to_float(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_result(mou_str_to_float(x));
}
void mou_asm_int_to_float(MouVal *out, MouVal *v) {
  int64_t x = v->i;
  *out = mou_box_float(mou_int_to_float(x));
}
void mou_asm_float_to_int(MouVal *out, MouVal *v) {
  double x = v->f;
  *out = mou_box_int(mou_float_to_int(x));
}
void mou_asm_float_format_fixed(MouVal *out, MouVal *v, MouVal *digits) {
  double x = v->f;
  int64_t d = digits->i;
  *out = mou_box_str(mou_float_format_fixed(x, d));
}
void mou_asm_list_sort_by(MouVal *out, MouVal *xs, MouVal *keys) {
  MouList list = *(MouList *)xs->ptr;
  MouList k = *(MouList *)keys->ptr;
  *out = mou_box_list(mou_list_sort_by(list, k));
}
void mou_asm_cap_io_read_dir_list_dir(MouVal *out, MouVal *cap,
                                      MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_read_dir_list_dir(c, p));
}
void mou_asm_json_parse(MouVal *out, MouVal *body) {
  MouStr b = body->s;
  *out = mou_box_result(mou_json_parse(b));
}
void mou_asm_json_get(MouVal *out, MouVal *j, MouVal *key) {
  MouJson v = *j;
  MouStr k = key->s;
  *out = mou_box_result(mou_json_get(v, k));
}
void mou_asm_json_keys(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_list(mou_json_keys(v));
}
void mou_asm_json_len(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_int(mou_json_len(v));
}
void mou_asm_json_as_int(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_result(mou_json_as_int(v));
}
void mou_asm_json_as_str(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_result(mou_json_as_str(v));
}
void mou_asm_json_as_float(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_result(mou_json_as_float(v));
}
void mou_asm_json_as_bool(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_result(mou_json_as_bool(v));
}

/* generality round 2 asm adapters */
void mou_asm_str_replace(MouVal *out, MouVal *s, MouVal *from, MouVal *to) {
  MouStr x = s->s, f = from->s, t = to->s;
  *out = mou_box_str(mou_str_replace(x, f, t));
}
void mou_asm_str_lower(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_str_lower(x));
}
void mou_asm_str_upper(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_str_upper(x));
}
void mou_asm_str_starts_with(MouVal *out, MouVal *s, MouVal *p) {
  MouStr x = s->s, y = p->s;
  *out = mou_box_bool(mou_str_starts_with(x, y));
}
void mou_asm_str_ends_with(MouVal *out, MouVal *s, MouVal *p) {
  MouStr x = s->s, y = p->s;
  *out = mou_box_bool(mou_str_ends_with(x, y));
}
void mou_asm_str_split_whitespace(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_list(mou_str_split_whitespace(x));
}
void mou_asm_list_slice(MouVal *out, MouVal *xs, MouVal *a, MouVal *b) {
  MouList list = *(MouList *)xs->ptr;
  int64_t lo = a->i, hi = b->i;
  *out = mou_box_list(mou_list_slice(list, lo, hi));
}
void mou_asm_list_reverse(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_list(mou_list_reverse(list));
}
void mou_asm_list_remove(MouVal *out, MouVal *xs, MouVal *idx) {
  MouList list = *(MouList *)xs->ptr;
  int64_t i = idx->i;
  *out = mou_box_list(mou_list_remove(list, i));
}
void mou_asm_list_contains(MouVal *out, MouVal *xs, MouVal *v) {
  MouList list = *(MouList *)xs->ptr;
  MouVal x = *v;
  *out = mou_box_bool(mou_list_contains(list, x));
}
void mou_asm_list_index_of(MouVal *out, MouVal *xs, MouVal *v) {
  MouList list = *(MouList *)xs->ptr;
  MouVal x = *v;
  *out = mou_box_int(mou_list_index_of(list, x));
}
void mou_asm_result_error(MouVal *out, MouVal *r) {
  MouResult v = *(MouResult *)r->ptr;
  *out = mou_box_option(mou_result_error(v));
}
void mou_asm_option_is_some(MouVal *out, MouVal *o) {
  MouOption v = *(MouOption *)o->ptr;
  *out = mou_box_bool(mou_option_is_some(v));
}
void mou_asm_option_is_none(MouVal *out, MouVal *o) {
  MouOption v = *(MouOption *)o->ptr;
  *out = mou_box_bool(mou_option_is_none(v));
}
void mou_asm_json_type_of(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_str(mou_json_type_of(v));
}
void mou_asm_json_is_null(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_bool(mou_json_is_null(v));
}
void mou_asm_json_stringify(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_str(mou_json_stringify(v));
}
void mou_asm_json_from_str(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_json_from_str(x);
}
void mou_asm_json_from_int(MouVal *out, MouVal *v) {
  int64_t x = v->i;
  *out = mou_json_from_int(x);
}
void mou_asm_json_from_float(MouVal *out, MouVal *v) {
  double x = v->f;
  *out = mou_json_from_float(x);
}
void mou_asm_json_from_bool(MouVal *out, MouVal *v) {
  int64_t x = v->i;
  *out = mou_json_from_bool((int)x);
}
void mou_asm_json_null(MouVal *out) { *out = mou_json_null(); }
void mou_asm_json_object(MouVal *out) { *out = mou_json_object(); }
void mou_asm_json_array(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_json_array(list);
}
void mou_asm_json_put(MouVal *out, MouVal *j, MouVal *key, MouVal *v) {
  MouJson x = *j, y = *v;
  MouStr k = key->s;
  *out = mou_box_result(mou_json_put(x, k, y));
}
void mou_asm_time_format(MouVal *out, MouVal *epoch, MouVal *fmt) {
  int64_t e = epoch->i;
  MouStr f = fmt->s;
  *out = mou_box_str(mou_time_format(e, f));
}
void mou_asm_time_parse(MouVal *out, MouVal *s, MouVal *fmt) {
  MouStr x = s->s, f = fmt->s;
  *out = mou_box_result(mou_time_parse(x, f));
}
void mou_asm_re_find_all(MouVal *out, MouVal *text, MouVal *pat) {
  MouStr x = text->s, p = pat->s;
  *out = mou_box_result(mou_re_find_all(x, p));
}
void mou_asm_re_is_match(MouVal *out, MouVal *text, MouVal *pat) {
  MouStr x = text->s, p = pat->s;
  *out = mou_box_result(mou_re_is_match(x, p));
}
void mou_asm_re_replace(MouVal *out, MouVal *text, MouVal *pat,
                        MouVal *repl) {
  MouStr x = text->s, p = pat->s, r = repl->s;
  *out = mou_box_result(mou_re_replace(x, p, r));
}

void mou_asm_cap_io_append(MouVal *out, MouVal *cap, MouVal *text) {
  MouCap c = cap->cap;
  MouStr t = text->s;
  *out = mou_box_result(mou_cap_io_append(c, t));
}
void mou_asm_cap_io_remove(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_io_remove(c));
}
void mou_asm_cap_io_write_dir_append(MouVal *out, MouVal *cap,
                                     MouVal *path, MouVal *text) {
  MouCap c = cap->cap;
  MouStr p = path->s, t = text->s;
  *out = mou_box_result(mou_cap_io_write_dir_append(c, p, t));
}
void mou_asm_cap_io_write_dir_rename(MouVal *out, MouVal *cap,
                                     MouVal *from, MouVal *to) {
  MouCap c = cap->cap;
  MouStr f = from->s, t = to->s;
  *out = mou_box_result(mou_cap_io_write_dir_rename(c, f, t));
}
void mou_asm_cap_io_write_dir_remove(MouVal *out, MouVal *cap,
                                     MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_write_dir_remove(c, p));
}
void mou_asm_cap_io_read_dir_stat_size(MouVal *out, MouVal *cap,
                                       MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_read_dir_stat_size(c, p));
}
void mou_asm_cap_io_read_dir_stat_mtime(MouVal *out, MouVal *cap,
                                        MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_read_dir_stat_mtime(c, p));
}

void mou_asm_cap_net_request(MouVal *out, MouVal *cap, MouVal *method,
                             MouVal *url, MouVal *body,
                             MouVal *headers) {
  MouCap c = cap->cap;
  MouStr m = method->s, u = url->s, b = body->s;
  MouList h = *(MouList *)headers->ptr;
  *out = mou_box_result(mou_cap_net_request(c, m, u, b, h));
}
void mou_asm_cap_narrow(MouVal *out, MouVal *cap, MouVal *value) {
  MouCap c = cap->cap;
  MouStr v = value->s;
  *out = mou_box_result(mou_cap_narrow(c, v));
}
void mou_asm_deferred_run(int mark, MouVal *result) {
  MouVal r = *result;
  mou_deferred_run(mark, r);
}
int mou_asm_main_result(MouVal *result) {
  MouResult r = *(MouResult *)result->ptr;
  return mou_main_result(r);
}
