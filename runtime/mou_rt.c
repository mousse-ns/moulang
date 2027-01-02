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
#include <sys/file.h> /* flock */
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
int32_t mou_budget_tick = 1;
void mou_budget_init(int64_t cpu_ms, int64_t mem_mb, int64_t net_bytes) {
  mou_budget.cpu_ms_limit = cpu_ms;
  mou_budget.mem_mb_limit = mem_mb;
  mou_budget.net_bytes_limit = net_bytes;
  mou_budget.net_bytes_used = 0;
  mou_budget.mem_bytes_used = 0;
  mou_budget.start_cpu_ms = cpu_now_ms();
  mou_budget_tick = cpu_ms < 0 ? 1073741823 : 1;
}
/* M8: amortized cpu checks. clock_gettime(CLOCK_PROCESS_CPUTIME_ID)
   is not on the vDSO fast path (~0.85us), and checkpoints sit on
   function entry, every while iteration and inside str.find/sort;
   reading the clock at every one made text processing 68x slower
   than Python (BENCH.md). Only every 1024th checkpoint reads the
   clock: overrun detection lags by at most 1023 checkpoints.
   mou_budget_tick starts at 1 when cpu_ms >= 0 so the first check
   runs immediately (cpu_ms: 0 fails fast). */
void mou_budget_check_now(void) {
  if (mou_budget.cpu_ms_limit < 0) {
    mou_budget_tick = 1073741823;
    return;
  }
  mou_budget_tick = 1024;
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
void mou_budget_checkpoint(void) {
  if (mou_budget.cpu_ms_limit < 0) return;
  if (--mou_budget_tick <= 0) mou_budget_check_now();
}

/* M8 runtime diagnostics: compact MouDiagSite pointer overrides the
   legacy globals whenever non-NULL (legacy globals kept for Stage-0
   bootstrap/mouc compatibility). */
const MouDiagSite *mou_diag_site = NULL;
const char *mou_diag_file = "";
int64_t mou_diag_line, mou_diag_col;
static void mou_diag_current(const char **file, int64_t *line, int64_t *col) {
  if (mou_diag_site) {
    *file = mou_diag_site->file ? mou_diag_site->file : "";
    *line = mou_diag_site->line;
    *col = mou_diag_site->col;
  } else {
    *file = mou_diag_file;
    *line = mou_diag_line;
    *col = mou_diag_col;
  }
}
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
  if (!strcmp(code, "E_NET_002"))
    return "fix the session/pager policy arguments to the ranges "
           "in SPEC_FOR_AI.md (attempts, delays, deadline, pages)";
  if (!strcmp(code, "E_NET_003"))
    return "check the pagination protocol: cursor field, items "
           "field, page status, and that the handle is not closed";
  if (!strcmp(code, "E_OPTION_001"))
    return "test option.is_some first, or use option.or with a "
           "fallback value";
  if (!strcmp(code, "E_TIME_002"))
    return "pass sleep_ms a duration in [0, 86400000] milliseconds";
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
  if (!strcmp(code, "E_STR_002"))
    return "match {} placeholders to arguments one for one; "
           "escape literal braces as {{ and }}";
  if (!strcmp(code, "E_ENC_001"))
    return "pass canonical encoded text: base64/hex/url "
           "decoders reject whitespace and bad padding; the "
           "message names the byte offset";
  if (!strcmp(code, "E_GLOB_001"))
    return "use a scope-relative pattern: * and ? stay inside "
           "one component, ** must be a whole component, "
           "[...] is a character class";
  if (!strcmp(code, "E_IO_003"))
    return "pass walk budgets in range: max_depth [1, 64], "
           "max_entries [1, 1000000]";
  if (!strcmp(code, "E_CSV_001"))
    return "check the CSV quoting: a quoted field must close "
           "with a double quote before end of input";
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
static void mou_handles_cleanup(void); /* round 6, defined with io */
_Noreturn void mou_panic_expected(const char *code, const char *message,
                                  const char *expected) {
  const char *dfile;
  int64_t dline, dcol;
  mou_diag_current(&dfile, &dline, &dcol);
  fputs("{\"code\":\"", stderr); fputs(code, stderr);
  fputs("\",\"level\":\"error\",\"file\":\"", stderr);
  json_escape_out(dfile, (int64_t)strlen(dfile));
  fprintf(stderr, "\",\"line\":%lld,\"col\":%lld,\"message\":\"",
          (long long)dline, (long long)dcol);
  json_escape_out(message, (int64_t)strlen(message));
  fputs("\",\"expected\":\"", stderr);
  json_escape_out(expected ? expected : "",
                  (int64_t)strlen(expected ? expected : ""));
  fputs("\",\"fix_hint\":\"", stderr);
  json_escape_out(mou_fix_hint(code), (int64_t)strlen(mou_fix_hint(code)));
  fputs("\",\"candidates\":[],\"retry\":false}\n", stderr);
  mou_handles_cleanup();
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
  mou_handles_cleanup();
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
/* entries being run live in a malloc buffer while check functions
   allocate, so the collector scans active run buffers as roots
   (nested runs form a list) */
typedef struct DeferredRun {
  Deferred *entries;
  int count;
  struct DeferredRun *next;
} DeferredRun;
static DeferredRun *deferred_runs;
void mou_deferred_run(int mark, MouVal result) {
  int count = ndeferred - mark;
  if (count <= 0) return;
  /* take the entries off the stack first: a check may call pure
     functions, which push and run their own deferred checks */
  Deferred *entries = malloc((size_t)count * sizeof(Deferred));
  if (!entries) mou_panic_expected("E_BUDGET", "out of memory", oom_expected());
  memcpy(entries, deferred + mark, (size_t)count * sizeof(Deferred));
  ndeferred = mark;
  DeferredRun run = {entries, count, deferred_runs};
  deferred_runs = &run;
  for (int i = 0; i < count; i++)
    if (!entries[i].check(entries[i].caps, result))
      mou_contract_panic(entries[i].fn, entries[i].contract,
                         entries[i].line, entries[i].col, entries[i].file);
  deferred_runs = run.next;
  free(entries);
}

/* M8 block arena + v1.4 conservative mark-sweep GC, generational
   since v1.8. Bump-allocate from 4MiB blocks instead of a calloc
   per allocation (2.7M callocs when the compiler compiles itself).
   Allocations are 16-byte aligned and zero-filled, as calloc
   guaranteed. Every allocation carries a 16-byte header: capacity,
   then GC state (0 = young, 1 = young marked, 2 = on a free list,
   3 = old, 4 = old dirty/remembered, 5 = old-or-young marked in a
   major collection, 6 = young root-held marked in a minor).
   Until v1.3 values were never freed, so a long batch that churned
   per-line captures grew resident memory without bound (1M lines of
   re.captures: 308MiB RSS) and mem_mb, which counts arena-resident
   bytes, eventually panicked on work whose live set was tiny.
   v1.4 collects: mark from the stack, registers (setjmp), writable
   globals and the malloc'd deferred/limit registries, scanning live
   payloads word by word; unmarked allocations go to size-classed
   free lists for reuse and wholly-dead blocks return to the OS.
   Conservative scanning is sound here because values are immutable,
   pointers are never hidden (no xor/offset encoding; interior
   pointers from str.slice views mark their allocation), there are
   no threads, and every long-lived registry is either a global or
   scanned explicitly. False positives only retain.
   mem_mb keeps its round-6 meaning -- arena-resident bytes -- so a
   churn loop now passes a small budget when its live set is small;
   reuse of a freed block counts nothing, releasing a dead block
   subtracts what its bumps counted. Internal scratch buffers keep
   their explicit free path (mou_scratch_free) into the same lists.
   MOU_GC=off disables collection (operator escape hatch, for A/B
   measurement); MOU_GC_THRESHOLD_KB pins a small threshold so tests
   can force frequent collection. Under AddressSanitizer collection
   is off: scanning stack redzones would trip the sanitizer.

   v1.8 generational split, to stop paying a full mark of a large
   live set (self-compile: 9 full collections, live set to 191MiB,
   GC roughly doubling compile time) for every few MiB of churn.
   New allocations are young (free-list reuse counts as young too).
   A minor collection marks only the young generation: roots are
   the stack/registers, writable globals, the deferred registry
   (entries plus each entry's captures array), limit frames, the
   io/net handle registry (each handle's payload), and the
   remembered set (below). Young survivors promote to old, dead
   young go to the free lists, old allocations are neither marked
   nor swept. A major collection is the v1.4 full mark-sweep over
   both generations (and the only place wholly-dead blocks return
   to the OS); it runs when promotions since the last major exceed
   max(16MiB, old-live/2), or under mem_mb pressure when a minor
   did not free enough (so budget semantics are unchanged: a minor
   never makes a program panic that a full collection would pass).
   Minor trigger: young allocation volume since the last minor
   crossing an adaptive limit (max(8MiB, young-live/2));
   MOU_GC_THRESHOLD_KB pins that limit, so tests still force
   frequent collection.

   Soundness rests on covering every old -> young edge, because a
   minor does not traverse old payloads. Values are immutable and
   a new allocation only points at older ones, so an old -> young
   edge can only be created by mutating an old allocation, or by
   a young container that was promoted while still being built.
   The audit (each site also carries a gc_write_barrier call or a
   note; keep this list current when adding mutation):
   - Remembered set via gc_write_barrier(payload): called after
     every runtime write of a pointer into an arena allocation
     that may already be old. Sites: map treap nodes (persistent
     put/bump/remove/merge path copies, put_in_place/bump_in_place
     in-place relink and value overwrite, rotations), list items
     arrays (push/push_scratch spare-capacity append, sort/sort_by
     result), interned-string table slot insert and rehash chain
     relinks (the table scan only marks slot heads, so each
     relinked entry is remembered itself), json tree
     node/keys/vals (parse builder, put, array, items result),
     map keys/values result arrays, regex AST child links,
     proc argv/envp/candidate arrays, the net pager seen array
     append (the handle scan marks the array, not the cursor
     strings behind an old one), and the asm map
     put_in_place/bump_in_place helpers, which reuse the old
     header box in place and write the new root into it. The barrier records the
     container once (state 3 -> 4); the next minor scans its
     payload as roots, then clears it. A dirty container that was
     scratch-freed or reused meanwhile has state != 4 and is
     skipped, so stale entries only ever retain.
   - Explicit registry scans every collection: deferred entries
     and their captures arrays (the captures array is mutated by
     generated C code before mou_deferred_push, then only read),
     plus the malloc'd entry buffers of deferred runs in progress
     (check functions allocate while sibling entries wait),
     limit frames (no arena pointers, scanned anyway), and every
     io/net handle payload (handles are mutated constantly --
     reader/writer buffers, chunk_items views, pager cursor/seen
     array, session cap strings -- and are reachable only through
     the registry once old; scanning the payload marks the young
     buffers/strings directly). Handle buffers are byte scratch
     except chunk_items, whose views point into the chunk buffer
     the same handle scan marks.
   - Writable globals are scanned every collection, which covers
     global variables, written_paths, the re cache (pattern copy +
     compiled states; states hold no pointers), re pool chunks and
     pike buffers (capture offsets / thread state indices; thread
     caps pointers aim into the pool chunks the same scan marks),
     captures_borrowed static items, json_sort_keys_ctx (aims at a
     json node's keys array, whose young key strings are covered
     by the parse/put barriers), and the interned table head
     (slot inserts carry the barrier above).
   - Root-held young survivors do not promote. A young allocation
     referenced only from the stack/registers at minor time stays
     young (state 6 -> 0) and is rescanned next minor; one that is
     also heap/global/registry-reachable promotes after all, so an
     old container never ends up pointing at a still-young
     allocation past the minor that scanned it. This
     covers construction windows no runtime barrier can see:
     generated C code boxes a struct into a fresh MouVal array
     (_bs) and fills deferred captures (_dc) field by field, and
     boxing a nested field allocates, so a collection can run
     mid-construction with the array reachable only from a stack
     slot -- exactly the reference the conservative root scan
     already relies on to keep it alive at all. It also covers
     runtime builders held in locals (json node, list header,
     treap copy) for the same reason; their heap-only children
     still get barriers. Cost: payloads of root-held young
     allocations are rescanned each minor, amortized by the
     adaptive young limit.
   - Scratch buffers that hold pointers are exactly the barrier
     sites above (list items, json keys/vals, interned table,
     proc arrays) plus chunk_items (handle scan) and sort/unique/
     glob/keys_by_value temporaries, which hold copies/views of
     values still reachable from their source container and are
     scratch-freed before any later allocation could collect
     without the source also being a root; all other scratch is
     bytes or integers. Slice views (interior pointers) mark
     their allocation through the sorted young index in a minor
     and the full index in a major, whichever generation the view
     holder is in, as long as the holder is scanned -- which the
     cases above guarantee. */
#define MOU_ARENA_BLOCK (4u * 1024u * 1024u)
#define MOU_GC_CLASSES 160 /* 4 classes per octave from 16 bytes */
static char *arena_cur, *arena_end;
static void *gc_free_list[MOU_GC_CLASSES];
typedef struct GcBlock {
  char *base;
  size_t size;    /* block bytes from malloc */
  size_t used;    /* bump high-water (current block: arena_cur-base) */
  int64_t counted; /* mem_bytes_used charged by bumps in this block */
  struct GcBlock *next;
} GcBlock;
static GcBlock *gc_blocks, *gc_cur_block;
static int gc_in_progress;
static int64_t gc_threshold = 8 * 1024 * 1024; /* resident, stats/major */
static int gc_env_checked, gc_disabled, gc_threshold_pinned, gc_stats;
static int64_t gc_collections;
/* v1.8 generational state: young allocation volume since the last
   minor and its trigger limit; old live bytes at the last major
   and promotions since, which schedule the next major. The young
   list holds every allocation made since the last collection
   (plus root-held survivors carried over); duplicates from
   scratch-free/reuse are removed when the minor index is built.
   The dirty list is the remembered set: old containers mutated
   since the last collection (state 4), scanned by the next minor. */
static int64_t gc_young_bytes;
static int64_t gc_young_limit = 8 * 1024 * 1024;
static int64_t gc_old_live;
static int64_t gc_promoted_since_major;
static char **gc_young_list;
static size_t gc_young_len, gc_young_cap;
static char **gc_dirty_list;
static size_t gc_dirty_len, gc_dirty_cap;
static int gc_dirty_overflow; /* remembered-set OOM: next collect is major */
static void gc_env_init(void) {
  if (gc_env_checked) return;
  gc_env_checked = 1;
#if defined(__SANITIZE_ADDRESS__)
  gc_disabled = 1;
  return;
#endif
  if (getenv("MOU_GC_STATS")) gc_stats = 1;
  const char *off = getenv("MOU_GC");
  if (off && !strcmp(off, "off")) gc_disabled = 1;
  const char *th = getenv("MOU_GC_THRESHOLD_KB");
  if (th) {
    long kb = strtol(th, NULL, 10);
    if (kb > 0) {
      gc_threshold = kb * 1024;
      gc_young_limit = kb * 1024;
      gc_threshold_pinned = 1;
    }
  }
}
/* write barrier: payload is an arena allocation that was just
   mutated to (possibly) point at a young allocation. Only old
   containers need remembering; young ones are traversed by the
   next minor anyway, root-held ones stay young. */
static void gc_write_barrier(void *payload) {
  if (!payload) return;
  size_t *state = (size_t *)((char *)payload - 8);
  if (*state != 3) return; /* young, free, or already remembered */
  *state = 4;
  if (gc_dirty_len == gc_dirty_cap) {
    gc_dirty_cap = gc_dirty_cap ? gc_dirty_cap * 2 : 256;
    char **nl = realloc(gc_dirty_list, gc_dirty_cap * sizeof(char *));
    if (!nl) { gc_dirty_overflow = 1; return; } /* next collect: major */
    gc_dirty_list = nl;
  }
  gc_dirty_list[gc_dirty_len++] = (char *)payload;
}
/* size class of a capacity/request: ranges [16,20) [20,24) ... four
   per octave, so a block from the next class up always fits */
static int gc_class(size_t n) {
  if (n <= 16) return 0;
  int e = 63 - __builtin_clzll((unsigned long long)n); /* floor log2 */
  size_t step = (size_t)1 << (e - 2);
  int c = (e - 4) * 4 + (int)((n - ((size_t)1 << e)) / step);
  return c < MOU_GC_CLASSES ? c : MOU_GC_CLASSES - 1;
}
static void gc_free_push(void *p) {
  size_t cap = *(size_t *)((char *)p - 16);
  *(size_t *)((char *)p - 8) = 2;
  int c = gc_class(cap);
  *(void **)p = gc_free_list[c];
  gc_free_list[c] = p;
}
static void *gc_free_pop(size_t want) {
  int c = gc_class(want);
  void **link = &gc_free_list[c];
  int scanned = 0;
  while (*link && scanned++ < 64) {
    size_t cap = *(size_t *)((char *)*link - 16);
    if (cap >= want) {
      void *p = *link;
      *link = *(void **)p;
      *(size_t *)((char *)p - 8) = 0;
      return p;
    }
    link = (void **)*link;
  }
  for (int up = c + 1; up < MOU_GC_CLASSES && up <= c + 8; up++) {
    if (gc_free_list[up]) {
      void *p = gc_free_list[up];
      gc_free_list[up] = *(void **)p;
      *(size_t *)((char *)p - 8) = 0;
      return p;
    }
  }
  return NULL;
}
static char *arena_bump(size_t n) {
  size_t want = (n + 15) & ~(size_t)15;
  if (want > (size_t)(arena_end - arena_cur)) {
    size_t block = want > MOU_ARENA_BLOCK ? want : MOU_ARENA_BLOCK;
    char *b = malloc(block);
    if (!b) return NULL;
    GcBlock *gb = malloc(sizeof(GcBlock));
    if (!gb) { free(b); return NULL; }
    if (gc_cur_block) gc_cur_block->used = (size_t)(arena_cur - gc_cur_block->base);
    *gb = (GcBlock){b, block, 0, 0, gc_blocks};
    gc_blocks = gb;
    gc_cur_block = gb;
    arena_cur = b;
    arena_end = b + block;
  }
  char *p = arena_cur;
  arena_cur += want;
  return p;
}
static void mou_gc_collect(int force_major); /* below the allocator */
/* register a fresh allocation (bump or free-list reuse) as young */
static void gc_young_register(void *p) {
  if (gc_disabled) return;
  gc_young_bytes += (int64_t)(*(size_t *)((char *)p - 16) + 16);
  if (gc_young_len == gc_young_cap) {
    gc_young_cap = gc_young_cap ? gc_young_cap * 2 : 8192;
    char **nl = realloc(gc_young_list, gc_young_cap * sizeof(char *));
    if (!nl) { gc_dirty_overflow = 1; return; } /* major next time;
      the allocation itself is still young-state and a major finds
      it by walking blocks, so nothing is lost */
    gc_young_list = nl;
  }
  gc_young_list[gc_young_len++] = (char *)p;
}
static void *mou_alloc_uninit(size_t n) {
  size_t want = n ? n : 1;
  gc_env_init();
  if (!gc_in_progress && !gc_disabled &&
      gc_young_bytes >= gc_young_limit)
    mou_gc_collect(0); /* minor, or major when promotions are due */
  void *p = gc_free_pop(want);
  if (p) { /* reuse: resident bytes already counted, still young */
    gc_young_register(p);
    return p;
  }
  if (mou_budget.mem_mb_limit >= 0) {
    int64_t limit_bytes = mou_budget.mem_mb_limit > INT64_MAX / 1048576
      ? INT64_MAX : mou_budget.mem_mb_limit * 1048576;
    if (n > (size_t)(limit_bytes - mou_budget.mem_bytes_used)) {
      /* last chance: minor, retry reuse, then major before
         panicking, so mem_mb semantics match a full collection */
      if (!gc_in_progress) {
        mou_gc_collect(0);
        p = gc_free_pop(want);
        if (p) { gc_young_register(p); return p; }
        mou_gc_collect(1);
        p = gc_free_pop(want);
        if (p) { gc_young_register(p); return p; }
      }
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
  }
  if (want > SIZE_MAX - 32)
    mou_panic_expected("E_BUDGET", "out of memory", oom_expected());
  size_t actual_cap = (want + 15) & ~(size_t)15;
  char *base = arena_bump(actual_cap + 16);
  if (!base) mou_panic_expected("E_BUDGET", "out of memory", oom_expected());
  *(size_t *)base = actual_cap;
  *(size_t *)(base + 8) = 0;
  p = base + 16;
  mou_budget.mem_bytes_used += (int64_t)n;
  if (gc_cur_block) gc_cur_block->counted += (int64_t)n;
  gc_young_register(p);
  return p;
}
void *mou_alloc(size_t n) {
  size_t want = n ? n : 1;
  void *p = mou_alloc_uninit(n);
  memset(p, 0, want);
  return p;
}
/* return internal scratch to the free list; p must come from
   mou_alloc/mou_alloc_uninit and must not be reachable from any
   Moulang value */
static void mou_scratch_free(void *p, size_t n) {
  (void)n;
  if (!p) return;
  gc_free_push(p);
}
void *mou_dup(const void *p, size_t n) {
  void *q = mou_alloc_uninit(n);
  if (n) memcpy(q, p, n);
  return q;
}
/* grow a reusable scratch buffer to at least `need` bytes: the old
   block returns to the free list, the new one is counted once
   against mem_mb (peak, not per use). Contents are not preserved. */
static void *mou_scratch_grow(void *old, size_t *cap, size_t need) {
  if (*cap >= need) return old;
  size_t ncap = *cap ? *cap : 4096;
  while (ncap < need) ncap *= 2;
  void *nb = mou_alloc_uninit(ncap);
  if (old) mou_scratch_free(old, *cap);
  *cap = ncap;
  return nb;
}

/* ---------- generational conservative mark-sweep collector ---------- */
#include <setjmp.h>
#include <pthread.h>
extern char __data_start, _end; /* writable globals + bss (GNU ld) */
typedef struct { char *start; size_t cap; } GcAlloc;
static GcAlloc *gc_index;      /* allocations in scope, sorted by start */
static size_t gc_index_len, gc_index_cap;
static uintptr_t *gc_start_hash; /* open-address set of alloc starts */
static size_t gc_hash_mask, gc_hash_cap;
static uintptr_t gc_heap_lo, gc_heap_hi;
static char **gc_worklist;
static size_t gc_work_len, gc_work_cap;
static int64_t gc_live_bytes;
static int gc_major_mode;  /* marking both generations */
static int gc_root_held_phase; /* scanning stack/registers in a minor */
static void gc_scan_handles(void); /* defined with the handle registry */
static void gc_mark_alloc(char *start, size_t cap) {
  size_t *state = (size_t *)(start + 8);
  if (gc_major_mode) {
    if (*state != 0 && *state != 3 && *state != 4) return;
    *state = 5;
  } else {
    if (*state == 6 && !gc_root_held_phase) {
      /* root-held but also heap/global/registry-reachable: promote
         after all. Only stack-only young survivors stay young;
         otherwise an old container pointing at a root-held young
         allocation would be scanned once (remembered set) or
         promoted past it, and the next minor would miss the edge.
         Construction windows are stack-only until complete, and
         runtime mutation of a promoted builder carries a barrier,
         so upgrading here keeps those cases sound. */
      *state = 1;
      return; /* already counted and on the worklist */
    }
    if (*state != 0) return; /* old, free, or already marked */
    /* directly stack/register-referenced young survivors stay
       young (construction windows, see the design note above) */
    *state = gc_root_held_phase ? 6 : 1;
  }
  gc_live_bytes += (int64_t)(cap + 16);
  if (gc_work_len == gc_work_cap) {
    gc_work_cap = gc_work_cap ? gc_work_cap * 2 : 4096;
    char **nl = realloc(gc_worklist, gc_work_cap * sizeof(char *));
    if (!nl) return; /* OOM: leak this cycle, never corrupt */
    gc_worklist = nl;
  }
  gc_worklist[gc_work_len++] = start;
}
static void gc_mark_candidate(uintptr_t cand) {
  if (cand < gc_heap_lo || cand >= gc_heap_hi) return;
  /* fast path: most pointers are exact payload starts (header+16) */
  uintptr_t want = cand - 16;
  size_t h = (size_t)((want >> 4) * 0x9E3779B97F4A7C15ULL >> 32) & gc_hash_mask;
  while (gc_start_hash[h]) {
    if (gc_start_hash[h] == want) {
      gc_mark_alloc((char *)want, *(size_t *)want);
      return;
    }
    h = (h + 1) & gc_hash_mask;
  }
  /* interior pointer (str.slice view): binary search the index */
  size_t lo = 0, hi = gc_index_len;
  while (lo < hi) { /* largest start <= cand */
    size_t mid = lo + (hi - lo) / 2;
    if ((uintptr_t)gc_index[mid].start <= cand) lo = mid + 1;
    else hi = mid;
  }
  if (lo == 0) return;
  GcAlloc *a = &gc_index[lo - 1];
  if (cand >= (uintptr_t)a->start + 16 + a->cap) return;
  gc_mark_alloc(a->start, a->cap);
}
static void gc_scan_range(const char *begin, const char *end) {
  uintptr_t p = ((uintptr_t)begin + 7) & ~(uintptr_t)7;
  for (; p + 8 <= (uintptr_t)end; p += 8)
    gc_mark_candidate(*(uintptr_t *)p);
}
static int gc_block_cmp(const void *a, const void *b) {
  const GcBlock *ba = *(GcBlock *const *)a, *bb = *(GcBlock *const *)b;
  return ba->base < bb->base ? -1 : ba->base > bb->base;
}
/* build the start hash over gc_index[0..gc_index_len) */
static int gc_build_hash(void) {
  size_t hash_cap = 1024;
  while (hash_cap < gc_index_len * 2) hash_cap *= 2;
  if (hash_cap > gc_hash_cap) {
    uintptr_t *nh = realloc(gc_start_hash, hash_cap * sizeof(uintptr_t));
    if (!nh) return 0;
    gc_start_hash = nh;
    gc_hash_cap = hash_cap;
  }
  memset(gc_start_hash, 0, hash_cap * sizeof(uintptr_t));
  gc_hash_mask = hash_cap - 1;
  for (size_t i = 0; i < gc_index_len; i++) {
    uintptr_t start = (uintptr_t)gc_index[i].start;
    size_t h = (size_t)((start >> 4) * 0x9E3779B97F4A7C15ULL >> 32)
               & gc_hash_mask;
    while (gc_start_hash[h]) h = (h + 1) & gc_hash_mask;
    gc_start_hash[h] = start;
  }
  return 1;
}
/* scan every root set and traverse marked payloads. Stack and
   registers go first so root-held young allocations are marked
   state 6 before any heap/global path can promote them. */
static void gc_mark_roots(void) {
  gc_live_bytes = 0;
  gc_work_len = 0;
  jmp_buf regs;
  (void)setjmp(regs);
  gc_root_held_phase = !gc_major_mode;
  gc_scan_range((const char *)regs, (const char *)regs + sizeof regs);
  pthread_attr_t attr;
  void *stack_base = NULL;
  size_t stack_size = 0;
  if (pthread_getattr_np(pthread_self(), &attr) == 0) {
    pthread_attr_getstack(&attr, &stack_base, &stack_size);
    pthread_attr_destroy(&attr);
  }
  if (stack_base) {
    char *rsp = (char *)__builtin_frame_address(0) - 8192;
    if (rsp < (char *)stack_base) rsp = (char *)stack_base;
    gc_scan_range(rsp, (char *)stack_base + stack_size);
  }
  gc_root_held_phase = 0;
  gc_scan_range(&__data_start, &_end);
  if (deferred) {
    gc_scan_range((const char *)deferred,
                  (const char *)(deferred + ndeferred));
    /* each entry's captures array: generated code fills it before
       the push and only reads it after, so scan its payload */
    for (int i = 0; i < ndeferred; i++) {
      char *caps = (char *)deferred[i].caps;
      if (caps) gc_scan_range(caps, caps + *(size_t *)(caps - 16));
    }
  }
  for (DeferredRun *run = deferred_runs; run; run = run->next) {
    gc_scan_range((const char *)run->entries,
                  (const char *)(run->entries + run->count));
    for (int i = 0; i < run->count; i++) {
      char *caps = (char *)run->entries[i].caps;
      if (caps) gc_scan_range(caps, caps + *(size_t *)(caps - 16));
    }
  }
  if (limit_frames) gc_scan_range((const char *)limit_frames,
                                  (const char *)(limit_frames + nlimit_frames));
  gc_scan_handles();
  if (!gc_major_mode) {
    /* remembered set: old containers mutated since the last
       collection; scan their payloads for young pointees */
    for (size_t i = 0; i < gc_dirty_len; i++) {
      char *payload = gc_dirty_list[i];
      if (*(size_t *)(payload - 8) != 4) continue; /* freed/reused */
      *(size_t *)(payload - 8) = 3;
      gc_scan_range(payload, payload + *(size_t *)(payload - 16));
    }
  }
  gc_dirty_len = 0;
  /* mark: traverse live payloads */
  while (gc_work_len) {
    char *start = gc_worklist[--gc_work_len];
    size_t cap = *(size_t *)start;
    gc_scan_range(start + 16, start + 16 + cap);
  }
}
static void gc_stats_line(const char *kind, int64_t promoted) {
  if (!gc_stats) return;
  fprintf(stderr,
          "gc #%lld live=%lldKiB resident=%lldKiB threshold=%lldKiB "
          "kind=%s promoted=%lldKiB old=%lldKiB\n",
          (long long)gc_collections, (long long)(gc_live_bytes / 1024),
          (long long)(mou_budget.mem_bytes_used / 1024),
          (long long)(gc_young_limit / 1024), kind,
          (long long)(promoted / 1024),
          (long long)(gc_old_live / 1024));
}
/* minor: mark the young generation only, promote heap-reachable
   survivors, keep root-held survivors young, free the dead young.
   Old allocations are assumed live and are not swept. */
static void gc_collect_minor(void) {
  if (gc_cur_block) gc_cur_block->used = (size_t)(arena_cur - gc_cur_block->base);
  /* index the young generation: sort the young list (radix, the
     list is allocation order, not address order), drop duplicates
     and entries no longer young (scratch-freed or reused) */
  size_t n = gc_young_len;
  if (n > gc_index_cap) {
    size_t ncap = gc_index_cap ? gc_index_cap : 65536;
    while (ncap < n) ncap *= 2;
    GcAlloc *ni = realloc(gc_index, ncap * sizeof(GcAlloc));
    if (!ni) { gc_dirty_overflow = 1; return; } /* major next time */
    gc_index = ni;
    gc_index_cap = ncap;
  }
  uintptr_t *starts = malloc((n ? n : 1) * sizeof(uintptr_t));
  uintptr_t *tmp = malloc((n ? n : 1) * sizeof(uintptr_t));
  if (!starts || !tmp) {
    free(starts); free(tmp);
    gc_dirty_overflow = 1;
    return;
  }
  for (size_t i = 0; i < n; i++)
    starts[i] = (uintptr_t)(gc_young_list[i] - 16);
  /* 3 passes of 16-bit counting sort (addresses are < 2^48) */
  for (int pass = 0; pass < 3; pass++) {
    static size_t count[65536];
    memset(count, 0, sizeof count);
    int shift = pass * 16;
    for (size_t i = 0; i < n; i++) count[(starts[i] >> shift) & 0xFFFF]++;
    size_t sum = 0;
    for (int i = 0; i < 65536; i++) {
      size_t c = count[i];
      count[i] = sum;
      sum += c;
    }
    for (size_t i = 0; i < n; i++)
      tmp[count[(starts[i] >> shift) & 0xFFFF]++] = starts[i];
    uintptr_t *swap = starts;
    starts = tmp;
    tmp = swap;
  }
  gc_index_len = 0;
  for (size_t i = 0; i < n; i++) {
    if (i && starts[i] == starts[i - 1]) continue; /* duplicate */
    char *start = (char *)starts[i];
    if (*(size_t *)(start + 8) != 0) continue; /* no longer young */
    gc_index[gc_index_len++] = (GcAlloc){start, *(size_t *)start};
  }
  free(starts);
  free(tmp);
  gc_heap_lo = UINTPTR_MAX;
  gc_heap_hi = 0;
  for (GcBlock *b = gc_blocks; b; b = b->next) {
    if ((uintptr_t)b->base < gc_heap_lo) gc_heap_lo = (uintptr_t)b->base;
    if ((uintptr_t)(b->base + b->used) > gc_heap_hi)
      gc_heap_hi = (uintptr_t)(b->base + b->used);
  }
  if (!gc_build_hash()) { gc_dirty_overflow = 1; return; }
  gc_major_mode = 0;
  gc_mark_roots();
  /* sweep the young generation only */
  int64_t promoted = 0;
  size_t keep = 0;
  for (size_t i = 0; i < gc_index_len; i++) {
    char *start = gc_index[i].start;
    size_t state = *(size_t *)(start + 8);
    if (state == 1) {
      *(size_t *)(start + 8) = 3; /* promote */
      promoted += (int64_t)(gc_index[i].cap + 16);
    } else if (state == 6) {
      *(size_t *)(start + 8) = 0; /* root-held: stays young */
      gc_young_list[keep++] = start + 16;
    } else {
      gc_free_push(start + 16);
    }
  }
  gc_young_len = keep;
  gc_young_bytes = 0;
  gc_promoted_since_major += promoted;
  if (!gc_threshold_pinned) {
    /* amortize the minor (root scan + young traversal) over churn
       proportional to the live set: young-live/2, or old-live/4
       once the old generation is large (root scans and dirty-set
       scans grow with it), clamped to [8MiB, 64MiB] so resident
       garbage stays bounded */
    int64_t grow = gc_live_bytes / 2;
    if (gc_old_live / 4 > grow) grow = gc_old_live / 4;
    if (grow < 8 * 1024 * 1024) grow = 8 * 1024 * 1024;
    if (grow > 64 * 1024 * 1024) grow = 64 * 1024 * 1024;
    gc_young_limit = grow;
  }
  gc_collections++;
  gc_stats_line("minor", promoted);
}
/* major: the v1.4 full mark-sweep over both generations; the only
   place wholly-dead blocks return to the OS. Survivors are old. */
static void gc_collect_major(void) {
  if (gc_cur_block) gc_cur_block->used = (size_t)(arena_cur - gc_cur_block->base);
  /* index every allocation, blocks in address order */
  size_t nblocks = 0;
  for (GcBlock *b = gc_blocks; b; b = b->next) nblocks++;
  GcBlock **sorted = malloc(nblocks * sizeof(GcBlock *));
  size_t *block_first = malloc(nblocks * sizeof(size_t));
  if (!sorted || !block_first) {
    free(sorted); free(block_first);
    return; /* leak this cycle, never corrupt */
  }
  size_t bi = 0;
  for (GcBlock *b = gc_blocks; b; b = b->next) sorted[bi++] = b;
  qsort(sorted, nblocks, sizeof(GcBlock *), gc_block_cmp);
  gc_index_len = 0;
  gc_heap_lo = (uintptr_t)sorted[0]->base;
  gc_heap_hi = 0;
  for (size_t i = 0; i < nblocks; i++) {
    GcBlock *b = sorted[i];
    block_first[i] = gc_index_len;
    if ((uintptr_t)(b->base + b->used) > gc_heap_hi)
      gc_heap_hi = (uintptr_t)(b->base + b->used);
    for (size_t off = 0; off + 16 <= b->used;) {
      size_t cap = *(size_t *)(b->base + off);
      if (gc_index_len == gc_index_cap) {
        size_t ncap = gc_index_cap ? gc_index_cap * 2 : 65536;
        GcAlloc *ni = realloc(gc_index, ncap * sizeof(GcAlloc));
        if (!ni) { free(sorted); free(block_first); return; }
        gc_index = ni;
        gc_index_cap = ncap;
      }
      gc_index[gc_index_len++] = (GcAlloc){b->base + off, cap};
      off += 16 + cap;
    }
  }
  if (!gc_build_hash()) { free(sorted); free(block_first); return; }
  gc_major_mode = 1;
  gc_mark_roots();
  gc_major_mode = 0;
  /* sweep: rebuild free lists; release wholly-dead non-current blocks */
  memset(gc_free_list, 0, sizeof gc_free_list);
  gc_blocks = NULL;
  for (size_t i = 0; i < nblocks; i++) {
    GcBlock *b = sorted[i];
    size_t first = block_first[i];
    size_t last = i + 1 < nblocks ? block_first[i + 1] : gc_index_len;
    int any_live = 0;
    for (size_t k = first; k < last; k++)
      if (*(size_t *)(gc_index[k].start + 8) == 5) { any_live = 1; break; }
    if (!any_live && b != gc_cur_block) {
      mou_budget.mem_bytes_used -= b->counted;
      free(b->base);
      free(b);
      continue;
    }
    for (size_t k = first; k < last; k++) {
      char *start = gc_index[k].start;
      if (*(size_t *)(start + 8) == 5) *(size_t *)(start + 8) = 3;
      else gc_free_push(start + 16);
    }
    b->next = gc_blocks;
    gc_blocks = b;
  }
  free(sorted);
  free(block_first);
  gc_young_len = 0;
  gc_young_bytes = 0;
  gc_old_live = gc_live_bytes;
  gc_promoted_since_major = 0;
  gc_dirty_overflow = 0;
  if (!gc_threshold_pinned) {
    int64_t grow = gc_live_bytes / 2;
    if (grow < 8 * 1024 * 1024) grow = 8 * 1024 * 1024;
    gc_threshold = mou_budget.mem_bytes_used + grow;
  }
  gc_collections++;
  gc_stats_line("major", 0);
}
static void mou_gc_collect(int force_major) {
  if (gc_in_progress) return;
  gc_env_init();
  if (gc_disabled || !gc_blocks) return;
  gc_in_progress = 1;
  int64_t major_interval = gc_old_live / 2;
  if (major_interval < 16 * 1024 * 1024)
    major_interval = 16 * 1024 * 1024;
  if (force_major || gc_dirty_overflow ||
      gc_promoted_since_major >= major_interval)
    gc_collect_major();
  else
    gc_collect_minor();
  gc_in_progress = 0;
}

/* ---------- Str ---------- */
MouStr mou_str_lit(const char *data, int64_t len) {
  MouStr s = {data, len};
  return s;
}
MouStr mou_str_concat(MouStr a, MouStr b) {
  char *buf = mou_alloc_uninit((size_t)(a.len + b.len) + 1);
  if (a.len) memcpy(buf, a.data, (size_t)a.len);
  if (b.len) memcpy(buf + a.len, b.data, (size_t)b.len);
  buf[a.len + b.len] = 0;
  MouStr s = {buf, a.len + b.len};
  return s;
}
int mou_str_cmp(MouStr a, MouStr b) {
  if (a.data == b.data && a.len == b.len) return 0;
  int64_t n = a.len < b.len ? a.len : b.len;
  int c = n ? memcmp(a.data, b.data, (size_t)n) : 0;
  if (c) return c;
  if (a.len < b.len) return -1;
  if (a.len > b.len) return 1;
  return 0;
}
int mou_str_eq(MouStr a, MouStr b) {
  if (a.len != b.len) return 0;
  if (a.data == b.data || a.len == 0) return 1;
  return memcmp(a.data, b.data, (size_t)a.len) == 0;
}

static MouStr str_from_buf(const char *buf) {
  int64_t len = (int64_t)strlen(buf);
  char *copy = mou_alloc_uninit((size_t)len + 1);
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
   so it is total: lexer/parser code never panics on a slice.
   Round 6: slice/trim/char_slice (and therefore split fields and
   regex captures) return views into the parent string instead of
   copies. Str is length-based everywhere in the runtime (nothing
   assumes NUL termination), and arena strings are immutable and
   never freed, so value semantics are unchanged; the only new
   observable is lifetime coupling to a borrowed stream line --
   a slice of a Reader line is invalidated with the line, exactly
   like the line itself (see SPEC_FOR_AI.md streaming section).
   str.copy is the explicit owned-copy entry. */
MouStr mou_str_slice(MouStr s, int64_t start, int64_t end) {
  if (start < 0) start = 0;
  if (end > s.len) end = s.len;
  if (start > s.len) start = s.len;
  if (end < start) end = start;
  MouStr r = {s.data + start, end - start};
  return r;
}
MouStr mou_str_copy(MouStr s) {
  char *buf = mou_alloc_uninit((size_t)s.len + 1);
  if (s.len) memcpy(buf, s.data, (size_t)s.len);
  buf[s.len] = 0;
  MouStr r = {buf, s.len};
  return r;
}
/* generality round 5: code-point view of Str. The byte view stays
   primary (.len, str.slice/find/byte_at, pad widths are bytes);
   char_len/char_slice count Unicode code points for text metrics
   (a Chinese log line's character count, truncation that never
   splits a character). A valid UTF-8 sequence is one unit; an
   invalid byte (bad lead, bad/truncated continuation, overlong,
   surrogate, above U+10FFFF) is one unit of one byte, so counting
   is total and char_slice of a valid string is always valid.
   Combining marks / grapheme clusters are NOT merged: one code
   point is one unit, documented in SPEC_FOR_AI.md. */
static int utf8_unit_len(const unsigned char *p, int64_t avail) {
  unsigned char c = p[0];
  if (c < 0x80) return 1;
  int need;
  unsigned char lo = 0x80, hi = 0xBF;
  if (c >= 0xC2 && c <= 0xDF) need = 2;
  else if (c == 0xE0) { need = 3; lo = 0xA0; }
  else if (c >= 0xE1 && c <= 0xEC) need = 3;
  else if (c == 0xED) { need = 3; hi = 0x9F; }
  else if (c >= 0xEE && c <= 0xEF) need = 3;
  else if (c == 0xF0) { need = 4; lo = 0x90; }
  else if (c >= 0xF1 && c <= 0xF3) need = 4;
  else if (c == 0xF4) { need = 4; hi = 0x8F; }
  else return 1; /* continuation, C0/C1 overlong lead, F5..FF */
  if (avail < need) return 1;
  if (p[1] < lo || p[1] > hi) return 1;
  for (int i = 2; i < need; i++)
    if (p[i] < 0x80 || p[i] > 0xBF) return 1;
  return need;
}
int64_t mou_str_char_len(MouStr s) {
  int64_t n = 0, i = 0;
  while (i < s.len) {
    i += utf8_unit_len((const unsigned char *)s.data + i, s.len - i);
    n++;
    if ((n & 4095) == 0) mou_budget_checkpoint();
  }
  return n;
}
MouStr mou_str_char_slice(MouStr s, int64_t start, int64_t end) {
  if (start < 0) start = 0;
  if (end < start) end = start;
  int64_t ci = 0, i = 0, byte_start = -1, byte_end = -1;
  while (i < s.len) {
    if (ci == start) byte_start = i;
    if (ci == end) { byte_end = i; break; }
    i += utf8_unit_len((const unsigned char *)s.data + i, s.len - i);
    ci++;
  }
  if (byte_start < 0) byte_start = s.len;
  if (byte_end < 0) byte_end = s.len;
  if (byte_end < byte_start) byte_end = byte_start;
  MouStr r = {s.data + byte_start, byte_end - byte_start};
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
/* last index >= start where needle occurs, else -1; start clamps
   to [0, len]; empty needle matches at len (the end position,
   symmetric to find's clamp(start) at the other end); a needle
   longer than the haystack never matches. Byte offsets, like find. */
int64_t mou_str_rfind(MouStr hay, MouStr needle, int64_t start) {
  if (start < 0) start = 0;
  if (start > hay.len) start = hay.len;
  if (needle.len == 0) return hay.len;
  int64_t last = hay.len - needle.len;
  if (last < start) return -1;
  int64_t i = last;
  while (i >= start) {
    if ((i & 4095) == 0) mou_budget_checkpoint();
    if (hay.data[i] == needle.data[0] &&
        (needle.len == 1 ||
         !memcmp(hay.data + i, needle.data, (size_t)needle.len)))
      return i;
    i--;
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
typedef struct Interned { MouStr s; uint64_t hash; struct Interned *next; } Interned;
static Interned **interned_tab;
static size_t interned_cap, interned_count;
static uint64_t mou_fnv1a64(const char *data, int64_t len) {
  uint64_t h = 1469598103934665603ULL;
  for (int64_t i = 0; i < len; i++) {
    h ^= (unsigned char)data[i];
    h *= 1099511628211ULL;
  }
  return h;
}
MouStr mou_str_intern(MouStr s) {
  if (!interned_tab) {
    interned_cap = 1024;
    interned_tab = mou_alloc(sizeof(Interned *) * interned_cap);
  } else if (interned_count * 4 >= interned_cap * 3) {
    size_t ncap = interned_cap * 2;
    Interned **nt = mou_alloc(sizeof(Interned *) * ncap);
    size_t mask = ncap - 1;
    for (size_t i = 0; i < interned_cap; i++) {
      Interned *e = interned_tab[i];
      while (e) {
        Interned *nx = e->next;
        size_t slot = (size_t)e->hash & mask;
        e->next = nt[slot];
        /* rehash relinks old entries onto possibly young ones;
           the new table scan only marks slot heads, so each
           relinked entry needs its own remembered-set entry */
        gc_write_barrier(e);
        nt[slot] = e;
        e = nx;
      }
    }
    mou_scratch_free(interned_tab, sizeof(Interned *) * interned_cap);
    interned_tab = nt;
    interned_cap = ncap;
  }
  uint64_t h = mou_fnv1a64(s.data, s.len);
  size_t slot = (size_t)h & (interned_cap - 1);
  for (Interned *e = interned_tab[slot]; e; e = e->next)
    if (e->hash == h && e->s.len == s.len &&
        (e->s.data == s.data || s.len == 0 ||
         !memcmp(e->s.data, s.data, (size_t)s.len)))
      return e->s;
  char *copy = mou_alloc_uninit((size_t)s.len + 1);
  if (s.len) memcpy(copy, s.data, (size_t)s.len);
  copy[s.len] = 0;
  Interned *e = mou_alloc_uninit(sizeof(Interned));
  e->s = (MouStr){copy, s.len};
  e->hash = h;
  e->next = interned_tab[slot];
  interned_tab[slot] = e;
  gc_write_barrier(interned_tab);
  interned_count++;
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
    char *buf = mou_alloc_uninit((size_t)total + 1);
    int64_t at = 0;
    for (int64_t i = 0; i <= s.len; i++) {
      if (to.len) memcpy(buf + at, to.data, (size_t)to.len);
      at += to.len;
      if (i < s.len) buf[at++] = s.data[i];
    }
    buf[total] = 0;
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
  char *buf = mou_alloc_uninit((size_t)total + 1);
  int64_t at = 0;
  pos = 0;
  for (;;) {
    int64_t hit = mou_str_find(s, from, pos);
    if (hit < 0) break;
    if (hit > pos) memcpy(buf + at, s.data + pos, (size_t)(hit - pos));
    at += hit - pos;
    if (to.len) memcpy(buf + at, to.data, (size_t)to.len);
    at += to.len;
    pos = hit + from.len;
  }
  if (s.len > pos) memcpy(buf + at, s.data + pos, (size_t)(s.len - pos));
  buf[total] = 0;
  MouStr r = {buf, total};
  return r;
}
static MouStr str_case_fold(MouStr s, int upper) {
  char *buf = mou_alloc_uninit((size_t)s.len + 1);
  for (int64_t i = 0; i < s.len; i++) {
    unsigned char c = (unsigned char)s.data[i];
    if (upper && c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
    if (!upper && c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
    buf[i] = (char)c;
  }
  buf[s.len] = 0;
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
  gc_write_barrier(n);
  gc_write_barrier(l);
  return l;
}
static MouMapNode *map_rotate_l(MouMapNode *n) {
  MouMapNode *r = n->r;
  n->r = r->l;
  r->l = n;
  gc_write_barrier(n);
  gc_write_barrier(r);
  return r;
}
/* persistent insert/update; *added set when the key is new;
   key bytes are copied on insert so borrowed stream views remain valid */
static MouMapNode *map_put_rec(MouMapNode *n, MouStr key, MouVal v,
                               uint64_t prio, int *added) {
  if (!n) {
    MouMapNode *c = mou_alloc(sizeof(MouMapNode));
    c->key = mou_str_copy(key);
    c->val = v;
    c->prio = prio;
    *added = 1;
    gc_write_barrier(c);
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
    gc_write_barrier(c);
    if (c->l->prio > c->prio) return map_rotate_r(c);
  } else {
    c->r = map_put_rec(n->r, key, v, prio, added);
    gc_write_barrier(c);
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
  gc_write_barrier(xs.items);
  return xs;
}
static int val_cmp(MouVal a, MouVal b) {
  if (a.tag == MOU_TAG_STR && b.tag == MOU_TAG_STR)
    return mou_str_cmp(a.s, b.s);
  if (a.i < b.i) return -1;
  if (a.i > b.i) return 1;
  return 0;
}
static MouList mou_list_push_scratch(MouList xs, MouVal v) {
  if (xs.len == xs.cap) {
    int64_t ncap = xs.cap ? xs.cap * 2 : 8;
    MouVal *items = mou_alloc_uninit(sizeof(MouVal) * (size_t)ncap);
    if (xs.len) memcpy(items, xs.items, sizeof(MouVal) * (size_t)xs.len);
    if (xs.items)
      mou_scratch_free(xs.items, sizeof(MouVal) * (size_t)xs.cap);
    xs.items = items;
    xs.cap = ncap;
  }
  xs.items[xs.len++] = v;
  gc_write_barrier(xs.items);
  return xs;
}
/* stable ping-pong merge sort of a copy; element type is Int or Str (sema) */
static void sort_pp(MouVal *a, MouVal *tmp, int64_t lo, int64_t hi,
                    int dst_is_a) {
  int64_t len = hi - lo;
  if (len <= 1) {
    if (len == 1 && !dst_is_a) tmp[lo] = a[lo];
    return;
  }
  int64_t mid = lo + len / 2;
  sort_pp(a, tmp, lo, mid, !dst_is_a);
  sort_pp(a, tmp, mid, hi, !dst_is_a);
  MouVal *src = dst_is_a ? tmp : a;
  MouVal *dst = dst_is_a ? a : tmp;
  int64_t i = lo, j = mid, k = lo;
  while (i < mid && j < hi)
    dst[k++] = val_cmp(src[i], src[j]) <= 0 ? src[i++] : src[j++];
  if (i < mid)
    memcpy(dst + k, src + i, sizeof(MouVal) * (size_t)(mid - i));
  else if (j < hi)
    memcpy(dst + k, src + j, sizeof(MouVal) * (size_t)(hi - j));
  mou_budget_checkpoint();
}
MouList mou_list_sort(MouList xs) {
  MouList r = mou_list_new();
  if (xs.len == 0) return r;
  size_t bytes = sizeof(MouVal) * (size_t)xs.len;
  r.items = mou_alloc_uninit(bytes);
  memcpy(r.items, xs.items, bytes);
  r.len = r.cap = xs.len;
  if (xs.len > 1) {
    MouVal *tmp = mou_alloc_uninit(bytes);
    sort_pp(r.items, tmp, 0, r.len, 1);
    mou_scratch_free(tmp, bytes);
  }
  gc_write_barrier(r.items);
  return r;
}
/* M8 list.sort_by(xs, keys): stable sort of xs by parallel Int/Str
   keys of the same length (Top-N ranking without a selection loop;
   negate Int keys for descending). Length mismatch is a structured
   panic, never silent truncation. */
static void sort_by_pp(MouVal *a, MouVal *keys, MouVal *tmp, MouVal *ktmp,
                       int64_t lo, int64_t hi, int dst_is_a) {
  int64_t len = hi - lo;
  if (len <= 1) {
    if (len == 1 && !dst_is_a) { tmp[lo] = a[lo]; ktmp[lo] = keys[lo]; }
    return;
  }
  int64_t mid = lo + len / 2;
  sort_by_pp(a, keys, tmp, ktmp, lo, mid, !dst_is_a);
  sort_by_pp(a, keys, tmp, ktmp, mid, hi, !dst_is_a);
  MouVal *sa = dst_is_a ? tmp : a, *sk = dst_is_a ? ktmp : keys;
  MouVal *da = dst_is_a ? a : tmp, *dk = dst_is_a ? keys : ktmp;
  int64_t i = lo, j = mid, k = lo;
  while (i < mid && j < hi) {
    if (val_cmp(sk[i], sk[j]) <= 0) {
      da[k] = sa[i]; dk[k] = sk[i]; i++;
    } else {
      da[k] = sa[j]; dk[k] = sk[j]; j++;
    }
    k++;
  }
  if (i < mid) {
    size_t n = (size_t)(mid - i);
    memcpy(da + k, sa + i, sizeof(MouVal) * n);
    memcpy(dk + k, sk + i, sizeof(MouVal) * n);
  } else if (j < hi) {
    size_t n = (size_t)(hi - j);
    memcpy(da + k, sa + j, sizeof(MouVal) * n);
    memcpy(dk + k, sk + j, sizeof(MouVal) * n);
  }
  mou_budget_checkpoint();
}
MouList mou_list_sort_by(MouList xs, MouList keys) {
  if (xs.len != keys.len)
    mou_panic("E_INDEX_001",
              "list.sort_by: keys length does not match list length");
  MouList r = mou_list_new();
  if (xs.len == 0) return r;
  size_t bytes = sizeof(MouVal) * (size_t)xs.len;
  r.items = mou_alloc_uninit(bytes);
  memcpy(r.items, xs.items, bytes);
  r.len = r.cap = xs.len;
  if (xs.len > 1) {
    MouVal *kcopy = mou_alloc_uninit(bytes);
    memcpy(kcopy, keys.items, bytes);
    MouVal *tmp = mou_alloc_uninit(bytes);
    MouVal *ktmp = mou_alloc_uninit(bytes);
    sort_by_pp(r.items, kcopy, tmp, ktmp, 0, r.len, 1);
    mou_scratch_free(kcopy, bytes);
    mou_scratch_free(tmp, bytes);
    mou_scratch_free(ktmp, bytes);
  }
  gc_write_barrier(r.items);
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
    r.items = mou_alloc_uninit(sizeof(MouVal) * (size_t)(end - start));
    memcpy(r.items, xs.items + start,
           sizeof(MouVal) * (size_t)(end - start));
    r.len = r.cap = end - start;
  }
  return r;
}
MouList mou_list_reverse(MouList xs) {
  MouList r = mou_list_new();
  if (xs.len > 0) {
    r.items = mou_alloc_uninit(sizeof(MouVal) * (size_t)xs.len);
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
    r.items = mou_alloc_uninit(sizeof(MouVal) * (size_t)(xs.len - 1));
    if (idx > 0) memcpy(r.items, xs.items, sizeof(MouVal) * (size_t)idx);
    if (xs.len - idx - 1 > 0)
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
    r = mou_list_push_scratch(r, mou_box_str(mou_str_slice(s, start, i)));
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
  r.items = mou_alloc_uninit(sizeof(MouVal) * (size_t)m.len);
  r.cap = m.len;
  mou_map_foreach((MouMapNode *)m.root, map_keys_cb, &r);
  gc_write_barrier(r.items);
  return r; /* inorder: already ascending, no sort pass */
}
/* M8 str.split / str.join (List<Str>) */
MouList mou_str_split(MouStr s, MouStr sep) {
  MouList r = mou_list_new();
  if (sep.len == 0) {
    r = mou_list_push_scratch(r, mou_box_str(s));
    return r;
  }
  int64_t pos = 0;
  for (;;) {
    int64_t at = mou_str_find(s, sep, pos);
    if (at < 0) {
      r = mou_list_push_scratch(r, mou_box_str(mou_str_slice(s, pos, s.len)));
      return r;
    }
    r = mou_list_push_scratch(r, mou_box_str(mou_str_slice(s, pos, at)));
    pos = at + sep.len;
  }
}
MouStr mou_str_join(MouList xs, MouStr sep) {
  int64_t total = 0;
  for (int64_t i = 0; i < xs.len; i++) {
    total += xs.items[i].s.len;
    if (i) total += sep.len;
  }
  char *buf = mou_alloc_uninit((size_t)total + 1);
  int64_t at = 0;
  for (int64_t i = 0; i < xs.len; i++) {
    if (i && sep.len) {
      memcpy(buf + at, sep.data, (size_t)sep.len);
      at += sep.len;
    }
    if (xs.items[i].s.len) {
      memcpy(buf + at, xs.items[i].s.data, (size_t)xs.items[i].s.len);
      at += xs.items[i].s.len;
    }
  }
  buf[total] = 0;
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
/* round 7: unwrap for Option<T> whose T has no constructible
   fallback (Response, Lock, handles): option.or cannot be
   written for those. Panics E_OPTION_001 on none, like an
   out-of-range index; guard with option.is_some. */
MouVal mou_option_unwrap(MouOption o) {
  if (!o.has)
    mou_panic("E_OPTION_001", "option.unwrap called on none()");
  return o.val;
}
/* M6: branch on a Result without propagating it (the compiler must
   map io/proc failures to its own diagnostics). Symmetric to
   option.or; the value itself is still taken with ? after the test. */
int mou_result_is_ok(MouResult r) { return r.ok; }
/* v1.15: tolerating default without propagating: Ok yields the
   value, Err yields the fallback (always evaluated by the caller,
   symmetric to option.or). is_ok/error stay the branch/inspect
   entries; or is the value-with-default entry. */
MouVal mou_result_or(MouResult r, MouVal fallback) {
  return r.ok ? r.val : fallback;
}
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
  mou_diag_current(&mou_err_file, &mou_err_line, &mou_err_col);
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
  char tmp[64];
  char *buf = s.len < (int64_t)sizeof tmp
    ? tmp
    : mou_alloc_uninit((size_t)s.len + 1);
  memcpy(buf, s.data, (size_t)s.len);
  buf[s.len] = 0;
  double v = strtod(buf, NULL);
  if (buf != tmp) mou_scratch_free(buf, (size_t)s.len + 1);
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
/* round 5: a net.proxy capability packs "host\nproxy-url" into
   scope; diagnostics must only ever show the host part (the proxy
   URL may carry credentials) */
static void cap_display_scope(MouCap cap, char *buf, size_t cap_buf) {
  /* stream/lock handles pack a state pointer in scope, not a string */
  if (cap.kind && (!strcmp(cap.kind, "io.reader") ||
                   !strcmp(cap.kind, "io.writer") ||
                   !strcmp(cap.kind, "io.atomic_writer") ||
                   !strcmp(cap.kind, "io.lock") ||
                   !strcmp(cap.kind, "net.session") ||
                   !strcmp(cap.kind, "net.pager"))) {
    snprintf(buf, cap_buf, "<%s handle>", cap.kind);
    return;
  }
  const char *scope = cap.scope ? cap.scope : "";
  size_t len = strlen(scope);
  if (cap.kind && !strcmp(cap.kind, "net.proxy")) {
    const char *nl = strchr(scope, '\n');
    if (nl) len = (size_t)(nl - scope);
  }
  if (len >= cap_buf) len = cap_buf - 1;
  memcpy(buf, scope, len);
  buf[len] = 0;
}
static MouResult cap_kind_err(MouCap cap, const char *want) {
  char msg[1024], scope[512];
  cap_display_scope(cap, scope, sizeof scope);
  snprintf(msg, sizeof msg,
           "capability kind mismatch: attempted %s operation on a "
           "'%s' capability (scope '%s')",
           want, cap.kind ? cap.kind : "?", scope);
  return mou_err_result_expected("E_CAP_001", msg, scope);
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
  struct stat st;
  size_t capb = 65536, len = 0;
  int have_size = (fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) &&
                   st.st_size > 0);
  if (have_size) capb = (size_t)st.st_size + 1;
  char *buf = mou_alloc_uninit(capb);
  if (have_size) {
    while (len < (size_t)st.st_size) {
      size_t want = (size_t)st.st_size - len;
      if (want > 1048576) want = 1048576;
      size_t got = fread(buf + len, 1, want, f);
      len += got;
      mou_budget_checkpoint();
      if (got < want) break;
    }
  }
  int need_more = !have_size;
  if (have_size && !feof(f) && !ferror(f)) {
    int probe = fgetc(f);
    if (probe != EOF) {
      ungetc(probe, f);
      need_more = 1;
    }
  }
  if (need_more) {
    for (;;) {
      if (len + 65536 + 1 > capb) {
        size_t oldcap = capb;
        capb *= 2;
        if (capb < len + 65536 + 1) capb = len + 65536 + 1;
        char *nb = mou_alloc_uninit(capb);
        if (len) memcpy(nb, buf, len);
        mou_scratch_free(buf, oldcap);
        buf = nb;
      }
      size_t got = fread(buf + len, 1, 65536, f);
      len += got;
      mou_budget_checkpoint();
      if (got < 65536) break;
    }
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
static char *io_dir_join_real(const char *dir, MouStr path, int for_write,
                              char *dir_real_out, int *have_dir_real) {
  if (have_dir_real) *have_dir_real = 0;
  if (path.len == 0 || path.data[0] == '/' ||
      (path.len > 0 && memchr(path.data, '\0', (size_t)path.len)))
    return NULL;
  /* lexical normalization of the relative path */
  char rel_stack[512];
  char *rel = path.len < (int64_t)sizeof rel_stack
    ? rel_stack
    : mou_alloc_uninit((size_t)path.len + 1);
  memcpy(rel, path.data, (size_t)path.len);
  rel[path.len] = 0;
  const char *comps[256];
  int ncomp = 0;
  char *save = NULL;
  for (char *tok = strtok_r(rel, "/", &save); tok;
       tok = strtok_r(NULL, "/", &save)) {
    if (!strcmp(tok, ".")) continue;
    if (!strcmp(tok, "..")) {
      if (ncomp == 0) {
        if (rel != rel_stack) mou_scratch_free(rel, (size_t)path.len + 1);
        return NULL; /* escapes the directory */
      }
      ncomp--;
      continue;
    }
    if (ncomp >= 256) {
      if (rel != rel_stack) mou_scratch_free(rel, (size_t)path.len + 1);
      return NULL;
    }
    comps[ncomp++] = tok;
  }
  if (ncomp == 0) {
    if (rel != rel_stack) mou_scratch_free(rel, (size_t)path.len + 1);
    return NULL; /* the directory itself is not a file */
  }
  size_t dlen = strlen(dir);
  int need_slash = (dlen == 0 || dir[dlen - 1] != '/');
  size_t need = dlen + (size_t)need_slash + 1;
  size_t clens[256];
  for (int i = 0; i < ncomp; i++) {
    clens[i] = strlen(comps[i]);
    need += clens[i] + (i ? 1u : 0u);
  }
  char *joined = mou_alloc_uninit(need);
  memcpy(joined, dir, dlen);
  size_t at = dlen;
  if (need_slash) joined[at++] = '/';
  for (int i = 0; i < ncomp; i++) {
    if (i) joined[at++] = '/';
    memcpy(joined + at, comps[i], clens[i]);
    at += clens[i];
  }
  joined[at] = 0;
  if (rel != rel_stack) mou_scratch_free(rel, (size_t)path.len + 1);
  /* symlink containment when resolvable */
  char dir_real_local[PATH_MAX], tgt_real[PATH_MAX];
  char *dir_real = dir_real_out ? dir_real_out : dir_real_local;
  if (realpath(dir, dir_real)) {
    if (have_dir_real) *have_dir_real = 1;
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
static char *io_dir_join(const char *dir, MouStr path, int for_write) {
  return io_dir_join_real(dir, path, for_write, NULL, NULL);
}
/* Round 6 permission fix: io_dir_join(for_write) checked the
   parent directory's realpath, but a final-component symlink
   inside the scope pointing outside was followed by fopen, so
   write/append escaped the declared scope (probe-verified).
   Writing through a symlink is now allowed only when the
   resolved target stays inside the scope, matching read.
   rename/remove act on the link itself and stay as they were;
   atomic write replaces the link itself (rename), never follows. */
static int io_dir_target_inside_real(const char *dir, const char *joined,
                                     const char *pre_dir_real,
                                     int have_dir_real) {
  char dir_real_local[PATH_MAX], tgt_real[PATH_MAX];
  const char *dir_real = pre_dir_real;
  if (!have_dir_real) {
    if (!realpath(dir, dir_real_local)) return 1; /* fopen will fail later */
    dir_real = dir_real_local;
  }
  if (!realpath(joined, tgt_real)) return 1; /* does not exist yet */
  size_t dl = strlen(dir_real);
  return !strcmp(tgt_real, dir_real) ||
    (strncmp(tgt_real, dir_real, dl) == 0 &&
     (dl == 1 || tgt_real[dl] == '/'));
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
  char dir_real[PATH_MAX];
  int have_dir_real = 0;
  char *joined = io_dir_join_real(cap.scope, path, 1, dir_real, &have_dir_real);
  if (!joined || !io_dir_target_inside_real(cap.scope, joined, dir_real, have_dir_real))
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
    names = mou_list_push_scratch(names,
                                  mou_box_str(str_from_buf(ent->d_name)));
  }
  closedir(d);
  return mou_result_ok(mou_box_list(mou_list_sort(names)));
}


/* Round 8 IoReadDir.walk: recursive listing inside the scope.
   Returns scope-relative paths (usable directly with read/
   rename/remove), files, directories and symlinks alike, sorted
   ascending; the start directory itself is not included.
   max_depth bounds descent (1 = direct children only; deeper
   entries are out of the declared search bound, not an error),
   max_entries is a budget: exceeding it is Err E_BUDGET with no
   partial list, never a silent truncation. Symlinks are listed
   but never followed -- a symlinked directory (inside or outside
   the scope) is not descended, so cycles and link escapes cannot
   leak names from outside; the start path itself is containment
   re-checked exactly like list_dir (lexical + realpath), and
   descent uses openat(O_NOFOLLOW) so a directory swapped for a
   symlink mid-walk is refused instead of followed. An unreadable
   or vanished entry fails the whole walk with E_IO_002. One
   io.read @limit charge per walk call; max_entries is the bound
   on the work inside it. */
typedef struct {
  MouList list;
  int64_t count;
  int64_t max_depth;
  int64_t max_entries;
  int failed;
  MouResult err;
} WalkState;
static void walk_fail(WalkState *w, MouResult err) {
  if (!w->failed) { w->failed = 1; w->err = err; }
}
static void walk_dir(WalkState *w, int fd, const char *prefix,
                     int64_t depth) {
  DIR *d = fdopendir(fd);
  if (!d) {
    close(fd);
    walk_fail(w, mou_err_result("E_IO_002",
                                "walk: cannot open directory"));
    return;
  }
  int dfd = dirfd(d);
  size_t plen = strlen(prefix);
  struct dirent *ent;
  while (!w->failed && (ent = readdir(d)) != NULL) {
    if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
      continue;
    mou_budget_checkpoint();
    w->count++;
    if (w->count > w->max_entries) {
      char msg[256], exp[128];
      snprintf(msg, sizeof msg,
               "walk entry budget exceeded: more than %lld entries "
               "under the scope (raise max_entries or narrow the "
               "start directory)",
               (long long)w->max_entries);
      snprintf(exp, sizeof exp, "walk max_entries <= %lld",
               (long long)w->max_entries);
      walk_fail(w, mou_err_result_expected("E_BUDGET", msg, exp));
      break;
    }
    size_t nlen = strlen(ent->d_name);
    size_t rlen = plen ? (plen + 1 + nlen) : nlen;
    char *rel = mou_alloc_uninit(rlen + 1);
    if (plen) {
      memcpy(rel, prefix, plen);
      rel[plen] = '/';
      memcpy(rel + plen + 1, ent->d_name, nlen);
    } else {
      memcpy(rel, ent->d_name, nlen);
    }
    rel[rlen] = 0;
    MouStr rel_s = {rel, (int64_t)rlen};
    w->list = mou_list_push_scratch(w->list, mou_box_str(rel_s));
    if (depth < w->max_depth) {
      struct stat st;
      if (fstatat(dfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        char msg[512];
        snprintf(msg, sizeof msg, "walk: cannot stat '%s'", rel);
        walk_fail(w, mou_err_result("E_IO_002", msg));
        break;
      }
      if (S_ISDIR(st.st_mode)) {
        int sub = openat(dfd, ent->d_name,
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (sub < 0) {
          char msg[512];
          snprintf(msg, sizeof msg,
                   "walk: cannot open directory '%s'", rel);
          walk_fail(w, mou_err_result("E_IO_002", msg));
          break;
        }
        walk_dir(w, sub, rel, depth + 1);
      }
      /* symlinks (S_ISLNK under NOFOLLOW) are listed above and
         never descended, wherever they point */
    }
  }
  closedir(d);
}
MouResult mou_cap_io_read_dir_walk(MouCap cap, MouStr path,
                                   int64_t max_depth,
                                   int64_t max_entries) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return cap_kind_err(cap, "io.read_dir");
  if (max_depth < 1 || max_depth > 64 || max_entries < 1 ||
      max_entries > 1000000) {
    char msg[256];
    snprintf(msg, sizeof msg,
             "walk: max_depth %lld / max_entries %lld out of range",
             (long long)max_depth, (long long)max_entries);
    return mou_err_result_expected(
      "E_IO_003", msg,
      "max_depth in [1, 64] and max_entries in [1, 1000000]");
  }
  const char *dir = cap.scope;
  char *joined = NULL;
  /* returned paths are scope-relative, so the prefix is the
     lexically normalized start path ("" for the scope root) */
  char *prefix = (char *)"";
  if (!(path.len == 1 && path.data[0] == '.')) {
    joined = io_dir_join(cap.scope, path, 0);
    if (!joined)
      return cap_path_escape_err("io.read_dir", cap.scope, path);
    dir = joined;
    char rel_stack[512];
    char *rel = path.len < (int64_t)sizeof rel_stack
      ? rel_stack
      : mou_alloc_uninit((size_t)path.len + 1);
    memcpy(rel, path.data, (size_t)path.len);
    rel[path.len] = 0;
    const char *comps[256];
    int ncomp = 0;
    char *save = NULL;
    for (char *tok = strtok_r(rel, "/", &save); tok;
         tok = strtok_r(NULL, "/", &save)) {
      if (!strcmp(tok, ".")) continue;
      if (!strcmp(tok, "..")) { if (ncomp > 0) ncomp--; continue; }
      if (ncomp < 256) comps[ncomp++] = tok;
    }
    size_t clens[256], need = 1;
    for (int i = 0; i < ncomp; i++) {
      clens[i] = strlen(comps[i]);
      need += clens[i] + (i ? 1u : 0u);
    }
    prefix = mou_alloc_uninit(need);
    size_t at = 0;
    for (int i = 0; i < ncomp; i++) {
      if (i) prefix[at++] = '/';
      memcpy(prefix + at, comps[i], clens[i]);
      at += clens[i];
    }
    prefix[at] = 0;
    if (rel != rel_stack) mou_scratch_free(rel, (size_t)path.len + 1);
  }
  int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    char msg[512];
    snprintf(msg, sizeof msg, "cannot walk directory '%s'", dir);
    return mou_err_result("E_IO_002", msg);
  }
  /* re-check containment on the opened fd itself, so a start
     directory swapped for an escaping symlink between the
     lexical/realpath check and open() is still refused */
  {
    char scope_real[PATH_MAX], fd_link[64], fd_real[PATH_MAX];
    snprintf(fd_link, sizeof fd_link, "/proc/self/fd/%d", fd);
    ssize_t got = readlink(fd_link, fd_real, sizeof fd_real - 1);
    if (got > 0 && realpath(cap.scope, scope_real)) {
      fd_real[got] = 0;
      size_t dl = strlen(scope_real);
      int inside = !strcmp(fd_real, scope_real) ||
        (strncmp(fd_real, scope_real, dl) == 0 &&
         (dl == 1 || fd_real[dl] == '/'));
      if (!inside) {
        close(fd);
        return cap_path_escape_err("io.read_dir", cap.scope, path);
      }
    }
  }
  WalkState w;
  w.list = mou_list_new();
  w.count = 0;
  w.max_depth = max_depth;
  w.max_entries = max_entries;
  w.failed = 0;
  walk_dir(&w, fd, prefix, 1);
  if (w.failed) return w.err;
  return mou_result_ok(mou_box_list(mou_list_sort(w.list)));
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
  char dir_real[PATH_MAX];
  int have_dir_real = 0;
  char *joined = io_dir_join_real(cap.scope, path, 1, dir_real, &have_dir_real);
  if (!joined || !io_dir_target_inside_real(cap.scope, joined, dir_real, have_dir_real))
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


/* ---------- Round 6: streaming handles, atomic write, file lock --
   Scenario evidence (SCENARIOS.md round 6): whole-file read+split
   plus per-line allocation made 1M-line log batching use ~2.1GB
   RSS and run ~7x slower than streaming Python on this machine;
   report generation by truncate+append left a partial file when
   killed and interleaved/tore lines under two concurrent writers;
   there was no atomic-write or lock entry at all (E_SEMA_006).

   Handles (Reader/Writer/AtomicWriter/Lock) are capability-shaped
   values: kind names the handle type, scope packs a pointer to
   runtime state registered in a process list (validated by
   membership, never trusted blindly). Opening a handle re-checks
   the declaring capability's scope exactly like the one-shot io
   operations; the handle then carries that one checked path.
   Every handle operation charges its effect (@limit counts
   primitive operations, so next_line charges io.read per line).

   Borrowed lines/chunks: next_line/read_chunk/read_some return a
   Str view into the reader's reusable buffer. It is valid until
   the next read/close on the same reader; slices of it
   share that lifetime. Retain a line with str.copy/str.intern.
   This is the one deliberate lifetime exception to value
   semantics, and it is what makes per-line cost O(1) memory:
   buffers are scratch, counted once against mem_mb at peak.

   Exit cleanup (explicit, owner pid only): readers/locks close,
   plain writers flush+close, uncommitted atomic writers abort
   (temp removed, original intact) -- on normal return, Err
   return, panic and sys.exit paths. SIGKILL cannot run
   cleanup: an atomic temp file may be orphaned (hidden
   .<name>.mou-tmp-<pid>-<n> next to the target), but the target
   itself is never partial. */
enum { MOU_H_READER = 1, MOU_H_WRITER, MOU_H_ATOMIC, MOU_H_LOCK,
       MOU_H_NET_SESSION, MOU_H_PAGER };
typedef struct MouHandle {
  int kind;
  int fd;
  int closed;
  int committed;
  char *path;     /* target path (checked at open) */
  char *tmp_path; /* atomic temp path, else NULL */
  char *scope;    /* declared scope, for diagnostics */
  char *rbuf; size_t rcap, rpos, rlen; int eof;   /* reader chunk */
  char *line; size_t line_cap;                    /* reader line/chunk view */
  char *chunk; size_t chunk_cap, chunk_pos, chunk_len; /* next_lines */
  MouVal *chunk_items; size_t chunk_items_cap;   /* borrowed list array */
  int read_mode; /* 0 unset, 1 line/chunk, 2 lines: do not mix */
  char *wbuf; size_t wcap, wlen;                  /* writer buffer */
  /* round 7 net session/pager state (fd stays -1; no cleanup) */
  MouCap net_cap;          /* declared net cap, strings owned */
  int64_t min_interval_ms, max_attempts, base_delay_ms;
  int64_t max_delay_ms, deadline_ms;
  int64_t last_start_ms; int has_last;
  struct MouHandle *session; /* pager -> its session */
  int pager_kind;            /* 1 cursor, 2 page */
  char *url_template; char *field; char *cursor;
  int64_t page, max_pages, max_bytes, pages_done, bytes_done;
  int pager_done, pager_failed;
  char **seen; int64_t seen_len, seen_cap; /* cursors already used */
  struct MouHandle *next;
} MouHandle;
static MouHandle *mou_handles;
static MouHandle *mou_last_handle;
static pid_t mou_handles_pid;
/* GC root scan: handles are mutated constantly (buffers, pager
   cursor/seen, session strings) and, once old, are reachable only
   through this registry, so every collection scans each handle
   payload directly -- that marks its young buffers/strings. */
static void gc_scan_handles(void) {
  for (MouHandle *h = mou_handles; h; h = h->next)
    gc_scan_range((const char *)h, (const char *)h + sizeof(MouHandle));
}
static void mou_handles_cleanup(void) {
  if (getpid() != mou_handles_pid) return;
  for (MouHandle *h = mou_handles; h; h = h->next) {
    if (h->closed || h->fd < 0) continue;
    if ((h->kind == MOU_H_WRITER || h->kind == MOU_H_ATOMIC) &&
        h->wlen > 0 && !(h->kind == MOU_H_ATOMIC && !h->committed)) {
      size_t off = 0;
      while (off < h->wlen) {
        ssize_t w = write(h->fd, h->wbuf + off, h->wlen - off);
        if (w <= 0) break;
        off += (size_t)w;
      }
    }
    close(h->fd);
    h->fd = -1;
    h->closed = 1;
    if (h->kind == MOU_H_ATOMIC && !h->committed && h->tmp_path)
      unlink(h->tmp_path);
  }
}
static MouHandle *mou_handle_new(int kind, int fd, const char *scope,
                                 const char *path) {
  if (!mou_handles) {
    mou_handles_pid = getpid();
    /* no atexit: the asm backend links without crtbegin, so
       cleanup is called explicitly from mou_main_result, the
       panic paths and sys.exit */
    signal(SIGPIPE, SIG_IGN); /* writer EPIPE is Err, not death */
  }
  MouHandle *h = mou_alloc(sizeof(MouHandle));
  h->kind = kind;
  h->fd = fd;
  h->scope = mou_dup(scope, strlen(scope) + 1);
  h->path = mou_dup(path, strlen(path) + 1);
  h->next = mou_handles;
  mou_handles = h;
  mou_last_handle = h;
  return h;
}
static MouHandle *mou_handle_of(MouCap cap, const char *kind_name,
                                int kind) {
  if (!cap_kind_ok(cap, kind_name)) return NULL;
  if (mou_last_handle && (const char *)mou_last_handle == cap.scope &&
      mou_last_handle->kind == kind)
    return mou_last_handle;
  for (MouHandle *h = mou_handles; h; h = h->next) {
    if ((const char *)h == cap.scope && h->kind == kind) {
      mou_last_handle = h;
      return h;
    }
  }
  return NULL;
}
static MouResult mou_handle_result(MouHandle *h, const char *kind_name) {
  MouCap cap = {kind_name, (const char *)h};
  return mou_result_ok(mou_box_cap(cap));
}
static MouResult mou_io_err_path(const char *what, const char *path) {
  char msg[1024];
  snprintf(msg, sizeof msg, "%s '%s': %s", what, path, strerror(errno));
  return mou_err_result("E_IO_002", msg);
}
static MouResult mou_handle_closed_err(MouHandle *h, const char *op) {
  char msg[1024];
  snprintf(msg, sizeof msg, "%s on a closed handle for '%s'", op, h->path);
  return mou_err_result("E_IO_002", msg);
}

/* --- Reader --- */
static MouResult mou_open_reader_path(const char *scope,
                                      const char *path) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return mou_io_err_path("cannot open for reading", path);
  struct stat st;
  if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
    close(fd);
    char msg[1024];
    snprintf(msg, sizeof msg, "cannot stream-read directory '%s'", path);
    return mou_err_result("E_IO_002", msg);
  }
  MouHandle *h = mou_handle_new(MOU_H_READER, fd, scope, path);
  h->rbuf = mou_scratch_grow(NULL, &h->rcap, 65536);
  return mou_handle_result(h, "io.reader");
}
MouResult mou_cap_io_open_reader(MouCap cap) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read")) return cap_kind_err(cap, "io.read");
  return mou_open_reader_path(cap.scope, cap.scope);
}
MouResult mou_cap_io_read_dir_open_reader(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.read_dir"))
    return cap_kind_err(cap, "io.read_dir");
  char *joined = io_dir_join(cap.scope, path, 0);
  if (!joined) return cap_path_escape_err("io.read_dir", cap.scope, path);
  return mou_open_reader_path(cap.scope, joined);
}
static int mou_reader_fill(MouHandle *h) {
  if (h->rpos < h->rlen) return 1;
  if (h->eof) return 0;
  for (;;) {
    ssize_t got = read(h->fd, h->rbuf, h->rcap);
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) return -1;
    if (got == 0) { h->eof = 1; return 0; }
    h->rpos = 0;
    h->rlen = (size_t)got;
    return 1;
  }
}
MouResult mou_cap_reader_next_line(MouCap cap) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.reader", MOU_H_READER);
  if (!h) return cap_kind_err(cap, "io.reader");
  if (h->closed) return mou_handle_closed_err(h, "next_line");
  if (h->read_mode == 2)
    return mou_err_result("E_IO_002",
      "cannot mix next_lines with next_line/read_chunk/read_some "
      "on one reader");
  h->read_mode = 1;
  mou_budget_checkpoint();
  size_t len = 0;
  int any = 0;
  for (;;) {
    int fill = mou_reader_fill(h);
    if (fill < 0) return mou_io_err_path("read failed on", h->path);
    if (fill == 0) break;
    any = 1;
    char *nl = memchr(h->rbuf + h->rpos, '\n', h->rlen - h->rpos);
    size_t take = nl ? (size_t)(nl - (h->rbuf + h->rpos))
                     : h->rlen - h->rpos;
    if (len + take + 1 > h->line_cap) {
      size_t ncap = h->line_cap ? h->line_cap : 4096;
      while (ncap < len + take + 1) ncap *= 2;
      char *nb = mou_alloc(ncap);
      if (len) memcpy(nb, h->line, len);
      if (h->line) mou_scratch_free(h->line, h->line_cap);
      h->line = nb;
      h->line_cap = ncap;
    }
    memcpy(h->line + len, h->rbuf + h->rpos, take);
    len += take;
    h->rpos += take;
    if (nl) { h->rpos++; break; }
  }
  if (!any && len == 0)
    return mou_result_ok(mou_box_option(mou_none()));
  if (len > 0 && h->line[len - 1] == '\r') len--; /* CRLF */
  MouStr s = {h->line ? h->line : "", (int64_t)len};
  return mou_result_ok(mou_box_option(mou_some(mou_box_str(s))));
}
MouResult mou_cap_reader_read_chunk(MouCap cap, int64_t max_bytes) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.reader", MOU_H_READER);
  if (!h) return cap_kind_err(cap, "io.reader");
  if (h->closed) return mou_handle_closed_err(h, "read_chunk");
  if (h->read_mode == 2)
    return mou_err_result("E_IO_002",
      "cannot mix next_lines with next_line/read_chunk/read_some "
      "on one reader");
  h->read_mode = 1;
  if (max_bytes <= 0)
    return mou_err_result("E_IO_002",
                          "read_chunk size must be positive");
  if (max_bytes > 64 * 1024 * 1024) max_bytes = 64 * 1024 * 1024;
  mou_budget_checkpoint();
  h->line = mou_scratch_grow(h->line, &h->line_cap,
                             (size_t)max_bytes + 1);
  size_t len = 0;
  while (len < (size_t)max_bytes) {
    if (h->rpos < h->rlen) {
      size_t take = h->rlen - h->rpos;
      if (take > (size_t)max_bytes - len) take = (size_t)max_bytes - len;
      memcpy(h->line + len, h->rbuf + h->rpos, take);
      len += take;
      h->rpos += take;
      continue;
    }
    if (h->eof) break;
    ssize_t got = read(h->fd, h->line + len, (size_t)max_bytes - len);
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) return mou_io_err_path("read failed on", h->path);
    if (got == 0) { h->eof = 1; break; }
    len += (size_t)got;
  }
  if (len == 0) return mou_result_ok(mou_box_option(mou_none()));
  MouStr s = {h->line, (int64_t)len};
  return mou_result_ok(mou_box_option(mou_some(mou_box_str(s))));
}
/* read_some: at most one underlying read() -- whatever is
   available now, never a fill loop (read_chunk fills exactly max
   and blocks on a pipe until then, which forced the LSP header
   reader to go byte by byte). Bytes already buffered by a prior
   next_line are served first without a syscall. EOF (zero bytes)
   is none(); the view borrows h->line like read_chunk. */
MouResult mou_cap_reader_read_some(MouCap cap, int64_t max_bytes) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.reader", MOU_H_READER);
  if (!h) return cap_kind_err(cap, "io.reader");
  if (h->closed) return mou_handle_closed_err(h, "read_some");
  if (h->read_mode == 2)
    return mou_err_result("E_IO_002",
      "cannot mix next_lines with next_line/read_chunk/read_some "
      "on one reader");
  h->read_mode = 1;
  if (max_bytes <= 0)
    return mou_err_result("E_IO_002",
                          "read_some size must be positive");
  if (max_bytes > 64 * 1024 * 1024) max_bytes = 64 * 1024 * 1024;
  mou_budget_checkpoint();
  h->line = mou_scratch_grow(h->line, &h->line_cap,
                             (size_t)max_bytes + 1);
  size_t len = 0;
  if (h->rpos < h->rlen) {
    size_t take = h->rlen - h->rpos;
    if (take > (size_t)max_bytes) take = (size_t)max_bytes;
    memcpy(h->line, h->rbuf + h->rpos, take);
    len = take;
    h->rpos += take;
  } else if (!h->eof) {
    for (;;) {
      ssize_t got = read(h->fd, h->line, (size_t)max_bytes);
      if (got < 0 && errno == EINTR) continue;
      if (got < 0) return mou_io_err_path("read failed on", h->path);
      if (got == 0) { h->eof = 1; break; }
      len = (size_t)got;
      break;
    }
  }
  if (len == 0) return mou_result_ok(mou_box_option(mou_none()));
  MouStr s = {h->line, (int64_t)len};
  return mou_result_ok(mou_box_option(mou_some(mou_box_str(s))));
}
/* return handle buffers to the scratch pool so opening many
   files in sequence does not accumulate a buffer set per file */
static void mou_handle_free_buffers(MouHandle *h) {
  if (h->rbuf) { mou_scratch_free(h->rbuf, h->rcap); h->rbuf = NULL; }
  if (h->line) { mou_scratch_free(h->line, h->line_cap); h->line = NULL; }
  if (h->chunk) { mou_scratch_free(h->chunk, h->chunk_cap); h->chunk = NULL; }
  if (h->chunk_items) {
    mou_scratch_free(h->chunk_items, h->chunk_items_cap);
    h->chunk_items = NULL;
    h->chunk_items_cap = 0;
  }
  if (h->wbuf) { mou_scratch_free(h->wbuf, h->wcap); h->wbuf = NULL; }
}
MouResult mou_cap_reader_close(MouCap cap) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.reader", MOU_H_READER);
  if (!h) return cap_kind_err(cap, "io.reader");
  if (!h->closed) {
    close(h->fd); h->fd = -1; h->closed = 1;
    mou_handle_free_buffers(h);
  }
  return mou_result_ok(mou_box_unit(0));
}

/* next_lines: borrowed chunk of up to max_lines lines. The list
   array and the line views are invalidated by the next read on
   this reader; the runtime reuses h->chunk_items across calls
   so steady-state cost is O(chunk), not O(file). This is
   the long-batch entry: next_line's Result<Option<Str>> boxing
   still allocates a header per line in the arena. */
MouResult mou_cap_reader_next_lines(MouCap cap, int64_t max_lines) {
  const char *lim = effect_charge("io.read");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.reader", MOU_H_READER);
  if (!h) return cap_kind_err(cap, "io.reader");
  if (h->closed) return mou_handle_closed_err(h, "next_lines");
  if (h->read_mode == 1)
    return mou_err_result("E_IO_002",
      "cannot mix next_lines with next_line/read_chunk/read_some "
      "on one reader");
  h->read_mode = 2;
  if (max_lines <= 0)
    return mou_err_result("E_IO_002",
                          "next_lines size must be positive");
  if (max_lines > 8192) max_lines = 8192; /* items array stays scratch-reusable */
  mou_budget_checkpoint();
  if (!h->chunk) h->chunk = mou_scratch_grow(NULL, &h->chunk_cap, 65536);
  h->chunk_items = mou_scratch_grow(h->chunk_items, &h->chunk_items_cap,
                                    sizeof(MouVal) * (size_t)max_lines);
  int64_t lines = 0;
  size_t scan = h->chunk_pos;
  for (;;) {
    while (lines < max_lines && scan < h->chunk_len) {
      char *nl = memchr(h->chunk + scan, '\n', h->chunk_len - scan);
      if (!nl) break;
      size_t end = (size_t)(nl - h->chunk);
      size_t lend = end;
      if (lend > scan && h->chunk[lend - 1] == '\r') lend--;
      MouStr s = {h->chunk + scan, (int64_t)(lend - scan)};
      h->chunk_items[lines++] = mou_box_str(s);
      scan = end + 1;
    }
    if (lines == max_lines || h->eof) {
      if (lines < max_lines && h->eof && scan < h->chunk_len) {
        size_t lend = h->chunk_len;
        if (lend > scan && h->chunk[lend - 1] == '\r') lend--;
        MouStr s = {h->chunk + scan, (int64_t)(lend - scan)};
        h->chunk_items[lines++] = mou_box_str(s);
        scan = h->chunk_len;
      }
      h->chunk_pos = scan;
      if (h->chunk_pos >= h->chunk_len) h->chunk_pos = h->chunk_len = 0;
      if (lines == 0)
        return mou_result_ok(mou_box_list(mou_list_new())); /* EOF: empty */
      MouList out = {h->chunk_items, lines, lines};
      return mou_result_ok(mou_box_list(out));
    }
    /* need more bytes: compact, grow, read (keeping recorded views valid) */
    if (h->chunk_pos > 0) {
      size_t shift = h->chunk_pos;
      memmove(h->chunk, h->chunk + shift, h->chunk_len - shift);
      h->chunk_len -= shift;
      h->chunk_pos = 0;
      scan -= shift;
      for (int64_t i = 0; i < lines; i++)
        h->chunk_items[i].s.data -= shift;
    }
    if (h->chunk_len == h->chunk_cap) {
      size_t ncap = h->chunk_cap * 2;
      char *nb = mou_alloc_uninit(ncap);
      memcpy(nb, h->chunk, h->chunk_len);
      for (int64_t i = 0; i < lines; i++)
        h->chunk_items[i].s.data = nb + (h->chunk_items[i].s.data - h->chunk);
      mou_scratch_free(h->chunk, h->chunk_cap);
      h->chunk = nb;
      h->chunk_cap = ncap;
    }
    ssize_t got = read(h->fd, h->chunk + h->chunk_len,
                       h->chunk_cap - h->chunk_len);
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) return mou_io_err_path("read failed on", h->path);
    if (got == 0) h->eof = 1;
    else h->chunk_len += (size_t)got;
  }
}

/* --- Writer / AtomicWriter --- */
static int mou_write_all_fd(int fd, const char *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fd, data + off, len - off);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return -1;
    off += (size_t)w;
  }
  return 0;
}
static MouResult mou_writer_flush(MouHandle *h) {
  if (h->wlen == 0) return mou_result_ok(mou_box_unit(0));
  if (mou_write_all_fd(h->fd, h->wbuf, h->wlen) != 0)
    return mou_io_err_path("write failed on", h->path);
  h->wlen = 0;
  return mou_result_ok(mou_box_unit(0));
}
static unsigned mou_atomic_counter;
static MouResult mou_open_writer_path(const char *scope,
                                      const char *path, int mode) {
  /* mode: 0 truncate, 1 append, 2 atomic (temp + rename on commit) */
  int fd;
  char *tmp_path = NULL;
  if (mode == 2) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    size_t dirlen = slash ? (size_t)(slash - path) : 0;
    fd = -1;
    for (int attempt = 0; attempt < 100 && fd < 0; attempt++) {
      size_t need = strlen(path) + 64;
      tmp_path = mou_alloc(need);
      if (slash)
        snprintf(tmp_path, need, "%.*s/.%s.mou-tmp-%ld-%u",
                 (int)dirlen, path, base, (long)getpid(),
                 mou_atomic_counter++);
      else
        snprintf(tmp_path, need, ".%s.mou-tmp-%ld-%u", base,
                 (long)getpid(), mou_atomic_counter++);
      fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
      if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) return mou_io_err_path("cannot create temp file for", path);
    struct stat st;
    if (stat(path, &st) == 0) fchmod(fd, st.st_mode & 07777);
    else fchmod(fd, 0644);
  } else {
    fd = open(path, O_WRONLY | O_CREAT |
              (mode == 1 ? O_APPEND : O_TRUNC), 0666);
    if (fd < 0) return mou_io_err_path("cannot open for writing", path);
    io_mark_written(path);
  }
  MouHandle *h = mou_handle_new(mode == 2 ? MOU_H_ATOMIC : MOU_H_WRITER,
                                fd, scope, path);
  h->tmp_path = tmp_path;
  h->wbuf = mou_scratch_grow(NULL, &h->wcap, 65536);
  return mou_handle_result(h, mode == 2 ? "io.atomic_writer"
                                        : "io.writer");
}
static MouResult mou_cap_io_open_writer_mode(MouCap cap, int mode) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write")) return cap_kind_err(cap, "io.write");
  return mou_open_writer_path(cap.scope, cap.scope, mode);
}
MouResult mou_cap_io_open_writer(MouCap cap) {
  return mou_cap_io_open_writer_mode(cap, 0);
}
MouResult mou_cap_io_open_appender(MouCap cap) {
  return mou_cap_io_open_writer_mode(cap, 1);
}
MouResult mou_cap_io_open_atomic(MouCap cap) {
  return mou_cap_io_open_writer_mode(cap, 2);
}
static MouResult mou_cap_io_write_dir_open_mode(MouCap cap, MouStr path,
                                                int mode) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char dir_real[PATH_MAX];
  int have_dir_real = 0;
  char *joined = io_dir_join_real(cap.scope, path, 1, dir_real, &have_dir_real);
  /* atomic replaces a final symlink itself; plain/append follow
     it, so those must resolve inside the scope */
  if (!joined || (mode != 2 && !io_dir_target_inside_real(cap.scope, joined, dir_real, have_dir_real)))
    return cap_path_escape_err("io.write_dir", cap.scope, path);
  return mou_open_writer_path(cap.scope, joined, mode);
}
MouResult mou_cap_io_write_dir_open_writer(MouCap cap, MouStr path) {
  return mou_cap_io_write_dir_open_mode(cap, path, 0);
}
MouResult mou_cap_io_write_dir_open_appender(MouCap cap, MouStr path) {
  return mou_cap_io_write_dir_open_mode(cap, path, 1);
}
MouResult mou_cap_io_write_dir_open_atomic(MouCap cap, MouStr path) {
  return mou_cap_io_write_dir_open_mode(cap, path, 2);
}
MouResult mou_cap_writer_write(MouCap cap, MouStr text) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.writer", MOU_H_WRITER);
  if (!h) h = mou_handle_of(cap, "io.atomic_writer", MOU_H_ATOMIC);
  if (!h) return cap_kind_err(cap, "io.writer");
  if (h->closed) return mou_handle_closed_err(h, "write");
  mou_budget_checkpoint();
  if ((size_t)text.len >= h->wcap) {
    MouResult r = mou_writer_flush(h);
    if (!r.ok) return r;
    if (mou_write_all_fd(h->fd, text.data, (size_t)text.len) != 0)
      return mou_io_err_path("write failed on", h->path);
    return mou_result_ok(mou_box_unit(0));
  }
  if (h->wlen + (size_t)text.len > h->wcap) {
    MouResult r = mou_writer_flush(h);
    if (!r.ok) return r;
  }
  memcpy(h->wbuf + h->wlen, text.data, (size_t)text.len);
  h->wlen += (size_t)text.len;
  return mou_result_ok(mou_box_unit(0));
}
/* write_lines: each entry plus '\n', straight from the list
   (borrowed next_lines chunk included) with no per-line string
   building or Result boxing -- the streaming transform path. */
MouResult mou_cap_writer_write_lines(MouCap cap, MouList lines) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.writer", MOU_H_WRITER);
  if (!h) h = mou_handle_of(cap, "io.atomic_writer", MOU_H_ATOMIC);
  if (!h) return cap_kind_err(cap, "io.writer");
  if (h->closed) return mou_handle_closed_err(h, "write_lines");
  mou_budget_checkpoint();
  for (int64_t i = 0; i < lines.len; i++) {
    MouStr t = lines.items[i].s;
    if ((size_t)t.len + 1 >= h->wcap) {
      MouResult r = mou_writer_flush(h);
      if (!r.ok) return r;
      if (mou_write_all_fd(h->fd, t.data, (size_t)t.len) != 0 ||
          mou_write_all_fd(h->fd, "\n", 1) != 0)
        return mou_io_err_path("write failed on", h->path);
      continue;
    }
    if (h->wlen + (size_t)t.len + 1 > h->wcap) {
      MouResult r = mou_writer_flush(h);
      if (!r.ok) return r;
    }
    memcpy(h->wbuf + h->wlen, t.data, (size_t)t.len);
    h->wlen += (size_t)t.len;
    h->wbuf[h->wlen++] = '\n';
  }
  return mou_result_ok(mou_box_unit(0));
}
MouResult mou_cap_writer_close(MouCap cap) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.writer", MOU_H_WRITER);
  if (!h) return cap_kind_err(cap, "io.writer");
  if (h->closed) return mou_result_ok(mou_box_unit(0));
  MouResult r = mou_writer_flush(h);
  close(h->fd);
  h->fd = -1;
  h->closed = 1;
  mou_handle_free_buffers(h);
  return r;
}
static void mou_fsync_parent(const char *path) {
  char parent[PATH_MAX];
  snprintf(parent, sizeof parent, "%s", path);
  char *slash = strrchr(parent, '/');
  if (slash && slash != parent) *slash = 0;
  else if (slash) slash[1] = 0;
  else snprintf(parent, sizeof parent, ".");
  int dfd = open(parent, O_RDONLY | O_DIRECTORY);
  if (dfd >= 0) { fsync(dfd); close(dfd); }
}
MouResult mou_cap_atomic_commit(MouCap cap) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.atomic_writer", MOU_H_ATOMIC);
  if (!h) return cap_kind_err(cap, "io.atomic_writer");
  if (h->committed) return mou_result_ok(mou_box_unit(0));
  if (h->closed) return mou_handle_closed_err(h, "commit");
  MouResult r = mou_writer_flush(h);
  if (!r.ok) return r;
  if (fsync(h->fd) != 0) {
    MouResult e = mou_io_err_path("fsync failed on", h->tmp_path);
    close(h->fd); h->fd = -1; h->closed = 1;
    unlink(h->tmp_path);
    return e;
  }
  close(h->fd);
  h->fd = -1;
  h->closed = 1;
  if (rename(h->tmp_path, h->path) != 0) {
    MouResult e = mou_io_err_path("cannot rename temp file over", h->path);
    unlink(h->tmp_path);
    return e;
  }
  h->committed = 1;
  mou_fsync_parent(h->path);
  io_forget_written(h->path);
  return mou_result_ok(mou_box_unit(0));
}
MouResult mou_cap_atomic_abort(MouCap cap) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.atomic_writer", MOU_H_ATOMIC);
  if (!h) return cap_kind_err(cap, "io.atomic_writer");
  if (h->committed || h->closed) return mou_result_ok(mou_box_unit(0));
  close(h->fd);
  h->fd = -1;
  h->closed = 1;
  unlink(h->tmp_path);
  return mou_result_ok(mou_box_unit(0));
}
/* one-shot atomic write: temp + fsync + rename, original intact
   on any failure before the rename */
static MouResult mou_write_atomic_path(const char *scope,
                                       const char *path, MouStr text) {
  MouResult opened = mou_open_writer_path(scope, path, 2);
  if (!opened.ok) return opened;
  MouCap wcap = opened.val.cap;
  MouHandle *h = mou_handle_of(wcap, "io.atomic_writer", MOU_H_ATOMIC);
  MouResult r = mou_writer_flush(h); /* no-op, keeps shape uniform */
  if (r.ok && text.len > 0 &&
      mou_write_all_fd(h->fd, text.data, (size_t)text.len) != 0)
    r = mou_io_err_path("write failed on", h->path);
  if (!r.ok) {
    close(h->fd); h->fd = -1; h->closed = 1;
    unlink(h->tmp_path);
    return r;
  }
  /* commit without re-charging the effect (already charged once
     for the one-shot operation by the caller) */
  if (fsync(h->fd) != 0) {
    MouResult e = mou_io_err_path("fsync failed on", h->tmp_path);
    close(h->fd); h->fd = -1; h->closed = 1;
    unlink(h->tmp_path);
    return e;
  }
  close(h->fd);
  h->fd = -1;
  h->closed = 1;
  if (rename(h->tmp_path, h->path) != 0) {
    MouResult e = mou_io_err_path("cannot rename temp file over", h->path);
    unlink(h->tmp_path);
    return e;
  }
  h->committed = 1;
  mou_fsync_parent(h->path);
  io_forget_written(h->path);
  return mou_result_ok(mou_box_unit(0));
}
MouResult mou_cap_io_write_atomic(MouCap cap, MouStr text) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write")) return cap_kind_err(cap, "io.write");
  return mou_write_atomic_path(cap.scope, cap.scope, text);
}
MouResult mou_cap_io_write_dir_write_atomic(MouCap cap, MouStr path,
                                            MouStr text) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined) return cap_path_escape_err("io.write_dir", cap.scope, path);
  return mou_write_atomic_path(cap.scope, joined, text);
}

/* --- Lock (flock) --- */
static MouResult mou_lock_path(const char *scope, const char *path,
                               int try_only) {
  int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW, 0666);
  if (fd < 0) {
    if (errno == ELOOP) {
      char msg[1024];
      snprintf(msg, sizeof msg,
               "lock path '%s' is a symlink; refusing to lock "
               "through it", path);
      return mou_err_result_expected("E_CAP_001", msg, scope);
    }
    return mou_io_err_path("cannot open lock file", path);
  }
  for (;;) {
    if (flock(fd, LOCK_EX | (try_only ? LOCK_NB : 0)) == 0) break;
    if (errno == EINTR) continue;
    if (try_only && (errno == EWOULDBLOCK || errno == EACCES)) {
      close(fd);
      return mou_result_ok(mou_box_option(mou_none()));
    }
    MouResult e = mou_io_err_path("cannot lock", path);
    close(fd);
    return e;
  }
  MouHandle *h = mou_handle_new(MOU_H_LOCK, fd, scope, path);
  MouResult r = mou_handle_result(h, "io.lock");
  if (try_only)
    return mou_result_ok(mou_box_option(mou_some(r.val)));
  return r;
}
MouResult mou_cap_io_lock(MouCap cap) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write")) return cap_kind_err(cap, "io.write");
  return mou_lock_path(cap.scope, cap.scope, 0);
}
MouResult mou_cap_io_try_lock(MouCap cap) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write")) return cap_kind_err(cap, "io.write");
  return mou_lock_path(cap.scope, cap.scope, 1);
}
MouResult mou_cap_io_write_dir_lock(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined) return cap_path_escape_err("io.write_dir", cap.scope, path);
  return mou_lock_path(cap.scope, joined, 0);
}
MouResult mou_cap_io_write_dir_try_lock(MouCap cap, MouStr path) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "io.write_dir"))
    return cap_kind_err(cap, "io.write_dir");
  char *joined = io_dir_join(cap.scope, path, 1);
  if (!joined) return cap_path_escape_err("io.write_dir", cap.scope, path);
  return mou_lock_path(cap.scope, joined, 1);
}
MouResult mou_cap_lock_release(MouCap cap) {
  const char *lim = effect_charge("io.write");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "io.lock", MOU_H_LOCK);
  if (!h) return cap_kind_err(cap, "io.lock");
  if (!h->closed) {
    flock(h->fd, LOCK_UN);
    close(h->fd);
    h->fd = -1;
    h->closed = 1;
  }
  return mou_result_ok(mou_box_unit(0));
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
  mou_handles_cleanup();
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
/* round 7: monotonic milliseconds (differences only) and a real
   sleep, so retry backoff / rate limiting do not busy-wait and
   burn the cpu_ms budget. sleep_ms is Result-returning: an
   out-of-range duration is a structured Err, never a panic, and
   sleeping consumes wall time, not CPU budget. */
int64_t mou_cap_clock_now_ms(MouCap cap) {
  effect_charge_or_panic("clock");
  if (!cap_kind_ok(cap, "clock")) mou_panic_expected("E_CAP_001", "capability kind mismatch: attempted clock operation on a different capability kind", cap.scope ? cap.scope : "");
  return now_ms();
}
static void mou_sleep_ms(int64_t ms) {
  if (ms <= 0) return;
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000);
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
}
MouResult mou_cap_clock_sleep_ms(MouCap cap, int64_t ms) {
  const char *lim = effect_charge("clock");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  if (!cap_kind_ok(cap, "clock"))
    return cap_kind_err(cap, "clock");
  if (ms < 0 || ms > 86400000) {
    char msg[160];
    snprintf(msg, sizeof msg,
             "clock.sleep_ms: duration %lld ms is outside "
             "[0, 86400000]", (long long)ms);
    return mou_err_result_expected("E_TIME_002", msg,
                                   "sleep_ms in [0, 86400000]");
  }
  mou_sleep_ms(ms);
  return mou_result_ok(mou_box_unit(0));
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
/* generality round 5: explicit proxy egress. Agent sandboxes
   commonly force traffic through an HTTP proxy with fake-IP DNS
   (public names resolve locally to a benchmarking range), where
   the direct-mode DNS guard correctly refuses every hostname
   scope and --noproxy "*" ignores the only working exit. The fix
   is a declared capability variant, never ambient behavior:
     net.allow("host")                      direct (unchanged)
     net.allow_via_proxy("host", "http://proxy:3128")
       proxy URL is a source literal; args/env cannot change it
     net.allow_via_env_proxy("host")
       source explicitly delegates the proxy choice to the
       environment operator; only fixed variable names are read
       (https: https_proxy, HTTPS_PROXY, all_proxy, ALL_PROXY;
        http: http_proxy, all_proxy, ALL_PROXY -- uppercase
        HTTP_PROXY is ignored, the httpoxy CGI convention)
   Default is direct: proxy env vars alone change nothing, and an
   env-proxy capability with no proxy set fails closed
   (E_NET_001) instead of connecting directly. NO_PROXY is
   ignored in proxy mode (--noproxy "") so the environment cannot
   reroute a declared-proxy request around the proxy.
   What does not change per hop (redirects included): scheme is
   http/https only, target userinfo is rejected, the target host
   must be inside the declared scope, headers are validated,
   net_bytes/@limit charge as before, and TLS is verified by
   curl against the target hostname (CONNECT tunnel, SNI and
   certificate name are the origin's; --suppress-connect-headers
   keeps the proxy's CONNECT response out of Response.headers).
   What changes, and why it is sound: the local DNS private-range
   check and --resolve pin are skipped in proxy mode because the
   proxy -- not this host -- resolves the target name; the local
   answer in a fake-IP sandbox is synthetic and checking it
   proves nothing about where the proxy connects. The trust
   boundary therefore moves: the proxy operator is trusted for
   target resolution and routing (a hostile or compromised proxy
   could resolve a declared host to an internal address, see
   plain-http traffic in full, and see https CONNECT metadata;
   it cannot forge origin TLS without a CA the system trusts).
   Declaring via-proxy is declaring that trust, in the program
   block, where an auditor can see it. Scope still bounds which
   hostnames may be asked for, on every hop.
   Proxy URL form is strict: http/https scheme only (no socks),
   optional userinfo (proxy credentials), host[:port], no path
   beyond "/", no query/fragment, no whitespace/control bytes.
   The proxy URL never appears in diagnostics (credentials).
   The curl child environment is scrubbed of proxy variables
   (the explicit --proxy/--noproxy arguments are the only proxy
   configuration) and of CA-override variables
   (CURL_CA_BUNDLE/CURL_CA_PATH/SSL_CERT_FILE/SSL_CERT_DIR/
   CURL_HOME), so the environment cannot weaken TLS verification
   behind a declared capability. */
enum { NET_DIRECT, NET_PROXY_LITERAL, NET_PROXY_ENV };
typedef struct {
  char host_scope[512];
  int mode;
  char proxy[1024]; /* literal proxy URL, NET_PROXY_LITERAL only */
} NetCap;
static int net_cap_parse(MouCap cap, NetCap *out) {
  if (!cap.kind || !cap.scope) return 0;
  out->proxy[0] = 0;
  const char *scope = cap.scope;
  size_t host_len;
  if (!strcmp(cap.kind, "net")) {
    out->mode = NET_DIRECT;
    host_len = strlen(scope);
  } else if (!strcmp(cap.kind, "net.proxy_env")) {
    out->mode = NET_PROXY_ENV;
    host_len = strlen(scope);
  } else if (!strcmp(cap.kind, "net.proxy")) {
    out->mode = NET_PROXY_LITERAL;
    const char *nl = strchr(scope, '\n');
    if (!nl) return 0;
    host_len = (size_t)(nl - scope);
    size_t proxy_len = strlen(nl + 1);
    if (proxy_len == 0 || proxy_len >= sizeof out->proxy) return 0;
    memcpy(out->proxy, nl + 1, proxy_len + 1);
  } else {
    return 0;
  }
  if (host_len == 0 || host_len >= sizeof out->host_scope) return 0;
  memcpy(out->host_scope, scope, host_len);
  out->host_scope[host_len] = 0;
  return 1;
}
static int net_proxy_url_ok(const char *url) {
  size_t len = strlen(url);
  if (len == 0 || len >= 1024) return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)url[i];
    if (c <= ' ' || c == 0x7f || c == '"' || c == '\\' || c == '?' ||
        c == '#')
      return 0;
  }
  const char *auth;
  if (!strncmp(url, "http://", 7)) auth = url + 7;
  else if (!strncmp(url, "https://", 8)) auth = url + 8;
  else return 0;
  const char *slash = strchr(auth, '/');
  const char *auth_end = slash ? slash : url + len;
  if (slash && slash[1] != 0) return 0; /* path beyond "/" */
  if (auth_end == auth) return 0;
  /* optional userinfo: exactly one '@', RFC 3986 userinfo charset */
  const char *hostport = auth;
  const char *at = NULL;
  for (const char *p = auth; p < auth_end; p++)
    if (*p == '@') {
      if (at) return 0;
      at = p;
    }
  if (at) {
    if (at == auth) return 0;
    for (const char *p = auth; p < at; p++) {
      unsigned char c = (unsigned char)*p;
      if (!isalnum(c) && !strchr("-._~!$&'()*+,;=:%", c)) return 0;
    }
    hostport = at + 1;
    if (hostport >= auth_end) return 0;
  }
  const char *port_str = NULL;
  if (hostport[0] == '[') { /* IPv6 literal proxy */
    const char *close = strchr(hostport, ']');
    if (!close || close > auth_end) return 0;
    char ipbuf[64];
    size_t il = (size_t)(close - hostport - 1);
    if (il == 0 || il >= sizeof ipbuf) return 0;
    memcpy(ipbuf, hostport + 1, il);
    ipbuf[il] = 0;
    unsigned char raw[16];
    if (inet_pton(AF_INET6, ipbuf, raw) != 1) return 0;
    if (close + 1 < auth_end) {
      if (close[1] != ':') return 0;
      port_str = close + 2;
    }
  } else {
    const char *colon = NULL;
    for (const char *p = hostport; p < auth_end; p++) {
      if (*p == ':') {
        if (colon) return 0;
        colon = p;
      } else if (!isalnum((unsigned char)*p) && *p != '-' &&
                 *p != '.' && *p != '_') {
        return 0;
      }
    }
    const char *host_end = colon ? colon : auth_end;
    if (host_end == hostport) return 0;
    if (colon) port_str = colon + 1;
  }
  if (port_str) {
    if (port_str >= auth_end) return 0;
    long port = 0;
    for (const char *p = port_str; p < auth_end; p++) {
      if (!isdigit((unsigned char)*p)) return 0;
      port = port * 10 + (*p - '0');
      if (port > 65535) return 0;
    }
    if (port < 1) return 0;
  }
  return 1;
}
/* first set variable wins (even if empty: an operator who blanks
   https_proxy gets a fail-closed error, not a silent fallback) */
static const char *net_env_proxy(int is_https, const char **varname) {
  static const char *https_names[] = {"https_proxy", "HTTPS_PROXY",
                                      "all_proxy", "ALL_PROXY", NULL};
  static const char *http_names[] = {"http_proxy", "all_proxy",
                                     "ALL_PROXY", NULL};
  const char **names = is_https ? https_names : http_names;
  for (int i = 0; names[i]; i++) {
    const char *v = getenv(names[i]);
    if (v) {
      *varname = names[i];
      return v;
    }
  }
  *varname = is_https ? "https_proxy" : "http_proxy";
  return NULL;
}
/* resolve the declared egress for one hop into buf ("" = direct).
   Fail-closed: a declared proxy that is missing or malformed is
   an error, never a direct connection. The proxy URL itself is
   never quoted in a diagnostic. */
static MouResult net_resolve_proxy(const NetCap *nc, int is_https,
                                   char *buf, size_t buf_cap) {
  buf[0] = 0;
  if (nc->mode == NET_DIRECT)
    return mou_result_ok(mou_box_unit(0));
  if (nc->mode == NET_PROXY_LITERAL) {
    if (!net_proxy_url_ok(nc->proxy)) {
      char msg[640];
      snprintf(msg, sizeof msg,
               "declared proxy for net scope '%s' is not an allowed "
               "http/https proxy URL (scheme, host, port or path "
               "invalid); refusing to connect",
               nc->host_scope);
      return mou_err_result_expected("E_CAP_001", msg, nc->host_scope);
    }
    snprintf(buf, buf_cap, "%s", nc->proxy);
    return mou_result_ok(mou_box_unit(0));
  }
  const char *varname = "";
  const char *v = net_env_proxy(is_https, &varname);
  if (!v || !*v) {
    char msg[640];
    snprintf(msg, sizeof msg,
             "net scope '%s' is declared via env proxy but no proxy "
             "is set in the environment (%s); refusing to connect "
             "directly",
             nc->host_scope, varname);
    return mou_err_result("E_NET_001", msg);
  }
  if (!net_proxy_url_ok(v)) {
    char msg[640];
    snprintf(msg, sizeof msg,
             "proxy from environment variable %s is not an allowed "
             "http/https proxy URL (scheme, host, port or path "
             "invalid); refusing to connect",
             varname);
    return mou_err_result("E_NET_001", msg);
  }
  snprintf(buf, buf_cap, "%s", v);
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
  NetCap nc;
  if (!net_cap_parse(cap, &nc)) return cap_kind_err(cap, "net");
  MouStr url_str = {url, (int64_t)strlen(url)};
  char host[512];
  int port = 80, is_https = 0;
  if (!url_parse_host(url_str, host, sizeof host, &port, &is_https)) {
    char msg[1024];
    snprintf(msg, sizeof msg,
             "url '%.400s' is not an allowed http/https URL for net "
             "scope '%s' (scheme, userinfo, host or port invalid)",
             url, nc.host_scope);
    return mou_err_result_expected("E_CAP_001", msg, nc.host_scope);
  }
  if (!net_host_in_scope(nc.host_scope, host)) {
    char msg[2048];
    snprintf(msg, sizeof msg,
             "host '%s' is not in capability scope '%s' "
             "(attempted url '%.400s')",
             host, nc.host_scope, url);
    return mou_err_result_expected("E_CAP_001", msg, nc.host_scope);
  }
  char proxy_arg[1024];
  MouResult proxy_r = net_resolve_proxy(&nc, is_https, proxy_arg,
                                        sizeof proxy_arg);
  if (!proxy_r.ok) return proxy_r;
  char resolve_arg[1024];
  resolve_arg[0] = 0;
  unsigned char ipbuf[16];
  int is_ip_literal = inet_pton(AF_INET, host, ipbuf) == 1 ||
                      inet_pton(AF_INET6, host, ipbuf) == 1;
  /* proxy mode: the proxy resolves the target, so the local DNS
     check/pin is skipped (see the round-5 trust-boundary note) */
  if (!is_ip_literal && nc.mode == NET_DIRECT) {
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
        return mou_err_result_expected("E_CAP_001", msg, nc.host_scope);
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
    /* scrub proxy/CA-override env: the explicit argv below is the
       only proxy configuration, and the environment must not
       weaken TLS verification behind a declared capability */
    unsetenv("http_proxy"); unsetenv("https_proxy");
    unsetenv("all_proxy"); unsetenv("no_proxy");
    unsetenv("HTTP_PROXY"); unsetenv("HTTPS_PROXY");
    unsetenv("ALL_PROXY"); unsetenv("NO_PROXY");
    unsetenv("CURL_CA_BUNDLE"); unsetenv("CURL_CA_PATH");
    unsetenv("SSL_CERT_FILE"); unsetenv("SSL_CERT_DIR");
    unsetenv("CURL_HOME");
    char *argv[168];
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
    if (proxy_arg[0]) {
      argv[ai++] = "--proxy";
      argv[ai++] = proxy_arg;
      argv[ai++] = "--noproxy";
      argv[ai++] = ""; /* NO_PROXY must not bypass a declared proxy */
      argv[ai++] = "--suppress-connect-headers";
    } else {
      argv[ai++] = "--noproxy";
      argv[ai++] = "*";
    }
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
/* one logical request (redirects followed when follow=1), no
   @limit charge: callers charge -- once per net.get/request call,
   once per attempt inside a session retry loop */
static MouResult net_request_inner(MouCap cap, MouStr method, MouStr url,
                                   MouStr body, MouList headers,
                                   int follow) {
  NetCap nc;
  if (!net_cap_parse(cap, &nc)) return cap_kind_err(cap, "net");
  MouResult valid = net_validate_request(method, headers);
  if (!valid.ok) return valid;
  if (url.len >= 2048)
    return mou_err_result_expected(
        "E_CAP_001", "url too long for net scope", nc.host_scope);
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
    int is_redirect = follow &&
                      (resp.status == 301 || resp.status == 302 ||
                       resp.status == 303 || resp.status == 307 ||
                       resp.status == 308);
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
               nc.host_scope);
      return mou_err_result_expected("E_CAP_001", msg, nc.host_scope);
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
MouResult mou_cap_net_request(MouCap cap, MouStr method, MouStr url,
                              MouStr body, MouList headers) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  return net_request_inner(cap, method, url, body, headers, 1);
}
MouResult mou_cap_net_get(MouCap cap, MouStr url) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  return net_request_inner(cap, mou_str_lit("GET", 3), url,
                           mou_str_lit("", 0), mou_list_new(), 0);
}

/* ---------- Round 7: net session (retry/backoff/rate limit) and
   pager (cursor/page iteration) ----------
   Scenario evidence: a flaky endpoint (500, 500, 200) and a
   three-page cursor API are standard agent glue, but the language
   had no sleep and only second-granularity clock.now, so backoff
   meant busy-waiting against the cpu_ms budget, rate limiting
   was unenforceable, and every pagination loop hand-rolled its
   own termination/loop protection (or lacked it). There are no
   closures, so retry cannot wrap an arbitrary operation; it
   lives on the net capability as a session handle carrying an
   explicit policy, mirroring the round-6 io handles (registry-
   checked, scope re-checked on every attempt, every primitive
   operation charges @limit).

   Session policy (validated at open, E_NET_002, fail-closed
   before any request): min_interval_ms spaces request starts
   (rate limit, across calls and pages), max_attempts bounds
   retries, base/max_delay_ms bound exponential backoff with
   equal jitter, deadline_ms (0 = none) bounds the wall time an
   operation may spend waiting + starting attempts. Every
   attempt charges @limit and its body counts toward net_bytes,
   so budgets deduct exactly as for one-shot calls; exceeding
   deadline/@limit/net_bytes is E_BUDGET and stops immediately
   (never retried, never silently truncated). Retryable: a
   transport failure (E_NET_001) or status 408/429/500/502/503/
   504; Retry-After (integer seconds) raises the delay, capped
   by max_delay_ms. Attempts exhausted returns the last result
   (Response or Err) for the caller to inspect. Retrying a
   non-idempotent request replays it: that choice is the
   caller's, stated in SPEC. Jitter comes from the runtime PRNG
   under the net effect (timing is part of the net operation).

   Pager: cursor form substitutes a percent-encoded {cursor}
   into a URL template and reads the next cursor from a dotted
   JSON field (missing/null/"" ends); page form substitutes
   {page} and ends on an empty items array (dotted field, "."
   = top-level array; the empty page is not returned). Guards:
   max_pages and per-pager max_bytes are budgets (exceeding is
   E_BUDGET, the page is withheld -- truncation is never
   silent), a repeated cursor is E_NET_003, a non-2xx page or
   a body that does not match the declared shape is E_NET_003.
   Pages fetch through the session, so rate limit/retry/deadline
   apply per page; the template host is scope-checked at open
   and again on every fetch/redirect hop. */
static MouResult net_policy_err(const char *what, int64_t value,
                                const char *range) {
  char msg[256];
  snprintf(msg, sizeof msg, "%s = %lld is outside %s", what,
           (long long)value, range);
  return mou_err_result_expected("E_NET_002", msg, range);
}
static int64_t net_jitter_below(int64_t n) { /* [0, n] */
  if (n <= 0) return 0;
  static int seeded;
  if (!seeded) { srand((unsigned)(now_ms() ^ getpid())); seeded = 1; }
  return rand() % (n + 1);
}
MouResult mou_cap_net_open_session(MouCap cap, int64_t min_interval_ms,
                                   int64_t max_attempts,
                                   int64_t base_delay_ms,
                                   int64_t max_delay_ms,
                                   int64_t deadline_ms) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  NetCap nc;
  if (!net_cap_parse(cap, &nc)) return cap_kind_err(cap, "net");
  if (min_interval_ms < 0 || min_interval_ms > 3600000)
    return net_policy_err("open_session min_interval_ms",
                          min_interval_ms, "min_interval_ms in [0, 3600000]");
  if (max_attempts < 1 || max_attempts > 100)
    return net_policy_err("open_session max_attempts", max_attempts,
                          "max_attempts in [1, 100]");
  if (base_delay_ms < 0 || base_delay_ms > 60000)
    return net_policy_err("open_session base_delay_ms", base_delay_ms,
                          "base_delay_ms in [0, 60000]");
  if (max_delay_ms < base_delay_ms || max_delay_ms > 3600000)
    return net_policy_err("open_session max_delay_ms", max_delay_ms,
                          "max_delay_ms in [base_delay_ms, 3600000]");
  if (deadline_ms < 0 || deadline_ms > 86400000)
    return net_policy_err("open_session deadline_ms", deadline_ms,
                          "deadline_ms in [0, 86400000]");
  MouHandle *h = mou_handle_new(MOU_H_NET_SESSION, -1, nc.host_scope,
                                nc.host_scope);
  h->net_cap.kind = mou_dup(cap.kind, strlen(cap.kind) + 1);
  h->net_cap.scope = mou_dup(cap.scope, strlen(cap.scope) + 1);
  h->min_interval_ms = min_interval_ms;
  h->max_attempts = max_attempts;
  h->base_delay_ms = base_delay_ms;
  h->max_delay_ms = max_delay_ms;
  h->deadline_ms = deadline_ms;
  return mou_handle_result(h, "net.session");
}
static MouHandle *net_session_of(MouCap cap) {
  return mou_handle_of(cap, "net.session", MOU_H_NET_SESSION);
}
static MouResult net_deadline_err(MouHandle *h, int64_t elapsed,
                                  int64_t wait) {
  char msg[256], exp[64];
  snprintf(msg, sizeof msg,
           "net session deadline exceeded: deadline_ms %lld, "
           "elapsed %lld ms, next wait %lld ms would pass it; "
           "no further request sent",
           (long long)h->deadline_ms, (long long)elapsed,
           (long long)wait);
  snprintf(exp, sizeof exp, "deadline_ms <= %lld",
           (long long)h->deadline_ms);
  return mou_err_result_expected("E_BUDGET", msg, exp);
}
static int net_status_retryable(int64_t status) {
  return status == 408 || status == 429 || status == 500 ||
         status == 502 || status == 503 || status == 504;
}
static int64_t net_retry_after_ms(const char *headers) {
  MouStr v = net_header_value(headers, "retry-after");
  if (v.len == 0 || v.len > 9) return -1;
  int64_t secs = 0;
  for (int64_t i = 0; i < v.len; i++) {
    if (!isdigit((unsigned char)v.data[i])) return -1;
    secs = secs * 10 + (v.data[i] - '0');
  }
  return secs * 1000;
}
/* one session operation: rate spacing + retry loop. Charges
   @limit per attempt; deadline bounds waits and attempt starts
   (an attempt may finish past it, bounded by curl's 10s). */
static MouResult net_session_fetch(MouHandle *h, MouStr method,
                                   MouStr url, MouStr body,
                                   MouList headers, int follow,
                                   int charge_first) {
  int64_t start = now_ms();
  MouResult last;
  memset(&last, 0, sizeof last);
  for (int64_t attempt = 1; attempt <= h->max_attempts; attempt++) {
    int64_t wait = 0;
    if (h->has_last && h->min_interval_ms > 0) {
      int64_t earliest = h->last_start_ms + h->min_interval_ms;
      int64_t now = now_ms();
      if (earliest > now) wait = earliest - now;
    }
    if (h->deadline_ms > 0) {
      int64_t elapsed = now_ms() - start;
      if (elapsed + wait > h->deadline_ms)
        return net_deadline_err(h, elapsed, wait);
    }
    if (wait > 0) mou_sleep_ms(wait);
    if (attempt > 1 || charge_first) {
      const char *lim = effect_charge("net");
      if (lim)
        return mou_err_result_expected("E_BUDGET", lim, limit_expected);
    }
    h->last_start_ms = now_ms();
    h->has_last = 1;
    last = net_request_inner(h->net_cap, method, url, body, headers,
                             follow);
    int retryable;
    int64_t retry_after = -1;
    if (!last.ok) {
      MouStr code = last.errv.err.code;
      retryable = mou_str_eq(code, mou_str_lit("E_NET_001", 9));
    } else {
      retryable = net_status_retryable(last.val.resp.status);
      if (retryable)
        retry_after = net_retry_after_ms(last.val.resp.headers);
    }
    if (!retryable || attempt == h->max_attempts) return last;
    /* exponential backoff base * 2^(attempt-1), capped, equal
       jitter: delay in [capped/2, capped]; Retry-After raises
       it, still capped by max_delay_ms */
    int64_t capped = h->base_delay_ms;
    for (int64_t i = 1; i < attempt && capped < h->max_delay_ms; i++)
      capped = capped > h->max_delay_ms / 2 ? h->max_delay_ms
                                            : capped * 2;
    if (capped > h->max_delay_ms) capped = h->max_delay_ms;
    int64_t delay = capped / 2 + net_jitter_below(capped - capped / 2);
    if (retry_after > delay) delay = retry_after;
    if (delay > h->max_delay_ms) delay = h->max_delay_ms;
    if (h->deadline_ms > 0) {
      int64_t elapsed = now_ms() - start;
      if (elapsed + delay > h->deadline_ms)
        return net_deadline_err(h, elapsed, delay);
    }
    if (delay > 0) mou_sleep_ms(delay);
  }
  return last; /* unreachable: max_attempts >= 1 */
}
static MouResult net_session_op(MouCap cap, MouStr method, MouStr url,
                                MouStr body, MouList headers,
                                int follow, const char *op) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = net_session_of(cap);
  if (!h) return cap_kind_err(cap, "net.session");
  if (h->closed) {
    char msg[256];
    snprintf(msg, sizeof msg, "%s on a closed NetSession for '%s'",
             op, h->path);
    return mou_err_result("E_NET_003", msg);
  }
  /* validate once, before any attempt: a malformed request is
     not a transient failure and must not be retried */
  MouResult valid = net_validate_request(method, headers);
  if (!valid.ok) return valid;
  return net_session_fetch(h, method, url, body, headers, follow, 0);
}
MouResult mou_cap_net_session_get(MouCap cap, MouStr url) {
  return net_session_op(cap, mou_str_lit("GET", 3), url,
                        mou_str_lit("", 0), mou_list_new(), 0,
                        "NetSession.get");
}
MouResult mou_cap_net_session_request(MouCap cap, MouStr method,
                                      MouStr url, MouStr body,
                                      MouList headers) {
  return net_session_op(cap, method, url, body, headers, 1,
                        "NetSession.request");
}
MouResult mou_cap_net_session_close(MouCap cap) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = net_session_of(cap);
  if (!h) return cap_kind_err(cap, "net.session");
  h->closed = 1; /* idempotent; no fd to release */
  return mou_result_ok(mou_box_unit(0));
}

/* --- pager --- */
static int net_field_ok(MouStr field, int allow_dot) {
  if (field.len == 0 || field.len > 512) return 0;
  if (allow_dot && field.len == 1 && field.data[0] == '.') return 1;
  if (field.data[0] == '.' || field.data[field.len - 1] == '.')
    return 0;
  for (int64_t i = 0; i < field.len; i++) {
    unsigned char c = (unsigned char)field.data[i];
    if (c <= ' ' || c == 0x7f) return 0;
    if (c == '.' && field.data[i + 1] == '.') return 0;
  }
  return 1;
}
/* substitute every {placeholder} in template with value
   (percent-encoded when encode=1); returns malloc'd-by-arena
   string or NULL when the result would exceed the URL limit */
static char *net_template_subst(const char *tmpl, const char *ph,
                                const char *value, int encode) {
  size_t ph_len = strlen(ph), v_len = strlen(value);
  size_t out_cap = strlen(tmpl) + 1;
  for (const char *p = tmpl; (p = strstr(p, ph)) != NULL; p += ph_len)
    out_cap += v_len * 3;
  if (out_cap >= 2048) return NULL;
  char *out = mou_alloc(out_cap);
  size_t o = 0;
  const char *p = tmpl;
  for (;;) {
    const char *hit = strstr(p, ph);
    if (!hit) {
      strcpy(out + o, p);
      break;
    }
    memcpy(out + o, p, (size_t)(hit - p));
    o += (size_t)(hit - p);
    if (encode) {
      static const char hex[] = "0123456789ABCDEF";
      for (size_t i = 0; i < v_len; i++) {
        unsigned char c = (unsigned char)value[i];
        if (isalnum(c) || c == '-' || c == '.' || c == '_' ||
            c == '~') {
          out[o++] = (char)c;
        } else {
          out[o++] = '%';
          out[o++] = hex[c >> 4];
          out[o++] = hex[c & 15];
        }
      }
    } else {
      memcpy(out + o, value, v_len);
      o += v_len;
    }
    p = hit + ph_len;
  }
  return out;
}
static MouResult net_open_pager(MouCap cap, MouStr tmpl, MouStr field,
                                int64_t max_pages, int64_t max_bytes,
                                int kind, MouStr initial_cursor,
                                int64_t start_page) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *sess = net_session_of(cap);
  if (!sess) return cap_kind_err(cap, "net.session");
  if (sess->closed)
    return mou_err_result("E_NET_003",
                          "open pager on a closed NetSession");
  const char *ph = kind == 1 ? "{cursor}" : "{page}";
  char *tmpl_c = mou_dup(tmpl.data, (size_t)tmpl.len + 1);
  tmpl_c[tmpl.len] = 0;
  int tmpl_bad = tmpl.len == 0 || tmpl.len >= 2048 ||
                 !strstr(tmpl_c, ph);
  for (int64_t i = 0; !tmpl_bad && i < tmpl.len; i++) {
    unsigned char c = (unsigned char)tmpl.data[i];
    if (c <= ' ' || c == 0x7f) tmpl_bad = 1;
  }
  if (tmpl_bad) {
    char msg[256];
    snprintf(msg, sizeof msg,
             "pager url_template must be an http/https URL "
             "containing %s (no whitespace, under 2048 bytes)", ph);
    return mou_err_result_expected("E_NET_002", msg,
                                   "url_template containing placeholder");
  }
  if (!net_field_ok(field, kind == 2)) {
    char msg[256];
    snprintf(msg, sizeof msg,
             "pager %s field '%.*s' is not a dotted JSON field "
             "path%s", kind == 1 ? "cursor" : "items",
             (int)(field.len < 100 ? field.len : 100), field.data,
             kind == 2 ? " (or \".\" for a top-level array)" : "");
    return mou_err_result_expected("E_NET_002", msg,
                                   "dotted JSON field path");
  }
  if (max_pages < 1 || max_pages > 10000)
    return net_policy_err("pager max_pages", max_pages,
                          "max_pages in [1, 10000]");
  if (max_bytes < 0)
    return net_policy_err("pager max_bytes", max_bytes,
                          "max_bytes >= 0 (0 = no per-pager limit)");
  if (kind == 2 && (start_page < 0 || start_page > 1000000000))
    return net_policy_err("pager start_page", start_page,
                          "start_page in [0, 1000000000]");
  /* scope-check the template host at open (dummy substitution),
     so a misdeclared pager fails before the first page */
  char *probe = net_template_subst(tmpl_c, ph, "0", 0);
  NetCap nc;
  if (!probe || !net_cap_parse(sess->net_cap, &nc))
    return mou_err_result("E_NET_002", "pager url_template too long");
  char host[512];
  int port = 80, is_https = 0;
  MouStr probe_str = {probe, (int64_t)strlen(probe)};
  if (!url_parse_host(probe_str, host, sizeof host, &port, &is_https) ||
      !net_host_in_scope(nc.host_scope, host)) {
    char msg[1024];
    snprintf(msg, sizeof msg,
             "pager url_template host is not in capability scope "
             "'%s' (attempted template '%.*s')",
             nc.host_scope,
             (int)(tmpl.len < 200 ? tmpl.len : 200), tmpl.data);
    return mou_err_result_expected("E_CAP_001", msg, nc.host_scope);
  }
  MouHandle *h = mou_handle_new(MOU_H_PAGER, -1, nc.host_scope,
                                nc.host_scope);
  h->session = sess;
  h->pager_kind = kind;
  h->url_template = tmpl_c;
  h->field = mou_dup(field.data, (size_t)field.len + 1);
  h->field[field.len] = 0;
  h->cursor = mou_dup(initial_cursor.data,
                      (size_t)initial_cursor.len + 1);
  h->cursor[initial_cursor.len] = 0;
  h->page = start_page;
  h->max_pages = max_pages;
  h->max_bytes = max_bytes;
  return mou_handle_result(h, "net.pager");
}
MouResult mou_cap_net_session_open_cursor_pager(
    MouCap cap, MouStr tmpl, MouStr initial_cursor, MouStr cursor_field,
    int64_t max_pages, int64_t max_bytes) {
  return net_open_pager(cap, tmpl, cursor_field, max_pages, max_bytes,
                        1, initial_cursor, 0);
}
MouResult mou_cap_net_session_open_page_pager(
    MouCap cap, MouStr tmpl, int64_t start_page, MouStr items_field,
    int64_t max_pages, int64_t max_bytes) {
  return net_open_pager(cap, tmpl, items_field, max_pages, max_bytes,
                        2, mou_str_lit("", 0), start_page);
}
/* dotted field traversal; returns 1 and fills *out when present,
   0 when a segment is missing / not an object */
static int net_json_field(MouJson j, const char *field, MouJson *out) {
  if (!strcmp(field, ".")) {
    *out = j;
    return 1;
  }
  MouJson cur = j;
  const char *p = field;
  for (;;) {
    const char *dot = strchr(p, '.');
    size_t seg = dot ? (size_t)(dot - p) : strlen(p);
    MouStr key = {p, (int64_t)seg};
    MouResult r = mou_json_get(cur, key);
    if (!r.ok) return 0;
    cur = r.val;
    if (!dot) break;
    p = dot + 1;
  }
  *out = cur;
  return 1;
}
static int net_seen_contains(MouHandle *h, const char *cursor) {
  for (int64_t i = 0; i < h->seen_len; i++)
    if (!strcmp(h->seen[i], cursor)) return 1;
  return 0;
}
static void net_seen_add(MouHandle *h, const char *cursor) {
  if (h->seen_len == h->seen_cap) {
    int64_t ncap = h->seen_cap ? h->seen_cap * 2 : 16;
    char **ns = mou_alloc(sizeof(char *) * (size_t)ncap);
    if (h->seen)
      memcpy(ns, h->seen, sizeof(char *) * (size_t)h->seen_len);
    h->seen = ns;
    h->seen_cap = ncap;
  }
  h->seen[h->seen_len++] = mou_dup(cursor, strlen(cursor) + 1);
  gc_write_barrier(h->seen); /* handle scan marks the array, not
                               the cursor strings behind an old one */
}
static MouResult net_pager_fail(MouHandle *h, const char *msg) {
  h->pager_failed = 1;
  return mou_err_result("E_NET_003", msg);
}
MouResult mou_cap_pager_next_page(MouCap cap) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "net.pager", MOU_H_PAGER);
  if (!h) return cap_kind_err(cap, "net.pager");
  if (h->closed)
    return mou_err_result("E_NET_003", "next_page on a closed Pager");
  if (h->pager_failed)
    return mou_err_result("E_NET_003",
                          "next_page on a Pager that already failed; "
                          "open a new pager to restart pagination");
  if (h->pager_done)
    return mou_result_ok(mou_box_option(mou_none()));
  if (h->session->closed)
    return net_pager_fail(h, "pager's NetSession is closed");
  if (h->pages_done >= h->max_pages) {
    h->pager_failed = 1;
    char msg[256], exp[64];
    snprintf(msg, sizeof msg,
             "pager max_pages budget exceeded: %lld pages fetched "
             "and the server indicated more; refusing to truncate "
             "silently", (long long)h->max_pages);
    snprintf(exp, sizeof exp, "max_pages <= %lld",
             (long long)h->max_pages);
    return mou_err_result_expected("E_BUDGET", msg, exp);
  }
  char *url;
  if (h->pager_kind == 1) {
    if (net_seen_contains(h, h->cursor)) {
      char msg[512];
      snprintf(msg, sizeof msg,
               "pager cursor loop: cursor '%.*s' was already used; "
               "refusing to fetch it again",
               (int)(strlen(h->cursor) < 100 ? strlen(h->cursor) : 100),
               h->cursor);
      return net_pager_fail(h, msg);
    }
    net_seen_add(h, h->cursor);
    url = net_template_subst(h->url_template, "{cursor}", h->cursor, 1);
  } else {
    char page_buf[32];
    snprintf(page_buf, sizeof page_buf, "%lld", (long long)h->page);
    url = net_template_subst(h->url_template, "{page}", page_buf, 0);
  }
  if (!url)
    return net_pager_fail(h, "pager page URL exceeds 2048 bytes");
  MouStr url_str = {url, (int64_t)strlen(url)};
  MouResult r = net_session_fetch(h->session, mou_str_lit("GET", 3),
                                  url_str, mou_str_lit("", 0),
                                  mou_list_new(), 1, 0);
  if (!r.ok) {
    /* transport/budget/scope failure: the pager cannot advance */
    h->pager_failed = 1;
    return r;
  }
  MouResponse resp = r.val.resp;
  h->pages_done++;
  h->bytes_done += resp.body.len;
  if (h->max_bytes > 0 && h->bytes_done > h->max_bytes) {
    h->pager_failed = 1;
    char msg[256], exp[64];
    snprintf(msg, sizeof msg,
             "pager max_bytes budget exceeded: limit %lld, fetched "
             "%lld body bytes; page withheld",
             (long long)h->max_bytes, (long long)h->bytes_done);
    snprintf(exp, sizeof exp, "max_bytes <= %lld",
             (long long)h->max_bytes);
    return mou_err_result_expected("E_BUDGET", msg, exp);
  }
  if (resp.status < 200 || resp.status >= 300) {
    char msg[256];
    snprintf(msg, sizeof msg,
             "pager page %lld returned status %lld (after session "
             "retries); pagination stopped",
             (long long)h->pages_done, (long long)resp.status);
    return net_pager_fail(h, msg);
  }
  MouResult parsed = mou_json_parse(resp.body);
  if (!parsed.ok)
    return net_pager_fail(h, "pager page body is not valid JSON");
  MouJson j = parsed.val;
  if (h->pager_kind == 2) {
    MouJson items;
    if (!net_json_field(j, h->field, &items)) {
      char msg[512];
      snprintf(msg, sizeof msg,
               "pager items field '%s' is missing on page %lld",
               h->field, (long long)h->pages_done);
      return net_pager_fail(h, msg);
    }
    MouStr t = mou_json_type_of(items);
    if (!mou_str_eq(t, mou_str_lit("array", 5))) {
      char msg[512];
      snprintf(msg, sizeof msg,
               "pager items field '%s' is not an array on page %lld",
               h->field, (long long)h->pages_done);
      return net_pager_fail(h, msg);
    }
    if (mou_json_len(items) == 0) {
      h->pager_done = 1;
      return mou_result_ok(mou_box_option(mou_none()));
    }
    h->page++;
    return mou_result_ok(mou_box_option(mou_some(r.val)));
  }
  /* cursor form: missing/null/"" next cursor ends pagination;
     this page is still returned */
  MouJson next;
  if (!net_json_field(j, h->field, &next) || mou_json_is_null(next)) {
    h->pager_done = 1;
    return mou_result_ok(mou_box_option(mou_some(r.val)));
  }
  MouStr t = mou_json_type_of(next);
  char next_buf[1024];
  if (mou_str_eq(t, mou_str_lit("string", 6))) {
    MouStr cs = next.s;
    if (cs.len == 0) {
      h->pager_done = 1;
      return mou_result_ok(mou_box_option(mou_some(r.val)));
    }
    if (cs.len >= (int64_t)sizeof next_buf)
      return net_pager_fail(h, "pager next cursor is too long");
    memcpy(next_buf, cs.data, (size_t)cs.len);
    next_buf[cs.len] = 0;
  } else if (mou_str_eq(t, mou_str_lit("int", 3))) {
    snprintf(next_buf, sizeof next_buf, "%lld", (long long)next.i);
  } else {
    char msg[512];
    snprintf(msg, sizeof msg,
             "pager cursor field '%s' is not a string/int/null on "
             "page %lld", h->field, (long long)h->pages_done);
    return net_pager_fail(h, msg);
  }
  if (net_seen_contains(h, next_buf)) {
    /* return this page; the loop is refused on the next call so
       no fetched data is lost, and the Err cannot be missed by
       a caller looping until none */
    h->cursor = mou_dup(next_buf, strlen(next_buf) + 1);
    return mou_result_ok(mou_box_option(mou_some(r.val)));
  }
  h->cursor = mou_dup(next_buf, strlen(next_buf) + 1);
  return mou_result_ok(mou_box_option(mou_some(r.val)));
}
MouResult mou_cap_pager_close(MouCap cap) {
  const char *lim = effect_charge("net");
  if (lim) return mou_err_result_expected("E_BUDGET", lim, limit_expected);
  MouHandle *h = mou_handle_of(cap, "net.pager", MOU_H_PAGER);
  if (!h) return cap_kind_err(cap, "net.pager");
  h->closed = 1; /* idempotent */
  return mou_result_ok(mou_box_unit(0));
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
  char msg[1024], scope[512];
  cap_display_scope(cap, scope, sizeof scope);
  snprintf(msg, sizeof msg,
           "cannot narrow %s scope '%s' to '%.*s': not inside the "
           "declared scope (narrowing can only shrink a capability)",
           cap.kind, scope,
           (int)(value.len < 200 ? value.len : 200), value.data);
  return mou_err_result_expected("E_CAP_001", msg, scope);
}
MouResult mou_cap_narrow(MouCap cap, MouStr value) {
  const char *effect = NULL;
  if (!strcmp(cap.kind, "net") || !strcmp(cap.kind, "net.proxy") ||
      !strcmp(cap.kind, "net.proxy_env"))
    effect = "net";
  else if (!strcmp(cap.kind, "io.read") ||
           !strcmp(cap.kind, "io.read_dir")) effect = "io.read";
  else if (!strcmp(cap.kind, "io.write") ||
           !strcmp(cap.kind, "io.write_dir")) effect = "io.write";
  else if (!strcmp(cap.kind, "proc")) effect = "proc";
  if (!effect) {
    char msg[512], scope[512];
    cap_display_scope(cap, scope, sizeof scope);
    snprintf(msg, sizeof msg,
             "capability kind '%s' has no scope to narrow", cap.kind);
    return mou_err_result_expected("E_CAP_001", msg, scope);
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
  if (!strcmp(cap.kind, "net") || !strcmp(cap.kind, "net.proxy") ||
      !strcmp(cap.kind, "net.proxy_env")) {
    /* narrowing shrinks the host scope only; the declared egress
       (direct / literal proxy / env proxy) is preserved verbatim
       and cannot be changed by the narrowing value */
    NetCap nc;
    if (!net_cap_parse(cap, &nc)) return narrow_err(cap, value);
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
    if (!net_host_in_scope(nc.host_scope, host))
      return narrow_err(cap, value);
    size_t scope_len = (size_t)value.len;
    if (nc.mode == NET_PROXY_LITERAL)
      scope_len += 1 + strlen(nc.proxy);
    char *copy = mou_alloc(scope_len + 1);
    memcpy(copy, host, (size_t)value.len);
    if (nc.mode == NET_PROXY_LITERAL) {
      copy[value.len] = '\n';
      strcpy(copy + value.len + 1, nc.proxy);
    } else {
      copy[value.len] = 0;
    }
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

/* proc.run_with env audit (round 3): stdin and cwd do not widen
   authority -- argv already carries arbitrary paths, and stdin is
   data the program itself supplies. env can widen it: PATH would
   redirect bare-name resolution away from the declared command,
   and LD_/DYLD_ loader variables would inject code into it.
   Those keys are denied (E_CAP_001); other keys overlay the
   inherited environment (the compiler itself needs PATH/HOME
   inheritance for cc). Keys must match [A-Za-z_][A-Za-z0-9_]*. */
static int proc_env_key_denied(const char *key, size_t klen) {
  if (klen == 4 && !memcmp(key, "PATH", 4)) return 1;
  if (klen > 3 && !memcmp(key, "LD_", 3)) return 1;
  if (klen > 5 && !memcmp(key, "DYLD_", 5)) return 1;
  return 0;
}
extern char **environ;
static MouResult proc_run_internal(MouCap cap, MouList args,
                                   const MouStr *stdin_data,
                                   MouList env, MouStr cwd) {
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
  /* cwd: "" inherits; otherwise must name an existing directory
     (checked pre-fork so the error is precise; the child chdirs) */
  char *cwd_z = NULL;
  if (cwd.len > 0) {
    if (memchr(cwd.data, '\0', (size_t)cwd.len))
      return mou_err_result("E_PROC_001", "proc cwd contains a NUL byte");
    cwd_z = mou_alloc((size_t)cwd.len + 1);
    memcpy(cwd_z, cwd.data, (size_t)cwd.len);
    struct stat st;
    if (stat(cwd_z, &st) != 0 || !S_ISDIR(st.st_mode)) {
      char msg[512];
      snprintf(msg, sizeof msg, "proc cwd '%s' is not a directory",
               cwd_z);
      return mou_err_result("E_PROC_001", msg);
    }
  }
  /* env overlay: validate entries, build envp (NULL = inherit).
     With an overlay, execve needs explicit PATH resolution for a
     bare scope name, using the inherited PATH (PATH itself is a
     denied override, so resolution cannot be redirected). */
  char **envp = NULL;
  char **candidates = NULL;
  int ncandidates = 0;
  if (env.len > 0) {
    int nenv = 0;
    while (environ[nenv]) nenv++;
    envp = mou_alloc(sizeof(char *) * (size_t)(nenv + env.len + 1));
    for (int i = 0; i < nenv; i++) envp[i] = environ[i];
    int total = nenv;
    for (int64_t i = 0; i < env.len; i++) {
      MouVal v = env.items[i];
      if (v.tag != MOU_TAG_STR)
        return mou_err_result("E_CAP_001", "proc env entry is not a Str");
      if (v.s.len > 0 && memchr(v.s.data, '\0', (size_t)v.s.len))
        return mou_err_result("E_CAP_001",
                              "proc env entry contains a NUL byte");
      const char *eq = memchr(v.s.data, '=', (size_t)v.s.len);
      if (!eq || eq == v.s.data)
        return mou_err_result("E_CAP_001",
          "proc env entry must be KEY=VALUE with a non-empty key");
      size_t klen = (size_t)(eq - v.s.data);
      int key_ok = isalpha((unsigned char)v.s.data[0]) ||
                   v.s.data[0] == '_';
      for (size_t k = 1; k < klen && key_ok; k++)
        key_ok = isalnum((unsigned char)v.s.data[k]) ||
                 v.s.data[k] == '_';
      if (!key_ok)
        return mou_err_result("E_CAP_001",
          "proc env key must match [A-Za-z_][A-Za-z0-9_]*");
      if (proc_env_key_denied(v.s.data, klen)) {
        char msg[256];
        snprintf(msg, sizeof msg,
                 "proc env key '%.*s' is denied (PATH and loader "
                 "variables would redirect the declared command)",
                 (int)(klen < 100 ? klen : 100), v.s.data);
        return mou_err_result_expected("E_CAP_001", msg, cap.scope);
      }
      char *entry = mou_alloc((size_t)v.s.len + 1);
      memcpy(entry, v.s.data, (size_t)v.s.len);
      int replaced = 0;
      for (int j = 0; j < total; j++) {
        if (!strncmp(envp[j], entry, klen) && envp[j][klen] == '=') {
          envp[j] = entry;
          replaced = 1;
          break;
        }
      }
      if (!replaced) envp[total++] = entry;
    }
    envp[total] = NULL;
    gc_write_barrier(envp);
    if (!strchr(cap.scope, '/')) {
      const char *path = getenv("PATH");
      if (!path || !*path) path = "/usr/bin:/bin";
      int ndirs = 1;
      for (const char *p = path; *p; p++) if (*p == ':') ndirs++;
      candidates = mou_alloc(sizeof(char *) * (size_t)ndirs);
      const char *start = path;
      for (const char *p = path;; p++) {
        if (*p == ':' || *p == 0) {
          size_t dlen = (size_t)(p - start);
          const char *dir = dlen ? start : ".";
          size_t dl = dlen ? dlen : 1;
          char *cand = mou_alloc(dl + 1 + strlen(cap.scope) + 1);
          memcpy(cand, dir, dl);
          cand[dl] = '/';
          strcpy(cand + dl + 1, cap.scope);
          candidates[ncandidates++] = cand;
          if (*p == 0) break;
          start = p + 1;
        }
      }
      gc_write_barrier(candidates);
    }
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
  gc_write_barrier(argv);

  int sigchld_fd = proc_sigchld_fd(); /* before fork: no lost wakeup */
  int out_pipe[2], err_pipe[2], exec_pipe[2], in_pipe[2] = {-1, -1};
  if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0 ||
      pipe2(exec_pipe, O_CLOEXEC) != 0 ||
      (stdin_data && pipe(in_pipe) != 0))
    return mou_err_result("E_PROC_001", "pipe failed");
  /* feeding stdin: a child that exits early must not SIGPIPE-kill
     the parent mid-write; ignore it for the run, restore after.
     The child resets it to SIG_DFL before exec. */
  void (*old_sigpipe)(int) = NULL;
  if (stdin_data) old_sigpipe = signal(SIGPIPE, SIG_IGN);
  pid_t pid = fork();
  if (pid < 0) return mou_err_result("E_PROC_001", "fork failed");
  if (pid == 0) {
    /* stdin is /dev/null, never the parent's stdin: inheriting it
       would hand the child ambient input authority (a terminal or
       pipe the capability never declared) and hang batch runs.
       Feeding data is proc.run_with's explicit stdin argument. */
    signal(SIGPIPE, SIG_DFL);
    if (stdin_data) {
      dup2(in_pipe[0], STDIN_FILENO);
      close(in_pipe[0]); close(in_pipe[1]);
    } else {
      int devnull = open("/dev/null", O_RDONLY);
      if (devnull >= 0) dup2(devnull, STDIN_FILENO);
    }
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[0]); close(out_pipe[1]);
    close(err_pipe[0]); close(err_pipe[1]);
    close(exec_pipe[0]);
    if (cwd_z && chdir(cwd_z) != 0) {
      int e = errno;
      ssize_t w = write(exec_pipe[1], &e, sizeof e);
      (void)w;
      _exit(127);
    }
    if (!envp) {
      execvp(cap.scope, argv);
    } else if (candidates) {
      int e = ENOENT;
      for (int i = 0; i < ncandidates; i++) {
        execve(candidates[i], argv, envp);
        if (errno == EACCES) e = EACCES;
        else if (e != EACCES) e = errno;
      }
      errno = e;
    } else {
      execve(cap.scope, argv, envp);
    }
    int e = errno;
    ssize_t w = write(exec_pipe[1], &e, sizeof e);
    (void)w;
    _exit(127);
  }
  close(out_pipe[1]); close(err_pipe[1]); close(exec_pipe[1]);
  int stdin_fd = -1;
  size_t stdin_off = 0;
  if (stdin_data) {
    close(in_pipe[0]);
    stdin_fd = in_pipe[1];
    int fl = fcntl(stdin_fd, F_GETFL);
    if (fl >= 0) fcntl(stdin_fd, F_SETFL, fl | O_NONBLOCK);
    if (stdin_data->len == 0) { close(stdin_fd); stdin_fd = -1; }
  }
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
    struct pollfd pf[5];
    for (int i = 0; i < 3; i++) {
      pf[i].fd = fds[i];
      pf[i].events = POLLIN;
      pf[i].revents = 0;
    }
    pf[3].fd = reaped ? -1 : sigchld_fd;
    pf[3].events = POLLIN;
    pf[3].revents = 0;
    pf[4].fd = stdin_fd;
    pf[4].events = POLLOUT;
    pf[4].revents = 0;
    /* Wake on pipe data, child exit (SIGCHLD self-pipe), or the
       deadline; the 50 ms cap only bounds deadline-kill latency
       for a child that closed its stdio and keeps running. */
    int timeout = remain > 50 ? 50 : (remain > 0 ? (int)remain : 0);
    if (poll(pf, 5, timeout) < 0 && errno != EINTR) break;
    if (stdin_fd >= 0 && (pf[4].revents & (POLLOUT | POLLERR |
                                            POLLHUP))) {
      size_t remain_in = (size_t)stdin_data->len - stdin_off;
      ssize_t w = write(stdin_fd, stdin_data->data + stdin_off,
                        remain_in > 65536 ? 65536 : remain_in);
      if (w > 0) {
        stdin_off += (size_t)w;
        if (stdin_off >= (size_t)stdin_data->len) {
          close(stdin_fd);
          stdin_fd = -1;
        }
      } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
        close(stdin_fd); /* child closed stdin / exited: EPIPE */
        stdin_fd = -1;
      }
    }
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
  if (stdin_fd >= 0) close(stdin_fd);
  if (stdin_data) signal(SIGPIPE, old_sigpipe);
  if (failure) return mou_err_result("E_PROC_001", failure_msg);
  if (exec_errno) {
    char msg[768];
    if (cwd_z)
      snprintf(msg, sizeof msg, "cannot execute '%s' in cwd '%s': %s",
               cap.scope, cwd_z, strerror(exec_errno));
    else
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

MouResult mou_cap_proc_run(MouCap cap, MouList args) {
  MouList no_env = {NULL, 0, 0};
  MouStr no_cwd = {"", 0};
  return proc_run_internal(cap, args, NULL, no_env, no_cwd);
}
MouResult mou_cap_proc_run_with(MouCap cap, MouList args,
                                MouStr stdin_data, MouList env,
                                MouStr cwd) {
  return proc_run_internal(cap, args, &stdin_data, env, cwd);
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
static char *json_copy_num_token(const char *v, const char *endb,
                                 char *stack_buf, size_t stack_cap,
                                 size_t *alloc_out) {
  const char *p = v;
  while (p < endb) {
    unsigned char c = (unsigned char)*p;
    if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' ||
        c == 'e' || c == 'E') {
      p++;
    } else {
      break;
    }
  }
  size_t len = (size_t)(p - v);
  if (len < stack_cap) {
    if (len) memcpy(stack_buf, v, len);
    stack_buf[len] = 0;
    *alloc_out = 0;
    return stack_buf;
  }
  char *buf = mou_alloc_uninit(len + 1);
  memcpy(buf, v, len);
  buf[len] = 0;
  *alloc_out = len + 1;
  return buf;
}
MouResult mou_json_int(MouStr body, MouStr key) {
  const char *v = json_find(body, key);
  if (!v) return json_missing(key);
  char stack_buf[64];
  size_t alloc_n = 0;
  char *tmp = json_copy_num_token(v, body.data + body.len, stack_buf,
                                  sizeof stack_buf, &alloc_n);
  char *end = NULL;
  long long x = strtoll(tmp, &end, 10);
  int ok = (end != tmp);
  if (alloc_n) mou_scratch_free(tmp, alloc_n);
  if (!ok) return json_type_err(key, "integer");
  return mou_result_ok(mou_box_int((int64_t)x));
}
MouResult mou_json_float(MouStr body, MouStr key) {
  const char *v = json_find(body, key);
  if (!v) return json_missing(key);
  char stack_buf[128];
  size_t alloc_n = 0;
  char *tmp = json_copy_num_token(v, body.data + body.len, stack_buf,
                                  sizeof stack_buf, &alloc_n);
  char *end = NULL;
  double x = strtod(tmp, &end);
  int ok = (end != tmp);
  if (alloc_n) mou_scratch_free(tmp, alloc_n);
  if (!ok) return json_type_err(key, "number");
  return mou_result_ok(mou_box_float(x));
}
MouResult mou_json_bool(MouStr body, MouStr key) {
  const char *v = json_find(body, key);
  if (!v) return json_missing(key);
  size_t avail = (size_t)((body.data + body.len) - v);
  if (avail >= 4 && !memcmp(v, "true", 4)) return mou_result_ok(mou_box_bool(1));
  if (avail >= 5 && !memcmp(v, "false", 5)) return mou_result_ok(mou_box_bool(0));
  return json_type_err(key, "bool");
}
MouResult mou_json_str(MouStr body, MouStr key) {
  const char *v = json_find(body, key);
  if (!v) return json_missing(key);
  const char *endb = body.data + body.len;
  if (v >= endb || *v != '"') return json_type_err(key, "string");
  v++;
  size_t capb = 256, len = 0;
  char *buf = mou_alloc_uninit(capb);
  while (v < endb && *v != '"') {
    char c = *v++;
    if (c == '\\' && v < endb) {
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
          for (int i = 0; i < 4 && v < endb && isxdigit((unsigned char)*v); i++, v++) {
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
            if (len + 2 > capb) { size_t oc = capb; capb *= 2; char *nb = mou_alloc_uninit(capb); memcpy(nb, buf, len); mou_scratch_free(buf, oc); buf = nb; }
            buf[len++] = tmp[i];
          }
          continue;
        }
        default: c = e; break;
      }
    }
    if (len + 2 > capb) { size_t oc = capb; capb *= 2; char *nb = mou_alloc_uninit(capb); memcpy(nb, buf, len); mou_scratch_free(buf, oc); buf = nb; }
    buf[len++] = c;
  }
  if (v >= endb || *v != '"') {
    mou_scratch_free(buf, capb);
    return json_type_err(key, "string (unterminated)");
  }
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
  int64_t start = p->pos;
  while (p->pos < p->body.len) {
    unsigned char c = (unsigned char)p->body.data[p->pos];
    if (c == '"') {
      int64_t len = p->pos - start;
      p->pos++;
      if (len == 0) {
        out->data = "";
        out->len = 0;
        return mou_result_ok(mou_box_unit(0));
      }
      char *buf = mou_alloc_uninit((size_t)len + 1);
      memcpy(buf, p->body.data + start, (size_t)len);
      buf[len] = 0;
      out->data = buf;
      out->len = len;
      return mou_result_ok(mou_box_unit(0));
    }
    if (c == '\\' || c < 0x20) break;
    p->pos++;
  }
  if (p->pos >= p->body.len)
    return mou_err_result("E_JSON_001", "json.parse: unterminated string");
  size_t prefix = (size_t)(p->pos - start);
  size_t capb = prefix + 64;
  if (capb < 64) capb = 64;
  size_t len = prefix;
  char *buf = mou_alloc_uninit(capb);
  if (prefix) memcpy(buf, p->body.data + start, prefix);
  for (;;) {
    if (p->pos >= p->body.len) {
      mou_scratch_free(buf, capb);
      return mou_err_result("E_JSON_001", "json.parse: unterminated string");
    }
    unsigned char c = (unsigned char)p->body.data[p->pos++];
    if (c == '"') break;
    char tmp[4];
    int tn = 0;
    if (c == '\\') {
      if (p->pos >= p->body.len) {
        mou_scratch_free(buf, capb);
        return mou_err_result("E_JSON_001", "json.parse: bad escape");
      }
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
          if (!json_hex4(p, &cp)) {
            mou_scratch_free(buf, capb);
            return mou_err_result("E_JSON_001", "json.parse: bad \\u escape");
          }
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            unsigned lo;
            if (p->pos + 2 <= p->body.len &&
                p->body.data[p->pos] == '\\' &&
                p->body.data[p->pos + 1] == 'u') {
              p->pos += 2;
              if (!json_hex4(p, &lo) || lo < 0xDC00 || lo > 0xDFFF) {
                mou_scratch_free(buf, capb);
                return mou_err_result("E_JSON_001",
                                      "json.parse: bad surrogate pair");
              }
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else {
              mou_scratch_free(buf, capb);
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
          mou_scratch_free(buf, capb);
          return mou_err_result("E_JSON_001", "json.parse: bad escape");
      }
    } else {
      if (c < 0x20) {
        mou_scratch_free(buf, capb);
        return mou_err_result("E_JSON_001",
                              "json.parse: control character in string");
      }
      tmp[tn++] = (char)c;
    }
    if (len + (size_t)tn + 1 > capb) {
      size_t oc = capb;
      capb *= 2;
      char *nb = mou_alloc_uninit(capb);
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
          gc_write_barrier(node->vals);
        } else {
          if (node->len == capn) {
            int64_t ncap = capn ? capn * 2 : 8;
            MouStr *keys = mou_alloc_uninit(sizeof(MouStr) * (size_t)ncap);
            MouVal *vals = mou_alloc_uninit(sizeof(MouVal) * (size_t)ncap);
            if (node->len) {
              memcpy(keys, node->keys, sizeof(MouStr) * (size_t)node->len);
              memcpy(vals, node->vals, sizeof(MouVal) * (size_t)node->len);
              mou_scratch_free(node->keys, sizeof(MouStr) * (size_t)capn);
              mou_scratch_free(node->vals, sizeof(MouVal) * (size_t)capn);
            }
            node->keys = keys;
            node->vals = vals;
            capn = ncap;
          }
          node->keys[node->len] = key;
          node->vals[node->len] = vr.val;
          node->len++;
          gc_write_barrier(node);
          gc_write_barrier(node->keys);
          gc_write_barrier(node->vals);
        }
      } else {
        if (node->len == capn) {
          int64_t ncap = capn ? capn * 2 : 8;
          MouVal *vals = mou_alloc_uninit(sizeof(MouVal) * (size_t)ncap);
          if (node->len) {
            memcpy(vals, node->vals, sizeof(MouVal) * (size_t)node->len);
            mou_scratch_free(node->vals, sizeof(MouVal) * (size_t)capn);
          }
          node->vals = vals;
          capn = ncap;
        }
        node->vals[node->len++] = vr.val;
        gc_write_barrier(node);
        gc_write_barrier(node->vals);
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
  if (n == 0) return;
  if (b->len + n + 1 > b->cap) {
    size_t ncap = b->cap ? b->cap : 256;
    while (b->len + n + 1 > ncap) ncap *= 2;
    char *nb = mou_alloc_uninit(ncap);
    if (b->len) memcpy(nb, b->buf, b->len);
    if (b->buf) mou_scratch_free(b->buf, b->cap);
    b->buf = nb;
    b->cap = ncap;
  }
  memcpy(b->buf + b->len, data, n);
  b->len += n;
  b->buf[b->len] = 0;
}
static void json_write_str(StrBuf *b, MouStr s) {
  sb_put(b, "\"", 1);
  int64_t run = 0;
  for (int64_t i = 0; i < s.len; i++) {
    unsigned char c = (unsigned char)s.data[i];
    if (c >= 0x20 && c != '"' && c != '\\') continue;
    if (i > run) sb_put(b, s.data + run, (size_t)(i - run));
    switch (c) {
      case '"': sb_put(b, "\\\"", 2); break;
      case '\\': sb_put(b, "\\\\", 2); break;
      case '\b': sb_put(b, "\\b", 2); break;
      case '\f': sb_put(b, "\\f", 2); break;
      case '\n': sb_put(b, "\\n", 2); break;
      case '\r': sb_put(b, "\\r", 2); break;
      case '\t': sb_put(b, "\\t", 2); break;
      default: {
        char tmp[8];
        int tn = snprintf(tmp, sizeof tmp, "\\u%04x", c);
        sb_put(b, tmp, (size_t)tn);
        break;
      }
    }
    run = i + 1;
  }
  if (s.len > run) sb_put(b, s.data + run, (size_t)(s.len - run));
  sb_put(b, "\"", 1);
}
static const MouStr *json_sort_keys_ctx;
static int json_idx_cmp(const void *a, const void *b) {
  int64_t ia = *(const int64_t *)a, ib = *(const int64_t *)b;
  int c = mou_str_cmp(json_sort_keys_ctx[ia], json_sort_keys_ctx[ib]);
  if (c) return c;
  return ia < ib ? -1 : (ia > ib ? 1 : 0);
}
static int64_t *json_sorted_obj_idx(MouJsonNode *node) {
  if (node->len <= 0) return NULL;
  int64_t *idx = mou_alloc_uninit(sizeof(int64_t) * (size_t)node->len);
  for (int64_t i = 0; i < node->len; i++) idx[i] = i;
  if (node->len <= 32) {
    for (int64_t i = 1; i < node->len; i++) {
      int64_t v = idx[i], k = i - 1;
      while (k >= 0 &&
             mou_str_cmp(node->keys[idx[k]], node->keys[v]) > 0) {
        idx[k + 1] = idx[k];
        k--;
      }
      idx[k + 1] = v;
    }
  } else {
    json_sort_keys_ctx = node->keys;
    qsort(idx, (size_t)node->len, sizeof(int64_t), json_idx_cmp);
  }
  return idx;
}
static void json_write(StrBuf *b, MouJson j, int depth) {
  if (depth > 512) { sb_put(b, "null", 4); return; }
  switch (j.tag) {
    case MOU_TAG_JSON: {
      MouJsonNode *node = (MouJsonNode *)j.ptr;
      if (node->kind == 2) {
        sb_put(b, "[", 1);
        for (int64_t i = 0; i < node->len; i++) {
          if (i) sb_put(b, ",", 1);
          json_write(b, node->vals[i], depth + 1);
        }
        sb_put(b, "]", 1);
      } else {
        /* keys ascending: sort an index copy (stable, deterministic) */
        int64_t *idx = json_sorted_obj_idx(node);
        sb_put(b, "{", 1);
        for (int64_t i = 0; i < node->len; i++) {
          if (i) sb_put(b, ",", 1);
          json_write_str(b, node->keys[idx[i]]);
          sb_put(b, ":", 1);
          json_write(b, node->vals[idx[i]], depth + 1);
        }
        sb_put(b, "}", 1);
        if (idx) mou_scratch_free(idx, sizeof(int64_t) * (size_t)node->len);
      }
      break;
    }
    case MOU_TAG_STR: json_write_str(b, j.s); break;
    case MOU_TAG_INT: {
      char tmp[32];
      int tn = snprintf(tmp, sizeof tmp, "%lld", (long long)j.i);
      sb_put(b, tmp, (size_t)tn);
      break;
    }
    case MOU_TAG_FLOAT: {
      if (isnan(j.f) || isinf(j.f)) { sb_put(b, "null", 4); break; }
      char tmp[64];
      /* Fast path for exact integer doubles inside safe int range
         (matches %.*g + ".0" including "-0.0", avoiding 17x snprintf/strtod). */
      if (j.f == 0.0) {
        if (signbit(j.f)) sb_put(b, "-0.0", 4);
        else sb_put(b, "0.0", 3);
        break;
      }
      if (fabs(j.f) < 1e6 && j.f == (double)(int64_t)j.f) {
        int tn = snprintf(tmp, sizeof tmp, "%lld.0", (long long)(int64_t)j.f);
        sb_put(b, tmp, (size_t)tn);
        break;
      }
      snprintf(tmp, sizeof tmp, "%.17g", j.f);
      /* %.17g exposes binary noise (0.10000000000000001); prefer a
         short %.*g that round-trips, penalizing exponent form so
         80.0 prints as 80.0 (not 8e+01), like Python repr */
      int best_score = 1000;
      int best_has_exp = 1;
      for (int prec = 1; prec <= 17; prec++) {
        char cand[64];
        int clen = snprintf(cand, sizeof cand, "%.*g", prec, j.f);
        if (clen <= 0) continue;
        if (strtod(cand, NULL) != j.f) continue;
        int has_exp = (strchr(cand, 'e') || strchr(cand, 'E')) ? 1 : 0;
        int score = clen + (has_exp ? 10 : 0);
        if (score < best_score) {
          best_score = score;
          best_has_exp = has_exp;
          memcpy(tmp, cand, (size_t)clen + 1);
        }
        if (!best_has_exp && clen >= best_score) break;
      }
      size_t tlen = strlen(tmp);
      sb_put(b, tmp, tlen);
      if (!memchr(tmp, '.', tlen) && !memchr(tmp, 'e', tlen) &&
          !memchr(tmp, 'E', tlen))
        sb_put(b, ".0", 2);
      break;
    }
    case MOU_TAG_BOOL:
      if (j.i) sb_put(b, "true", 4);
      else sb_put(b, "false", 5);
      break;
    default: sb_put(b, "null", 4); break;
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
  gc_write_barrier(node);
  gc_write_barrier(node->vals);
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
  gc_write_barrier(node);
  gc_write_barrier(node->keys);
  gc_write_barrier(node->vals);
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
static MouStr time_format_civil(int64_t epoch, MouStr fmt) {
  Civil c = civil_from_epoch(epoch);
  StrBuf b = {NULL, 0, 0};
  int64_t run = 0;
  for (int64_t i = 0; i < fmt.len; i++) {
    if (fmt.data[i] == '%' && i + 1 < fmt.len) {
      if (i > run) sb_put(&b, fmt.data + run, (size_t)(i - run));
      char t = fmt.data[++i];
      char tmp[40];
      int tn = 0;
      int known = 1;
      switch (t) {
        case 'Y':
          if (c.year >= 0 && c.year <= 9999)
            tn = snprintf(tmp, sizeof tmp, "%04lld", (long long)c.year);
          else
            tn = snprintf(tmp, sizeof tmp, "%lld", (long long)c.year);
          break;
        case 'm': tn = snprintf(tmp, sizeof tmp, "%02d", c.mon); break;
        case 'd': tn = snprintf(tmp, sizeof tmp, "%02d", c.day); break;
        case 'H': tn = snprintf(tmp, sizeof tmp, "%02d", c.hour); break;
        case 'M': tn = snprintf(tmp, sizeof tmp, "%02d", c.min); break;
        case 'S': tn = snprintf(tmp, sizeof tmp, "%02d", c.sec); break;
        case '%': tmp[0] = '%'; tn = 1; break;
        default: known = 0; break;
      }
      if (known) sb_put(&b, tmp, (size_t)tn);
      else sb_put(&b, fmt.data + i - 1, 2);
      run = i + 1;
    }
  }
  if (fmt.len > run) sb_put(&b, fmt.data + run, (size_t)(fmt.len - run));
  MouStr r = {b.buf ? b.buf : "", (int64_t)b.len};
  return r;
}
MouStr mou_time_format(int64_t epoch, MouStr fmt) {
  return time_format_civil(epoch, fmt);
}
/* generality round 5: fixed-offset formatting for local report
   timestamps (time.format stays UTC). offset_minutes is minutes
   east of UTC (480 = UTC+8), clamped to +-24h; the shifted epoch
   goes through the same civil conversion, so day/month/year
   rollover is exact. No timezone database / DST: the caller
   supplies the offset, results stay host-independent. */
static int64_t time_offset_seconds(int64_t offset_minutes) {
  if (offset_minutes < -1440) offset_minutes = -1440;
  if (offset_minutes > 1440) offset_minutes = 1440;
  return offset_minutes * 60;
}
static int64_t saturating_add(int64_t a, int64_t b) {
  if (b > 0 && a > INT64_MAX - b) return INT64_MAX;
  if (b < 0 && a < INT64_MIN - b) return INT64_MIN;
  return a + b;
}
MouStr mou_time_format_offset(int64_t epoch, MouStr fmt,
                              int64_t offset_minutes) {
  return time_format_civil(
      saturating_add(epoch, time_offset_seconds(offset_minutes)), fmt);
}
static MouResult time_err(const char *msg) {
  return mou_err_result("E_TIME_001", msg);
}
static MouResult time_parse_civil(MouStr s, MouStr fmt) {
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

MouResult mou_time_parse(MouStr s, MouStr fmt) {
  return time_parse_civil(s, fmt);
}
/* inverse of format_offset: the fields are wall time at the fixed
   offset, so the epoch is the UTC parse minus the offset */
MouResult mou_time_parse_offset(MouStr s, MouStr fmt,
                                int64_t offset_minutes) {
  MouResult r = time_parse_civil(s, fmt);
  if (!r.ok) return r;
  return mou_result_ok(mou_box_int(saturating_add(
      r.val.i, -time_offset_seconds(offset_minutes))));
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
enum { RE_CHAR, RE_SPLIT, RE_ASSERT, RE_MATCH, RE_SAVE };
enum { RE_A_BOL, RE_A_EOL, RE_A_WB, RE_A_NWB };
typedef struct {
  int kind;
  int out, out2;        /* SPLIT: both; CHAR/ASSERT/SAVE: out */
  int assert_kind;
  int save_slot;        /* SAVE: capture slot 2*group / 2*group+1 */
  unsigned char set[32]; /* CHAR: byte bitmap */
} ReState;
typedef struct {
  ReState *st;
  int n, cap;
  int start;
  int ngroups;          /* capturing groups, <= RE_MAX_GROUPS */
  int anchored_bol;     /* 1 iff every path hits RE_A_BOL before CHAR/MATCH */
  int has_first;        /* 1 iff cannot match empty and first_bytes < 256 */
  int first_single;     /* single required start byte, else -1 */
  int min_len;          /* min bytes to match, -1 if unreachable */
  unsigned char first_bytes[32];
} ReProg;
#define RE_MAX_GROUPS 32
enum { RA_CHAR, RA_ASSERT, RA_CAT, RA_ALT, RA_STAR, RA_PLUS, RA_QUEST,
       RA_REPEAT, RA_EMPTY, RA_GROUP };
typedef struct ReAst {
  int kind;
  int assert_kind;
  int group;            /* GROUP: 1-based capture index */
  int rep_min, rep_max; /* REPEAT: max -1 = unbounded */
  unsigned char set[32];
  struct ReAst *l, *r;
} ReAst;
typedef struct {
  MouStr pat;
  int64_t pos;
  const char *err;
  int ngroups;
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
    int group = 0; /* 0 = non-capturing */
    if (re_peek(p) == '?') {
      p->pos++;
      if (re_peek(p) != ':') {
        p->err = "only (?:...) group extension is supported";
        return NULL;
      }
      p->pos++;
    } else {
      group = ++p->ngroups;
      if (group > RE_MAX_GROUPS) {
        p->err = "too many capture groups (max 32)";
        return NULL;
      }
    }
    ReAst *inner = re_parse_alt(p);
    if (!inner) return NULL;
    if (re_peek(p) != ')') { p->err = "missing closing )"; return NULL; }
    p->pos++;
    if (!group) return inner;
    ReAst *a = re_ast_new(p, RA_GROUP);
    a->group = group;
    a->l = inner;
    gc_write_barrier(a);
    return a;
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
  gc_write_barrier(a);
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
      gc_write_barrier(cat);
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
    gc_write_barrier(alt);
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
    case RA_GROUP: {
      int end = re_emit(prog, RE_SAVE);
      if (end < 0) return -1;
      prog->st[end].save_slot = 2 * a->group + 1;
      prog->st[end].out = next;
      int body = re_compile(prog, a->l, end);
      if (body < 0) return -1;
      int begin = re_emit(prog, RE_SAVE);
      if (begin < 0) return -1;
      prog->st[begin].save_slot = 2 * a->group;
      prog->st[begin].out = body;
      return begin;
    }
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
   The cache is a small fixed table keyed by pattern bytes + hash; a
   cached ReProg is read-only during search. Invalid patterns are
   not cached. Replacement is round-robin. */
#define RE_CACHE_SIZE 32
static struct { char *pat; int64_t len; uint64_t hash; ReProg prog; } re_cache[RE_CACHE_SIZE];
static int re_cache_next, re_cache_last;
static void re_compute_meta(ReProg *prog) {
  static unsigned char vis[RE_MAX_STATES];
  static int stk[RE_MAX_STATES];
  static int dist[RE_MAX_STATES];
  static int dq[32768];
  int n = prog->n;
  /* anchored_bol: 1 iff every path from start hits RE_A_BOL before CHAR/MATCH */
  memset(vis, 0, (size_t)n);
  int sp = 0, anchored = 1;
  stk[sp++] = prog->start;
  vis[prog->start] = 1;
  while (sp > 0) {
    int s = stk[--sp];
    ReState *st = &prog->st[s];
    if (st->kind == RE_CHAR || st->kind == RE_MATCH) {
      anchored = 0;
      break;
    }
    if (st->kind == RE_ASSERT && st->assert_kind == RE_A_BOL) continue;
    if (st->kind == RE_SPLIT) {
      if (st->out >= 0 && !vis[st->out]) { vis[st->out] = 1; stk[sp++] = st->out; }
      if (st->out2 >= 0 && !vis[st->out2]) { vis[st->out2] = 1; stk[sp++] = st->out2; }
    } else if (st->out >= 0 && !vis[st->out]) {
      vis[st->out] = 1;
      stk[sp++] = st->out;
    }
  }
  prog->anchored_bol = anchored;
  /* first_bytes bitmap: conservative superset of bytes that can start a match */
  memset(prog->first_bytes, 0, 32);
  memset(vis, 0, (size_t)n);
  sp = 0;
  int can_empty = 0;
  stk[sp++] = prog->start;
  vis[prog->start] = 1;
  while (sp > 0) {
    int s = stk[--sp];
    ReState *st = &prog->st[s];
    if (st->kind == RE_MATCH) {
      can_empty = 1;
    } else if (st->kind == RE_CHAR) {
      for (int i = 0; i < 32; i++) prog->first_bytes[i] |= st->set[i];
    } else if (st->kind == RE_SPLIT) {
      if (st->out >= 0 && !vis[st->out]) { vis[st->out] = 1; stk[sp++] = st->out; }
      if (st->out2 >= 0 && !vis[st->out2]) { vis[st->out2] = 1; stk[sp++] = st->out2; }
    } else if (st->out >= 0 && !vis[st->out]) {
      vis[st->out] = 1;
      stk[sp++] = st->out;
    }
  }
  prog->has_first = 0;
  prog->first_single = -1;
  if (!can_empty) {
    int count = 0, single = -1;
    for (int i = 0; i < 32; i++) {
      unsigned char b = prog->first_bytes[i];
      if (!b) continue;
      for (int bit = 0; bit < 8; bit++) {
        if ((b >> bit) & 1u) {
          count++;
          if (count == 1) single = i * 8 + bit;
        }
      }
    }
    if (count > 0 && count < 256) {
      prog->has_first = 1;
      if (count == 1) prog->first_single = single;
    }
  }
  /* min_len: 0-1 BFS (RE_CHAR = weight 1, epsilon = weight 0) */
  const int inf = RE_MAX_STATES + 1;
  for (int i = 0; i < n; i++) dist[i] = inf;
  int head = 0, tail = 0, cnt = 0;
  dist[prog->start] = 0;
  dq[tail] = prog->start;
  tail = (tail + 1) & 32767;
  cnt++;
  int min_len = -1;
  while (cnt > 0) {
    int s = dq[head];
    head = (head + 1) & 32767;
    cnt--;
    int d = dist[s];
    ReState *st = &prog->st[s];
    if (st->kind == RE_MATCH) {
      min_len = d;
      break;
    }
    if (st->kind == RE_CHAR) {
      int t = st->out;
      if (t >= 0 && d + 1 < dist[t]) {
        if (cnt >= 32760) { min_len = 0; goto min_len_done; }
        dist[t] = d + 1;
        dq[tail] = t;
        tail = (tail + 1) & 32767;
        cnt++;
      }
    } else if (st->kind == RE_SPLIT) {
      int succ[2] = {st->out, st->out2};
      for (int k = 0; k < 2; k++) {
        int t = succ[k];
        if (t >= 0 && d < dist[t]) {
          if (cnt >= 32760) { min_len = 0; goto min_len_done; }
          dist[t] = d;
          head = (head - 1) & 32767;
          dq[head] = t;
          cnt++;
        }
      }
    } else {
      int t = st->out;
      if (t >= 0 && d < dist[t]) {
        if (cnt >= 32760) { min_len = 0; goto min_len_done; }
        dist[t] = d;
        head = (head - 1) & 32767;
        dq[head] = t;
        cnt++;
      }
    }
  }
min_len_done:
  prog->min_len = min_len;
}
static MouResult re_build(MouStr pattern, ReProg *prog) {
  uint64_t h = mou_fnv1a64(pattern.data, pattern.len);
  if (re_cache[re_cache_last].pat &&
      re_cache[re_cache_last].hash == h &&
      re_cache[re_cache_last].len == pattern.len &&
      (pattern.len == 0 ||
       !memcmp(re_cache[re_cache_last].pat, pattern.data, (size_t)pattern.len))) {
    *prog = re_cache[re_cache_last].prog;
    return mou_result_ok(mou_box_unit(0));
  }
  for (int i = 0; i < RE_CACHE_SIZE; i++) {
    if (i == re_cache_last) continue;
    if (re_cache[i].pat && re_cache[i].hash == h &&
        re_cache[i].len == pattern.len &&
        (pattern.len == 0 ||
         !memcmp(re_cache[i].pat, pattern.data, (size_t)pattern.len))) {
      re_cache_last = i;
      *prog = re_cache[i].prog;
      return mou_result_ok(mou_box_unit(0));
    }
  }
  ReParser p = {pattern, 0, NULL, 0};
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
  if (start < 0) {
    if (prog->st)
      mou_scratch_free(prog->st, sizeof(ReState) * (size_t)prog->cap);
    return mou_err_result("E_RE_001",
                          "re: pattern expands past 8192 NFA states");
  }
  prog->start = start;
  prog->ngroups = p.ngroups;
  re_compute_meta(prog);
  {
    int slot = re_cache_next;
    re_cache_next = (re_cache_next + 1) % RE_CACHE_SIZE;
    re_cache_last = slot;
    char *copy = mou_alloc_uninit((size_t)pattern.len + 1);
    if (pattern.len) memcpy(copy, pattern.data, (size_t)pattern.len);
    copy[pattern.len] = 0;
    re_cache[slot].pat = copy;
    re_cache[slot].len = pattern.len;
    re_cache[slot].hash = h;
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
/* Epsilon closure with earliest-start tags. When all seeds share the
   same start (common case), runs a non-heap DFS over untouched states.
   Otherwise runs a min-heap by start (Dijkstra over zero-weight
   epsilon edges), preserving O(states log states) worst-case per byte.
   Records touched states for sparse reset, active RE_CHAR states, and
   earliest match start directly. */
typedef struct {
  int *heap_state, *done_stamp, *dfs_stack;
  int64_t *heap_start;
  int done_gen, alloc_states;
} ReWork;
static int64_t re_closure(ReProg *prog, int64_t *starts, ReWork *w,
                          const int *seed_state, const int64_t *seed_start,
                          int nseeds, MouStr text, int64_t pos,
                          int *touched, int *ntouched,
                          int *active, int *nactive) {
  int nt = 0, na = 0;
  int64_t match_start = -1;
  int all_same = 1;
  int64_t s0 = seed_start[0];
  for (int i = 1; i < nseeds; i++) {
    if (seed_start[i] != s0) { all_same = 0; break; }
  }
  if (all_same) {
    int sp = 0;
    for (int i = 0; i < nseeds; i++) {
      int id = seed_state[i];
      if (starts[id] < 0) {
        starts[id] = s0;
        touched[nt++] = id;
        w->dfs_stack[sp++] = id;
      }
    }
    while (sp > 0) {
      int s = w->dfs_stack[--sp];
      ReState *st = &prog->st[s];
      switch (st->kind) {
        case RE_SPLIT: {
          int t1 = st->out, t2 = st->out2;
          if (t2 >= 0 && starts[t2] < 0) {
            starts[t2] = s0; touched[nt++] = t2; w->dfs_stack[sp++] = t2;
          }
          if (t1 >= 0 && starts[t1] < 0) {
            starts[t1] = s0; touched[nt++] = t1; w->dfs_stack[sp++] = t1;
          }
          break;
        }
        case RE_SAVE: {
          int t = st->out;
          if (t >= 0 && starts[t] < 0) {
            starts[t] = s0; touched[nt++] = t; w->dfs_stack[sp++] = t;
          }
          break;
        }
        case RE_ASSERT:
          if (re_assert_ok(st->assert_kind, text, pos)) {
            int t = st->out;
            if (t >= 0 && starts[t] < 0) {
              starts[t] = s0; touched[nt++] = t; w->dfs_stack[sp++] = t;
            }
          }
          break;
        case RE_CHAR:
          active[na++] = s;
          break;
        case RE_MATCH:
          match_start = s0;
          break;
      }
    }
    *ntouched = nt;
    *nactive = na;
    return match_start;
  }
  int hn = 0;
  if (++w->done_gen == INT_MAX) {
    memset(w->done_stamp, 0, sizeof(int) * (size_t)w->alloc_states);
    w->done_gen = 1;
  }
  for (int i = 0; i < nseeds; i++) {
    int id = seed_state[i];
    int64_t st = seed_start[i];
    if (starts[id] < 0) {
      touched[nt++] = id;
    } else if (starts[id] <= st) {
      continue;
    }
    starts[id] = st;
    int at = hn++;
    w->heap_state[at] = id;
    w->heap_start[at] = st;
    while (at > 0) {
      int parent = (at - 1) / 2;
      if (w->heap_start[parent] <= w->heap_start[at]) break;
      int ts = w->heap_state[parent]; w->heap_state[parent] = w->heap_state[at]; w->heap_state[at] = ts;
      int64_t tv = w->heap_start[parent]; w->heap_start[parent] = w->heap_start[at]; w->heap_start[at] = tv;
      at = parent;
    }
  }
  while (hn > 0) {
    int s = w->heap_state[0];
    int64_t start = w->heap_start[0];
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
        int64_t tv = w->heap_start[m]; w->heap_start[m] = w->heap_start[at]; w->heap_start[at] = tv;
        at = m;
      }
    }
    if (w->done_stamp[s] == w->done_gen) continue;
    if (starts[s] < start) continue; /* stale heap entry */
    w->done_stamp[s] = w->done_gen;
    ReState *st = &prog->st[s];
    if (st->kind == RE_CHAR) {
      active[na++] = s;
      continue;
    }
    if (st->kind == RE_MATCH) {
      if (match_start < 0 || start < match_start) match_start = start;
      continue;
    }
    int succ[2] = {-1, -1};
    if (st->kind == RE_SPLIT) {
      succ[0] = st->out;
      succ[1] = st->out2;
    } else if (st->kind == RE_SAVE ||
               (st->kind == RE_ASSERT &&
                re_assert_ok(st->assert_kind, text, pos))) {
      succ[0] = st->out;
    }
    for (int k = 0; k < 2; k++) {
      int t = succ[k];
      if (t < 0 || w->done_stamp[t] == w->done_gen) continue;
      if (starts[t] < 0) {
        touched[nt++] = t;
      } else if (starts[t] <= start) {
        continue;
      }
      starts[t] = start;
      int at = hn++;
      w->heap_state[at] = t;
      w->heap_start[at] = start;
      while (at > 0) {
        int parent = (at - 1) / 2;
        if (w->heap_start[parent] <= w->heap_start[at]) break;
        int ts = w->heap_state[parent]; w->heap_state[parent] = w->heap_state[at]; w->heap_state[at] = ts;
        int64_t tv = w->heap_start[parent]; w->heap_start[parent] = w->heap_start[at]; w->heap_start[at] = tv;
        at = parent;
      }
    }
  }
  *ntouched = nt;
  *nactive = na;
  return match_start;
}
static int64_t re_skip_first(const ReProg *prog, MouStr text, int64_t pos) {
  int64_t limit = text.len - prog->min_len;
  if (pos > limit) return -1;
  if (prog->first_single >= 0) {
    const char *hit = memchr(text.data + pos, prog->first_single,
                             (size_t)(text.len - pos));
    if (!hit) return -1;
    int64_t np = hit - text.data;
    return np <= limit ? np : -1;
  }
  while (pos <= limit) {
    if (re_get_bit(prog->first_bytes, (unsigned char)text.data[pos]))
      return pos;
    pos++;
    if ((pos & 4095) == 0) mou_budget_checkpoint();
  }
  return -1;
}
/* leftmost-longest search at or after `from`. New start threads are
   injected at each position until the first match is seen; after
   that only earlier-or-equal starts can win, and existing threads
   run to exhaustion to find the longest end for the leftmost
   start. When stop_first is non-zero (re.is_match), returns 1 on the
   first match observed. */
static int re_search_impl(ReProg *prog, MouStr text, int64_t from,
                          int64_t *mstart, int64_t *mend, int stop_first) {
  if (prog->min_len < 0) return 0;
  if (prog->anchored_bol && from > 0) return 0;
  if (text.len - from < prog->min_len) return 0;
  if (prog->anchored_bol && prog->has_first) {
    if (from >= text.len ||
        !re_get_bit(prog->first_bytes, (unsigned char)text.data[from]))
      return 0;
  }
  int64_t start_pos = from;
  if (!prog->anchored_bol && prog->has_first) {
    start_pos = re_skip_first(prog, text, from);
    if (start_pos < 0) return 0;
  }
  int n = prog->n;
  static int64_t *cur, *nxt, *seed_start, *heap_start;
  static int *seed_state, *heap_state, *done_stamp, *dfs_stack;
  static int *cur_list, *nxt_list, *cur_touched, *nxt_touched;
  static size_t cap_cur, cap_nxt, cap_ss, cap_st, cap_hs, cap_ht, cap_ds;
  static size_t cap_df, cap_cl, cap_nl, cap_ct, cap_nt;
  static int alloc_states, re_done_gen;
  if (n > alloc_states) {
    int na = n < 256 ? 256 : n;
    cur = mou_scratch_grow(cur, &cap_cur, sizeof(int64_t) * (size_t)na);
    nxt = mou_scratch_grow(nxt, &cap_nxt, sizeof(int64_t) * (size_t)na);
    seed_state = mou_scratch_grow(seed_state, &cap_ss,
                                  sizeof(int) * (size_t)(na + 1));
    seed_start = mou_scratch_grow(seed_start, &cap_st,
                                  sizeof(int64_t) * (size_t)(na + 1));
    heap_state = mou_scratch_grow(heap_state, &cap_hs,
                                  sizeof(int) * (size_t)(3 * na + 16));
    heap_start = mou_scratch_grow(heap_start, &cap_ht,
                                  sizeof(int64_t) * (size_t)(3 * na + 16));
    done_stamp = mou_scratch_grow(done_stamp, &cap_ds,
                                  sizeof(int) * (size_t)na);
    dfs_stack = mou_scratch_grow(dfs_stack, &cap_df,
                                 sizeof(int) * (size_t)(2 * na + 16));
    cur_list = mou_scratch_grow(cur_list, &cap_cl, sizeof(int) * (size_t)na);
    nxt_list = mou_scratch_grow(nxt_list, &cap_nl, sizeof(int) * (size_t)na);
    cur_touched = mou_scratch_grow(cur_touched, &cap_ct, sizeof(int) * (size_t)na);
    nxt_touched = mou_scratch_grow(nxt_touched, &cap_nt, sizeof(int) * (size_t)na);
    for (int i = 0; i < na; i++) { cur[i] = -1; nxt[i] = -1; done_stamp[i] = 0; }
    alloc_states = na;
    re_done_gen = 0;
  }
  ReWork w;
  w.heap_state = heap_state;
  w.heap_start = heap_start;
  w.done_stamp = done_stamp;
  w.dfs_stack = dfs_stack;
  w.done_gen = re_done_gen;
  w.alloc_states = alloc_states;
  int64_t best_start = -1, best_end = -1;
  int cur_n = 0, cur_tn = 0, nxt_n = 0, nxt_tn = 0;
  seed_state[0] = prog->start;
  seed_start[0] = start_pos;
  int64_t match_start = re_closure(prog, cur, &w, seed_state, seed_start, 1,
                                   text, start_pos, cur_touched, &cur_tn,
                                   cur_list, &cur_n);
  int64_t pos = start_pos;
  for (;;) {
    if ((pos & 4095) == 0 && pos > start_pos) mou_budget_checkpoint();
    if (match_start >= 0) {
      if (stop_first) {
        for (int i = 0; i < cur_tn; i++) cur[cur_touched[i]] = -1;
        re_done_gen = w.done_gen;
        *mstart = match_start;
        *mend = pos;
        return 1;
      }
      if (best_start < 0 || match_start < best_start) {
        best_start = match_start;
        best_end = pos;
      } else if (match_start == best_start && pos > best_end) {
        best_end = pos;
      }
    }
    if (pos == text.len) break;
    int nseeds = 0;
    unsigned char c = (unsigned char)text.data[pos];
    for (int i = 0; i < cur_n; i++) {
      int s = cur_list[i];
      int64_t st = cur[s];
      if (best_start >= 0 && st > best_start) continue;
      if (re_get_bit(prog->st[s].set, c)) {
        seed_state[nseeds] = prog->st[s].out;
        seed_start[nseeds] = st;
        nseeds++;
      }
    }
    int64_t next_pos = pos + 1;
    if (best_start < 0 && !prog->anchored_bol) {
      if (nseeds == 0 && prog->has_first) {
        next_pos = re_skip_first(prog, text, next_pos);
        if (next_pos < 0) break;
        seed_state[nseeds] = prog->start;
        seed_start[nseeds] = next_pos;
        nseeds++;
      } else {
        seed_state[nseeds] = prog->start;
        seed_start[nseeds] = next_pos;
        nseeds++;
      }
    }
    if (nseeds == 0) break;
    match_start = re_closure(prog, nxt, &w, seed_state, seed_start, nseeds,
                             text, next_pos, nxt_touched, &nxt_tn,
                             nxt_list, &nxt_n);
    for (int i = 0; i < cur_tn; i++) cur[cur_touched[i]] = -1;
    int64_t *tp = cur; cur = nxt; nxt = tp;
    int *tl = cur_list; cur_list = nxt_list; nxt_list = tl;
    int *tt = cur_touched; cur_touched = nxt_touched; nxt_touched = tt;
    cur_n = nxt_n;
    cur_tn = nxt_tn;
    pos = next_pos;
  }
  for (int i = 0; i < cur_tn; i++) cur[cur_touched[i]] = -1;
  re_done_gen = w.done_gen;
  if (best_start < 0) return 0;
  *mstart = best_start;
  *mend = best_end;
  return 1;
}
static int re_search(ReProg *prog, MouStr text, int64_t from,
                     int64_t *mstart, int64_t *mend) {
  return re_search_impl(prog, text, from, mstart, mend, 0);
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
    out = mou_list_push_scratch(out,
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
  int found = re_search_impl(&prog, text, 0, &ms, &me, 1);
  return mou_result_ok(mou_box_bool(found));
}
MouResult mou_re_replace(MouStr text, MouStr pattern, MouStr repl) {
  ReProg prog;
  MouResult r = re_build(pattern, &prog);
  if (!r.ok) return r;
  int64_t ms, me;
  if (!re_search(&prog, text, 0, &ms, &me))
    return mou_result_ok(mou_box_str(text));
  static StrBuf re_repl_buf;
  re_repl_buf.len = 0;
  int64_t pos = 0;
  for (;;) {
    if (ms > pos) sb_put(&re_repl_buf, text.data + pos, (size_t)(ms - pos));
    if (repl.len) sb_put(&re_repl_buf, repl.data, (size_t)repl.len);
    if (me == ms) {
      if (me < text.len) sb_put(&re_repl_buf, text.data + me, 1);
      pos = me + 1;
      if (me == text.len) break;
    } else {
      pos = me;
    }
    if (pos > text.len || !re_search(&prog, text, pos, &ms, &me)) break;
  }
  if (pos < text.len)
    sb_put(&re_repl_buf, text.data + pos, (size_t)(text.len - pos));
  if (re_repl_buf.len == 0)
    return mou_result_ok(mou_box_str(mou_str_lit("", 0)));
  char *out_buf = mou_alloc_uninit(re_repl_buf.len + 1);
  memcpy(out_buf, re_repl_buf.buf, re_repl_buf.len);
  out_buf[re_repl_buf.len] = 0;
  MouStr out = {out_buf, (int64_t)re_repl_buf.len};
  return mou_result_ok(mou_box_str(out));
}



/* Capture extraction (round 3): re.captures / re.find_captures.
   The whole match is exactly the leftmost-longest match
   re.find_all reports (found by re_search first, or in one pass
   for anchored_bol patterns); captures are extracted by an anchored
   Pike VM run over that span, keeping the highest-priority thread
   (pattern order, greedy branches first) that achieves the whole
   match. That is a documented, deterministic rule -- not POSIX
   longest-submatch and not Python leftmost-first whole-match. A
   group that did not participate, or participated empty, yields "".
   Repeated groups capture their last iteration. Still no
   backtracking: the Pike run is O(span * states) threads, each
   with a capture vector of 2*(ngroups+1) positions. */
typedef struct {
  int state;
  int64_t *caps;
} ReThread;
typedef struct {
  ReProg *prog;
  MouStr text;
  int *visited;
  ReThread *stack;
  int gen;
  int ncaps;
} RePike;
/* Round 6: capture vectors come from a chunk pool reset at each
   extract call -- per-thread mou_alloc+memset+free-list churn was
   the bulk of per-line captures cost. Chunks are kept (counted
   once against mem_mb) and reused; dead vectors are simply
   abandoned in the pool until the next reset. */
static char *re_pool_chunks[64];
static size_t re_pool_caps[64];
static int re_pool_nchunks, re_pool_cur;
static size_t re_pool_off;
static void *re_pool_alloc(size_t n) {
  n = (n + 15) & ~(size_t)15;
  for (;;) {
    if (re_pool_cur < re_pool_nchunks &&
        re_pool_off + n <= re_pool_caps[re_pool_cur]) {
      void *r = re_pool_chunks[re_pool_cur] + re_pool_off;
      re_pool_off += n;
      return r;
    }
    if (re_pool_cur + 1 < re_pool_nchunks) {
      re_pool_cur++;
      re_pool_off = 0;
      continue;
    }
    if (re_pool_nchunks >= 64)
      mou_panic_expected("E_BUDGET", "regex capture pool exhausted",
                         oom_expected());
    size_t cap = 65536;
    while (cap < n) cap *= 2;
    if (re_pool_nchunks > 0 && cap < re_pool_caps[re_pool_nchunks - 1])
      cap = re_pool_caps[re_pool_nchunks - 1];
    re_pool_chunks[re_pool_nchunks] = mou_alloc_uninit(cap);
    re_pool_caps[re_pool_nchunks] = cap;
    re_pool_cur = re_pool_nchunks;
    re_pool_nchunks++;
    re_pool_off = 0;
  }
}
static int64_t *re_caps_copy(RePike *pk, const int64_t *caps) {
  int64_t *copy = re_pool_alloc(sizeof(int64_t) * (size_t)pk->ncaps);
  memcpy(copy, caps, sizeof(int64_t) * (size_t)pk->ncaps);
  return copy;
}
/* Iterative DFS preserving exact greedy-first (out before out2)
   thread priority order. caps is immutable until RE_SAVE, so
   RE_SPLIT passes caps directly with zero allocation or copy;
   RE_SAVE skips copying if out is already visited or a failing assert. */
static void re_addthread(RePike *pk, ReThread *list, int *n, int start_state,
                         int64_t *start_caps, int64_t pos) {
  if (start_state < 0 || pk->visited[start_state] == pk->gen) return;
  int sp = 0;
  pk->stack[sp].state = start_state;
  pk->stack[sp].caps = start_caps;
  sp++;
  while (sp > 0) {
    sp--;
    int s = pk->stack[sp].state;
    int64_t *caps = pk->stack[sp].caps;
    while (s >= 0 && pk->visited[s] != pk->gen) {
      pk->visited[s] = pk->gen;
      ReState *st = &pk->prog->st[s];
      switch (st->kind) {
        case RE_SPLIT: {
          int out2 = st->out2;
          if (out2 >= 0 && pk->visited[out2] != pk->gen) {
            pk->stack[sp].state = out2;
            pk->stack[sp].caps = caps;
            sp++;
          }
          s = st->out;
          continue;
        }
        case RE_SAVE: {
          int out_s = st->out;
          if (out_s < 0 || pk->visited[out_s] == pk->gen) { s = -1; break; }
          ReState *ost = &pk->prog->st[out_s];
          if (ost->kind == RE_ASSERT &&
              !re_assert_ok(ost->assert_kind, pk->text, pos)) {
            s = -1;
            break;
          }
          int64_t *next = re_caps_copy(pk, caps);
          next[st->save_slot] = pos;
          caps = next;
          s = out_s;
          continue;
        }
        case RE_ASSERT:
          if (re_assert_ok(st->assert_kind, pk->text, pos)) {
            s = st->out;
            continue;
          }
          s = -1;
          break;
        default: /* CHAR / MATCH */
          list[*n].state = s;
          list[*n].caps = caps;
          (*n)++;
          s = -1;
          break;
      }
    }
  }
}
static int *re_pike_visited_buf;
static ReThread *re_pike_clist_buf, *re_pike_nlist_buf, *re_pike_stack_buf;
static size_t re_pike_cap_v, re_pike_cap_c, re_pike_cap_n, re_pike_cap_s;
static int re_pike_alloc_states, re_pike_gen;
static void re_pike_ensure(int n) {
  if (n > re_pike_alloc_states) {
    int na = n < 256 ? 256 : n;
    re_pike_visited_buf = mou_scratch_grow(re_pike_visited_buf, &re_pike_cap_v,
                                           sizeof(int) * (size_t)na);
    re_pike_clist_buf = mou_scratch_grow(re_pike_clist_buf, &re_pike_cap_c,
                                         sizeof(ReThread) * (size_t)na);
    re_pike_nlist_buf = mou_scratch_grow(re_pike_nlist_buf, &re_pike_cap_n,
                                         sizeof(ReThread) * (size_t)na);
    re_pike_stack_buf = mou_scratch_grow(re_pike_stack_buf, &re_pike_cap_s,
                                         sizeof(ReThread) * (size_t)(2 * na + 16));
    memset(re_pike_visited_buf, 0, sizeof(int) * (size_t)na);
    re_pike_alloc_states = na;
    re_pike_gen = 0;
  }
}
static int re_pike_next_gen(int n) {
  (void)n;
  if (++re_pike_gen == INT_MAX) {
    memset(re_pike_visited_buf, 0, sizeof(int) * (size_t)re_pike_alloc_states);
    re_pike_gen = 1;
  }
  return re_pike_gen;
}
static void re_fill_caps_list_buf(MouVal *items, const ReProg *prog,
                                  MouStr text, int64_t ms, int64_t me,
                                  const int64_t *best) {
  items[0] = mou_box_str(mou_str_slice(text, ms, me));
  for (int g = 1; g <= prog->ngroups; g++) {
    MouStr part = mou_str_lit("", 0);
    if (best && best[2 * g] >= 0 && best[2 * g + 1] >= best[2 * g])
      part = mou_str_slice(text, best[2 * g], best[2 * g + 1]);
    items[g] = mou_box_str(part);
  }
}
static MouList re_build_caps_list(const ReProg *prog, MouStr text,
                                  int64_t ms, int64_t me,
                                  const int64_t *best) {
  int64_t cnt = prog->ngroups + 1;
  MouVal *items = mou_alloc_uninit(sizeof(MouVal) * (size_t)cnt);
  re_fill_caps_list_buf(items, prog, text, ms, me, best);
  MouList out = {items, cnt, cnt};
  return out;
}
static void re_extract_captures_raw(ReProg *prog, MouStr text,
                                    int64_t ms, int64_t me,
                                    int64_t **best_out) {
  int ncaps = 2 * (prog->ngroups + 1);
  re_pike_ensure(prog->n);
  RePike pk = {prog, text, re_pike_visited_buf, re_pike_stack_buf,
               re_pike_next_gen(prog->n), ncaps};
  ReThread *clist = re_pike_clist_buf;
  ReThread *nlist = re_pike_nlist_buf;
  re_pool_cur = 0;
  re_pool_off = 0;
  int cn = 0, nn = 0;
  int64_t *caps0 = re_pool_alloc(sizeof(int64_t) * (size_t)ncaps);
  for (int i = 0; i < ncaps; i++) caps0[i] = -1;
  caps0[0] = ms;
  caps0[1] = me;
  re_addthread(&pk, clist, &cn, prog->start, caps0, ms);
  int64_t *best = NULL;
  for (int64_t pos = ms; pos <= me; pos++) {
    if (pos == me) {
      for (int i = 0; i < cn; i++) {
        if (prog->st[clist[i].state].kind == RE_MATCH) {
          best = clist[i].caps;
          break;
        }
      }
      break;
    }
    nn = 0;
    pk.gen = re_pike_next_gen(prog->n);
    unsigned char c = (unsigned char)text.data[pos];
    for (int i = 0; i < cn; i++) {
      ReState *st = &prog->st[clist[i].state];
      if (st->kind == RE_CHAR && re_get_bit(st->set, c)) {
        re_addthread(&pk, nlist, &nn, st->out, clist[i].caps, pos + 1);
      } /* dead caps abandoned in pool */
    }
    ReThread *tmp = clist;
    clist = nlist;
    nlist = tmp;
    cn = nn;
    if (cn == 0) break;
    if ((pos & 4095) == 0 && pos > ms) mou_budget_checkpoint();
  }
  *best_out = best;
}
static MouList re_extract_captures(ReProg *prog, MouStr text,
                                   int64_t ms, int64_t me) {
  int64_t *best = NULL;
  re_extract_captures_raw(prog, text, ms, me, &best);
  return re_build_caps_list(prog, text, ms, me, best);
}
/* Single-pass search + capture extraction for anchored_bol patterns.
   Tracks the longest match end at pos 0..text.len and the highest-
   priority RE_MATCH thread at that end (identical to re_search +
   re_extract_captures). */
static int re_search_and_captures_anchored(ReProg *prog, MouStr text,
                                           int64_t *me_out,
                                           int64_t **best_out) {
  if (prog->min_len < 0 || text.len < prog->min_len) return 0;
  if (prog->has_first &&
      (text.len == 0 ||
       !re_get_bit(prog->first_bytes, (unsigned char)text.data[0])))
    return 0;
  int ncaps = 2 * (prog->ngroups + 1);
  re_pike_ensure(prog->n);
  RePike pk = {prog, text, re_pike_visited_buf, re_pike_stack_buf,
               re_pike_next_gen(prog->n), ncaps};
  ReThread *clist = re_pike_clist_buf;
  ReThread *nlist = re_pike_nlist_buf;
  re_pool_cur = 0;
  re_pool_off = 0;
  int cn = 0, nn = 0;
  int64_t *caps0 = re_pool_alloc(sizeof(int64_t) * (size_t)ncaps);
  for (int i = 0; i < ncaps; i++) caps0[i] = -1;
  caps0[0] = 0;
  re_addthread(&pk, clist, &cn, prog->start, caps0, 0);
  int64_t best_end = -1;
  int64_t *best = NULL;
  for (int64_t pos = 0; pos <= text.len; pos++) {
    for (int i = 0; i < cn; i++) {
      if (prog->st[clist[i].state].kind == RE_MATCH) {
        best_end = pos;
        best = clist[i].caps;
        break;
      }
    }
    if (pos == text.len) break;
    nn = 0;
    pk.gen = re_pike_next_gen(prog->n);
    unsigned char c = (unsigned char)text.data[pos];
    for (int i = 0; i < cn; i++) {
      ReState *st = &prog->st[clist[i].state];
      if (st->kind == RE_CHAR && re_get_bit(st->set, c)) {
        re_addthread(&pk, nlist, &nn, st->out, clist[i].caps, pos + 1);
      }
    }
    ReThread *tmp = clist;
    clist = nlist;
    nlist = tmp;
    cn = nn;
    if (cn == 0) break;
    if ((pos & 4095) == 0 && pos > 0) mou_budget_checkpoint();
  }
  if (best_end < 0) return 0;
  *me_out = best_end;
  *best_out = best;
  return 1;
}
MouResult mou_re_captures(MouStr text, MouStr pattern) {
  ReProg prog;
  MouResult r = re_build(pattern, &prog);
  if (!r.ok) return r;
  if (prog.anchored_bol) {
    int64_t me = -1;
    int64_t *best = NULL;
    if (!re_search_and_captures_anchored(&prog, text, &me, &best))
      return mou_result_ok(mou_box_list(mou_list_new()));
    return mou_result_ok(
        mou_box_list(re_build_caps_list(&prog, text, 0, me, best)));
  }
  int64_t ms, me;
  if (!re_search(&prog, text, 0, &ms, &me))
    return mou_result_ok(mou_box_list(mou_list_new()));
  return mou_result_ok(
      mou_box_list(re_extract_captures(&prog, text, ms, me)));
}
/* Zero-allocation borrowed capture extraction: reuses static list
   header and item array (outside GC blocks; views point into `text`,
   invalidated by the next re.captures_borrowed call). cap == len so
   list.push allocates a fresh copy instead of mutating static storage. */
static MouVal re_cap_b_items[RE_MAX_GROUPS + 1];
static MouList re_cap_b_list;
MouResult mou_re_captures_borrowed(MouStr text, MouStr pattern) {
  ReProg prog;
  MouResult r = re_build(pattern, &prog);
  if (!r.ok) return r;
  int64_t ms = 0, me = -1;
  int64_t *best = NULL;
  int found = 0;
  if (prog.anchored_bol) {
    found = re_search_and_captures_anchored(&prog, text, &me, &best);
  } else if (re_search(&prog, text, 0, &ms, &me)) {
    re_extract_captures_raw(&prog, text, ms, me, &best);
    found = 1;
  }
  if (!found) {
    re_cap_b_list = mou_list_new();
  } else {
    int64_t cnt = prog.ngroups + 1;
    re_fill_caps_list_buf(re_cap_b_items, &prog, text, ms, me, best);
    re_cap_b_list = (MouList){re_cap_b_items, cnt, cnt};
  }
  MouVal v;
  memset(&v, 0, sizeof v);
  v.tag = MOU_TAG_LIST;
  v.ptr = &re_cap_b_list;
  v.size = sizeof(MouList);
  return mou_result_ok(v);
}
MouResult mou_re_find_captures(MouStr text, MouStr pattern) {
  ReProg prog;
  MouResult r = re_build(pattern, &prog);
  if (!r.ok) return r;
  MouList out = mou_list_new();
  if (prog.anchored_bol) {
    int64_t me = -1;
    int64_t *best = NULL;
    if (re_search_and_captures_anchored(&prog, text, &me, &best))
      out = mou_list_push_scratch(
          out, mou_box_list(re_build_caps_list(&prog, text, 0, me, best)));
    return mou_result_ok(mou_box_list(out));
  }
  int64_t pos = 0;
  while (pos <= text.len) {
    int64_t ms, me;
    if (!re_search(&prog, text, pos, &ms, &me)) break;
    out = mou_list_push_scratch(
        out, mou_box_list(re_extract_captures(&prog, text, ms, me)));
    pos = me > ms ? me : me + 1;
    if (me == text.len && me == ms) break;
  }
  return mou_result_ok(mou_box_list(out));
}

/* ---------- generality round 3 stdlib ----------
   Added only where scenario/probe evidence showed hand-rolled
   repeats: csv (45-line state machine in csv_json_convert), html
   entity/tag handling (fetch_report), Counter helpers (log_batch,
   api_merge, file_organize), json pretty/items/get_* (api_merge),
   pad/repeat/format (aligned reports, report assembly), math
   abs/min/max/round (pct/abs/avg hand code in three scenarios),
   list.unique/sum/min/max (text_extract dedupe, csv stats).
   One entry per operation, module form, like the rest. */

/* --- math: int.abs/min/max, float.abs/min/max/floor/ceil/round/
   sqrt/format_signed. int.abs(INT64_MIN) wraps to INT64_MIN
   (defined, like INT64_MIN / -1). float.min/max are fmin/fmax:
   a NaN operand is ignored. float.round is half away from zero
   (not Python's banker's rounding), digits clamped to [-15, 15].
   float.sqrt of a negative is NaN. format_signed always carries
   a sign, like Python f"{x:+.1f}" without the percent sign. --- */
int64_t mou_int_abs(int64_t v) { return v < 0 ? -v : v; }
int64_t mou_int_min(int64_t a, int64_t b) { return a < b ? a : b; }
int64_t mou_int_max(int64_t a, int64_t b) { return a > b ? a : b; }
double mou_float_abs(double v) { return fabs(v); }
double mou_float_min(double a, double b) { return fmin(a, b); }
double mou_float_max(double a, double b) { return fmax(a, b); }
double mou_float_floor(double v) { return floor(v); }
double mou_float_ceil(double v) { return ceil(v); }
double mou_float_sqrt(double v) { return sqrt(v); }
double mou_float_round(double v, int64_t digits) {
  if (isnan(v) || isinf(v)) return v;
  if (digits < -15) digits = -15;
  if (digits > 15) digits = 15;
  double scale = pow(10.0, (double)digits);
  double scaled = v * scale;
  if (isinf(scaled)) return v;
  return round(scaled) / scale;
}
MouStr mou_float_format_signed(double v, int64_t digits) {
  MouStr body = mou_float_format_fixed(v, digits);
  if (body.len > 0 && (body.data[0] == '-' || body.data[0] == 'n'))
    return body; /* negative, -inf, nan keep their form */
  return mou_str_concat(mou_str_lit("+", 1), body);
}

/* --- str.pad_left/pad_right/repeat/format. Widths are byte
   counts (Str is bytes). pad fill repeats and truncates to the
   needed byte count; empty fill pads nothing. repeat with
   n <= 0 is "". format substitutes {} placeholders in order,
   {{ and }} are literal braces; a placeholder/argument count
   mismatch or a lone brace panics E_STR_002 (counts are static
   in agent-written code, so fail loud instead of guessing). --- */
static MouStr str_pad(MouStr s, int64_t width, MouStr fill, int left) {
  if (width <= s.len || fill.len == 0) return s;
  int64_t need = width - s.len;
  char *buf = mou_alloc_uninit((size_t)width + 1);
  int64_t at = left ? 0 : s.len;
  if (fill.len == 1) {
    memset(buf + at, (unsigned char)fill.data[0], (size_t)need);
  } else {
    for (int64_t i = 0; i < need; i++)
      buf[at + i] = fill.data[i % fill.len];
  }
  if (s.len) memcpy(buf + (left ? need : 0), s.data, (size_t)s.len);
  buf[width] = 0;
  MouStr r = {buf, width};
  return r;
}
MouStr mou_str_pad_left(MouStr s, int64_t width, MouStr fill) {
  return str_pad(s, width, fill, 1);
}
MouStr mou_str_pad_right(MouStr s, int64_t width, MouStr fill) {
  return str_pad(s, width, fill, 0);
}
MouStr mou_str_repeat(MouStr s, int64_t n) {
  if (n <= 0 || s.len == 0) return mou_str_lit("", 0);
  if (n > (int64_t)1 << 30 || s.len > ((int64_t)1 << 30) / n)
    mou_panic("E_STR_002", "str.repeat result is unreasonably large");
  int64_t total = s.len * n;
  char *buf = mou_alloc_uninit((size_t)total + 1);
  if (s.len == 1) {
    memset(buf, (unsigned char)s.data[0], (size_t)total);
  } else {
    memcpy(buf, s.data, (size_t)s.len);
    int64_t done = s.len;
    while (done < total) {
      int64_t chunk = total - done;
      if (chunk > done) chunk = done;
      memcpy(buf + done, buf, (size_t)chunk);
      done += chunk;
    }
  }
  buf[total] = 0;
  MouStr r = {buf, total};
  return r;
}
static MouStr sb_finish_copy(StrBuf *b) {
  if (!b->buf || b->len == 0) {
    if (b->buf) mou_scratch_free(b->buf, b->cap);
    b->buf = NULL; b->len = b->cap = 0;
    return mou_str_lit("", 0);
  }
  char *out = mou_alloc_uninit(b->len + 1);
  memcpy(out, b->buf, b->len);
  out[b->len] = 0;
  MouStr r = {out, (int64_t)b->len};
  mou_scratch_free(b->buf, b->cap);
  b->buf = NULL; b->len = b->cap = 0;
  return r;
}
MouStr mou_str_format(MouStr tmpl, MouList args) {
  StrBuf b = {NULL, 0, 0};
  int64_t argi = 0, run = 0;
  for (int64_t i = 0; i < tmpl.len; i++) {
    char c = tmpl.data[i];
    if (c != '{' && c != '}') continue;
    if (i > run) sb_put(&b, tmpl.data + run, (size_t)(i - run));
    if (i + 1 < tmpl.len && tmpl.data[i + 1] == c) {
      sb_put(&b, &c, 1);
      i++;
      run = i + 1;
      continue;
    }
    if (c == '{' && i + 1 < tmpl.len && tmpl.data[i + 1] == '}') {
      if (argi >= args.len) {
        if (b.buf) mou_scratch_free(b.buf, b.cap);
        mou_panic("E_STR_002",
                  "str.format: more {} placeholders than arguments");
      }
      MouVal v = args.items[argi++];
      if (v.tag != MOU_TAG_STR) {
        if (b.buf) mou_scratch_free(b.buf, b.cap);
        mou_panic("E_STR_002", "str.format: argument is not a Str");
      }
      sb_put(&b, v.s.data, (size_t)v.s.len);
      i++;
      run = i + 1;
      continue;
    }
    if (b.buf) mou_scratch_free(b.buf, b.cap);
    mou_panic("E_STR_002",
              "str.format: lone brace (use {{ or }} for a literal)");
  }
  if (tmpl.len > run) sb_put(&b, tmpl.data + run, (size_t)(tmpl.len - run));
  if (argi != args.len) {
    if (b.buf) mou_scratch_free(b.buf, b.cap);
    mou_panic("E_STR_002",
              "str.format: more arguments than {} placeholders");
  }
  return sb_finish_copy(&b);
}

/* --- list.unique/sum/min/max. unique keeps first occurrences
   (deep equality; O(n) hash fast path for homogeneous Int/Str).
   sum/min/max are numeric: the C backend emits mou_list_sum_int/_float
   by element type, the asm wrapper boxes either. Empty sum is 0 / 0.0;
   empty min/max panics E_INDEX_001 like indexing. --- */
static uint64_t uniq_mix64(uint64_t x) {
  x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27; x *= 0x94d049bb133111ebULL;
  x ^= x >> 31;
  return x;
}
MouList mou_list_unique(MouList xs) {
  MouList r = mou_list_new();
  if (xs.len == 0) return r;
  int64_t tag0 = xs.items[0].tag;
  if (xs.len > 16 && (tag0 == MOU_TAG_INT || tag0 == MOU_TAG_STR)) {
    size_t cap = 64;
    while (cap < (size_t)xs.len * 2) cap *= 2;
    size_t mask = cap - 1;
    int64_t *slots = mou_alloc_uninit(sizeof(int64_t) * cap);
    for (size_t i = 0; i < cap; i++) slots[i] = -1;
    uint64_t *hashes = tag0 == MOU_TAG_STR
      ? mou_alloc_uninit(sizeof(uint64_t) * (size_t)xs.len) : NULL;
    int64_t i = 0;
    for (; i < xs.len; i++) {
      MouVal v = xs.items[i];
      if (v.tag != tag0) break;
      uint64_t h = tag0 == MOU_TAG_INT
        ? uniq_mix64((uint64_t)v.i)
        : mou_fnv1a64(v.s.data, v.s.len);
      size_t p = (size_t)h & mask;
      int dup = 0;
      while (slots[p] >= 0) {
        int64_t idx = slots[p];
        if (tag0 == MOU_TAG_INT) {
          if (r.items[idx].i == v.i) { dup = 1; break; }
        } else if (hashes[idx] == h && mou_str_eq(r.items[idx].s, v.s)) {
          dup = 1; break;
        }
        p = (p + 1) & mask;
      }
      if (!dup) {
        if (hashes) hashes[r.len] = h;
        slots[p] = r.len;
        r = mou_list_push_scratch(r, v);
      }
    }
    mou_scratch_free(slots, sizeof(int64_t) * cap);
    if (hashes) mou_scratch_free(hashes, sizeof(uint64_t) * (size_t)xs.len);
    for (; i < xs.len; i++)
      if (!mou_list_contains(r, xs.items[i]))
        r = mou_list_push_scratch(r, xs.items[i]);
    return r;
  }
  for (int64_t i = 0; i < xs.len; i++)
    if (!mou_list_contains(r, xs.items[i]))
      r = mou_list_push_scratch(r, xs.items[i]);
  return r;
}
int64_t mou_list_sum_int(MouList xs) {
  int64_t total = 0;
  for (int64_t i = 0; i < xs.len; i++) total += xs.items[i].i;
  return total;
}
double mou_list_sum_float(MouList xs) {
  double total = 0.0;
  for (int64_t i = 0; i < xs.len; i++) total += xs.items[i].f;
  return total;
}
int64_t mou_list_min_int(MouList xs) {
  if (xs.len == 0) mou_panic("E_INDEX_001", "list.min of empty list");
  int64_t best = xs.items[0].i;
  for (int64_t i = 1; i < xs.len; i++)
    if (xs.items[i].i < best) best = xs.items[i].i;
  return best;
}
int64_t mou_list_max_int(MouList xs) {
  if (xs.len == 0) mou_panic("E_INDEX_001", "list.max of empty list");
  int64_t best = xs.items[0].i;
  for (int64_t i = 1; i < xs.len; i++)
    if (xs.items[i].i > best) best = xs.items[i].i;
  return best;
}
double mou_list_min_float(MouList xs) {
  if (xs.len == 0) mou_panic("E_INDEX_001", "list.min of empty list");
  double best = xs.items[0].f;
  for (int64_t i = 1; i < xs.len; i++) best = fmin(best, xs.items[i].f);
  return best;
}
double mou_list_max_float(MouList xs) {
  if (xs.len == 0) mou_panic("E_INDEX_001", "list.max of empty list");
  double best = xs.items[0].f;
  for (int64_t i = 1; i < xs.len; i++) best = fmax(best, xs.items[i].f);
  return best;
}

/* --- map.bump/values/remove/keys_by_value (Counter helpers).
   bump is map.put(m, k, get-or-0 + by) for Map<Str, Int> in one
   entry. values are in ascending key order, pairing with
   map.keys. remove returns a new map without the key (absent
   key: unchanged), persistent like put. keys_by_value orders
   Map<Str, Int> keys by value descending, ties by key ascending
   (the Counter.most_common report order the scenarios hand-roll
   with negated sort_by keys). --- */
static MouMapNode *map_bump_rec(MouMapNode *n, MouStr key, int64_t by,
                                int *added) {
  if (!n) {
    MouMapNode *c = mou_alloc(sizeof(MouMapNode));
    c->key = mou_str_copy(key);
    c->val = mou_box_int(by);
    c->prio = mou_key_hash(key);
    *added = 1;
    gc_write_barrier(c);
    return c;
  }
  int cmp = mou_str_cmp(key, n->key);
  if (cmp == 0) {
    MouMapNode *c = map_node_copy(n);
    c->val = mou_box_int(n->val.i + by);
    return c;
  }
  MouMapNode *c = map_node_copy(n);
  if (cmp < 0) {
    c->l = map_bump_rec(n->l, key, by, added);
    gc_write_barrier(c);
    if (c->l->prio > c->prio) return map_rotate_r(c);
  } else {
    c->r = map_bump_rec(n->r, key, by, added);
    gc_write_barrier(c);
    if (c->r->prio > c->prio) return map_rotate_l(c);
  }
  return c;
}
MouMap mou_map_bump(MouMap m, MouStr key, int64_t by) {
  int added = 0;
  MouMap r;
  r.root = map_bump_rec((MouMapNode *)m.root, key, by, &added);
  r.len = m.len + added;
  return r;
}
/* Round 6 in-place accumulator update. Persistent put/bump
   path-copy O(log n) treap nodes per update; at 1M log lines with
   three counters that was ~1KB/line of arena growth and the
   dominant memory cost of batch aggregation (SCENARIOS.md round
   6 attribution). put_in_place/bump_in_place mutate the treap:
   updating an existing key allocates nothing, inserting copies
   the key once (so a borrowed stream-line slice is a safe key).
   The price is aliasing: older headers of the same map may
   observe the update and must be treated as invalid after an
   in-place operation. Use only for a threaded accumulator whose
   old value is not retained (counts = map.bump_in_place(counts,
   k, 1)); put/bump keep full value semantics. */
static MouMapNode *map_put_in_place_rec(MouMapNode *n, MouStr key,
                                        MouVal v, int *added) {
  if (!n) {
    MouMapNode *c = mou_alloc(sizeof(MouMapNode));
    c->key = mou_str_copy(key);
    c->val = v;
    c->prio = mou_key_hash(key);
    *added = 1;
    gc_write_barrier(c);
    return c;
  }
  int cmp = mou_str_cmp(key, n->key);
  if (cmp == 0) {
    n->val = v;
    gc_write_barrier(n);
    return n;
  }
  if (cmp < 0) {
    n->l = map_put_in_place_rec(n->l, key, v, added);
    gc_write_barrier(n);
    if (n->l->prio > n->prio) return map_rotate_r(n);
  } else {
    n->r = map_put_in_place_rec(n->r, key, v, added);
    gc_write_barrier(n);
    if (n->r->prio > n->prio) return map_rotate_l(n);
  }
  return n;
}
MouMap mou_map_put_in_place(MouMap m, MouStr key, MouVal v) {
  int added = 0;
  MouMap r;
  r.root = map_put_in_place_rec((MouMapNode *)m.root, key, v, &added);
  r.len = m.len + added;
  return r;
}
static MouMapNode *map_bump_in_place_rec(MouMapNode *n, MouStr key,
                                         int64_t by, int *added) {
  if (!n) {
    MouMapNode *c = mou_alloc(sizeof(MouMapNode));
    c->key = mou_str_copy(key);
    c->val = mou_box_int(by);
    c->prio = mou_key_hash(key);
    *added = 1;
    gc_write_barrier(c);
    return c;
  }
  int cmp = mou_str_cmp(key, n->key);
  if (cmp == 0) {
    n->val.i += by;
    return n;
  }
  if (cmp < 0) {
    n->l = map_bump_in_place_rec(n->l, key, by, added);
    gc_write_barrier(n);
    if (n->l->prio > n->prio) return map_rotate_r(n);
  } else {
    n->r = map_bump_in_place_rec(n->r, key, by, added);
    gc_write_barrier(n);
    if (n->r->prio > n->prio) return map_rotate_l(n);
  }
  return n;
}
MouMap mou_map_bump_in_place(MouMap m, MouStr key, int64_t by) {
  int added = 0;
  MouMap r;
  r.root = map_bump_in_place_rec((MouMapNode *)m.root, key, by, &added);
  r.len = m.len + added;
  return r;
}
static int map_values_cb(MouStr key, MouVal v, void *ctx) {
  (void)key;
  MouList *r = ctx;
  r->items[r->len++] = v;
  return 1;
}
MouList mou_map_values(MouMap m) {
  MouList r = mou_list_new();
  if (m.len == 0) return r;
  r.items = mou_alloc(sizeof(MouVal) * (size_t)m.len);
  r.cap = m.len;
  mou_map_foreach((MouMapNode *)m.root, map_values_cb, &r);
  gc_write_barrier(r.items);
  return r;
}
static MouMapNode *map_merge_rec(MouMapNode *a, MouMapNode *b) {
  if (!a) return b;
  if (!b) return a;
  if (a->prio > b->prio) {
    MouMapNode *c = map_node_copy(a);
    c->r = map_merge_rec(a->r, b);
    gc_write_barrier(c);
    return c;
  }
  MouMapNode *c = map_node_copy(b);
  c->l = map_merge_rec(a, b->l);
  gc_write_barrier(c);
  return c;
}
static MouMapNode *map_remove_rec(MouMapNode *n, MouStr key,
                                  int *removed) {
  if (!n) return NULL;
  int cmp = mou_str_cmp(key, n->key);
  if (cmp == 0) {
    *removed = 1;
    return map_merge_rec(n->l, n->r);
  }
  MouMapNode *c = map_node_copy(n);
  if (cmp < 0) c->l = map_remove_rec(n->l, key, removed);
  else c->r = map_remove_rec(n->r, key, removed);
  gc_write_barrier(c);
  return c;
}
MouMap mou_map_remove(MouMap m, MouStr key) {
  int removed = 0;
  MouMap r;
  r.root = map_remove_rec((MouMapNode *)m.root, key, &removed);
  r.len = m.len - removed;
  return r;
}
typedef struct { MouStr key; int64_t val; } MapKV;
static int map_kv_cmp(const void *a, const void *b) {
  const MapKV *x = a, *y = b;
  if (x->val != y->val) return x->val < y->val ? 1 : -1; /* desc */
  return mou_str_cmp(x->key, y->key);                    /* asc */
}
static int map_kv_cb(MouStr key, MouVal v, void *ctx) {
  struct { MapKV *kvs; int64_t n; } *c = ctx;
  c->kvs[c->n].key = key;
  c->kvs[c->n].val = v.i;
  c->n++;
  return 1;
}
MouList mou_map_keys_by_value(MouMap m) {
  MouList r = mou_list_new();
  if (m.len == 0) return r;
  MapKV *kvs = mou_alloc(sizeof(MapKV) * (size_t)m.len);
  struct { MapKV *kvs; int64_t n; } ctx = {kvs, 0};
  mou_map_foreach((MouMapNode *)m.root, map_kv_cb, &ctx);
  qsort(kvs, (size_t)m.len, sizeof(MapKV), map_kv_cmp);
  r.items = mou_alloc(sizeof(MouVal) * (size_t)m.len);
  r.cap = m.len;
  for (int64_t i = 0; i < m.len; i++)
    r.items[r.len++] = mou_box_str(kvs[i].key);
  mou_scratch_free(kvs, sizeof(MapKV) * (size_t)m.len);
  return r;
}

/* --- json.stringify_pretty / items / get_*. Pretty printing
   preserves object insertion order (parse order or put order),
   like Python json.dumps(indent=N); stringify stays the sorted
   canonical form. Empty containers print {} / []. indent is
   spaces per level, clamped to [0, 16]. items: array elements
   in order, object values in ascending key order (pairing with
   json.keys), scalar -> []. get_* is get+as_* in one entry. --- */
static void sb_put_spaces(StrBuf *b, int64_t n) {
  static const char spaces[] =
    "                                                                ";
  while (n > 0) {
    size_t chunk = n > 64 ? 64u : (size_t)n;
    sb_put(b, spaces, chunk);
    n -= (int64_t)chunk;
  }
}
static void json_write_pretty(StrBuf *b, MouJson j, int64_t indent,
                              int depth) {
  if (depth > 512) { sb_put(b, "null", 4); return; }
  if (j.tag != MOU_TAG_JSON) {
    json_write(b, j, depth);
    return;
  }
  MouJsonNode *node = (MouJsonNode *)j.ptr;
  if (node->len == 0) {
    if (node->kind == 1) sb_put(b, "{}", 2);
    else sb_put(b, "[]", 2);
    return;
  }
  if (node->kind == 1) sb_put(b, "{\n", 2);
  else sb_put(b, "[\n", 2);
  for (int64_t i = 0; i < node->len; i++) {
    if (i) sb_put(b, ",\n", 2);
    sb_put_spaces(b, indent * (depth + 1));
    if (node->kind == 1) {
      json_write_str(b, node->keys[i]);
      sb_put(b, ": ", 2);
    }
    json_write_pretty(b, node->vals[i], indent, depth + 1);
  }
  sb_put(b, "\n", 1);
  sb_put_spaces(b, indent * depth);
  if (node->kind == 1) sb_put(b, "}", 1);
  else sb_put(b, "]", 1);
}
MouStr mou_json_stringify_pretty(MouJson j, int64_t indent) {
  if (indent < 0) indent = 0;
  if (indent > 16) indent = 16;
  StrBuf b = {NULL, 0, 0};
  json_write_pretty(&b, j, indent, 0);
  MouStr r = {b.buf ? b.buf : "", (int64_t)b.len};
  return r;
}
MouList mou_json_items(MouJson j) {
  MouList r = mou_list_new();
  if (j.tag != MOU_TAG_JSON) return r;
  MouJsonNode *node = (MouJsonNode *)j.ptr;
  if (node->len == 0) return r;
  r.items = mou_alloc_uninit(sizeof(MouVal) * (size_t)node->len);
  r.cap = node->len;
  if (node->kind == 2) {
    memcpy(r.items, node->vals, sizeof(MouVal) * (size_t)node->len);
    r.len = node->len;
    gc_write_barrier(r.items);
    return r;
  }
  int64_t *idx = json_sorted_obj_idx(node);
  for (int64_t i = 0; i < node->len; i++)
    r.items[i] = node->vals[idx[i]];
  r.len = node->len;
  mou_scratch_free(idx, sizeof(int64_t) * (size_t)node->len);
  gc_write_barrier(r.items);
  return r;
}
MouResult mou_json_get_int(MouJson j, MouStr key) {
  MouResult v = mou_json_get(j, key);
  return v.ok ? mou_json_as_int(v.val) : v;
}
MouResult mou_json_get_str(MouJson j, MouStr key) {
  MouResult v = mou_json_get(j, key);
  return v.ok ? mou_json_as_str(v.val) : v;
}
MouResult mou_json_get_float(MouJson j, MouStr key) {
  MouResult v = mou_json_get(j, key);
  return v.ok ? mou_json_as_float(v.val) : v;
}
MouResult mou_json_get_bool(MouJson j, MouStr key) {
  MouResult v = mou_json_get(j, key);
  return v.ok ? mou_json_as_bool(v.val) : v;
}

/* --- csv.parse / csv.format_row. RFC 4180 with Python csv
   (excel dialect) semantics: quote only at field start, doubled
   quotes inside, embedded commas/newlines in quoted fields,
   CRLF/LF/CR row terminators, blank line -> empty row [],
   trailing terminator -> no extra row, empty input -> [].
   One deviation: an unterminated quoted field is Err
   E_CSV_001 (Python strict=True behavior), not silently
   accepted. format_row quotes fields containing , " CR LF
   (doubling quotes), no trailing newline; a single empty field
   formats as "" so it round-trips distinct from an empty row. --- */
static MouStr csv_take_field(StrBuf *field) {
  if (field->len == 0) return mou_str_lit("", 0);
  char *out = mou_alloc_uninit(field->len + 1);
  memcpy(out, field->buf, field->len);
  out[field->len] = 0;
  MouStr f = {out, (int64_t)field->len};
  field->len = 0;
  return f;
}
MouResult mou_csv_parse(MouStr body) {
  MouList rows = mou_list_new();
  MouList row = mou_list_new();
  StrBuf field = {NULL, 0, 0};
  int in_quotes = 0, field_started = 0, row_started = 0;
  int64_t i = 0;
  while (i < body.len) {
    char c = body.data[i];
    if (in_quotes) {
      int64_t start = i;
      const char *q = memchr(body.data + i, '"', (size_t)(body.len - i));
      if (!q) {
        if (field.buf) mou_scratch_free(field.buf, field.cap);
        if (row.items) mou_scratch_free(row.items, sizeof(MouVal) * (size_t)row.cap);
        if (rows.items) mou_scratch_free(rows.items, sizeof(MouVal) * (size_t)rows.cap);
        return mou_err_result("E_CSV_001",
                              "csv.parse: unterminated quoted field");
      }
      int64_t qpos = q - body.data;
      if (qpos > start) sb_put(&field, body.data + start, (size_t)(qpos - start));
      if (qpos + 1 < body.len && body.data[qpos + 1] == '"') {
        sb_put(&field, "\"", 1);
        i = qpos + 2;
      } else {
        in_quotes = 0;
        i = qpos + 1;
      }
      if ((i >> 16) != (start >> 16)) mou_budget_checkpoint();
      continue;
    }
    if (c == '"' && !field_started) {
      in_quotes = 1;
      field_started = 1;
      row_started = 1;
      i++;
    } else if (c == ',') {
      row = mou_list_push_scratch(row, mou_box_str(csv_take_field(&field)));
      field_started = 0;
      row_started = 1;
      i++;
    } else if (c == '\r' || c == '\n') {
      if (c == '\r' && i + 1 < body.len && body.data[i + 1] == '\n')
        i++;
      i++;
      if (!row_started && !field_started && field.len == 0 &&
          row.len == 0) {
        rows = mou_list_push_scratch(rows, mou_box_list(mou_list_new()));
      } else {
        row = mou_list_push_scratch(row, mou_box_str(csv_take_field(&field)));
        rows = mou_list_push_scratch(rows, mou_box_list(row));
      }
      row = mou_list_new();
      field_started = 0;
      row_started = 0;
    } else {
      int64_t start = i;
      while (i < body.len) {
        char ch = body.data[i];
        if (ch == ',' || ch == '\r' || ch == '\n') break;
        i++;
      }
      sb_put(&field, body.data + start, (size_t)(i - start));
      field_started = 1;
      row_started = 1;
      if ((i >> 16) != (start >> 16)) mou_budget_checkpoint();
    }
  }
  if (in_quotes) {
    if (field.buf) mou_scratch_free(field.buf, field.cap);
    if (row.items) mou_scratch_free(row.items, sizeof(MouVal) * (size_t)row.cap);
    if (rows.items) mou_scratch_free(rows.items, sizeof(MouVal) * (size_t)rows.cap);
    return mou_err_result("E_CSV_001",
                          "csv.parse: unterminated quoted field");
  }
  if (row_started || field_started || field.len > 0 || row.len > 0) {
    row = mou_list_push_scratch(row, mou_box_str(csv_take_field(&field)));
    rows = mou_list_push_scratch(rows, mou_box_list(row));
  }
  if (field.buf) mou_scratch_free(field.buf, field.cap);
  return mou_result_ok(mou_box_list(rows));
}
MouStr mou_csv_format_row(MouList fields) {
  StrBuf b = {NULL, 0, 0};
  if (fields.len == 1 && fields.items[0].tag == MOU_TAG_STR &&
      fields.items[0].s.len == 0) {
    sb_put(&b, "\"\"", 2);
    MouStr r = {b.buf, (int64_t)b.len};
    return r;
  }
  for (int64_t i = 0; i < fields.len; i++) {
    if (i) sb_put(&b, ",", 1);
    MouVal v = fields.items[i];
    if (v.tag != MOU_TAG_STR) continue;
    int quote = 0;
    for (int64_t k = 0; k < v.s.len; k++) {
      char c = v.s.data[k];
      if (c == ',' || c == '"' || c == '\r' || c == '\n') { quote = 1; break; }
    }
    if (!quote) {
      sb_put(&b, v.s.data, (size_t)v.s.len);
    } else {
      sb_put(&b, "\"", 1);
      int64_t run = 0;
      for (int64_t k = 0; k < v.s.len; k++) {
        if (v.s.data[k] == '"') {
          if (k > run) sb_put(&b, v.s.data + run, (size_t)(k - run));
          sb_put(&b, "\"\"", 2);
          run = k + 1;
        }
      }
      if (v.s.len > run) sb_put(&b, v.s.data + run, (size_t)(v.s.len - run));
      sb_put(&b, "\"", 1);
    }
  }
  MouStr r = {b.buf ? b.buf : "", (int64_t)b.len};
  return r;
}

/* --- html.unescape / html.strip_tags. unescape covers the
   HTML4 named entities plus apos, decimal/hex numeric
   references (semicolon optional for numeric, required for
   named except a small legacy set), C1 numeric references map
   through the HTML5 windows-1252 table, invalid code points
   become U+FFFD, unknown entities pass through literally.
   strip_tags removes <...> markup (quote-aware inside tags,
   comments included); a '<' not starting a tag and an
   unterminated tag at EOF stay literal; script/style text
   content is kept, entities are not decoded -- compose with
   unescape. Neither is an HTML parser. --- */
static const struct { const char *name; int cp; } html_entities[] = {
  {"AElig", 198}, {"Aacute", 193}, {"Acirc", 194}, {"Agrave", 192},
  {"Alpha", 913}, {"Aring", 197}, {"Atilde", 195}, {"Auml", 196},
  {"Beta", 914}, {"Ccedil", 199}, {"Chi", 935}, {"Dagger", 8225},
  {"Delta", 916}, {"ETH", 208}, {"Eacute", 201}, {"Ecirc", 202},
  {"Egrave", 200}, {"Epsilon", 917}, {"Eta", 919}, {"Euml", 203},
  {"Gamma", 915}, {"Iacute", 205}, {"Icirc", 206}, {"Igrave", 204},
  {"Iota", 921}, {"Iuml", 207}, {"Kappa", 922}, {"Lambda", 923},
  {"Mu", 924}, {"Ntilde", 209}, {"Nu", 925}, {"OElig", 338},
  {"Oacute", 211}, {"Ocirc", 212}, {"Ograve", 210}, {"Omega", 937},
  {"Omicron", 927}, {"Oslash", 216}, {"Otilde", 213}, {"Ouml", 214},
  {"Phi", 934}, {"Pi", 928}, {"Prime", 8243}, {"Psi", 936},
  {"Rho", 929}, {"Scaron", 352}, {"Sigma", 931}, {"THORN", 222},
  {"Tau", 932}, {"Theta", 920}, {"Uacute", 218}, {"Ucirc", 219},
  {"Ugrave", 217}, {"Upsilon", 933}, {"Uuml", 220}, {"Xi", 926},
  {"Yacute", 221}, {"Yuml", 376}, {"Zeta", 918}, {"aacute", 225},
  {"acirc", 226}, {"acute", 180}, {"aelig", 230}, {"agrave", 224},
  {"alefsym", 8501}, {"alpha", 945}, {"amp", 38}, {"and", 8743},
  {"ang", 8736}, {"apos", 39}, {"aring", 229}, {"asymp", 8776},
  {"atilde", 227}, {"auml", 228}, {"bdquo", 8222}, {"beta", 946},
  {"brvbar", 166}, {"bull", 8226}, {"cap", 8745}, {"ccedil", 231},
  {"cedil", 184}, {"cent", 162}, {"chi", 967}, {"circ", 710},
  {"clubs", 9827}, {"cong", 8773}, {"copy", 169}, {"crarr", 8629},
  {"cup", 8746}, {"curren", 164}, {"dArr", 8659}, {"dagger", 8224},
  {"darr", 8595}, {"deg", 176}, {"delta", 948}, {"diams", 9830},
  {"divide", 247}, {"eacute", 233}, {"ecirc", 234}, {"egrave", 232},
  {"empty", 8709}, {"emsp", 8195}, {"ensp", 8194}, {"epsilon", 949},
  {"equiv", 8801}, {"eta", 951}, {"eth", 240}, {"euml", 235},
  {"euro", 8364}, {"exist", 8707}, {"fnof", 402}, {"forall", 8704},
  {"frac12", 189}, {"frac14", 188}, {"frac34", 190}, {"frasl", 8260},
  {"gamma", 947}, {"ge", 8805}, {"gt", 62}, {"hArr", 8660},
  {"harr", 8596}, {"hearts", 9829}, {"hellip", 8230}, {"iacute", 237},
  {"icirc", 238}, {"iexcl", 161}, {"igrave", 236}, {"image", 8465},
  {"infin", 8734}, {"int", 8747}, {"iota", 953}, {"iquest", 191},
  {"isin", 8712}, {"iuml", 239}, {"kappa", 954}, {"lArr", 8656},
  {"lambda", 955}, {"lang", 9001}, {"laquo", 171}, {"larr", 8592},
  {"lceil", 8968}, {"ldquo", 8220}, {"le", 8804}, {"lfloor", 8970},
  {"lowast", 8727}, {"loz", 9674}, {"lrm", 8206}, {"lsaquo", 8249},
  {"lsquo", 8216}, {"lt", 60}, {"macr", 175}, {"mdash", 8212},
  {"micro", 181}, {"middot", 183}, {"minus", 8722}, {"mu", 956},
  {"nabla", 8711}, {"nbsp", 160}, {"ndash", 8211}, {"ne", 8800},
  {"ni", 8715}, {"not", 172}, {"notin", 8713}, {"nsub", 8836},
  {"ntilde", 241}, {"nu", 957}, {"oacute", 243}, {"ocirc", 244},
  {"oelig", 339}, {"ograve", 242}, {"oline", 8254}, {"omega", 969},
  {"omicron", 959}, {"oplus", 8853}, {"or", 8744}, {"ordf", 170},
  {"ordm", 186}, {"oslash", 248}, {"otilde", 245}, {"otimes", 8855},
  {"ouml", 246}, {"para", 182}, {"part", 8706}, {"permil", 8240},
  {"perp", 8869}, {"phi", 966}, {"pi", 960}, {"piv", 982},
  {"plusmn", 177}, {"pound", 163}, {"prime", 8242}, {"prod", 8719},
  {"prop", 8733}, {"psi", 968}, {"quot", 34}, {"rArr", 8658},
  {"radic", 8730}, {"rang", 9002}, {"raquo", 187}, {"rarr", 8594},
  {"rceil", 8969}, {"rdquo", 8221}, {"real", 8476}, {"reg", 174},
  {"rfloor", 8971}, {"rho", 961}, {"rlm", 8207}, {"rsaquo", 8250},
  {"rsquo", 8217}, {"sbquo", 8218}, {"scaron", 353}, {"sdot", 8901},
  {"sect", 167}, {"shy", 173}, {"sigma", 963}, {"sigmaf", 962},
  {"sim", 8764}, {"spades", 9824}, {"sub", 8834}, {"sube", 8838},
  {"sum", 8721}, {"sup", 8835}, {"sup1", 185}, {"sup2", 178},
  {"sup3", 179}, {"supe", 8839}, {"szlig", 223}, {"tau", 964},
  {"there4", 8756}, {"theta", 952}, {"thetasym", 977}, {"thinsp", 8201},
  {"thorn", 254}, {"tilde", 732}, {"times", 215}, {"trade", 8482},
  {"uArr", 8657}, {"uacute", 250}, {"uarr", 8593}, {"ucirc", 251},
  {"ugrave", 249}, {"uml", 168}, {"upsih", 978}, {"upsilon", 965},
  {"uuml", 252}, {"weierp", 8472}, {"xi", 958}, {"yacute", 253},
  {"yen", 165}, {"yuml", 255}, {"zeta", 950}, {"zwj", 8205},
  {"zwnj", 8204},
};
static void sb_put_utf8(StrBuf *b, unsigned cp) {
  char tmp[4];
  int n = 0;
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
    cp = 0xFFFD;
  if (cp < 0x80) {
    tmp[n++] = (char)cp;
  } else if (cp < 0x800) {
    tmp[n++] = (char)(0xC0 | (cp >> 6));
    tmp[n++] = (char)(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    tmp[n++] = (char)(0xE0 | (cp >> 12));
    tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
    tmp[n++] = (char)(0x80 | (cp & 0x3F));
  } else {
    tmp[n++] = (char)(0xF0 | (cp >> 18));
    tmp[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
    tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
    tmp[n++] = (char)(0x80 | (cp & 0x3F));
  }
  sb_put(b, tmp, (size_t)n);
}
static unsigned html_c1_map(unsigned cp) {
  /* HTML5 numeric-reference remapping for 0x80..0x9F */
  static const unsigned short map[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};
  return (cp >= 0x80 && cp <= 0x9F) ? map[cp - 0x80] : cp;
}
static int html_entity_cp(const char *name, int64_t len) {
  int lo = 0, hi = (int)(sizeof html_entities / sizeof html_entities[0]);
  while (lo < hi) {
    int mid = (lo + hi) / 2;
    int c = strncmp(name, html_entities[mid].name, (size_t)len);
    if (c == 0 && html_entities[mid].name[len] != 0) c = -1;
    if (c == 0) return html_entities[mid].cp;
    if (c < 0) hi = mid;
    else lo = mid + 1;
  }
  return -1;
}
static int html_legacy_entity(const char *name, int64_t len) {
  static const char *legacy[] = {"amp", "lt", "gt", "quot", "copy",
                                 "reg", "nbsp", "not", NULL};
  for (int i = 0; legacy[i]; i++)
    if ((int64_t)strlen(legacy[i]) == len &&
        !strncmp(name, legacy[i], (size_t)len))
      return 1;
  return 0;
}
MouStr mou_html_unescape(MouStr s) {
  if (!s.len || !memchr(s.data, '&', (size_t)s.len)) return s;
  StrBuf b = {NULL, 0, 0};
  int64_t i = 0;
  while (i < s.len) {
    const char *amp = memchr(s.data + i, '&', (size_t)(s.len - i));
    if (!amp) {
      sb_put(&b, s.data + i, (size_t)(s.len - i));
      break;
    }
    int64_t apos = amp - s.data;
    if (apos > i) sb_put(&b, s.data + i, (size_t)(apos - i));
    i = apos;
    if (i + 1 >= s.len) {
      sb_put(&b, s.data + i, 1);
      i++;
      continue;
    }
    if (s.data[i + 1] == '#') {
      int64_t j = i + 2;
      int hex = j < s.len && (s.data[j] == 'x' || s.data[j] == 'X');
      if (hex) j++;
      int64_t digits = j;
      unsigned long cp = 0;
      while (j < s.len &&
             (hex ? isxdigit((unsigned char)s.data[j])
                  : isdigit((unsigned char)s.data[j]))) {
        int d = isdigit((unsigned char)s.data[j])
                    ? s.data[j] - '0'
                    : (tolower((unsigned char)s.data[j]) - 'a' + 10);
        cp = cp * (hex ? 16 : 10) + (unsigned)d;
        if (cp > 0x7FFFFFFF) cp = 0x7FFFFFFF;
        j++;
      }
      if (j == digits) { /* "&#" with no digits: literal */
        sb_put(&b, s.data + i, 1);
        i++;
        continue;
      }
      if (j < s.len && s.data[j] == ';') j++;
      sb_put_utf8(&b, html_c1_map((unsigned)cp));
      i = j;
      continue;
    }
    /* named: longest alnum run, then optional ';' */
    int64_t j = i + 1;
    while (j < s.len && isalnum((unsigned char)s.data[j])) j++;
    int64_t name_len = j - (i + 1);
    int cp = -1;
    int64_t consumed = 0;
    if (name_len > 0 && j < s.len && s.data[j] == ';') {
      cp = html_entity_cp(s.data + i + 1, name_len);
      if (cp >= 0) consumed = j + 1 - i;
    }
    if (cp < 0) {
      /* legacy no-semicolon entities, longest prefix match */
      for (int64_t k = name_len; k >= 2 && cp < 0; k--) {
        if (!html_legacy_entity(s.data + i + 1, k)) continue;
        cp = html_entity_cp(s.data + i + 1, k);
        if (cp >= 0) consumed = 1 + k;
      }
    }
    if (cp < 0) {
      sb_put(&b, s.data + i, 1);
      i++;
      continue;
    }
    sb_put_utf8(&b, (unsigned)cp);
    i += consumed;
  }
  return sb_finish_copy(&b);
}
MouStr mou_html_strip_tags(MouStr s) {
  if (!s.len || !memchr(s.data, '<', (size_t)s.len)) return s;
  StrBuf b = {NULL, 0, 0};
  int64_t i = 0;
  while (i < s.len) {
    const char *lt = memchr(s.data + i, '<', (size_t)(s.len - i));
    if (!lt) {
      sb_put(&b, s.data + i, (size_t)(s.len - i));
      break;
    }
    int64_t lpos = lt - s.data;
    if (lpos > i) sb_put(&b, s.data + i, (size_t)(lpos - i));
    i = lpos;
    if (i + 1 >= s.len ||
        !(isalpha((unsigned char)s.data[i + 1]) ||
          s.data[i + 1] == '/' || s.data[i + 1] == '!' ||
          s.data[i + 1] == '?')) {
      sb_put(&b, s.data + i, 1);
      i++;
      continue;
    }
    if (i + 3 < s.len && !memcmp(s.data + i, "<!--", 4)) {
      const char *end = NULL;
      int64_t k = i + 4;
      while (k + 2 < s.len) {
        const char *dash = memchr(s.data + k, '-', (size_t)(s.len - 2 - k));
        if (!dash) break;
        if (dash[1] == '-' && dash[2] == '>') { end = dash; break; }
        k = (dash - s.data) + 1;
      }
      if (!end) { /* unterminated comment: literal rest */
        sb_put(&b, s.data + i, (size_t)(s.len - i));
        break;
      }
      i = (end - s.data) + 3;
      continue;
    }
    int64_t j = i + 1;
    char quote = 0;
    while (j < s.len) {
      char c = s.data[j];
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '>') {
        break;
      }
      j++;
    }
    if (j >= s.len) { /* unterminated tag: literal rest */
      sb_put(&b, s.data + i, (size_t)(s.len - i));
      break;
    }
    i = j + 1;
  }
  return sb_finish_copy(&b);
}

/* --- generality round 8: hash / enc / glob pure modules.
   hash.* returns lowercase hex digests (checksum-file shape);
   md5/sha1 are legacy checksum/signature compatibility, not
   security primitives -- sha256/hmac_sha256 are the defaults.
   enc.* decoders are strict (no whitespace skipping, canonical
   padding bits) and fail with Err E_ENC_001 naming the byte
   offset; decoded bytes may contain NUL (Str is length-based
   and byte-transparent once past literals, like io/net bodies),
   so enc.base64_encode(enc.hex_decode(hash.hmac_sha256(k, m))?)
   is the base64-signature composition. All pure: no effects,
   no capability needed, cpu budget checkpoints on long inputs. */
static uint32_t hash_rotr(uint32_t x, int n) {
  return (x >> n) | (x << (32 - n));
}
static uint32_t hash_rotl(uint32_t x, int n) {
  return (x << n) | (x >> (32 - n));
}
enum { HASH_MD5, HASH_SHA1, HASH_SHA256 };
typedef struct {
  int algo;
  uint32_t h[8];
  uint64_t total;
  unsigned char buf[64];
  size_t buflen;
} HashCtx;
static void hash_block(HashCtx *c, const unsigned char *p);
static void hash_init(HashCtx *c, int algo) {
  c->algo = algo;
  c->total = 0;
  c->buflen = 0;
  if (algo == HASH_SHA256) {
    static const uint32_t h0[8] = {0x6a09e667u, 0xbb67ae85u,
      0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu,
      0x1f83d9abu, 0x5be0cd19u};
    memcpy(c->h, h0, sizeof h0);
  } else if (algo == HASH_SHA1) {
    c->h[0] = 0x67452301u; c->h[1] = 0xefcdab89u;
    c->h[2] = 0x98badcfeu; c->h[3] = 0x10325476u;
    c->h[4] = 0xc3d2e1f0u;
  } else {
    c->h[0] = 0x67452301u; c->h[1] = 0xefcdab89u;
    c->h[2] = 0x98badcfeu; c->h[3] = 0x10325476u;
  }
}
static void hash_update(HashCtx *c, const unsigned char *data,
                        size_t len) {
  c->total += len;
  if (c->buflen > 0) {
    size_t take = 64 - c->buflen;
    if (take > len) take = len;
    memcpy(c->buf + c->buflen, data, take);
    c->buflen += take;
    data += take;
    len -= take;
    if (c->buflen == 64) {
      hash_block(c, c->buf);
      c->buflen = 0;
      mou_budget_checkpoint();
    }
  }
  while (len >= 64) {
    hash_block(c, data);
    data += 64;
    len -= 64;
    mou_budget_checkpoint();
  }
  if (len > 0) {
    memcpy(c->buf, data, len);
    c->buflen = len;
  }
}
static size_t hash_digest_len(int algo) {
  return algo == HASH_SHA256 ? 32 : algo == HASH_SHA1 ? 20 : 16;
}
static void hash_final(HashCtx *c, unsigned char *out) {
  static const unsigned char zeros[64];
  uint64_t bits = c->total * 8;
  unsigned char pad = 0x80;
  hash_update(c, &pad, 1);
  /* md5 length field is little-endian, sha1/sha256 big-endian;
     both sit in the last 8 bytes of the final block */
  size_t pad_len = c->buflen <= 56 ? (56 - c->buflen) : (64 - c->buflen + 56);
  if (pad_len > 0) hash_update(c, zeros, pad_len);
  unsigned char lenbuf[8];
  for (int i = 0; i < 8; i++) {
    int shift = c->algo == HASH_MD5 ? i * 8 : (7 - i) * 8;
    lenbuf[i] = (unsigned char)(bits >> shift);
  }
  hash_update(c, lenbuf, 8);
  size_t n = hash_digest_len(c->algo);
  for (size_t i = 0; i < n / 4; i++) {
    for (int j = 0; j < 4; j++) {
      int shift = c->algo == HASH_MD5 ? j * 8 : (3 - j) * 8;
      out[i * 4 + j] = (unsigned char)(c->h[i] >> shift);
    }
  }
}
static void hash_block(HashCtx *c, const unsigned char *p) {
  if (c->algo == HASH_SHA256) {
    static const uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
      0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
      0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
      0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
      0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
      0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
      0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
      w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
             ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
      uint32_t s0 = hash_rotr(w[i - 15], 7) ^ hash_rotr(w[i - 15], 18) ^
                    (w[i - 15] >> 3);
      uint32_t s1 = hash_rotr(w[i - 2], 17) ^ hash_rotr(w[i - 2], 19) ^
                    (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], d = c->h[3], e = c->h[4];
    uint32_t f = c->h[5], g = c->h[6], h = c->h[7], cc = c->h[2];
    for (int i = 0; i < 64; i++) {
      uint32_t s1 = hash_rotr(e, 6) ^ hash_rotr(e, 11) ^ hash_rotr(e, 25);
      uint32_t ch = (e & f) ^ (~e & g);
      uint32_t t1 = h + s1 + ch + k[i] + w[i];
      uint32_t s0 = hash_rotr(a, 2) ^ hash_rotr(a, 13) ^ hash_rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
      uint32_t t2 = s0 + maj;
      h = g; g = f; f = e; e = d + t1;
      d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
    return;
  }
  if (c->algo == HASH_SHA1) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
      w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
             ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 80; i++)
      w[i] = hash_rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3],
             e = c->h[4];
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20) { f = (b & cc) | (~b & d); k = 0x5a827999u; }
      else if (i < 40) { f = b ^ cc ^ d; k = 0x6ed9eba1u; }
      else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8f1bbcdcu; }
      else { f = b ^ cc ^ d; k = 0xca62c1d6u; }
      uint32_t t = hash_rotl(a, 5) + f + e + k + w[i];
      e = d; d = cc; cc = hash_rotl(b, 30); b = a; a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e;
    return;
  }
  /* md5 */
  static const uint32_t k[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
    0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
    0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
    0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
    0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
  static const int s[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t w[16];
  for (int i = 0; i < 16; i++)
    w[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
           ((uint32_t)p[i * 4 + 2] << 16) | ((uint32_t)p[i * 4 + 3] << 24);
  uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
  for (int i = 0; i < 64; i++) {
    uint32_t f;
    int g;
    if (i < 16) { f = (b & cc) | (~b & d); g = i; }
    else if (i < 32) { f = (d & b) | (~d & cc); g = (5 * i + 1) % 16; }
    else if (i < 48) { f = b ^ cc ^ d; g = (3 * i + 5) % 16; }
    else { f = cc ^ (b | ~d); g = (7 * i) % 16; }
    f += a + k[i] + w[g];
    a = d; d = cc; cc = b;
    b += hash_rotl(f, s[i]);
  }
  c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
}
static MouStr hex_of(const unsigned char *data, size_t len) {
  static const char hexd[] = "0123456789abcdef";
  char *buf = mou_alloc_uninit(len * 2 + 1);
  for (size_t i = 0; i < len; i++) {
    buf[i * 2] = hexd[data[i] >> 4];
    buf[i * 2 + 1] = hexd[data[i] & 15];
  }
  buf[len * 2] = 0;
  MouStr r = {buf, (int64_t)(len * 2)};
  return r;
}
static MouStr hash_hex(int algo, MouStr s) {
  HashCtx c;
  hash_init(&c, algo);
  hash_update(&c, (const unsigned char *)s.data, (size_t)s.len);
  unsigned char digest[32];
  hash_final(&c, digest);
  return hex_of(digest, hash_digest_len(algo));
}
MouStr mou_hash_sha256(MouStr s) { return hash_hex(HASH_SHA256, s); }
MouStr mou_hash_sha1(MouStr s) { return hash_hex(HASH_SHA1, s); }
MouStr mou_hash_md5(MouStr s) { return hash_hex(HASH_MD5, s); }
static MouStr hmac_hex(int algo, MouStr key, MouStr msg) {
  unsigned char keyblock[64];
  memset(keyblock, 0, sizeof keyblock);
  if (key.len > 64) {
    HashCtx kc;
    hash_init(&kc, algo);
    hash_update(&kc, (const unsigned char *)key.data, (size_t)key.len);
    hash_final(&kc, keyblock);
  } else if (key.len > 0) {
    memcpy(keyblock, key.data, (size_t)key.len);
  }
  unsigned char pad[64];
  HashCtx c;
  for (int i = 0; i < 64; i++) pad[i] = (unsigned char)(keyblock[i] ^ 0x36);
  hash_init(&c, algo);
  hash_update(&c, pad, 64);
  hash_update(&c, (const unsigned char *)msg.data, (size_t)msg.len);
  unsigned char inner[32];
  hash_final(&c, inner);
  for (int i = 0; i < 64; i++) pad[i] = (unsigned char)(keyblock[i] ^ 0x5c);
  hash_init(&c, algo);
  hash_update(&c, pad, 64);
  hash_update(&c, inner, hash_digest_len(algo));
  unsigned char digest[32];
  hash_final(&c, digest);
  return hex_of(digest, hash_digest_len(algo));
}
MouStr mou_hash_hmac_sha256(MouStr key, MouStr msg) {
  return hmac_hex(HASH_SHA256, key, msg);
}
MouStr mou_hash_hmac_sha1(MouStr key, MouStr msg) {
  return hmac_hex(HASH_SHA1, key, msg);
}

/* enc: base64 (standard + urlsafe), hex, url percent-encoding */
static MouResult enc_err(const char *fn, const char *what, int64_t at,
                         const char *expected) {
  char msg[256];
  if (at >= 0)
    snprintf(msg, sizeof msg, "%s: %s at byte %lld", fn, what,
             (long long)at);
  else
    snprintf(msg, sizeof msg, "%s: %s", fn, what);
  return mou_err_result_expected("E_ENC_001", msg, expected);
}
static MouStr b64_encode(MouStr s, int urlsafe) {
  static const char std_alpha[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  static const char url_alpha[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  const char *alpha = urlsafe ? url_alpha : std_alpha;
  size_t out_len = ((size_t)s.len + 2) / 3 * 4;
  char *buf = mou_alloc_uninit(out_len + 1);
  size_t o = 0;
  int64_t i = 0;
  while (i + 3 <= s.len) {
    unsigned v = ((unsigned char)s.data[i] << 16) |
                 ((unsigned char)s.data[i + 1] << 8) |
                 (unsigned char)s.data[i + 2];
    buf[o++] = alpha[(v >> 18) & 63];
    buf[o++] = alpha[(v >> 12) & 63];
    buf[o++] = alpha[(v >> 6) & 63];
    buf[o++] = alpha[v & 63];
    i += 3;
    if ((i & 0x3ffff) == 0) mou_budget_checkpoint();
  }
  int64_t rem = s.len - i;
  if (rem == 1) {
    unsigned v = (unsigned char)s.data[i] << 16;
    buf[o++] = alpha[(v >> 18) & 63];
    buf[o++] = alpha[(v >> 12) & 63];
    if (!urlsafe) { buf[o++] = '='; buf[o++] = '='; }
  } else if (rem == 2) {
    unsigned v = ((unsigned char)s.data[i] << 16) |
                 ((unsigned char)s.data[i + 1] << 8);
    buf[o++] = alpha[(v >> 18) & 63];
    buf[o++] = alpha[(v >> 12) & 63];
    buf[o++] = alpha[(v >> 6) & 63];
    if (!urlsafe) buf[o++] = '=';
  }
  buf[o] = 0;
  MouStr r = {buf, (int64_t)o};
  return r;
}
MouStr mou_enc_base64_encode(MouStr s) { return b64_encode(s, 0); }
MouStr mou_enc_base64_url_encode(MouStr s) { return b64_encode(s, 1); }
static const signed char *b64_lut_get(int urlsafe) {
  static signed char std_lut[256], url_lut[256];
  static int inited;
  if (!inited) {
    for (int i = 0; i < 256; i++) std_lut[i] = url_lut[i] = -1;
    for (int i = 'A'; i <= 'Z'; i++) std_lut[i] = url_lut[i] = (signed char)(i - 'A');
    for (int i = 'a'; i <= 'z'; i++) std_lut[i] = url_lut[i] = (signed char)(i - 'a' + 26);
    for (int i = '0'; i <= '9'; i++) std_lut[i] = url_lut[i] = (signed char)(i - '0' + 52);
    std_lut['+'] = 62; std_lut['/'] = 63;
    url_lut['-'] = 62; url_lut['_'] = 63;
    inited = 1;
  }
  return urlsafe ? url_lut : std_lut;
}
static MouResult b64_decode(MouStr s, int urlsafe) {
  const char *fn = urlsafe ? "enc.base64_url_decode"
                           : "enc.base64_decode";
  const char *expected = urlsafe ? "valid base64url" : "valid base64";
  const signed char *lut = b64_lut_get(urlsafe);
  int64_t pad = 0;
  while (pad < s.len && s.data[s.len - 1 - pad] == '=') pad++;
  if (pad > 2)
    return enc_err(fn, "too much padding", s.len - pad, expected);
  int64_t core = s.len - pad;
  size_t out_cap = (size_t)(core / 4) * 3 + 3;
  char *buf = mou_alloc_uninit(out_cap + 1);
  size_t o = 0;
  int64_t i = 0;
  while (i + 4 <= core) {
    int a = lut[(unsigned char)s.data[i]];
    if (a < 0) { mou_scratch_free(buf, out_cap + 1); return enc_err(fn, "invalid character", i, expected); }
    int b = lut[(unsigned char)s.data[i + 1]];
    if (b < 0) { mou_scratch_free(buf, out_cap + 1); return enc_err(fn, "invalid character", i + 1, expected); }
    int c = lut[(unsigned char)s.data[i + 2]];
    if (c < 0) { mou_scratch_free(buf, out_cap + 1); return enc_err(fn, "invalid character", i + 2, expected); }
    int d = lut[(unsigned char)s.data[i + 3]];
    if (d < 0) { mou_scratch_free(buf, out_cap + 1); return enc_err(fn, "invalid character", i + 3, expected); }
    unsigned v = ((unsigned)a << 18) | ((unsigned)b << 12) |
                 ((unsigned)c << 6) | (unsigned)d;
    buf[o++] = (char)(v >> 16);
    buf[o++] = (char)(v >> 8);
    buf[o++] = (char)v;
    i += 4;
    if ((i & 0x3ffff) == 0) mou_budget_checkpoint();
  }
  int tail_vals[3] = {0, 0, 0};
  int tail_n = (int)(core - i);
  for (int k = 0; k < tail_n; k++) {
    int tv = lut[(unsigned char)s.data[i + k]];
    if (tv < 0) {
      mou_scratch_free(buf, out_cap + 1);
      return enc_err(fn, "invalid character", i + k, expected);
    }
    tail_vals[k] = tv;
  }
  if (pad > 0) {
    if (s.len % 4 != 0 || (pad == 1 && core % 4 != 3) ||
        (pad == 2 && core % 4 != 2)) {
      mou_scratch_free(buf, out_cap + 1);
      return enc_err(fn, "misplaced padding", core, expected);
    }
  } else if (tail_n == 1) {
    mou_scratch_free(buf, out_cap + 1);
    return enc_err(fn, "invalid length", s.len, expected);
  }
  /* canonical form: the unused low bits of a final partial
     group must be zero, so one payload has one spelling */
  if (tail_n == 2 && (tail_vals[1] & 0x0f) != 0) {
    mou_scratch_free(buf, out_cap + 1);
    return enc_err(fn, "non-canonical padding bits", core - 1, expected);
  }
  if (tail_n == 3 && (tail_vals[2] & 0x03) != 0) {
    mou_scratch_free(buf, out_cap + 1);
    return enc_err(fn, "non-canonical padding bits", core - 1, expected);
  }
  if (tail_n == 2) {
    unsigned v = ((unsigned)tail_vals[0] << 18) | ((unsigned)tail_vals[1] << 12);
    buf[o++] = (char)(v >> 16);
  } else if (tail_n == 3) {
    unsigned v = ((unsigned)tail_vals[0] << 18) | ((unsigned)tail_vals[1] << 12) |
                 ((unsigned)tail_vals[2] << 6);
    buf[o++] = (char)(v >> 16);
    buf[o++] = (char)(v >> 8);
  }
  buf[o] = 0;
  MouStr r = {buf, (int64_t)o};
  return mou_result_ok(mou_box_str(r));
}
MouResult mou_enc_base64_decode(MouStr s) { return b64_decode(s, 0); }
MouResult mou_enc_base64_url_decode(MouStr s) { return b64_decode(s, 1); }
MouStr mou_enc_hex_encode(MouStr s) {
  return hex_of((const unsigned char *)s.data, (size_t)s.len);
}
static const signed char *hex_lut_get(void) {
  static signed char lut[256];
  static int inited;
  if (!inited) {
    for (int i = 0; i < 256; i++) lut[i] = -1;
    for (int i = '0'; i <= '9'; i++) lut[i] = (signed char)(i - '0');
    for (int i = 'a'; i <= 'f'; i++) lut[i] = (signed char)(i - 'a' + 10);
    for (int i = 'A'; i <= 'F'; i++) lut[i] = (signed char)(i - 'A' + 10);
    inited = 1;
  }
  return lut;
}
MouResult mou_enc_hex_decode(MouStr s) {
  if (s.len % 2 != 0)
    return enc_err("enc.hex_decode", "odd length", s.len, "valid hex");
  const signed char *lut = hex_lut_get();
  size_t out_len = (size_t)s.len / 2;
  char *buf = mou_alloc_uninit(out_len + 1);
  for (int64_t i = 0; i < s.len; i += 2) {
    int hi = lut[(unsigned char)s.data[i]];
    if (hi < 0) {
      mou_scratch_free(buf, out_len + 1);
      return enc_err("enc.hex_decode", "invalid character", i, "valid hex");
    }
    int lo = lut[(unsigned char)s.data[i + 1]];
    if (lo < 0) {
      mou_scratch_free(buf, out_len + 1);
      return enc_err("enc.hex_decode", "invalid character", i + 1, "valid hex");
    }
    buf[i / 2] = (char)((hi << 4) | lo);
    if ((i & 0x3ffff) == 0 && i > 0) mou_budget_checkpoint();
  }
  buf[out_len] = 0;
  MouStr r = {buf, (int64_t)out_len};
  return mou_result_ok(mou_box_str(r));
}
/* RFC 3986 component encoding: unreserved bytes pass through,
   everything else is %XX (uppercase); space is %20, never '+'.
   url_decode is the query/form inverse and also accepts '+'
   for space. */
MouStr mou_enc_url_encode(MouStr s) {
  static const char hexd[] = "0123456789ABCDEF";
  static unsigned char unreserved[256];
  static int inited;
  if (!inited) {
    for (int i = 'A'; i <= 'Z'; i++) unreserved[i] = 1;
    for (int i = 'a'; i <= 'z'; i++) unreserved[i] = 1;
    for (int i = '0'; i <= '9'; i++) unreserved[i] = 1;
    unreserved['-'] = unreserved['_'] = unreserved['.'] = unreserved['~'] = 1;
    inited = 1;
  }
  size_t esc = 0;
  for (int64_t i = 0; i < s.len; i++) {
    if (!unreserved[(unsigned char)s.data[i]]) esc++;
    if ((i & 0x3ffff) == 0 && i > 0) mou_budget_checkpoint();
  }
  size_t out_len = (size_t)s.len + esc * 2;
  char *buf = mou_alloc_uninit(out_len + 1);
  if (esc == 0) {
    if (s.len) memcpy(buf, s.data, (size_t)s.len);
    buf[s.len] = 0;
    MouStr r = {buf, s.len};
    return r;
  }
  size_t o = 0;
  for (int64_t i = 0; i < s.len; i++) {
    unsigned char ch = (unsigned char)s.data[i];
    if (unreserved[ch]) {
      buf[o++] = (char)ch;
    } else {
      buf[o++] = '%';
      buf[o++] = hexd[ch >> 4];
      buf[o++] = hexd[ch & 15];
    }
    if ((i & 0x3ffff) == 0 && i > 0) mou_budget_checkpoint();
  }
  buf[o] = 0;
  MouStr r = {buf, (int64_t)o};
  return r;
}
MouResult mou_enc_url_decode(MouStr s) {
  const signed char *lut = hex_lut_get();
  char *buf = mou_alloc_uninit((size_t)s.len + 1);
  size_t o = 0;
  int64_t next_cp = 0x40000;
  for (int64_t i = 0; i < s.len; i++) {
    unsigned char ch = (unsigned char)s.data[i];
    if (ch == '+') {
      buf[o++] = ' ';
    } else if (ch == '%') {
      if (i + 2 >= s.len) {
        mou_scratch_free(buf, (size_t)s.len + 1);
        return enc_err("enc.url_decode", "truncated % escape", i,
                       "valid percent-encoding");
      }
      int hi = lut[(unsigned char)s.data[i + 1]];
      int lo = lut[(unsigned char)s.data[i + 2]];
      if (hi < 0 || lo < 0) {
        mou_scratch_free(buf, (size_t)s.len + 1);
        return enc_err("enc.url_decode", "invalid % escape", i,
                       "valid percent-encoding");
      }
      buf[o++] = (char)((hi << 4) | lo);
      i += 2;
    } else {
      buf[o++] = (char)ch;
    }
    if (i >= next_cp) {
      mou_budget_checkpoint();
      next_cp = i + 0x40000;
    }
  }
  buf[o] = 0;
  MouStr r = {buf, (int64_t)o};
  return mou_result_ok(mou_box_str(r));
}

/* glob.match: pure path-pattern matching over scope-relative
   paths (the shape IoReadDir.walk returns). '*' matches any run
   within one component, '?' one code point, '[...]' one code
   point from a set/range ('!' negates), and '**' as a whole
   component matches zero or more whole components -- so
   a globstar-slash-star-dot-log pattern matches "a.log" and
   "x/y/a.log", and a trailing globstar component matches
   "a" itself and everything under it. No hidden-file special
   case ('*' matches a leading dot), case-sensitive, no escape
   mechanism (backslash is a literal byte). Invalid patterns
   (empty, absolute, empty/./.. components, '**' inside a
   component, unterminated or reversed character class) are
   Err E_GLOB_001; a non-normalized path simply does not match.
   Matching is DP over components and bytes: no exponential
   backtracking on adversarial patterns. */
static unsigned glob_cp(const char *data, int64_t len, int64_t at,
                        int *unit) {
  int n = utf8_unit_len((const unsigned char *)data + at, len - at);
  *unit = n;
  const unsigned char *p = (const unsigned char *)data + at;
  if (n == 1) return p[0];
  unsigned cp = p[0] & (n == 2 ? 0x1f : n == 3 ? 0x0f : 0x07);
  for (int i = 1; i < n; i++) cp = (cp << 6) | (p[i] & 0x3f);
  return cp;
}
/* validate one [...] class starting at pat[at]=='['; returns the
   index just past ']', or -1 when malformed */
static int64_t glob_class_end(const char *pat, int64_t len, int64_t at) {
  int64_t i = at + 1;
  if (i < len && pat[i] == '!') i++;
  int items = 0;
  if (i < len && pat[i] == ']') { i++; items = 1; } /* literal ] first */
  while (i < len && pat[i] != ']') {
    int unit;
    unsigned lo = glob_cp(pat, len, i, &unit);
    i += unit;
    items++;
    if (i + 1 < len && pat[i] == '-' && pat[i + 1] != ']') {
      int unit2;
      unsigned hi = glob_cp(pat, len, i + 1, &unit2);
      if (hi < lo) return -1; /* reversed range */
      i += 1 + unit2;
    }
  }
  if (i >= len || items == 0) return -1;
  return i + 1;
}
static int glob_class_match(const char *pat, int64_t start, int64_t end,
                            unsigned cp) {
  /* items live in (start, end-1): end is just past the closing ']' */
  int64_t i = start + 1;
  int negate = 0;
  if (i < end - 1 && pat[i] == '!') { negate = 1; i++; }
  int hit = 0;
  while (i < end - 1) {
    int unit;
    unsigned lo = glob_cp(pat, end, i, &unit);
    i += unit;
    if (i + 1 < end - 1 && pat[i] == '-') {
      int unit2;
      unsigned hi = glob_cp(pat, end, i + 1, &unit2);
      if (cp >= lo && cp <= hi) hit = 1;
      i += 1 + unit2;
    } else if (cp == lo) {
      hit = 1;
    }
  }
  return negate ? !hit : hit;
}
static int glob_comp_match(const char *pat, int64_t plen,
                           const char *str, int64_t slen) {
  /* dp over (pattern byte, string byte); '?' and classes step
     one code point in str, '*' any byte run (a component holds
     no '/', so '*' cannot cross one by construction) */
  int64_t ce_stack[256];
  int64_t *class_end = NULL;
  if (plen > 0 && memchr(pat, '[', (size_t)plen)) {
    class_end = plen <= 256 ? ce_stack
                            : mou_alloc(sizeof(int64_t) * (size_t)plen);
    if (plen <= 256) memset(class_end, 0, sizeof(int64_t) * (size_t)plen);
    for (int64_t j = 0; j < plen; j++) {
      if (pat[j] == '[') {
        int64_t end = glob_class_end(pat, plen, j);
        class_end[j] = end;
        if (end > 0) j = end - 1;
      }
    }
  }
  size_t cols = (size_t)slen + 1;
  unsigned char *dp = mou_alloc(((size_t)plen + 1) * cols);
  dp[(size_t)plen * cols + (size_t)slen] = 1;
  for (int64_t pi = plen - 1; pi >= 0; pi--) {
    char pc = pat[pi];
    int64_t cend = (pc == '[' && class_end) ? class_end[pi] : -1;
    unsigned char *row = dp + (size_t)pi * cols;
    unsigned char *next_row = row + cols;
    for (int64_t si = slen; si >= 0; si--) {
      unsigned char ok = 0;
      if (pc == '*') {
        ok = next_row[si] || (si < slen && row[si + 1]);
      } else if (si < slen) {
        if (pc == '?') {
          int unit;
          (void)glob_cp(str, slen, si, &unit);
          ok = next_row[si + unit];
        } else if (pc == '[') {
          if (cend > 0) {
            int unit;
            unsigned cp = glob_cp(str, slen, si, &unit);
            if (glob_class_match(pat, pi, cend, cp))
              ok = dp[(size_t)cend * cols + (size_t)(si + unit)];
          }
        } else if ((unsigned char)pc == (unsigned char)str[si]) {
          ok = next_row[si + 1];
        }
      }
      row[si] = ok;
    }
  }
  int r = dp[0];
  mou_scratch_free(dp, ((size_t)plen + 1) * cols);
  if (class_end && class_end != ce_stack)
    mou_scratch_free(class_end, sizeof(int64_t) * (size_t)plen);
  return r;
}
typedef struct { const char *ptr; int64_t len; } GlobComp;
static int glob_split(const char *data, int64_t len, GlobComp **out,
                      int64_t *count) {
  int64_t n = len == 0 ? 0 : 1;
  for (int64_t i = 0; i < len; i++) if (data[i] == '/') n++;
  GlobComp *comps = mou_alloc(sizeof(GlobComp) * (size_t)(n ? n : 1));
  int64_t at = 0, start = 0;
  for (int64_t i = 0; i <= len && len > 0; i++) {
    if (i == len || data[i] == '/') {
      comps[at].ptr = data + start;
      comps[at].len = i - start;
      at++;
      start = i + 1;
    }
  }
  *out = comps;
  *count = n;
  return 1;
}
static const char *glob_validate_comps(const GlobComp *comps, int64_t n) {
  for (int64_t i = 0; i < n; i++) {
    GlobComp c = comps[i];
    if (c.len == 0) return "empty component in pattern";
    else if ((c.len == 1 && c.ptr[0] == '.') ||
             (c.len == 2 && c.ptr[0] == '.' && c.ptr[1] == '.'))
      return "'.'/'..' component in pattern";
    else if (c.len == 2 && c.ptr[0] == '*' && c.ptr[1] == '*')
      continue; /* whole-component ** */
    else {
      for (int64_t j = 0; j < c.len; j++) {
        if (c.ptr[j] == '*' && j + 1 < c.len && c.ptr[j + 1] == '*')
          return "'**' must be a whole component";
        if (c.ptr[j] == '[') {
          int64_t end = glob_class_end(c.ptr, c.len, j);
          if (end < 0) return "malformed character class";
          j = end - 1;
        }
      }
    }
  }
  return NULL;
}
MouResult mou_glob_match(MouStr pattern, MouStr path) {
  if (pattern.len > 4096 || path.len > 4096)
    return mou_err_result_expected(
      "E_GLOB_001", "glob.match: pattern/path over 4096 bytes",
      "valid glob pattern");
  const char *bad = NULL;
  if (pattern.len == 0) bad = "empty pattern";
  else if (memchr(pattern.data, '\0', (size_t)pattern.len))
    bad = "pattern contains NUL";
  else if (pattern.data[0] == '/')
    bad = "absolute pattern (paths are scope-relative)";
  else if (pattern.data[pattern.len - 1] == '/')
    bad = "trailing '/' in pattern";
  if (bad) {
    char msg[256];
    snprintf(msg, sizeof msg, "glob.match: %s", bad);
    return mou_err_result_expected("E_GLOB_001", msg,
                                   "valid glob pattern");
  }
  GlobComp *pc = NULL, *sc = NULL;
  int64_t pn = 0, sn = 0;
  glob_split(pattern.data, pattern.len, &pc, &pn);
  bad = glob_validate_comps(pc, pn);
  if (bad) {
    mou_scratch_free(pc, sizeof(GlobComp) * (size_t)(pn ? pn : 1));
    char msg[256];
    snprintf(msg, sizeof msg, "glob.match: %s", bad);
    return mou_err_result_expected("E_GLOB_001", msg,
                                   "valid glob pattern");
  }
  /* a non-normalized path (absolute, empty/./.. component) is
     not in walk's output shape and never matches */
  glob_split(path.data, path.len, &sc, &sn);
  if (path.len > 0) {
    int normalized = !memchr(path.data, '\0', (size_t)path.len);
    for (int64_t i = 0; i < sn && normalized; i++) {
      if (sc[i].len == 0 ||
          (sc[i].len == 1 && sc[i].ptr[0] == '.') ||
          (sc[i].len == 2 && sc[i].ptr[0] == '.' && sc[i].ptr[1] == '.'))
        normalized = 0;
    }
    if (!normalized) {
      mou_scratch_free(pc, sizeof(GlobComp) * (size_t)(pn ? pn : 1));
      mou_scratch_free(sc, sizeof(GlobComp) * (size_t)(sn ? sn : 1));
      return mou_result_ok(mou_box_bool(0));
    }
  }
  size_t cols = (size_t)sn + 1;
  unsigned char *dp = mou_alloc(((size_t)pn + 1) * cols);
  dp[(size_t)pn * cols + (size_t)sn] = 1;
  for (int64_t pi = pn - 1; pi >= 0; pi--) {
    int is_globstar = pc[pi].len == 2 && pc[pi].ptr[0] == '*' &&
                      pc[pi].ptr[1] == '*';
    for (int64_t si = sn; si >= 0; si--) {
      unsigned char ok = 0;
      if (is_globstar) {
        ok = dp[(size_t)(pi + 1) * cols + (size_t)si] ||
             (si < sn && dp[(size_t)pi * cols + (size_t)(si + 1)]);
      } else if (si < sn &&
                 glob_comp_match(pc[pi].ptr, pc[pi].len,
                                 sc[si].ptr, sc[si].len)) {
        ok = dp[(size_t)(pi + 1) * cols + (size_t)(si + 1)];
      }
      dp[(size_t)pi * cols + (size_t)si] = ok;
    }
    mou_budget_checkpoint();
  }
  int r = dp[0];
  mou_scratch_free(dp, ((size_t)pn + 1) * cols);
  mou_scratch_free(pc, sizeof(GlobComp) * (size_t)(pn ? pn : 1));
  mou_scratch_free(sc, sizeof(GlobComp) * (size_t)(sn ? sn : 1));
  return mou_result_ok(mou_box_bool(r));
}


/* ---------- entry ---------- */
int mou_main_result(MouResult r) {
  mou_handles_cleanup();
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
void mou_asm_cap_proc_run_with(MouVal *out, MouVal *cap, MouVal *args,
                               MouVal *stdin_data, MouVal *env,
                               MouVal *cwd) {
  MouCap c = cap->cap;
  MouList xs = *(MouList *)args->ptr;
  MouStr in = stdin_data->s;
  MouList ev = *(MouList *)env->ptr;
  MouStr wd = cwd->s;
  MouResult r = mou_cap_proc_run_with(c, xs, in, ev, wd);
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
void mou_asm_str_rfind(MouVal *out, MouVal *hay, MouVal *needle,
                       MouVal *start) {
  MouStr h = hay->s, n = needle->s;
  int64_t st = start->i;
  *out = mou_box_int(mou_str_rfind(h, n, st));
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
void mou_asm_option_unwrap(MouVal *out, MouVal *o) {
  MouOption opt = *(MouOption *)o->ptr;
  *out = mou_option_unwrap(opt);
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
void mou_asm_result_or(MouVal *out, MouVal *r, MouVal *fallback) {
  MouResult v = *(MouResult *)r->ptr;
  MouVal fb = *fallback;
  *out = mou_result_or(v, fb);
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
void mou_asm_time_format_offset(MouVal *out, MouVal *epoch, MouVal *fmt,
                                MouVal *offset) {
  int64_t e = epoch->i, o = offset->i;
  MouStr f = fmt->s;
  *out = mou_box_str(mou_time_format_offset(e, f, o));
}
void mou_asm_time_parse_offset(MouVal *out, MouVal *s, MouVal *fmt,
                               MouVal *offset) {
  MouStr x = s->s, f = fmt->s;
  int64_t o = offset->i;
  *out = mou_box_result(mou_time_parse_offset(x, f, o));
}
void mou_asm_str_char_len(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_int(mou_str_char_len(x));
}
void mou_asm_str_char_slice(MouVal *out, MouVal *s, MouVal *a, MouVal *b) {
  MouStr x = s->s;
  int64_t i = a->i, j = b->i;
  *out = mou_box_str(mou_str_char_slice(x, i, j));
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
/* round 7 asm adapters: session/pager/clock-ms */
void mou_asm_cap_clock_sleep_ms(MouVal *out, MouVal *cap, MouVal *ms) {
  MouCap c = cap->cap;
  int64_t v = ms->i;
  *out = mou_box_result(mou_cap_clock_sleep_ms(c, v));
}
void mou_asm_cap_net_open_session(MouVal *out, MouVal *cap,
                                  MouVal *interval, MouVal *attempts,
                                  MouVal *base, MouVal *max_delay,
                                  MouVal *deadline) {
  MouCap c = cap->cap;
  int64_t a = interval->i, b = attempts->i, d = base->i;
  int64_t e = max_delay->i, f = deadline->i;
  *out = mou_box_result(mou_cap_net_open_session(c, a, b, d, e, f));
}
void mou_asm_cap_net_session_get(MouVal *out, MouVal *cap, MouVal *url) {
  MouCap c = cap->cap;
  MouStr u = url->s;
  *out = mou_box_result(mou_cap_net_session_get(c, u));
}
void mou_asm_cap_net_session_request(MouVal *out, MouVal *cap,
                                     MouVal *method, MouVal *url,
                                     MouVal *body, MouVal *headers) {
  MouCap c = cap->cap;
  MouStr m = method->s, u = url->s, b = body->s;
  MouList h = *(MouList *)headers->ptr;
  *out = mou_box_result(mou_cap_net_session_request(c, m, u, b, h));
}
void mou_asm_cap_net_session_close(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_net_session_close(c));
}
void mou_asm_cap_net_session_open_cursor_pager(
    MouVal *out, MouVal *cap, MouVal *tmpl, MouVal *initial,
    MouVal *field, MouVal *max_pages, MouVal *max_bytes) {
  MouCap c = cap->cap;
  MouStr t = tmpl->s, i = initial->s, f = field->s;
  int64_t mp = max_pages->i, mb = max_bytes->i;
  *out = mou_box_result(
      mou_cap_net_session_open_cursor_pager(c, t, i, f, mp, mb));
}
void mou_asm_cap_net_session_open_page_pager(
    MouVal *out, MouVal *cap, MouVal *tmpl, MouVal *start_page,
    MouVal *field, MouVal *max_pages, MouVal *max_bytes) {
  MouCap c = cap->cap;
  MouStr t = tmpl->s, f = field->s;
  int64_t sp = start_page->i, mp = max_pages->i, mb = max_bytes->i;
  *out = mou_box_result(
      mou_cap_net_session_open_page_pager(c, t, sp, f, mp, mb));
}
void mou_asm_cap_pager_next_page(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_pager_next_page(c));
}
void mou_asm_cap_pager_close(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_pager_close(c));
}

/* generality round 3 asm adapters */
void mou_asm_int_abs(MouVal *out, MouVal *v) {
  int64_t x = v->i;
  *out = mou_box_int(mou_int_abs(x));
}
void mou_asm_int_min(MouVal *out, MouVal *a, MouVal *b) {
  int64_t x = a->i, y = b->i;
  *out = mou_box_int(mou_int_min(x, y));
}
void mou_asm_int_max(MouVal *out, MouVal *a, MouVal *b) {
  int64_t x = a->i, y = b->i;
  *out = mou_box_int(mou_int_max(x, y));
}
void mou_asm_float_abs(MouVal *out, MouVal *v) {
  double x = v->f;
  *out = mou_box_float(mou_float_abs(x));
}
void mou_asm_float_min(MouVal *out, MouVal *a, MouVal *b) {
  double x = a->f, y = b->f;
  *out = mou_box_float(mou_float_min(x, y));
}
void mou_asm_float_max(MouVal *out, MouVal *a, MouVal *b) {
  double x = a->f, y = b->f;
  *out = mou_box_float(mou_float_max(x, y));
}
void mou_asm_float_floor(MouVal *out, MouVal *v) {
  double x = v->f;
  *out = mou_box_float(mou_float_floor(x));
}
void mou_asm_float_ceil(MouVal *out, MouVal *v) {
  double x = v->f;
  *out = mou_box_float(mou_float_ceil(x));
}
void mou_asm_float_sqrt(MouVal *out, MouVal *v) {
  double x = v->f;
  *out = mou_box_float(mou_float_sqrt(x));
}
void mou_asm_float_round(MouVal *out, MouVal *v, MouVal *digits) {
  double x = v->f;
  int64_t d = digits->i;
  *out = mou_box_float(mou_float_round(x, d));
}
void mou_asm_float_format_signed(MouVal *out, MouVal *v,
                                 MouVal *digits) {
  double x = v->f;
  int64_t d = digits->i;
  *out = mou_box_str(mou_float_format_signed(x, d));
}
void mou_asm_str_pad_left(MouVal *out, MouVal *s, MouVal *width,
                          MouVal *fill) {
  MouStr x = s->s, f = fill->s;
  int64_t w = width->i;
  *out = mou_box_str(mou_str_pad_left(x, w, f));
}
void mou_asm_str_pad_right(MouVal *out, MouVal *s, MouVal *width,
                           MouVal *fill) {
  MouStr x = s->s, f = fill->s;
  int64_t w = width->i;
  *out = mou_box_str(mou_str_pad_right(x, w, f));
}
void mou_asm_str_repeat(MouVal *out, MouVal *s, MouVal *n) {
  MouStr x = s->s;
  int64_t k = n->i;
  *out = mou_box_str(mou_str_repeat(x, k));
}
void mou_asm_str_format(MouVal *out, MouVal *tmpl, MouVal *args) {
  MouStr t = tmpl->s;
  MouList a = *(MouList *)args->ptr;
  *out = mou_box_str(mou_str_format(t, a));
}
void mou_asm_list_unique(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_list(mou_list_unique(list));
}
/* list.sum/min/max: codegen picks the _int/_float adapter by
   element type (empty lists carry no element tag to sniff) */
void mou_asm_list_sum_int(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_int(mou_list_sum_int(list));
}
void mou_asm_list_sum_float(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_float(mou_list_sum_float(list));
}
void mou_asm_list_min_int(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_int(mou_list_min_int(list));
}
void mou_asm_list_min_float(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_float(mou_list_min_float(list));
}
void mou_asm_list_max_int(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_int(mou_list_max_int(list));
}
void mou_asm_list_max_float(MouVal *out, MouVal *xs) {
  MouList list = *(MouList *)xs->ptr;
  *out = mou_box_float(mou_list_max_float(list));
}
void mou_asm_map_bump(MouVal *out, MouVal *m, MouVal *key,
                      MouVal *by) {
  MouMap map = *(MouMap *)m->ptr;
  MouStr k = key->s;
  int64_t d = by->i;
  *out = mou_box_map(mou_map_bump(map, k, d));
}
void mou_asm_map_values(MouVal *out, MouVal *m) {
  MouMap map = *(MouMap *)m->ptr;
  *out = mou_box_list(mou_map_values(map));
}
void mou_asm_map_remove(MouVal *out, MouVal *m, MouVal *key) {
  MouMap map = *(MouMap *)m->ptr;
  MouStr k = key->s;
  *out = mou_box_map(mou_map_remove(map, k));
}
void mou_asm_map_keys_by_value(MouVal *out, MouVal *m) {
  MouMap map = *(MouMap *)m->ptr;
  *out = mou_box_list(mou_map_keys_by_value(map));
}
void mou_asm_json_stringify_pretty(MouVal *out, MouVal *j,
                                   MouVal *indent) {
  MouJson v = *j;
  int64_t d = indent->i;
  *out = mou_box_str(mou_json_stringify_pretty(v, d));
}
void mou_asm_json_items(MouVal *out, MouVal *j) {
  MouJson v = *j;
  *out = mou_box_list(mou_json_items(v));
}
void mou_asm_json_get_int(MouVal *out, MouVal *j, MouVal *key) {
  MouJson v = *j;
  MouStr k = key->s;
  *out = mou_box_result(mou_json_get_int(v, k));
}
void mou_asm_json_get_str(MouVal *out, MouVal *j, MouVal *key) {
  MouJson v = *j;
  MouStr k = key->s;
  *out = mou_box_result(mou_json_get_str(v, k));
}
void mou_asm_json_get_float(MouVal *out, MouVal *j, MouVal *key) {
  MouJson v = *j;
  MouStr k = key->s;
  *out = mou_box_result(mou_json_get_float(v, k));
}
void mou_asm_json_get_bool(MouVal *out, MouVal *j, MouVal *key) {
  MouJson v = *j;
  MouStr k = key->s;
  *out = mou_box_result(mou_json_get_bool(v, k));
}
void mou_asm_csv_parse(MouVal *out, MouVal *body) {
  MouStr x = body->s;
  *out = mou_box_result(mou_csv_parse(x));
}
void mou_asm_csv_format_row(MouVal *out, MouVal *fields) {
  MouList list = *(MouList *)fields->ptr;
  *out = mou_box_str(mou_csv_format_row(list));
}
void mou_asm_html_unescape(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_html_unescape(x));
}
void mou_asm_html_strip_tags(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_html_strip_tags(x));
}
/* round 8 asm adapters: hash/enc/glob + walk */
void mou_asm_hash_sha256(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_hash_sha256(x));
}
void mou_asm_hash_sha1(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_hash_sha1(x));
}
void mou_asm_hash_md5(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_hash_md5(x));
}
void mou_asm_hash_hmac_sha256(MouVal *out, MouVal *key, MouVal *msg) {
  MouStr k = key->s, m = msg->s;
  *out = mou_box_str(mou_hash_hmac_sha256(k, m));
}
void mou_asm_hash_hmac_sha1(MouVal *out, MouVal *key, MouVal *msg) {
  MouStr k = key->s, m = msg->s;
  *out = mou_box_str(mou_hash_hmac_sha1(k, m));
}
void mou_asm_enc_base64_encode(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_enc_base64_encode(x));
}
void mou_asm_enc_base64_decode(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_result(mou_enc_base64_decode(x));
}
void mou_asm_enc_base64_url_encode(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_enc_base64_url_encode(x));
}
void mou_asm_enc_base64_url_decode(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_result(mou_enc_base64_url_decode(x));
}
void mou_asm_enc_hex_encode(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_enc_hex_encode(x));
}
void mou_asm_enc_hex_decode(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_result(mou_enc_hex_decode(x));
}
void mou_asm_enc_url_encode(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_enc_url_encode(x));
}
void mou_asm_enc_url_decode(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_result(mou_enc_url_decode(x));
}
void mou_asm_glob_match(MouVal *out, MouVal *pattern, MouVal *path) {
  MouStr p = pattern->s, x = path->s;
  *out = mou_box_result(mou_glob_match(p, x));
}
void mou_asm_cap_io_read_dir_walk(MouVal *out, MouVal *cap,
                                  MouVal *path, MouVal *max_depth,
                                  MouVal *max_entries) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  int64_t d = max_depth->i, n = max_entries->i;
  *out = mou_box_result(mou_cap_io_read_dir_walk(c, p, d, n));
}
void mou_asm_re_captures(MouVal *out, MouVal *text, MouVal *pat) {
  MouStr x = text->s, p = pat->s;
  *out = mou_box_result(mou_re_captures(x, p));
}
void mou_asm_re_captures_borrowed(MouVal *out, MouVal *text, MouVal *pat) {
  static MouResult re_cap_b_res;
  MouStr x = text->s, p = pat->s;
  re_cap_b_res = mou_re_captures_borrowed(x, p);
  MouVal v;
  memset(&v, 0, sizeof v);
  v.tag = MOU_TAG_RESULT;
  v.ptr = &re_cap_b_res;
  v.size = sizeof(MouResult);
  *out = v;
}
void mou_asm_re_find_captures(MouVal *out, MouVal *text,
                              MouVal *pat) {
  MouStr x = text->s, p = pat->s;
  *out = mou_box_result(mou_re_find_captures(x, p));
}

/* round 6 asm helpers: streaming/atomic/lock + in-place map + copy */
void mou_asm_str_copy(MouVal *out, MouVal *s) {
  MouStr x = s->s;
  *out = mou_box_str(mou_str_copy(x));
}
void mou_asm_map_put_in_place(MouVal *out, MouVal *m, MouVal *key,
                              MouVal *v) {
  MouMap map = *(MouMap *)m->ptr;
  MouStr k = key->s;
  MouVal val = *v;
  /* in-place contract: the old header is invalid after the call,
     so reuse its box instead of allocating a header per update */
  *(MouMap *)m->ptr = mou_map_put_in_place(map, k, val);
  gc_write_barrier(m->ptr); /* reused box may be old, root young */
  *out = *m;
}
void mou_asm_map_bump_in_place(MouVal *out, MouVal *m, MouVal *key,
                               MouVal *by) {
  MouMap map = *(MouMap *)m->ptr;
  MouStr k = key->s;
  int64_t d = by->i;
  *(MouMap *)m->ptr = mou_map_bump_in_place(map, k, d);
  gc_write_barrier(m->ptr); /* reused box may be old, root young */
  *out = *m;
}
void mou_asm_cap_io_open_reader(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_io_open_reader(c));
}
void mou_asm_cap_io_read_dir_open_reader(MouVal *out, MouVal *cap,
                                         MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_read_dir_open_reader(c, p));
}
void mou_asm_cap_reader_next_line(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_reader_next_line(c));
}
void mou_asm_cap_reader_read_chunk(MouVal *out, MouVal *cap,
                                   MouVal *max_bytes) {
  MouCap c = cap->cap;
  int64_t n = max_bytes->i;
  *out = mou_box_result(mou_cap_reader_read_chunk(c, n));
}
void mou_asm_cap_reader_read_some(MouVal *out, MouVal *cap,
                                  MouVal *max_bytes) {
  MouCap c = cap->cap;
  int64_t n = max_bytes->i;
  *out = mou_box_result(mou_cap_reader_read_some(c, n));
}
void mou_asm_cap_reader_close(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_reader_close(c));
}
void mou_asm_cap_io_open_writer(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_io_open_writer(c));
}
void mou_asm_cap_io_open_appender(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_io_open_appender(c));
}
void mou_asm_cap_io_open_atomic(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_io_open_atomic(c));
}
void mou_asm_cap_io_write_dir_open_writer(MouVal *out, MouVal *cap,
                                          MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_write_dir_open_writer(c, p));
}
void mou_asm_cap_io_write_dir_open_appender(MouVal *out, MouVal *cap,
                                            MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_write_dir_open_appender(c, p));
}
void mou_asm_cap_io_write_dir_open_atomic(MouVal *out, MouVal *cap,
                                          MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_write_dir_open_atomic(c, p));
}
void mou_asm_cap_writer_write(MouVal *out, MouVal *cap, MouVal *text) {
  MouCap c = cap->cap;
  MouStr t = text->s;
  *out = mou_box_result(mou_cap_writer_write(c, t));
}
void mou_asm_cap_reader_next_lines(MouVal *out, MouVal *cap,
                                   MouVal *max_lines) {
  MouCap c = cap->cap;
  int64_t n = max_lines->i;
  *out = mou_box_result(mou_cap_reader_next_lines(c, n));
}
void mou_asm_cap_writer_write_lines(MouVal *out, MouVal *cap,
                                    MouVal *lines) {
  MouCap c = cap->cap;
  MouList xs = *(MouList *)lines->ptr;
  *out = mou_box_result(mou_cap_writer_write_lines(c, xs));
}
void mou_asm_cap_writer_close(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_writer_close(c));
}
void mou_asm_cap_atomic_commit(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_atomic_commit(c));
}
void mou_asm_cap_atomic_abort(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_atomic_abort(c));
}
void mou_asm_cap_io_write_atomic(MouVal *out, MouVal *cap,
                                 MouVal *text) {
  MouCap c = cap->cap;
  MouStr t = text->s;
  *out = mou_box_result(mou_cap_io_write_atomic(c, t));
}
void mou_asm_cap_io_write_dir_write_atomic(MouVal *out, MouVal *cap,
                                           MouVal *path, MouVal *text) {
  MouCap c = cap->cap;
  MouStr p = path->s, t = text->s;
  *out = mou_box_result(mou_cap_io_write_dir_write_atomic(c, p, t));
}
void mou_asm_cap_io_lock(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_io_lock(c));
}
void mou_asm_cap_io_try_lock(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_io_try_lock(c));
}
void mou_asm_cap_io_write_dir_lock(MouVal *out, MouVal *cap,
                                   MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_write_dir_lock(c, p));
}
void mou_asm_cap_io_write_dir_try_lock(MouVal *out, MouVal *cap,
                                       MouVal *path) {
  MouCap c = cap->cap;
  MouStr p = path->s;
  *out = mou_box_result(mou_cap_io_write_dir_try_lock(c, p));
}
void mou_asm_cap_lock_release(MouVal *out, MouVal *cap) {
  MouCap c = cap->cap;
  *out = mou_box_result(mou_cap_lock_release(c));
}
void mou_asm_deferred_run(int mark, MouVal *result) {
  MouVal r = *result;
  mou_deferred_run(mark, r);
}
int mou_asm_main_result(MouVal *result) {
  MouResult r = *(MouResult *)result->ptr;
  return mou_main_result(r);
}
