/* Moulang runtime (M2). Zero third-party dependencies.
   Values: scalars are native C values; Str is an immutable byte string;
   List/Map/Option/Result elements are boxed in MouVal.
   Capabilities are values built from the program block; every effectful
   runtime call re-checks its capability scope (defense in depth).
   Budget counters are maintained but not enforced until M3. */
#ifndef MOU_RT_H
#define MOU_RT_H

#include <stdint.h>
#include <stddef.h>

typedef struct { const char *data; int64_t len; } MouStr;
typedef struct { MouStr code; MouStr message; } MouErr;
typedef struct { MouStr body; int64_t status; } MouResponse;
typedef struct { const char *kind; const char *scope; } MouCap;

enum {
  MOU_TAG_UNIT, MOU_TAG_INT, MOU_TAG_FLOAT, MOU_TAG_BOOL, MOU_TAG_STR,
  MOU_TAG_ERR, MOU_TAG_RESPONSE, MOU_TAG_CAP, MOU_TAG_PTR
};
typedef struct {
  int tag;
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
typedef struct { int has; MouVal val; } MouOption;
typedef struct { int ok; MouVal val; MouVal errv; } MouResult;

typedef struct {
  int64_t cpu_ms_limit, mem_mb_limit, net_bytes_limit;
  int64_t net_bytes_used, mem_bytes_used;
  int64_t start_ms;
} MouBudget;
extern MouBudget mou_budget;
void mou_budget_init(int64_t cpu_ms, int64_t mem_mb, int64_t net_bytes);

/* allocation (counted against mem budget; leaks by design in M2) */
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

/* json: minimal key lookup, Result<T, Err> */
MouResult mou_json_int(MouStr body, MouStr key);
MouResult mou_json_str(MouStr body, MouStr key);
MouResult mou_json_float(MouStr body, MouStr key);
MouResult mou_json_bool(MouStr body, MouStr key);

/* program entry helpers: print Err as JSON, return exit code */
int mou_main_result(MouResult r);
_Noreturn void mou_panic(const char *code, const char *message);

#endif
