/* Moulang runtime (M5). Zero third-party dependencies.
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
typedef struct { MouStr body; int64_t status; } MouResponse;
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
  MOU_TAG_STRUCT, MOU_TAG_CAPS, MOU_TAG_PROCRESULT
};
typedef struct {
  int64_t tag; /* int64, not int: no padding bytes anywhere in MouVal,
                  MouOption or MouResult, so boxed copies compare
                  deterministically byte-for-byte in mou_val_eq */
  int64_t i;
  double f;
  MouStr s;
  MouErr err;
  MouResponse resp;
  MouCap cap;
  void *ptr;      /* boxed struct / List / Map / Option / Result copy */
  size_t size;    /* byte size of *ptr, for equality fallback */
} MouVal;

typedef struct { MouVal *items; int64_t len; int64_t cap; } MouList;
typedef struct { MouStr *keys; MouVal *vals; int64_t len; int64_t cap; } MouMap;
typedef struct { int64_t has; MouVal val; } MouOption;
typedef struct { int64_t ok; MouVal val; MouVal errv; } MouResult;

typedef struct {
  int64_t cpu_ms_limit, mem_mb_limit, net_bytes_limit; /* -1 = unlimited */
  int64_t net_bytes_used, mem_bytes_used;
  int64_t start_cpu_ms;
} MouBudget;
extern MouBudget mou_budget;
void mou_budget_init(int64_t cpu_ms, int64_t mem_mb, int64_t net_bytes);
/* cpu checkpoint: called on function entry and every loop iteration */
void mou_budget_checkpoint(void);

/* recursion depth guard (limit MOU_MAX_DEPTH, structured panic beyond) */
#define MOU_MAX_DEPTH 8192
void mou_depth_enter(const char *fn);
void mou_depth_exit(void);

/* @limit frames: one frame per limited effect per function activation.
   Every primitive effect operation charges all active frames for its
   effect; exceeding any frame fails the operation with E_BUDGET. */
void mou_limit_push(const char *fn, const char *effect, int64_t limit);
void mou_limit_pop(int count);

/* allocation (counted against mem budget; leaks by design, arena-style) */
void *mou_alloc(size_t n);
void *mou_dup(const void *p, size_t n);

/* Str */
MouStr mou_str_lit(const char *data, int64_t len);
MouStr mou_str_concat(MouStr a, MouStr b);
int mou_str_cmp(MouStr a, MouStr b);
int mou_str_eq(MouStr a, MouStr b);
MouStr mou_int_str(int64_t v);
/* M5 string stdlib: byte indices; slice clamps, find/byte_at return -1 */
MouStr mou_str_slice(MouStr s, int64_t start, int64_t end);
int64_t mou_str_find(MouStr hay, MouStr needle, int64_t start);
int64_t mou_str_byte_at(MouStr s, int64_t idx);
MouStr mou_str_intern(MouStr s);
MouResult mou_str_to_int(MouStr s);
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
int mou_val_eq(MouVal a, MouVal b);

/* containers */
MouList mou_list_new(void);
MouList mou_list_of(int n, ...);
MouVal mou_list_get_val(MouList xs, int64_t idx);
MouOption mou_list_get(MouList xs, int64_t idx);
MouList mou_list_push(MouList xs, MouVal v);
MouList mou_list_sort(MouList xs); /* Int/Str elements, stable, new list */
MouMap mou_map_new(void);
MouMap mou_map_put(MouMap m, MouStr key, MouVal v);
MouList mou_map_keys(MouMap m); /* sorted ascending: deterministic */
MouErr mou_err_make(MouStr code, MouStr message);
MouVal mou_option_or(MouOption o, MouVal fallback);
int mou_result_is_ok(MouResult r);
MouVal mou_map_get_val(MouMap m, MouStr key);
MouOption mou_map_get(MouMap m, MouStr key);

/* Option / Result constructors */
MouOption mou_some(MouVal v);
MouOption mou_none(void);
MouResult mou_result_ok(MouVal v);
MouResult mou_result_err(MouVal errv);
MouResult mou_err_result(const char *code, const char *message);

/* integer division with structured failure instead of SIGFPE */
int64_t mou_idiv(int64_t a, int64_t b);
int64_t mou_imod(int64_t a, int64_t b);

/* capabilities */
MouResult mou_cap_net_get(MouCap cap, MouStr url);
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
int64_t mou_cap_rand_int(MouCap cap, int64_t max);
MouList mou_cap_args_list(MouCap cap);
MouResult mou_cap_proc_run(MouCap cap, MouList args);

/* argv, stored at startup; only reachable through an Args capability */
void mou_args_init(int argc, char **argv);

/* json: minimal key lookup, Result<T, Err> */
MouResult mou_json_int(MouStr body, MouStr key);
MouResult mou_json_str(MouStr body, MouStr key);
MouResult mou_json_float(MouStr body, MouStr key);
MouResult mou_json_bool(MouStr body, MouStr key);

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
_Noreturn void mou_contract_panic(const char *fn, const char *contract,
                                  int line, int col, const char *file);

#endif

/* ---------- asm backend ABI (M4) ----------
   The x86-64 backend represents every Moulang value uniformly as a
   MouVal in a 128-byte stack slot and passes values by pointer:
   generated functions have the shape void mou_fn_<name>(MouVal *out,
   MouVal *arg0, ...). Complex operations call the helpers below, which
   adapt that pointer ABI to the native C struct-by-value runtime above.
   Every helper reads its inputs fully before writing *out, so *out may
   alias an input slot. Container/Option/Result values are MouVal with
   tag MOU_TAG_PTR pointing at a heap copy of MouList/MouMap/MouOption/
   MouResult (the same boxing the C backend uses); user structs are
   MOU_TAG_PTR pointing at nfields consecutive MouVal field slots. */
int mou_asm_val_eq_i(MouVal *a, MouVal *b);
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
void mou_asm_json_int(MouVal *out, MouVal *body, MouVal *key);
void mou_asm_json_str(MouVal *out, MouVal *body, MouVal *key);
void mou_asm_json_float(MouVal *out, MouVal *body, MouVal *key);
void mou_asm_json_bool(MouVal *out, MouVal *body, MouVal *key);
void mou_asm_str_slice(MouVal *out, MouVal *s, MouVal *a, MouVal *b);
void mou_asm_str_find(MouVal *out, MouVal *hay, MouVal *needle, MouVal *start);
void mou_asm_str_byte_at(MouVal *out, MouVal *s, MouVal *idx);
void mou_asm_str_intern(MouVal *out, MouVal *s);
void mou_asm_str_to_int(MouVal *out, MouVal *s);
void mou_asm_list_push(MouVal *out, MouVal *xs, MouVal *v);
void mou_asm_list_sort(MouVal *out, MouVal *xs);
void mou_asm_map_put(MouVal *out, MouVal *m, MouVal *key, MouVal *v);
void mou_asm_map_keys(MouVal *out, MouVal *m);
void mou_asm_err_make(MouVal *out, MouVal *code, MouVal *message);
void mou_asm_option_or(MouVal *out, MouVal *o, MouVal *fallback);
void mou_asm_result_is_ok(MouVal *out, MouVal *r);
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
void mou_asm_deferred_run(int mark, MouVal *result);
int mou_asm_main_result(MouVal *result);
