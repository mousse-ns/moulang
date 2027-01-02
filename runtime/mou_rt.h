/* Moulang runtime (v1.0). Zero third-party dependencies.
   Values: scalars are native C values; Str is an immutable byte string;
   List/Map/Option/Result elements are boxed in MouVal.
   Capabilities are values built from the program block; every effectful
   runtime call re-checks its capability scope (defense in depth).
   Budgets are enforced: cpu/mem overruns are structured panics (exit 3),
   net_bytes and @limit overruns on Result-returning operations are Err
   values with code E_BUDGET. A limit of -1 means "not declared: unlimited". */
#ifndef MOU_RT_H
#define MOU_RT_H

#include <stdint.h>
#include <stddef.h>

typedef struct { const char *data; int64_t len; } MouStr;
typedef struct { MouStr code; MouStr message; } MouErr;
/* headers is a NUL-terminated raw header block (status line +
   header lines, no trailing blank line); packed as a pointer so
   MouResponse stays 32 bytes inside the MouVal union */
typedef struct { MouStr body; int64_t status; const char *headers; }
  MouResponse;
typedef struct { int64_t exit_code; MouStr stdout; MouStr stderr; } MouProcResult;
typedef struct { const char *kind; const char *scope; } MouCap;

enum {
  MOU_TAG_UNIT, MOU_TAG_INT, MOU_TAG_FLOAT, MOU_TAG_BOOL, MOU_TAG_STR,
  MOU_TAG_ERR, MOU_TAG_RESPONSE, MOU_TAG_CAP, MOU_TAG_PTR,
  /* M5: ptr-boxed kinds get distinct tags so mou_val_eq can compare
     containers/structs deeply instead of byte-comparing headers
     (which made [1,2] == [1,2] false: the items pointers differ).
     Values 0..8 are unchanged; the asm backend emits these tags. */
  MOU_TAG_LIST, MOU_TAG_MAP, MOU_TAG_OPTION, MOU_TAG_RESULT,
  MOU_TAG_STRUCT, MOU_TAG_CAPS, MOU_TAG_PROCRESULT,
  /* M8: JSON tree node (object/array); scalar Json values reuse the
     scalar tags. ptr points at a MouJsonNode, size is its byte size. */
  MOU_TAG_JSON
};
/* M8: payloads share one union (40 bytes total, was 128): tag at 0,
   every payload at offset 8 (i/f/s.data/err.code.data/resp.body.data/
   cap.kind/ptr), second word at 16, Err message at 24/32. The asm
   backend hardcodes these offsets; keep them in sync. No padding
   bytes, so boxed copies stay deterministic. */
typedef struct {
  int64_t tag;
  union {
    int64_t i;
    double f;
    MouStr s;
    MouErr err;
    MouResponse resp;
    MouCap cap;
    struct { void *ptr; size_t size; }; /* boxed List/Map/Option/
      Result/struct/Caps/ProcResult/Json copy + byte size */
  };
} MouVal;
typedef MouVal MouJson; /* a parsed JSON tree value (M8) */

typedef struct { MouVal *items; int64_t len; int64_t cap; } MouList;
/* M8: Map is a persistent treap keyed by Str (priority = key hash):
   get/put are expected O(log n), put path-copies O(log n) nodes so
   older headers never observe updates, keys iterate ascending.
   root is an opaque treap node pointer. */
typedef struct { void *root; int64_t len; } MouMap;
typedef struct { int64_t has; MouVal val; } MouOption;
/* val and errv share storage: only one is live, selected by ok */
typedef struct { int64_t ok; union { MouVal val; MouVal errv; }; } MouResult;

typedef struct {
  int64_t cpu_ms_limit, mem_mb_limit, net_bytes_limit; /* -1 = unlimited */
  int64_t net_bytes_used, mem_bytes_used;
  int64_t start_cpu_ms;
} MouBudget;
extern MouBudget mou_budget;
void mou_budget_init(int64_t cpu_ms, int64_t mem_mb, int64_t net_bytes);
/* cpu checkpoint: called on function entry and every loop iteration.
   M8 amortization: only every 1024th checkpoint reads the clock, so
   cpu overrun detection lags by at most 1023 checkpoints (plus the
   work inside one checkpoint interval); the budget still panics
   E_BUDGET once observed. A limit of 0 is checked on first use. */
void mou_budget_checkpoint(void);
/* inlineable 1024:1 amortized cpu tick counter (starts at 1 so the
   first check runs immediately for cpu_ms: 0; asm sequence:
   subl $1, mou_budget_tick(%rip); jg .Lskip; call mou_budget_check_now) */
extern int32_t mou_budget_tick;
void mou_budget_check_now(void);
static inline void mou_budget_tick_check(void) {
  if (__builtin_expect(--mou_budget_tick <= 0, 0)) mou_budget_check_now();
}
/* M8 runtime-diagnostic site: legacy globals retained for Stage-0
   bootstrap/mouc; compact descriptor pointer overrides them whenever
   non-NULL (16 bytes: file@0, line@8, col@12). */
typedef struct {
  const char *file;
  int32_t line;
  int32_t col;
} MouDiagSite;
extern const MouDiagSite *mou_diag_site; /* NULL = use mou_diag_file/line/col */
extern const char *mou_diag_file;
extern int64_t mou_diag_line, mou_diag_col;

/* recursion depth guard (limit MOU_MAX_DEPTH, structured panic beyond) */
#define MOU_MAX_DEPTH 8192
void mou_depth_enter(const char *fn);
void mou_depth_exit(void);

/* @limit frames: one frame per limited effect per function activation.
   Every primitive effect operation charges all active frames for its
   effect; exceeding any frame fails the operation with E_BUDGET. */
void mou_limit_push(const char *fn, const char *effect, int64_t limit);
void mou_limit_pop(int count);

/* allocation (counted against mem budget as arena-resident bytes;
   block arena + conservative mark-sweep GC since v1.4, internal
   scratch via the same free lists; see mou_rt.c) */
void *mou_alloc(size_t n);
void *mou_dup(const void *p, size_t n);

/* Str */
MouStr mou_str_lit(const char *data, int64_t len);
MouStr mou_str_concat(MouStr a, MouStr b);
int mou_str_cmp(MouStr a, MouStr b);
int mou_str_eq(MouStr a, MouStr b);
MouStr mou_int_str(int64_t v);
/* M5 string stdlib: byte indices; slice clamps, find/byte_at return -1 */
MouStr mou_str_slice(MouStr s, int64_t start, int64_t end); /* view, no copy (round 6) */
MouStr mou_str_copy(MouStr s); /* explicit owned copy */
int64_t mou_str_find(MouStr hay, MouStr needle, int64_t start);
int64_t mou_str_rfind(MouStr hay, MouStr needle, int64_t start);
int64_t mou_str_byte_at(MouStr s, int64_t idx);
MouStr mou_str_intern(MouStr s);
MouResult mou_str_to_int(MouStr s);
/* M8 stdlib: split/trim/contains/join, to_float, conversions */
MouList mou_str_split(MouStr s, MouStr sep);
MouStr mou_str_trim(MouStr s);
int mou_str_contains(MouStr s, MouStr sub);
/* generality round 2: replace (empty from inserts between bytes,
   Python/Go/Rust semantics), ASCII lower/upper (non-ASCII bytes pass
   through unchanged), prefix/suffix tests, whitespace split
   (space/tab/CR/LF runs, no empty fields) */
MouStr mou_str_replace(MouStr s, MouStr from, MouStr to);
MouStr mou_str_lower(MouStr s);
MouStr mou_str_upper(MouStr s);
int mou_str_starts_with(MouStr s, MouStr prefix);
int mou_str_ends_with(MouStr s, MouStr suffix);
MouList mou_str_split_whitespace(MouStr s);
MouStr mou_str_join(MouList xs, MouStr sep);
MouResult mou_str_to_float(MouStr s);
double mou_int_to_float(int64_t v);
int64_t mou_float_to_int(double v); /* truncates; saturates; NaN -> 0 */
MouStr mou_float_format_fixed(double v, int64_t digits);
MouStr mou_float_str(double v);
MouStr mou_bool_str(int v);

/* boxing */
MouVal mou_box_unit(int v);
MouVal mou_box_int(int64_t v);
MouVal mou_box_float(double v);
MouVal mou_box_bool(int v);
MouVal mou_box_str(MouStr v);
MouVal mou_box_err(MouErr v);
MouVal mou_box_response(MouResponse v);
MouVal mou_box_cap(MouCap v);
MouVal mou_box_ptr(const void *p, size_t n);
MouVal mou_box_list(MouList v);
MouVal mou_box_map(MouMap v);
MouVal mou_box_option(MouOption v);
MouVal mou_box_result(MouResult v);
MouVal mou_box_struct(const void *p, size_t n);
MouVal mou_box_caps(const void *p, size_t n);
MouVal mou_box_procresult(MouProcResult v);
MouVal mou_box_json(MouJson v); /* identity: Json already is a MouVal */
int mou_val_eq(MouVal a, MouVal b);

/* containers */
MouList mou_list_new(void);
MouList mou_list_of(int n, ...);
MouVal mou_list_get_val(MouList xs, int64_t idx);
MouOption mou_list_get(MouList xs, int64_t idx);
MouList mou_list_push(MouList xs, MouVal v);
MouList mou_list_sort(MouList xs); /* Int/Str elements, stable, new list */
/* M8: stable sort of xs by parallel Int/Str keys (same length) */
MouList mou_list_sort_by(MouList xs, MouList keys);
/* generality round 2: slice clamps like str.slice; reverse/remove
   return new lists (remove out of range panics E_INDEX_001, like
   indexing); contains/index_of use deep equality, index_of -1 absent */
MouList mou_list_slice(MouList xs, int64_t start, int64_t end);
MouList mou_list_reverse(MouList xs);
MouList mou_list_remove(MouList xs, int64_t idx);
int mou_list_contains(MouList xs, MouVal v);
int64_t mou_list_index_of(MouList xs, MouVal v);
MouMap mou_map_new(void);
MouMap mou_map_put(MouMap m, MouStr key, MouVal v);
MouList mou_map_keys(MouMap m); /* sorted ascending: deterministic */
MouErr mou_err_make(MouStr code, MouStr message);
MouVal mou_option_or(MouOption o, MouVal fallback);
MouVal mou_option_unwrap(MouOption o); /* panics E_OPTION_001 on none */
int mou_result_is_ok(MouResult r);
MouVal mou_result_or(MouResult r, MouVal fallback);
/* generality round 2: the Err side is reachable for log-and-continue
   (Option, so the Ok case cannot be mistaken for a real error);
   option.is_some/is_none are the documented existence tests */
MouOption mou_result_error(MouResult r);
int mou_option_is_some(MouOption o);
int mou_option_is_none(MouOption o);
MouVal mou_map_get_val(MouMap m, MouStr key);
MouOption mou_map_get(MouMap m, MouStr key);

/* Option / Result constructors */
MouOption mou_some(MouVal v);
MouOption mou_none(void);
MouResult mou_result_ok(MouVal v);
MouResult mou_result_err(MouVal errv);
MouResult mou_err_result(const char *code, const char *message);
/* M10: like mou_err_result, plus the diagnostic "expected" field
   (declared capability scope for E_CAP_001, limit description for
   E_BUDGET), captured for mou_main_result's JSON diagnostic */
MouResult mou_err_result_expected(const char *code, const char *message,
                                  const char *expected);

/* integer division with structured failure instead of SIGFPE */
int64_t mou_idiv(int64_t a, int64_t b);
int64_t mou_imod(int64_t a, int64_t b);

/* capabilities */
MouResult mou_cap_net_get(MouCap cap, MouStr url);
/* generality round 2: full request (method/body/headers, redirects
   followed with per-hop scope+DNS re-checks, response headers in
   Response.headers); net.get keeps no-redirect semantics.
   mou_cap_narrow confines a capability to a sub-scope computed by
   the runtime (args/env-fed values can only shrink a scope). */
MouResult mou_cap_net_request(MouCap cap, MouStr method, MouStr url,
                              MouStr body, MouList headers);
/* generality round 5: explicit proxy egress. Capability kinds
   "net" (direct, proxy env ignored), "net.proxy" (scope packs
   "host\nproxy-url", both source literals) and "net.proxy_env"
   (source delegates the proxy choice to fixed env var names;
   missing/malformed proxy fails closed, never direct). Per-hop
   scope/scheme/userinfo checks and TLS verification against the
   target hostname are unchanged; only the local DNS private-range
   check/pin is skipped in proxy mode because the proxy resolves
   the target. See mou_rt.c for the trust-boundary note. */
MouResult mou_cap_narrow(MouCap cap, MouStr value);
/* round 7: NetSession/Pager handles (retry with exponential
   backoff + equal jitter + Retry-After, start-to-start rate
   spacing, per-operation deadline; cursor/page pagination with
   max_pages/max_bytes budgets and cursor-loop refusal). Every
   attempt charges @limit and net_bytes like a one-shot call;
   budget overruns are E_BUDGET and stop immediately. Policy
   arguments are validated at open (E_NET_002); pagination
   protocol failures are E_NET_003. See mou_rt.c. */
MouResult mou_cap_net_open_session(MouCap cap, int64_t min_interval_ms,
                                   int64_t max_attempts,
                                   int64_t base_delay_ms,
                                   int64_t max_delay_ms,
                                   int64_t deadline_ms);
MouResult mou_cap_net_session_get(MouCap cap, MouStr url);
MouResult mou_cap_net_session_request(MouCap cap, MouStr method,
                                      MouStr url, MouStr body,
                                      MouList headers);
MouResult mou_cap_net_session_close(MouCap cap);
MouResult mou_cap_net_session_open_cursor_pager(
    MouCap cap, MouStr tmpl, MouStr initial_cursor, MouStr cursor_field,
    int64_t max_pages, int64_t max_bytes);
MouResult mou_cap_net_session_open_page_pager(
    MouCap cap, MouStr tmpl, int64_t start_page, MouStr items_field,
    int64_t max_pages, int64_t max_bytes);
MouResult mou_cap_pager_next_page(MouCap cap);
MouResult mou_cap_pager_close(MouCap cap);
MouStr mou_str_from_cstr(const char *s);
MouResult mou_cap_io_write(MouCap cap, MouStr text);
MouResult mou_cap_io_read(MouCap cap);
/* M5 directory-scoped io: scope is a directory, the argument is a
   relative path that must stay inside it (runtime re-checked) */
MouResult mou_cap_io_read_dir(MouCap cap, MouStr path);
MouResult mou_cap_io_write_dir(MouCap cap, MouStr path, MouStr text);
/* M6 directory metadata (self-hosting): realpath/stat are read-only
   metadata relative to an io.read_dir scope (the canonical path may
   point outside it -- that is what lets a compiler diagnose symlink
   escapes); mkdir creates one directory inside an io.write_dir scope. */
MouResult mou_cap_io_read_dir_realpath(MouCap cap, MouStr path);
MouResult mou_cap_io_read_dir_stat(MouCap cap, MouStr path);
MouResult mou_cap_io_write_dir_mkdir(MouCap cap, MouStr path);
/* M8: list names inside an io.read_dir scope (sorted, "." and ".."
   excluded); rel may be "." for the scope root itself */
MouResult mou_cap_io_read_dir_list_dir(MouCap cap, MouStr path);
/* generality round 2 io: append (cross-run, never truncates),
   rename/remove inside a write_dir scope (containment re-checked
   on both paths; remove is non-recursive), single-file
   append/remove, stat size/mtime metadata */
MouResult mou_cap_io_append(MouCap cap, MouStr text);
MouResult mou_cap_io_remove(MouCap cap);
MouResult mou_cap_io_write_dir_append(MouCap cap, MouStr path,
                                      MouStr text);
MouResult mou_cap_io_write_dir_rename(MouCap cap, MouStr from,
                                      MouStr to);
MouResult mou_cap_io_write_dir_remove(MouCap cap, MouStr path);
MouResult mou_cap_io_read_dir_stat_size(MouCap cap, MouStr path);
MouResult mou_cap_io_read_dir_stat_mtime(MouCap cap, MouStr path);
/* round 6 streaming handles (Reader/Writer/AtomicWriter/Lock are
   capability-shaped: kind names the handle, scope packs runtime
   state), atomic write (temp+fsync+rename) and flock. Opening
   re-checks the declaring cap scope; next_line/read_chunk/read_some
   return borrowed views valid until the next read on that reader.
   read_chunk fills exactly max bytes (blocking); read_some returns
   whatever one read() yields (buffered bytes first, no fill loop). */
MouResult mou_cap_io_open_reader(MouCap cap);
MouResult mou_cap_io_read_dir_open_reader(MouCap cap, MouStr path);
MouResult mou_cap_reader_next_line(MouCap cap);
MouResult mou_cap_reader_read_chunk(MouCap cap, int64_t max_bytes);
MouResult mou_cap_reader_read_some(MouCap cap, int64_t max_bytes);
MouResult mou_cap_reader_close(MouCap cap);
MouResult mou_cap_reader_next_lines(MouCap cap, int64_t max_lines);
MouResult mou_cap_io_open_writer(MouCap cap);
MouResult mou_cap_io_open_appender(MouCap cap);
MouResult mou_cap_io_open_atomic(MouCap cap);
MouResult mou_cap_io_write_dir_open_writer(MouCap cap, MouStr path);
MouResult mou_cap_io_write_dir_open_appender(MouCap cap, MouStr path);
MouResult mou_cap_io_write_dir_open_atomic(MouCap cap, MouStr path);
MouResult mou_cap_writer_write(MouCap cap, MouStr text);
MouResult mou_cap_writer_write_lines(MouCap cap, MouList lines);
MouResult mou_cap_writer_close(MouCap cap);
MouResult mou_cap_atomic_commit(MouCap cap);
MouResult mou_cap_atomic_abort(MouCap cap);
MouResult mou_cap_io_write_atomic(MouCap cap, MouStr text);
MouResult mou_cap_io_write_dir_write_atomic(MouCap cap, MouStr path,
                                            MouStr text);
MouResult mou_cap_io_lock(MouCap cap);
MouResult mou_cap_io_try_lock(MouCap cap);
MouResult mou_cap_io_write_dir_lock(MouCap cap, MouStr path);
MouResult mou_cap_io_write_dir_try_lock(MouCap cap, MouStr path);
MouResult mou_cap_lock_release(MouCap cap);
/* M6 sys capability (sys.system()): process/host interaction a CLI
   program needs -- exit code, environment, cwd, executable directory.
   One capability, one effect (sys), audited in the program block like
   clock.system/rand.system/args.system. */
int mou_cap_sys_exit(MouCap cap, int64_t code);
MouOption mou_cap_sys_env(MouCap cap, MouStr name);
MouResult mou_cap_sys_cwd(MouCap cap);
MouResult mou_cap_sys_exe_dir(MouCap cap);
MouStr mou_cap_sys_prog(MouCap cap); /* argv[0], for usage messages */
int64_t mou_cap_clock_now(MouCap cap);
/* round 7: monotonic ms (differences only) + real sleep for
   backoff/rate limiting without burning cpu_ms */
int64_t mou_cap_clock_now_ms(MouCap cap);
MouResult mou_cap_clock_sleep_ms(MouCap cap, int64_t ms);
int64_t mou_cap_rand_int(MouCap cap, int64_t max);
MouList mou_cap_args_list(MouCap cap);
MouResult mou_cap_proc_run(MouCap cap, MouList args);
MouResult mou_cap_proc_run_with(MouCap cap, MouList args,
                                MouStr stdin_data, MouList env,
                                MouStr cwd);

/* argv, stored at startup; only reachable through an Args capability */
void mou_args_init(int argc, char **argv);

/* json: minimal key lookup, Result<T, Err> */
MouResult mou_json_int(MouStr body, MouStr key);
MouResult mou_json_str(MouStr body, MouStr key);
MouResult mou_json_float(MouStr body, MouStr key);
MouResult mou_json_bool(MouStr body, MouStr key);
/* M8 JSON tree: parse once, then navigate. json.get takes an object
   key, or a decimal index string for arrays. keys are sorted for
   objects (empty otherwise); len counts object/array entries (Str:
   byte length, other scalars: 0). as_* extract scalars. */
MouResult mou_json_parse(MouStr body);
MouResult mou_json_get(MouJson j, MouStr key);
MouList mou_json_keys(MouJson j);
int64_t mou_json_len(MouJson j);
MouResult mou_json_as_int(MouJson j);
MouResult mou_json_as_str(MouJson j);
MouResult mou_json_as_float(MouJson j);
MouResult mou_json_as_bool(MouJson j);
/* generality round 2: type query, compact serialization (object
   keys sorted ascending, deterministic; floats always carry '.' or
   an exponent), and builders so a tree can be assembled and emitted,
   not only parsed. json.put returns a new object (last wins, like
   parse); putting into a non-object is Err E_JSON_002. */
MouStr mou_json_type_of(MouJson j);
int mou_json_is_null(MouJson j);
MouStr mou_json_stringify(MouJson j);
MouJson mou_json_from_str(MouStr s);
MouJson mou_json_from_int(int64_t v);
MouJson mou_json_from_float(double v);
MouJson mou_json_from_bool(int v);
MouJson mou_json_null(void);
MouJson mou_json_object(void);
MouJson mou_json_array(MouList xs); /* List<Json> */
MouResult mou_json_put(MouJson j, MouStr key, MouJson v);
/* generality round 2: UTC date/time basics. Format/parse share the
   token set %Y %m %d %H %M %S %% (zero-padded, proleptic Gregorian,
   no timezone database: epoch seconds in UTC). Parse validates
   ranges including leap years; failure is Err E_TIME_001. */
MouStr mou_time_format(int64_t epoch, MouStr fmt);
MouResult mou_time_parse(MouStr s, MouStr fmt);
/* generality round 5: fixed-offset variants (offset_minutes east
   of UTC, clamped to +-24h; exact civil rollover, no tz database)
   and the code-point string view (byte semantics stay primary;
   invalid UTF-8 bytes count as one unit each) */
MouStr mou_time_format_offset(int64_t epoch, MouStr fmt,
                              int64_t offset_minutes);
MouResult mou_time_parse_offset(MouStr s, MouStr fmt,
                                int64_t offset_minutes);
int64_t mou_str_char_len(MouStr s);
MouStr mou_str_char_slice(MouStr s, int64_t start, int64_t end);
/* generality round 2: regex subset compiled to a Thompson NFA and
   simulated without backtracking, so match time is linear in the
   input for a fixed pattern (no ReDoS). Leftmost-longest matches.
   Invalid patterns are Err E_RE_001. See SPEC_FOR_AI.md. */
MouResult mou_re_find_all(MouStr text, MouStr pattern);
MouResult mou_re_is_match(MouStr text, MouStr pattern);
MouResult mou_re_replace(MouStr text, MouStr pattern, MouStr repl);

/* generality round 3: csv/html modules, Counter helpers, json
   pretty/items/get_*, pad/repeat/format, math, list aggregates,
   regex capture extraction. See SPEC_FOR_AI.md for semantics. */
MouResult mou_csv_parse(MouStr body);
MouStr mou_csv_format_row(MouList fields);
MouStr mou_html_unescape(MouStr s);
MouStr mou_html_strip_tags(MouStr s);
/* generality round 8: hash/enc/glob pure modules (hex digests,
   strict decoders E_ENC_001, glob E_GLOB_001) and IoReadDir.walk
   (budgeted recursion, symlinks listed never followed) */
MouStr mou_hash_sha256(MouStr s);
MouStr mou_hash_sha1(MouStr s);
MouStr mou_hash_md5(MouStr s);
MouStr mou_hash_hmac_sha256(MouStr key, MouStr msg);
MouStr mou_hash_hmac_sha1(MouStr key, MouStr msg);
MouStr mou_enc_base64_encode(MouStr s);
MouResult mou_enc_base64_decode(MouStr s);
MouStr mou_enc_base64_url_encode(MouStr s);
MouResult mou_enc_base64_url_decode(MouStr s);
MouStr mou_enc_hex_encode(MouStr s);
MouResult mou_enc_hex_decode(MouStr s);
MouStr mou_enc_url_encode(MouStr s);
MouResult mou_enc_url_decode(MouStr s);
MouResult mou_glob_match(MouStr pattern, MouStr path);
MouResult mou_cap_io_read_dir_walk(MouCap cap, MouStr path,
                                   int64_t max_depth,
                                   int64_t max_entries);
MouMap mou_map_bump(MouMap m, MouStr key, int64_t by);
/* round 6 in-place accumulator update: existing key allocates
   nothing, insert copies the key once; older headers may observe
   the update (see mou_rt.c) */
MouMap mou_map_put_in_place(MouMap m, MouStr key, MouVal v);
MouMap mou_map_bump_in_place(MouMap m, MouStr key, int64_t by);
MouList mou_map_values(MouMap m);
MouMap mou_map_remove(MouMap m, MouStr key);
MouList mou_map_keys_by_value(MouMap m);
MouList mou_list_unique(MouList xs);
int64_t mou_list_sum_int(MouList xs);
double mou_list_sum_float(MouList xs);
int64_t mou_list_min_int(MouList xs);
int64_t mou_list_max_int(MouList xs);
double mou_list_min_float(MouList xs);
double mou_list_max_float(MouList xs);
MouStr mou_json_stringify_pretty(MouJson j, int64_t indent);
MouList mou_json_items(MouJson j);
MouResult mou_json_get_int(MouJson j, MouStr key);
MouResult mou_json_get_str(MouJson j, MouStr key);
MouResult mou_json_get_float(MouJson j, MouStr key);
MouResult mou_json_get_bool(MouJson j, MouStr key);
MouStr mou_str_pad_left(MouStr s, int64_t width, MouStr fill);
MouStr mou_str_pad_right(MouStr s, int64_t width, MouStr fill);
MouStr mou_str_repeat(MouStr s, int64_t n);
MouStr mou_str_format(MouStr tmpl, MouList args);
int64_t mou_int_abs(int64_t v);
int64_t mou_int_min(int64_t a, int64_t b);
int64_t mou_int_max(int64_t a, int64_t b);
double mou_float_abs(double v);
double mou_float_min(double a, double b);
double mou_float_max(double a, double b);
double mou_float_floor(double v);
double mou_float_ceil(double v);
double mou_float_sqrt(double v);
double mou_float_round(double v, int64_t digits);
MouStr mou_float_format_signed(double v, int64_t digits);
MouResult mou_re_captures(MouStr text, MouStr pattern);
MouResult mou_re_captures_borrowed(MouStr text, MouStr pattern);
MouResult mou_re_find_captures(MouStr text, MouStr pattern);

/* deferred body-ensure checks (ensure mentioning `result`): registered
   when the ensure statement executes, with captured variable values,
   and run in registration order at the function's epilogue. */
typedef int (*MouDeferredCheck)(MouVal *caps, MouVal result);
void mou_deferred_push(MouDeferredCheck check, MouVal *caps,
                       const char *fn, const char *contract,
                       int line, int col, const char *file);
int mou_deferred_mark(void);
void mou_deferred_run(int mark, MouVal result);

/* program entry helpers: print Err as JSON, return exit code */
int mou_main_result(MouResult r);
_Noreturn void mou_panic(const char *code, const char *message);
/* M10: like mou_panic, plus the diagnostic "expected" field */
_Noreturn void mou_panic_expected(const char *code, const char *message,
                                  const char *expected);
_Noreturn void mou_contract_panic(const char *fn, const char *contract,
                                  int line, int col, const char *file);

#endif

/* ---------- asm backend ABI (M4) ----------
   The x86-64 backend represents complex values as a MouVal (40
   bytes) in a 48-byte stack slot, Int/Float/Bool locals unboxed in
   8-byte slots, and passes values by pointer:
   generated functions have the shape void mou_fn_<name>(MouVal *out,
   MouVal *arg0, ...). Complex operations call the helpers below, which
   adapt that pointer ABI to the native C struct-by-value runtime above.
   Every helper reads its inputs fully before writing *out, so *out may
   alias an input slot. Container/Option/Result values are MouVal with
   tag MOU_TAG_PTR pointing at a heap copy of MouList/MouMap/MouOption/
   MouResult (the same boxing the C backend uses); user structs are
   MOU_TAG_PTR pointing at nfields consecutive MouVal field slots. */
int mou_asm_val_eq_i(MouVal *a, MouVal *b);
int mou_asm_struct_eq(MouVal *a, MouVal *b);
void mou_asm_list_new(MouVal *out);
void mou_asm_list_of(MouVal *out, MouVal *elems, int64_t n);
void mou_asm_list_get_val(MouVal *out, MouVal *xs, int64_t idx);
void mou_asm_list_get(MouVal *out, MouVal *xs, int64_t idx);
void mou_asm_map_new(MouVal *out);
void mou_asm_map_get_val(MouVal *out, MouVal *m, MouVal *key);
void mou_asm_map_get(MouVal *out, MouVal *m, MouVal *key);
void mou_asm_some(MouVal *out, MouVal *v);
void mou_asm_none(MouVal *out);
void mou_asm_result_ok(MouVal *out, MouVal *v);
void mou_asm_result_err(MouVal *out, MouVal *v);
void mou_asm_str_concat(MouVal *out, MouVal *a, MouVal *b);
void mou_asm_cap_net_get(MouVal *out, MouVal *cap, MouVal *url);
void mou_asm_cap_io_write(MouVal *out, MouVal *cap, MouVal *text);
void mou_asm_cap_io_read(MouVal *out, MouVal *cap);
void mou_asm_cap_args_list(MouVal *out, MouVal *cap);
void mou_asm_cap_proc_run(MouVal *out, MouVal *cap, MouVal *args);
void mou_asm_cap_proc_run_with(MouVal *out, MouVal *cap, MouVal *args,
                               MouVal *stdin_data, MouVal *env,
                               MouVal *cwd);
void mou_asm_json_int(MouVal *out, MouVal *body, MouVal *key);
void mou_asm_json_str(MouVal *out, MouVal *body, MouVal *key);
void mou_asm_json_float(MouVal *out, MouVal *body, MouVal *key);
void mou_asm_json_bool(MouVal *out, MouVal *body, MouVal *key);
void mou_asm_str_slice(MouVal *out, MouVal *s, MouVal *a, MouVal *b);
void mou_asm_str_find(MouVal *out, MouVal *hay, MouVal *needle, MouVal *start);
void mou_asm_str_rfind(MouVal *out, MouVal *hay, MouVal *needle,
                       MouVal *start);
void mou_asm_str_byte_at(MouVal *out, MouVal *s, MouVal *idx);
void mou_asm_str_intern(MouVal *out, MouVal *s);
void mou_asm_str_to_int(MouVal *out, MouVal *s);
void mou_asm_list_push(MouVal *out, MouVal *xs, MouVal *v);
void mou_asm_list_sort(MouVal *out, MouVal *xs);
void mou_asm_map_put(MouVal *out, MouVal *m, MouVal *key, MouVal *v);
void mou_asm_map_keys(MouVal *out, MouVal *m);
void mou_asm_err_make(MouVal *out, MouVal *code, MouVal *message);
void mou_asm_option_or(MouVal *out, MouVal *o, MouVal *fallback);
void mou_asm_option_unwrap(MouVal *out, MouVal *o);
void mou_asm_result_is_ok(MouVal *out, MouVal *r);
void mou_asm_result_or(MouVal *out, MouVal *r, MouVal *fallback);
void mou_asm_cap_io_read_dir(MouVal *out, MouVal *cap, MouVal *path);
void mou_asm_cap_io_write_dir(MouVal *out, MouVal *cap, MouVal *path,
                              MouVal *text);
void mou_asm_cap_io_read_dir_realpath(MouVal *out, MouVal *cap, MouVal *path);
void mou_asm_cap_io_read_dir_stat(MouVal *out, MouVal *cap, MouVal *path);
void mou_asm_cap_io_write_dir_mkdir(MouVal *out, MouVal *cap, MouVal *path);
void mou_asm_cap_sys_exit(MouVal *out, MouVal *cap, MouVal *code);
void mou_asm_cap_sys_env(MouVal *out, MouVal *cap, MouVal *name);
void mou_asm_cap_sys_cwd(MouVal *out, MouVal *cap);
void mou_asm_cap_sys_exe_dir(MouVal *out, MouVal *cap);
void mou_asm_cap_sys_prog(MouVal *out, MouVal *cap);
void mou_asm_list_of_slots(MouVal *out, MouVal *first, int64_t n);
void mou_asm_str_split(MouVal *out, MouVal *s, MouVal *sep);
void mou_asm_str_trim(MouVal *out, MouVal *s);
void mou_asm_str_contains(MouVal *out, MouVal *s, MouVal *sub);
void mou_asm_str_join(MouVal *out, MouVal *xs, MouVal *sep);
void mou_asm_str_to_float(MouVal *out, MouVal *s);
void mou_asm_int_to_float(MouVal *out, MouVal *v);
void mou_asm_float_to_int(MouVal *out, MouVal *v);
void mou_asm_float_format_fixed(MouVal *out, MouVal *v, MouVal *digits);
void mou_asm_list_sort_by(MouVal *out, MouVal *xs, MouVal *keys);
void mou_asm_cap_io_read_dir_list_dir(MouVal *out, MouVal *cap, MouVal *path);
void mou_asm_json_parse(MouVal *out, MouVal *body);
void mou_asm_json_get(MouVal *out, MouVal *j, MouVal *key);
void mou_asm_json_keys(MouVal *out, MouVal *j);
void mou_asm_json_len(MouVal *out, MouVal *j);
void mou_asm_json_as_int(MouVal *out, MouVal *j);
void mou_asm_json_as_str(MouVal *out, MouVal *j);
void mou_asm_json_as_float(MouVal *out, MouVal *j);
void mou_asm_json_as_bool(MouVal *out, MouVal *j);
void mou_asm_str_replace(MouVal *out, MouVal *s, MouVal *from, MouVal *to);
void mou_asm_str_lower(MouVal *out, MouVal *s);
void mou_asm_str_upper(MouVal *out, MouVal *s);
void mou_asm_str_starts_with(MouVal *out, MouVal *s, MouVal *p);
void mou_asm_str_ends_with(MouVal *out, MouVal *s, MouVal *p);
void mou_asm_str_split_whitespace(MouVal *out, MouVal *s);
void mou_asm_list_slice(MouVal *out, MouVal *xs, MouVal *a, MouVal *b);
void mou_asm_list_reverse(MouVal *out, MouVal *xs);
void mou_asm_list_remove(MouVal *out, MouVal *xs, MouVal *idx);
void mou_asm_list_contains(MouVal *out, MouVal *xs, MouVal *v);
void mou_asm_list_index_of(MouVal *out, MouVal *xs, MouVal *v);
void mou_asm_result_error(MouVal *out, MouVal *r);
void mou_asm_option_is_some(MouVal *out, MouVal *o);
void mou_asm_option_is_none(MouVal *out, MouVal *o);
void mou_asm_json_type_of(MouVal *out, MouVal *j);
void mou_asm_json_is_null(MouVal *out, MouVal *j);
void mou_asm_json_stringify(MouVal *out, MouVal *j);
void mou_asm_json_from_str(MouVal *out, MouVal *s);
void mou_asm_json_from_int(MouVal *out, MouVal *v);
void mou_asm_json_from_float(MouVal *out, MouVal *v);
void mou_asm_json_from_bool(MouVal *out, MouVal *v);
void mou_asm_json_null(MouVal *out);
void mou_asm_json_object(MouVal *out);
void mou_asm_json_array(MouVal *out, MouVal *xs);
void mou_asm_json_put(MouVal *out, MouVal *j, MouVal *key, MouVal *v);
void mou_asm_time_format(MouVal *out, MouVal *epoch, MouVal *fmt);
void mou_asm_time_parse(MouVal *out, MouVal *s, MouVal *fmt);
void mou_asm_time_format_offset(MouVal *out, MouVal *epoch, MouVal *fmt,
                                MouVal *offset);
void mou_asm_time_parse_offset(MouVal *out, MouVal *s, MouVal *fmt,
                               MouVal *offset);
void mou_asm_str_char_len(MouVal *out, MouVal *s);
void mou_asm_str_char_slice(MouVal *out, MouVal *s, MouVal *a, MouVal *b);
void mou_asm_re_find_all(MouVal *out, MouVal *text, MouVal *pat);
void mou_asm_re_is_match(MouVal *out, MouVal *text, MouVal *pat);
void mou_asm_re_replace(MouVal *out, MouVal *text, MouVal *pat, MouVal *repl);
void mou_asm_cap_io_append(MouVal *out, MouVal *cap, MouVal *text);
void mou_asm_cap_io_remove(MouVal *out, MouVal *cap);
void mou_asm_cap_io_write_dir_append(MouVal *out, MouVal *cap,
                                     MouVal *path, MouVal *text);
void mou_asm_cap_io_write_dir_rename(MouVal *out, MouVal *cap,
                                     MouVal *from, MouVal *to);
void mou_asm_cap_io_write_dir_remove(MouVal *out, MouVal *cap,
                                     MouVal *path);
void mou_asm_cap_io_read_dir_stat_size(MouVal *out, MouVal *cap,
                                       MouVal *path);
void mou_asm_cap_io_read_dir_stat_mtime(MouVal *out, MouVal *cap,
                                        MouVal *path);
void mou_asm_cap_net_request(MouVal *out, MouVal *cap, MouVal *method,
                             MouVal *url, MouVal *body,
                             MouVal *headers);
void mou_asm_cap_narrow(MouVal *out, MouVal *cap, MouVal *value);
void mou_asm_cap_clock_sleep_ms(MouVal *out, MouVal *cap, MouVal *ms);
void mou_asm_cap_net_open_session(MouVal *out, MouVal *cap,
                                  MouVal *interval, MouVal *attempts,
                                  MouVal *base, MouVal *max_delay,
                                  MouVal *deadline);
void mou_asm_cap_net_session_get(MouVal *out, MouVal *cap, MouVal *url);
void mou_asm_cap_net_session_request(MouVal *out, MouVal *cap,
                                     MouVal *method, MouVal *url,
                                     MouVal *body, MouVal *headers);
void mou_asm_cap_net_session_close(MouVal *out, MouVal *cap);
void mou_asm_cap_net_session_open_cursor_pager(
    MouVal *out, MouVal *cap, MouVal *tmpl, MouVal *initial,
    MouVal *field, MouVal *max_pages, MouVal *max_bytes);
void mou_asm_cap_net_session_open_page_pager(
    MouVal *out, MouVal *cap, MouVal *tmpl, MouVal *start_page,
    MouVal *field, MouVal *max_pages, MouVal *max_bytes);
void mou_asm_cap_pager_next_page(MouVal *out, MouVal *cap);
void mou_asm_cap_pager_close(MouVal *out, MouVal *cap);
void mou_asm_int_abs(MouVal *out, MouVal *v);
void mou_asm_int_min(MouVal *out, MouVal *a, MouVal *b);
void mou_asm_int_max(MouVal *out, MouVal *a, MouVal *b);
void mou_asm_float_abs(MouVal *out, MouVal *v);
void mou_asm_float_min(MouVal *out, MouVal *a, MouVal *b);
void mou_asm_float_max(MouVal *out, MouVal *a, MouVal *b);
void mou_asm_float_floor(MouVal *out, MouVal *v);
void mou_asm_float_ceil(MouVal *out, MouVal *v);
void mou_asm_float_sqrt(MouVal *out, MouVal *v);
void mou_asm_float_round(MouVal *out, MouVal *v, MouVal *digits);
void mou_asm_float_format_signed(MouVal *out, MouVal *v, MouVal *digits);
void mou_asm_str_pad_left(MouVal *out, MouVal *s, MouVal *width, MouVal *fill);
void mou_asm_str_pad_right(MouVal *out, MouVal *s, MouVal *width, MouVal *fill);
void mou_asm_str_repeat(MouVal *out, MouVal *s, MouVal *n);
void mou_asm_str_format(MouVal *out, MouVal *tmpl, MouVal *args);
void mou_asm_list_unique(MouVal *out, MouVal *xs);
void mou_asm_list_sum_int(MouVal *out, MouVal *xs);
void mou_asm_list_sum_float(MouVal *out, MouVal *xs);
void mou_asm_list_min_int(MouVal *out, MouVal *xs);
void mou_asm_list_min_float(MouVal *out, MouVal *xs);
void mou_asm_list_max_int(MouVal *out, MouVal *xs);
void mou_asm_list_max_float(MouVal *out, MouVal *xs);
void mou_asm_map_bump(MouVal *out, MouVal *m, MouVal *key, MouVal *by);
void mou_asm_map_values(MouVal *out, MouVal *m);
void mou_asm_map_remove(MouVal *out, MouVal *m, MouVal *key);
void mou_asm_map_keys_by_value(MouVal *out, MouVal *m);
void mou_asm_json_stringify_pretty(MouVal *out, MouVal *j, MouVal *indent);
void mou_asm_json_items(MouVal *out, MouVal *j);
void mou_asm_json_get_int(MouVal *out, MouVal *j, MouVal *key);
void mou_asm_json_get_str(MouVal *out, MouVal *j, MouVal *key);
void mou_asm_json_get_float(MouVal *out, MouVal *j, MouVal *key);
void mou_asm_json_get_bool(MouVal *out, MouVal *j, MouVal *key);
void mou_asm_csv_parse(MouVal *out, MouVal *body);
void mou_asm_hash_sha256(MouVal *out, MouVal *s);
void mou_asm_hash_sha1(MouVal *out, MouVal *s);
void mou_asm_hash_md5(MouVal *out, MouVal *s);
void mou_asm_hash_hmac_sha256(MouVal *out, MouVal *key, MouVal *msg);
void mou_asm_hash_hmac_sha1(MouVal *out, MouVal *key, MouVal *msg);
void mou_asm_enc_base64_encode(MouVal *out, MouVal *s);
void mou_asm_enc_base64_decode(MouVal *out, MouVal *s);
void mou_asm_enc_base64_url_encode(MouVal *out, MouVal *s);
void mou_asm_enc_base64_url_decode(MouVal *out, MouVal *s);
void mou_asm_enc_hex_encode(MouVal *out, MouVal *s);
void mou_asm_enc_hex_decode(MouVal *out, MouVal *s);
void mou_asm_enc_url_encode(MouVal *out, MouVal *s);
void mou_asm_enc_url_decode(MouVal *out, MouVal *s);
void mou_asm_glob_match(MouVal *out, MouVal *pattern, MouVal *path);
void mou_asm_cap_io_read_dir_walk(MouVal *out, MouVal *cap,
                                  MouVal *path, MouVal *max_depth,
                                  MouVal *max_entries);
void mou_asm_csv_format_row(MouVal *out, MouVal *fields);
void mou_asm_html_unescape(MouVal *out, MouVal *s);
void mou_asm_html_strip_tags(MouVal *out, MouVal *s);
void mou_asm_re_captures(MouVal *out, MouVal *text, MouVal *pat);
void mou_asm_re_captures_borrowed(MouVal *out, MouVal *text, MouVal *pat);
void mou_asm_re_find_captures(MouVal *out, MouVal *text, MouVal *pat);
void mou_asm_str_copy(MouVal *out, MouVal *s);
void mou_asm_map_put_in_place(MouVal *out, MouVal *m, MouVal *key,
                              MouVal *v);
void mou_asm_map_bump_in_place(MouVal *out, MouVal *m, MouVal *key,
                               MouVal *by);
void mou_asm_cap_io_open_reader(MouVal *out, MouVal *cap);
void mou_asm_cap_io_read_dir_open_reader(MouVal *out, MouVal *cap,
                                         MouVal *path);
void mou_asm_cap_reader_next_line(MouVal *out, MouVal *cap);
void mou_asm_cap_reader_read_chunk(MouVal *out, MouVal *cap,
                                   MouVal *max_bytes);
void mou_asm_cap_reader_read_some(MouVal *out, MouVal *cap,
                                  MouVal *max_bytes);
void mou_asm_cap_reader_close(MouVal *out, MouVal *cap);
void mou_asm_cap_reader_next_lines(MouVal *out, MouVal *cap,
                                   MouVal *max_lines);
void mou_asm_cap_io_open_writer(MouVal *out, MouVal *cap);
void mou_asm_cap_io_open_appender(MouVal *out, MouVal *cap);
void mou_asm_cap_io_open_atomic(MouVal *out, MouVal *cap);
void mou_asm_cap_io_write_dir_open_writer(MouVal *out, MouVal *cap,
                                          MouVal *path);
void mou_asm_cap_io_write_dir_open_appender(MouVal *out, MouVal *cap,
                                            MouVal *path);
void mou_asm_cap_io_write_dir_open_atomic(MouVal *out, MouVal *cap,
                                          MouVal *path);
void mou_asm_cap_writer_write(MouVal *out, MouVal *cap, MouVal *text);
void mou_asm_cap_writer_write_lines(MouVal *out, MouVal *cap,
                                    MouVal *lines);
void mou_asm_cap_writer_close(MouVal *out, MouVal *cap);
void mou_asm_cap_atomic_commit(MouVal *out, MouVal *cap);
void mou_asm_cap_atomic_abort(MouVal *out, MouVal *cap);
void mou_asm_cap_io_write_atomic(MouVal *out, MouVal *cap,
                                 MouVal *text);
void mou_asm_cap_io_write_dir_write_atomic(MouVal *out, MouVal *cap,
                                           MouVal *path, MouVal *text);
void mou_asm_cap_io_lock(MouVal *out, MouVal *cap);
void mou_asm_cap_io_try_lock(MouVal *out, MouVal *cap);
void mou_asm_cap_io_write_dir_lock(MouVal *out, MouVal *cap,
                                   MouVal *path);
void mou_asm_cap_io_write_dir_try_lock(MouVal *out, MouVal *cap,
                                       MouVal *path);
void mou_asm_cap_lock_release(MouVal *out, MouVal *cap);
void mou_asm_deferred_run(int mark, MouVal *result);
int mou_asm_main_result(MouVal *result);
