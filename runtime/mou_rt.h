/* Moulang runtime (M4). Zero third-party dependencies.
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
  MOU_TAG_ERR, MOU_TAG_RESPONSE, MOU_TAG_CAP, MOU_TAG_PTR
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
int mou_val_eq(MouVal a, MouVal b);

/* containers */
MouList mou_list_new(void);
MouList mou_list_of(int n, ...);
MouVal mou_list_get_val(MouList xs, int64_t idx);
MouOption mou_list_get(MouList xs, int64_t idx);
MouMap mou_map_new(void);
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
                       int line, int col);
int mou_deferred_mark(void);
void mou_deferred_run(int mark, MouVal result);

/* program entry helpers: print Err as JSON, return exit code */
int mou_main_result(MouResult r);
_Noreturn void mou_panic(const char *code, const char *message);
_Noreturn void mou_contract_panic(const char *fn, const char *contract,
                                  int line, int col);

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
void mou_asm_deferred_run(int mark, MouVal *result);
int mou_asm_main_result(MouVal *result);
